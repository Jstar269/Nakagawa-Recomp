# Enhancement Contract: Authentic Baseline, Capability Isolation, and Mod Boundaries

> **Status: CURRENT — maintained architectural contract.** Issue reference: #327. Build cache coordination coordinates with #316, and high-refresh presentation coordinates with #328.

Sections 1–7 define the authentic baseline, category boundaries, fail-closed package validation (`tools/enhancement_package.py`), and AOT cache epoch separation (`tools/nk_core/package_cache.py`, `tools/codegen.py`). Declarative frame-rate rescale packages (60 Hz logic rescaling for 30 Hz titles) are implemented on the AOT codegen and package-builder path; an enhancement package of the `asset_replacement` category (section 2.1) passes the validator but nothing loads it, and overlay loaders are not built. A user's texture pack is a separate, implemented path: the Texture Replacement of section 10.12. Section 10 covers the project-authored library-wide mode, and section 11 the class of its items that change what the guest can observe (#2055).

## 1. Core Principle: Authentic Mode is the Untouched Baseline

Nakagawa Recomp's primary architectural foundation is verifiable, measurable, and bug-compatible PlayStation Portable execution on native 64-bit Windows. The authentic/fidelity execution mode is the project's authoritative ground truth.

To prevent runtime contamination, title-specific regressions, and untracked behavior:

1. **Authentic mode is authoritative:** All canonical correctness suites, hardware-oracle measurements, public acceptance tests, and private fidelity routes execute strictly with all host enhancements disabled.
2. **Untouched baseline:** In authentic mode, the runtime and recompiled code execute with zero enhancement overhead, zero mutation of guest state, and zero host presentation deviations apart from the render notice (section 10.24), a host-window fact shown only when the run started on a slower drawing path and that changes no guest byte. The instruction trace and hardware-observable behavior remain bit-for-bit identical to standard recompilation.
3. **Opt-in layering:** Host enhancements (such as HD texture replacement, high-refresh pacing, free cameras, or debug overlays) are explicit, isolated capabilities layered strictly above the authentic baseline.
4. **Declared access only:** Keep title addresses out of the generic runtime core. Normal packages use symbolic sites. The Experimental lane allows declared guest addresses under [section 5.2](#52-experimental-packages).

---

## 2. Enhancement Categories and Observation/Mutation Boundaries

Every enhancement package must declare exactly one primary category. Each category defines a rigid observation and mutation contract that determines what guest and host state the enhancement is permitted to inspect or modify. Speculative category payload objects (such as asset replacement tables, presentation parameters, timing multipliers, camera overrides, or save-data configurations) are deliberately not defined in the base declaration schema: each future capability defines its payload specification when that capability lands. The categories below define the observation and mutation boundaries, and the descriptions illustrate future capability examples.

| Category | Primary Target | Observation Boundary | Mutation Boundary | Strict Prohibitions |
| --- | --- | --- | --- | --- |
| `asset_replacement` | Textures, audio streams, fonts, UI icons | Asset identifiers, file read requests, texture descriptors | Host GPU texture allocations, host audio stream playback buffers | Cannot read or mutate guest registers, guest execution flow, or game logic |
| `presentation_only` | Host overlays, FPS counters, aspect-ratio framing, post-shaders | Host swapchain state, frame timings, compositor layout | Host presentation pass, render target compositing, debug overlay draw lists | Zero mutation of guest memory, guest registers, or PSP display list structures |
| `guest_memory_code_hook` | Intro skipping, symbolic routine interception, gameplay patches | Symbolic function entry/exit, exported milestone events, guest memory | Guest memory values, guest function return registers (`$v0`/`$v1`) at symbolic boundaries. See section 5.2 for Experimental address access. | Host addresses are forbidden. Normal packages use symbolic targets. |
| `save_data_modification` | Save file converters, save-state slot remapping, progression unlocks | Save serialization calls, savedata header structures | On-disk save payloads during load/save serialization | Cannot modify live guest state during gameplay; strictly restricted to I/O serialization seams |
| `camera_projection_override` | Ultrawide FOV adjustment, projection aspect ratio, free camera | GE transform matrices, view matrices, camera update calls | Host projection matrices submitted to the graphics backend. See section 5.2 for Experimental camera-state access. | Cannot modify guest physics or collision boundaries unless paired with a declared guest hook |
| `timing_frame_presentation` | High-refresh display (#328), frame interpolation, VBLANK multiplier | VBLANK interrupts, display buffer swap requests, frame intervals | Host presentation swap cadence, presentation interval throttling | Must preserve guest internal game tick rate; cannot silently accelerate gameplay logic |

### 2.1. Asset Replacement (`asset_replacement`)

Asset replacement operates at the resource loading boundary. When the guest title requests a texture or audio track via standard PSP interfaces, the host loader matches the resource identifier (or cryptographic hash of the original asset) against declared replacement tables.

- **Allowed:** Replacing a 128x128 8-bit paletted texture with a host 4K BC7 texture in the GPU pipeline; routing audio playback through a high-definition FLAC/WAV stream.
- **Forbidden:** Altering memory layouts visible to guest CPU code or modifying game data structures in guest RAM.

### 2.2. Presentation-Only (`presentation_only`)

Presentation enhancements operate strictly after or alongside the host graphics presentation step.

- **Allowed:** Drawing an ImGui-based diagnostic HUD or FPS counter; applying CRT or CAS post-processing shaders to the final swapchain render target; letterboxing 16:9 PSP output into ultrawide display windows.
- **Upscaling:** `SR_PRESENT_UPSCALE=off|fsr1` (default `off`) enlarges the shown picture to the
  window with AMD FidelityFX Super Resolution 1 (EASU, then RCAS) in place of the bilinear or
  nearest filter. It reads the shown image and writes private images only; captures still hold
  the guest's frame (`gpu-capture-selftest`, run by hosted CI on lavapipe, presents through the
  real pass and checks both). A run recording, which holds the picture the window shows, is
  enlarged by its own FSR 1 pass at the recording's size and names the scaling it used in `record.json`
  (the same selftest compares it with the pass's output, byte for byte), and guest VRAM and every
  guest flight event match with it off (`display-smoke-fsr1`, which needs a Vulkan device and a
  display, so it is a local gate). In the player it is the Enhanced part "Sharper enlarging"
  (`"upscale"`, off for a new library) on Settings > Enhanced and each title's page; the Medium, Ultra and
  Handheld graphics presets turn it on and Low and High off (section 10.1). It is not part of
  Authentic: the launcher exports `SR_PRESENT_UPSCALE=off` for an authentic session whatever the
  setting or the inherited environment (section 10.1), and a run with it on says
  `ACE_MODE: present upscale fsr1`, emits a `phase=present_upscale` boot event and carries
  `"present_upscale": "fsr1"` in its flight bundle's `runtime.enhancements`, so neither
  `flight_diff.py` nor `boot_gate.py` takes it as authentic evidence. `picture_gate.py` and
  `library_sweep.py` run the runtime themselves, so they set the key `off` (a picture-gate route
  may ask for it) and record the value they used. GPU cost on an RTX 3080 (`fsr1-selftest`): 0.40 ms
  per present for 1920x1088 to 3840x2160, and 0.06 to 0.20 ms at the other preset sizes (`docs/SETUP.md`).
- **Movie upscaling:** `SR_MOVIE_UPSCALE=off|fsr1|anime4k` (default `off`) gives CPU-presented
  frames (decoded movies, and every frame when the software GE draws) FSR 1, or Anime4K's CNN x2 (M)
  network, then FSR 1 to the exact size unless the doubled picture already is that size (as at the
  default 960x544), in the window and in a recording, and overrides `SR_PRESENT_UPSCALE` for those
  frames. It reads the shown image and writes private images only; captures still hold
  the guest's frame, and the decoded movie, guest VRAM and every guest flight event match with it
  off (`display-smoke-anime4k`, which needs a Vulkan device and a display, so it is a local gate).
  A run with it on is stamped as `SR_PRESENT_UPSCALE` is (`ACE_MODE: present upscale
  movie-anime4k`, the `phase=present_upscale` boot event and `runtime.enhancements`), so neither
  `flight_diff.py` nor `boot_gate.py` takes it as authentic evidence. In the player it is the
  Enhanced part "Sharper movies" (`"movie"`: `anime4k`, `fsr1` or `off`, off for a new library) on
  Settings > Enhanced and each title's page, and no graphics preset sets it. The launcher exports the
  part's value for an Enhanced or Ace session and `off` for an Authentic one, never an inherited
  value; the picture gate and the library sweep run with it `off`.
  GPU cost at 4K: 0.75 ms per present for a 480x272 frame to 3811x2160 on an RTX 3080
  (`anime4k-selftest`).
- **Movie frames the GE presents (#2111).** With the movie upscaler on, the Vulkan GE renderer also
  hands it a GE frame that shows a decoded movie, in the window and in a recording. To recognise a
  movie this part reads guest bytes, which the `presentation_only` observation boundary in the table
  above (host swapchain state, frame timings, compositor layout) does not name. The owner admitted
  it on 2026-11-13, for this part only and on the terms below: exactly these spans are read, only
  read and never written, and guest timing does not depend on them. The decision does not widen the
  boundary for any other part.

  *What it reads.* The upscaler uses these notes only with `SR_MOVIE_UPSCALE` on and the Vulkan GE
  active. Movie captions also use the notes, including for CPU presentation (section 10.28).
  - the media HLE's own arguments when it writes a decoded picture (`sceMpegAvcDecode`, an 8888
    `sceMpegAvcCsc`, the PSMF player's video output): the picture's guest address, stride, format,
    size and decoder handle, kept as a host-side note (`src/rt/ge_shared.h`), at most eight at a
    time;
  - the bytes of each noted picture's rows (width x height pixels at its stride, the bytes between
    rows excluded), hashed when it is noted and again each time a match below relies on it;
  - the bytes of a texture the renderer uploads (single-level, direct-colour, unswizzled, the note's
    stride and format), compared with a note's rows byte for byte until the first difference;
  - the GE state the renderer already holds: the texture address, stride and format, the descriptor
    set a draw binds, and the presented target's address, stride, format and write order.

  *Three more reads.* The settled forms below also use three things that the list above does not name.
  The owner confirmed all three on 2026-12-23, for this part only and on the same terms: exactly these
  spans are read, only read and never written, and only while the option is on:
  - the same noted rows are compared once with the picture's first pixel, to know a picture of one
    colour;
  - a picture written through one of the two VRAM views that reorder bytes (0x042, 0x046) is noted,
    and read at its address in that view, as a CPU load there reads it;
  - a note of an 8888 `sceMpegAvcCsc` also keeps where the converted rows lie in the decoded picture
    (a luma plane pointer and the picture's height, from the YCbCr header the call reads anyway), to
    know the strips of one picture.

  Every read is read-only, through checked guest spans and never through the read path that prepares
  VRAM, so it pulls no GPU-held write back into guest memory. Nothing is written to guest memory, guest VRAM, a guest register, a GE command or a readback,
  and no guest call waits on it. It adds host work on the emulation thread: one hash of each picture
  when it is noted; for each qualifying upload, a comparison with each held note of its stride and
  format, up to the first differing byte; and a re-hash of a note when such a comparison matches,
  when an upload's first texel lies in the picture, when a cached texture is checked again after a
  newer note, and when a GE present looks for a picture written into its target. All of it is host
  work, so no guest-visible timing depends on it under `SR_DETERMINISTIC_CLOCK=1`
  (`display-smoke-movie`, below). Under the wall clock it takes host time as any host work does. The
  upscaler uses the match only to choose how to enlarge the picture.

  *When a frame is a movie frame.* The movie covers at least half of the shown 480 x 272 under
  the rule for its route into the GE:
  - *drawn as a texture* (Hot Shots Tennis's opening movie, and LittleBigPlanet's intro as #2111
    describes it): draws since the target was last presented sampled a texture whose upload matched
    a noted picture (same stride and format, and either the texture's first texel is a pixel of the
    picture, or the texture starts with the picture's rows byte for byte, a copy such as Hot Shots
    Tennis makes with its own code before drawing it; the note's rows unchanged), bound as level 0,
    the anisotropic or scaled image, or the host mip chain (Enhanced `mips=on`). Count the union of
    those draw rectangles after clipping to the scissor and display. Overlaps count once and gaps
    between rectangles count zero. Triangles contribute their clipped bounding rectangles, so this
    is a coverage estimate. UI drawn over part of the movie (subtitles, a prompt) keeps its
    coverage. A later draw, line, point or GE block transfer over the whole movie box clears it.
    A primitive the software GE draws instead keeps it;
  - *decoded into a GE target*: the presented target holds a whole noted picture of its stride and
    format, written after the GE's last write to that target and unchanged since; any GE draw or GE
    block transfer after it, even one pixel of UI, leaves the frame to the GE (a CPU copy into VRAM
    outside the picture does not).

  A picture can be converted in strips. The y of `sceMpegAvcCsc`'s range never selects source rows
  (measured, PSP-MPEG-001): the call converts from the top of the planes the YCbCr header points to,
  so a strip lower in the picture is one whose header has its plane pointers moved down. That moved
  pointers give those rows follows from the measured plane layout and from the call reading the planes
  through the header; it was not measured itself, and no title is known to convert in strips. Rows
  right below a held note's, in the decoder's planes and in guest memory alike, of the same decoder and
  up to the picture's height, extend that note, so a picture is one note however many strips it took.
  Calls that move only the range's y write the picture's top rows again and stay separate notes. Under the target rule a GE write between two of its
  strips counts as one after the first, and leaves the frame to the GE.

  A note stops matching when its rows' hash changes (a probabilistic change detector: a CPU, DMA or
  software-GE write over the picture, or the buffer reused, ends it; a GE write held only in the
  GPU's image is not seen, which the target rule covers with its write order and the texture rule by
  never matching a texture served from a target), when a later picture is written over it, when its
  decoder is deleted or released, when eight newer pictures were noted (counted as dropped), and
  when tracking is off.

  *Settled forms.* Each form a picture can reach the screen in is decided one way. When a form cannot
  be told from ordinary graphics by what is read above, it stays a GE frame: a miss leaves today's
  picture, a wrong match would put a menu through a movie upscaler.
  - Movie frames: a picture in strips (above); one decoded through the 0x042 or 0x046 view of VRAM and
    drawn through the same view; a byte-exact copy; a letterboxed one; one with UI over part of it.
  - GE frames: a copy that is converted (a palette format included), scaled, GE-swizzled or partial; a
    16-bit `sceMpegAvcCsc` of less than the picture's height, which leaves gaps between its 32-pixel
    blocks and so is not a picture; a picture
    copied into a render target or sampled from one; a picture read through another VRAM view than it
    was written through; strips whose drawn rectangles cover less than half the frame together (two
    distant strips, the maintainer's rule on #2111).
  - A picture of one colour (a fade to black) is found at its own address and never as a copy: any
    plain texture of its stride and format would match it.
  - Strips of a picture written out of order are separate notes of the eight held. A picture written in
    columns keeps only its last column's note, so it stays a GE frame.

  Known limit: the upscaler enlarges the frame the GE drew. Above render scale 1 the GE has already
  stretched the movie with the game's own filter, and there is less left to enlarge: at 4x a movie on a
  1080p screen is not enlarged at all, so the upscaler does nothing there. Anime4K runs only while its
  doubled picture fits the picture's place.

  Evidence: `gpu-coherence-selftest`'s `movie-texture` and `movie-target` cases present each way
  through the production path, check every way a note stops matching, and compare one frame's guest
  VRAM with tracking on and off; `movie-strip-coverage` checks sparse, overlapping and contiguous
  strips, the half-screen threshold, overlays and framebuffer equality with tracking on and off;
  `movie-forms` checks seventeen strips into a texture and into the target, which rows join a note
  and which do not, a picture whose first strip is black, a reordering view, a black picture, a
  swizzled read and a partial copy; `gpu-mips-selftest`'s `movie` cell draws a
  transformed, linearly filtered movie quad with the mip chain bound and without it;
  `gpu-coherence-selftest-movie-mutant` builds the renderer without the match (both cases must
  fail), with the copy judged by a word-wise hash (the alpha-bit cell must fail), with every strip a
  picture of its own, and with a one-colour picture matched as a copy (`movie-forms` must fail);
  `psmf-media-selftest` checks the notes each HLE writer makes, and that the strips it joins are byte
  for byte the picture a whole conversion makes. `display-smoke-movie` (a local gate
  that needs a Vulkan device; NOT_RUN without one) runs the whole runtime: a guest that converts a
  picture a frame with its own `sceMpegAvcCsc` calls, in seventeen strips, and shows it each way, on the deterministic
  clock, recorded at 960x544 with the upscaler off, `fsr1` and `anime4k`. The three runs are one to
  the guest (registers, scheduler, main RAM, VRAM, calls and results, guest clock, flight events,
  readbacks), the window's and the recording's upscaler each take every movie frame, every recorded
  movie picture changes, Anime4K makes of them what it makes of the same pictures when the CPU
  presents them, a guest that converts each picture whole shows and records the same pictures, and a
  scene with no movie records the same pictures. The same guest on a renderer
  without the match fails for both ways. A run's `GEGPU stats` line (`SR_GPU_STATS`) and its
  shutdown line (`gegpu: movie frames (#2111)`) count movie frames, presents that stayed GE frames
  while a picture was held, and dropped notes. Not measured: a title's own movies (the
  *LittleBigPlanet* and *Hot Shots Tennis* intros #2111 asks for), how the upscaled picture looks on
  them, and the cost of a movie frame at 4K with the window and a recording both upscaling.
- **Forbidden:** Mutating GE display list commands, intercepting guest draw calls to alter gameplay geometry, or feeding host input back into the guest controller state.

### 2.3. Guest Memory and Code Hooks (`guest_memory_code_hook`)

Guest code hooks represent the highest-risk category because they directly alter guest architectural state.

- **Allowed:** Intercepting a symbolic function call (e.g., `title_skip_intro_movie`) to set return register `$v0 = 1` and bypass playback; adjusting game progression flags at verified symbolic lifecycle points.
- **Forbidden:** Specifying raw hex address literals (e.g., `0x08804000`) in hook symbols, capability names or site function names; embedding commercial title binaries, game bytes or patched MIPS machine code inside the package; executing arbitrary unverified host shellcode. A published package may name its sites' addresses in its site map, under the rules of section 5.1.
- **Experimental access:** Section 5.2 permits a separate guest address allowlist and per-frame writes driven by host input.

### 2.4. Save-Data Modification (`save_data_modification`)

Save-data enhancements interface exclusively with the virtual filesystem (`ms0:/PSP/SAVEDATA/`) and the PSP utility savedata subsystem (`sceUtilitySavedata`).

- **Allowed:** Remapping save slots to host profile folders; importing external savedata with checksum recomputation; converting regional save formats.
- **Forbidden:** Hooking active memory during combat or gameplay to simulate infinite inventory or health; altering save data during authentic hardware-oracle test executions.

### 2.5. Camera and Projection Override (`camera_projection_override`)

Camera overrides operate at the 3D projection interface, transforming guest camera matrices before graphics submission.

- **Allowed:** Calculating 21:9 or 32:9 projection matrices from guest 16:9 aspect ratios; providing host mouse/gamepad camera offsets to view matrices.
- **Forbidden:** Altering collision meshes, modifying culling logic without declaring a guest hook, or de-syncing game physics from camera motion.
- **Experimental access:** Section 5.2 permits declared reads and writes of guest camera state, including per-frame writes driven by host input.

### 2.6. Timing and Frame Presentation (`timing_frame_presentation`)

PSP titles commonly lock physics and animation loops to 30 Hz or 60 Hz VBLANK ticks. Enhancing presentation or rescaling frame-counted game logic to run at a true 60 Hz requires strict separation from real-time clocks (see #328):

- **Allowed:** Interpolating host rendering between consecutive guest frames; adjusting presentation swap intervals; multiplying display updates while keeping guest timer tick counts authentic; applying the declarative frame-rate rescale transforms of section 9.2 to verified symbolic sites during an explicit AOT enhancement epoch.
- **Forbidden:** Speeding up the guest real-time clock (`sceKernelGetSystemTime*`, `sceRtc*`, audio hardware sample clocks) to force higher frame rates, which breaks real-time clocks, physics, and audio synchronization. Only frame-counted logic is rescaled; the game's real-time clock stays 100% authentic.
- **Guest memory:** A timing transform writes guest memory only where it replaces, at the same place, a value the stock logic itself stores there, with that value's 60 Hz image (section 9.2, "Guest memory written by a timing transform"). Any other write belongs to section 2.3.
- **RNG Policy for 60 Hz Rescaling:** Frame-rate rescale packages must declare an explicit `rng_policy` (`rescale_probability` or `subtick_30hz`) with its rationale. Under `rescale_probability`, stateless per-update probability thresholds use `probability_per_update_x0.5` ($p_{60} = 0.5\,p_{30}$) so expected events per second remain invariant at 60 Hz, while stateful multi-roll PRNG sequences or coupled physics/particle steps use `gate_30hz` to step on alternate 60 Hz ticks (30 Hz cadence) without altering PRNG state evolution.

#### Future study only — a cycle-exact host loop

The [decision posted on 8 December 2026 UTC](https://github.com/Jstar269/Nakagawa-Recomp/issues/3917#issuecomment-7506289565)
stands. Build nothing until a game needs it. This adds no package kind, hook or switch.
A future proposal would need all of the following.

1. Profile one game and revision. Identify the hot loop by a verified symbolic site and the
   exact instructions, including delay slots. List its entries, exits, possible stops and
   resume PCs, input bounds and cycle count on each path. Only an explicit Ace opt-in
   could select a project-authored host routine for that site.
2. Before the first write or cycle charge, check the site, entry state, entire input, all
   read and write spans and the time to the next possible stop. Check sizes and address
   arithmetic for overflow before forming host pointers. Prove access order for aliases,
   overlap and ring wrap. Rule out unexpected faults, side effects and concurrent changes.
   If any check is uncertain, run the ordinary translated instructions from the untouched
   entry state. Never retry a partly written loop.
3. Prove when control can leave the loop. A pending interrupt, callback or scheduler deadline
   inside it must see exactly the work done up to that instruction. If that cannot be guaranteed
   in advance, use translated code from entry. Charging the total at the end would hide a stop.
4. Run the title's translated loop and the host routine from identical snapshots. Generate random
   inputs with recorded seeds. Include zero and maximum lengths, malformed and truncated
   input, overlap in both directions, ring and address wrap, and deadlines before, inside
   and just after the loop. Check which path ran.
   At every stop, resume and exit compare PC, all registers (including HI/LO, floating-point
   and vector state), ordered accesses, every written byte, all untouched memory, exact guest
   cycles and the order and timing of interrupts, callbacks and wakes. Check refusals too.
5. Repeat the same workload on the same host. Report elapsed time with and without the routine,
   including all checks. Require a repeatable gain and no difference in guest results. Compare
   Authentic generated C and output byte for byte with the unchanged build on the same inputs.
   Its package key and instruction trace must also stay unchanged.

---

## 3. Metadata, Flight Recorder, and Evidence Tracking

Captures, traces, and performance logs must never be mistaken for authentic execution evidence. When enhancement loading lands, every enabled enhancement must be stamped deterministically across all diagnostic channels:

1. **Process Exit and Diagnostics:** The native player and CLI must print visible status indicating that enhanced mode is active, naming the loaded package ID and capabilities.
2. **Flight Recorder (`flight_recorder_schema.json`):** Active enhancement package identifiers and their requested capabilities must be stamped into the recorder manifest header, and any event log recorded under enhanced execution must be tagged as non-authentic. The comparator (`tools/flight_diff.py`) prints MATCH only for two comparable, fully retained captures: differing build identities are reported, never compared, while differing schema/runtime/event-class/trigger coverage or any dropped history is refused as INCOMPARABLE (exit 3) instead of matching (#320).
3. **Bring-Up Reports (`bringup_report.schema.json`):** Public bring-up and stage evidence reports must reject runs performed with enhancements enabled unless explicitly categorized under a separate non-canonical evidence suite.
4. **Crash Dumps and Logs:** Crash reports must include full enhancement provenance, identifying whether the failure occurred within authentic core execution or inside an enhancement hook boundary.

> **Rule:** No test run or performance capture conducted with enhancements enabled may be cited as evidence of authentic PSP hardware conformance or fidelity acceptance.

---

## 4. AOT and Build Cache Invariants (Coordination with #316)

Issue #316 establishes content-addressed private AOT build caches with explicit compatibility epochs (`AotPackageManifest`). Reusing compiled native C chunks safely requires that cache identity reflect all semantic inputs that affect code generation.

Enhancements are governed by the following cache rules:

- **Presentation, asset, and timing enhancements do not invalidate AOT cache:** Because presentation overlays, texture replacements, and swapchain pacing operate entirely at the host runtime layer, they require zero modifications to generated C code. Authentic AOT packages are shared without recompilation.
- **No silent AOT mutation:** An enhancement package can never silently alter the generated C output of a title.
- **Explicit AOT instrumentation epoch:** If an advanced guest hook requires ahead-of-time code generation hooks or stub wrappers, that hook dependency must be explicitly included in the `AotPackageManifest` cache key. An instrumented AOT package produces a distinct cache digest and cannot collide with or replace the authentic baseline package.

---

## 5. Symbolic Capabilities vs. Raw Addresses

A critical design requirement of Nakagawa Recomp is the complete absence of title-specific guest addresses and title-keyed behaviour from generic code (`TITLE_PROFILE_ARCHITECTURE.md`).

Normal packages follow the symbolic rules below. Section 5.2 defines the Experimental lane.

- **Symbolic hook targets and capability names only:** Enhancement packages declare hook points using symbolic function names (e.g., `symbol: "title_init_display"`, `symbol: "stage_load_complete"`) and request capabilities via symbolic names (e.g., `capabilities: ["hud_overlay"]`).
- **Prohibition of raw address literals:** Enhancement package manifests must not contain raw numerical or hexadecimal addresses in hook symbols or capability names. The validator enforces a uniform rejection rule across all forms: 0x-hex (e.g. `0x08804000`), decompiler-style stems (`sub_`, `loc_`, `func_`), bare 6-8 digit hex strings (including all-letter strings like `deadbeef`), and numeric addresses.
- **Resolution via title profile or site map:** Symbolic hook names are resolved to guest addresses through the title's private profile and symbol registry, or through a published package's site map (section 5.1). The generic enhancement runtime operates strictly on resolved symbols; generic code (`src/`, `tools/`) never holds a title's addresses.

### 5.1. Published Site Data

I publish a title's packages as site data, so that a user who builds from source gets the same enhancements as a user of my own builds. A published package is data about one exact executable, not a piece of it. It holds only:

- the disc ID, the disc version and the SHA-256 of the decrypted executable the title profile selects (usually `EBOOT.BIN`) it was made for;
- a site map: each symbolic function name the package uses and its address in that executable;
- each site's change: one of the declared transforms of section 9.2, never code or values;
- for each byte range a site reads or replaces, a digest of the stock bytes, keyed by the executable (below).

It holds no game bytes: no instruction words, data, tables, strings or values copied from the disc, and no patched code. Every symbolic name is project-authored (from a decompilation or named by the project), never taken from the executable's own symbol table. A disc file path and a CSV column name appear only as locators, naming where a data transform applies. A store site that checks the values the game's loader stores publishes only keyed digests of them (`stock_value_digests`, never `stock_values`): when the game stores a value, the runtime digests it, compares, and scales the value it observed, and on a mismatch it stops the run, naming the site. Where a transform's result depends on the stock value (such as twice it), the package publishes the rule, never the result. The same holds for a transform whose rule is built from other stock values (the site references of section 9.2): the package names the sites that pin them, each with its keyed digest, and the values and every factor computed from them are read and computed from the user's executable when the package is built.

**Keyed digests.** A plain SHA-256 of one 32-bit instruction word can be inverted by trying all $2^{32}$ words, so it would publish the word. Every stock digest in a published package is therefore an HMAC-SHA-256 whose key is derived from the whole executable (a different hash from the published executable digest, so that digest does not give the key away). Only someone who holds the executable can compute or check it, and they already have the bytes.

**Exact match, fail closed.** A published package applies only to the executable it names. Before any site is read, build-package refuses it by name when the disc ID differs (`other_disc`: another region or another game), when the disc version differs (`other_revision`), or when the disc ID and version match but the executable digest does not (`modified_executable`: a patched or re-encoded image). A site whose keyed digest does not match refuses the whole package (`site_mismatch`). The build stays authentic, as section 6 requires.

**Why this is publishable.** It is the same practice as decompilation projects that publish symbol maps (function names and addresses for one ROM checksum) and emulator patch and cheat databases that publish addresses and their own replacement values for a named game ID. In each case the game comes only from the user's own copy, and the published file is useless without it.

**Where they live.** Published packages are separate data files in `assets/enhancements/`, one per disc and package, and pass the publication audit's no-game-bytes check before they enter the public tree. That check sees only the file. It refuses any property outside the format, and any string holding an address, an instruction-word-shaped or long hex run, a base64-like run or an escaped byte. It cannot tell a keyed digest from 32 raw bytes, and no pattern check can stop free text encoded on purpose; those are its stated limits. The export command holds the executable and computes every digest from it, so it is what makes each digest a digest, and review covers the text. The check skips a file there whose top-level `status` is `"experimental"`, because an Experimental package (section 5.2) is not site data; it still refuses such a file that also declares `published_package`, and the folder's file-name rule still applies (maintainer decision of 2026-12-07 on [#3534](https://github.com/Jstar269/nakagawa-recomp/pull/3534)). Review and the standalone validator judge what an Experimental package holds.

**How a player gets one.** The source tree, which every release carries beside the player, ships these files, so a published package needs no copying. The player and `build-package --experimental-60hz` look for `<user data>/enhancements/<disc_id>-60hz.json` first and, only when that file does not exist, for the same name in `assets/enhancements/` (section 9.4). A file in the user's data folder always comes first, even one that cannot be used, so a package author can try a new declaration; build-package refuses a shipped file that is not in the published form.

**Files that are not used.** A package that cannot be used never stops the menu or another game. The title's page says
why in its ENHANCEMENTS card (`player_app_title_package_notice`), in any play mode, and the game plays without it unless
its saved Ace asks for it (section 10.5, item 3). A `.json` file in the user's `enhancements` folder whose name starts
with `<disc_id>-` but is not one of the two names the player reads (`-60hz.json`, `-cull.json`) is named there too, and
never opened. A private package's `.symbols.json` is not reported. A file whose name starts with no disc ID of a game in
the library belongs to no page, so nothing reports it.

### 5.2. Experimental Packages

On 2026-12-01 the maintainer decided that improvements outside the normal rules can start as Experimental
while they are brought into scope. The native aiming work tracks the first intended use in
[#1791](https://github.com/Jstar269/nakagawa-recomp/issues/1791).

- **Marking.** Set the top-level `status` to `"experimental"`. Give a non-empty plain-text
  `experimental_reason` that explains which normal rule the package cannot yet meet. Omitting `status`
  gives a normal package. The `experimental` flag in section 9.10 still controls the 60 FPS release badge.
- **Exact executable.** Set `executable_sha256` to the SHA-256 of the exact decrypted executable the package
  targets. Refuse a mismatch by name before touching any guest state.
- **Declared guest access.** Only Experimental packages in `guest_memory_code_hook` or
  `camera_projection_override` may use `guest_addresses` or write guest memory each frame from host input.
  Each declaration gives an `address` as `0x` and eight lowercase hex digits, a `width` of 1, 2 or 4 bytes,
  an `access` of `read` or `write`, and a one-line `purpose`. Use `frame_input_writes` for full `write`
  declarations driven by host input each frame. Use `guest_addresses` for other declarations. Declare each
  address and access pair once across both lists. Each access must match the declared address, width and
  direction. The address must be naturally aligned (divisible by its width in bytes). The
  complete byte range, including the last byte, must fit in one of these canonical PSP regions:
  RAM `0x08000000`–`0x09ffffff`, VRAM `0x04000000`–`0x041fffff` or scratchpad
  `0x00010000`–`0x00013fff`. The declaration format excludes extended RAM, uncached aliases
  and other mirrors, including VRAM mirrors.
- **Opt-in and evidence.** Experimental packages start off. Wherever the player offers an enable control,
  show **Experimental** and the reason beside it. These packages cannot apply in Authentic mode, in a
  hardware-oracle run or in a correctness run. Results with them enabled cannot support a compatibility
  claim.
- **Declared guest values.** An Experimental package may carry a game-derived guest value that a declared
  access compares with or writes, such as the guest pointer value a declared read is compared against
  (maintainer decision of 2026-12-07 on [#3534](https://github.com/Jstar269/nakagawa-recomp/pull/3534), which
  defines the field). Each value is declared in the package beside the access that uses it.
- **What it never carries.** Executable bytes (instruction words, patched machine code or a copied table),
  game assets, keys, `stock_values` and host code stay out of every package, Experimental or not. The hard
  limits of [`AGENTS.md`](../AGENTS.md#hard-limits) are unchanged.
- **Graduation.** Replace every raw access with a symbolic site and verify its stock-word digest under
  sections 2.3 and 6. The package must satisfy the normal category and site rules before the author removes
  `status`, `experimental_reason` and the Experimental memory fields.

The standalone validator accepts Experimental declarations. The current build and player paths refuse them.
The 60 FPS and culling controls are unavailable when their discovery paths find an Experimental declaration. The
published site-data format in section 5.1 continues to use symbolic sites. A follow-up can apply declared
per-frame writes in `sr_vblank_tick()` in `src/rt/hle_display.c`, after the frame's host input is latched by
`sr_ctrl_sample()`. It must check mode, opt-in, executable and declared access before touching memory.

---

## 6. Fail-Closed Validation and Incompatible Packages

Enhancement packages are declared as versioned JSON manifests adhering to `assets/enhancement_package.schema.json` and validated by the normative hand-written validator in `tools/enhancement_package.py`.

Section 5.2 defines `status`, `experimental_reason`, `guest_addresses` and `frame_input_writes`. The schema
checks their shape, allowed categories and required fields. The validator also checks that each range fits wholly
within one of the canonical regions in section 5.2, that the start address is divisible by the width, and that
each address and access pair is unique. Range and alignment errors name the field and address.

The declaration schema is kept lean and focused on core metadata and capability requests:

- **Required root properties:** `schema_version` (must be 1; 2 is the rescale format of section 9.11, which has its own fields), `id` (package identifier), `display_name`, `version` (semver), `category` (one of the 6 recognized categories), `target_title_id` (title ID or `*`), and `capabilities` (non-empty array of symbolic capability names).
- **Optional root properties:** `experimental` (`true` or `false`; a package without it is experimental, section 9.10), `min_runtime_version` (semver), `hooks` (array of hook objects with `symbol` and `type` only), and—for declarative frame-rate rescale packages (category `timing_frame_presentation`, and the `game_version`, `executable_sha256` and `sites` of a `guest_memory_code_hook` package, section 11.3.6)—`game_version` (exact title version string), `executable_sha256` (64-char lowercase hex SHA-256 of the stock guest ELF), `rng_policy` (`mode` and `reason`), and `sites` (non-empty array of symbolic instruction-site transform descriptors).
- **Symbolic site descriptors (`sites`):** Each site entry declares `id` (site identifier), `function` (symbolic function name, never a raw hex address or `FUN_`/`sub_`/`loc_`/`func_` stem), `insn_offset` (non-negative 4-byte-aligned byte offset inside the function), `stock_digest` (64-char lowercase hex SHA-256 of the expected little-endian stock MIPS instruction word or words), optional `word_count` (the number of words `stock_digest` covers, either `1` (the default) or `2` for a `lui`/`ori` float pair supported by the transform), and `transform` (one of the site transforms of section 9.2). A `gate_30hz_alt` site also declares `alternates`, a list of 1 to 4 distinct function symbols; every other transform refuses that field. A `gate_30hz_alt` site may also declare `follows_gate` (`true`), and it and a `gate_30hz` site on a `jal` may declare `runs_on_press` (`true`) and with it `press_flag_offset` (a byte offset from 0 to 65536), all described in section 9.2; every other transform refuses them, and format version 2 has none of the three. A `clip_x_widen` site (category `guest_memory_code_hook`, section 11.3.6) also declares `clip_register` (`v0` or `v1`) and `clip_offsets` (1 to 4 distinct 16-byte-aligned byte offsets from 0 to 65536); no other transform takes them, and a `guest_memory_code_hook` package takes no other transform in `sites` and carries only `game_version`, `executable_sha256` and `sites` of the timing fields, and with Ace parts at the game's own rate also `ace_parts` and `update_boundary` (section 9.8).
- **Published packages (section 5.1):** a published package adds `published_package` (must be 1), `disc_id`, `disc_version`, `digest_scheme` (`hmac-sha256-executable-key-v1`) and `site_map` (each symbolic name the package uses and its `0x%08x` address, and no other: 4-byte aligned for a name a code site, alternate, ace part site, update boundary or hook uses, otherwise aligned to the largest element type of the data sites that use it), and requires `executable_sha256`. Its stock digests (`stock_digest`, `low_stock_digest`, a data site's `stock_digest`, a data file's `sha256`) are HMAC-SHA-256 under `published_digest_key()`, SHA-256 of a fixed tag and the whole executable. It may not declare `stock_values`: a store site declares `stock_value_digests` instead, the keyed digests (`keyed_stock_value_digest()`) of the tag `stock value`, the site id and each stock value's 32 bits. Codegen embeds the key in the user's own build, and the store-site check (`nk_enh_store`) digests each value the game stores, compares it, and scales the observed value as the builder scales a stock value; a mismatch, or a result outside the f32 or s32 range, stops the run with `ENHANCEMENT_DATA_MISMATCH`, naming the site. `python tools/enhancement_package.py --publish <package> --elf <selected.elf> --base <hex> --disc-id <ID> --disc-version <n.nn> --out <disc_id>-<kind>.json` writes one from a private package and its `.symbols.json`, after checking that it resolves back to the same declaration. Its names come only from that symbol map, and it refuses any name the executable's own symbol table holds. A function without a decompilation name may carry a project-assigned name ending in its own address (`hst_fn_0001ea64`); a name whose 8-hex suffix differs from its site-map address is refused. A published package's `version` has no build metadata and a pre-release tag of at most 16 characters, and its `rng_policy.reason` is at most 1024 characters. Codegen resolves a published package only through `resolve_published_package()`, which refuses `modified_executable` and `site_mismatch`; build-package refuses `other_disc`, `other_revision` and `modified_executable` first, from the disc's PARAM.SFO. `tools/publish_audit.py` (`check_enhancement_packages`) refuses any package outside `assets/enhancements/`, any `.symbols.json`, and any file there, whatever its extension, that is not a valid published package named `<disc id, lowercase>-<kind>.json`. It also refuses a package in which any string or key, outside the digest slots and the site map's addresses, holds an address literal, an 8-hex-digit token delimited by anything but a letter or digit (an instruction word, or an address; a site-map name's own-address suffix is the one exception), a run of more than 8 hex digits, a base64-like run of 32 or more characters, an escaped byte or a control character. A regular-expression gate cannot stop text encoded on purpose: shorter base64 runs, or hex in chunks of 7 digits or fewer, pass it. Bounded fields (`rng_policy.reason` at 1024 characters) limit that, and review covers the rest. The audit checks only a digest's shape: it cannot tell a keyed digest from 32 raw bytes without the executable, so the export command, which computes every digest from the executable, is what makes it a digest.
- **No speculative payloads:** Unimplemented category payloads (`assets`, `presentation`, `timing`, `camera`, `save_data`) remain forbidden in the schema until their respective runtime loaders land.

The package loader and AOT codegen hook (`tools/enhancement_package.py` and `tools/codegen.py`) strictly adhere to fail-closed principles:

1. **Unknown Category or Transform:** Any package specifying an unrecognized category string or site transform is immediately rejected.
2. **Incompatible Schema Version:** Packages whose `schema_version` is neither 1 nor 2 (section 9.11) are rejected with an explicit version error.
3. **Address Literals:** Any hook symbol, capability name, or site `function` containing address literal patterns (`0x...`, `FUN_...`, `sub_...`, `loc_...`, `func_...`, bare 6–8 digit hex strings, or integer addresses) fails validation.
4. **Stock Instruction Digest Verification:** Before any AOT transform is emitted, `verify_and_resolve_sites()` checks `executable_sha256` against the guest ELF and verifies that the stock instruction word(s) at `function + insn_offset` match `stock_digest`. If any site's stock word differs, or if a symbolic function cannot be resolved, the entire package is refused and the build stays authentic. Codegen also refuses the package, before it writes any output, when a verified site is not emitted with its rewrite (for example, its function became an untranslatable stub).
5. **Undeclared Properties:** Extra, unknown, or malformed JSON properties cause validation failure (`additionalProperties: false`).
6. **Fallback to Authentic Baseline:** When an enhancement package fails to load or validate, the runtime and package builder do not crash or attempt a "best guess" partial patch. They refuse the package with a clear diagnostic and preserve 100% authentic execution.

The optional root property `hold_during_media` (boolean) is planned for timing packages (section 11.3.16).
Both format versions reject it today as an unknown property, even when it is `false`.

---

## 7. Project API vs. Third-Party Script Separation

The enhancement architecture enforces a clean boundary between the compiled host runtime and external mod packages:

- **Project-Authored Enhancement API:** Nakagawa provides a structured, type-safe C interface (`src/rt/`) for presentation hooks, texture substitution callbacks, and frame pacing. This API is versioned, reviewed, and compiled as part of the native player.
- **Declarative Mod Packages:** Third-party enhancements are distributed as declarative JSON packages containing metadata, replacement asset files, and symbolic hook points.
- **No Untrusted Scripting Core:** The runtime does not embed a general-purpose scripting engine (such as Lua, Python, or JavaScript) in the core execution path. Untrusted external scripts cannot run arbitrary host code or compromise memory safety.

---

## 8. Implementation Status and First-Proof Fixture

The enhancement subsystem was built in phases, each keeping fidelity intact:

1. **Phase 1: Contract, Schema, and Package Validator (built; #327):**
   - Architectural contract defined in `docs/ENHANCEMENT_CONTRACT.md`.
   - Machine-readable package schema in `assets/enhancement_package.schema.json`.
   - Standalone package validation tooling in `tools/enhancement_package.py`.
   - Comprehensive unit test suite in `tools/test_enhancement_package.py`.
2. **Phase 2: First-Proof Synthetic Presentation Fixture (retired; #1069):**
   - Host presentation ships as Enhanced and Ace *parts* (section 10): project-authored code in the player and
     runtime, with no package and no loader. No native presentation-package loader is planned, so the
     `presentation` payload stays forbidden in the schema.
   - Authentic mode, the default, keeps the guarantee this phase was meant to prove: with every part off, the
     player runs the authentic path (section 10).
3. **Phase 3: Asset Replacement Engine (not built; section 10.12 is a development-only texture replacement):**
   - Texture dumping and replacement interface at the host GPU backend.
   - Streaming replacement audio handler.
4. **Phase 4: High-Refresh Frame Pacing and Declarative 60 Hz Logic Rescaling (built; #328):**
   - Declarative frame-rate rescale package format (`game_version`, `executable_sha256`, `rng_policy`, symbolic `sites` with `stock_digest` and the section 9.2 transforms).
   - Fail-closed loader and stock-word digest verifier in `tools/enhancement_package.py` and `tools/codegen.py`.
   - Separate AOT instrumentation epoch (`aot-enhancement-package-v1`) in `tools/nk_core/package_cache.py`, `tools/title_codegen_plan.py`, and `tools/nk_cli.py`, plus the run-time opt-in (`SR_EXPERIMENTAL_60HZ`, which the launcher sets only for a session with an enhancement package).
   - VBLANK multiplier and display list presentation decoupling.
5. **Phase 5: Symbolic Guest Hook Dispatch and Cache Epochs (#316, closed):**
   - Symbolic hook resolution via private title profiles and instrumented AOT cache keys.

---

## 9. Declarative Frame-Rate Rescale Packages (60 Hz Logic)

### 9.1. Purpose and Invariants

Many PSP titles run a 30 Hz game-logic loop by waiting two VBLANK intervals per update and tune frame-counted durations, steps, decays and per-update probabilities for $\Delta t = 1/30\text{ s}$. A frame-rate rescale package lists the instruction sites that make the loop wait two VBLANKs and the sites whose constants assume $1/30\text{ s}$, so the same logic can run once per VBLANK.

1. **Authentic mode is untouched.** Without `--enhancement-package` (the default), `tools/codegen.py` output and the codegen options in the AOT cache key are byte-identical to a build without this feature. A package build records `enhancement_package_epoch` (`aot-enhancement-package-v1`), the package id and digest in its codegen options, and `nk_cli.py build-package` writes it to its own directory (`packages/<disc_id>-enhanced-<pkg_id>`), never over the authentic package. `build-package` applies a package only when its command names one; it refuses to build while the environment names one on its own (`ENHANCEMENT_PACKAGE`, also through `MAKEFLAGS` or `GNUMAKEFLAGS`, or `--enhancement-package` in `CODEGEN_USER_ARGS`), because the Makefile would apply it.
2. **Off at run time unless opted in.** Every rewritten site is emitted twice: the stock statement and its rewrite. The rewrite runs only when the process starts with `SR_EXPERIMENTAL_60HZ=1`; any other value runs the stock statements, so a package build with the toggle off executes the authentic instruction stream. The player sets it per title through Ace (section 10.5): a title whose mode is `ace` runs its 60 FPS game logic unless its `"title_play"` entry carries `"logic_60": "off"` (section 10.9), and no other mode and no library setting turns it on, so it is off by default. "60 FPS game logic" on the title page, shown for a title that resolves to Ace (or to Enhanced under the session flag below) and has a usable enhancement package or the part saved on, sets the title's mode to `ace` with the part on; turned off, it keeps Ace selected and writes `"logic_60": "off"`. A title that runs it launches its enhanced package with `SR_EXPERIMENTAL_60HZ=1`. A title whose saved part is on while its package is missing or not valid is not launched in its place: its build and launch are refused (`ENHANCEMENT_UNAVAILABLE`) until the player turns the part off on the title's page or puts the package back. Otherwise the player sets `SR_EXPERIMENTAL_60HZ=0`. Authentic and Enhanced prefer an existing stock package. For a game with a usable timing declaration and no separate culling variants, the first build contains both paths. All three modes can use that package. Wider culling keeps its own package selection (section 11.3.6). Started with `--experimental-60hz`, the player turns it on for every title that has an enhancement package and does not resolve to Authentic (section 10.5), for that session only; the flag is never written to the settings file. The `enhancement_60hz_discs` list of earlier development builds is only migration input, read when `"enhanced"` is absent (section 10.9).
3. **No faster guest clock.** System time, RTC and audio sample clocks are untouched. Only the sites the package lists change.
4. **The target rate.** "60" is the nominal label. The guest VBLANK clock is 60000/1001 Hz (`src/rt/sched.c` carries the rational remainder, so the period does not drift) and a package changes how many VBLANKs one main update waits, from two to one (`vblank_wait_2_to_1`). At normal speed the target is therefore one main update per guest VBLANK: 60000/1001, about 59.94 updates per real second, against 30000/1001, about 29.97, for the stock game. These are arithmetic from the clock ratio, not measurements. The rate achieved depends on the host keeping up (item 4 of section 9.5), and the measured figures of section 9.10 are results, not this target.

The build snapshots the selected declaration before computing its package key and generating code.
An enhanced package records a versioned source fingerprint alongside its validated declaration
digest. The player selects the current user or shipped declaration for that title and checks the
fingerprint when it checks library readiness and again before starting the runtime. A combined
timing and culling package checks both. JSON whitespace, member order, and equivalent string escapes
leave the fingerprint unchanged, including equivalent spellings of JSON real numbers within the
player's declaration size limit. A declaration with the same ID and different contents requires
a rebuild. The build also snapshots and records the byte digest of any adjacent symbol map it
uses. Adding, removing or changing that map requires a rebuild. Published declarations resolve
against their own site map. An explicit guest symbol map takes precedence over adjacent files for
private declarations. The builder snapshots its bytes and records their digest in the enhanced AOT
key. The installed package records that build input by digest, and launch continues to check the
selected declaration files without reading unused adjacent maps. An older enhanced package that
lacks the declaration identity needs one rebuild to record it.
Authentic packages have no declaration fingerprint requirement.

### 9.2. Site Transforms

Each `sites` entry names a symbolic `function`, a 4-byte-aligned `insn_offset`, the SHA-256 `stock_digest` of the stock little-endian instruction word, and a `transform`. `plan_site_rewrite()` in `tools/enhancement_package.py` gives each (transform, instruction) pair exactly one rewrite, chosen from the transform and the instruction encoding alone; a pair without one refuses the whole package. A site is one word, or two words (`word_count: 2`) that build a float constant: `lui rt, hi` followed by `ori rt, rt, lo` of the same register. A pair takes one of the scaling transforms below, applied to the whole 32-bit value and rounded to nearest, and both words are rewritten (`plan_float_pair_rewrite()`).

| Transform | Instructions with a defined rewrite | Rewrite |
| --- | --- | --- |
| `vblank_wait_2_to_1` | `addi`/`addiu`/`slti`/`sltiu`/`ori` with immediate 2 | immediate 2 becomes 1 |
| `vblank_wait_test_first` | `jal` to the `sceDisplayWaitVblankStart` import stub, with `counter_site` naming the `vblank_wait_2_to_1` site of the same loop, in a package that declares `update_boundary` | the title's wait loop tests its own compare before its wait, not only after it (section 11.3.2.8). When waits are permitted and the title already counts a delivered VBLANK that satisfies the rewritten compare, the call is skipped, `$v0` is 0, the thread blocks for 1 us so that ready threads of any priority run, as the Ace load part's skip does (section 9.8), and the loop leaves as it would after the wait. Otherwise, and on a second visit in the same logic update (counted at `update_boundary`), the call runs. If waiting is forbidden it returns `CAN_NOT_WAIT` without blocking. The counter is read through the guest accessors. The resolver refuses the site unless, in address order: the delay slot is not a control transfer; the compare follows the `jal` in the same function within 16 words, with no branch, jump or call between the delay slot and the compare; the compare is a `slti` or `sltiu` whose source register is last written in that straight-line code by an `lw` from an absolute address (a `lui` of its base register); the next word is a `beq` or `beql` of the compare's result against `$zero` to a target after it; a branch between that word and its target goes back to the `jal`; and on the taken exit a `sw $zero` clears the same address in the delay slot or within 32 words of the target, before any control transfer. Codegen refuses a `jal` that reaches any other import. The site's evidence shows the rest: that the counter is raised by the title's VBLANK handler and by nothing else, so that each skip uses a VBLANK of its own and the loop never runs more than one update per VBLANK |
| `gate_30hz` | `jal`; accumulating `addiu rt, rt, imm`, `addu`/`subu`/`add`/`sub` with the destination as a source, `add.s`/`sub.s` likewise | the statement runs only on even logic updates (§9.5), so every instance runs on the same alternate updates |
| `gate_30hz_hold` | `jal` | the call runs only on even logic updates, as `gate_30hz`; on a skipped update `f0` takes the value of `f12`. It is for a helper that returns its first float argument advanced by one update (an ease toward a target): a skipped update holds the value, so each 30 Hz value shows for two updates. The resolver refuses the site unless the callee, read from its entry to its `jr $ra` and that delay slot, makes no call, jump or trap, writes no memory, `$ra`, `$sp` or FPU control register, branches only to words up to that `jr $ra`, reads `f12` before it writes it, and writes `f0`: skipping it then drops nothing but its result. The check reads the body in address order, not along each path, and does not look at VFPU registers. The site's evidence shows the rest: that the result is stored back as the value the call advances, and that nothing reads the helper's other outputs |
| `gate_30hz_alt` | `jal`, with `alternates` naming 1 to 4 functions | the gated call keeps its stock instants, and on the updates it skips the named functions run in its place, so work the gated function does every update (a model's pose tick) runs at 60 Hz while the rest of it keeps its 30 Hz cadence. The site keeps its own phase: it makes its alternates only in an update right after one in which it made the stock call, and otherwise the stock call, so the gated function always runs first when it is reached again. On an alternate update each alternate is called in list order with `$a0` as it was at the site after its delay slot and `$ra` set to the site + 8; nothing else is set up. The resolver refuses the site unless: the gated function calls each alternate directly, exactly once on every path that returns, in list order, and passes it its own entry `$a0` (read along every path of its graph; a table switch, `sltiu`, `beq`/`beql` to the out-of-range case, then a `lui`/`addiu` table address loaded with `lw` and `jr`, is followed, and any other jump through a register refuses); after the site, no path of the caller reads `$v0`, `$v1`, `f0`-`f3`, HI or LO before writing it, up to its next call, and a return counts as reading `$v0`, `$v1` and `f0`; no alternate reads `$a1`-`$a3`, `$t0`-`$t3`, `f12`-`f15` or the FPU condition flag as its caller left them, read along every path of the alternate and of each function it calls while one of them may still hold that value, three calls deep, and an alternate that calls through a register while one may refuses; and no function an alternate reaches through direct calls is the gated function, the caller, or a function that holds another gated site. Limits of the check: below the alternate's own body, a call through a register, and a call more than three deep, are taken to read only the arguments their caller set (the PSP ABI); the re-entry check does not follow calls through a register; VFPU registers are not tracked. The site's evidence shows the rest: that the alternates touch no state the skipped work reads or writes in a way that depends on the order (no random rolls, no shared counters), and that the state they read is what the gated function left for them |
| `gate_30hz_store` | `sb`, `sh`, `sw`, `swc1` (word_count 1) whose base is not `$sp` | the store runs only on even logic updates (§9.5); on an odd update the store does not happen, so a field the code advances by one update from what it read (an inline ease, a step toward a target) takes the 30 Hz values, each for two updates, as long as no other writer stores to it in that update. It is for a step with no exact per-update form at 60 Hz, where gating the arithmetic would store a wrong value (a gated `addu` whose destination is the step, not the field). A store through `$sp` writes a stack slot, which does not keep its value from one update to the next, so holding it would expose what another call left there; the resolver refuses it. Limits of the check: it reads the base register only, so a frame store through `$fp` or through a register that holds an `$sp` address is not seen, and it cannot see where the store writes. The site's evidence shows the rest: that the store writes a logic field in main RAM or the scratchpad, not VRAM, a hardware register or a display list; that the stored value is the next value of the same field, computed from what the code read from it this update; that every later reader in the update reads the field back from memory (or is itself gated); and that nothing needs the unheld value. Fields written together (a position and the copy derived from it) are gated together |
| `count_x2` | positive `addi`/`addiu`/`slti`/`sltiu` immediate; `andi` mask $2^n-1$; `lui` of a normal float; `sll`; integer loads; `lwc1`/`swc1`; `sw` (only with `stock_values`, §9.6); `lv.s` (the loaded VFPU register is scaled); single-precision arithmetic and `cvt.s.w`; a unit countdown `addiu rt, rt, -1` | the produced value is doubled (a countdown is gated) |
| `count_x2_even` | `slti`/`sltiu rt, rs, n` with $0 < n \le$ `0x3FFF` and `rt` neither `$zero` nor `rs` | a bound on a counter of logic updates since an event: true while `rs` $< 2n$ and `rs` is even, so the $n$ events of the stock window still happen, one every second update, at the stock instants (`count_x2` would make $2n$ of them, twice as dense). Under `slti` a negative `rs` stays true, as in stock, so an inactive value such as $-1$ keeps its meaning; under `sltiu` it is a large unsigned value, false in both forms. The resolver refuses the site unless `rs` is loaded from memory (`lb`, `lbu`, `lh`, `lhu` or `lw`) within the 16 instructions before the compare, with no branch, jump or call in between, and not in the delay slot of a jump, a call or a branch-likely. The check reads backward in address order and does not see a branch from elsewhere into those instructions. The site's evidence shows the rest: that the stored count advances by one every update |
| `step_x0.5`, `probability_per_update_x0.5` | as `count_x2` except integer loads, plus accumulating `+1`/`-1`/`addu`/`subu` updates | the produced value is halved (exactly, or by gating a unit or register step); `add.s fd, fd, ft` halves the addend `ft` |
| `decay_k_to_1-sqrt(1-k)` | `lui` of a float $k \in (0, 1)$; `lwc1` or `lv.s` of the factor; `mov.s` that copies the factor (section 11.3.2.7) | $k \to 1 - \sqrt{1-k}$, evaluated as $k / (1 + \sqrt{1-k})$ in double so that a small $k$ does not cancel to 0, and rounded to the upper half; after an `lwc1` or `lv.s` the loaded register is mapped at run time, after a `mov.s` only the copy, and a value outside $(0, 1)$ keeps its stock value and is reported once per site (`ENHANCEMENT_FACTOR_KEPT`) |
| `retention_m_to_sqrt(m)` | `lui` of a float $m \in (0, 1)$; `lwc1` or `lv.s` of the factor; `add.s`, `sub.s`, `mul.s` or `div.s` whose result is the factor (such as $1 - cL$); `mov.s` that copies the factor (section 11.3.2.7) | $m \to \sqrt{m}$, rounded to the upper half; after an `lwc1` or `lv.s` as for `decay_k_to_1-sqrt(1-k)`, and likewise after the arithmetic instruction, whose result register is mapped at run time; after a `mov.s` only the copy |
| `accel_x0.25` | `lui` of a float (or a `lui`/`ori` pair) | the per-update acceleration is divided by 4 (two exponent steps on a lone `lui`) |
| `launch_velocity_x0.5` | a `lui`/`ori` float pair with `acceleration_site` | the launch velocity $v_0 \to v_0/2 + g/8$, where $g$ is the stock value of the named `accel_x0.25` site |
| `offset_x2` | `addi`/`addiu` with a nonzero immediate, also when the destination is a source | an additive offset counted in updates (a lookahead, a delay added to a base) doubles: $n \to 2n$ |
| `window_start_x2` | `addi`/`addiu` with an immediate of $-2$ or less | the start of a window that ends one before a per-update counter: $k \to 2k+1$, so the window spans twice as many updates |
| `argument_x2` | the instruction at a function's entry (`insn_offset` 0), with `arguments` naming the registers (`a0`-`a3`, `t0`-`t3`) | a helper that takes durations in updates from every caller doubles them once per call, after its stock entry instruction, which may not write them; a function that branches back to its entry is refused |
| `value_reference` | `lwc1` or `lv.s` of read-only data; a `lui`/`ori` float pair (`word_count: 2`, or a lone `lui` with `low_insn_offset`) | none: the instruction keeps its one stock form. The site pins one stock float, digest-checked like every site, for the site references below. Every such site is read when the package is resolved, referenced or not, and one that pins nothing refuses the package. It takes no `requires` and no `stock_values` |
| `gate_30hz_phase` | `jal`; a single-precision compare (`c.cond.s`) with `odd_phase_condition`; `lwc1` or `lv.s` of a value; each with `phase_time` (a `register`, `s0`-`s7`, and a 4-byte-aligned `offset`) and `step_site` | the site keeps the stock instants of one state, counted on that state's own time: the float $t$ at `offset` from the register, read through the guest accessors when the site runs (for a call, after its delay slot). The state's time is the guest's own float32 sum: zero when the state is entered, then $t \leftarrow \mathrm{fl}(t + h/2)$ once per 60 Hz update, $h$ being the stock step. The resolver builds the values of that sum exactly, a few rows for each binade, up to one update before the sum stops advancing (or $2^{31}-1$ updates), and the generated code finds $n$, the number of updates since zero, by matching $t$ against them bit for bit. The rounding error of the sum is therefore part of the model: it cannot move a phase, however long the state lasts. After an even $n$ the stock instruction runs. After an odd $n$ a call is skipped (its delay slot still runs); a compare runs and then the FPU condition flag takes `odd_phase_condition`; a load runs and then its register reads $+0.0$. A $t$ that is not a value of the sum (the time was set or advanced some other way) runs the stock instruction, and the site reports once (`ENHANCEMENT_PHASE_KEPT`); while the time stays off the sum, a gated call or load acts on every update. The value at which the sum stops advancing (after 6 days of state time for a step of 1/60 s) is treated the same way: it repeats on every update from then on, so no count can be read off it. A report says that state's time left its sum, so the phases the site computes for that state afterwards are not to be trusted either until the state is entered again; a tool that accepts a 60 Hz run checks for the line, as for `ENHANCEMENT_DATA_SITE_NOT_REACHED` (§9.6). One case cannot be reported: a time that starts at a non-zero value which happens to lie on the sum is, in every later bit, the time of a state that has run that many updates, so its parity can be the wrong one with no sign of it. Only the evidence that the time is zero when the state is entered excludes it. The resolver refuses the site unless: of the instructions that can run before it, along every path of its function, exactly one writes the register, and no path from the entry reaches the site without running that write (the graph is read as for `gate_30hz_alt`, and calls are taken to preserve `s0`-`s7`); a gated call's delay slot does not write the register; for a call, no path of the caller reads `$v0`, `$v1`, `f0`-`f3`, HI or LO before writing it, up to its next call, a return counting as a read of `$v0`, `$v1` and `f0`, as for `gate_30hz_alt`; for a compare, it is not in a delay slot, and a `bc1f` or `bc1t` (or their likely forms) follows within 4 instructions, with no call, jump, other branch, other compare or `ctc1` in between. A gated load needs neither of those, because the call it feeds always runs; it is refused when it is the load of the state's own time (the gate would zero what it counts; the time load is matched by its base register, so a load of the time through a copy of that register is the site's evidence), and when the title stores the gated register before overwriting it: read forward from the load to the first branch, jump or call and its delay slot, 16 instructions at most, a `swc1` of a gated FPU register, an `sv.s` of a gated VFPU register, or a store of a general register that an `mfc1` or `mfv` copied it to refuses, since that store would write a zero the stock code never stores. Copies through other FPU or VFPU registers and an `sv.q` are not followed, and VFPU registers are not otherwise tracked. The site's evidence shows the rest: that the field is the state's time, zero when the state is entered and advanced by the step once per update, after the site has run in that update (a state whose time advances before the site reads the other parity, and this transform does not fit it); that the step is fixed; for a call, that it is a per-update effect with no step in it; for a load, that the value only scales such an effect, so that zero makes it nothing ($v + 0 \cdot k$ is $v$ in every bit, except that a $-0.0$ becomes $+0.0$); for a compare, that `odd_phase_condition` is its no-event direction, and that its threshold is not within float32 rounding of a whole number of stock steps (the 60 Hz sum and the stock sum differ in their last bits, so such a threshold could pass one stock step apart) |
| `velocity_source_x_kappa` | `lwc1`; `lv.s`; `lv.q`; `swc1` (which may declare `stock_values`, §9.6); each with `damping_site` and `damping_step_site` | a source of velocity change (an acceleration, the size of an impulse) is multiplied by $\kappa$ (below), in double, and rounded to single precision once: after an `lwc1` or `lv.s` the loaded register, after an `lv.q` each of the four loaded lanes; a `swc1` stores the scaled copy. An `lv.q` site in a delay slot is refused. The site's evidence shows that every lane an `lv.q` loads is such a source or zero |
| `launch_from_rest_60hz` | `jal`, with `velocity_offset` (4-byte-aligned), `gravity_axis` (0 or 1), `gravity_site`, `damping_site`, `damping_step_site` and `step_site`, in a package that names the capability `launch_velocity_write` | the stock call runs unchanged. Before it, `$a0` as the site passes it (after the delay slot) and the float of the other axis are taken. After it, of the two floats at `velocity_offset` and `velocity_offset + 4` from that `$a0`: the one `gravity_axis` names becomes $\kappa v + q g$ (below), the image of a velocity set from rest; the other becomes $b + \kappa (v - b)$, $b$ being its value before the call, so only what the call changed is scaled, a velocity the body already carried is never scaled, and a float the call left unchanged is not written. Each is computed in double as one fused multiply-add and rounded to single precision once. They are read and written through the guest accessors, so a bad pointer faults as the guest's own access would. The resolver refuses the site unless the function it calls stores both floats itself, at those offsets from its entry `$a0`, on every path that returns (copies of `$a0` are followed as for `gate_30hz_alt`; a store made by a function the callee calls does not count). The runtime counts the calls made and the maps applied; when a call is not followed by its map (the callee did not return in the same host frame, or a guest access of the map faulted) the velocity keeps what the call left, and the end of the run names the site (`ENHANCEMENT_LAUNCH_NOT_MAPPED`). The site's evidence shows the rest: that `$a0` is the body and the offset its velocity; that gravity acts on that axis only and the body takes the damping the sites name; that the body is at rest along gravity when the site runs, so that its velocity there is its support's and not an image (a launch in flight that is already mapped would add the offset twice); that on the other axis the callee adds to the velocity and what the body carried there is zero or already an image (a carried velocity the title sets directly each update, or a callee that overwrites that float, leaves it off by $(1 - \kappa)$ of the carried value until something sets it again); and that the callee cannot block. A tool that accepts a 60 Hz run checks for `ENHANCEMENT_LAUNCH_NOT_MAPPED` |

**Alternates over a function that holds gates (`follows_gate`).** A `gate_30hz_alt` site keeps a phase of its own, so its stock call can fall on the updates every other gate skips. If the gated function then reaches a gated statement (a `gate_30hz`, `gate_30hz_hold` or `gate_30hz_store` site, or a unit step or countdown whose rewrite is a gate), that statement never runs: a count under it stands still, and whatever waits for the count waits for good. A site whose gated function can reach one, through virtual calls too, declares `"follows_gate": true`. It then makes the stock call on every update a `gate_30hz` runs on, and also in the first update after one in which it was not reached; it makes its alternates in the other updates. A scene that begins on an odd update so begins with two stock calls in a row, one 30 Hz step early. Such a site follows the parity of the run's count, as a plain gate does, so section 9.5's replay checklist applies to it. The resolver follows direct calls only and cannot see a gate below a virtual call: the site's evidence shows which gates the function reaches.

**Gated calls that act on a button press (`runs_on_press`).** A title that computes its button edges once per logic update shows a press in that one update and as a held button after it. A gated function that acts on the edge therefore loses every press whose update its gate skips: about half of them, and all of them while presses come an even number of updates apart. A `gate_30hz` site on a `jal`, or a `gate_30hz_alt` site, whose gated function acts on a press declares `"runs_on_press": true`. The call is then also made on an update the gate would skip when that update handed the title a new button press: a button down in a sample a controller read, peek or latch call returned that was up in the sample handed over before it (for a latch, a press it reports). Of a peek only the newest sample is compared, and a latch that is only peeked reports the same press again until it is read, so in a title that never reads the latch the call would be made in every update until then; the site's evidence shows which of these calls the title uses. Such a call is an extra one: the gate keeps its phase, so the next update runs the call as it would have, and at a `gate_30hz_alt` site the alternates are not called in the update of the press. Each press can so move the gated function's own counts on by one 30 Hz step. With `press_flag_offset`, the call is also made while the byte at that offset from the call's `$a0` is not zero; it is for a flag the title itself sets for one update when a held button repeats, computed outside the gate. The extra call opens this site only: when the plain gates skip that update, every plain gate inside the gated function stays shut, so a press that is handled below one of them is still lost, and such an inner call needs `runs_on_press` of its own. The site's evidence shows that the title reads the controller after the update boundary and before the site, that the gated function acts on a press at most once per press, and which flag, if any, it reads. Sticks are not covered: a stick pushed past a title's threshold is not a press here.

**Damped motion: the two-update image.** A stock update that runs $v \leftarrow (v + g h + I)\,m$, then $x \leftarrow x + v h$, with retention $m = 1 - cL$, has an exact image in two updates of half a step, $w \leftarrow (w + a + I')\,\mu$, then $x \leftarrow x + w h/2$. Writing $v^* = g h m / (1 - m)$ for stock's terminal velocity, the two reach the same $x$ at the end of every pair exactly when $\mu = \sqrt{m}$, $a = \kappa\, g\, h/2$ and $w - v^* = \kappa\,(v - v^*)$, with $\kappa = 2\mu / (1 + \mu)$. Each rule follows. `retention_m_to_sqrt(m)` gives $\mu$. `velocity_source_x_kappa` on the gravity the integrator loads gives $a$, with the step site halved as usual. An impulse in flight scales by $\kappa$ and goes wholly into the first update of its pair, which is what `velocity_source_x_kappa` on its size and `gate_30hz_phase` on its call, or on the load of its size, declare. A velocity that is set from rest, where the map does not hold, becomes $\kappa V + q g$ with $q = h \mu^2 / (1 + \mu)^2$, which is `launch_from_rest_60hz`. The parts go together: without any one of them the pair ends differ by far more than rounding. At the end of a pair the velocity is the image $w$, not stock's $v$, so code that reads the body's velocity in flight sees that.

**When the image is exact, and what "exact" means.** The image holds, for the position and for the velocity as its image, at the end of every pair, when all of the following are true of the title's own integrator, and each site's evidence shows them:

- $m$, $g$ and $h$ are constant through the flight: one damping for the body (not one per material or medium), one gravity, a fixed step;
- each update applies the force, then the damping, then moves by the new velocity;
- a launch, and every impulse, is applied before the integrator, in the first update of a pair;
- nothing clamps the velocity and nothing collides between two pair ends.

"Exact" is what float32 code gives, not what the algebra gives. Every guest operation and every emitted statement rounds to single precision, so at a pair end the 60 Hz position agrees with stock's to rounding, in most bits and not in all. `tools/test_enhancement_package.py` runs the emitted statements through a 90-update flight with a launch and timed impulses, in float32 and bit for bit against a float32 model of these rules. On that model the worst pair-end difference is $3.2 \times 10^{-7}$ of the arc's height along gravity (5 of the 90 pair ends bit-identical) and $4.6 \times 10^{-7}$ of the distance covered on the other axis (6 of 90), and a test that needs no compiler bounds both at $10^{-6}$. Those are that flight's figures. The difference is rounding accumulated over the flight, at most 6 float32 steps of the largest position it reaches, so it is a larger share of a small arc than of a large one. A double-precision model of the same flight agrees to $10^{-12}$; that figure is the algebra's, not the code's.

Where a condition does not hold, the same constants are a first-order approximation, and what a player sees is an arc that is slightly off, not a failure. In a model with a damping of 1.6 % per update: damping applied before the force, 1.0 % of the arc's height; moving by the old velocity (explicit Euler), 1.3 %; an impulse in the second update of its pair, 0.09 %; a clamp on the fall speed, the image is lost at the clamp, 4.9 % over 90 updates. The errors scale with the damping per update. A title whose integrator has another form needs other constants, which these transforms do not declare.

**Landing is not moved to the stock update.** A decision, not an oversight. The flight is stock's at every pair end, but the title tests contact on every 60 Hz update, so a body can touch down on the odd update of a pair, half a stock step (1/60 s) before the update on which stock would have seen it: in the model, for 4 of 8 launch speeds. The landing update, the position along the ground at landing (by up to the horizontal velocity times $h/2$) and the velocity the collision response reads (the image, at a mid-pair instant) then differ from stock's. The samples between pair ends are also points stock never computes: the highest of them can lie up to 0.24 % above stock's highest. No transform here gates contact to pair ends; a title for which the landing update matters needs its own site. For a player: the character can be grounded one 60 Hz update (1/60 s) before stock would have grounded it, so the next jump input can be accepted one update sooner, the landing point shifts by up to the horizontal speed times 1/60 s, and a chain of jumps on a held button runs with a period up to 1/60 s shorter per landing.

**Site references.** $g$, $c$, $L$ and $h$ are stock values, named by `gravity_site`, `damping_site`, `damping_step_site` and `step_site`: each holds the id of another site of the package whose instruction pins one float, as `acceleration_site` does for `launch_velocity_x0.5`.

- **What may be named.** $g$, $c$ and $L$ are named through `value_reference` sites only: a value another transform rescales is not the value the title then uses (with the halved step as $L$, the title would compute $1 - cL/2$ and the retention site would take the root of that). `step_site` may also name the `step_x0.5` site that halves the step, since that site is what makes the 60 Hz step $h/2$. One site pins one quantity: a site named for two of them, in one site or across the package, refuses it.
- **How the value is read.** The site is a `lui`/`ori` pair (or a lone `lui` with `low_insn_offset`), or an `lwc1` or `lv.s` whose base register is a constant: within the 16 instructions before the load, a `lui` of that register and at most one `addiu` or `ori` of it. Delay slots are read as the code they are. A load that is itself a delay slot runs after everything before its branch, jump or call. A conditional branch that is not a likely form is passed, because on the path that falls through to the load its delay slot and the code before it both ran, so a `lui` in that slot counts. Any other transfer ends the scan: after a jump, a call, a branch-likely or a branch that is always taken, the code that follows is not reached with that slot run. The taken path of a branch is checked where the scan can see it: a branch or jump among those 16 instructions whose target lies at or before the load, and whose taken path skips the `lui` or the `addiu`/`ori` (they lie after its delay slot and before its target), would reach the load around the code that builds its address, and refuses. A branch with the `lui` in its own delay slot, or one taken past code that does not build the address, builds it on both paths and is accepted. The check reads backward in address order and does not see a branch from farther away into those instructions, nor a backward branch from after the load into them.
- **Only data the title cannot change.** The word is read from an allocated `PROGBITS` section that is neither writable nor executable. A value in writable data is refused: the title could change it while it runs, and $\kappa$ and $q$ are fixed when the package is built.
- **Nor the package.** A data site (§9.6) whose span covers a word pinned for $g$, $c$ or $L$, or by a `value_reference` no site names, is refused, for the same reason a rewritten site may not be named. The word of the step may be rescaled by a data site, as it may be by its `step_x0.5` site.
- **What is refused.** Any referenced value that is not finite, $cL$ outside $(0, 1)$, and a step whose half is not a positive float32. $\kappa$ and $q$ are computed in double from the stock single-precision values. A package holds none of these numbers, published or not: it holds the rule and the sites.

Nothing ties $\kappa$ and $q$ to the retention the title computes at run time beyond these checks: the retention site maps whatever value in $(0, 1)$ it finds. That the body's retention is always $1 - cL$ with the pinned $c$ and $L$ is the first condition above, and part of the evidence.

**Guest memory written by a timing transform.** Decision of 2026-11-10 (#2366): a transform of this section writes guest memory only where it replaces, at the same place, a value the stock logic itself stores there, with that value's 60 Hz image. Two forms do. A `swc1` or `sw` store site makes the title's own store instruction store the scaled value. `launch_from_rest_60hz` writes after a call, so the resolver proves that the called function stores both floats itself, the package must name the capability `launch_velocity_write` (the validator refuses the site without it), and the transform's section 11.3.2 entry lists every field written. Any other write to guest memory needs a `guest_memory_code_hook` package (section 2.3), as `clip_x_widen` does, and the validator refuses such a transform in a timing package. A transform that only reads guest memory to decide what a site does (`gate_30hz_phase`) is not a write; its entry says what it reads. Its gated load changes a register, not memory, but the title's own instructions could carry that zero into memory: the resolver refuses the store it can see (the gated register, or a general-register copy of it, stored in the straight-line code after the load), and every other use of the gated value is the site's evidence.

**Host arithmetic.** The scale by $\kappa$, the launch map and `sqrtf` run in the host's round-to-nearest, whatever rounding mode the guest has selected, and set no cause or flag bit in FCR31. The launch map's fused multiply-add is one correctly rounded operation where the C library's `fma` is; the rounding to single precision hides nearly every difference.

A semi-implicit Euler motion (`v += g`, then `x += v`, once per update) reaches $x_n = n v_0 + g\,n(n+1)/2$. With $g/4$ per 60 Hz update and $v_0/2 + g/8$ at launch it reaches the same $x$ at every second update, which is what `accel_x0.25` and `launch_velocity_x0.5` declare together. The acceleration site must pin its whole float: a two-word site, or `low_insn_offset` and `low_stock_digest` naming the `ori` that completes a lone `lui` (read, never rewritten). A site with `operand: f64_high` is the `lui` of a double's upper word: `count_x2`, `step_x0.5`, `probability_per_update_x0.5` and `accel_x0.25` step its 11-bit exponent exactly, and other transforms refuse it.

The transforms scale the operand the site produces; they do not guess its role. A constant that multiplies or bounds a random roll (`rand() % 100`, `rand * 100.0f < p`) halves the per-update probability when it is doubled, so its site declares `count_x2`, not `probability_per_update_x0.5`. A `swc1` or `sw` site stores a scaled copy of its register and never writes the register, so a store that faults under `--lle-cpu` leaves it unchanged. A `sw` site is `count_x2` only, must declare `stock_values`, and may not store `$zero` or its own base register.

### 9.3. Random-Number Generator (RNG) Policy

Every frame-rate rescale package declares `rng_policy`. Under `rescale_probability`, single-roll per-update checks keep running every update with their probability halved; stateful multi-roll consumers are gated with `gate_30hz` so they keep their 30 Hz roll order. Under `subtick_30hz`, every roll site is gated.

### 9.4. Building and Running

1. Draft a package for a new title: `python tools/enhancement_package.py --draft <selected.elf> --title-id <library title_id> --out <disc_id>-60hz.json` reads the decrypted executable from the title's package cache and recognises its frame-pacing wait: a VBLANK counter that one routine increments by 1 (it reports whether that routine is registered as a VBLANK sub-interrupt handler, also through one wrapper), that the wait compares with `slti`/`sltiu rX, 2` and clears with `sw zero`; or `sceDisplayWaitVblankStartMulti(2)` and its CB form. Each becomes a `vblank_wait_2_to_1` site, with a `<package>.symbols.json` sidecar that names the routines `draft_fn_<address>`. The routines that call a pacing wait are printed as update-boundary candidates. The draft sets `update_boundary` only when there is exactly one, and that routine must still be confirmed to run once per logic update. Other VBLANK waits, for example two plain `sceDisplayWaitVblankStart` calls per frame, are printed for review, because no transform rewrites them. The draft validates but contains none of the title's frame-counted constants: those still come from the title's own code (sections 9.2 and 9.6).
2. Validate a package: `python tools/enhancement_package.py path/to/pkg-60hz.json`.
3. Build a package build: `python tools/nk_cli.py build-package <DISC_ID> --enhancement-package path/to/pkg-60hz.json` (or `--experimental-60hz` with the package at `<user data>/enhancements/<disc_id>-60hz.json`, the disc ID in lowercase, for example `ulus12345-60hz.json`, else the published package of that name in `assets/enhancements/`, section 5.1), or pass `ENHANCEMENT_PACKAGE=path/to/pkg-60hz.json` to `make`. Codegen resolves function names from the ELF symbol table or a `<package>.symbols.json` sidecar.
4. Run the built executable with `SR_EXPERIMENTAL_60HZ=1` for 60 Hz logic, or without it for the authentic 30 Hz game. The player selects the package from the title's setting (section 9.1, item 2). A title has an enhancement package when `<user data>/enhancements/<disc_id>-60hz.json` (lowercase disc ID), or when that file does not exist the shipped `assets/enhancements/<disc_id>-60hz.json` of the source tree beside the player (the tree it finds `tools/nk_cli.py` in), parses, its `id` matches `^[a-z0-9][a-z0-9._-]{0,63}$` and its `target_title_id` is the title's own; the player reads only those fields and `experimental` (section 9.10), and never forms a path from an id that fails the pattern. With the setting on, the player validates and launches `packages/<disc_id>-enhanced-<pkg_id>` with the same manifest, ABI and identity checks as the authentic package, and the package must record that enhancement package id in its codegen options; the authentic folder must record none. Each package has its own status: when the enhanced package is missing or stale, the title's primary action builds it (`build-package --experimental-60hz`) and nothing launches the authentic package in its place. When the setting is on but the enhancement package is gone, the title neither builds nor plays until it is turned off or the package is restored.

To inspect the timing inputs observed by one native run, use
`python tools/enhancement_package.py --inspect-timing-run <run-log>` with the saved log for a fresh run.
A new package build with a verified disc revision records its generated startup mode (`stock` or
`timing`), disc revision and executable digest. A timing-capable build also records its compiled
declaration ID and digest and the digest of the effective external symbol map, if it used one,
even if its timing switch was off. The existing `symbol_map_sha256` field hashes the explicit
guest map or the adjacent map bytes that supplied the resolved symbols. Published declarations
carry their own map in the hashed declaration, and symbols from the ELF are covered by its digest.
The observation comes from the executing runtime after registration. A missing, ambiguous or
superseded observation reports `unavailable`. This includes older packages without the startup
record, logs that combine several runs, and retained tail-only logs. Older timing records could
omit an effective explicit map's digest, so an absent digest alone leaves that input unknown.
The output identifies local timing inputs. Gameplay speed and peer interoperability need their
own evidence. [Timing identity tracking](https://github.com/Jstar269/Nakagawa-Recomp/issues/3034)

### 9.5. Update Boundary: Gating Counts Logic Updates

A gated statement (a `gate_30hz`, `gate_30hz_hold` or `gate_30hz_store` site, and the unit steps and countdowns whose rewrite is a gate) runs when the number of logic updates begun so far is even. A `gate_30hz_alt` site without `follows_gate` keeps its own phase on the same count instead (section 9.2): it makes its alternates only in an update right after one in which it made the stock call, and otherwise makes the stock call (a second run in the same update repeats that update's choice), so a function reached again after a scene change runs before its alternates. The package says where an update begins with `update_boundary`: a symbolic `function`, a 4-byte-aligned `insn_offset` and the `stock_digest` of one instruction that runs exactly once per logic update, usually the first instruction of the title's per-frame body. While `SR_EXPERIMENTAL_60HZ=1`, that instruction first advances the counter `nk_enhancement_updates` and then runs its stock statement unchanged; with the toggle off nothing is counted. A `gate_30hz_phase` site does not use this count and needs no `update_boundary`: its phase is the number of updates its own state has run, read off that state's time (section 9.2), which starts with the state and stops while the state does, whatever the parity of the update the state was entered on.

1. **Required when anything gates.** The validator refuses a package with a `gate_30hz`, `gate_30hz_hold`, `gate_30hz_alt` or `gate_30hz_store` site and no `update_boundary`, and codegen refuses one whose planned rewrites include any gate without it.
2. **Verified like a site.** The boundary's function resolves and its stock word is checked against `stock_digest` the same way, fail-closed. It may not be a control transfer or a rewritten site, and a package whose boundary is never emitted is refused like an unemitted site.
3. **Correct under frame drops.** The count advances once per update however many display VBLANKs that update takes, so gated statements keep alternating when an update overruns a VBLANK or a stock two-VBLANK wait still runs. `tools/test_enhancement_package.py` compiles the generated gate and runs updates of one to three VBLANKs to check it.
4. **Slowdown is reported.** When logic runs below 60 updates per second, each per-update step stays halved and the game plays slower than the original. For example, in Hot Shots Tennis a 17 ms update starting at a VBLANK crosses one edge. Waiting before testing the counter takes it to the second edge (about 33.4 ms). Package 16.0.0-pre1 tests first (`vblank_wait_test_first`, section 9.2). With waits permitted, it skips the wait if the title's counter already shows the edge. If delivery is pending and the counter is zero, the ordinary wait takes it to the second edge (section 11.3.2.8). The generated start-up hands `nk_enhancement_updates` to the runtime (`sr_enhancement_register_updates()`), which counts the updates in each window of 60 guest VBLANKs: about one second at normal speed, less in fast forward. When a host stall credits several VBLANKs at once the window is longer, and its count is scaled to 60. Logic that runs but stays under 57 for three windows in a row is logged as `ENHANCEMENT_LOGIC_SLOWED` and shown in the game window as a red `60 FPS logic: <n>/60 - SLOWED` line, with or without the F3 HUD. A window with no update at all (a load or a pause) clears the count. `<n>` is updates per 60 guest VBLANKs, not per real second: do not quote it as a wall-clock rate.
5. **Why it is declared, not inferred.** A `vblank_wait_2_to_1` site is the compare inside a title's wait loop, which can run several times in one update, so it does not mark where an update begins. The package names the boundary explicitly.

**Checklist: replays.** A title's own replay (a race or a match re-run from recorded input) is checked before a package that gates its logic is released:

- The count is the run's, not the replay's. `nk_enhancement_updates` is a variable of the generated host code, not guest memory, and the attract loop, the menus and the loads before a replay advance it too. A plain gate (`gate_30hz`, `gate_30hz_hold`, `gate_30hz_store`, and the unit steps and countdowns whose rewrite is a gate) follows its parity: a replay that starts after an odd number of updates runs the gated statements on the other half of its updates than a recording that started after an even number, so the state they build from the same input differs, and the replay can drift from what was recorded. The site's evidence shows that the title's recordings and replays start on the same parity, or that the replayed logic does not depend on the phase of its gates; otherwise its sites are moved to a transform that phases itself.
- A `gate_30hz_alt` site without `follows_gate` phases itself on re-entry: after at least one update in which it was not reached, it makes the stock call first, whatever the parity of the count. A `gate_30hz_phase` site counts its own state's time (section 9.2), so a state entered for the replay starts at an even phase.
- `SR_RECORD` and `SR_REPLAY` replay a whole run from a fresh start, so the count starts at zero in both. A recording and its replay are made with the same package and the same `SR_EXPERIMENTAL_60HZ` value.
- `TestReplayAtOddUpdateCount` in `tools/test_enhancement_package.py` compiles the generated gate, boundary count and `gate_30hz_alt` statement and starts a replay after odd and even numbers of updates.
- Once the media hold of section 11.3.16 is implemented, use the same `SR_ENHANCEMENT_MEDIA_HOLD` value for
  recording and replay. The recording header does not bind that value.

**Checklist: logic rates above 60 Hz.** This section declares one rate: one logic update per VBLANK, twice the stock rate. A proposal for more updates per second (for a display above 60 Hz) is a new package format, not a new package (another stock rate is format version 2, section 9.11), and answers each of these first:

- Every transform of section 9.2 scales by a ratio of two (`count_x2`, `step_x0.5`, $\sqrt{m}$, $\kappa$ and $q$ from a two-update image), and a gate runs one update in two (the parity of the count). Another ratio needs its own transforms and a gate that runs one update in $N$.
- `vblank_wait_2_to_1` makes the title wait one VBLANK per update; more than one update per VBLANK needs a new pacing rule. `vblank_wait_test_first` does not change that: it skips a wait only when a VBLANK has already come since the counter was last cleared.
- Item 4's slowdown threshold (57 updates per 60 guest VBLANKs) is written for 60, and so is the HUD line.
- Smooth motion (section 10.6) presents in-between pictures and changes no logic, so it is not a way to a higher logic rate.

**Checklist: gated calls and input.** A gate skips whatever its function does in that update, reading input included. Before a gated call is released, every function it can reach, through virtual calls too, is searched for reads of the title's pad state. One that acts on a button edge, or on a flag that lasts one update, needs `runs_on_press` (section 9.2). One that only reads whether a button is held does not. The same search shows whether the function reaches another gate: a `gate_30hz_alt` site then needs `follows_gate`.

This package format is opt-in; whether a package is experimental is section 9.10.

### 9.6. Data Sites and Data Files

Some frame-counted values are data, not instructions: tables in the executable's initialised data, and parameter files the title reads from its disc. A package rescales them once, when they are loaded, and only while `SR_EXPERIMENTAL_60HZ=1`. The scaling transforms of §9.2 apply (`count_x2`, `step_x0.5`, `probability_per_update_x0.5`, `decay_k_to_1-sqrt(1-k)`, `retention_m_to_sqrt(m)`); an integer value with no exact result, a float outside the range its transform needs, or an overflow refuses the package.

- **`data_sites`** name a symbolic data label (`symbol`, resolved like a site's function), a byte `offset` aligned to the element `type` (`u8`, `s8`, `u16`, `s16`, `u32`, `s32` or `f32`), an element `count`, the SHA-256 `stock_digest` of those bytes and a `transform`. The label's address plus `offset` is aligned to the element type too, or codegen refuses the site. Codegen reads the bytes from an allocated, non-executable `PROGBITS` section (never code or zero-fill), checks the digest and computes the rescaled bytes. The generated start-up (`nk_enhancement_apply_data()`, run from `sr_register_all()` after the executable is loaded and before it runs) compares the loaded bytes with the stock bytes and writes the rescaled ones; any difference stops the run with `ENHANCEMENT_DATA_MISMATCH`.
- **`data_files`** name a disc `path` (plain names separated by `/`, compared without case), the file's `sha256`, a `format` (`csv`), the zero-based `header_row` that names the columns, the `first_data_row`, and `cells`: a `column` by its header name, or a zero-based `column_index` where the header line has no ASCII name for it, optional zero-based data `rows` (all data rows when left out) and a `transform`. Several `cells` entries may name one column when their `rows` do not overlap, so no value is rescaled twice. A cell is a plain decimal number. Its optional `type` (a `data_sites` type) says how the title parses it; without one, a cell with a decimal point is a float and any other an integer. An integer cell stays an integer and must rescale exactly; when the cell gives a `type`, both the stock value and the rescaled value must fit that type, and a cell without a `type` has no range check; a float cell must stay within the float32 range, before and after the rescale; a float cell is read as a float, rescaled, and written as the shortest decimal that reads back to the same float. Build-package passes the title's extracted files (`--enhancement-data-root`); codegen finds the file by path and digest, rewrites it, and embeds the result. At run time `sr_enhancement_file_register()` holds it, and opening that path for reading reads the stock bytes first: matching bytes are served rewritten, with the rewritten size; any other bytes at a registered path stop the run with `ENHANCEMENT_DATA_MISMATCH`. Files on disc are never modified. Only an open by path is served: a title that reads its data through raw UMD sectors or its own archive reader never opens these paths, and their rewrites do not apply. With the other end-of-process reports, however the run ends (their order relative to `COMPAT_PATCH_REPORT` is not fixed), `ENHANCEMENT_DATA_REPORT: served=K/N` counts the registered files that were opened and served, and `ENHANCEMENT_DATA_NOT_SERVED` names each one that never was.

Both are covered by the package digest, so a change to either is a different enhanced build.

A timing declaration can use `sites: []` when it has at least one `data_sites` entry and declares
`rng_policy.mode: unmodified`. The mode means the package authors no RNG transform. It is available
only without instruction rewrite sites, including the optional Short loads part, and forbids
`probability_per_update_x0.5` in data sites and data files. The data span must
have one full file-backed load mapping that agrees with the data section, and no overlapping
allocated section may classify it as code or zero-fill. Real-time RNG behavior and physics still
need measurement at the new rate. Such a package uses the same build and runtime opt-in. The `f32_x3` transform
multiplies a finite `f32` element by three and rounds it to float32. A result outside the finite
float32 range refuses the package. This transform is available only for initialised executable data sites.

#### 9.6.1. Sparse File Patches (`byte_ranges`)

A package of file patches lays its author's own bytes over parts of a disc file and leaves the rest of the file to the
disc ([#3392](https://github.com/Jstar269/nakagawa-recomp/issues/3392)). It suits a translation: a few hundred
kilobytes of text inside a large archive, without a rewritten copy of the archive. The idea was reported from pataport
(GPL-3.0-or-later); this is the project's own implementation. The feature is Experimental: off by default, and with no
switch in the launcher yet (section 11.3.15).

- **The package.** Category `guest_memory_code_hook`, with the capability `disc_file_patch`, the usual `game_version`
  and `executable_sha256`, `sites: []`, no hooks, and `data_files` whose entries are all `byte_ranges` file patches.
  This is a narrow extension of the category: the declared bytes reach the guest only when it reads the file. The
  package takes the build's one code-hook place (section 9.9), alone or beside a timing package.
- **An entry** has an `id`; the file's whole `path` from the disc's root, under `PSP_GAME/USRDIR/`, compared without
  case; `format: "byte_ranges"`; `stock_size`; `sha256`, the digest of the whole stock file; `patched_sha256`, the
  digest of the whole file with the ranges laid over it; and `ranges`, each an `offset` and `bytes_hex` (lowercase).
  Ranges come in rising order. They may touch, never overlap, and never reach past the file's end. Nothing is
  inserted, removed or resized.
- **Limits.** 128 files, 4,096 ranges and 8 MiB of replacement bytes a package, 1 MiB a range, a package file of at
  most 32 MiB, and stock files of 2,147,483,647 bytes, one or all together.
- **No game bytes.** The build reads the user's own copy of the file and refuses a payload that carries the game's
  data: a range that begins or ends with a byte the file already has there, a range that holds eight of them in a row,
  and a payload that holds a copy of 31 or more bytes from anywhere in that file. A window of fewer than four distinct
  values (zeros, spaces) is filler and is not counted as a copy. The check sees that one file and exact copies only:
  bytes taken from another file, or encoded some other way, are for the author and review to rule out.
- **Drafting one.** `python tools/enhancement_package.py --file-patch <stock file> <edited copy> --disc-path
  PSP_GAME/USRDIR/<file> --id <id>` prints the entry, with only the changed bytes in it.
- **Building.** `build-package --code-hook-package <path>` checks the entry against the title's extracted files
  (`--enhancement-data-root`): one file at that path, its size, both digests and the payload rule above. The generated
  code holds the package's bytes and digests, and registers them whatever the launch line says.
- **At start, with `files=patch`.** After the build's registrations and before any guest instruction, the runtime
  finds every file on the disc image, streams it once and checks its size and both digests. All files pass or none is
  patched. [A mod](SETUP.md#mods-your-own-files-in-place-of-the-discs) of one of these files is left out for that
  run, so the bytes checked are the disc's. A refusal names the package, the file and the reason (`ENHANCEMENT_DATA_MISMATCH: package=<id> file=<id>
  reason=<reason>`) and stops the run with status 1: a run that asked for the patches never goes on without them. So
  does a launch line that asks for `files=patch` and is itself refused.
- **What is refused at start:** `file_not_on_disc`, `file_in_several_extents`, `stock_size_mismatch`,
  `stock_sha256_mismatch`, `patched_sha256_mismatch`, `read_failed`, `file_is_a_program` (an ELF, `~PSP` or `~SCE`
  file), `file_is_encrypted` (a PGD file), `file_also_replaced_whole` (by a `csv` entry), `files_share_disc_sectors`
  and `out_of_memory`.
- **Reads.** The bytes are laid over what the runtime reads from the disc image (`iso_set_overlay`,
  [`src/rt/iso.h`](../src/rt/iso.h)), by position in the image. Every route to the file therefore sees the same bytes:
  synchronous, asynchronous and ioctl reads, bytes fetched ahead, raw sector reads, `sce_lbn` extents, fonts and
  movies. Seeks and the file's size are unchanged, and the image itself is never written. An open that finds the file
  outside the disc image (an extracted data root or an archive in its place) stops the run by name.
- **At the end** `FILE_PATCH_REPORT: read=K/N` counts the files whose patched bytes the game read, and
  `FILE_PATCH_NOT_READ` names each other one.
- **Not supported yet:** a published form (section 5.1; both the validator and `--publish` refuse one), files split
  into several extents, and members of an archive the runtime mounts itself. An archive the game opens as one disc
  file works.

#### Load-time store sites

Some titles parse a table from disc at load time and store each field into RAM with its own instruction. Rescaling that store makes every later reader see the rescaled value, once per load, and it stays correct when the title loads again, because each load scales the value being stored. The store is the anchor: declare it as a `swc1` site (`count_x2`, `step_x0.5` or `probability_per_update_x0.5`) or as a `sw` site (`count_x2`), and give it `stock_values`.

- **`stock_values`** is a non-empty list of numbers, the values the loader is expected to store at that instruction. The package refuses a duplicate (after conversion to `f32` for a `swc1` site), a value that is not finite or whose scaled result is not finite, and, for a `sw` site, a value that is not an integer or whose double is outside the `s32` range. A `sw` site without `stock_values` is refused, because exactness and range are proven from the declared values. It is allowed only on `swc1` and `sw` sites.
- **Run time, toggle on.** The generated statement compares the 32-bit pattern of the stored register with the stock values. A value outside the list prints `ENHANCEMENT_DATA_MISMATCH: site <id> at 0x<pc> stores <value> (0x<bits>), not one of the package's stock values; the run stops here` to stderr and exits with status 1. A listed value is stored scaled and counts as one application: the first 16 applications of a site print `ENHANCEMENT_DATA_APPLIED: site <id> at 0x<pc>: <stock> -> <scaled>`, then one line `ENHANCEMENT_DATA_APPLIED: site <id>: later applications are not logged` follows. With the toggle off the statement is the stock one, with no check and no output.
- **A store site that never runs.** With the toggle on, when the process ends, each site with `stock_values` that stored no value prints `ENHANCEMENT_DATA_SITE_NOT_REACHED: site <id> at 0x<pc> stored no value in this run; whatever it should have rescaled stayed stock`: the title filled the field on another path, and its readers saw stock values. A run stopped by `ENHANCEMENT_DATA_MISMATCH` prints only the mismatch. The line is printed at an ordinary exit and on the runtime's `_Exit` paths (the headless end of run, a route failure, a capture exit, an unsupported import, a guest fault), through `sr_at_process_end()` in `src/rt/perf.h`. It is a report and leaves the exit status as it is: those statuses already mean something (a route result, a capture code), and the site may legitimately not have run yet when the run ends early. A tool that accepts a 60 Hz run checks for the line.
- **Choosing the store.** The site must be the last store of the value: after any clamp or range check the title applies to the field, or a scaled value the title clamps afterwards is lost without a line. If a later store cannot be ruled out, keep the scaled values inside the clamp.
- **A scaled value that is also a stock value.** The check compares the stored value with the stock list, so it cannot tell a stock value from an already scaled value that equals another stock value (stock values 30 and 60 with `count_x2`: a re-stored 60 that was a scaled 30 is scaled again to 120). The package is not refused, because one table can hold both v and 2v, but codegen prints `warning: enhancement site <id>: stock value <v> scales to <w>, which is also a stock value; ...` once per such value. The package author checks that no path stores an already scaled value again through that instruction.
- **`requires`** is a non-empty list of site ids, each another site of the package that declares `stock_values`. The site runs its rewrite only after every required site has applied at least once in the run; until then it runs its stock statement, and the first time that happens it prints `ENHANCEMENT_SITE_GATED: site <id> at 0x<pc> runs stock: <required id> has not applied` once. It works for every rewrite kind; on a gated call (`gate_30hz`, `gate_30hz_hold`, `gate_30hz_alt` or `gate_30hz_phase` on a `jal`) the stock statement is the call made on every update, with no alternates, and on a `launch_from_rest_60hz` site it is the call with no map after it. The package refuses an unknown id, the site's own id, a duplicate, an id that names a data site or data file, and a required site that itself declares `requires`.
- **"In the run" means the process.** Application counts and the gate are kept for the life of the process, including after an in-process `LoadExec`: a site that applied before it still counts as applied.

### 9.7. Side-by-Side Timing Check

A package is right when the enhanced game does in each second what the authentic game does in that second. The check compares two runs of the same input route, sampled with `SR_SAMPLE_SPEC` ([sampling guest state per vblank](DEBUGGING.md#sampling-guest-state-per-vblank)): one of the authentic build, one of the enhanced build with `SR_EXPERIMENTAL_60HZ=1`. The spec must sample the title's logic-update counter; it may also sample a word that names the game phase (a mode or screen) and the values whose changes are the events to compare.

```text
python tools/enhancement_package.py --compare-rates stock/samples.csv enhanced/samples.csv \
    --phase mode --event count:points --event change:ai_choice --event lcg:seed:<A>:<C>=2 --json report.json
```

1. **Game time, not host time.** Each run's game time is its logic updates divided by its nominal rate (`--stock-hz 30`, `--enhanced-hz 60`). An enhanced run that falls below 60 updates per second still plays every update in half the game time, so its event rates stay comparable on a loaded host. The wall-clock rate is reported per phase as well, and a phase under 57 updates per second is marked `SLOWED` (the threshold of §9.5, item 4).
2. **Events.** `count:COL` sums the increases of a counter; `change:COL` counts the samples whose value differs from the one before; `lcg:COL:A:C[:BITS]` counts the steps a linear congruential generator $x' = (Ax + C) \bmod 2^{\text{BITS}}$ took between two samples, searching at most `--lcg-limit` steps (4096) and reporting a pair it cannot join as unresolved. A game that sets a new seed (at every point of a match, for example) leaves such pairs in both runs: `reseed:COL:A:C[:BITS]` with the same generator counts them as an event of their own, judged like any other, and they no longer count as unresolved. `=RATIO` gives the expected enhanced/stock rate per game second, 1 unless given: under `rescale_probability` (§9.3) a generator rolled once per update advances twice as often, so its expected ratio is 2, while the events its rolls decide keep the ratio 1.
3. **A verdict from the counts.** For each event, the enhanced share of the two runs' events is binomial for a given true ratio; the 99 % Wilson interval of that share gives an interval for the ratio. `PASS` means the expected ratio lies inside it, `FAIL` that it does not. With fewer than 20 events in the two runs together the event is `NOT_JUDGED`: a rare event is not a pass. Many events come in bursts: a game rolls a generator in every update while a character stands, and not while it runs, so a few longer waits move the count by hundreds. The tool therefore splits the authentic run into blocks of 10 s of game time and measures how much more the count varies from block to block than independent events would (`spread`, at least 1). The enhanced run is allowed the same bursts at the expected ratio and no more, because bursts of its own may be the fault the check looks for. The interval and the minimum of 20 take the counts as that many times fewer events. An expected ratio that only this wider interval holds is a `PASS` when the interval stays clear of half and twice that ratio, and `NOT_JUDGED` when it reaches one of them: the run could not have found a rate that wrong. With enough events, a ratio that the plain interval holds is always a `PASS`. When its range still reaches half or twice, the line adds `too few events to rule out half or twice the rate`: with fewer than about 60 events in the two runs together (80 at an expected ratio of 2), a package that is wrong by exactly that much passes too. Then use a `--phase` in which the event comes more evenly, or a longer route. A run of less than about 100 s has too few blocks for a good spread, and a right package with uneven events fails there more often than 1 time in 100. The enhanced run's own spread is printed when it is above the allowed one by more than chance gives with that many blocks (99 %), and changes no verdict: it shows events that come at the right rate but at the wrong times. Scripted events that come at fixed times vary less than independent ones, so for them the interval is wider than it needs to be and can pass a small difference it could have caught.
4. **Per phase.** With `--phase`, each phase is judged as well as the whole run, and a `FAIL` in any phase fails the run: a phase whose rate is wrong must not be hidden by the totals. A phase with too few events to judge adds them to the whole run and is listed as not judged. A phase that runs logic in one run only means the runs did not follow the same route, and makes the result `INCOMPLETE`; a phase that runs no logic (a loading screen) has no game time and may appear in one run only.
5. **The captures.** The sampler can write one vblank twice: a row that repeats the previous row exactly is skipped and counted. Anything else that would lose time refuses the file (exit 1): a vblank that is not an integer, does not increase, or repeats with different values; a row without the updates counter; a cell that is not an integer in a counted column. An empty event cell (a value the spec could not read, such as a pointer chain before its object exists) leaves that step out of the event's count and out of its game time, and the number of such steps is reported. The shorter run must cover at least `--min-coverage` (0.9) of the longer run's game time, or the result is `INCOMPLETE`: a truncated capture is not a pass.
6. **Exit status.** 1 when an event fails in the whole run or in any phase, an LCG step is unresolved, or an input is refused (with a `rates: FAIL:` line naming it); 2 (`INCOMPLETE`) when an event is not judged over the whole run, no event is given, a phase is `SLOWED` or in one run only, or the coverage is too low; 0 otherwise. Each phase's events are also printed for diagnosis, and `--json` writes the measurements and the report.

Sample specs and routes name guest addresses, so they stay private with the package; the check itself is generic.

### 9.8. Ace Parts (`ace_parts`)

A timing package or a version 1 `guest_memory_code_hook` package can carry Ace parts for one game.
Each part has its own switch, separate from 60 FPS game logic (section 10).

```json
"ace_parts": {"load": {"sites": [{"id": "...", "function": "...", "insn_offset": 0, "stock_digest": "...",
                                  "transform": "vblank_wait_skip"}]},
              "soft_shadows": {"textures": [{"id": "...", "texture_digest": "...", "transform": "alpha_edge_soften",
                                             "edge_texels": 2}]}}
```

**At the game's own rate (#3522).** Use `guest_memory_code_hook` and set `target_title_id`,
`game_version` (the exact SFO disc version) and `executable_sha256`. Set `sites` to `[]` unless
the package also has Wider culling sites (section 9.9). Leave out `rng_policy`, `data_sites` and
`data_files`. Include `update_boundary` exactly when the package has `load`. It guards the waits
without changing the logic rate. A timing package with empty `sites` still cannot carry `load`.

Check with `python tools/enhancement_package.py <file>`, then publish as in section 5.1.
The published `disc_version` must match `game_version`. A package with only shadow textures
has an empty `site_map`. Submit only `assets/enhancements/<lowercase disc id>-ace.json`.
Use section 5.2 for Experimental work.

For now, build the published file as the main `--enhancement-package`. The launcher does not
discover `-ace.json` yet. Beside another package (`--code-hook-package`), codegen refuses a
package with these parts, with culling sites or without.

- **Names.** The part names are a closed list: today `load` (section 11.3.10) and `soft_shadows` (sections 10.23 and
  11.3.13). Any other name refuses the package, as does an empty `ace_parts`, a `load` part with no sites or a
  `soft_shadows` part with no textures.
- **Sites.** Each site has an `id`, a symbolic `function`, a 4-byte-aligned `insn_offset`, the `stock_digest` of one
  stock instruction word, an optional `word_count` that may only be 1, and a `transform` from the parts' own list
  (below). A site resolves and is verified like a `sites` entry (section 9.2), fail-closed, and in a published
  package (section 5.1) its function is in the site map and its digest is keyed, as for `sites`.
- **Textures.** `soft_shadows` holds `textures`, not sites: 1 to 256 entries, each with an `id`, a `texture_digest`,
  the `transform` `alpha_edge_soften` and `edge_texels`, the width of the texture's stock alpha ramp in source
  texels, from 1 to 4. The digest is 64 lowercase hex digits and is always keyed: it is the HMAC-SHA-256 of the
  texture under the executable's stock-digest key (section 5.1), by the match rule of section 10.23, in a private
  package as in a published one. Publishing therefore leaves it as it is, and the published-text check passes it as
  a digest slot while it still checks every other string of the entry. A digest declared twice refuses the package.
  A texture is not in the executable, so the build cannot verify a digest: the renderer matches it at draw time.
- **One namespace.** Site ids and instruction words are shared by `sites`, every part's sites and the
  `update_boundary`; a texture's `id` is in the same id namespace. The validator refuses a duplicate id, an Ace part
  site on a word a `sites` entry (any of its `word_count` words), another part site or the `update_boundary` already
  covers, an Ace part site that declares
  `requires`, and any `requires` that names an Ace part site. It compares words by `function` and `insn_offset` in a
  private declaration, and again by site-map address in a published package (section 5.1), whose site map may give
  one address two names; the publish gate runs the same check. Codegen compares the resolved addresses, whatever
  the names: it refuses a part site whose word is a 60 Hz site's word or the boundary's.
- **Offered where declared.** The part names are also the title's named switches (#4964): the player keeps each
  value per disc, off by default, and it takes effect at the next start. A game in Ace whose own package declares no
  `soft_shadows` part keeps that row on its options page, and the row says it is not available for this game. The Short
  waits choice of Loading speed is offered only where the package declares `load`. Wider culling (section 9.9) follows the
  title's culling package in the same way. The saved value stays and can still be changed.
- **Their own transforms.** The parts' transforms are a set of their own, disjoint from the transforms of section
  9.2: a 60 Hz transform in `ace_parts`, or a part transform in `sites`, is an unknown transform and refuses the
  package. Each part transform is valid in one place only: `vblank_wait_skip` in `load.sites` and
  `alpha_edge_soften` in `soft_shadows.textures`; written anywhere else it refuses the package.
- **Their own switch.** A part site is gated at run time only by its part's `SR_ACE` key (section 10.1), never by
  `SR_EXPERIMENTAL_60HZ` or the update count. With the key off the stock statement runs. A package without
  `ace_parts` generates exactly the code it generated before; with them, the generated C differs only at each part
  site's statement, at the `update_boundary`'s statement, which also calls `nk_ace_load_update()` for the `load`
  part's pacing guard (section 11.3.10), by the `soft_shadows` declaration below, and in the declaration digest,
  which covers `ace_parts` like every other field, so the AOT cache key changes with it.
- **The soft-shadow declaration.** A `soft_shadows` part rewrites no instruction. The generated `sr_register_all`
  hands its textures to the runtime once, before the guest runs and whatever `SR_EXPERIMENTAL_60HZ` says:
  `nk_ace_soft_shadows_declare(key, digests, count, edge_texels)` (`src/rt/ace.h`) with the executable's
  stock-digest key (`enhancement_package.published_digest_key`, derived from the user's own executable, so it lives
  only in their build), the declared digests in order and their edge widths. The runtime uses them only while the
  run's `shadow=soft` is in effect (section 10.23).

| Transform | Instructions with a defined rewrite | Rewrite |
| --- | --- | --- |
| `vblank_wait_skip` | `jal` whose target is the executable's import stub of `sceDisplayWaitVblankStart` (NID `0x984C27E7`); any other target refuses the package | the delay slot runs as stock; the call runs unless the runtime skips it (`nk_ace_load_skip_wait()`), which it does only while the run's `load=fast` is in effect and waits are permitted, that is, where the stock call would block. A skipped call still blocks the thread, for 1 µs, the shortest delay wait the scheduler has (that of `sceKernelDelayThread(1)`), so ready threads of any priority run as during the stock wait, and it leaves `$v0` = 0, the stock function's return there. Where waits are not permitted the stock call runs and returns `CAN_NOT_WAIT`. A package with a `load` part must declare an `update_boundary`, and the site may not be in its function, compared by name, by site-map address in a published package, and by resolved address in codegen. Nothing else about where the site sits is checked: a wait in a caller or a callee of the boundary's function is accepted, and the site's own evidence must show it is reached only while loading (section 11.3.10) |
| `alpha_edge_soften` | none: it names a texture by its keyed digest, not an instruction | none in the generated code; while the run's `shadow=soft` is in effect, the Vulkan GE renderer draws a matching texture from a copy with a softened alpha edge (section 10.23) |

### 9.9. A Code-Hook Package Beside the Timing Package

**Ace at the game's own rate (#3522).** A Wider culling package can stand alone. To submit one,
use schema 1, category `guest_memory_code_hook`, capability `widen_visibility` and symbolic
`clip_x_widen` sites (section 11.3.6). Set `target_title_id`, `game_version` (the disc version)
and `executable_sha256`. Leave out `rng_policy` and `update_boundary`. Check with
`python tools/enhancement_package.py <file>`, then publish as in section 5.1 and submit only
`assets/enhancements/<lowercase disc id>-cull.json`. Use section 5.2 for an Experimental
declaration. The player leaves it off and shows its reason.

The hook and the file patches of section 9.6.1 share one build slot. A file patch cannot offer
Wider culling or carry `ace_parts`. For culling with other parts in one package, see section 9.8.

A build carries one enhancement package and, beside it, at most one `guest_memory_code_hook` package (section 2.3),
so a title's Ace items that change guest memory build together with its 60 FPS game logic. The code-hook package
stays a package of its own: the rule of section 9.2 holds as it is, and a timing package still refuses a code-hook
transform such as `clip_x_widen` (the decision of 2026-11-10, #2366, under "Guest memory written by a timing
transform"). A timing transform writes guest memory only where it replaces a value the title's own logic stores
there; `clip_x_widen` writes the x row of matrices the title built, a value no stock store of that site writes, so
it is a code hook and keeps that category's declaration and checks. The two are joined only in the build, where
each keeps its own category, digest and checks.

- **Naming it.** `build-package` takes `--code-hook-package <path>`, or `--ace-cull`, which reads
  `<user data>/enhancements/<disc_id>-cull.json` (lowercase disc ID), else a published package of that name in
  `assets/enhancements/` (section 5.1). Make takes `ENHANCEMENT_CODE_HOOK_PACKAGE=<path>` beside
  `ENHANCEMENT_PACKAGE`, and codegen `--code-hook-package` beside `--enhancement-package`. An environment that
  names one on its own is refused, as for the enhancement package.
- **Checks.** The code-hook package is validated, matched to the disc, title and executable, and its sites
  resolved and verified as the enhancement package's are. Each of these refuses the build by name, and nothing is
  merged: a second package whose category is not `guest_memory_code_hook`; an enhancement package that is a
  code-hook package too; a code-hook package for another title; a site id both packages use; a code-hook site at
  a word the enhancement package rewrites (a 60 Hz site, an Ace part site or the `update_boundary`) or at the delay
  slot of a rewritten call; a code-hook call whose delay slot is such a word, inside the span the enhancement
  package rewrites; a code-hook site whose rewrite keeps run-time state; a code-hook call to a function that a
  `gate_30hz_alt` site of the enhancement package lists as an alternate (on an alternate update that site calls the
  alternate itself, so the hook would act only on the other updates); and a code-hook package with no sites, unless it holds file patches (section 9.6.1). Codegen
  refuses `--code-hook-package` without `--enhancement-package`.
- **Before the build.** The player finds two of these refusals in the two declarations alone: a site id both packages
  use, and a code-hook site at an instruction that a 60 Hz site, an Ace part site or the `update_boundary` names. It
  compares addresses where both packages have a site map, else function names and offsets. It then selects the timing
  package alone while both are on, and the title's page says why; each package still works without the other. The rest
  needs the game's own instructions, so `build-package` checks it.
- **The build.** The code-hook sites join the site table and are emitted as they would be in a build of that
  package alone; the generated code gains one header line naming the code-hook package's id, version, site count
  and digest; the package's cache key gains its id, its digest and, when it has one, its symbols sidecar's digest.
  A build of a timing package with a code-hook package is `packages/<disc_id>-enhanced-<timing id>+<hook id>` (no
  package id holds a `+`, and the joined name may have at most 64 characters); a code-hook package with no timing
  package is the build's one package, `packages/<disc_id>-enhanced-<hook id>`.
- **Without one** the generated output, the package directory and the cache key are byte-identical to a build
  before this section.

### 9.10. Experimental or Released

A 60 FPS release badge under this section is independent of the package lane in section 5.2.

A package is experimental unless it declares `"experimental": false`; the validator refuses any value other than
`true` or `false`. The player treats a missing or non-boolean value, and a package it cannot use, as experimental.
The flag changes one thing: the title page's ENHANCEMENTS card tags the title's 60 FPS game logic switch
EXPERIMENTAL for an experimental package and OPTIONAL for a released one. The switch keeps its tier (Ace), its
default (off, section 9.1, item 2) and what it runs. The flag is part of the declaration, so it is in the
declaration digest and the AOT cache key like every other field (section 9.8): the next build of the enhanced
package misses the cache once. An enhanced package already built must be rebuilt too: a build records its
declaration's fingerprint, and the player refuses to launch an enhanced package whose recorded fingerprint differs
from the current declaration's (`The selected Ace declaration changed. Rebuild the enhanced package from the
library.`, `nk_launch_validate_runtime_package_for_launch` in `src/core/nk_launch.c`).

Only the maintainer releases a package the project ships in `assets/enhancements/` (section 5.1), by a decision
recorded in an entry for that package under this section, with what was measured and the limits known when it was
released (the entries below). A shipped package that is not released has an entry too. Its Status says
Experimental, and the entry releases nothing: it records what was measured and the limits known for the version
shipped. The player honours `"experimental": false` only in a
package it finds in the source tree's `assets/enhancements/` (section 5.1), never in one from the user's data
folder: a package there, which comes first, still loads and plays but is always shown as experimental, whatever it
declares.

#### 9.10.1. *Hot Shots Tennis* (UCUS98701): `hst.timing.native_60hz`

- **Status.** Released from package 14.0.0-pre1 by the owner's decision of 2026-11-12 (#1732), with the known
  limits below. The release carries to package 15.0.0-pre1 (#2547), which adds four sites to 14.0.0-pre1 and
  changes no other; the coordinator recorded this on 2026-11-13. It carries to package 16.0.0-pre1 (#4274), which
  adds one site to 15.0.0-pre1 and changes no other, and to package 17.0.0-pre1 (#5600, #5612), which adds no site
  and changes two. It is short of the goal #1732 sets, true 60 logic updates a
  second in menus, the title screen and matches.
- **Measured, 14.0.0-pre1** (the side-by-side check of section 9.7, recorded in #2362). Package 14.0.0-pre1
  against the authentic game on a private full-match route (title screen, menus and one full match): 57.2 logic
  updates per game second in the menus (with the boot), 59.9 on the title screen and 57.1 in a match. In that run
  77 % of the match's seconds after its entry load held 57 or more, with short dips (the lowest second 33), so the
  `SLOWED` line of section 9.5, item 4 (three windows in a row under 57) can appear in a match. No compared event
  differed from the authentic game: the point winner, the ball's side and the ball's owner match, and both players'
  random-number seeds advance 1.98 and 2.03 times as often, as `rescale_probability` (section 9.3) expects.
  Shot-type changes were too few to judge, and the tool's overall verdict reads `FAIL` only for reseeds it cannot
  resolve as generator steps, which the authentic run has about as many of (35 against 38). The host was never
  fully idle: the measured run had 43 % mean processor load from other work, and an earlier run at 53 % fell to
  52.7 in the match (`SLOWED`).
- **Measured, 15.0.0-pre1** (recorded in #2547). The package adds four of the eight `gate_30hz_store` sites of
  #2360: the menu cursor ease (S0375) and the float ease of a ticker line (S0386). On private title runs (the
  maintainer's copy), each ease timed from its stored values and the logic-update count: the cursor takes its 7
  values in 12 updates, 0.200 s, as the authentic game does in 6 updates (14.0.0-pre1 took 0.100 s), and a second
  cursor takes 0.167 s in both; the ticker's ease-in takes its 13 values in 24 updates, 0.400 s, in each of 8
  eases, as the authentic game does (14.0.0-pre1 took 0.200 s). A side-by-side check (section 9.7) of a private
  menus-and-match route found no compared event differing from the authentic game (authentic against 60 Hz
  counts: points 18 and 18, point winners 33 and 33, ball side changes 69 and 62, a ratio of 1.13 per game second
  inside its 99 % range of 0.72 to 1.77; both opponents' random-number generators at 1.97 and 2.06 against the
  expected 2), but by the tool's own rules it is not a pass: it covers 79 % of the authentic run's game time,
  under `--min-coverage` (0.9), and logic ran at 46.8 updates a second on a loaded host (`SLOWED`), each of which
  makes it `INCOMPLETE`, and 73 generator steps are unresolved, which makes it exit 1 (`FAIL`). It ran on an
  earlier build of the package that held all eight `gate_30hz_store` sites, not on 15.0.0-pre1; on that private
  route the function of the four sites not shipped never ran.
- **Known limits.** Further sites belong in the next package update: the four `gate_30hz_store` sites of #2360
  that 15.0.0-pre1 does not carry (S0332, a step toward a target, which runs twice as fast at 60 Hz until then; no
  private route reaches the screen that uses it, so its game time is not measured), and five triage rows still
  open (#2362). Also recorded in #2362: when two bounces come 33 ms apart or less, the bounce-effect sites free
  their emitters up to two 60 Hz updates early.
- **Not a limit: the step from the main menu into single player.** This entry used to list it as taking 3.94 s
  longer at 60 Hz than in the authentic game. Measured on 2026-11-14 with 15.0.0-pre1 (recorded in #1732), that
  is an artifact of the private test route, not of the package: the route as it was reproduces it (52 vertical
  blanks in the authentic game, 288 to 292 at 60 Hz), and the same route with a 12-vertical-blank delay after its
  menu checkpoint takes 0.88 s in the authentic game and 0.82 s at 60 Hz.
- **Side-by-side comparison, 15.0.0-pre1.** The [November 14 report in #1732][hst-pre1-comparison] records
  three pairs of authentic and 60 Hz runs on the shipped package, on the side-serve route. The 60 Hz runs
  measured 58.99 to 59.20 logic updates per second on a host with 14 to 20 % background load. None of the
  compared events differed, but the tool returned exit code 1 because it could not resolve 74 to 76
  random-number generator steps in each pair. The comparison ran; it did not pass.
- **Package 16.0.0-pre1** (#4274) adds one site to 15.0.0-pre1 and changes no other: P001_first, the
  `vblank_wait_test_first` site (section 11.3.2.8) of the title's flip wait, whose compare is P001. The rate the
  60 Hz logic can reach is one update per VBLANK, 60000/1001 = 59.94 updates a second; the 57.1 above is measured
  against that. In 15.0.0-pre1 the flip wait is a do-while that waits before it tests the title's VBLANK count, so
  even an update that crossed a VBLANK waits for the next edge. In the 14.0.0-pre1 run above 3.4 % of the match's
  updates took longer than one VBLANK of host time. If each of them cost exactly one extra period, they alone would
  hold the match at about 57.97 updates a second (59.94 / 1.034). The 57.1 measured needs about 5.0 % of updates to
  cost one (59.94 / 57.1 = 1.050), so those waits are part of the shortfall, not all of it.
- **Measured, 16.0.0-pre1** (recorded in #4278). Loaded-host figures: private runs of one match route (the
  maintainer's copy) on a host loaded by other builds, a different load in each run, so not a same-load comparison:
  without the site 31.20 to 34.52 logic updates a second in the match (3 runs), with it 41.90 to 54.47 (3 runs). Every
  run with the site is above every run without it. On a quiet PC (one run, 2026-12-18, `main` at e3a4d3d17,
  the side-serve route) the match ran at a median 59.94 logic updates a second, 59.80 averaged after its first 3 s
  ([measurements](https://github.com/Jstar269/Nakagawa-Recomp/issues/1732#issuecomment-7841694021)). The runs do not show where the rest of the shortfall goes. The site skips the wait only when
  the title's count already shows the VBLANK, that is, once the runtime has delivered it: its VBLANK handler runs at
  a scheduler service point. A VBLANK whose time has passed but that still waits for service is not in the count
  yet. The update then waits, the wait delivers that VBLANK before the thread registers, and the thread waits for
  the next one (`sched_vblank_block`, PSP-DISPLAY-002), as before the site. The runs do not
  separate those updates from updates whose own guest and GE work overran the period. The `PERF_UPDATE_WAITS`
  line ([`DEBUGGING.md`](DEBUGGING.md), #4656) counts each case for a match; no run of the title has recorded it yet.
- **Package 17.0.0-pre1** (#5600, #5612) adds no site to 16.0.0-pre1 and gives options to two gated calls.
  - S1084, the guide who talks to the player outside a match (`gate_30hz_alt`), declares `runs_on_press` and
    `follows_gate`. Before, a CROSS that fell on an update the gate skips was lost, so the greeting after New Game took
    longer than in the authentic game, and with presses at an even interval it could stay up for good. Where the guide
    hands over an item, the window's own count and fades are gated too, and in a scene that began on an odd update they
    never ran: the window stayed frozen and took no press.
  - S0568, the typing of a speech panel (`gate_30hz`), declares `runs_on_press` and, for the panel's own repeat of a
    held button, `press_flag_offset`. It is changed on the evidence of its code. No private run has shown the panel.
- **Measured, 17.0.0-pre1** (recorded in the pull request of #5600). Private runs on the fixed clock
  (`SR_DETERMINISTIC_CLOCK=1`), the same presses in each. From the confirmed name
  to the Single Player menu, with CROSS held for 4, 8 or 16 VBLANKs and repeated every 181, 240 or 241 (one run per
  cell): 1,932 to 1,952 (181), 2,172 (240) and 2,172 to 2,192 VBLANKs (241) in the authentic game, 2,652 to 3,612 with
  16.0.0-pre1, and 1,932, 2,152 to 2,172 and 2,172 with 17.0.0-pre1. With an item window put into the greeting by a
  changed word in memory, the window opens in 46 VBLANKs and closes in 39 (the authentic game: 46 and 38), where
  16.0.0-pre1 never opened it in 3,700. No such window was reached by playing.
- **Not run.** A run on a fully idle host, a measurement of whether 15.0.0-pre1 costs more per update
  than 13.0.0-pre1, and the side-by-side check of section 9.7 on 16.0.0-pre1 and 17.0.0-pre1.

[hst-pre1-comparison]: https://github.com/Jstar269/Nakagawa-Recomp/issues/1732#issuecomment-6883247775

#### 9.10.2. *LittleBigPlanet* (UCUS98744): `lbp.timing.native_60hz`

- **Status.** Experimental: not released. By the owner's decision of 2026-11-14 the project ships it
  without the run on an idle host it was held for (#1931 tracks the package), with the limits below. It declares no `"experimental"` field,
  so its switch is tagged EXPERIMENTAL. It is for disc version 2.00 only: build-package refuses disc version 1.00
  by name (`other_revision`, section 5.1). The version shipped is package 0.5.0-pre10.
- **What it covers.** 80 sites and 3 data sites, every one a transform of section 9.2: the frame pacing (one
  VBLANK for each pass of the main loop) and the game clock (1/60 s for each update); timers counted in updates;
  the intro movies, held at their stock rate; in the physics, damping, the contact and joint gains and the
  rotation step; Sackboy's stick and walk smoothing and the jump's hold boost and launch
  (`velocity_source_x_kappa`, `launch_from_rest_60hz`); the jetpack's pose blends; the glow of fire, gas and
  electricity and the ash of a burning object; the emitter gadget's frame counts; the stick's pan and zoom in
  create mode, the popit cursor and the viewfinder; and a cap on the length of the speech sound. Package
  0.5.0-pre10 adds twelve sites to 0.5.0-pre9 and changes no other: the clock that drives sound modulation
  (S001), the ramp of the screen overlay at the end of each pass (X001, X002), a camera zone's viewfinder pitch,
  yaw and zoom (Q001 to Q003), the camera zoom in create mode and the grid editor's cursor (Q004, Q005), the fade
  of the line from Sackboy to the popit cursor (Q006 to Q008) and the grid editor's tap window (Q009).
- **Measured, 0.5.0-pre9** (recorded in #1931, except the number of jumps and the side-by-side check, which
  are recorded here). On 2026-11-14, on a private route to the start of the first
  story level (the maintainer's copy): three 60 Hz runs and one run of the authentic game, 175 s each. The host
  was not clean: background services kept it 16 to 18 % busy. In the level, about 51 s of each run:
  - a median of 60 logic updates and 60 frames a second in all three runs; update interval 16.7 ms at the median
    and the 95th percentile, 33.4 ms at the 99th;
  - 47, 34 and 39 of about 2,700 updates took two VBLANKs (1.77 %, 1.24 % and 1.44 %; the authentic game: none),
    and they sit in the same two stretches of the game clock in every run (limit 1);
  - host work per frame 12.1, 11.6 and 11.6 ms, against 12.6 ms for the authentic game, so the package adds no
    cost per frame; what it needs is each frame inside 16.7 ms instead of 33.4 ms;
  - game time per update 1/60 s; the jump's apex and air time equal the authentic game's (four jumps in each
    run); no compatibility patch fired, and no line said a site was not applied or kept its stock form;
  - `ENHANCEMENT_LOGIC_SLOWED` (section 9.5, item 4) in two of the three runs, at a load inside the level that
    the authentic game has too, and once at 56 updates a second before the level;
  - the side-by-side check of section 9.7 compared one event, the changes of Sackboy's state word (11 in each
    run, `PASS`), and by the tool's own rules is not a pass: its one phase includes the boot and the loads, under
    57 updates a second, and the shorter run covers 87 % of the longer one's game time, under `--min-coverage`
    (0.9), each of which makes it `INCOMPLETE`.

  Earlier runs, also recorded in #1931: on 2026-11-04, with an earlier version of 42 sites on a host running
  nothing else, a median of 60 updates a second over 500 s, the intro movies as long as the authentic game's to
  the VBLANK, walk distances within 0.7 %, a timed level element at 1.000000 of game time over 378 s, and each
  jump's sound keyed within one VBLANK of the jump; on 2026-11-11, with 0.5.0-pre9, the glow's phase step for
  each update exactly half the authentic game's.
- **Measured, 0.5.0-pre10.** On 2026-11-14, on `6941967fe`, the package was built from the shipped file with
  `build-package UCUS98744 --experimental-60hz` and started through the player: one 60 Hz run and one run of the
  authentic game on the same route, 175 s each. The host was loaded, 51 to 57 % busy with other builds, so this
  run does not show the rate:
  - game time per update 1/60 s; the jump's apex and air time equal the authentic game's (four jumps in each
    run); no compatibility patch fired, and no line said a site was not applied or kept its stock form;
  - S001: the clock that drives sound modulation advanced 16.666 ms for each pass, 1000.0 ms a game second (the
    authentic game: 33.36 ms for each pass, 1000.9 ms a game second, counted outside the load); without the
    site it would advance 2000 ms a game second;
  - the main loop ran a median of 60 passes a second over the whole run, but in the level the logic ran at a
    median of 37 updates a second (`ENHANCEMENT_LOGIC_SLOWED`): host work took 18.6 ms a frame there, and the
    authentic game's took 16.6 ms on the same host, against 12.1 and 12.6 ms in the runs above;
  - the other eleven sites it adds were not reached: the screen overlay never ramped on this route, and the
    route does not open the popit, enter create mode or meet a camera zone.
- **Known limits.**
  1. Two scenes of the first story level do not fit in 16.7 ms on the measuring host: in each, 13 to 23 updates
     take two VBLANKs, so for 0.4 to 0.8 s the game plays at half speed there (section 9.5, item 4).
     They come at the same game time in every run, 26 game seconds apart, so they are the scenes and not the
     host's other work; frames there take 17 to 22 ms of host work against a typical 12 ms. Whether they fit on a
     clean host is not shown.
  2. Gadgets and mechanisms other than the emitter are not surveyed: the rocket, the motor, wobble and sprung
     bolts, the piston, the winch, the elastic, switches, explosives, checkpoints and the rest. One that steps
     or counts once for each update, without the frame time, runs up to twice as fast with the switch on. The
     rocket is expected to push twice as hard (its impulse is applied once for each update); the private route
     meets none of them.
  3. The gameplay camera's follow is expected to lag about 12 % more than in the authentic game at a steady
     walk (worked out from the code, not measured): its gain is built from the frame time at run time, and
     no transform of section 9.2 maps such a gain.
  4. The music's fade when a track stops is expected to take half the authentic game's time (about 0.85 s
     for 1.7 s; from the code, not measured): its step is a negative constant added to a value read in the
     same pass, a form no transform of section 9.2 takes.
  5. Sites checked against the executable only, because no private route reaches them: the emitter gadget's
     eight, the jetpack's seven, the ash of a burning object, and eleven of the twelve that 0.5.0-pre10 adds
     (all but S001). For each of them the stock instruction, its digest and a defined rewrite are proven;
     its game time is not measured.
  6. Not surveyed either: the score counter and the tally at the end of a level, the state machines behind
     saving, the profile and the network prompts, and create mode beyond the popit and the controls named
     above.
  7. With the launch's 60 Hz arc a jump can land one 60 Hz update (1/60 s) before the authentic game's (section
     9.2, "Landing is not moved to the stock update").
- **Not run.** A run on a clean host; a run of 0.5.0-pre10 that holds 60 updates a second in the level; a
  side-by-side check that passes by the tool's rules, with more events than one; any route past the start of
  the first story level, through create mode, or to an emitter, a jetpack or a burning object; disc version
  1.00, which the package refuses.

### 9.11. Format Version 2: Any Stock Rate

Sections 9.1 to 9.10 describe format version 1: one stock rate, an update every two VBLANKs. A title that updates
every three or four VBLANKs (20 or 15 logic updates a second), or at different rates in its menus and in play, needs
another ratio in every transform, so it needs another format
([#3291](https://github.com/Jstar269/Nakagawa-Recomp/issues/3291)). Version 2 is that format.

**What can be built.** `tools/enhancement_package.py` validates and publishes a version 2 declaration (section 5.1),
and `tools/timing_package.py` plans it. A package with one interval is built when each of its sites has a rewrite
at the package's ratio:

| At | Built |
| --- | --- |
| any stock interval from 2 to 8 | `wait_interval`, `count`, `step` (`split` too), `decay`, `retention`, `probability`, `probability_once` and `gate`, on code; the same without the wait and the gate on data sites and in `binary` data files |
| a stock interval of 2, when every site, data site and file has a version 1 form | every transform with a version 1 name in the table below, `csv` data files and `ace_parts`. The package is resolved as its version 1 form, so its generated code is version 1's |

Everything else is refused by name before a site is rewritten: a package with several intervals
(`several_intervals`), and a transform or field without a rewrite at the package's ratio (`not_planned`), such as
`rate_setting` at any ratio or `euler_accel` at a ratio of 4. A resolver of version 1 never reads a version 2 file
(`version_2_not_built`). Nothing in this section is measured on a PSP or on a title; it states what a file may say
and what the generated code does with it.

Version 1 is read exactly as before, and a file is one version or the other: `schema_version` 1 takes the names of
sections 9.2 to 9.8 and refuses every field below, `schema_version` 2 takes the names below and refuses the
version 1 names by name. Any other version is refused with "`schema_version` N is not known to this build (it reads 1
and 2): update Nakagawa Recomp, or ask the package's author for a version 2 file". The shipped packages stay
version 1 files, and a test pins their declaration digest and fingerprint.

**The model.** A package declares each **stock interval** `k`: how many VBLANKs one logic update takes in the
unmodified game, from 1 to 8. With the package on, every update takes one VBLANK (`target_interval` is 1, the only
value), so the ratio of an interval is `R = k`, and version 1 is the case `R = 2`.

| Root field | Required | Meaning |
| --- | --- | --- |
| `schema_version` | yes | `2` |
| `id`, `display_name`, `version`, `target_title_id`, `experimental`, `min_runtime_version`, `game_version`, `executable_sha256` | as version 1 | the same rules; `target_title_id` names one title |
| `category` | yes | `timing_frame_presentation`; the other categories stay version 1 packages |
| `capabilities` | yes | `logic_rescale`, plus `launch_velocity_write` when a `damped_launch` site needs it; no other name |
| `logic` | yes | the intervals, below |
| `rng_policy` | yes | `mode` (`rescale_probability`, `subtick` or `unmodified`) and `reason`. `unmodified` is refused in a package with a `probability`, `probability_once` or gate site or a probability data value |
| `sites` | yes | may be empty beside `data_sites`, as in version 1 |
| `data_sites`, `data_files`, `ace_parts` | no | below |
| `timing_model` | no | `frame_counted` (the default) or `measured_delta` (a title that measures its own time per update) |
| `description` | no | what the package covers and its known limits: plain text, at most 1024 characters |
| `tier` | no | `scaffold`: an authoring start, private only; a published package may not declare it |
| `site_map` | no | names and their `0x%08x` guest addresses as the loader places the module, so that a private package is one file; the `.symbols.json` file beside the package is still read |

**`logic`** has `target_interval`, `intervals` (1 to 8) and, for a title with several intervals in one loop,
`selector` and `boundary`. An interval has an `id`, its `stock_interval`, an optional `boundary` (function,
`insn_offset`, `stock_digest`, as section 9.5), an optional `rescale` (`false` leaves that scene at its stock pace, so
its ratio is 1) and an optional `note`. The validator refuses:

- a `stock_interval` outside 1 to 8, a lone interval with `stock_interval` 1, and a package in which no interval is
  rescaled;
- a `selector` in a package with one interval. A selector is `"wait_argument"`, or a variable (`variable`, `offset`,
  `type` of `u8`, `u16`, `u32` or `s32`, the offset aligned to the type);
- with a selector: no `logic.boundary`, an interval with a boundary of its own, or two intervals with the same
  `stock_interval`;
- without a selector: `logic.boundary`, an interval of several without its own boundary, or two intervals on one
  boundary word;
- one interval with no boundary when a site is a gate or declares `gate_phase` or `split`, or when the package has an
  `ace_parts.load` part;
- a boundary on a word a site rewrites.

**Site transforms.** The names are rate-neutral, because `count_x2` would be false at another ratio.

| Version 2 | Version 1 | Version 2 | Version 1 |
| --- | --- | --- | --- |
| `wait_interval` | `vblank_wait_2_to_1` | `euler_accel` | `accel_x0.25` |
| `count` | `count_x2` | `euler_launch` | `launch_velocity_x0.5` |
| `count_sparse` | `count_x2_even` | `damped_source` | `velocity_source_x_kappa` |
| `offset` | `offset_x2` | `damped_launch` | `launch_from_rest_60hz` |
| `window_start` | `window_start_x2` | `gate` | `gate_30hz` |
| `count_arguments` | `argument_x2` | `gate_hold` | `gate_30hz_hold` |
| `step` | `step_x0.5` | `gate_alt` | `gate_30hz_alt` |
| `probability` | `probability_per_update_x0.5` | `gate_store` | `gate_30hz_store` |
| `decay` | `decay_k_to_1-sqrt(1-k)` | `gate_state_phase` | `gate_30hz_phase` |
| `retention` | `retention_m_to_sqrt(m)` | `value_reference` | `value_reference` |

Three have no version 1 form: `probability_once` (the chance of at least one event per stock update is kept),
`rate_setting` (the title's own rate value) and `interval_select` (a store to the selector variable). `clip_x_widen`
stays a version 1 code-hook transform, and `f32_x3` is a `count` or a `rate_setting` with the stock interval
declared.

A site keeps its version 1 fields (`id`, `function`, `insn_offset`, `stock_digest`, `word_count`, `operand`,
`arguments`, `acceleration_site`, the pinned low word, `stock_values`, `requires`, `alternates`, `follows_gate`,
`runs_on_press`, `press_flag_offset`, `phase_time`, `velocity_offset`, `gravity_axis` and the site references),
checked by the version 1 rules themselves, and takes:

| Field | On | Meaning |
| --- | --- | --- |
| `note` | any site, data site or interval | a label of at most 160 characters |
| `intervals` | every site of a package with several intervals, except `interval_select` | the ids of the intervals the site runs under; a data site names exactly one |
| `stock_intervals` | a site of a package with several intervals | rescaled intervals under which the site runs its stock statement on purpose |
| `gate_phase` | `gate`, `gate_hold`, `gate_alt`, `gate_store`, `count`, `step` | 0 to `R - 1`, 0 by default; another phase needs a `note` |
| `split` | `step`; `rate_setting` with a time in `ms` or `us` | `true` spreads an integer step over the updates of a block |
| `bound` | `count`, `count_arguments`, a `count` data site or cell | `first_at` or `after`: whether the event first holds at the count or after it. Required on `count_arguments`, on a `count` that declares stock values, and on a `count` data site or cell |
| `field_type` | `count`, `rate_setting` | the integer field the value is stored in (`u8` to `s32`) |
| `order` | `euler_launch`, required | `semi_implicit` or `explicit` |
| `role`, `unit`, `rounding` | `rate_setting` | `role` is `vblanks_per_update`, `updates_per_second`, `seconds_per_update` or `step_clamp_min`; the last two take a `unit` of `s`, `ms` or `us`, the first two none; `rounding` is `nearest`, for a time in `ms` or `us`, and never beside `split` |
| `off_phase_condition` | `gate_state_phase` | version 1's `odd_phase_condition` |

An `interval_select` site needs a selector with a variable, names one store, and declares `stock_values` (the
stock intervals its store may write, each one an interval of the package) or, published, `stock_value_digests`.

The validator does not read a site's instruction. Whether a `count` on an immediate needs `bound` and whether an
image fits its field are the planner's checks. The `check` command below makes them without a build.

**The images.** For the ratio `R`:

- A `count` of `n` becomes `R n` when the event first holds at `n` (`first_at`), and `R n + R - 1` when it first
  holds after `n` (`after`), so both happen at the stock instant. A countdown by 1 is a gate.
- A `step` or a `probability` is divided by `R`. An accumulating integer step that has no exact quotient is a gate,
  or, with `split`, adds its share in each update of a block: 2 over 3 updates adds 1, 1, 0. Any other integer that
  does not divide is refused.
- A `decay` `d` becomes `1 - (1 - d)^(1/R)` and a `retention` `m` becomes `m^(1/R)`; `probability_once` uses the
  decay form. A constant is computed exactly and rounded to float32 once. A value the title loads is mapped at run
  time. At 2, 4 and 8 that is repeated square roots, the same on every host. At any other ratio the C library
  computes it, so two hosts can differ in the last bit.
- A gate runs one update in `R`. The boundary counts an update's place in its block, 0 to `R - 1`, and a gated site
  runs in its `gate_phase`. The first update of a run has place 1, as version 1's first update is an odd one, so with
  the default phase 0 a gated site runs in the last of each `R` updates. With `runs_on_press` the call is also made
  in an update that hands the title a new button press, as section 9.2 says, and the phase stays.
- A gate of any kind on an import that reads or drives a clock, the display or audio is refused
  (`gate_on_clock_import`). A clock behind the title's own wrapper function is not seen; the site's evidence has to
  show that there is none.

**Writing a package.** Four commands of `tools/timing_package.py` cover the way from an executable to a checked
package. Each reads the decrypted executable of the author's own copy. Give `--base` with the address the build
loads it at when the executable can be loaded anywhere.

1. `draft <selected.elf> --title-id <title_id> --out <disc_id>-60hz.json` finds the frame-pacing wait for any
   interval from 2 to 8 and writes a package with that interval, the wait and, when exactly one function calls the
   wait, the boundary. It prints what to look at as `review:` lines. When waits of several lengths are found it
   asks for `--stock-interval`.
2. `add <package> --elf <selected.elf> --at <name>+<offset> --id <id> --transform <transform>` adds one site: it
   reads the stock word, fills in its digest and plans the rewrite first, and a site without one is refused and not
   written. `--address` names a function the package does not know yet, `--words 2` takes a `lui`/`ori` pair, and
   `--type` with `--count` adds a data site. No command finds a title's frame-counted constants: that is the
   author's work in the title's code.
3. `check <package> --elf <selected.elf>` plans every site and says what each one becomes, or lists every problem at
   once with the site and the reason. It also checks a published package. A build makes the same checks and two more:
   that each function is one the analyzer knows, and that each site is in code the generator emits.
4. `rates <package> <stock.csv> <enhanced.csv> --event ...` is the comparison of section 9.7 with the stock rate
   taken from the package.

Build and publish it as any package (sections 9.4 and 5.1).

**Data.** A data site takes `count`, `step`, `probability`, `probability_once`, `decay`, `retention`,
`euler_accel` or `rate_setting`, with `note`, `bound`, `intervals`, `role`, `unit` and `rounding` as above. A data
file is `csv` (section 9.6, with version 2 transform names and a `bound` on each `count` cell) or `binary`: `id`,
`path`, `sha256` and `cells` of `offset`, `type`, optional `count` (1 to 256), `transform` and `bound`, each element
aligned to its type and no two cells overlapping. A package with several intervals may not declare `data_files` or
`ace_parts`: neither says yet which interval applies.

**Published form.** Section 5.1 applies unchanged, with these additions: every interval boundary and
`logic.boundary` is keyed like a site; the site map names each boundary's function (4-byte aligned) and the selector
variable (aligned to its type); and a store site's `stock_values` become `stock_value_digests` from the stock bits
alone, with no rewrite planned, so the check that each scaled value fits moves to the build. An inline `site_map`
is the source of the published one and is not part of the resolved declaration.

A `note` and the `description` are labels. In a published package they are checked like every other string, and
also refused when they contain a number of four or more digits, a drive path, a rooted path or `://`. The publish
command, which reads each site's stock word, also refuses a note that states that site's own stock value or the
value the package makes of it, and prints every note and the description for the publisher to read. Notes are part
of the declaration digest, so editing one rebuilds every user's package.

The schema aid `assets/enhancement_package.schema.json` describes both versions: `schema_version` chooses
`$defs/version_1` or `$defs/version_2`. The second holds the names, limits and field rules above that a JSON Schema
can state; rules that compare two places in a file (a site's interval ids, a boundary on a rewritten word, the fit of
a `gate_phase` to its ratio) are the validator's alone. The validator is the authority, and a test keeps the aid's
names, numeric limits and text rules aligned in the hosted Python tests without optional dependencies.
The whole-document check that the aid accepts validator-approved examples needs a Draft 2020-12 engine to
evaluate references and conditional rules. It runs when the optional `jsonschema` package is installed.

Two private files may sit beside a package and are never a package: `<disc_id>-60hz.candidates.json` (sites a tool
proposed) and `<disc_id>-60hz.evidence.json` (the author's evidence for each site). Each takes the package's own file
name, the disc ID in lowercase and the kind (`ucus12345-60hz`), before its ending. The loader refuses a file with
either name, and the publication audit refuses one wherever it is in the tree, in any letter case. A file that only
ends in `.evidence.json` or `.candidates.json` under another name is not a package's file, and neither check judges
it.

### 9.12. Media Hold (Not Yet Admitted)

A game that decodes one picture per update can play a movie twice as fast when its update rate doubles.
The proposed `hold_during_media` flag would restore the stock wait at `vblank_wait_2_to_1` sites alone.
For the timing cost and the tests due before use, see section 11.3.16. No package ships with this flag.

## 10. Play Modes: Authentic, Enhanced and Ace

The player offers three play modes per game (#2055):

- **Authentic:** "The original game, as close to a real PSP as possible." It is the default for a new library.
- **Enhanced:** "The same game, looking, sounding and running better." It turns on the project-authored improvements
  that work for any game: texture filtering, crisp system text, the speed readout, the game badge, widescreen, smooth
  motion, clean pitched sound, finer patches, smooth far textures, sharper enlarging and full 32-bit colour (section
  10.11). A new library starts with texture filtering, crisp system text, the game badge and Automatic loading on.
  A graphics preset sets crisp system text and sharper enlarging, and Ultra also full 32-bit colour (section 10.1); finer
  patches and smooth far textures are in no preset. Each one is a *part* that can be turned off for the library or for
  a single game.
- **Ace:** "Improvements made for this one game." It adds the game's own parts to Enhanced.
  The player offers Ace with a timing package, a Wider culling package or both (section 9.9).
  Each part can be turned off for that game.

The three sentences in quotes are the owner's words of 25 December 2026. A page that says what a mode is uses them as
they are. The owner also approved ", by us or by the community" before the full stop of the Ace sentence, for when
community packs work. Until then no page shows that.

The owner's rules for the modes, of the same day. "Today" says where the code does not keep one yet:

1. **Authentic covers everything:** performance, loading, picture, sound and controls. Nothing with cheats or mods has
   that name.
2. **Enhanced works for every game, and the game itself plays the same.** A part that changes the game's own speed or
   logic is not an Enhanced part. 60 FPS game logic is Ace. *Today* two things in Enhanced change the speed: the
   fast-forward keys (section 10.15), and Loading speed on Automatic, which lets the game's clock run faster during
   silent disc loads (section 10.15.1).
3. **Ace has everything of Enhanced, plus parts for one game.** They may change how it plays, its camera, controls and
   options included. The switches for 60 FPS game logic, Wider culling, Stick dead zone, Short waits and
   Late pad sampling warn about gameplay. Smooth motion is off while 60 FPS game logic runs (section 10.5).
4. **All modes use the same saves.** One made with cheats, or with a part that changes the game, is marked. *Today*
   nothing marks one.
5. **In an online room everybody plays by the same rules.** 60 FPS game logic and cheats are refused there; fast
   forward, Automatic loading and Short waits do nothing (#5841). *Today* two other Ace parts that change what the game
   gets or does, Stick dead zone and Wider culling, are neither refused nor held off.
6. **Every improvement has its own switch, and the running mode is always visible.** *Today* the picture shows the mode
   only in Enhanced and Ace, for 3 seconds at the start, and that badge can be turned off; the pause menu names Enhanced
   and Ace. Authentic shows nothing.

**The goal for Ace packs made by the community** (#4965). A pack holds data and artwork only,
never a program, and no file of the game. It is made for an exact version
of the game and refused by name for any other. Nakagawa shows its author and marks it as made by the community. A part
that changes how the game plays is labelled, and an online room refuses it. A template and a check make one possible for
somebody who does not program.

What each mode may change (#6091):

| What | Authentic | Enhanced | Ace |
| --- | --- | --- | --- |
| The resolution the game is drawn at | Always 1x, 480x272 | 1x to 4x, and 8x (3840x2176) | As Enhanced |
| How the finished picture reaches the window: Scaling, VSync, Game fullscreen, Frame pacing | The player's choice | The player's choice, or the preset's | As Enhanced |
| Parts the game can't notice: Smooth motion, Widescreen, Full 32-bit colour, Supersampling, Sharper enlarging, Crisp system text, Unclipped sound, Speed readout, Game badge, Movie captions | No | Each can be on | As Enhanced |
| Parts the game itself can notice (the list below) | No | Each can be on | As Enhanced, and this game's own |
| The game's own program and files | No | No | Its 60 FPS game logic, Wider culling and patched files, from its package |
| Cheats | Allowed, but the run isn't called Authentic | Allowed | Allowed |
| Mods (`SR_MODS`, #6047; the player has no list of them yet) | As cheats | Allowed | Allowed |
| Saves (rule 4) | The same saves in every mode | The same | The same |

A game can notice a part when it can read back a changed picture or sound, or measure a changed time (section 11.1).
These are all of them:

- **In Enhanced and Ace:** a resolution above 1x, Texture filtering, Clean pitched sound (band-limited sound), Finer
  patches, Smooth far textures, 32-bit depth, Texture scaling, the Smart 2D filter, Texture pack, Loading speed on
  Automatic, and Fast forward speed while fast forward runs.
- **In Ace only:** 60 FPS game logic, Wider culling, Stick dead zone, Short waits, Late pad sampling, Soft shadows,
  Smooth lines and patched game files (`files=patch`, on a launch line written by hand).

A correction that makes every run more like a PSP is no enhancement. It belongs in every mode, Authentic first.

**The name.** A run with cheats on is not called Authentic: its game's page says "With cheats", Discord status leaves
the mode out and the launcher's log says "with cheats, so not Authentic". The Cheats switch decides it, before the
start and without looking for a cheat that fits the game. The game starts as before. A run with mods on isn't called
Authentic either: `SR_MODS` decides it, Discord status leaves the mode out and the log says "with mods, so not
Authentic". No words for the game's page are decided for mods, so its button is just "Play mode" then, with no sentence
under it. `player_run_changes` and `player_app_run_changes` in `src/player/player_state.c` are the one place that knows
what takes the name away. `tools/boot_gate.py` goes by what happened in the run (section 10.4).

The parts are project-authored code in the player and the runtime (section 7), not a package: no loader, no AOT change,
no guest hook. Ace's per-title package is the one exception, and section 9 governs it. The runtime keeps the
development name: `src/rt/ace.h` serves both Enhanced and Ace runs, and the in-game UI is `src/rt/gpu_sdl3vk/ace_ui.h`.
Code identifiers that say `ace` mean "Enhanced or Ace"; every name a player reads says Enhanced or Ace.

### 10.1. The Launch Line

The launcher always exports `SR_ACE`, so an inherited value cannot opt a launch in: `off` for Authentic, or
`v1;tier=enhanced;af=16;text=on;readout=off;notice=on;wide=off;smooth=x2;sas=off;tess=off;twin=off`. `tier` (`enhanced` or `ace`) only names the
run, in the game badge, the pause menu and the stamps; a line without it is an Enhanced run. `mips` (`on` or `off`,
section 10.16), `stick` (the title's stick dead zone, 1 to 126, section 11.3.11), `load` (`auto`, `fast` or `off`,
sections 10.15.1 and 11.3.10), `depth` (`32` or `off`, section 10.20), `ssaa` (`2`, `4` or `off`, section 10.21), `peak` (`limit` or `off`,
section 10.22), `glyphs` (`on` or `off`, sections 10.13 and 11.3.5), `texpack` (`on` or `off`, section 11.3.4),
`shadow` (`soft` or `off`, sections 10.23 and 11.3.13), `texscale` (`2` to `6` or `off`) and `smart2d` (`on` or
`off`, both sections 10.10 and 11.3.3), `files` (`patch` or `off`, section 11.3.15), `captions` (`on` or `off`,
section 10.28), `lines` (`smooth` or `off`, sections 10.29 and 11.3.14), `light` (`pixel` or `off`, sections 10.30 and
11.3.17) and `cull` (`on` or `off`, section 11.3.6) are the other keys a
line may leave out: a missing `mips`, `stick`, `load`, `depth`, `ssaa`, `peak`, `glyphs`, `texpack`, `shadow`,
`texscale`, `smart2d`, `files`, `captions`, `lines`, `light` or
`cull` is off by default, `stick=<counts>`, `load=fast`, `shadow=soft`, `files=patch`, `lines=smooth` and `cull=on` need `tier=ace` (`mips=on`, `depth=32`,
`ssaa=2|4`, `peak=limit`, `glyphs=on`, `texpack=on`, `texscale=2..6`, `smart2d=on` and `light=pixel` do not), the launcher writes
`;mips=on` for an Enhanced or Ace
launch with that part on, `;load=fast`, `;shadow=soft`, `;lines=smooth` and `;cull=on` only for an Ace launch with that part on,
`;depth=32` for an Enhanced or Ace launch with the 32-bit depth part on,
`;ssaa=2` or `;ssaa=4` for an Enhanced or Ace launch with supersampling on (the factor after section 10.21's 4x
guard), `;peak=limit` for an Enhanced or Ace
launch with the Unclipped sound part on, `;glyphs=on` for an Enhanced or Ace launch with the Sharp game text part on
(section 11.3.5), `;texpack=on` for an Enhanced or Ace
launch with the Texture pack part on for a title that has a pack, and `;texscale=<factor>` and `;smart2d=on` for an
Enhanced or Ace launch with the Texture scaling or the Smart 2D filter part on. The Movie captions switch
adds `;captions=on` in either tier, and the Smooth light switch `;light=pixel`. No launcher writes `files` yet: a line that carries it is written by hand. A line writes
them only when on, in that order, `mips` right after `twin`, `shadow` after `texpack` (and after `pad`, below),
`texscale`, `smart2d`, `files` and then `captions` after `shadow`, `lines` and then `light` just before `cull`, and `cull` last, so a line with
them off is the line without them, byte for byte. No environment variable switches a part the line carries:
`SR_GLYPHS`, `SR_TEX_SCALE` and `SR_SMART_2D`, which once did, are retired, and a run started with one of them set to
anything stops at once with a line that names the key (sections 10.10 and 10.13). The launcher exports all three
empty, as it does `SR_TEX_DUMP`, so a game started from the player never inherits one and only a runtime started by
hand is stopped (`test_launch_resolution`). With `texpack=on` the launcher also exports `SR_TEX_REPLACE`, the
title's pack folder or ZIP. For any other line it exports an empty value so an inherited path never reaches
a run. `pad` (`late` or `off`, section 11.3.9) may be left out too: a missing `pad` or `pad=off` is off, `pad=late`
needs `tier=ace`, and the launcher writes `;pad=late` only for an Ace launch with that part on, after `texpack` and
before `shadow` and `cull`. Every
other key is required, in any order, each once; a value for a feature this build does not carry
refuses the line. So does anything else: the run is Authentic and one `ACE_MODE: refused (<reason>)` line says why.
Unset is off. With Enhanced or Ace on, the launcher also exports `SR_ACE_REPORT`, the per-run report under
`<user data>/ace/`. Ace's 60 FPS game logic is not on this line: it selects the title's enhanced package variant
(section 9.4). Nor is sharper enlarging (`"upscale"`, #2122): the launcher exports it as `SR_PRESENT_UPSCALE`, `fsr1`
for an Enhanced or Ace run with the part on, and `off` otherwise, and always `off` for Authentic (section 2.2). The
part's value is the title's own, else the graphics preset's where it sets the part (Medium, Ultra and Handheld on,
Low and High off), else the library's. Crisp text (`text`) and full 32-bit colour (`twin`, section 10.11) are
resolved the same way: every preset turns crisp text on, and Ultra turns full 32-bit colour on while the other
presets leave it to the library.
Sharper movies (`"movie"`, #2111) travels the same way, as `SR_MOVIE_UPSCALE`: `anime4k` or `fsr1` for an
Enhanced or Ace run with the part on, `off` otherwise and always for Authentic. No preset sets it.
Low latency (`"latency"`, section 10.26) travels the same way, as `SR_LOW_LATENCY`: `on` for an Enhanced or Ace run
with the part on, `off` otherwise and always `off` for Authentic. So does HDR output (`"hdr"`, section 10.27), as
`SR_HDR`, the brightness of white or `off`. No preset sets either.

Performance mode (#5339, `docs/PLAYER_UI_DESIGN.md`) comes last: while it is on, every part
`player_performance_part_saving` names is resolved to off, whoever set it, and the session starts at render scale 1x in
every play mode, a title's own scale (section 10.25) included. It turns nothing on and adds no key, so its lines are
ones the player could have chosen by hand.

An Authentic session always gets `SR_RESOLUTION_SCALE=1`, whatever the settings, the game's own `"render_scale"` or the
caller of `nk_launch_start` ask for. `SR_GPU_SCALE`, which the runtime reads first, is taken out of its environment.
So are the developer switches that leave out one of the PSP's drawing steps or the movies, or change the game's memory
or which of its modules start (`k_authentic_drops` in `src/core/nk_launch.c`); a runtime started by hand reads them.
`test_authentic_run_takes_only_what_is_listed` (`tests/native/test_player_state.c`) starts a game with every setting
changed, and again with every variable of `src/rt/env_registry.h` set that isn't of the kind `system` (HOME, PATH and the
like), and fails when one reaches the run without being on its short lists, which give a reason for each. A new setting
or switch fails it until somebody decides. It compares variables, not what is in the files that they name: the
controller settings, the PSP's own settings and the cheat choices can change unseen by it.

A Nakagawa Lite build (#3492; `make LITE_PROFILE=1`, which defines `SR_LITE_PROFILE`) is one game with its settings
fixed when it is built, and no launcher starts it. Before the runtime reads any setting, `ace_lite_profile_apply`
(`src/rt/ace.h`) sets each variable that decides how an Authentic launch plays to the value that launch exports:
`SR_ACE=off` and the other play-mode variables above, the GPU GE (`SR_GPU_GE=1`, which every launch exports), native
resolution and frame rate with vblank pacing on (`SR_NOVBPACE` removed, as a normal launch removes it), both
upscalers off, the retired part switches empty, and online play, cheats and developer mode off. It also clears
`SR_GPU_SCALE`, which the runtime reads before `SR_RESOLUTION_SCALE`, and `SR_MODS`, the player's own mods (#6047). A variable the environment set to another value
is replaced, and one `LITE_PROFILE: <name> ignored` line names it, never its value; one `LITE_PROFILE: on` line
follows. A Lite run is therefore Authentic whatever it inherits. The rest of what the launcher exports is left as
inherited: host preferences, the console's nickname and time zone, the online-play and cheat details the fixed
switches make inert, the game's paths, and the routes only a launcher has. `tools/test_lite_profile.py` fails on a
variable the launcher writes that is in neither the table nor that named list, and keeps the values the launcher
spells out for an Authentic launch equal to the table's, with every retired switch in it.

### 10.2. Authentic Is Untouched

With `SR_ACE=off` (the default: players opt in) every Ace branch sits behind one switch that stays false: the Vulkan
device is created with no Ace feature (its three other feature settings are named below), every
sampler and the texture descriptor pool are as before, the presenter registers no UI pass unless the render notice
is due (section 10.24), and the observation counters do not run. Nothing is printed, except one `TEX_SCALE: off` line when the environment asks for texture
scaling or the smart 2D filter, which names the request and does not obey it (section 10.10), one `TWIN: off` or
`TWIN: refused` line when `SR_GPU_TWIN_COLOR` is set, which changes nothing else (section 10.11), one line that
names an unknown or refused `SR_GPU_DST_READ` value, which changes nothing else, and the
`sdl3vk: destination reads: interlock|snapshot` line that every run prints (below). Finer patches (section 10.14)
have no environment variable, so an authentic run prints nothing for them. Nor has the host depth buffer (section
10.20): an authentic run makes the 16-bit depth buffer it always made and prints nothing for it.
`gpu-coherence-selftest` checks the samplers and the pool; `display-smoke` keeps its image hash.

The render notice (section 10.24) is the one thing an authentic run may draw over the picture, and only when the run
started on a slower drawing path than it asked for. It is drawn on the swapchain image or the GDI window, never on
guest memory, a capture, a recording or the frame a test reads, and such a run prints its `RENDER_NOTICE:` lines. A
refusal the game is told about only by a PSP error (a refused save, a protected disc file the runtime could not read)
is also said in a short toast for 3 s (`gui_toast`, #4850, #4948, #4939), drawn the same way, and such a run prints
its `TOAST:` lines. An authentic run with nothing to say makes no UI, registers no pass and prints none of them.

Three device feature settings outside Ace apply to every run, Authentic included. The first is a correctness fix and not an
enhancement: the destination-read path of shader blends and the stencil test (#2109,
[`src/rt/gpu_sdl3vk/README.md`](../src/rt/gpu_sdl3vk/README.md)). On a device with
`VK_EXT_fragment_shader_interlock`, `fragmentShaderPixelInterlock`, `fragmentStoresAndAtomics` and RGBA8 storage
images, the device enables that extension and those two features, unless `SR_GPU_DST_READ=snapshot` forces the
snapshot path, so primitives of one batch blend in drawing order, as on the PSP and in `ge.c`. The second changes no
pixel: a device with `VK_EXT_extended_dynamic_state` and `VK_EXT_extended_dynamic_state3` gets blend, culling and
depth state while the draws are recorded (#4076), so a state the game uses for the first time waits for no new
pipeline. A device with the first of them alone gets culling and depth so. That is on for the drivers it was tested
with; `SR_GPU_DYNAMIC_STATE=0` or `1` sets it for any. Every run says which way it takes (`gegpu: pipelines:`). The third changes no pixel either: a device with `VK_EXT_pipeline_creation_cache_control` gets that
extension and its feature, so the renderer can ask a cache for a pipeline without having it compiled. On the snapshot path the
device is created with no feature outside Ace but the last two.

### 10.3. What Ace Changes, and What It Never Changes

- **Never, for a host-only feature:** guest logic, the instruction trace, the generated code and the package key
  (`SR_ACE` is not a codegen option), the guest timing model (VBLANK schedule, GE timing, input sampling, media
  clocks). Every feature in this section is host-only except texture filtering (the "Pixels" bullet), which section
  11.1 names as already guest-visible; the other items are host-only unless section 11 admits them.
- **Host work:** the detector and the readout count flips, draws and host waits; their cost runs on the scheduler
  thread like any renderer cost.
- **Speed readout (#2960).** FPS counts new guest display frames. Speed compares serviced guest
  VBLANKs against the wall time of the same window at 60000/1001 Hz. A 20 FPS scene can run at
  full speed, including after a 30 FPS menu. The readout warns when the display clock falls
  behind by more than 3% and more than one VBLANK period, which allows for window endpoints between
  display edges. A window that includes guest-masked deadlines, receives service owed under
  fast forward, or runs without the paced clock shows FPS and a dash for speed. A pause resets
  the readout window.
- **DEVICE LIMITED and GPU LIMITED (#2623).** The warning says GPU LIMITED when measured scheduler
  waits on GPU fences cover the display-clock shortfall. Other qualified shortfalls say
  DEVICE LIMITED. The GE renderer's submission-slot, drain and readback waits and the presenter's
  fence wait feed that attribution. The report's `pc_limited_seconds` is the wall time of the windows
  with either verdict, to the nearest second (a window is one second or longer).
  `gpu_limited_seconds` is that of the GPU subset. `ace-selftest` checks these rules and
  `sched-selftest` exercises real VBLANK service, including an expired idle-pacer deadline after
  the scheduler already serviced its edges.
- **Pixels:** texture filtering (anisotropic, for transformed draws with linear minification) changes framebuffer
  pixels, and every present commits the frame to guest VRAM, so a game that copies its screen (a save picture) keeps
  the filtered picture: the same class as a render scale above 1x, and the launcher says so. The launch notice, the
  speed readout and the crisp keyboard draw only on the swapchain image, never on the frame a capture reads, and so
  do Smooth motion's in-between frames (section 10.6).
- **Supersampling:** `ssaa=2` or `ssaa=4` changes only the image the presenter shows; the frames a present commits
  to guest VRAM are those of a run without it (section 10.21).
- **Sound:** `sas=sinc` writes band-limited sample values into the guest's SAS output buffer, so it is a
  guest-visible item. Its entry is section 11.3.1. `peak=limit` changes only what the host plays: the guest's SAS
  buffer keeps the PSP's saturated bytes (section 10.22).
- **Input timing:** `pad=late` holds each 60 FPS logic update at its package's update boundary until shortly before
  its VBLANK deadline, so the update reads a fresher pad sample. It changes when the update runs inside its period,
  which the guest can measure, so it is a guest-visible item, not yet admitted. Its entry is section 11.3.9.
- **Patches:** `tess=2` to `tess=4` draws every triangle patch with finer triangles, which changes the frames a
  present commits to guest VRAM, and under `SR_GE_TIMING=1` it alters the GE timing model's clocks. It is a
  guest-visible item. Its entry is section 11.3.7.
- **Input:** `stick=<counts>` (Ace only) changes the left-stick values of the live host samples the guest latches,
  never when they are latched. It is a guest-visible item. Its entry is section 11.3.11.
- **Loads:** `load=auto` accelerates the paced clock during detected silent disc loads (section 10.15.1).
  `load=fast` (Ace only) shortens the display waits a title's own loading screen paces itself with, so
  it changes guest timing. It is a guest-visible item, not yet admitted. Its entry is section 11.3.10.
- **Depth:** `depth=32` gives the Vulkan renderer a 32-bit float depth buffer, which changes which surface wins
  where two lie within one 16-bit depth step, in the frames a present commits to guest VRAM. The depth the guest
  reads stays 16-bit and unchanged. It is a guest-visible item, not yet admitted. Its entry is section 11.3.12.
- **Lines:** `lines=smooth` (Ace only) draws a sloped line as one strip at a render scale above 1x, in the frames a
  present commits to guest VRAM. It is a guest-visible item. Its entry is section 11.3.14.
- **Light:** `light=pixel` works a lamp's light out at every pixel of a triangle, in the frames a present commits to guest
  VRAM. It is a guest-visible item, not yet admitted. Its entry is section 11.3.17.

### 10.4. Stamps and Evidence

An Enhanced or Ace run prints `ACE_MODE: on (tier=..., ...)` at start, with every key and value of its canonical line
(the optional keys only when the line carries them), and `ACE_MODE: exit (...)` at an ordinary exit,
and its flight recorder bundle carries `runtime.enhancements` (`assets/flight_recorder_schema.json`); an Authentic
bundle's bytes are unchanged. `tools/flight_diff.py` refuses to compare any bundle that carries the block,
`tools/boot_gate.py` refuses an Enhanced or Ace run's log, the acceptance checkpoint refuses both
(`reason=ace_mode`), and the launcher never starts either for it.

A run whose timing package is on (`SR_EXPERIMENTAL_60HZ=1` with a `timing_frame_presentation` package built in) runs
rewritten game logic whatever its `SR_ACE` line says, so the generated startup stamps it as well, before the package's
data is applied (#3946): a `phase=timing_active package=<id>` boot event, `"timing": "<id>"` in the bundle's
`runtime.enhancements`, and the run's timing switch (`g_timing_package_on`, `src/rt/ace.h`). `tools/boot_gate.py`
refuses that event and a `phase=timing_package mode=timing` record alike (`timing-package-run`), and the acceptance
checkpoint refuses the run (`reason=timing_package`). A timing build launched with the switch off records nothing of
this and stays eligible. `display-smoke-timing-package` (part of `display-smoke-run`) checks the checkpoint's refusal
and the bundle on the full runtime, with a synthetic package switched on and off and no window.

A run in which a cheat applied (`src/rt/cheats.h`) is not the game as it is either (#4117). The first VBLANK that
applies one writes a `phase=cheats_applied` boot event and puts `"cheats_applied": true` in the bundle's
`runtime.enhancements`. `tools/boot_gate.py` refuses that event (`cheats-applied-run`). A cheat whose condition is false
on that VBLANK counts as applied. A run whose cheats are off, all refused or held on every VBLANK records nothing of
this and stays eligible. The acceptance checkpoint refuses the cheats, not the run. `display-smoke-cheats-base0` (part of
`display-smoke-run`) checks applied, switched-off and refused runs on the full runtime without a window.

A run that reads a mod's files in place of the disc's (#6047) isn't either. It says `DISC_MODS: on: ...` at the start,
and `tools/boot_gate.py` refuses that log (`mods-run`). A run whose mods were all left out stays eligible, and an
acceptance run takes none. The flight recorder bundle doesn't name mods yet.

### 10.5. Per-Title Choice and Precedence

The library's default is Authentic or Enhanced. Ace is never a library default: it depends on a package only some titles
have, and a player turns it on title by title where they want it. Each title follows the library or chooses one of the
three modes for itself (its page's Play mode button, or Settings > Enhanced opened from its page). What a title launches
with resolves in this order:

1. **The mode.** The title's own choice, else the library's default. Authentic turns everything off, its 60 FPS game
   logic included, and the line is `off`.
2. **Each Enhanced part, for Enhanced and Ace alike.** The title's own value where it has one, else the library's. So
   Ace includes Enhanced, with the title's own choices first. Loading speed defaults to Automatic in both modes,
   including with 60 FPS game logic. Authentic keeps the PSP's loading times.
3. **Ace's parts.** Choosing Ace with only a culling package saves `"logic_60": "off"`.
   Wider culling starts off and needs Widescreen. With a timing package, 60 FPS game logic is on
   unless turned off. A saved request for missing timing still blocks Play until the package is
   back or the part or Ace is turned off.

A shipped package in `assets/enhancements/` (section 5.1) needs no installation. It leaves the library's
default alone. The build checks the disc's revision and executable and refuses a mismatch before launch.

**Smooth motion (#4292, #5196).** Settings > Enhanced offers Off (the default), On
(`smooth=x2`, section 10.6) and Match display (`smooth=match`). The library and each title keep
their choices. With a 60 FPS timing package, including one selected by the session flag, the player
launches Ace with `smooth=off` and says why. The combination still needs section 11.2 item 4 evidence.
An unpatched game that already runs at 60 FPS can use Match display.

Match display reads the current SDL window's display period on new pictures and targets up to 360 Hz.
It needs Vulkan, the paced clock, a steady 30 or 60 FPS source and a faster display. Until the detector
settles it shows real frames. A slower or variable source, an unknown refresh rate or a display too slow
for interpolation gets a short notice. A gap outside the detected cadence breaks the pair. Fast forward
and painted keys also interrupt interpolation.

The flip and later host refreshes use the same two private frames, motion field, HUD masks and depth.
The shader samples both ends of each vector at the requested fraction. The scheduler checks for a
refresh during play and splits idle waits at refresh deadlines. No extra guest VBLANK, input sample
or simulation step runs. If a new frame arrives while the previous real picture is still due, the flip
shows that picture and keeps the new one. Remaining intermediate positions are skipped.

- *Which picture each refresh shows* (`AceMatch`). For any refresh rate it names a real frame, or a pair of real frames
  that have both arrived and a position between them. Each real frame has one refresh of its own, in the game's order,
  and the positions between never repeat or run backward. A display within 1% of a multiple of the game's rate counts as
  that multiple: such a display is a little too fast or too slow, so now and then a refresh has no new picture, or an
  in-between is left out. A late frame leaves the real frame before it on the screen. A title that holds no steady
  rate gets its real frames as they come. The tests cover 30 and 60 FPS on 59.94, 60, 90, 120, 144, 165, 240 and 360
  Hz.
- *Fewer in-betweens on a slow device.* The rule that steps aside (section 10.6) halves the number between two real
  frames at each step, 11, 5, 2, 1, then none, and goes back up the same way.

The planned delay averages about one game frame less one refresh. At 30 FPS on a 360 Hz display
the last of eleven refreshes after the flip falls at 30.56 ms. Match display schedules the real
frame no later than 31 ms after the flip, including at fractional ratios. A missed refresh or a
change of display rate gives the next slot to the real frame. A busy display or a late host wake
can delay delivery further. The report measures actual holds.

| Display | 30 FPS game | 60 FPS game |
| --- | --- | --- |
| 60 Hz | 16.7 ms, one VBLANK, as with `smooth=x2` | none, no in-between fits |
| 90 Hz | 22.3 ms | 5.6 ms |
| 120 Hz | 25.0 ms | 8.3 ms |
| 144 Hz | 26.4 ms | 9.7 ms |
| 165 Hz | 27.3 ms | 10.6 ms |
| 240 Hz | 29.2 ms | 12.5 ms |
| 360 Hz | 30.6 ms | 13.9 ms |

These delays are estimates. `gui-present-selftest` counts pictures and checks the hold limit at
90, 120, 144, 240, 345, 360 and 480 Hz. `sched-selftest` compares guest events with and without
extra refreshes. `ace-smooth-selftest` checks three positions on a synthetic pan with one search.
A real high-refresh display still needs a visual check (#5196).

The session flag `--experimental-60hz` makes every title with a usable timing package that resolves to Enhanced or Ace run as
Ace for that session, with its 60 FPS game logic and `tier=ace`; a title that resolves to Authentic stays Authentic.

A part is one row of the player's part table (`src/player/player_state.c`): its key, its values (each part has an off
value, 0) and the words a row shows. The settings file, the launch line and both settings pages walk that table, so a
new part is one more row and no new switch. Widescreen (`wide=fill`, the Fill mode of section 10.8) is one such row,
off by default.

### 10.6. Smooth Motion

The timing and recording rules below describe `smooth=x2`. A title the detector holds steady at 30
is presented at the VBLANK rate. Every second
picture is an in-between made from the two frames around it. That doubles the pictures, not always the motion.
Content the search cannot follow is shown as in the old frame and still moves 30 times a second ("What it follows"
below). The code is `src/rt/gpu_sdl3vk/ace_smooth.c`, its shaders and the pure pacing rule in `src/rt/ace.c`.

- **How a frame is made.** Block-matched motion between two private copies of consecutive presented frames, in a
  compute pass on the present's command buffer. It does not need #318, and it treats a GPU target and a CPU frame (a
  movie) alike.
- **What it reads of the GE.** For a GPU target, two host-only inputs (`src/rt/gpu_sdl3vk/ace_hud.c`):
  - **A HUD mask.** The boxes of the frame's through-mode (2D) draws onto that target, as one bit per guest pixel.
    A box that covers a quarter of the screen or more, or that samples a render target, is a backdrop or a post
    effect and is left out. A frame with more than 1024 boxes, or boxes covering more than two screens, has no mask.
    Masked pixels never steer the motion search. Beside the HUD, where the scene's own vector puts most of a block
    under it, the block keeps the cost the coarser search level measured for that vector. A vector whose end lands
    on the HUD in one frame takes only the other frame's side, judged by its block's cost, so the HUD is never
    dragged into the scene. A changed pixel on the HUD keeps the old frame's side.
  - **Depth.** A private R16 copy of the target's depth, taken only when a batch wrote that depth image since it
    was last handed on. A clear that clears depth counts as a write. Freshness belongs to the depth image, not to
    the colour target: when two display buffers share one depth buffer and a frame writes no depth, the depth still
    holds the other buffer's frame and is withheld. A frame without fresh depth has none, so its pair matches on
    colour alone. A vector whose two ends land at different depths fits worse: it joins two surfaces, not one that
    moved. The GE's depth image is only read and keeps its layout.

  Both are used only when both frames of a pair have them. Each present hands its inputs to the image it presents
  and to no other, and the show pass takes them once: a CPU frame (a movie) never gets a GPU frame's mask or depth,
  and inputs no show pass took are dropped and counted. `SR_ACE_SMOOTH_HUD=0` and `SR_ACE_SMOOTH_DEPTH=0` turn each
  off. There is no per-title switch yet. With both off, the in-betweens are the same bytes as without these inputs.
  The boxes are noted in the GPU GE's draw hooks after the draw is recorded, and the depth copy is recorded in the
  present's command buffer. So neither changes what the guest, the authentic renderer or a capture sees.

  Nothing is dropped silently. The report's `smooth_aux` block counts the pairs that used each input (`pairs`,
  `pairs_mask`, `pairs_depth`) and the depth copies refused (`depth_refused`). It counts the boxes kept, merged or
  left out, by reason (`boxes`: `kept`, `merged`, `large`, `target`, `outside`, `full`), of the targets a present
  showed: a target no present shows (a texture drawn to) adds none, and a target that is freed takes its boxes
  with it, so the next target made in its place starts with none. It also counts frames:
  those with a mask, those that overflowed it, and those with depth, with unwritten depth or with no depth buffer.
  The last count is inputs no show pass took (`frames`: `mask`, `overflow`, `depth`, `depth_unwritten`,
  `depth_none`, `unshown`). The run's exit prints the same counts on one `ACE_MODE: smooth inputs` line. The first
  frame to overflow the mask prints a warning.
- **When.** The flip of frame B shows the in-between of A and B; the next VBLANK shows B. Nothing is shown before the
  guest made it, so a frame is never predicted. The cost is one VBLANK of added delay (about 17 ms), reported in the
  run's report as `added_delay_ms`. A new flip that arrives before B's present replaces it, counted in
  `presents.superseded`: one VBLANK of delay does not fit a frame that is on screen for one VBLANK (a title leaving
  30 FPS), and holding each frame back instead would keep every later frame one VBLANK late. The frame that
  replaces it came one VBLANK after it. The first such frame is held in its turn, because one early frame can be a
  hitch; the second in a row runs ahead of 30 FPS and is not held ("Only at 30" below). So a title that goes from
  30 FPS to a flip on every VBLANK gives up two frames, the last of its 30 FPS stretch and the first of the new
  pace, where it gave up every frame until the detector left 30 before issue #2341 (33 frames in
  `gui-present-selftest`'s run). A title that leaves 30 FPS for an uneven pace is not helped: with intervals of one
  and two VBLANKs, each frame that came two VBLANKs after the one before it is still held and then replaced, until
  the detector leaves 30 about 0.6 seconds later (37 VBLANKs and 13 frames in `gui-present-selftest`'s run).
- **A busy display never costs a real frame** outside fast forward (see "Only at 30" below). While the guest is
  paced to real time, a present does not wait for the display (`src/rt/gpu_sdl3vk/README.md`): when the display
  cannot take a frame, the present returns at once and shows nothing. When that happens to B's present, B stays
  owed. It is tried again at each later VBLANK until a present shows it: one with no flip, or one whose flip's own
  present found the display busy too. The first flip whose present the display takes shows B in place of its
  in-between, then its own frame at its VBLANK, however many flips the display missed in between. Frames whose
  presents the display never took are not shown, as without smooth motion; every frame whose present it took is
  shown, in order. So a frame whose in-between was shown is never dropped for a made-up picture, and a display that
  takes only every second present shows the real frames, with `SMOOTH OFF` on the readout. A title that flips each
  frame twice is no different: when the flips in between found the display busy, the second flip of a newer frame
  is that frame's first present, so it shows B and holds its own frame, owed in turn, for the next present. What a
  present shows changes the pace only once that present has reached the screen. When the present that shows B fails
  after its submission (an out-of-date window, say), nothing reached the screen, as with a busy display: B stays
  owed, the pass drops the frame it recorded with it, and the CPU present that takes over shows B and holds C. When
  that one fails too, B's VBLANK shows it and C is lost, as a failed present loses a frame without smooth motion.
  B is given up when a present fails before its submission, when its VBLANK's own present fails (a failure that
  repeats, such as a minimised window, never leaves an old frame waiting to be shown after newer ones), when the
  window closes, or when the renderer can present nothing any more. `presents.busy` counts the held presents the
  display could not take or that failed and were tried again, and `presents.superseded` every held frame that never
  reached the screen.
- **An extra picture never queues behind a busy graphics chip** (#5721). While the guest is paced to real time, the
  show pass asks how many earlier presents the GPU has not finished (`sdl3vk_present_backlog`, a fence status read
  that never waits). One is usual. With two, the flip shows its real frame at once, with no in-between and nothing
  held, counted in `smooth_motion.dropped`. A held frame's own VBLANK then makes no present, and the frame stays owed
  as above. This matters for the sound too: every present runs on the thread that runs the game, and a
  `vkQueuePresentKHR` that blocks there keeps the game from handing over its next block of sound. What is left is the
  flip's own present, which a run without smooth motion makes as well.
- **It steps aside when the device can't keep up** (#5721; `AceStep` in `src/rt/ace.c`). The rule is arithmetic on
  what it is told, in slices of a quarter second, and judges only steady 30 FPS stretches of a run paced to real time.
  A slice is *slow* when an eighth or more of its real frames never reached the screen, reached it more than one and a
  half VBLANKs after their in-between, or had their in-between dropped as above. A slice *costs* too much when its
  in-betweens took the graphics chip more than 8.3 ms each on average: half of a refresh, since the game's own drawing
  needs the rest. Three such slices of the newest four, for the same reason, and no in-betweens are made. So a steady
  shortage is answered in about a second, and one hitch of up to a quarter second never is.
  - A window that can show nothing (minimized, without a surface, or the app in the background;
    `sdl3vk_present_unseen`) says nothing about the device. Its frames are not judged, the slices before it are
    dropped, and no try is made until it shows again.
  - While aside, each frame is shown at its flip and the pass copies nothing, as with the feature off. A frame held or
    owed at that moment is still shown first. On a display that takes no present but the flips', each flip then goes on
    showing the frame before its own.
  - It tries again after 10 seconds. Each further pause is twice as long, up to 640 seconds, and starts over at 10 once
    a try has lasted a minute and as long as the pause before it. The first frame of a try has no partner, so it is shown
    as it is and counted in `presents.unpaired`.
  - The player is told once a run, in the toast. The log has an `ACE_SMOOTH:` line for each step and each try.
- **Only consecutive frames.** An in-between is made of a frame and the one flipped just before it. When that one
  never reached a present (the presenter's slot rule dropped its flip on a busy PC, or the present failed; one
  that failed before its submission has the pass's record of that frame undone, since its commands never ran), the
  pass still holds an older frame, and an in-between of the two would put a fast-moving object in the wrong place
  or lose it. The new frame is then shown as it is and kept, and the report counts it in `presents.unpaired`.
- **Only at 30.** Every other detector class, a pause, a static picture and fast forward (section 10.15) show each
  frame as it comes, as without the feature. Fast forward keeps each frame it shows, so the first in-between after it
  is made of two frames shown one after the other. A frame still held or owed when fast forward starts is
  superseded by the first new frame (`presents.superseded`), which is shown as it comes. A title that runs 60 FPS game logic is such a class in this build (section 10.5). The detector enters
  30 Hz after a second of agreement and leaves after half a second of disagreement. While it still reads 30, a frame
  that runs ahead of 30 FPS is shown as it comes too, with no in-between (issue #2341, `ace_det_holds` in
  `src/rt/ace.c`). A frame runs ahead when it is the second in a row to be flipped less than two VBLANKs after the
  frame before it. Held, it would be replaced by the next flip before its own present, and a title that goes to a
  flip on every VBLANK would show only in-betweens until the detector left 30. One short interval alone is a hitch,
  and its frame is held like any other: the catch-up of a late frame, an early frame that a late one follows, or a
  frame one VBLANK after the first frame that follows a static picture. So a title whose intervals alternate three
  VBLANKs and one, or repeat two, one and three, keeps an in-between for every frame for as long as that lasts. This
  is judged frame by frame and does not move the class, so the next frame that comes two VBLANKs after the one
  before it has its in-between again. The cost: the first frame of a move to a flip on every VBLANK cannot be told
  from an early hitch until the next flip comes, so it is held and then replaced, and such a move gives up two
  frames where not holding it would give up one.
- **What moved.** With the speed readout on, its text ends with
  `SMOOTH n`, or with `SMOOTH OFF` for a second in which no in-between was shown: another frame rate, a device that
  cannot keep up, or no Vulkan device for it. `n` counts what moved, not what was presented: the real pictures
  that reached the screen in that second (the held frames and any new frame shown as it is; a present the
  presenter dropped is not counted), plus each in-between by its measured weight (next item). A scene whose
  in-betweens repeat the old frame reads `SMOOTH 30` at sixty presents a second.
- **What an in-between moved.** Every in-between is measured against its two frames in its own command buffer
  (`src/rt/gpu_sdl3vk/shaders/ace_measure.comp`), on a 480 x 272 grid of the picture, by the largest channel difference in 1/255.
  A pixel is moving when the two real frames differ there by more than 40. Over the moving pixels the pass sums
  the in-between's distance to the old frame and to the new one. The phase is the old sum over both: 0 for a
  repeat of the old frame, one half when the changing content sits half-way, 1 for the new frame. The weight is
  twice the smaller sum over both: 0 at either end, 1 at one half, and 0 when nothing differs. A plain blend of
  the two frames also weighs 1, so the weight says the content is between the frames, not that it is sharp. The
  counts of moving pixels within 6 of the old frame and of the new one tell the two apart: a carried object
  leaves its old place showing the new frame, a blend shows neither. The pass also counts the pixels the two
  frames agree on (within 40) that the in-between shows more than 64 from both. That is an object drawn in mid
  flight or a hole in something that stood still, and the count cannot tell which. Only an in-between that
  reached the screen is counted. Its numbers are read once the presenter has seen the submission that carried
  its commands finish, a few presents later. One that cannot be read then is counted, never guessed, and the last
  few of a run are not read. A device that cannot build the measure pass has no smooth motion for the run, and the
  report says it is unavailable. The report's `smooth_motion` block holds the run's totals (`measured`,
  `unread`, `moving_px`, `old_px`, `new_px`, `novel_px`), the pooled `phase` and the mean `weight`.
- **What an in-between costs.** Two timestamps around the search, the compose and the measure give each in-between's
  graphics time, read with its measurement and never waited for. The copy of the frame before them is not counted. The
  `smooth_motion` block holds `gpu_ms` (`count`, `mean`, `max`; absent on a queue without timestamps) and `present_ms`:
  the host time of the in-between and held presents, from the show pass to the present's end, `vkQueuePresentKHR`
  included. It also holds `dropped` and `stepped_aside`: the steps by reason (`slow`, `cost`), the `seconds` without
  in-betweens, and for the `first` eight steps when they came (`at_s`), why, how many in-betweens between two frames
  were `left`, and the pause (`pause_s`).
- **Recording.** A run recording (`SR_VIDEOREC_DIR`) holds what the window shows, in-betweens included: the recorder
  keeps each in-between for its own VBLANK and writes the held real frame at the next one. Its `frames.csv` and
  `logic.srt` still count only the game's own flips.
- **UI.** A pixel that did not change between the two frames is copied, so a HUD stays exact while the scene moves
  behind it.
- **What it follows.** The search matches blocks of two finished pictures. It finds motion of the picture as a
  whole or in large parts (a scroll, a camera move) and shows that half-way. It does not find a figure whose pose
  changes a lot between two frames, or a small object that travels further than its own size (a ball). Those keep
  the old frame ("Where the search guesses" below), so they still move 30 times a second, one VBLANK late.
  Measured on 2026-11-09 on a deterministic recording of a private route through a *Hot Shots Tennis* rally, with
  a package built after #2320 landed: a pooled phase of 0.019 and a mean weight of 0.085. (A run before #2320
  measured a phase of 0.03, with 92.5% of the moving pixels shown as the old frame.) For such a scene the feature
  adds presents, not motion, and the readout says so.
- **Which titles use what.** A title with a 60 FPS game logic package (section 9; *Hot Shots Tennis* and
  *LittleBigPlanet* have one, section 9.10)
  gets every frame from the game itself. That is its path to 60, and the player turns smooth motion off for that
  launch (section 10.5). A 30 FPS title without a package has only smooth motion, with the limit above.
- **Motion from the game's draws (#1272, tests only).** `motion_match.c` pairs draws and detects cuts.
  `motion_tap.c` records vertices and can mix clip positions. One moving triangle cut by the near plane stops
  that whole picture. A separate path in `src/rt/ge_interp.c` copies matrices during the `GeSceneRecord` callback.
  It takes the matcher's pairs and cut flags. It turns each basis along the shortest arc, changes scale and
  position linearly and mixes the active bones and texture matrix the same way. It mixes one view and one
  projection (by entry for the projection) for the frame. More than half the paired 3D draws must agree on
  both cameras; it counts the draws of the frame's first 32 cameras. Other views, cuts, missing pairs, clears,
  2D draws and unsafe matrices stay unmixed.
  A world, bone or texture matrix that stays the same and is finite keeps its exact bytes, even with shear
  or reflection. The draw can still follow the camera. A refused draw keeps all of B's matrices, including
  its view, except at the start of a paired draw where it gets A's matrices.
  - The caller supplies each object's diameter in world units from its geometry. Unknown size holds the draw.
    Use the smaller of the two diameters. Allow 16 diameters of travel for a fast ball, or four times the
    lower median world step of draws sharing the camera if larger. Use the median only with at least three steps
    so one jump cannot set the pace. Cap travel at 64 diameters so a fast crowd cannot hide a teleport.
    These are synthetic test limits, still to be checked in games. A pan changes the view and adds no world step.
  - `motion-match-selftest` checks turns, camera motion, holds and exact endpoints. No game calls this path.
    Drawing with these matrices into a separate picture, including clipping it again, is still to come.
- **Cuts.** When a third of the blocks fit nothing or disagree with their neighbours, the two frames are different
  pictures: the in-between is the old frame, and the new one follows on its VBLANK.
- **Where the search guesses.** In a block whose two frames differ, a vector is a guess when moving it two samples
  fits the colours no worse (a plain floor), or when, at half or more of the changed samples, it joins content that
  looks alike but differs and that neither it nor the coarser level's 3x3 vectors carry unchanged (a textured
  floor). Every changed pixel within two blocks of a guess keeps the old frame. So a figure whose pose changes too
  much for any vector (a player serving on a plain court) shows whole, as in the old frame, and never partly as
  floor. Limits: in such a scene most moving pixels repeat the real frame instead of moving halfway; a small fast
  object near a guess (a ball in hand) freezes where it was in the old frame; and on strongly blocky textured floors
  a few pixels can still be wrong (4 to 12 in a probe).
- **What it never touches.** The in-between and the held frame are private images blitted to the swapchain. The
  flip's own present still commits the real frame to guest VRAM and gives any capture the real frame. The VBLANK's
  present latches no input and serves no capture.
- **Stamps.** The report adds `presents` (real, between, held, superseded, unpaired, busy), `smooth_motion` and
  `present_interval_ms`. Section 10.4 applies: the run is refused as evidence.

### 10.7. Band-Limited SAS Resampling

`sas=sinc` (#2054) resamples SAS VAG voices through a band-limited filter on the host. The mixed values land in guest
memory, so it is a guest-visible item, and its entry is section 11.3.1.

### 10.8. Widescreen Fill: the Renderer Layer

Fill shows more of the 3D scene to the left and right of the PSP's 480x272 picture, at the game's own vertical field of
view and pixel scale, and keeps 2D at its native shape in the centre. The GE has no x or y clip planes, so the
transformed positions of geometry past the screen edges already exist; the guest's scissor is what drops them. Fill
draws them again onto host-only images instead of widening any guest matrix. The code is in `src/rt/ge.c` (which
primitives reach the wings, and the software rasterizer's wings), `src/rt/gpu_sdl3vk/ge_gpu.c` (the Vulkan wings and
the Vulkan picture), `src/rt/gui.c` (the setting, the wing width and the software picture), `src/rt/gpu_sdl3vk/sdl3vk.c`
(the window fit) and `ge_wide_*` in `src/rt/ge_shared.h`.

- **The picture itself never changes.** Guest VRAM, depth, readbacks, captures, the snapshot path and GE time are those
  of Fill off. Each display framebuffer has a host-only wing canvas holding both wings, which no guest-memory path
  reaches, and a wing pass charges no GE time and counts in no guest or frame statistic. One route differs: the opt-in
  GPU T&L route (`SR_GPU_TNL=1`, off by default) declines while Fill is on, because the wings need ge.c's screen-space
  triangles, so with that switch set the picture is drawn by CPU T&L as it is without the switch.
- **What reaches the wings.** A transform-mode triangle or sprite that leaves the screen while it draws into a display
  framebuffer under a scissor as wide as the screen, shifted by whole pixels so it rasterizes as it would on a wider
  screen: a triangle and a sprite after the 28.4 snap, so each covers the pixel centres inside its corners. Of the
  through-mode (2D) draws, Fill stretches clear-mode sprites that reach a screen edge (`sceGuClear`'s strips) and
  whole-screen fades. A fade can use a flat colour or a small texture. Fill treats up to 64 by 64 texels as small.
  It leaves textures that may read either display buffer, wrap around VRAM or sample mip levels in the centre.
  A fade must cover all 480 columns and 272 rows after clipping. The centre and wings use the same rule for
  half-pixel corners. Strips may each have their own clip area (#5870). They must follow one another with no gap
  or overlap and share the same top, bottom, colour, depth, texture, blend, tests and masks. Each wing gets the
  effect once, from the strip next to it, only when the last strip completes the screen. Two equal halves could
  be two players, so they stay in the centre. So do buttons, menus, letterbox bars and tiles that cover fewer rows.
  Full-screen blurs and glows stay in the centre for now. They sample the PSP picture, which has no pixels beyond
  its edges. [#5870](https://github.com/Jstar269/Nakagawa-Recomp/issues/5870#issuecomment-8146475455) stays open
  until these effects reach both wings. Other 2D draws, CPU writes (movies), block transfers, lines and points do
  not reach the wings. On Vulkan a primitive whose state the backend draws in software is dropped from the wings,
  counted, and named once on stderr (`gegpu: Fill dropped a wing primitive`).
- **Never a stale wing.** The first triangle or sprite drawn into a framebuffer after it was shown (`ge_wide_shown`)
  begins a new frame there and clears its canvas, so a canvas holds only the wings of the frame in its framebuffer,
  whatever the game clears with, and a frame presented again with no draw in between (a 30 FPS frame on a 60 Hz VBLANK)
  keeps its wings. `ge_wide_drawn` is true only when a wing primitive was really drawn since that clear; the
  presenter shows black wings otherwise.
- **Presentation.** With `wide=fill` (Settings > Enhanced > Widescreen, off by default and never in Authentic), each
  present sets the wing width from the window's shape (Adaptive, the default) or from a chosen fixed shape
  (`wideshape=16:9`, `21:9` or `32:9`, #4966) and shows one (480 + 2D) x 272 picture: the left wing, the frame
  and the right wing. The Vulkan renderer composes it on the GPU (`gegpu_present`), the software renderer in
  `src/rt/gui.c`, and the window fits it by its own shape (pillarboxed with black side bars when the window is
  wider, letterboxed when narrower, never cropped), so the upscaler and window captures see one picture. Only
  the SDL3/Vulkan presenter shows wings; the headless sink shows the frame alone. In this build Fill and Smooth motion
  (section 10.6) are exclusive: Smooth motion's HUD mask and depth are sized to the 480-wide frame, so with both on,
  Fill reports itself unavailable (`ACE_MODE: wide unavailable (...)`) and the run has Smooth motion only.
- **Any window aspect wider than the PSP's.** The wing width comes from the window's shape at the PSP's 272 lines,
  rounded down to a multiple of 4: 21:9 (about 635x272) has 76-pixel wings and 32:9 (about 967x272) has 240-pixel
  wings. The PSP's 480x272 is 30:17, about 16:9; a 16:9 window widens it by under 4 pixels, so 16:9 has none. One canvas
  holds both wings in a 512-column image, the GE's widest framebuffer, so the Vulkan canvas shares every target's size,
  viewport and readback. That caps a wing at 256 pixels, a picture of 992x272 (about 32.8:9); a wider window (three
  screens) gets the widest Fill and black beyond it. The canvas is the host's own: the wings never use columns 480-511
  of the guest's 512-wide framebuffer, where a title may keep its palettes in the stride padding beside its picture.
- **Off is the default.** With no wing width set, no canvas exists and no wing is drawn or submitted, and the window
  shows the frame alone, fitted as before. What Off still costs is a test per primitive in `src/rt/ge.c` (`s_wide_d`),
  tests of an always-NULL pointer in the software rasterizer's pixel accessors (`s_wing`) and the Vulkan backend's
  batch path (`s_wing_dst`), and a test of the wing width per present.
- **Tests.** `gpu-coherence-selftest` (case `wide-fill`, also at render scales 2 and 4) and
  `ge-cpu-profile-validate-selftest` run one list at 4:3, 16:9, 21:9 and 32:9. Shapes with sub-pixel corners in and across
  each edge (flat and gouraud triangles, transform-mode sprites) are drawn a second time wholly on screen, and each wing
  pixel must equal, exactly and at every scale, the pixel of the same renderer's frame that a wider screen would show
  there. At render scale 1 the software and Vulkan wings must also agree with each other: byte for byte, except on a
  gouraud shape's rows, where each channel may differ by one step. The tests also check that all of guest VRAM is
  byte-identical with Fill on and off, that the GE clock is unchanged, that a narrower scissor reaches no wing, that an
  effect drawn in strips leaves the wings as one whole-screen sprite does, that a shown canvas holds only the next
  frame's wings, that a frame whose every wing primitive the Vulkan backend drops leaves the canvas undrawn and black,
  and that the wing hooks receive the guest's vertices snapped and shifted. The Vulkan present cells check the composed
  picture: its wings are the canvas's and its centre is the frame, a frame presented twice keeps its wings, a new frame
  that draws no wing shows black ones, and Fill off makes no picture. `gpu-capture-selftest` checks that the window fits
  every 480k x 272k source as before, to the pixel, and a Fill picture by its own shape; `ace-selftest` and the player's
  tests check the `wide` key from the settings file to the runtime's parser.

**Next layer.** Layer 2 is per title: a game that skips objects it considers off screen never submits them, so they
are missing from the wings or pop in at their edges. A declared symbolic `guest_memory_code_hook` (section 2.3) that
widens that title's culling extents together with the view, resolved through its title profile and never by a raw
address in a package (section 5), fixes that title, and the title's HUD stays inside the PSP's picture at every
aspect. That hook changes what the guest computes, so it is a section 11 item (11.3.6). The Widescreen row's help
text says that objects can pop in at the edges. The `clip_x_widen` site of section 9.2 is the mechanism for a title
that builds one clip-space matrix per camera and tests object bounds against it.

### 10.9. Settings

`settings.json` keeps the library's choice in `"enhanced"` and a sparse `"title_play"` map, every value by name:

```json
{
  "enhanced": {
    "default": "enhanced", "af": "16", "text": "on", "readout": "off", "notice": "on",
    "wide": "off", "smooth": "off", "sas": "off", "tess": "off", "cull": "off",
    "upscale": "off", "stick": "off", "load": "auto", "twin": "off", "ssaa": "off",
    "mips": "off", "texpack": "off", "pad": "off", "shadow": "off", "peak": "off",
    "texscale": "off", "smart2d": "off", "depth": "off", "latency": "off",
    "hdr": "off", "lines": "off", "wideshape": "adaptive",
    "glyphs": "off", "movie": "off"
  },
  "title_play": {
    "ULUS10000": {"mode": "ace", "af": "8", "texpack": "on"},
    "ULES00000": {"mode": "library", "logic_60": "off"}
  },
  "texture_packs": {"ULUS10000": "C:\\path\\Packs\\My HD pack"}
}
```

Here the library defaults to Enhanced with texture replacement off. `ULUS10000` enables its chosen pack with
`"texpack": "on"`, while `ULES00000` inherits the library's texture pack setting. Authentic keeps texture
replacement off even when a folder is saved.

`"texture_packs"` maps a disc ID to the chosen pack folder or the player's ZIP copy (section 10.12), at most
256 of them; choosing one more is refused with a message. A member that is not a disc ID and a full UTF-8 path
under 512 bytes is skipped, as is a Windows device path (section 10.12); the settings notice counts the choices
skipped. In a portable copy, a pack inside the folder that holds the program, `portable.txt` and `data` is saved
relative to that folder with `/` between the parts (`"packs/My HD pack"`), so it is found again after the folder
moves; a pack anywhere else keeps its full path, and a full path from an older version is read as it is. A relative
path that is not made of plain names, or that a copy which is not portable reads, is skipped. Choosing a pack sets
that title's `"texpack"` part on. Removing the pack restores the library setting and deletes the player's ZIP copy
if there is one. A folder the user picked stays untouched.

`"font_note_hidden": ["ULUS10000"]` lists the games whose Authentic page no longer shows the font note (the Hide on
its FONTS card, [`docs/SETUP.md`](SETUP.md#verification-and-player-status)), at most as many as the library holds. A
member that is not a disc ID is skipped.

A title's `mode` is `library`, `authentic`, `enhanced` or `ace`; a part it does not name follows the library; its
`"logic_60": "off"` turns Ace's 60 FPS game logic off, and its `"render_scale"` (1 to 4, or 8) is the scale its Enhanced and
Ace sessions draw at in place of the library's (section 10.25; any other value follows the library). After the first successful play with an available Ace package,
`"ace_offer": "pending"` keeps the offer until the game's page can show it. The value then changes to
`"shown"`. A title that follows the library everywhere and has no offer record needs no entry.
In an `"enhanced"` block, a missing `"load"` means `"auto"`, even in older files. Other missing parts and unknown
values are off; the library's `"captions"` and `"light"` are written only when on. A saved `"off"`, `"fast"` or `"auto"` still applies. A library mode other than `enhanced` is Authentic.
A title's unknown mode follows the library. A file with no `"enhanced"` block starts in Authentic, with
16x filtering, crisp text, the game badge and Automatic loading ready for Enhanced. Its `"title_play"` map is
still read, so a file that sets only `"title_play": {"ULUS10000": {"mode": "ace"}}` plays that title in Ace with the
default Enhanced parts.

`"authentic_draws_at_1x": true` says that the file is from a player in which Authentic always draws at 1x (#6091). Up
to v0.1.0 Authentic drew at the Resolution row's scale. A file without the key moves Authentic to Enhanced
only when `"resolution_scale"` was 2, 3 or 4. Every part starts off so the picture stays the same:

- The library, when its default is Authentic. A game that follows it loses the values of its own, which never ran. A
  game in Enhanced or Ace keeps what it used until now, as values of its own. The graphics preset becomes Custom, as a
  preset would bring its own scale and parts.
- Each game that chose Authentic itself keeps an explicit choice of Enhanced. It inherits the new library's scale
  and parts wherever they match, so later edits to those library settings also apply to it. When the library stays in
  Enhanced with a graphics preset, the moved game takes the preset's Scaling, VSync and Game fullscreen in place of
  the player's own rows. A game has no values of its own for them.

One thing does come on: Tab and F9 fast-forward a moved game (section 10.15), which they never do in Authentic.
Performance mode holds a moved game at 1x while it is on, like every game; the scale it keeps is the one that was
chosen.

At 1x nothing moves. A stored 8 also keeps the mode because earlier players ignored that scale. The preference
is available in Enhanced and Ace. The next save writes the key, so a return to Authentic lasts unless v0.1.0
saves the file in between: it drops the key, and the next start moves the player once more. An older player reads the
file as before. `test_scaled_authentic_moves_to_enhanced` has a case for each.

Development builds after v0.0.1 saved `"ace"`, `"ace_titles"` and `"enhancement_60hz_discs"`. The player reads them only
when `"enhanced"` is absent, maps them as below (a title that `"title_play"` also names takes its `"title_play"`
choice), and writes the new keys from then on:

- `"ace"`: `"enabled": true` is an Enhanced library default, `false` Authentic; its feature values become the library's
  parts (a value those builds did not know keeps the fresh default, as they did).
- `"ace_titles"`: mode `ace` is Enhanced, `authentic` Authentic, anything else follows the library; the title's
  feature values become its parts.
- `"enhancement_60hz_discs"`: each disc becomes plain Ace: every Enhanced part as the library has it (the documented
  defaults unless the old `"ace"` block changed them), any value of its own from `"ace_titles"` kept, plus its 60 FPS
  game logic. Its parts can be turned off one by one afterwards. A disc chosen Authentic stays Authentic: its 60 FPS
  game logic was not in effect while Authentic was chosen.

`tests/native/test_player_state.c` (`test_play_mode_settings`, `test_play_mode_settings_mapping`) checks the names,
the precedence, the off switches at both levels and this mapping; `test_play_mode_upscale_settings` checks sharper
enlarging (`"upscale"`: `fsr1` or `off`) and the upscaler it sets for the launch, and
`test_play_mode_movie_settings` sharper movies (`"movie"`: `anime4k`, `fsr1` or `off`); `test_play_mode_ssaa_settings`
checks supersampling (`"ssaa"`: `2`, `4` or `off`) and its place on the launch line; `test_play_mode_mips_settings`
checks smooth far textures (`"mips"`: `on` or `off`) and the `mips=on` it adds to the launch line;
`test_play_mode_texscale_settings` checks texture scaling and the smart 2D filter (`"texscale"`: `2` to `6` or `off`;
`"smart2d"`: `on` or `off`), their place on the launch line, and that the runtime's parser reads the player's values
back from the line a session is configured with; `test_play_mode_depth_settings` checks 32-bit depth (`"depth"`: `32`
or `off`), the `depth=32` it adds to the launch line after `load` and before `ssaa`, and that the runtime's parser
reads it back; `test_play_mode_glyphs_settings` checks the same of sharp game text (`"glyphs"`: `on` or `off`) and the
`glyphs=on` it adds after `peak` and before `texpack`.

### 10.10. Texture Scaling and the Smart 2D Filter

Two features in the Vulkan GE renderer (#1273). Both are guest-visible (section 11.1) and admitted under
section 11.2, off by default: section 11.3.3 is their entry and says what the guest can observe and what evidence is
still owed, and this section says how they draw.
The code is `src/rt/gpu_sdl3vk/tex_scale.c` and its hook in `ge_gpu.c`'s texture cache; the scaler is xBRZ 1.9
(`third_party/xbrz/`, GPL-3.0).

- **Settings.** The launch line's `texscale=off|2|3|4|5|6` (the xBRZ factor) and `smart2d=off|on` keys (section
  10.1) switch them. In the player they are the parts "Texture scaling" (`"texscale"`: `2` to `6` or `off`) and
  "Smart 2D filter" (`"smart2d"`: `on` or `off`) on the library's Settings > Enhanced page and on each game's own
  page (section 10.9), off in a fresh settings file and set by no graphics preset; the launch line carries
  `;texscale=<factor>` and `;smart2d=on` only for an Enhanced or Ace launch with that part on, after `shadow` and
  before `cull`. `SR_TEX_SCALE_BUDGET_MB` (1 to 8192: the GPU memory the scaled copies may hold; without it, an eighth of the
  GPU's largest device-local memory heap, 512 to 2048, and 512 when the device reports none) is read when the renderer starts, for an Enhanced or Ace run only. Both features take effect only in an Enhanced or
  Ace run: an authentic run has no line to carry a key, and a renderer started without Ace Mode but handed a request
  prints one `TEX_SCALE: off (texture scaling and the smart 2D filter need Enhanced or Ace)` line and obeys nothing.
  A budget outside its range prints `TEX_SCALE: refused (<reason>)`, leaves both off and reports each requested
  feature as a part that did not run (section 10.4). No environment variable turns either feature on: `SR_TEX_SCALE`
  and `SR_SMART_2D`, which did before the keys existed, are retired, and a run started with either set to anything
  (`off` included) stops at once with one line that names the key, as `SR_GLYPHS` does (section 10.13). Section
  11.3.3 is their entry: admitted, off by default.
- **What is scaled.** The cache scales decoded textures after palette lookup, including the game's mip chains.
  It stacks the levels with separate borders, runs xBRZ once and uploads each level at its place in the chain.
  The game still chooses the level and blend. Each side halves down to one texel. Levels that do not fit
  this layout use the original sheet (#6074). A write to any level invalidates the whole copy.
  The factor drops for a texture whose scaled side would pass 2048 texels, and a texture that would pass 2048 at 2x
  is not scaled. The image is padded by two texels, repeated or clamped by the texture's wrap mode, so a repeating
  texture tiles without a seam.
- **Never scaled.** A render target sampled as a texture: bound directly, it never enters the cache; read back
  through the cache, it is decoded unscaled; and a texture whose VRAM range meets any live render target's is not
  scaled.
- **Never stale.** A scaled copy records the cache entry's upload and the content hash it was made from, and is
  bound only while both still match. A texture the guest rewrites, or a CLUT texture drawn with another palette (a
  different cache key), is drawn unscaled until its own copy is ready, and never with the old one.
- **Never waited on.** Worker threads scale, one for each logical CPU but two, at least 2 and at most 8
  (`nk_tex_scale_worker_count`); the count changes only how soon a copy arrives, never its texels. The renderer only
  queues the decoded texels and stores finished copies at a later lookup. The jobs, waiting, running or finished, are
  at most 64 and hold at most 128 MiB of host memory together, whatever the worker count: a job is counted with its
  source, its result and the padded buffers its scale makes while it runs (`nk_tex_scale_job_bytes`; about 34 MiB for
  a single 2048 × 2048 result, about 58 MiB for its eight-level chain). Storing a copy is an upload
  on the renderer thread, so at most 8 MiB of copies are stored per present, the first copy of a present always;
  the rest wait in the job table for the next present. Until its copy is stored, or with the job table full, a
  texture is drawn unscaled. Nothing is hidden or skipped.
- **Budget.** All levels count towards the upload limit and `SR_TEX_SCALE_BUDGET_MB`. A copy that would not fit first frees
  copies that no draw has bound for 60 presents (one to two seconds), the longest idle first, until a quarter of the
  budget is spare besides the new copy. Freeing waits for nothing: a freed copy's GPU memory goes once the GPU has
  finished the work already submitted that may sample it (#2623). A texture that has left the texture cache keeps
  its share until the GPU has finished that work, and goes first when the budget is short. A copy bound in those 60
  presents is never freed, so when the copies in use fill the budget, the new texture is drawn unscaled. It is
  offered again on a later draw, at most once per present and only when it could fit, and so is a texture whose
  copy was freed.
- **Sampling.** A copy is sampled on its own texel lattice: the fragment shader's PSP sample-point rule (nearest at
  the texel centre, linear on the 1/16 grid) runs at the copy's resolution, from the factor the draw carries in its
  flags.
- **One texel per pixel.** A draw that maps one texel to one pixel (the smart 2D test below, whatever the filter)
  binds the unscaled texture even when a copy is ready. xBRZ adds no detail at that size, and because it scales a
  whole atlas (a font page), a copy carries a neighbouring cell into a cell's edge: the marks LittleBigPlanet's text
  showed. Magnified and 3D draws keep the copy.
- **Smart 2D.** A textured draw that maps one texel to one pixel on each axis (either direction), axis-aligned,
  without perspective and with its edge on a texel boundary, samples nearest: a HUD, a font or a sprite stays crisp
  at a render scale above 1x. The map may differ from 1:1 by 1/64 texel over the draw's whole span, and the
  coordinate every pixel centre samples must lie on a texel centre or at most 1/32 texel above it, never more than
  1/65536 below (the test's own float rounding). The PSP's linear rule floors to a 1/16 step, so a centre even
  slightly below takes part of the texel before, while above it up to the next step reads the texel alone; the
  shader's rounding to 1/4096 is left whole for the host's interpolation error. A triangle must carry the same 1/w
  at all three vertices, bit for bit: the shader divides by the interpolated 1/w at each pixel, so any difference
  bends the map between the vertices. At 1x every draw the test accepts reads the same whole texel with either
  filter, so the frame is unchanged; `tex-scale-selftest` checks that against the shader's two rules, with its
  per-pixel division, over offsets and drifts on both sides of the lattice, and refuses the draws just below it.
  Every other draw, a 3D one included, keeps the game's filter.
- **Guest memory.** Neither feature writes guest memory, the CLUT or a texture source; texture readbacks and
  render-to-texture results are unchanged. What a present commits to guest VRAM does change, which makes both
  features guest-visible: section 11.3.3 is their entry, and this section covers only their presentation.
- **Stamps.** `TEX_SCALE: on (xbrz=<factor>, smart2d=on|off, budget_mb=<n>)` at start; at exit,
  `TEX_SCALE: draws (scaled_binds=, onetoone_unscaled=, scaled_uploads=, stale=, smart2d=, reclaimed=,
  budget_short=, upload_capped=, retired_peak_mb=, retire_waits=)` (the last two: the most memory freed copies held
  while the GPU could still read them, and the GE drains made because 1,024 such copies were waiting) and
  `TEX_SCALE: exit (scaled=, queue_full=, discarded=, budget_peak_mb=, worker_ms=, workers=)`, also on the
  `SR_EXIT_AT_VBLANK` end.
  A run with either feature on also prints, at start, the line section 11.3.3 describes.
  Section 10.4 applies: the run is an Ace run.
- **A title it breaks.** A title whose fonts or pixel art suffer gets its off switch in its own package, never as
  per-title code in a generic file.
- **Hot Shots Tennis and LittleBigPlanet keep smart 2D off.** Both draw text from an anti-aliased glyph page, one
  texel to one pixel. Nearest sampling turns each glyph texel into a hard block at a render scale above 1x, so the
  filter makes their text worse, not crisper. The evidence is the before-and-after runs at render scale 4 recorded in
  #2092. Smart 2D is off by default for every title, so nothing in the runtime names them, and each game's own
  Enhanced page can keep it off for that title when the library turns it on (section 10.9). Neither title's package
  carries an off switch for it yet (section 11.3.3). Their text is what section 10.13 rebuilds.
- **Tests.** `tex-scale-selftest` checks the C port against goldens from the upstream release, the borders, the job
  queue, the settings (a start without Ace Mode that is asked for both keeps both off; each takes alone; the retired
  variables set in the environment turn nothing on; a factor or a budget outside its range is refused with its
  reason) and the classifier, with refused
  draws at the edge of its tolerance. `tex-scale-gate-mutant` builds the selftest without the Ace gate and passes only
  when the settings cell fails for that reason. `ace-selftest` checks the two keys on the line (every value, the
  refusals, the key order, the report and the words) and that a run with `SR_TEX_SCALE` or `SR_SMART_2D` set stops at
  start. `gpu-texscale-selftest` runs the production path on a Vulkan device
  at render scales 1, 4 and 2, the budget's reclamation included: its Ace line carries `texscale` and `smart2d=on`,
  and its first cell checks that the renderer's factor and filter are the line's and that the report names them; its
  replace-only run, whose line carries neither key, sets the retired variables and checks both features stay off.
  `gpu-mips-selftest` and the `mip-scale` coherence case compare level choice and the full VRAM hash
  before and after scaling solid colours at 1x and 4x, including a rewrite of level 2 alone.
  `tex-scale-selftest` compares each level with a separate scale for all four wrap settings.
  `gpu-texscale-mutant` builds a cache that binds a
  copy without its content check (state, serial and hash) and passes only when the rewrite cell fails for that
  reason.

### 10.11. Full 32-Bit Colour (the Host Twin)

The game's 16-bit render targets are presented in full 32-bit colour without dither (#2050), in both GE renderers.
It is a presentation-only change (section 2.2): it changes only the image the host shows, never what the guest
draws, reads or waits for. The code is the host twin in `src/rt/gpu_sdl3vk/ge_gpu.c` (its header and the comment
at `s_twin`) for the Vulkan renderer, and in `src/rt/ge.c` (the comment at `s_twin_mode`) for the software renderer.

- **How.** Every render target and depth buffer gets a host-only twin at the user's render scale. Every write to the
  authentic image reaches its twin, in order: each render op is drawn a second time into the twin without dither or
  the 16-bit colour snap, and uploads, CPU-write patches, depth uploads, block transfers and destination snapshots
  are repeated on it. Twin passes sample twins, so a render-to-texture chain stays full colour. The presenter shows
  a twin only while it holds every write its image took; otherwise it shows the authentic image and re-seeds the twin.
- **The software renderer.** The same switch turns on a twin in `ge.c`, decided on the renderer's first colour write
  and inert while the Vulkan renderer draws. It keeps one host slot per 2-byte unit of the 2 MiB of VRAM (an 8888
  pixel uses the slot of its first unit; 9 MiB of host memory): the twin's 8-bit colour, and a witness, the exact
  value the authentic write left in VRAM. Each colour write is computed a second time from the same source colour,
  with the same blend and logic op but no dither and no 16-bit colour snap, against the twin's colour where the slot
  is valid and against the authentic pixel where it is not. A slot is valid only while VRAM still holds its witness
  in the same format, so a write the twin does not take (a CPU store, DMA, the fast clear path) shows, and is
  blended against, its authentic value from that pixel on. The twin's alpha is the alpha the authentic write left
  (the stencil, in the target's format, as the Vulkan twin snaps it); a stencil-only write updates it, and a write
  mask over colour bits leaves the pixel authentic. Block transfers within VRAM copy the slots with the bytes. The
  CPU presenter shows the slots (`ge_twin_present_row`), each pixel without a valid slot as the CPU presenter converts it with the twin off.
  `gpu-coherence-selftest` twin-soft checks it on twin-scene's list: guest VRAM equals the twin-off run byte for
  byte, the shown gradients are smooth, and T1 and T3 are within one step per colour channel of the Vulkan twin.
- **Render-to-texture in the software renderer.** Its texture fetches read guest VRAM, so a target drawn from a
  render target's texture takes that texture's 16-bit texels into its twin: twin-scene's T2 shows T1's dithered
  5551 texels in the software renderer, and T1's full colour twin in the Vulkan renderer. Its own blends and its
  presentation are still full colour.
- **Guest memory.** The authentic chain keeps the user's render scale, and nothing reads a twin back. Guest VRAM,
  every readback, every block transfer into RAM and the frame each present commits to guest VRAM are the twin-off
  run's at the same scale, byte for byte (`gpu-coherence-selftest` twin-scene, at scales 1, 2 and 4). Present-source
  captures follow the shown image, so they hold the twin's picture; `SR_GPU_TWIN_CAPTURE=authentic` shows and
  captures the authentic image instead.
- **What the guest can observe (section 11.1).** Each of the four items is unchanged:
  - VRAM bytes and other guest memory: unchanged, byte for byte (twin-scene and twin-soft, above).
  - Readbacks: unchanged. GE and display readbacks, block transfers into RAM and the committed frame read the
    authentic image, as with the twin off (twin-scene).
  - Timing the guest can measure: unchanged. The guest timing model (VBLANK schedule, GE timing, media clocks) does
    not follow host GPU work (section 10.3). The second draw of each render op, and the drain when a twin allocation
    fails, are host waits.
  - I/O speed: unchanged. The twin performs no guest I/O.
- **Default.** Off for a new library. The Ultra graphics preset turns it on (section 10.1, #2280); the other presets
  do not change it, so it keeps the library's value. The player's part "Full 32-bit colour" (the launch line's `twin=on`), choosing Ultra or `SR_GPU_TWIN_COLOR`
  turns it on (see Setting). Turning it on by default needs section 11.2 item 4's "nothing worse" runs: picture-gate
  or route runs on *Hot Shots Tennis* and *LittleBigPlanet*, and a library sweep, each with the twin on against the
  same run with it off (#2050). The launch line carries its key (`twin`, below), which follows section 11.2 item 2:
  a library switch and a per-title switch, each off by default.
- **Setting.** The launch line's `twin=off|on` (section 10.1), a required key: `twin=on` asks for full colour. The
  player writes it from the part "Full 32-bit colour" (`"twin"`, `on` or `off`) on the library's Settings > Enhanced
  page and on each title's own page (sections 10.5 and 10.9); it is off for a new library unless the player turns it
  on or chooses the Ultra graphics preset (the other presets leave it to the library, and a title's own value wins
  over Ultra).
  `SR_GPU_TWIN_COLOR=1` (full colour) or `native` (the twin with the authentic colour, which the identity self-tests
  use), read when the renderer starts (the software renderer: at its first colour write), stays as the developer
  override and wins whenever it is set: unset or empty leaves the choice to the launch line, `0` and `off` are off,
  and any other value prints `TWIN: refused (...)` and leaves it off. When the variable turns off a twin the line
  asked for, the run names `twin` unavailable ("SR_GPU_TWIN_COLOR overrides it") in the report. `gpu-coherence-selftest`
  twin-key turns the twin on through `twin=on` alone, in both renderers, and checks the report, with the variable
  unset and set. A twin that the line or the variable turned on is reported on (`effective.twin` true, and in the
  pause caption), so `SR_GPU_TWIN_COLOR=1` with the key off reports it too; `twin-key --twin-key off --twin 1` checks that. The twin takes effect only in Ace Mode: in an
  authentic run it stays off whatever the environment says, and a request prints one `TWIN: off (the host twin
  needs Ace Mode)` line. When the key asked for it and it does not come up (the `TWIN: unavailable` and `TWIN: off
  for the rest of the run` cases below), the run names `twin` unavailable on stderr and in the report; a twin that
  ran is confirmed, so a run where the renderer never started it is reported as not run (section 10.4).
  Supersampling (section 10.21) also runs the twin, with the authentic colour unless the twin was asked
  for in full colour; a twin that runs only for supersampling is not reported (`effective.twin` stays false,
  and `twin` is not named unavailable); `twin-key` with `--ssaa 2` checks that.
- **Cost.** Each render op is drawn twice at the render scale, and the twins use as much GPU memory as the targets.
  In the software renderer each colour write is computed twice, and the slots take 9 MiB of host memory.
- **Fail-closed.** A GPU without nearest blits of RGBA8 and D16 prints `TWIN: unavailable (...)` and runs without it.
  If any twin allocation fails during the run, one `TWIN: off for the rest of the run (...)` line is printed, every
  twin is freed, and the run continues exactly as a twin-off run at the user's scale (`twin-alloc-fail`). A software
  renderer that cannot allocate its slots prints `TWIN: unavailable (the software renderer could not allocate its
  twin)` and runs without it.
- **Stamps.** `TWIN: on (colour=full|native, scale=<n>x)` at start, and `TWIN: exit (ops=, copies=, reseeds=,
  authentic_presents=, alloc_failures=)` at exit; the software renderer's are `TWIN: on (software renderer,
  colour=full|native)` and `TWIN: exit (software renderer, pixels=, units_copied=)`. Section 10.4 applies: the run
  is an Ace run, refused as evidence.

### 10.12. Texture Replacement

A user-supplied texture pack replaces guest textures in the Vulkan GE renderer (#1880), the way PPSSPP's texture
packs do. It is guest-visible (section 11.1) and admitted under section 11.2, off by default: section 11.3.4 is
its entry, and this section says how it draws. It remains **Experimental**: performance and the absence of
regressions with a real title and pack have not been measured (section 11.3.4). The code is `src/rt/texrepl.c` (the pack reader and the hashes: no GPU, no guest
memory, no network; ZIP packs through the project's own `src/core/nk_zip.c` and its inflater
`src/core/nk_psp_inflate.c`, DDS images through `src/rt/texrepl_dds.c`) and its hook in `ge_gpu.c`'s scaled-copy path
(`tex_xs_offer`, section 10.10).

- **Settings.** A game's Enhanced page (section 10.5) has a **Texture pack folder** row: the player picks the pack's
  folder (one that holds a `textures.zip` is read from that ZIP, below), and the row shows the folder's name, how
  many textures it lists and how many of the images it names are missing, or why it was refused. The folder picked may
  also be one the pack lies in (`nk_texrepl_find_pack`, #2580). When it holds no `textures.ini`, `textures.zip` or
  hash-named image itself, the player looks for the game's own pack folder, where PSP emulators keep it:
  `PSP/TEXTURES/<disc ID>`, `memstick/PSP/TEXTURES/<disc ID>`, `TEXTURES/<disc ID>` or `<disc ID>` below it, letter
  case and a `-` or `_` in the ID ignored. Failing that it goes into the folder's only subfolder, twice at most, never
  into one named for another game, and looks the same way there. The folder found is the one stored, and the pack
  stays where it is: nothing is copied. With nothing found, the folder picked is read as it is. The missing images are
  counted when the page opens or the pack changes, by one look-up for each image, not at each launch. The part
  **Texture pack** (`"texpack"`, on or off) turns it on and
  off for the library and for each title; choosing a pack turns it on for that title. The launch line then carries
  `texpack=on` and the launcher exports the folder as `SR_TEX_REPLACE` (section 10.1), which the runtime also takes
  as a ZIP file's path. `SR_TEX_REPLACE_BUDGET_MB` (1 to 8192, default 256, inherited) bounds the host memory its
  decoded images may hold. Both are read when the renderer starts. The pack is read only in an Enhanced or Ace run
  whose line carries `texpack=on`: an authentic run prints one
  `TEX_REPLACE: off (texture replacement needs Enhanced or Ace)` line when the environment names a pack, and an
  Enhanced or Ace run without the key prints `TEX_REPLACE: off (the launch line does not carry texpack=on)`; neither
  reads it. A pack whose folder, ZIP or `textures.ini` cannot be read or is malformed (a line that is no comment,
  section or `key = value`, no `hash` type, an unknown one, a `textures.ini` over 4 MiB or holding a NUL byte, which
  no text file holds and which would hide the text after it, a damaged or unsafe ZIP) prints
  `TEX_REPLACE: refused (<reason>); the game runs without the pack`, is refused whole, and the run's report names
  `texpack` unavailable: a half-read pack would replace some textures and not others in a way nobody asked for. The
  reason names the pack by its last path component only, and every control character in a reason or note (C0, DEL
  and the C1 range, raw or in UTF-8), which a pack could use to send its own escape sequences to the terminal, is
  printed as `?`; the run goes on unreplaced without waiting on the pack. One image that
  cannot be used (missing, gone since the pack opened, not a regular file, outside the pack folder, over 64 MiB, a
  bad PNG or DDS, the wrong size for its level, over the budget) is skipped: its texture is drawn as the game made it, a
  note says why, and the exit line's `skipped=` counts it once. That is the whole rule: the pack is used whole or not
  at all only for what is read at open (the folder or ZIP listing and `textures.ini`); images are read later, one
  at a time, and each fails alone. The player reads the pack the same way when it is chosen and again before each
  launch, and refuses it with its reason (`TEXTURE_PACK_REFUSED`), as it does a pack whose `[games]` section lists
  other games only (`nk_texrepl_names_game`; disc IDs compare in one form, upper case without `-` or `_`) or more
  than 64, and a folder that is not a full UTF-8 path under 512 bytes. On Windows the player also refuses a device
  path before reading the pack, using `nk_platform_path_is_device`: device namespaces, unsupported extended
  namespaces and a reserved DOS device name in any component of the path, not only the last. Supported
  extended-length drive and UNC filesystem paths remain usable; on POSIX, names such as `NUL` are ordinary
  folder names. Loading a saved choice applies the same path
  check and reports a skipped choice in the settings notice. The runtime checks `[games]` again against
  the run's `SR_DISC_ID` when it reads the pack, so a `textures.ini` changed after the launch check is still refused
  for a game it does not name (a run with no `SR_DISC_ID` refuses a pack that names any game). A refused pack is
  never stored. A stored pack that no longer reads is never used, whole or in part: the card says why and offers
  **Play without the pack**, which starts that run with the pack left out and keeps the stored choice.
- **A pack's ZIP added in the player (#4081).** *Add a texture pack (.zip)* copies the picked file through the checked
  import (`player_stage_import_stream_verified`: written, flushed and read back) into `imports/texture-pack` under the
  data folder. `player_texpack_zip_check` opens the copy with the limits `open_zip` uses, reads it as the runtime
  will, and checks each file's CRC-32, except of a file over 64 MiB, which the runtime never reads. Then one rename
  puts it at `texture-packs/<disc ID>/textures.zip`, over any earlier copy, and that path is stored and exported like
  a chosen ZIP's. Nothing is unpacked. Any refusal, a cancel or a full disk leaves the earlier pack as it was. The
  window that adds the pack keeps `imports/texture-pack` locked (`player_stage_take_inbox`) until the copy is in its
  place, also while it waits for a game to stop, so a second Nakagawa that starts meanwhile leaves the copy alone. A
  copy that a crash left is deleted at the next start. The copy has a name of its own there
  (`PLAYER_STAGE_INBOX_COPY`), and no other file in the folder is ever deleted: a pack a player keeps and picks there
  is copied like any other. Removing the pack or the game, or choosing another folder, deletes that file only;
  choosing the folder the file is in keeps it as the pack. `test_texture_pack_zip` in `test_player_state` covers it.
- **The pack.** The project ships none and never downloads one: it is a folder or a ZIP file the user made or took
  from a community, kept locally. `SR_TEX_REPLACE` names either.
  - *A folder* is read as it is, unless it holds a `textures.zip`: then that ZIP is the pack and the folder's own
    files are not read, as in PPSSPP (a `TEX_REPLACE: note:` line says so).
  - *A ZIP file* (or that `textures.zip`) is read in place: nothing is extracted or written. Its root is the
    archive's top when `textures.ini` is there; otherwise, when every entry sits in one top-level folder (entries
    starting with `.` and the `__MACOSX` folder macOS adds are not counted) and `textures.ini` is in that folder,
    that folder is the root, the way packs are often zipped with their folder. A ZIP with no `textures.ini` in
    either place is refused, as PPSSPP refuses a ZIP pack without one. Names in a ZIP are matched with case
    ignored, as PPSSPP's ZIP lookups ignore it. The archive's whole structure is checked when the pack opens, by
    `nk_zip.c`'s rules (APPNOTE layout, every name safe, no two names equal when case is ignored, no ZIP64, no
    encryption); stored and DEFLATE entries are read, with data descriptors. A damaged structure or an unsafe name
    refuses the pack whole with the reader's code (`TEX_REPLACE: refused (texture pack ZIP refused (ZIP_...)...)`).
    Each file's CRC-32 is checked when it is first read: a damaged image is noted and that texture drawn as the
    game made it, like a damaged PNG in a folder.
  - *`textures.ini`* (optional in a folder; a folder with none reads as `quick`). As in PPSSPP 2.0,
    `;` or `#` starts a comment line. Outside a fully quoted value, `#` starts a comment and `\#` is a literal `#`.
    The reader removes blanks around a key or value and one pair of quotes around a value. A section
    header starts its line and any text after its `]` is a comment, and only the first section of each name is
    read (a later one is noted). `[options]` takes `hash = quick | xxh32 | xxh64` (required), `ignoreAddress`,
    `reduceHash`, `skipLastDXT1Blocks128x64`, `skipLastDXT1Blocks128x128`, `ignoreMipmap` (which PPSSPP uses only
    when dumping) and `version`. The first line of each counts. Use `true`, `false`, `1` or `0` for switches.
    Nakagawa reads skip counts and version as decimal integers from -1000000 to 1000000. An invalid
    skip count gives 0 here. PPSSPP 2.0 can read just the numeric prefix (`2x` gives 2).
    For valid counts, both readers limit the skip to the number
    of 4x4 blocks of the texture (512 and 1024), and a skip that would take all of the hashed bytes is not
    applied, as in PPSSPP 2.0. `[hashranges]` (`addr,w,h = newW,newH`; a range larger than its texture or empty
    is not read, nor is one whose source is larger than 1024 in either direction, with a note) and
    `[reducehashranges]` (`w,h = fraction`, finite and nonzero) keep the last valid line for each texture here.
    PPSSPP 2.0 keeps the first identical key in each section and parses the keys in string order
    (`IniFile.cpp`, `Section::ToMap`). Give each range just once. With `ignoreAddress`, a range
    at address 0 applies to every texture of that size that has no range at its own address, as in PPSSPP 2.0;
    without it only the texture's own address is looked up. The lines are sorted once at open and looked up by
    binary search, so any number the 4 MiB `textures.ini` holds is read.
  - *`[hashes]` keys* follow PPSSPP 2.0's `sscanf("%16llx%8x_%d")` format, with at least
    its first field matched: up to 16 hex digits of key, up to 8 of data hash, then `_<level>`; a field not
    matched is 0. Both readers take the full `<16><8>` name, `<16><8>_<level>`, a 16-digit
    key alone (any data hash), a shorter key, a name with blanks between the two fields, a 25-digit name (the
    25th digit is no level). A level past an `int`'s range, where `sscanf`'s `%d` is undefined, is read as the
    largest or smallest `int` (so `_99999999999` is level 2,147,483,647, a chain no image reaches). A key whose
    part is zero is a wildcard (see **Identity**). A value is a file under
    the pack's root; an empty value marks a texture to leave alone; a value that leaves the root is not read.
  - *Hash-named files* in the root need no ini line: a name of 24 characters, or 26 to 27 with `_` as the 25th,
    before `.png`, `.dds`, `.ktx2` or `.zim`, read with the same `sscanf`. KTX2 and ZIM files are listed
    (so a texture they name matches and no wildcard is tried for it) but not decoded: one note counts them, and
    the texture is drawn as the game made it. A `[hashes]` line for the same key and level replaces a file.
  - *Images.* An image is a PNG or a DDS, told apart by its bytes, not its name. A DDS (`src/rt/texrepl_dds.c`,
    written from Microsoft's published format description, #2580) is one 2D image, with its mip chain if it has one,
    in DXT1, DXT3 or DXT5 (BC1 to BC3), BC7, or 24 or 32-bit RGB whose channels are whole bytes (BGRA, BGRX, RGBA and
    so on), named by the old header or by a DX10 one (BC7 by the latter only); an sRGB format is read as its plain
    one, since a PNG carries no
    transfer curve to the renderer either. Everything else is skipped by name: another format, premultiplied alpha,
    a cube map, a volume, an array, a side of 0 or over 2048, more levels than the size has, or data that ends before
    the last level does. The sizes in the header are checked before any memory is allocated from them.
  - *Mip levels.* The lines and files of one key make its mip chain as PPSSPP's alias map does: the last entry
    for each level counts; levels are taken from 0 up while they follow one another (a gap ends the chain, with
    a note). A `[hashes]` value with `|` names several levels here. PPSSPP 2.0 skips a line containing `|`
    in the value and uses that separator only internally. Use one line per level for both readers. A blank
    name ends the chain; at most 12 levels. A key whose entries do not start at level 0 (a negative level sorts
    first), or whose level 0 is blank, has no chain: the texture is left alone. When level 0's file is a DDS with
    levels of its own, those are the whole chain and the files listed for other levels are not read, with a note.
    Otherwise a level counts only when every level below it is a readable image and level *n* is level 0's size halved
    *n* times (at least 1). PPSSPP 2.0 also stops at a change of image format or after a DDS file.
    `nk_texrepl_lookup_chain` gives the renderer the levels it can use: none
    below the image's 1x1 one, so files a pack lists past it, as one made from a dump does for a small image, are
    not read.
  - *Reported, not applied:* `[filtering]` (the game's own filtering is kept), `[games]`' per-game ini
    overrides (its list of disc IDs is read, as **Settings** says), `saveIndexed`, and any key or section this reader does not know, one `TEX_REPLACE: note:` line
    each. A texture `[indexed]` marks (`true`, `1` or `gpu`, looked up with the same wildcards) is not
    replaced: its image holds palette indices for the game's palette to colour, which this build does not draw.
- **Identity.** As in PPSSPP 2.0, the high half of the 64-bit key holds the address (30 bits) and the low
  half starts with the size code. The quick or xxh hash of the guest bytes follows as a separate 32-bit field.
  For ordinary palette replacements, XOR the low half with the palette's XXH32 hash (seed 0xC0108888)
  and the CLUTFORMAT command word, including opcode byte 0xC5. Hash the last CLUT load's byte count
  plus the start offset in bytes, capped at the largest load seen. With no palette load yet, Nakagawa
  hashes 16 or 256 entries. Both readers try the full name, then the low half alone, the key without
  the data hash, the low half with the data hash, the address with the data hash, the address alone
  and finally the data hash alone. With `ignoreAddress` they clear the address and skip forms that keep it.
- **Which textures.** Any texture, with or without mip levels of its own, that is not a render target at any level
  and whose guest bytes the renderer can read directly. The image may be any size up to 2048 texels a side, larger or
  smaller than the texture and of another shape, and it stands for the whole texture, or for the part a
  `[hashranges]` line gives it.
- **Where an emulator pack can differ.** These are source comparisons with PPSSPP 2.0 (`30ac244e`),
  chiefly `GPU/Common/TextureReplacer.cpp` and `GPU/Common/ReplacedTexture.cpp`.
  - *512-high textures.* Without a matching range, PPSSPP shortens the hash height to `maxSeenV` only
    for values from 1 to 511. Nakagawa passes 0 and uses all 512 rows. Set a range if the heights differ.
  - *Image size.* PPSSPP 2.0 refuses a side of zero or over 8192 texels. Nakagawa accepts 1 to 2048.
  - *Image formats.* Nakagawa skips KTX2, ZIM and DDS formats outside the list above. PPSSPP 2.0 can
    load some KTX2 and ZIM images. Its DDS support depends on the graphics device and excludes non-FourCC DDS.
  - *`[indexed]` and `[filtering]`.* An indexed texture is not replaced (above); a `[filtering]` line's filter
    is not applied.
  - *`[games]` overrides.* A pack that keeps per-game settings in a second ini named by `[games]` is read with its
    main `textures.ini` only.
  - *The address in the key.* Without `ignoreAddress` (which needs `xxh32` or `xxh64`), a pack names textures
    by the guest address they were loaded at in the run it was made from. They match here only when the game
    loads them at the same address, so on the same disc version and with the same memory layout; this project's
    HLE allocator has not been checked against PPSSPP's placement, so a pack made in PPSSPP without
    `ignoreAddress` may miss textures here that PPSSPP finds.
  - *PPSSPP 2.0's `[hashranges]` rules.* `texrepl.c` follows the range rules PPSSPP 2.0 added: with `ignoreAddress`,
    a range at address 0 applies to every texture of that size that has no range of its own (not under a quick
    hash, where 2.0 clears `ignoreAddress`); a range whose source is larger than 1024 in either direction is not
    read; and the two `skipLastDXT1Blocks` counts are held to the texture's block count and applied only when they
    leave bytes to hash. Nakagawa keeps the `|` syntax from `3bc60270` and checks every level's path
    ([#4137](https://github.com/Jstar269/nakagawa-recomp/issues/4137)).
  - *Render targets and unreadable sources.* A texture the game renders to, or whose bytes the renderer cannot
    read directly (`tex_source_ptr`), is never hashed or replaced.
  - *Case in a folder.* PPSSPP 2.0 uses the file system's case rules on Windows and the storage provider's
    rules for Android content URIs. Elsewhere it retries without regard to case. Nakagawa opens a folder pack's
    files by their exact name, so on a case-sensitive file system (Linux, Android) a `[hashes]` value whose case
    differs from the file's does not load. ZIP packs ignore case everywhere.
  - *Refused here.* Nakagawa refuses an entry outside a section, an indented or unfinished header, a
    missing key or `=`, or an unescaped `#` inside a key. PPSSPP can keep malformed lines as comments
    and puts entries before the first header in an unnamed section.
    If PPSSPP cannot open `textures.zip`, it tries the folder. Nakagawa refuses the pack. A ZIP with ZIP64
    (more than 65,534 entries or 4 GiB), encryption, a method other than stored or DEFLATE, or a name
    `nk_zip.c` refuses (a Windows-reserved name or character, a `.` or `..` folder, two names equal when case is
    ignored) is refused. PPSSPP's bundled libzip supports ZIP64, but the reader supplies no password for
    encrypted entries. Other methods and names depend on the library and the storage path.
    Nakagawa also refuses a DEFLATE entry, `textures.ini` included, packed
    in more than its declared size plus an eighth plus 64 bytes: no archiver we measured (Python `zipfile`, 7-Zip,
    Windows `tar.exe` and `Compress-Archive`, at every level) comes near that (stored blocks cost 5 bytes in
    65,535), so the rest is padding a reader would have to work through. An encoder that flushes after every few
    bytes can pass it, and such an entry is refused. A `textures.ini` over
    4 MiB refuses the pack. Nakagawa skips a folder file that is a link or junction leading out of the pack, a
    device or FIFO, a name the ZIP reader refuses (`CON.png`, `CON .png`, `a.png.`), a file over 64 MiB, a PNG with
    any chunk's CRC wrong, a PNG whose image data unpacks to more or less than its `IHDR` implies, a bad
    Adler-32, bytes after it inside the image data, and a grey or RGB `tRNS` naming a sample outside the
    image's depth. A second `PLTE` is refused and a `PLTE` in a grey image ignored. Nakagawa keeps a
    palette longer than its depth can index and its matching `tRNS` transparency values.
  - *PNG differences.* PPSSPP 2.0's bundled libpng17 defaults to rejecting critical CRC errors and
    warning and discarding the chunk for ancillary CRC errors. An Adler-32 mismatch can produce a warning.
    For a 4-bit palette with 256 entries it keeps 16 and drops a 256-entry `tRNS`, leaving the image
    opaque (`pngread.c`, `pngrutil.c`). A build using system libpng can differ.
- **How it draws.** The image is stored as the entry's scaled copy, at its own size. The PSP's sample-point rule
  (section 10.10, "Sampling") runs in steps of a guest texel that put a whole number of steps on each texel of the
  image, so nearest filtering shows every one of them: 3 steps for an image three times the size, 5 for one 2.5
  times (`nk_texrepl_lattice`). A step is an eighth of a texel at the finest, so an image more than 8 times its
  texture, or of a ratio eighths do not divide, can show a texel up to a sixteenth of a guest texel off under
  nearest filtering; linear filtering blends as before.
  - *A texture with one level* that the game filters linearly when minified is drawn with the image's own mip levels,
    when it brings any: the level follows the draw's gradients for each device pixel, as a host mip chain's does
    (section 10.16). Filtered nearest, it is drawn with level 0 alone.
  - *A texture the game mip-maps* (#3397) is named by its level 0, like any other, and its copy gets as many levels as
    the game samples, each level 0 of the image halved. The level of detail stays the game's: the level a draw of the
    game's texture would take, constant, sloped or automatic, is the level it takes of the image. The levels come
    from the pack (a DDS's own, or the files listed for each level); the ones it does not bring are made from the last
    one it does, on a worker, by area in linear light and weighted by alpha (`nk_tex_mips_halve`), and until they are
    made the texture is drawn as the game made it. A texture whose levels do not each halve the one before is always
    drawn as the game made it. xBRZ still scales only textures with one level.

  An image with every level it needs is finished work, so no worker is involved, and
  it is normally stored in the draw that finds it. Storing goes through the collect step scaled copies use, which
  takes the oldest finished job first and stops at the per-present upload cap (section 10.10), so with xBRZ also on,
  or with several large images first drawn in one scene, a later image waits for a later present; until it is
  stored the texture is drawn as the game made it, never stale. A replacement is tried first; xBRZ scales a texture the
  pack leaves alone. A draw that maps one texel to one pixel keeps the replacement: the rule that binds the
  unscaled texture for xBRZ copies never applies to a pack's image, which the pack's author drew.
- **Never stale.** The copy records the cache entry's upload and the content hash it was made from, as scaled copies
  do; the hash covers every level the game samples, so new bytes in any of them retire the copy. A texture the guest
  rewrites is looked up again: its new content is replaced by the image the pack lists for
  it, or scaled or drawn as made, and the old image is never drawn. Replaced content that returns is replaced again.
- **Budget.** Decoded images stay in host memory up to `SR_TEX_REPLACE_BUDGET_MB`, the least recently used dropped
  first (taken from the tail of a list, so making room never scans the images) and decoded again when next
  needed; an image the budget cannot hold is counted (`over_budget`) and its texture drawn as made. An image
  dropped and wanted again is decoded again at once the first time; after its kth decode (k from 2) its next
  2^(k-1) - 1 lookups, at most 65,535, draw the texture as made and are counted (`deferred`), and a note says it
  was evicted and decoded again. Two images taking turns in a budget for one thus cost about 2 log2 n decodes
  over n lookups, not n. Each file is held once, however many keys or mip levels name it. While every held image
  is in use, an image whose size is known and does not fit is not read again until one is released; one larger
  than the whole budget is never read again. The copies share the GPU budget of `SR_TEX_SCALE_BUDGET_MB` (by default an eighth of the GPU's memory, 512 MiB to 2 GiB) and its
  reclamation (section 10.10).
- **Guest memory and files.** Texture bytes are read through the same host view the cache's content hash reads;
  nothing is written to guest memory, the CLUT or a texture source. Files are read only from inside the pack's root,
  the folder or the ZIP (a name or `[hashes]` value that leaves it is refused); a ZIP is never extracted, a
  DEFLATE entry being unpacked in memory straight into a buffer of its declared size; nothing is uploaded and no network
  connection is made. A folder's files are checked on the handle opened, not the name: one is read only when it is
  a regular disk file (Windows: `GetFileType` is `FILE_TYPE_DISK` and it is no folder; POSIX: `fstat` says
  `S_ISREG`, the file opened without blocking so a FIFO is refused at once) whose final path, links and junctions
  resolved (`GetFinalPathNameByHandleW`; `/proc/self/fd` or `realpath`), is inside the folder's own final path.
  On Windows every file is opened with `SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION`, so a link to a named
  pipe gives the pipe's server no more than the user's identity, never the right to act as the user, before the
  handle check refuses it. A name the ZIP reader refuses (a device name such as `CON.png`, `COM1.png` or `CON .png`, blanks before the
  extension dropped as Windows drops them; a trailing dot or space; a character Windows refuses) is not opened at
  all. That rule is a first line only; the handle check above is the guard. Reads are capped: `textures.ini` at 4 MiB, an image at 64 MiB,
  in a folder or a ZIP alike; a ZIP image's data is unpacked only up to the size it declares, and a ZIP whose
  entries declare more than 8 GiB unpacked in all (`NK_TEXREPL_MAX_PACK_BYTES`) or hold more than 65,534 entries is
  refused whole. What a pack holds in memory is its index (about 80 bytes an entry, from the bench below) and the
  decoded images, which the budget bounds. A folder's `textures.zip`, and a ZIP named as the pack, is opened only when it is a
  regular file (the folder's inside the folder); the ZIP reader then opens it again by name, on every platform,
  so a file swapped in that moment is not caught by the handle check, though the ZIP's own checks still apply. A
  PNG is checked before any pixel memory is allocated: the signature, `IHDR` first with 1 to 2048 texels a side
  and a pixel format the PNG standard defines, every chunk whole with its CRC right, `PLTE` and `tRNS` where and as
  long as the format allows, the `IDAT` chunks one after another, and `IEND`; its pixels (width x height x 4 bytes)
  must fit the budget, and the image data, all `IDAT` chunks together, may be at most R + R/8 + 70 bytes, R being
  the size `IHDR` implies (each row's filter byte and bytes, each Adam7 pass's rows): stored blocks need R plus 5
  bytes for each 65,535, and an image whose data is longer is refused by name ("its image data is N bytes, more
  than R can need"), so a small image cannot carry megabytes of empty blocks for the reader to work through. The
  reader decodes PNG itself: the image data is unpacked by the project's inflater (`nk_psp_inflate.c`) straight
  into a buffer of exactly R bytes, and data that would unpack past it stops there and refuses the image, so a
  small PNG cannot make the reader allocate or work beyond what its `IHDR` declares; the Adler-32 must follow the
  stream's last block at once. The inflater builds the fixed Huffman tables once per stream, not once per block,
  and the ZIP reader's CRC-32 table is a constant. The memory one decode takes, at most the file (with a DEFLATE
  ZIP entry, its packed bytes too, while they are unpacked), then the joined image data and the R-byte buffer,
  then that buffer and the pixels, is recorded in the pack's statistics (`decode_peak`); for the largest image,
  2048 x 2048 at 16 bits a channel, R is 32 MiB and the joined data at most 36 MiB, so a 64 MiB file with its
  data in several `IDAT` chunks peaks at 132 MiB (one `IDAT` chunk is unpacked where it lies, with nothing
  joined). Reading such a file from a DEFLATE ZIP entry, whose packed size may be 9/8 of the file and 64 bytes
  more, peaks at 136 MiB and 64 bytes while it is unpacked, before the decode starts. Every DEFLATE stream the
  shared inflater unpacks (a PNG's, a ZIP entry's, a CSO block's, a module's gzip payload) may have at most 64
  dynamic Huffman blocks and one more for every 64 bytes it has written (`NK_INFLATE_DYNAMIC_FREE`,
  `src/core/nk_psp_inflate.h`), so the code tables it costs follow its output. 64 is half zlib's smallest block
  (127 symbols at memLevel 1), so no stream zlib writes without flushing can be refused; its smallest blocks
  and a flush every 513 bytes used at most 0.25 of it, measured. A PNG refused by it says so in its note. `nk_texrepl_decode_png` is the same check and decode, for a caller with bytes of its own.
  One file is read, checked, decoded, noted and counted against the budget once, however many `[hashes]` lines
  or names reach it: names are first grouped as written, and before a file's bytes are read its identity (the
  ZIP entry a name resolves to, case ignored; a folder file's volume and 128-bit file ID, or device and inode) is
  looked up among the files already read or found damaged, so another case, an 8.3 name or a link shares the
  first name's image, or its refusal. A file whose system gives no file ID has no identity and is read under each
  name, as distinct files would be. A file refused before it is read (over 64 MiB, not a regular file, outside
  the pack) is noted once for each name that reaches it, which costs no read. Identities are kept while the pack
  is open, so a file deleted and replaced meanwhile may share the old file's image under a name not yet read;
  the table, outside `index_bytes`, takes 36 bytes a slot and is kept at most half full: at least 64 slots, and
  under four for each file read or found damaged just after it doubles.
- **Sorting.** The index, the hash ranges and the ZIP reader's name and offset checks sort with one project heapsort
  (`nk_zip_sort`, at most about 2n log2 n comparisons whatever the order), not the C library's `qsort`, which
  some C libraries make quadratic for a crafted order.
- **Stamps.** `TEX_REPLACE: on (hash=, entries=, notes=, budget_mb=)` at start, followed by the line section 11.3.4
  describes and one `TEX_REPLACE: note:` line for each thing read and not applied (a file that cannot be read or decoded is
  noted at its first use, when it is found, not only counted), and at exit `TEX_REPLACE: exit
  (lookups=, hits=, misses=, left_alone=, queued=, bound_draws=, loaded=, load_failed=, skipped=, over_budget=, evicted=,
  cache_peak_mb=, decode_ms=)`. Section 10.4 applies: the run is an Ace run.
- **Current limits.** When the Vulkan renderer first needs a replacement image, it loads and decodes it on the
  same thread that draws the game. If the image is in a ZIP, that thread unpacks it too. KTX2 replacements
  are not supported.
  For a texture 512 pixels tall, Nakagawa does not use the rows the game draws to decide how much to hash.
  A matching `[hashranges]` entry can limit which pixels go into the hash. Nakagawa first looks for the texture's
  address and size. If there is no match and `ignoreAddress` is on, it tries address `0` for the same size.
  This fallback works with `xxh32` and `xxh64`, not with `quick`. The range affects how Nakagawa identifies the
  texture, and the replacement image is drawn over that part of it.
  No side of an image may pass 2,048 pixels. Textures marked `[indexed]` are not replaced. The renderer does not
  apply `[filtering]` settings or load per-game settings files named in `[games]`.
  To use a `textures.zip` in place, choose its folder. **Add a texture pack (.zip)** copies the ZIP instead.
- **Dump.** A player who wants a pack for their own game makes it from the game itself: in an Enhanced or Ace run
  on the Vulkan renderer, the pause menu's **Settings > Dump textures** (`gegpu_texdump_start`, started from
  `gui.c`) writes every texture the Vulkan renderer's texture cache takes from then on (not one drawn only by the
  software rasterizer, nor one larger than 512, which no pack can replace either), each level once, as an RGBA PNG
  named the way the
  folder's pack names it (`nk_texrepl_file_key`), `<16 hex cache key><8 hex hash>.png` and `..._<level>.png` for mip
  levels, into `<user data>/texdump/<disc ID>` (`sr_texdump_folder`: one folder a disc ID, never shared). Before
  anything is made or written there, the dump's folder check (`sr_texdump_folder_problem`) requires
  strict UTF-8, a full path on this host (`nk_platform_path_is_absolute`), shorter than 512 bytes (the length a pack
  folder may have, so the folder can be chosen as the pack as it is), and no `\\.\` or `\\?\` namespace prefix
  (including extended-length filesystem forms, unlike the pack choice above); a refusal says which, without
  naming the path. What is written is always the game's own
  texture, decoded from guest memory and named by its own content: a texture drawn from a scaled copy, a softened
  copy (soft shadows, section 10.23) or a pack's image is dumped as the stock texture under the stock name, the
  file a pack would replace, never the copy or the image the frame shows. A texture
  already in the cache is written the next time it is drawn. A folder without a `textures.ini` gets one first
  (`hash = quick`, and a `[games]` line for the run's `SR_DISC_ID`, so the player knows whose pack it is; the reader
  takes a line that names `textures.ini` itself as the game list, not as an override), and the folder is then read as
  a pack whose hash kind, ranges and `ignoreAddress` name the files, so the same folder, its images enlarged by any
  tool the player likes, is a pack that lists what was dumped; a `textures.ini` the player edited (another hash,
  ranges, `ignoreAddress`, which drops the address from each name) names the files of later dumps too, and one that
  does not read refuses the dump with its reason. Skipped and counted: render targets sampled as textures and movie
  pictures (the spans `sceMpegAvcDecode`, `sceMpegAvcCsc`, `sceMpegBaseCscAvc` and the PSMF player's video output
  wrote in the last 120 VBLANKs, `sr_video_frame_note`), which are frames, not loaded textures; textures with no
  pack identity (no power-of-two size, or a source the renderer cannot read directly); and a content hash of 0 (the name a pack gives every content
  at an address). An address whose content is new in 30 presents in a row (at most 4 presents apart) is an animation
  or a movie drawn as a texture: it is no longer dumped, with one `TEX_DUMP: note:` line, and the row counts it,
  until its content has held still for 300 presents (a font cache that has finished typing, a streaming slot that
  settled); then it is dumped again. A texture skipped as a movie picture or for its changing address is looked at
  again once that no longer holds, so a texture the game loads where a movie played is not lost. A file already in
  the folder is never written again or replaced, with one exception below:
  each PNG (compressed with fixed-Huffman deflate, `sr_png_encode_rgba`) is written to a temporary file and moved
  into place only while no file has the name (`sr_file_publish_new_tagged`, `nk_rename_noreplace_utf8`), so an image
  the player enlarges in place is kept even when it is saved during the dump. The exception is a mip level's file
  the dump wrote itself: a level from 1 up is named for level 0's content, not its own, so the game can change
  the level under the same name. When a later dump finds such a file holding another level than the one drawn,
  a worker replaces it (written whole to a temp file and renamed over it), counted in `written=`, under the file
  limit and the budget of disk bytes a new file has (the check's own reads and decodes are host memory beyond
  that budget), but only when
  the file is the dump's own: a PNG at the level's size whose bytes are what the dump's encoder makes of its
  pixels. Any other file at the name (an enlarged image, or one another program saved, at any size) is the
  player's and is kept as it is, counted in `already_there=`, as is a file that already holds the level drawn.
  A replacement that cannot be made (the temp file cannot be written, or the host refuses the rename, as Windows
  does over a file the player marked read-only or holds open) removes its temp file and keeps the old file,
  counted in `already_there=` and said once a stretch in a `TEX_DUMP: note:` line; it does not stop the dump.
  Level 0's file is named for its own content, so it is never outdated. The check and the rename are not one
  step: a file the player saves at that name in between is replaced. Every file call is the platform layer's
  wide-path one, so a user data folder under a user name that is not ASCII works. Nothing the guest can observe
  changes: each texture is decoded from guest memory, on the guest thread, into a buffer of its own, and written to
  disk, never to guest memory; files are written only inside the folder. The encode and the write run on the
  texture scaler's worker threads as work jobs (`tex_scale.h`, `nk_tex_scale_submit_work`), so the guest thread
  never waits for either. The dump still costs frame time: each new level is hashed, decoded, copied and looked up
  on disk on the guest thread, and the workers share the CPU with the game, so scenes where many textures first
  appear can run less smoothly while it is on, and turning it off returns to normal. One pair of runs on Hot Shots
  Tennis (one run each way, a match, real speed, not profiled) measured a mean frame time of 16.69 ms off and
  17.39 ms on, p99 17.67 ms and 32.99 ms, and about 4 % fewer frames presented, with menus unchanged; earlier pairs
  were mixed, so this is one measurement, not a bound. A finished file is counted when the guest thread takes it
  back (at the next texture it
  looks at, the next present, or when the row is read). A level is handed over only when the workers' queue (its
  64 slots and 128 MiB of host memory, shared with scaling) has room; when it has none, the level is not dropped: it
  is counted (`queue_full=`), said once a stretch in a `TEX_DUMP: note:` line, and the texture is looked at again
  on its next draw. Dump jobs compete with xBRZ jobs for those workers and with both scaled copies and finished
  replacement and soft-shadow images for queue slots and host memory. A burst of dump writes can therefore delay
  a scaled, replacement or softened image; until its copy is ready and uploaded, the renderer draws the guest
  texture and tries again on a later draw. Replacement PNG decoding and shadow softening still run on the
  renderer thread. There is no separate dump pool or
  priority reservation, and no measured bound on this contention for v0.1.0. A file being written is not handed
  over twice. When no worker thread could start, the jobs run
  on the guest thread, as scaling does then. Three things stop the whole dump, each with `TEX_DUMP: stopped
  (<reason>)` and `Stopped: <reason>` on the row: `SR_TEX_DUMP_BUDGET_MB` (1 to 65536, default 4096), the bytes a
  run writes; `SR_TEX_DUMP_MAX_FILES` (1 to 1000000, default 20000), the files a run writes; and the first file that
  cannot be written, a full disk included. A file still being written holds its largest possible size
  (`sr_png_encode_bound`, 63 + (9 R + 17) / 8 bytes for R raw bytes) of the budget and a place under the file
  limit until it is taken back, so neither is ever passed: a level that does not fit waits for its next draw while
  any file is being written, and stops the dump, unwritten, when none is. Files already handed over when a write
  fails still land or fail on their own, and are counted. The budget and the file limit are
  the run's, so the dump stays stopped when it is turned on again; after a failed write, turning it on again tries
  again. Each variable takes a whole decimal number in its range and nothing else. While on, the row says how many
  files the run has saved. The switch is the run's alone, off at every start unless `SR_TEX_DUMP=1`, and never
  saved, and an authentic run has no row; `SR_TEX_DUMP=1` starts it with the run (`gui.c`), so a dump also holds
  what the game shows before the first pause and a script can take one unattended, and a run without the Vulkan
  renderer (it failed to start, the GDI window, the offscreen presenter) refuses it with a `TEX_DUMP: refused`
  line that names the renderer, before any folder is looked up, so a refused start makes no folder. The launcher
  always exports `SR_TEX_DUMP` empty (`nk_launch.c`), so the variable works only for a runtime started by hand: a value left in the environment never makes the games the library starts write their
  textures. Stamps:
  `TEX_DUMP: on (hash=, budget_mb=, max_files=; ...)` when started, `TEX_DUMP: refused (<reason>)` (the row shows
  the reason too; a reason that names the folder names only its last component, never a full path), and
  `TEX_DUMP: off` and, at exit, `TEX_DUMP: exit (written=, already_there=, skipped=, changing=, failed=,
  queue_full=, writing=, mb=)`. At the end of a run the dump waits, for at most 10 seconds, for every file handed to
  the workers, so `writing=` is 0 there unless a worker did not finish in that time; then a `TEX_DUMP: note:` line
  says so, `writing=` counts the files left, and a temp file can be left beside one. **Even an ordinary exit can
  therefore leave an incomplete dump**; the 10-second bound and unfinished-file count are intentional, not a
  promise that every queued file has reached disk. That end runs at a normal exit
  (`atexit`), at `sceKernelExitGame`, and at every stop that ends the run with `_Exit`, which skips `atexit`: each
  calls `sr_texdump_exit_finish` beside its video recording's finish (`SR_EXIT_AT_VBLANK`, `SR_WATCHDOG_EXIT`, the
  `SR_FBDUMP` capture exit and its no-framebuffer stop, an unsupported import, an unregistered NID, a guest fault,
  a failed route check, a refused `SR_SAMPLE_SPEC`, the libfont start-up stop, an enhancement data mismatch, and a
  failed guest exit; `tools/test_dispatch_fatal_policy.py` requires it of every such stop). One `_Exit` finishes
  neither: the verify harness's `--hard-exit` (`src/rt/verify_harness.c`, a verify build's own test program), which
  links no renderer, display or player, so no dump or recording can run there. An end reached on a
  thread other than the one that draws does not wait and says what it leaves. A crash, or an `abort()`, finishes
  nothing: what was queued is lost and a temp file can be left. The PNG encoder's CRC table is constant, so the
  workers share no state while they encode.
  The project ships no texture and no upscaler: the images are the game's copyrighted images, from the player's own
  copy of the game, and stay on their PC.
- **Tests.** `texrepl-selftest` checks the hashes against values taken from PPSSPP's own code and published xxHash
  vectors, the ini line and file-name rules, every `[hashes]` key form above, the mip chains (from ini lines and
  from files, gaps, `|`, a negative or missing level 0, a level of the wrong size), the lookup order with its last
  wildcard, palette identity (against PPSSPP's formula worked out separately, with a pack file named the way PPSSPP
  names it), `[indexed]`, malformed packs, path escapes and the budget, on synthetic packs; and ZIP packs written by
  the test: `textures.ini` at the top (DEFLATE-compressed by zlib itself) or in one top-level folder, stored,
  DEFLATE and data-descriptor entries, names in other case, a folder's `textures.zip`, a damaged image, and
  ini-less, two-folder, cut, `..`-named, malformed and bzip2 archives refused whole; a small PNG cut at every
  length and with every byte flipped (all refused), its image-data bytes flipped with the CRC made right (each
  decodes at its size or is refused), `IHDR` sizes of 0, 4096 and 2^31 and a 2048x2048 one over a 1 MiB cap, and
  bad images in a pack skipped, noted and counted once; device names, a trailing dot, a junction or link out of
  the pack (a file link in it still read), a FIFO image and a FIFO `textures.zip` (POSIX), a `textures.ini` over
  4 MiB, and a missing pack's message carrying no folder above it; every `IHDR` pixel format over the same data,
  and a seeded pass of 30,000 random mutations (1 to 8 bytes, CRCs made right) over three images, each decoded
  within its `IHDR` size or refused; images deleted after the pack opened, skipped at once; and, through
  `nk_texrepl_open`, every ZIP refusal: absolute, drive-letter, backslash, `..` and device names, duplicate names
  and names equal but for case, ZIP64, encryption, a local header that disagrees with the central directory,
  overlapping entries, a central directory outside the file, the archive cut at every length, entries declaring
  12 GiB, and an image declaring 100 MiB or unpacking past its declared size (skipped, the rest of the pack used).
  The selftest also writes PNGs of its own (stored and fixed-Huffman DEFLATE, one or several `IDAT` chunks, every
  filter, Adam7, palette and `tRNS`, 1- to 16-bit) and decodes each with this reader and with stb_image
  (`third_party/stb`, used only by the test), which must agree to the byte; image data longer than the image is
  refused, and 60,000 seeded mutations of those seeds must be refused by both or decoded alike. PNGs with their
  CRCs and Adler-32 right meet each of the decoder's own checks (a palette index past `PLTE`, filter type 5, a
  wrong Adler-32, a `PLTE` of 4 bytes or 257 entries, an RGB `tRNS` of 4 bytes, a second `PLTE`, a chunk between two `IDAT`s) and
  are refused for that reason (DDS files have cells of their own: exact texels of each format worked out by hand, 1,024
  seeded BC7 blocks in each of its eight modes against two other decoders' output, a file cut at every length, each
  header field wrong in turn, 20,000 seeded header changes, and a pack whose DDS holds
  its texture's chain), and a 4-bit palette image with 256 `PLTE` entries and a grey image with a `PLTE`
  decode as stb_image decodes them. A 1x1 PNG whose
  data unpacks to 64 MiB, listed under 81 wildcard keys, is skipped 81 times within the time bound, nothing cached,
  `decode_peak` within the file's size and 4 KiB, the file read and refused once (its data, over R + R/8 + 70
  bytes, refused before it is unpacked), and a 1024 x 1024 one unpacking past its size refused within 5 s; a ZIP
  image and a `textures.ini` behind 1 MiB of empty DEFLATE blocks are refused at open. The three shapes of the
  security review's slow decode each have a cell: a 1x1 PNG whose 64 MiB of data is all empty fixed-Huffman
  blocks, and one all empty dynamic blocks, refused by the input bound before any Huffman table is built; 5.6 million empty ancillary
  chunks before a good 1x1 image, decoded within 2 s (each chunk's CRC-32 from the constant table); 1 MiB of
  empty fixed blocks building the Huffman tables exactly twice, counted in the selftest's build
  (`NK_INFLATE_COUNT_BUILDS`), where tables built per block came to about 1.7 million; the Adler-32 one byte late refused;
  and the largest image the bound lets through, 2048 x 2048 at 16 bits a channel holding 36 MiB of empty dynamic
  blocks, refused by the dynamic-block budget after 64 blocks' tables (77 ms measured, 3.1 to 3.4 s before it), and the same image with
  the most empty dynamic blocks the budget allows (64, then one after every 64 bytes it writes) decoded within 5 s
  (722 ms measured, 2.05 s under AddressSanitizer); 64 empty
  dynamic blocks unpack, a 65th is refused after 64 blocks' tables, and 2 KiB written first earns 32 more, not 33;
  400 KiB in dynamic blocks of 300 bytes, and in blocks of 513 bytes each followed by a flush's empty stored block,
  unpack. Two images taking turns in a budget for one, 1,000 rounds, are decoded 16 to 24
  times, every lookup either served or `deferred`; 40,000 held images make room for one 200 x 200 image within
  0.25 s, all 40,000 evicted; a DEFLATE ZIP image's `decode_peak` counts its packed bytes beside the file. A
  `textures.ini` key holding ESC, a UTF-8 CSI, a raw CSI byte and a cut UTF-8 sequence, and a refused line holding an OSC sequence, reach the notes and
  the refusal with `?` for each control character; a level of `_99999999999` is level 2,147,483,647; a NUL byte
  refuses the pack, naming its line; the sort is checked on every order up to 7 items, against its comparison bound on
  McIlroy's adversary and on the order that costs the C library's `qsort` most; then 16,384 `[hashes]` lines,
  16,384 `[indexed]` lines, 16,384 lines each of `[hashranges]` and `[reducehashranges]`, and a 16,384-entry ZIP (names and local headers) in that order open within a bound on
  the comparisons their sorts make, counted at the comparison functions in the selftest's build
  (`NK_SORT_COUNT_COMPARES`), so a sort that went back to `qsort` fails where `qsort` has such an order. A good
  image and a refused one, each listed under 81 keys, are read once (`reads`), the good one decoded and held once,
  and so is one file named 81 ways (case spellings in a ZIP and in a Windows folder, links in a POSIX folder), and
  a damaged ZIP entry named 81 ways is unpacked and refused once.
  With the budget full of pinned images a third is read once, not on each lookup, and served once they are
  released; a mip level whose image is the wrong size is not decoded, nor read again when that size is already
  known; a chain whose level 0 image proved unusable through another key serves none of its higher levels;
  `[hashranges]` lines are checked for the last line winning, a non-finite fraction noted, and 175,000 lines in
  reverse order (4.0 MB) read within 5 s and the comparison bound. These cells are fixed and seeded mutations, not coverage-guided fuzzing; the selftest also runs under
  AddressSanitizer and UndefinedBehaviorSanitizer on Linux. A file link needs Developer Mode on Windows. Without it
  that check does not run there: the selftest names the cases left out and exits 77, which `texrepl-selftest`
  reports as a SKIP, not a pass. On Linux a link or FIFO that cannot be made is a failure. `test_nk_zip` checks the
  reader's options: DEFLATE read only when asked, its level bits, damaged, short and long streams, a stream that
  stops at its declared size before a bad block, empty-block padding at and past its limit, data descriptors, device
  names with blanks before the extension, and the caps. `texrepl_selftest --bench N` measures an N-texture synthetic pack as a folder and as
  a ZIP (open, lookup and first-use times, index size and process memory). `gpu-texscale-selftest`'s `replace` cell runs the production path on a Vulkan device: a
  listed texture drawn from the pack's image from the draw that finds it, even with the 1:1 rule on, with
  `SR_TEX_REPLACE` alone and with xBRZ also on; a rewrite to unlisted
  content never drawn from the old image; the content returning replaced again; and neither an authentic start nor an
  Enhanced start without `texpack=on` reading a pack. Its
  `replace-only` run, whose line carries `texpack=on`, refuses a stored pack that no longer reads (its folder gone,
  its `textures.ini` naming no hash type or one the reader does not know), a budget out of range and a start that
  names no folder, the renderer going on without the pack. Its `replace-size` cell draws images 2.5 and 10 times the
  texture, uneven, equal and smaller, and one for a hash range, and checks every pixel; its `replace-mips` cell
  checks which of an image's own levels each render scale shows; and its `replace-chain` cell draws a mip-mapped
  texture at each constant level and at each automatic one, with a pack that brings every level and one that brings
  level 0 alone, and checks that new bytes in level 2 retire the copy. Its `replace-tiny` cell draws 1x1 and 2x2 images
  listed with more levels than they have, and its `replace-target` cell checks that a texture with a mip level in a
  render target is not replaced. The same cells run under the host twin, pixel
  for pixel. `tex-mips-selftest` checks how a missing level is made, and `tex-scale-selftest` that a worker makes it.
  `texrepl-selftest` also finds the pack below a chosen folder in each of those places, never another game's, and
  counts the images a folder and a ZIP name and do not hold. `ace-selftest` checks the key (optional, off when
  missing, on or off only, written after `peak` and before
  `cull`); `test_player_state`'s `test_play_mode_texpack_settings` checks the settings round trip, a pack
  chosen by its memory stick's root and the page's count of missing images, the refusals, the line and the folder a
  launch gets. Its `test_texture_pack_path_rules` checks device refusal through
  inspect, choosing and settings load on Windows, retained extended-length filesystem choices, and real POSIX
  packs whose folder names resemble devices; `test_launch_resolution` checks that only a `texpack=on`
  line exports the folder. `gpu-texscale-selftest`'s `dump` cell checks the dump in a folder whose name holds
  an accented letter and a CJK ideograph: refused in an authentic run, nothing written while off, a texture already
  in the cache and a newly decoded one written under the names a pack gives them (worked out in the cell from the
  cache key and the quick hash), the folder read back as a pack giving the textures' own pixels with no `[games]`
  note, no file written twice and a player's file left as it is, a movie picture skipped, the budget, the file limit
  and a failed write each stopping the dump with the reason on the row, an animated texture cut off after its run
  while another address goes on, both variables' parsing, refusals that name no full path, and a relative folder and
  one that is not UTF-8 refused. Its `dump-xxh`, `dump-pal` and `dump-mip` cells check names under xxh32 and xxh64
  with `ignoreAddress`, a CLUT8 texture under PPSSPP's name with its palette's colours, and each mip level at its
  size. Its `dump-async` cell holds the workers: a texture the dump writes is handed to them and the draw returns
  with no file written (a dump that encoded or wrote on the guest thread fails there), drawn again it is not handed
  over twice; with the queue's other slots taken, the next texture is refused, counted and said, and looked at again
  on each draw; once the workers run, the first file lands and is counted when taken back, and the refused texture
  is written on its next draw. Its `dump-exit` cell holds 20 levels with the workers and calls what the exit at
  `SR_EXIT_AT_VBLANK` calls: every level is written whole by both workers at once, each file's CRCs right, and no
  temp file is left. Its `dump-stuck` cell holds both workers with jobs that do not finish: the end gives up after
  its bounded wait and counts the levels it left. Its `dump-thread` cell ends the run on another thread with
  nothing being written, and `dump-thread-busy` with a level held by the workers: that end neither waits nor
  takes the job back, counts the level as left and leaves the dump's state alone, and the drawing thread's own end
  then lets the file land. Its `dump-redump` cell dumps a mip-mapped texture, changes level 1 only and dumps
  again: level 1's file is replaced and level 0's left byte for byte; drawn unchanged, both are left and counted
  as there; the player's level 1 enlarged 2 times (in noise, and in one flat colour the dump's own encoder wrote,
  small enough that only the size check keeps it), and one at the level's size that another program saved, are
  each kept byte for byte; and an outdated file of the dump's own whose rename the host refuses (a test seam in
  the rename's place) is kept, said once, and the dump goes on with nothing counted as failed. `hle-thread-selftest` runs two real stops in a child process, an
  unregistered NID (status 7) and `SR_WATCHDOG_EXIT` (status 1), with a probe in the dump's place, and requires
  that each reaches `sr_texdump_exit_finish` before the process ends. `tex-scale-selftest` checks the work jobs
  themselves: each runs once, on a worker thread, never the submitter's, and knows it is on one; held jobs stay
  queued with nobody waiting; the bounded wait gives up on a held job after its time; the 64 slots and the
  host-memory cap refuse the next job; scale and work results are taken apart; a sync submit runs before it
  returns. `gpu-coherence-selftest`'s `soft-shadow` case, in each run with the part on (scales 1 and 4, xBRZ off
  and at every factor), dumps a declared texture drawn with soft shadows and xBRZ off and again, after the guest
  rewrites it, drawn from its softened copy: both files have the stock name and the same bytes, and read back as
  the texture's own texels; a
  texture a pack lists, drawn from the pack's image, is dumped as the game's own texels.
  `fbcap-selftest` checks the folder name, the folder check (ill-formed UTF-8 of each kind, a relative and, on
  Windows, a drive-relative path, 511 bytes taken and 512 refused, device and extended paths), the PNG encoder
  against the project's own inflater (`nk_psp_inflate.c`) and within `sr_png_encode_bound` (noise of 9-bit literals
  included), its CRC table against the bit-by-bit definition, and the no-replace publish, tagged and untagged, and
  a screenshot into a non-ASCII folder; `test_overlay_screens` checks the row; `test_launch_resolution` checks that
  the launcher masks an inherited `SR_TEX_DUMP=1`; and `display-smoke-run`'s offscreen run asks for a dump with
  no Vulkan renderer and requires the `TEX_DUMP: refused` line with the renderer's reason.

### 10.13. Sharp Game Text

At a render scale above 1x a game's text looks soft or blocky: it draws small rectangles cut from a glyph page that
holds 1x anti-aliased coverage, one texel per screen pixel, so every texel is stretched over several device pixels.
Texture scaling cannot help (section 10.10): it skips a 1:1 draw, and scaling a whole page carries a neighbouring cell
into a glyph's edge. This feature (#2110) rebuilds the rectangle a draw samples, and only that rectangle, at the
render scale. It needs no font outline and no hook in the game's code, so it works whichever code drew the page, a
font the user supplied from their own console included, and it works for *Hot Shots Tennis*, which draws through its
own font library, and for *LittleBigPlanet*, which draws from pre-built atlases. It is guest-visible (section 11.1)
and not yet admitted under section 11.2: section 11.3.5 is its entry, and this section says how it draws. The code is
`src/rt/gpu_sdl3vk/glyph_recon.c` (the setting, the refusals, the rebuild and its check: no GPU, no guest memory) and
`glyph_gpu.inc`, included by `ge_gpu.c`.

- **Settings.** The launch line's `glyphs` key (section 10.1): `glyphs=on`, or `glyphs=off` or no key for off. It
  is optional and an Enhanced part, so an Enhanced or an Ace line may carry it; any other value refuses the whole
  line (`ACE_MODE: refused (bad value)`), and the run is Authentic. The renderer takes it once when it starts
  (`nk_glyph_init`). An authentic run has no valid line with Ace on, so nothing can turn the feature on there,
  and the unit's own Ace gate keeps it off even if asked (the `glyph-recon-selftest` settings cell). It needs a render scale of 2 to 8, the
  factor the rebuild is made at (8 is the renderer's largest scale); at 1x
  there is nothing to sharpen, a run prints `GLYPHS: idle (render scale <n> leaves nothing to sharpen; it takes 2
  to 8)`, and the report names `glyphs` unavailable with that reason. A run on the software GE, which has no
  rebuild, names it unavailable at exit (`did not run: its renderer or presenter did not start`). It is not the
  launch line's `text` key, which only sets the on-screen keyboard to the window's resolution; neither reads or
  implies the other. In the player it is the part "Sharp game text" (`"glyphs"`: `on` or `off`) on the library's
  Settings > Enhanced page and on each game's own page (section 10.9), off in a fresh settings file and set by no
  graphics preset; the launch line carries `;glyphs=on` only for an Enhanced or Ace launch with the part on. The
  `SR_GLYPHS` environment variable that switched it before the key is retired: set to any value, the run refuses to
  start with one line that names `glyphs=on` and exits 1, as an invalid `SR_NOVBPACE` does, so a script that set it
  is told rather than silently losing the part.
- **Which draws.** A sprite primitive that maps one texel to one pixel (the smart 2D test of section 10.10, either
  direction) over a rectangle of whole texels, each side 4 to 64 texels, inside a cached texture in main RAM
  that is not a render target, in 4444, 8888 or an indexed 4-bit or 8-bit format. The texture has one level or
  a mip chain whose constant mode selects level 0 alone. Text drawn as triangles, magnified or minified, from
  a page in VRAM, with other mip levels in use, or in 5650, 5551 or a block-compressed
  format keeps the game's own picture, byte for byte. The refusals are named: `vram`, `format`, `mip`, `scale`,
  `size`, `empty`, `colour`, `hard_edge`, `downsample` and `memory`, and two that guard callers other than the GE
  path, which has no such formats: `reversed` (a 4-bit buffer with its nibbles swapped, as sceFont keeps one) and
  `rgb24` (a 24-bit buffer).
- **A page that looks like text.** Every inked texel (alpha above 0) of the rectangle has the same colour, so the
  alpha channel is coverage and the colour comes from the draw; at least two texels are partly covered (alpha neither
  0 nor 255) and at least one in eight of the inked texels is. A rectangle with two inked colours is art, and a
  hard-edged bitmap font has no coverage to refine; both are drawn as the game drew them. A single-colour soft shape
  (a shadow, a glow, a fade bar) passes this test; whether the rebuild treats a rectangle as soft art is decided
  below (next bullet).
- **The rebuild.** For a rectangle of coverage `c` at factor `f`: the coverage is enlarged with a Catmull-Rom bicubic,
  replicating the rectangle's own edge texels past its border, so a neighbouring cell of the page is never read. Then
  for every texel a threshold is fitted (a bisection) so that the `f x f` block of pixels, each set to
  `clamp(0.5 + f * (field - threshold), 0, 1)`, averages to that texel's coverage. The ramp is about one device
  pixel wide at any factor, so the edge is sharp and still anti-aliased at the render resolution, and every block
  keeps the guest's coverage by construction. That applies where the coverage steps: the largest difference between
  two neighbouring texels in the 3 x 3 around a texel decides how much of its block is a ramp (nothing below 0.35,
  all of it above 0.55, a mix between). An edge that falls inside one texel leaves a step of at least 0.5 to one side,
  and a gradient whose steps stay under 0.35 is at least three texels wide; the two numbers are a choice by those
  cases, not a tuned optimum. Elsewhere the block is the bicubic field itself, shifted so its mean is the texel's
  coverage. A ramp that steep over a slow gradient would start over at every block and rib it. A soft ramp more
  than a texel wide has steps of 0.5 and more, and its texels have the same neighbourhoods as a slanted edge's, so
  the step cannot tell them apart; the rectangle decides. Its partly covered texels (alpha 16/256 to 240/256 of the
  rectangle's highest alpha) are counted and divided by its total variation of coverage, in steps from blank to that
  alpha. An edge box filtered by the texel grid that reaches solid ink crosses as many texels as it changes steps, at
  any angle (ratio 1), and a ramp w texels wide crosses w times as many. A stroke about a texel wide that never reaches
  the rectangle's solid level has two partly covered texels over a variation of about twice its peak, so its ratio is
  about 1 over its peak. Box-filtered synthetic text measured 0.54 to 1.44, a 6-texel E 1.71, filtered text up to 2.1,
  and the soft art the rule has to catch starts at 1.23 (a Gaussian disk, sigma 0.4 texels; a linear glow with a
  falloff of 1.5 texels is 1.30). The two populations overlap, and no single ratio separates them: 1.2 is a choice, and
  the soft art on both sides of it is within 0.05. Above 1.2 the whole rectangle is rebuilt smooth (the bicubic field
  shifted to keep each texel's coverage), whether it is a shadow, a glow or a fade, or text this measure takes for
  one. On a source that does not run back, a smooth rectangle has no run-back beyond the Catmull-Rom undershoot (at
  most 15 of 255 on the undithered soft art measured, 12 to 44 on a 4x4-dithered 4-bit shadow whose source runs
  back by up to 17). The cost to text, measured at 4x as the mean error against a supersampled truth (of 255, rebuild
  smooth against rebuilt as text): of 1,716 box-filtered synthetic variants 45 go smooth (an E from 2.89 to 3.37, a
  plus 3.05 to 3.26, a thin E 9.55 to 10.39; A, O and diagonal bars never do); a 6-texel E goes from 23.0 to 27.7
  (21 of 32 smooth) and an 8-texel E from 12.4 to 13.3; a dense grid of bars at 12 texels from 26.7 to 37.2 (29 of 36
  smooth) and at 16 texels from 18.9 to 24.7; text prefiltered by a tent or a Gaussian goes smooth in 1,104 of 3,432
  variants (+0.6 to +5.2); text with a same-colour drop shadow goes smooth in every variant measured (76 of 76, +1.0
  to +2.7). A rectangle that goes smooth is drawn as a smooth enlargement of the game's texels, not refused. Every
  pixel with any coverage takes the rectangle's one colour. The arithmetic is float in a fixed order, so a run is
  repeatable.
- **Checked.** Before a tile is used it is compared with the guest's bytes: each texel of the rectangle must equal
  the mean of its block of the quantized tile within 2 of 255, and every inked pixel must have the rectangle's colour
  (`nk_glyph_verify`). A tile that fails is refused (`downsample`) and its draw is as the game drew it. The check
  does not look at the shape of the pixels: a tile that keeps every mean and the colour passes it, a ribbed or
  mirrored one included. No test of the pixels separates the kink where two edge blocks meet in a glyph from a rib in
  a ramp (a seam check at 24 of 255 refused half the plain synthetic E at 3x), so the only guard against ribs is the
  soft-art rule of the rebuild and its tests, and that rule has the limits listed below.
- **Reading.** The page is decoded from main RAM by the decoder the texture cache uses; a page in VRAM is refused
  before any decode, so the feature never causes a renderer readback. Nothing is written to guest memory, the CLUT or
  a texture source.
- **How it draws.** The first rectangle of a page that passes every check makes a host-only image beside the cache
  entry's own, the page's size times the render scale (a side times the scale may not pass 4096 texels; a larger page
  is drawn as the game made it), transparent, and each tile goes to its own place in it. A page whose rectangles are
  all refused makes no image, takes no descriptor set and does no synchronous clear; it keeps a table of
  tiles (about 28 KiB of host memory) recording its refusals. The texture descriptor pool has a set for the image (one more per entry when glyphs are on). It shares the
  GPU budget of `SR_TEX_SCALE_BUDGET_MB` (by default an eighth of the GPU's memory, 512 MiB to 2 GiB); a page that does not fit is counted (`budget_short`) and drawn as
  made. The draw binds that image with the scaled-copy flag, so the shader samples it on its own texel lattice
  (section 10.10, "Sampling"): at render scale `f` one rebuilt texel lies under each device pixel centre. The draw
  samples nearest, whatever filter the game set: each pixel centre is a texel centre, and the shader's linear weight
  (snapped down to 1/16) would leave a pixel up to 1/16 of a neighbour off at a factor that is not a power of two.
  A draw uses rebuilt texels only when its rectangle's tile is valid; otherwise the draw is exactly the game's own picture.
  Rectangles that overlap are separate tiles, each a rebuild of the same texels, so the one drawn last may overwrite
  part of the other with an equally valid version.
- **Never stale, never waited on.** A tile belongs to the cache entry's content generation it was checked against.
  The cache hands out a new generation, never reused by another entry, each time it decodes and uploads an entry's
  texels; its content hash samples part of a page (16 bytes in every `size / 64`), so a rewrite can leave the hash
  unchanged, and the cache finds such a rewrite through its shadow copy. When the guest rewrites the page the entry's
  generation changes; the next draw decodes the page once (every other new rectangle of
  that content reuses the decode), compares each tile's texels
  with the ones it was built from, keeps the tiles whose texels are unchanged and rebuilds the rest when they are
  drawn, so the old tile is never drawn for new content. The rebuild runs on the renderer thread, not on a worker, so
  the same draws rebuild the same tiles whatever the host's speed. At most 48 draws of new or changed text per
  present can start a check or rebuild. One check can compare every tile on a changed page. Later ones wait for
  another draw. No time budget exists.
- **Text without memory.** When an image, a rebuild or an upload gets no memory, or the page's image does not fit the
  budget, that rectangle shows the game's own letters until their texels or the render scale change, or the page leaves
  the texture cache. It is not tried again when memory is free later. Other rectangles of the page are. If even the
  page's table of tiles gets no memory, the next draw tries again. At 8x a page's image takes four times the memory of
  4x, so a lack of memory comes sooner.
- **Stamps.** `ACE_MODE: glyphs on (...)` after the `ACE_MODE: on` line, `GLYPHS: on (per_present=48,
  tolerance=2)` when the renderer starts, followed by the line section 11.3.5 describes, the report's `glyphs`
  (`true`, or `false` with its reason under `unavailable`) and the feature words' `sharp game text`, and
  at exit `GLYPHS: draws (bound=, tiles_built=, tiles_kept=, tiles_stale=, page_decodes=, images=, capped=,
  budget_short=, tiles_full=)` and `GLYPHS: exit (refused: <name>=<count>, ...)`. Section 10.4 applies: the run is an Ace run.
- **Limits.** One page holds at most 768 tiles; a draw past that is drawn as made (`tiles_full`). Text drawn as
  triangles is not rebuilt. A stroke about one texel wide that straddles two texels (a common width in small fonts)
  is sharpened less than one that falls in a single texel: on synthetic strokes the mean error against a supersampled
  truth at 4x is 4.9 of 255 for a 1.0-texel stroke over nine offsets (the tenth is a hard edge and is refused), and
  0.9 to 2.1 for strokes of 1.2 texels and more. Small, dense or filtered text can be drawn smooth by the soft-art
  rule (the figures are in "The rebuild"). Soft art whose rectangle ratio is 1.2 or less is rebuilt as text and can show
  doubled edges: a 2-texel fade with a 2-level 4-bit dither (ratio 1.14) runs back by 237 of 255 at 4x (a 1-level
  dither, the common 4444 case, is clean), a glow with a 1.25-texel falloff (1.02 to 1.18) by 64 to 69, and a soft shape
  sharing a rectangle with text (an H and a glow, 1.02 to 1.12) by up to 100. A crisp anti-aliased box or disk at a
  sub-texel offset also runs back at its corners (19, 49, 81 and 159 of 255 for a box at factors 2, 3, 4 and 6), in
  the edge rebuild and not only in soft art. It is off unless the
  line carries `glyphs=on`; turning it on by default or putting it in a preset needs the owner's decision, to which these costs apply.
- **Tests.** `glyph-recon-selftest` checks the setting and its Ace gate, every named refusal, the classifier, and the
  rebuild at every factor for 4444, 8888, indexed 4-bit and indexed 8-bit pages (block means, colour, repeatability,
  fewer soft pixels than a bilinear enlargement, no dependence on neighbouring cells), the downsample check
  against tampered and stale tiles, and soft single-colour art at every factor, whose rows and columns must not
  run back where the source does not: fade bars of 64, 6, 4 and 2 texels, glows of 1.5, 2, 3 and 5 texels, a blurred
  drop shadow, a round shadow, and in two dimensions box shadows and disk glows with a falloff of 1.5 to 3 texels at
  two sub-texel offsets; a bold "A" at 36 stroke widths and offsets and a thick-stroke plus at ink 237 that must be rebuilt, and an
  "E" at four stroke widths, sixteen offsets and ink 255 and 237 (256 draws at factors 3 and 4) of which at least 230
  must be twice as sharp as a bilinear enlargement (the rule's measured 240; a threshold of 1.0 gives 152), all on
  synthetic glyphs. `glyph-recon-mutant` builds the selftest thirteen times, each without one guard (the Ace gate, VRAM,
  render scale 1, the mip chain, the two buffer formats, the downsample check, the colour check, the hard-edge check,
  the size check, the smooth blocks, the soft-rectangle rule, a soft-art threshold of 1.0, and a rebuild that fits no
  threshold), and passes only when each fails the cell that names it. `gpu-glyph-selftest` runs the production
  path on a Vulkan device at render scales 2, 3, 4 and 8, and fails if the renderer runs at another scale than asked:
  a 1:1 sprite draws the rebuilt tile, device pixel for pixel, with and without other content beside
  the cell, and without the feature it does not; a page in VRAM, a hard-edged page, a two-colour page, a magnified
  sprite, a rectangle too small and one past the page draw exactly as without the feature and make no image; fade
  bars of one colour (shallow, steep, four texels and two) and a box shadow draw without a ribbed row or column; the descriptor pool holds a set
  for every image an entry can have; a rewritten page draws its new tile and never the old, also when the rewrite
  misses the bytes the cache's content hash samples, and an unchanged cell keeps its tile; the 48-per-present count; guest memory and
  the CLUT unchanged; the setting idle at 1x; and the key off byte for byte: one scene drawn in an Ace run whose line has
  no `glyphs` key and in one with `glyphs=off` rebuilds and decodes nothing and has one picture hash (the device image and
  the frame the guest keeps), and with `glyphs=on` it draws rebuilt glyphs and another hash. An authentic run rebuilds
  nothing either; its hash is the same at 1x and another above it, because Enhanced filters finer there (section 11.1). `ace-selftest` checks the key: its values, that `glyphs=off` formats as the line without it, its place after
  `ssaa` and `peak` and before `cull`, the stamp's line, the feature words, and the report when the renderer confirms it, names
  it unavailable or never starts; and it starts Ace Mode as a run does with `SR_GLYPHS=on` and checks that the
  process stops with exit 1 and the line that names `glyphs=on`. `gpu-glyph-mutant` removes the content check of a bound tile, keys the tiles on the
  cache's sampled content hash instead of its generation, removes the per-present count, and the VRAM, hard-edge and
  colour guards, and builds a renderer that ignores the key, each of which must fail its own cell.
  `display-smoke-glyphs` (part of `display-smoke-run`; NOT_RUN without a Vulkan device) runs the whole runtime: a
  guest that draws text for 24 frames through the import calls a game makes, on the turbo clock (`SR_NOVBPACE=1`) and
  on the deterministic one, at render scales 1 and 4. At 1x Authentic, a line with no `glyphs` key and `glyphs=off`
  must be one run: every thread's registers, the scheduler, main RAM and VRAM at each checkpoint, the calls in order
  with their arguments and results, the guest clock, the renderer's readback count and both framebuffers. At 4x the
  last two must be one run, and Authentic may differ from them in VRAM and nothing else on that list, by Enhanced's
  finer filter. `glyphs=on` at 4x must bind a rebuilt glyph for all 576 sprites, build four tiles (two, and two more
  when the page's glyphs change places halfway) and change VRAM and nothing else on that list.

### 10.14. Finer Bezier and Spline Patches

The GE draws Bezier and spline patches by cutting them into triangles at the division the game sets with
`PATCHDIVISION` (#2053). Games keep it low, so curved surfaces show facets, the more so above 1x. This feature
multiplies that division on the host for every game, with no per-title data. It is guest-visible (section 11.1) and
alters the GE timing model's clocks under `SR_GE_TIMING=1`: section 11.3.7 is its entry and says what the guest can
observe; this section says how it draws. The code is `draw_patch` and `ge_patch_tess_init` in `src/rt/ge.c`, which
both renderers share, so the software renderer and the Vulkan renderer draw the same finer triangles.

- **Setting.** The `tess` key of the `SR_ACE` launch line (section 10.1): `tess=off`, or the factor `tess=2`,
  `tess=3` or `tess=4`, a required key like every key but `tier`. In the player it is the part "Finer patches"
  (`"tess"`: `2`, `3`, `4` or `off`) on the library's Settings > Enhanced page and on each game's own page
  (section 10.9). It is off in a fresh settings file, is in no graphics preset and is not turned on by choosing
  Enhanced or Ace: a player turns it on, for the library or for one game. It takes effect only in Ace Mode: an
  authentic run has no launch line, so its factor is never read, and a line with any other value is refused whole
  (`ACE_MODE: refused (bad value)`). The runtime reads the factor once when it starts, and there is no environment
  variable for it.
- **Only triangle patches.** A line or point patch (`PATCHPRIMITIVE` 1 or 2) keeps the PSP's division: a finer
  wireframe or point grid is a denser picture, not a smoother surface.
- **Cap.** While the finer grid would have more than 262144 vertices, F drops along a divisor chain (4, 2, 1 or
  3, 1), so every edge vertex of a lowered draw's grid lies on its neighbours' finer grid. The cap is per draw: where
  a lowered draw meets a neighbour drawn at the full factor, the neighbour's extra edge vertices lie on the curve and
  the lowered draw's edge between them is straight, which can leave a crack up to a pixel or so wide. The PSP's own
  cap does the same for neighbours whose divisions differ. Each lowered draw is counted, and the run's exit line
  reports the count.
- **Guest memory.** The vertex and index data in guest memory and the GE state the game reads back are unchanged.
  What a present commits to guest VRAM does change, which makes the feature guest-visible (section 11.3.7).
- **GE timing.** With the GE timing model off (the default) the extra triangles cost host time only. With
  `SR_GE_TIMING=1` the model charges a patch's control points and then the rows and spans of every triangle drawn,
  the finer ones included, so factor F on a division d costs exactly the GE time of the division d x F, which is not
  the time of the PSP's division d. On 8888 targets without depth test, for untextured spans and textures that run
  at fill rate, each added triangle adds a fixed row charge on spans under 48 pixels, so a small patch costs
  more and a patch whose wide spans the finer grid cuts below 48 pixels can cost less. Elsewhere (depth-tested,
  16-bit targets, most textured spans) a span is charged per pixel, and the cost changes only with the coverage
  of the finer surface, in either direction. List completion, `sceGeDrawSync`,
  `sceGeListSync` and the finish interrupt move with it (section 11.3.7).
- **Stamps.** `PATCH_TESS: on (factor=<F>, at most 262144 vertices a patch draw)` at start, followed by the line
  section 11.3.7 describes, and `PATCH_TESS: exit (quads=<n>, capped_draws=<n>)` when the run ends, through
  `sr_at_process_end()`. `ACE_MODE: on (...)` carries `tess=`, the flight recorder's `runtime.enhancements` carries
  the launch line, and the report's `effective` block has `"tess"`. Section 10.4 applies: the run is an Ace run.
- **Tests.** `ge-patch-tess-selftest` runs the production `ge.c` software renderer:
  - the factor the `tess` key carries (`ace-selftest` pins the key, its values and its Ace gate);
  - factor F on a division d against the PSP's own division d x F, for a Bezier and a four-patch spline surface with
    a colour per control point, at factors 2 to 4, and against division d to show it is finer;
  - F x F times the quads;
  - factor 1 against the default run;
  - two Bezier patches that share a curved edge, and a four-patch spline, with no background pixel between their
    outer edges at factors 1 to 4, and a control that draws the two halves at factors 4 and 1 and requires the check
    to find the crack;
  - line and point patches unchanged;
  - the vertex cap and its divisor chain;
  - a draw the PSP's own 65535-vertex cap lowers, which is lowered first and multiplied after;
  - with the GE timing model on, factor F on a division d costing exactly the GE clocks of the division d x F: more
    than d for a small patch, and different from d for a large one;
  - the exit line, with the quads drawn and the capped draws.

### 10.15. Fast Forward

A speed control for Enhanced and Ace runs, the way emulators offer one. It is not a part on the launch line: the game
window's keys turn it on, and it never runs in an Authentic run.

- **Keys.** `Tab` held, unless the input profile binds `Tab` to a PSP button, and `F9` to turn it on or off. Neither
  key counts while the on-screen keyboard has the keys. The scheduler applies a key's change at its next VBLANK
  (`src/rt/sched.c`, `sched_fast_forward_*` in `src/rt/recomp.h`); the pause stops fast forward at once, and a toggle
  still on starts it again at the first VBLANK after the pause. The pause menu's controls page lists both keys.
- **Speed.** `SR_FAST_FORWARD_SPEED`, 2 to 8 times normal speed and 3 without it (`SCHED_FAST_FORWARD_SPEED`); a
  number outside that takes the nearest, any other text the default, each with a log line. The launcher always exports
  it from **Fast forward speed** on the Advanced tab, set for the library or for one game, beside the `SR_ACE` line and
  not on it: a runtime built before the setting refuses a line with a key it does not know, while it ignores the
  variable and keeps 3x. Automatic loading speed (10.15.1) keeps its own 16x: it runs only while a silent load does,
  where nobody plays, so the speed a player can follow is not the one it needs.
- **What runs fast.** The paced clock samples guest time from the host monotonic clock run at the chosen speed
  times its rate, re-anchored at each change so guest time is continuous. VBLANKs, timed
  waits and the RTC all follow that one clock, so the guest sees the events it always sees, in the same order and at
  the same guest times, only sooner in wall time. A host that cannot keep up skips VBLANK slots, as it does at normal
  speed.
- **What the guest sees differently.** Its clock runs ahead of wall time by the extra speed for as long as fast
  forward was on (at 3x, two extra seconds of guest time for each second), its calendar included; saves carry the PC's
  date. The host audio device is given no audio while it runs. The
  blocking audio outputs and the queue depth the guest reads come from the same guest-time model as under the
  deterministic clock, seeded with the host queue's depth when fast forward starts, so the game paces its sound as it
  would on a PSP. When it stops, the guest reads the host queue again, which drained while nothing was pushed.
- **The speed readout and the Ace report.** Their window is a second of wall time, so time at the fast-forward speed is
  never judged: the readout hides while fast forward runs and no second counts as PC
  LIMITED in the report, and the first full second at normal speed brings the readout back (`ace_note_fast_forward`
  in `src/rt/ace.h`). Smooth motion makes no in-betweens while it runs (section 10.6), so the report's
  `smooth_motion` block and in-between count hold only pictures made at normal speed.
- **Presents.** The guest does not wait for the display. Under the default PSP timing, presents beyond the scanout rate
  are dropped (`present_slot_due` in `src/rt/gui.c`). With **Frame pacing** set to no extra cap, a frame that VSync has
  no free image for is dropped too, as on every paced run (`gui_frame_may_skip_busy_display`). A frame that a file
  capture has asked for still waits. The speed reached with VSync on is not measured here.
- **Never.** It is off in an Authentic run, under the deterministic clock (`SR_DETERMINISTIC_CLOCK`, and with it
  recordings and replays), on the turbo clock (`SR_NOVBPACE=1`), during the pause and in an online room
  (`ace_online_room` in `src/rt/ace.h`, [#5841](https://github.com/Jstar269/nakagawa-recomp/issues/5841)). Until it first starts, the paced
  clock is the host clock exactly. Each start prints one `FAST_FORWARD: on 3x` line, with the speed, and each stop one
  `FAST_FORWARD: off`.
- **Tests.** `sched-selftest` pins the rate, the setting and its limits, the continuity, the VBLANK wait, the pause, and the refusals in an
  Authentic run, on the turbo clock and by the gate's deterministic term (a deterministic run has no paced clock, so
  its VBLANK returns where the turbo clock's does). `hle-thread-selftest` pins the audio: no host push from either
  output path, the guest queue seeded from the host's depth once per run and draining in guest time, and the host
  queue and pushes back after it stops. `ace-selftest` pins the readout and the report.

#### 10.15.1. Automatic fast-forward during disc loads

Automatic is the library default for Enhanced and Ace (owner decision, 28 December 2026). It speeds up the paced
clock during silent disc reads without a title-specific Ace package. Choose Off to keep normal loading speed.
The launcher always exports `SR_ACE_LOAD_AUTO`: `1` for Automatic, `0` for every other selection, including
Authentic and the acceptance checkpoint. It sends the rest of the v1 `SR_ACE` line independently. An older game
package ignores the additional variable and keeps the other requested enhancements. Rebuild that game package
with a runtime that supports Automatic to use the setting.

When starting the runtime directly, an explicit `load=auto`, `load=fast` or `load=off` in `SR_ACE` takes
precedence. The additional variable can opt in only with a valid enabled Enhanced or Ace line and no explicit
`load` key. An unset value or any value other than `1` leaves the parsed selection in force.

Each successful, nonempty read through a guest disc file or raw UMD descriptor makes the next eight
serviced VBLANKs eligible. A further read
renews that window. On an eligible VBLANK, if the controller is idle and the output queues are silent,
the paced clock can switch to 16x. The guest still executes its loading code, and its timers and waits
follow the same guest clock throughout. Actual wall time depends on the storage, host and game.

Input, audible output and pause end automatic acceleration. Zero-valued samples can continue during a load.
The first audible block goes through the normal audio path, and its output starts an eight-VBLANK cooldown.
The detector stays inactive in Authentic, on the turbo clock, in ad hoc play and on the deterministic clock
used for input recordings and replays. Manual fast-forward still uses the controls in section 10.15. The separate `load=fast`
choice applies the package-declared waits in section 11.3.10.

The runtime logs `AUTO_LOAD: on` and `AUTO_LOAD: off` at clock transitions. If no eligible load occurs,
the exit report records that reason. The `load_waits_skipped` counter belongs to package-declared waits.

#### 10.15.2. The Pace on a 60 Hz Screen

A PSP shows 60000/1001 pictures a second and most screens 60, so at the PSP's own rate one picture stays on the
screen twice as long about every 17 seconds. In an Enhanced or Ace run one VBLANK period takes the screen's own
period times a whole number (120, 180 and 240 Hz screens included), when that is within 0.6 % of the PSP's
([#5856](https://github.com/Jstar269/nakagawa-recomp/issues/5856), `pace_follow_screen` in `src/rt/sched.c`). There
is no setting. An Authentic run keeps the PSP's rate exactly.

- **What changes.** Only the host time that guest time takes. The guest still counts 60000/1001 VBLANKs in each
  second of its own clock, and every wait, movie, network and RTC time follows that clock, so on a 60 Hz screen an
  hour of wall time is an hour and 3.6 seconds in the game. The present cap uses the same period. The sound plays
  as much faster (`sr_audio_set_rate`), so its queue keeps its depth.
- **How the screen is measured.** By the times at which the game's pictures reached it, from `VK_KHR_present_wait`.
  The rate its mode names can be rounded and only serves to count refreshes. Four seconds of pictures that lie on
  one line give the first figure, and it is fitted again every four seconds. The pace also leans, by at most 0.1 %,
  towards handing pictures over two thirds of a refresh ahead of the one that shows them; an equal rate alone could
  hold them right at a refresh, where a little jitter makes every few pictures late.
- **How long a picture waits.** With one refresh to a VBLANK, a late picture leaves every later one a refresh longer
  in the queue, 16.7 ms on a 60 Hz screen. The lean works that off in about half a minute, without an uneven
  picture, and pictures then wait about 11 ms again. A screen can hold every picture longer (a compositor, or a GPU
  that needs most of a refresh). Two refreshes missed at the same wait within a minute, with no picture shown sooner in
  between, are taken for that, and the pace then stays above that wait: by two thirds of a refresh, or by half of the
  room the swapchain's queue has left where that is less, because a full queue drops pictures.
- **How long that is kept.** Slow pictures can look the same, and a heavy scene ends. So a picture shown clearly sooner
  ends it at once, as another screen, mode or swapchain does, and after ten minutes the pace tries without it. On a
  screen that does hold pictures the try costs one uneven picture, or up to about 25 in a few seconds where the queue
  has no room for a refresh more, and the next try comes after twice as long. After a heavy scene, pictures can
  therefore wait up to a refresh longer than they need for ten minutes, or for longer if tries have failed before.
- **When it does not apply.** VSync off, a graphics driver without `VK_KHR_present_id` and `VK_KHR_present_wait`,
  another rate (59, 61, 144 Hz), a screen with a variable rate, fast forward, online ad hoc play (both sides run at the
  same speed), a video recording, and the deterministic and turbo clocks. Another screen, mode or swapchain puts the
  PSP's rate back, without a jump of guest time, until the screen is measured again.
- **Log.** `PACE: follows the screen, measured at <n> Hz` and `PACE: the PSP's own rate`, at each change.
- **Evidence.** `sched-selftest` plays ten minutes on made-up screens at 59, 59.94, 59.99, 60, 61, 119.95, 120, 144
  and 240 Hz and on variable ones: no uneven picture on a followed screen, about 35 at the PSP's rate on a 60 Hz
  one. It also bounds the wait after a late picture, on screens that hold pictures (with room for two, three and four
  waiting ones), and after slow pictures and heavy scenes that end. `gui-present-selftest`, `audio-selftest` and
  `gpu-capture-selftest` check the present cap, the sound's rate and the measuring thread. A real screen is not
  measured yet.

### 10.16. Smooth Far Textures (Host Mip Chains)

Most PSP games give a texture one level and let the GE sample it with a bilinear filter however small it is drawn
(#1273). At 1x a far surface is a few pixels across and the aliasing is part of the PSP's picture; at 4x the same
surface covers sixteen times the pixels, each of which samples one point of a texture many texels across, so the
surface shimmers as the camera moves. This feature builds a mip chain on the host for such a texture and samples it
trilinearly, the way the GE samples a chain the game supplies. It is guest-visible (section 11.1), as texture
filtering is: section 11.3.8 is its entry and says what the guest can observe; this section says how it draws. The
code is `src/rt/gpu_sdl3vk/tex_mips.h` (the chain) and the `tex_hm_*` functions in `src/rt/gpu_sdl3vk/ge_gpu.c`
(the cache, the bind and the stamps); the software renderer has no chain.

- **Setting.** The optional `mips` key of the `SR_ACE` launch line (section 10.1): `mips=on`, or no key, which is
  off. In the player it is the part "Smooth far textures" (`"mips"`: `on` or `off`) on the library's
  Settings > Enhanced page and on each game's own page (section 10.9). It is off in a fresh settings file, is in no
  graphics preset and is not turned on by choosing Enhanced or Ace. An authentic run has no launch line, so the
  chain code never runs there: no buffer, no chain, no extra descriptor set, and the shader branch is never taken.
- **Which textures.** A cache entry gets a chain when the game gives it one level (no `TEXMODE` maximum level), its
  minifying filter is linear, both sides are powers of two up to 512 texels with the longer at least 2, and no byte
  of it lies in a live render target. A texture the game mips keeps the game's own chain (#1373) and gets none of these. A render
  target, read back as a texture, never gets one: its contents are guest drawing, not texture data. A texture that
  changes every frame, from a CPU write or a DMA, is decoded again as before, and its chain follows it: built again
  for contents the renderer has not seen, or taken from the chain cache (below) for contents it has.
  A CLUT texture's palette is part of its cache key, so each palette has its own entry and its own chain, and a
  palette animation that comes back to a palette finds the chain it built the first time.
- **When a chain is built.** At the first bind after a decode that the chain applies to (the next item), not at the
  decode: a decode uploads level 0 alone and marks the chain stale. The bind builds it from the texels that decode
  left, or, when the texture was decoded for an earlier draw, decodes level 0 again first. The chain's view,
  sampler and descriptor set are made at the first such bind too. Contents that only through-mode draws,
  alpha-unused or alpha-tested draws, 1:1 draws or render targets ever meet, such as a loading screen's or a menu's
  textures, cost no build. Two limits keep builds off the frames that cannot afford them, and a draw either limit
  stops binds level 0, as with the part off:
  - **The build budget.** The builds started in one guest frame, from one of the guest's display flips to the
    next, stop once they have read 131,072 level-0 texels (two 256x256 textures); one build may run past it by its
    own size, and a chain taken from the cache, or contents refused below, charge a sixteenth of their texels. A
    later bind builds the chain. The budget counts texels and guest flips, not host time or host presents (which
    a frame cap drops on a wall-clock grid), because a chain changes the frame the guest keeps: which draws bind
    one is the same on every host and in every deterministic run started from boot, record and replay included
    (a saved state does not carry the budget, the streaming table or the chain cache).
  - **Streaming textures.** A texture address whose contents are decoded anew in three guest frames in a row,
    each within two frames of the last (a movie on a surface, a palette fade, which makes a new entry at each step, a
    texture rewritten every frame), would build chains that are replaced before they are seen again. While it
    streams, contents the chain cache holds bind their kept chain, and contents a streaming address has shown once
    before (a slot several textures share in turn) are built when they come back; contents new to both keep level
    0, and their hash is noted in a ring of 1,024. Once the address holds still for longer than two frames, its
    next draw builds as usual.
- **Which draws.** A draw binds the chain only when it is transformed (through-mode HUDs, menus and text keep
  level 0, as texture filtering's rule has it), its minifying filter is linear, and, for a texture with any alpha
  under 255, the draw blends by the texture's alpha and does not alpha-test it: the texture function is RGBA, the
  source or the destination blend factor reads the source alpha, and the alpha test is off. A draw that shows a
  keyed texel's colour as it is would show the fill colour described below instead, so it keeps level 0. An
  alpha-tested draw keeps level 0 because the chain's alpha is a plain mean: a far cut-out (foliage, a fence, hair)
  would thin out under a high reference or fill in under a low one, and the depth and stencil it writes would
  follow; with level 0 its coverage stays the game's own. A draw that maps texels 1:1 onto guest pixels (the smart
  2D test of section 10.10), or a sprite that magnifies its texture, is never minified at any render scale, so it
  binds level 0 too, and sharp game text (10.13) and the smart 2D filter take it as they do with the part off. A colour-tested draw with a linear filter is drawn on the GPU
  and keeps level 0, as with the part off, so it never samples a chain (the colour test keys on the game's own texels). Each
  rule is rechecked at every bind, and the exit stamp counts the binds each rule kept at level 0.
- **How a level is built.** After the palette lookup, from the RGBA8 texels the renderer uploads as level 0, which
  it never changes. Each texel of the next level is the mean of a 2x2 block of the level above in linear light (the
  sRGB curve decoded, averaged, encoded), with colour weighted by alpha so a transparent texel adds no colour, and
  alpha averaged plainly; a block with no alpha at all takes the plain mean of its colours, with alpha 0. Then each
  texel with alpha 0 takes the colour of its nearest texel with alpha above 0 (a two-pass chamfer distance over the
  whole level, with no wrap), so no bilinear or anisotropic tap, which can span three texels, blends a colour key's
  colour into a visible edge. A level of one texel ends the chain: 1 + log2 of the longer side levels.
- **How it samples.** The sampler filters each level linearly and between levels linearly (trilinear), with 16x,
  8x, 4x or 2x anisotropy when texture filtering is on, from level 0 to the last level. The shader branch
  (`psp.frag`, flag bit 23) samples with gradients it computes from the device-pixel derivatives of the texture
  coordinate before the PSP's 1/16-texel snap, so the level is chosen per device pixel: there is no level-of-detail
  bias, and the render scale is in the gradient. A texture drawn at two texels per guest pixel is minified at 1x
  and samples level 1; at 2x and above it is not minified and samples level 0, as the game draws it. The same entry
  keeps a one-level view and sampler for every draw that does not bind the chain, so those draws sample exactly as
  they do with the part off.
- **The texture scaler and texture replacement** (sections 10.10 and 10.12). A scaled copy or a replacement
  texture, when one exists for the entry, is what the draw samples, and it has no chain yet; a chain for those
  images is later work. The smart 2D filter never takes a draw that binds the chain.
- **Memory and cost.** A chain adds a third of level 0's bytes or less (a 64x64 texture: 1365 texels on top of
  4096), in the same image as level 0, plus one descriptor set an entry. The chain is freed with its entry at
  eviction and at shutdown. The builder's two buffers, made once when the part is on, hold a 512x512 chain's levels below level 0
  (0.33 MiB)
  and its float work area (2.25 MiB). A build is CPU work on the GE thread, bounded per guest frame by the build
  budget above. A game that streams several textures
  through one VRAM slot in turn decodes each of them again and again, so the renderer keeps built chains in a host
  cache keyed by a 64-bit hash of every decoded level-0 texel and the size: contents it has seen upload their kept
  chain instead of building it (the hash costs about a fifteenth of a build). The cache holds at most 32 MiB, about
  two and a half times the chains Hot Shots Tennis keeps resident at 4x, and drops the least recently used chain
  first. The exit stamp gives the builds, the reuses, the level-0 decodes a late build repeated, the time of all
  three and the cache's peak. On LittleBigPlanet's first story level at 4x the cache saved 59 of about 9,000
  builds, as nearly all of that title's contents are new; on Hot Shots Tennis it saved more builds than were made.
  A 3D texture atlas also bleeds between its cells at far levels, as any mip chain does: the key fill covers only
  texels with alpha 0.
- **Stamps.** `ACE_MODE: mips on (textures with one level get host-built mip chains)` after the `ACE_MODE: on` line;
  `HOST_MIPS: on (filter=box in linear light, alpha-weighted, key fill; bias=0 at <S>x; anisotropy=<A>)` and the
  guest-visible line section 11.3.8 describes when the renderer starts; `HOST_MIPS: exit (entries=, sets=, builds=,
  reused=, redecodes=, texels=, build_ms=, bound=, plain_alpha_unused=, plain_alpha_test=, plain_onetoone=,
  plain_budget=, plain_stream=, plain_target=, set_failures=, chain_peak_kib=, cache_peak_kib=, frame_peak_ms=)`
  (`entries` are the images with a chain, `sets` the ones a draw has bound; `build_ms` is the time of the repeated
  decodes, the hash, the cache lookup, the builds and the copies into the upload buffer, and `frame_peak_ms` the
  most of it one guest frame took; `texels` counts built ones; `plain_onetoone` counts draws, the other `plain_`
  fields binds) when it
  stops, or, on the `SR_EXIT_AT_VBLANK` path that skips the renderer's shutdown, from `ace_finish` (once either
  way). The report's `effective` block has `"mips"`, the game badge lists "smooth far textures", and the flight
  recorder's `runtime.enhancements` carries the launch line. Section 10.4 applies: the run is an Enhanced run. If the
  builder's buffers cannot be made, the part is unavailable for the run and the report says so.
- **Tests.**
  - `tex-mips-selftest` runs `tex_mips.h` alone: the level count and chain size, the sRGB round trip, the
    table-driven encode against the search at every midpoint and a sweep of 0..1, a checker whose every level is the
    linear-light grey (188, not the gamma mean 128), alpha weighting (one opaque blue texel among three transparent
    red ones gives blue at alpha 64), a colour-keyed edge whose fill leaves no key colour in any level, and a texture
    with no alpha at all. `tex-mips-mutant` builds it without the fill and requires the key-edge cell to fail for
    that reason.
  - `gpu-mips-selftest` runs `ge_gpu.c`'s own hooks on a Vulkan device and reads the target at device resolution: a
    64x64 single-level CLUT checker drawn 5 pixels wide samples the chain's grey, not level 0's aliasing; a draw at
    two texels per guest pixel matches the same draw on level 0 alone pixel for pixel from 2x, and is the chain's
    grey at 1x; a second palette builds a second chain and the first palette, back again, finds its own; a rewrite
    of the texels rebuilds the chain, and the checker written back takes its cached chain with no build; new
    contents drawn in through mode build nothing, and the first minified draw of them decodes level 0 again and
    builds once, after a submit that closes the command buffer; an alpha-tested draw of a texture with alpha, and a
    transformed draw at 1:1, bind level 0; past the build budget a draw binds level 0 and builds nothing, and with
    budget it builds; with room for two 64x64 textures, two new contents build in one guest frame and the third
    binds level 0 until the next, which guest flips that no host present follows still open; new contents at the
    address in three frames in a row keep level 0 at the third,
    while it streams contents the cache holds bind their chain, contents refused once build when they come back
    and contents new again keep level 0, and the address held still builds again; a colour-keyed edge blended over black takes no key colour; through-mode,
    alpha-unused and colour-tested draws keep level 0, the colour-tested one drawn on the GPU; the chain bytes
    are 1365 texels an entry. It runs at render
    scales 4, 2 and 1, with 16x texture filtering, and with the part off, where the minified draw must show level
    0's aliasing and no entry may have a chain, and the key-off cell requires the draw the renderer made before
    the part: an image of the game's one level, no chain view, sampler, set or builder buffers, the entry's own
    set bound and no chain flag in the batch. `gpu-mips-mutant` builds it four times: recording the late build's
    barrier before a command buffer begins and building at every decode, which the deferred cell must kill, and
    giving an entry chain levels with the key off, which the key-off cell must kill, and keying the budget on
    host presents, which the budget cell must kill.
  - `ace-selftest` pins the key: optional, `on` or `off`, in an Enhanced or Ace line, written only when on, after
    `twin` and before `stick`, `load`, `depth` and `cull`; the longest line the key table allows (`ace_longest_line`)
    fits `ACE_SPEC_MAX`, and so
    the flight recorder's field, and every part on, found from that table, has badge words that fit `ACE_WORDS_MAX`;
    `ace_finish` runs a part's exit stamp once. `test_play_mode_mips_settings` in `tests/native/test_player_state.c`
    checks the part at both levels, its save and load, and the launch line, with `mips` after `twin` and `cull` after `mips`.
    `gpu-coherence-selftest`'s authentic run requires no entry to have a chain.

### 10.20. Higher-Precision Host Depth (`depth=32`)

The PSP's depth buffer holds 16 bits, and the Vulkan renderer keeps that format (`D16_UNORM`). Games set their near
and far planes for the PSP's screen, so surfaces that lie less than one 16-bit step apart, often far away, flicker
against each other (z-fighting), and the flicker is easier to see above 1x. This feature gives the Vulkan renderer a
32-bit float depth buffer for every game, with no per-title data (#2051). It is guest-visible (section 11.1):
section 11.3.12 is its entry and says what the guest can observe; this section says how it tests. The code is in
`src/rt/gpu_sdl3vk/ge_gpu.c` (`s_depth_fmt`, `depth_unorm`, `depth_texel`, `PipeKey.zbias`, `depth_lean`).

- **Setting.** The `depth` key of the `SR_ACE` launch line (section 10.1): `depth=32`, or `depth=off`, the same as no
  key. It is an Enhanced part and needs no `tier=ace`. The renderer reads it once when it starts; there is no
  environment variable for it. The player's part is **32-bit depth** (`"depth"`: `32` or `off`, section 10.9) on the
  Picture tab of Settings > Enhanced and of each game's own page, so the library and each title can turn it on or
  off. It is off in a fresh settings file and in every graphics preset, and the launcher writes `depth=32` for an
  Enhanced or Ace launch with it on.
- **The buffer.** The depth attachment is `D32_SFLOAT` on the scale the 16-bit buffer uses: a draw at 16-bit depth z
  stores z / 65535 (`psp.vert`, `psp_tnl.vert`), now without rounding it to a step. A device that cannot render to and
  copy that format keeps `D16_UNORM`, and one `ACE_MODE: depth unavailable (...)` line says so. The host twin (section
  10.11) keeps a depth twin of the same format, and Smooth motion's depth copy (section 10.6) is `R32_SFLOAT` instead
  of `R16_UNORM`, which its passes sample as the same 0 to 1 values.
- **How a test decides.** The fixed-function test compares the unrounded values. Rounding is monotonic, so where the
  two values round to different 16-bit steps the answer is the PSP's. Only where they round to the same step can it
  differ:
  - LESS and GREATER, and LEQUAL and GEQUAL with depth writes on: the nearer surface by its unrounded depth wins,
    where the PSP's test sees two equal values (its strict tests fail them, its or-equal tests pass them). This is
    what removes z-fighting.
  - LEQUAL and GEQUAL with depth writes off (decals, shadows and many effect passes): the fragment's depth leans
    toward passing (`depth_lean`). A surface drawn on the plane it lies on, from other vertices, then passes as it does
    at 16 bits, and as the draw writes no depth, no stored value moves. The lean covers the two ways the depths of
    such a pair differ. The vertex transform rounds a vertex's depth to a few hundredths of a step, so the lean is
    about a quarter of a 16-bit step (at most 0.29). And each vertex is snapped to the PSP's 1/16 pixel, which moves
    a tilted plane's depth at a pixel by up to what it changes over an eighth of a guest pixel, so the lean adds that
    (a slope bias): next to nothing on a far surface, and a step or more on a near, steep one, whose steps
    are far smaller than a pixel. The same lean also passes such a draw where its surface lies less than the lean
    behind the stored one, across a step boundary too, where the PSP fails it.
  - EQUAL and NOTEQUAL compare unrounded values. A pass drawn again from the same vertices (a second texture or a
    lighting pass) has the same depth and gets the PSP's answer. A different surface that rounds to the same step
    without lying exactly on the stored one fails EQUAL, where the PSP passes it.
  - A surface with depth writes on, drawn with LEQUAL or GEQUAL on the plane of another from other vertices, is
    decided by float rounding pixel by pixel where the PSP passes every pixel, so it can speckle. That, and the EQUAL
    case above, are why the feature is off by default.
  - Through-mode draws (2D overlays) and every line, 3D lines included, carry whole-step depths (a line's depth is
    cut to its step), while a 3D surface stores its depth with its fraction. Such a draw at the step a surface
    rounds to, with LEQUAL or GEQUAL, meets the cases above at each pixel: it fails where it lies on the losing side
    of the stored value by more than the lean, or by any amount when it writes depth, where the PSP passes it. A
    cut line can lie almost a whole step from the surface it was drawn on, so lines show this most.

  ALWAYS, NEVER and clear mode are unchanged, and so is the minz/maxz range test, which rounds the fragment's depth
  to a step in `psp.frag`, except that a draw with the lean gives the shader the leaned depth, which can move a pixel
  that lies within the lean of the range's edge to the other side.
- **What the guest reads.** Depth crosses to and from guest memory at 16 bits. An upload of guest depth stores step /
  65535, the value a draw at that step stores (`depth_unorm`), so a draw at that step passes EQUAL against it. A
  readback rounds each value to the nearest step (`depth_texel`), as the 16-bit attachment's conversion does. The
  step a 2D draw stores at a pixel is the same with the key on and off: a test whose answer the key changes compares
  two values of one step, and the value it keeps lies in that step either way, while a draw the lean passes writes no
  depth. So a depth readback, depth read as a texture through guest memory, and the software renderer when a draw
  falls back to it see the same 16-bit depth, except for a value near half way between two steps: Vulkan leaves the
  precision of a 16-bit attachment's conversion to the driver, so such a value may land in the other step with the
  key off (lavapipe stores 17/32 of a step as the lower step), while `depth_texel` rounds it to the nearest. The
  colour is what changes. A 3D draw's step can change too. With the key off a vertex's depth keeps 16 significant bits
  at each step of the transform, as on the PSP (#5691). The key compares the part that cuts off, so with it on a
  vertex keeps its whole depth (`g_ge_whole_depth`), in `ge.c`, the motion tap and `psp_tnl.vert` alike. With the
  usual depth scale of half the range the two lay at most 2 steps apart in 20 million random camera depths. A larger
  scale widens that.
- **The software renderer** (`src/rt/ge.c`) keeps its 16-bit depth. It is the PSP's model and the renderer of the
  fallback paths, so a frame it draws z-fights as on the PSP; this feature is a property of the Vulkan renderer's host
  buffer.
- **Cost.** Each depth buffer takes 4 bytes a device pixel instead of 2: at 4x (2048 x 1088 device pixels) about 8.9
  MB instead of 4.5 MB, and as much again for its host twin. A depth readback or upload moves twice the bytes. A
  draw that writes no depth with LEQUAL or GEQUAL uses a pipeline with depth bias, so such a state can take one more
  pipeline.
- **Stamps.** `ACE_MODE: on (...)` is followed by `ACE_MODE: depth 32 (...)`; the renderer prints
  `HOST_DEPTH: on (D32_SFLOAT; ...)` when it makes the buffer; the report has `"depth": 32`, or 16 when the device
  refused it; the badge's words name "32-bit depth"; the flight recorder's `runtime.enhancements` keeps the whole
  line (its field holds `ACE_SPEC_MAX` characters; at 95 it cut an Enhanced line with `depth=32` to `depth=3`).
  Section 10.4 applies: the run is an Enhanced or Ace run.
- **Tests.** `ace-selftest` pins the key, its values, its place in the line, the stamp's line and the report.
  `gpu-coherence-selftest` runs `host-depth` with the key off and on (`--depth 32`) at scales 1 and 4:
  - z-fight: a surface drawn after a nearer one with GEQUAL and depth writes, behind it by one step closing to a
    small fraction of one (1/256 at the last device pixel at scale 1, 1/1024 at scale 4): with the key off the far surface shows where the two round to one step, which is the defect; with the
    key on the near surface shows at every pixel;
  - decal: a quad drawn on its base's plane from other vertices with GEQUAL, and with LEQUAL, and depth writes off,
    covers every pixel it spans, with the key on and off;
  - 3D: the same through a perspective camera, on planes 60 to 6000 units away and up to 63 degrees off facing it,
    with the near plane at 65535 and at 0, transformed by `ge.c` and by the GPU: with the key on, a decal with its own
    corners covers every pixel it spans, an EQUAL pass over the same vertices covers them all, and where the plane is
    flat or far a surface 0.3 of a step behind that writes depth shows at no pixel (with the key off it z-fights).
    A draw that writes no depth and lies past the lean, 0.6 of a step behind and on a near, tilted plane also what
    its depth changes over half a guest pixel, shows at none;
  - 3D decals: with the key on, 16 decals at pseudo-random places on each of 25 planes, 3 to 3000 units away and
    tilted in one or both directions, for each of the same three ways: every pixel they span shows them;
  - 3D depth: a tilted surface that writes depth after a decal stores the depth it stores without the decal, with
    the key on and off;
  - depth-equal: the base's own vertices drawn again with EQUAL cover every pixel; one step nearer, none;
  - upload: every 16-bit value written by the CPU reads back from the device unchanged, and a quad at a written
    step passes EQUAL against it while one a step away fails, from 0 to 65535;
  - readback: a scene's depth committed to guest VRAM hashes to the same value with the key on as the key-off run
    at the same scale (`--depth-ref`). The scene is a z-fight the key changes (the far surface shows at some
    pixels with the key off and at none with it on, which the test checks), drawn so that every pixel stores the
    near surface's step either way and that step is whole at each device pixel centre, away from the half steps
    where a 16-bit conversion's rounding is the driver's.

  The whole suite also runs once with `--depth 32`, and its cells that read the device's depth image read it at
  either format.

### 10.21. Supersampling (`ssaa`)

An Enhanced part (#2073), in the Vulkan GE renderer: each frame is drawn at 2 or 4 times the render scale on each
axis, and the presenter shows the average of the samples that fall in each pixel. It smooths the edges of
triangles, alpha-tested cut-outs and shader-made edges, which a higher render scale alone leaves stepped. It is a
presentation-only change (section 2.2), in the render-scale class: it changes the image the host shows, never
what the guest draws into, reads or waits for. The code is the comment at `s_ssaa` in
`src/rt/gpu_sdl3vk/ge_gpu.c`.

- **Setting.** Settings > Enhanced offers **Supersampling** (2x, 4x, 4x anyway or Off), for the library or for one
  game (section 10.5), and the launch line carries it as `ssaa=2` or `ssaa=4` for an Enhanced or Ace launch with it
  on (section 10.1); a missing key or `ssaa=off` is off. It needs no `tier=ace`. It is off in a fresh settings
  file and in no graphics preset, because of its cost (below): a preset leaves it as it is. It has no other switch.
- **The 4x guard.** 4x at a render scale of 3x or 4x makes the twin 6144 x 3264 or 8192 x 4352. On an RTX 3080 at
  render scale 4x it took about 9.4 ms of GPU time a frame in Hot Shots Tennis, and 9.6 % of frames took over
  20 ms (1.5 % without supersampling). So the player launches plain 4x at those render scales as 2x, unless the
  player picked **4x anyway** (owner decision, 2026-11-15, #2623). The render scale is the session's: the graphics
  preset's where one is chosen, else the Resolution row's. The rule is applied once, where the player resolves a
  title's parts (`player_play_resolve` and `player_ssaa_factor` in `src/player/player_state.c`), so the launch line,
  the pages and the player's log agree; the runtime checks whether that factor fits. The row
  steps 2x, 4x, 4x anyway, Off, and `settings.json` keeps 4x anyway as `"4-anyway"`, for the library and for each
  game. Where plain 4x is shown at those render scales the row's sentence warns: "About 16 times the graphics work
  at this resolution; may stutter. Runs at 2x; pick 4x anyway."; with 4x anyway it reads "About 16 times the
  graphics work at this resolution; may stutter. You chose 4x anyway." A settings file from before the guard keeps
  its `"4"`, which is plain 4x: it launches as 2x at render scale 3x and above and the row warns until 4x anyway is
  picked. A launch it lowers prints `[PLAYER] Supersampling 4x runs at 2x at render scale <n>x: 4x anyway is not
  chosen`. `test_ssaa_guard` (`test_player_state`), `test_ssaa_warning_rows` (`test_player_screens`) and
  `test_next_ui_enhanced_page_warns_for_supersampling_4x_at_4x` (`test_player_ui.py`) pin it. At 8x (#6385) the
  same rule holds, but 2x already makes the 8192 x 4352 images that 4x makes at 4x: on an RTX 3080 the drawing of
  a tennis court in Hot Shots Tennis with full 32-bit colour took 7.5 ms of GPU time at 8x, 16.4 ms with 2x and
  55 ms with 4x anyway, of the 16.7 ms a frame has at 60 FPS.
- **How.** It runs the host twin (section 10.11) at the render scale times the factor; the twin keeps the authentic
  colour unless full colour was asked for. At each present the twin is averaged down to the render scale by
  halving blits with linear filtering: one at 2x, two at 4x. Each halving step weighs four samples equally and
  stores 8 bits a channel, so at 2x each shown pixel is the mean of the 4 samples it covers, rounded once, and at
  4x the mean of the 16 it covers within two such roundings. Dither stays keyed to guest pixels, as at any render
  scale. At render scale 1 the twin draws from its own copy of the vertices, with the above-1x texture fixes
  (the render-scale item's edge box and nearest-sprite alignment, section 11.1) applied at the twin's scale; the
  authentic chain keeps the 1x vertices unchanged. The presenter, the speed readout, Smooth motion and Widescreen
  Fill take that image at the render scale, as without supersampling, so Fill's wings are drawn as usual.
- **Guest memory.** The authentic chain keeps the render scale, and nothing reads the twin or its average back,
  so guest VRAM, every readback, every block transfer into RAM and the frame each present commits to guest VRAM
  are those of a run without supersampling at the same render scale. The tests: ssaa-edge hashes guest VRAM after
  its scene is read back and requires the hash of a run without supersampling, at 2x and 4x and render scales 1
  and 2; twin-scene and the whole suite run with it on at 2x and 4x, so every readback and block-transfer case
  meets its own expected bytes with it on. Section 11.1's four items are unchanged, as for the twin: the extra GPU
  work is a host wait, never in the guest timing model.
- **What the picture shows.** Without it every pixel of a black-and-white scene is black or white; with it, pixels
  on an edge take the shades between, only within a pixel and a half of the edge, and every other pixel keeps its
  value (ssaa-edge, which reads the image the production present step, `target_prepare_present`, hands the
  presenter). 4x gives more shades than 2x can. A nearest-filtered sprite drawn one texel per guest pixel shows
  the authentic image at every pixel, since each guest pixel's samples hold the same texel (ssaa-sprite, at
  render scales 1 and 2). Present-source captures follow the shown image, so they hold the averaged picture.
- **Size check.** At launch and on a change of render scale, each side of the twin must fit the device's
  largest image, framebuffer and viewport (`maxImageDimension2D`, `maxFramebufferWidth` and `Height`,
  `maxViewportDimensions`). The estimated memory for the factor must fit in half of the largest
  device-local memory heap. With interlock the shader depth buffer (two bytes per twin pixel) must also fit
  `maxStorageBufferRange`. The estimate counts four render targets (two display buffers and two others), each
  with its twin and depth twin at the twin's scale (2 bytes a depth sample, 4 with `depth=32`, section 10.20) and
  its average at the render scale, the twin snapshot, and at 4x the halving step. If 4x does not fit and 2x does, the run uses 2x and says so in one
  `ACE_MODE: ssaa 2 (asked for 4: <reason>)` line; if nothing fits, supersampling is unavailable for the run
  (`SSAA: unavailable (<reason>)`, the reason naming each factor tried; the Ace report and stamps say so, the
  report's reason cut to its 95 characters). It never falls back to 1x without a
  message. A GPU without linear blits of RGBA8, or one that refuses the twin, makes it unavailable the same way.
  The estimate is not a promise: a title with more live render targets uses more, and a twin allocation that fails
  later turns the twin off for the rest of the run with one `TWIN: off ...` line and one
  `SSAA: off for the rest of the run with the twin` line (section 10.11), and the Ace report then gives
  `"ssaa": 1` with the factor asked for (twin-alloc-fail with `--ssaa 2`). At render scale 1 a failed allocation of the twin's vertices makes it
  unavailable the same way. `ssaa-limit` forces small limits and checks the factor chosen, the reason given and
  the Ace report.
- **Cost.** Every render op is drawn a second time, into the twin, at factor x factor times the render scale's
  pixels: 4 times at 2x and 16 times at 4x, plus one or two blits per present. The estimate above, with 16-bit depth, is
  17 MB at render scale 1 and 2x, 64 MB at 1x and 4x, 68 MB and 255 MB at 2x render scale, and 272 MB and 1020 MB at 4x
  render scale (render scale 4 with 4x makes 8192 x 4352 images). At 8x they are about four times those at 4x.
- **Stamps.** `ACE_MODE: ssaa <n>` at start; `SSAA: on (<n>x: the twin renders <w>x<h>, ...)` when the twin starts;
  the Ace report's `"ssaa"` (the factor in effect, 1 when unavailable) and `"ssaa_requested"` when the size check
  lowered it; and "2x supersampling" or "4x supersampling" in the pause menu's list of parts. Section 10.4
  applies.
- **Tests.** `gpu-coherence-selftest` runs ssaa-edge without supersampling to write a reference at render scales 1
  and 2 and at 2x and 4x against it, twin-scene, ssaa-sprite at 2x and 4x (render scale 1) and at 4x (render
  scale 2), the whole suite at 2x and at 4x, twin-gate with it on, and ssaa-limit with a forced memory budget and
  a forced largest side. `ace-selftest` checks the key's parsing,
  order, report and words; `test_player_state` the setting, its presets, its launch line and the 4x guard.

### 10.22. Unclipped SAS Mixes Through a True-Peak Limiter (`peak=limit`)

The PSP's SAS core adds a grain's voices, and with `__sceSasCoreWithMix` the caller's own PCM, then stores the sum
as int16, saturated. Some games clip their own sound this way: #2135 counted 126 full-scale samples in a 4 s burst
at the Hot Shots Tennis (UCUS98701) title logo on a PSP-3000. Authentic keeps doing exactly that. `peak=limit`
(#2137) plays the same mix without the hardware's clipping: the unsaturated sum, through a true-peak limiter at the
host's output.

- **The line.** `peak=limit` sits after `ssaa` and before `glyphs` and `cull` and is written only when on;
  a missing `peak` and `peak=off` are off. It is an Enhanced part and needs no `tier=ace`. A build without it
  (`ACE_HAS_PEAK`) refuses the line.
- **What the guest sees: nothing.** The guest's SAS buffer gets the PSP's saturated bytes in every mode, because a
  game may read it back; `hle-thread-selftest` checks them byte for byte against a run with the part off. The
  limiter keeps a channel's queue depth: a push of n frames queues n frames.
- **Where the wider mix comes from: provenance, checked by bytes.** The guest reads SAS output from guest memory, so
  the sum can reach the host only through the buffer the game hands to `sceAudioOutput*`. The other design, a host
  mix fed beside the guest's in place of that output, would have to guess which output carries which grain and
  would drop whatever the game does to the buffer after the mix (its own volume, its own music, a copy). So the
  SAS mixer (`src/rt/hle_audio.c`) keeps, for the host only, the last eight stereo grains whose sum it saturated:
  the address, the bytes it stored and the sum before saturation, with the same voices, envelopes, resampler
  (`sas=sinc` included) and input gain as the stored grain. A new mix over a kept grain's span forgets it. An
  output (`sceAudioOutputBlocking`, `sceAudioOutputPannedBlocking`, `sceAudioOutput2OutputBlocking`, and
  `sceAudioSRCOutputBlocking` at 44.1 kHz) whose span holds a kept grain's bytes unchanged gives the host that
  grain's sum for those frames; a span the game changed after the mix, a copy of the grain elsewhere, a mono
  output, a 48 kHz SRC output and the raw four-plane output mode play the guest's bytes. Where the store did not
  saturate, the sum is the stored value, so nothing is kept.
- **The limiter (`src/rt/audio_sdl3.c`).** With the part on, every push of every channel passes through one limiter
  per channel in place of the per-sample clamp, at the channel volume and master volume as before. Each frame's peak
  is its own sample and the inter-sample peaks on either side, read at 4x through a 16-tap-a-phase windowed-sinc
  interpolator. The gain a frame needs is the ceiling over its peak; the gain applied is a minimum over the next 64
  frames, released exponentially (50 ms), then averaged over 64 frames, so it falls over 1.45 ms before a peak and
  is at most what the peak needs when it arrives. The ceiling is -0.3 dBTP as that detector reads it; read at 16x,
  the overflow fixture's hard 62000-count step rings 0.13 dB past it, still under full scale. The output is 71
  frames (1.61 ms) late. A frame below the ceiling comes out bit-exact unless a peak's attack or release reaches it
  (the release is back within half a count of unity well inside a second), so the level is the PSP's wherever the
  PSP did not clip; only the overs are rounded off instead of cut. A stream that stops leaves its last 71 frames in the
  limiter until that channel's next push or hold of silence (`sr_audio_push_silence`, which passes through the
  limiter too), which plays them first, in order. A push or hold that finds the channel played dry (a device pull
  found nothing) drops them instead (after the gap they would be a 1.6 ms fragment ahead of the new sound); a hold
  also drops the converter's kept-back frames, a push leaves them in place. Nothing is invented. The video
  recorder (`sr_videorec_audio`) and the counters keep the guest's copy.
- **Off.** Without `peak=limit` neither side runs: the SAS mixer keeps nothing, `sr_audio_push` is the plain push,
  and `sr_audio_push_wide` is the plain push of the guest's copy (`audio-selftest` checks the bytes). Fast forward
  pushes nothing, so nothing is limited while it runs.
- **Stamps and the report.** `ACE_MODE: peak limit (...)` at start; the badge's words say "unclipped sound"; the
  report's `"peak"` block gives `on`, `pushes_wide` (pushes that carried a kept sum), `frames_wide` (their frames
  where the sum and the guest's copy differ), `frames_limited` (output frames whose bytes the gain changed) and
  `min_gain`. The part
  is confirmed once the SAS mixer and the audio backend both take the switch (`driver.c`); a link without either,
  the headless gate, reports it as never run. The backend refuses the switch when there is no host output to
  limit (`SR_AUDIO_DISABLED=1`, `SR_AUDIO_BACKEND=null` or `SR_HEADLESS=1` without a back end, or an open already
  refused), and a run whose device never opened reports the part unavailable at exit. Section 10.4 applies.
- **Tests.** `hle-thread-selftest` runs the overflow fixture (twenty full-scale voices over caller PCM through
  `__sceSasCoreWithMix`): the guest's bytes are identical with the part on and off; the output of that buffer
  carries the sum, past 16 bits exactly where the store saturated and the guest's value elsewhere; a buffer changed
  after the mix and a copy play the guest's bytes. `audio-selftest` checks that the part off is the plain push; that
  quiet audio comes out bit-exact and 71 frames late with an unchanged queue depth; that a hold of silence keeps
  the order; and that a sine reaching 6.6 dB
  past 16 bits leaves no sample past the ceiling and a true peak (read at 16x) under full scale, a gain that falls
  before the overflow arrives, the
  passage before it bit-exact and the one after it at the input's level within 0.1 dB.
- **The player's part.** Settings > Enhanced offers it as **Unclipped sound** (On or Off), for the library or for
  one game; settings.json keeps it as `"peak": "limit"` or `"off"`, and an Enhanced or Ace launch with the part on
  carries `;peak=limit` (section 10.1). `test_player_state` checks that the line the player writes is the one the
  runtime's parser takes and writes back.
- **Not yet.** The Hot Shots Tennis title-logo
  check (no full-scale sample, and the non-clipping music at the PSP's -15.6 dBFS) waits for the #2135 console read.
- **Tier:** Enhanced. **Default:** off, and in no graphics preset.

### 10.23. Soft Shadows

An Ace part (#1732). Many PSP games draw a character's shadow as one small texture, a dark disc or blob whose alpha
falls from opaque to clear over a few texels, stretched across a quad under the character. Above 1x those few texels become a hard,
stepped rim. This feature draws the textures a title's package names as its shadows with a smooth edge, at every
render scale: at 1x the softened copy is sampled at guest resolution, so the rim is softer there too. It is
guest-visible (section 11.1): section 11.3.13 is its entry and says what the guest can observe; this section says how
it draws. The code is `tex_soft_init`, `tex_soft_match` and `tex_xs_offer` in `src/rt/gpu_sdl3vk/ge_gpu.c`, with the
filter `nk_tex_soften_alpha_edge` and the digest `nk_tex_soft_shadow_digest` in `src/rt/gpu_sdl3vk/tex_scale.c`.

- **Declaration.** The runtime softens only what a package declares, through
  `nk_ace_soft_shadows_declare(key, digests, count, edge_texels)` (`src/rt/ace.h`) before the renderer starts: a
  32-byte key, at most 256 digests, and for each one an edge width of 1 to 4 source texels. A declaration with a
  missing key, more than 256 digests or an edge outside that range is refused whole and says why on one
  `ACE_MODE: soft shadow declaration refused (...)` line. The declaration comes from the title's package field
  `ace_parts.soft_shadows` (section 9.8): the generated `sr_register_all` passes the executable's stock-digest key,
  the declared texture digests in order and their `edge_texels`, once, before the guest runs. A build whose package
  has no such part declares nothing, and a run with the part on reports it unavailable (section 11.3.13).
- **Match.** A texture is a candidate only when it has one mip level and is at most 64 x 64 texels, and no
  replacement pack image (section 10.12) is found for it. Its digest is HMAC-SHA-256 (RFC 2104, on the runtime's
  SHA-256) under the declared key, over the bytes `soft shadow texture v1`, a zero byte, the width and height as
  16-bit little-endian integers, and the decoded level-0 texels as RGBA8888, red first. Each upload of a content is
  hashed once: the answer is kept on the texture cache entry for that upload, so later draws, retries and a copy
  remade after a reclaim do not hash it again; a texture the guest uploads again is hashed again. A texture whose
  digest is not declared is drawn as before. A match is counted when it is hashed, so a declared texture that is
  also a render target counts as matched but is never drawn soft (below).
- **Finding a digest (`SR_ACE_SHADOW_CANDIDATES`).** A package author finds the digest a texture's
  `texture_digest` must hold by running the title with the part on and `SR_ACE_SHADOW_CANDIDATES=1` (exactly `1`;
  any other value lists nothing). After `SOFT_SHADOWS: listing candidates (...)`, the renderer prints, on stderr,
  `SOFT_SHADOW: candidate <w>x<h> digest=<64 lowercase hex digits>` once for each distinct content it hashes, that is
  for every texture the match rule above considers, declared or not, with its size in decimal. A run lists at most
  1,024 distinct digests; past that, one `SOFT_SHADOWS: candidates past 1024 distinct textures are not listed` line
  says so. The renderer hashes only while a declaration is in force, and a declaration needs the key and at least
  one texture: to list candidates for a title whose shadow digest is not known yet, the author declares one
  placeholder texture (any 64 lowercase hex digits, which no texture matches) and replaces it with the digests found.
  A listing names sizes and keyed digests, never texels.
- **Softened copy.** A match takes a 4x copy in place of any xBRZ copy (xBRZ scales only the textures no pack image
  and no declaration claims), through the scaled-copy machinery of section 10.10: its VRAM budget
  (an eighth of the GPU's memory, 512 MiB to 2 GiB, when `SR_TEX_SCALE_BUDGET_MB` sets none), its reclaim, retry and stale rules, and the texture's own filter and wrap
  state as the copy's sampler. The copy is made on the renderer thread and stored at once, as a replacement image is,
  so the draw that found it is normally the first to show it (a draw that finds the upload budget of that present
  spent, or earlier finished copies waiting, shows it on a later draw). It is made in integer arithmetic: colour and alpha are each
  interpolated bilinearly with clamp-to-edge, and the alpha is then box-blurred over a square of radius
  `edge x 4` output texels, also clamped to the copy's edges. The header states two guarantees and
  `tex-scale-selftest` checks both: an output texel whose source neighbourhood (every texel within `edge + 1` source
  texels) has one alpha keeps that alpha, so the opaque core and the clear surround are unchanged; and, for a
  texture whose border band of `edge + 1` texels is clear, the copy's total alpha is 16 times the source's within
  half an alpha step per output texel. The guest texture in VRAM is never written, and a texture that is also a
  render target is never softened.
- **Renderers.** Only the Vulkan GE renderer softens. The software renderer draws the stock texture, and a run with
  the part on there reports it unavailable with that reason.
- **Setting.** The `shadow` key of the `SR_ACE` launch line (section 10.1): `shadow=soft` or `shadow=off`, an
  optional key; a missing one is off, `shadow=soft` needs `tier=ace`, and any other value refuses the line. In the
  player it is the part "Soft shadows" (`"shadow"`: `soft` or `off`) on the library's Settings > Enhanced page and
  on each game's own page (section 10.9), off in a fresh settings file and in no graphics preset; the launch line
  carries `;shadow=soft` only for an Ace launch with the part on, after `;pad=late` and before `;cull=on`.
- **Stamps.** `ACE_MODE: shadow soft (...)` at start, then
  `SOFT_SHADOWS: on (declared=<n>, factor=4, budget_mb=<n>)` from the renderer, and
  `SOFT_SHADOWS: exit (hashed=<n>, matched=<n>, queued=<n>, bound_draws=<n>)` when the run ends. The first draw
  that binds a softened copy confirms the part in the report (`"shadow": "soft"`, `"shadow_declared"`); a run that
  never binds one reports it unavailable, with the reason.
- **Tests.**
  - `tex-scale-selftest` checks the filter against a direct, unseparated reference on a synthetic disc, pins one
    output row at edge 1, and checks the interior and alpha-mass guarantees, a monotone ramp and determinism for every
    edge width, and the size refusals. It also checks HMAC-SHA-256 against RFC 4231 test cases 1, 2 and 6 and pins
    the match rule's digest for a synthetic 2 x 1 texture, the candidate line for that digest, and the
    once-per-content table behind it.
  - `tools/test_enhancement_package.py` (`TestAcePartsSoftShadows`) checks the part's schema and validation, its
    published form, that the declaration digest and the cache key cover it, and, on a synthetic executable, the one
    declaration call codegen emits with the executable's key and the declared digests, and none without the part.
  - `ace-selftest` pins the key, its values, its Ace gate, the declaration's refusals and the report fields.
  - `gpu-coherence-selftest --case soft-shadow` draws synthetic discs magnified at render scales 1 and 4 with the
    part on, off and undeclared, with xBRZ off and at each factor from 2 to 6: two declared discs (CLUT4 and 4444)
    get a smooth ramp, keep their interior and are the same frame whatever the xBRZ factor, and the undeclared disc
    is drawn exactly as with the part off. A freed copy is made again without a second hash; a texture the guest
    rewrites to undeclared content gives up its copy for what the part-off run draws, and takes it back when the
    declared content returns; a replacement pack's image for a declared texture is drawn instead, unhashed. With
    `SR_ACE_SHADOW_CANDIDATES=1` and the part on, each distinct content hashed is listed once; with another value,
    or the part off, nothing is listed. Guest VRAM outside the frame is unchanged, and the counts on the exit line
    match.
  - `test_player_state` and the player screens test pin the part, its settings, presets and launch line.

**Next layer: real shadow maps.** Softening a blob keeps the title's own shadow shape. Shadows cast by the scene's
geometry need a light-space depth pass over the title's shadow casters. That pass needs a GE scene seam that knows
which draws are casters, and that knowledge has to come from package-declared draw classification. The renderer
also needs a shadow-compare sampler and a receiver pass, and must suppress the title's own blob quads once real
shadows draw. That is GE scene-level work, comparable to the RTX Remix seam
([#1330](https://github.com/Jstar269/Nakagawa-Recomp/issues/1330)), not a texture change, and this feature does not
start it.

### 10.24. The Render Notice

The runtime says over the picture when it draws the game a slower way than the run asked for
([#2151](https://github.com/Jstar269/Nakagawa-Recomp/issues/2151)). The owner decided on 2026-11-06 that the notice
shows in Authentic mode too and that the user can dismiss it. It is not an enhancement and no play mode turns it on
or off: it is a host-window fact, and it changes no guest byte, no capture and no recording (section 10.2).

- **When.** The start-up fallback is named in the `render_path` boot event
  ([debugging guide](DEBUGGING.md#performance-issues)). `gdi_presenter` means SDL3/Vulkan did not start and the
  Windows GDI window shows a software-drawn picture. `software_ge` means the requested Vulkan GE renderer did
  not start. `vulkan_cpu` means the Vulkan presenter selected a CPU device and takes precedence over
  `software_ge`. An explicitly selected GDI or software GE path alone does not trigger the notice.
  The notice shares the player's "Drawn in software" heading and explains why the game may run slower and
  how to hide the notice.
- **Device features in the player.** The same event can append `missing_features`, a list of Vulkan
  capabilities the run requested but its device lacks. It leaves the existing presenter, GE and fallback
  values unchanged, so an older player still reads the path. The game page names the missing features and can
  also explain that Vulkan is running on the CPU. The library card shows a Graphics Note indicator without
  changing its size. Graphics notices are separate from package status. Hide keeps the recorded status and
  hides the named features for this game during the player session. If a later launch reports a newly missing
  feature alongside hidden ones, the game page names the new feature and keeps the others hidden. Each launch
  reads a fresh status. A record without the optional field has no feature list. The feature list is not
  added to the in-window overlay.
- **Not in the window.** An effect the GPU renderer hands to the software rasterizer while the game runs (a
  `render_fallback` event) is named on the game's page in the player, not over the picture: the in-game UI is made
  at start so that no present pays for it, an authentic run with nothing to say at start makes none, and the notice
  could name no action for the person to take.
- **Out of graphics memory.** One fact met while the game runs is said over the picture (the owner's decisions of
  2026-12-07 and 2026-12-20, [#3783](https://github.com/Jstar269/Nakagawa-Recomp/issues/3783)): a render target's or
  depth surface's image the GPU renderer could not make for want of memory (`gegpu_target_memory_failed`), whose
  primitives then go to the software rasterizer. From the next accepted present, once per run, the same chip says
  "Out of graphics memory", what it costs and what may help (a lower render scale), until any pause hides it; the
  start-up notice keeps the chip while it shows. The in-game UI is made then if it was not made at start. The
  renderer's own log line and the exit line's counts stay as they were. Such a run prints
  `RENDER_NOTICE: gpu_memory is shown over the picture until hidden`, or that it is not shown because the in-game UI
  is unavailable, and `RENDER_NOTICE: gpu_memory hidden for the rest of this run` when the person hides it. The GDI
  window has no GPU renderer, so it never shows it.
- **Where it is drawn.** On the Vulkan presenter, a chip at the bottom left of the window, drawn by the presenter's
  UI pass on the swapchain image after the frame blit, through the in-game UI
  ([`src/rt/gpu_sdl3vk/ace_ui.h`](../src/rt/gpu_sdl3vk/ace_ui.h)). The UI is made at start when the notice is due,
  unless an Ace run made it already; a UI made only for the notice draws no Ace readout and no launch notice. The
  chip scales with the window's display scale, wraps its words to at most three lines, stays inside the 16 px safe
  area, and gives its place to an open on-screen keyboard. On the GDI window it is a band of text in the system's
  message font over the foot of the picture, wrapped to the window's width and never taller than the lower half.
- **Hiding it.** It does not fade. On the Vulkan presenter any pause hides it for the rest of the run: opening the
  pause menu (Esc, F1 or Guide), the automatic pause when the pad goes away, and a pause request the runtime
  refuses. The GDI window has no pause menu; F1 hides it there. Hiding it changes nothing the player is told: the
  boot event and the game's page keep the fact. There is no setting and no environment switch.
- **When it cannot be drawn.** A run that cannot make the in-game UI (no UI fonts, no SDL3_ttf, a Vulkan object that
  cannot be made) prints `RENDER_NOTICE: fallback=<name> is not shown over the picture: the in-game UI is
  unavailable (<reason>)` and reports nothing hidden at a later pause, and a GDI window too small for one line
  prints that the notice could not be drawn. On the Vulkan presenter, the first present after start whose UI pass
  was handed the notice and drew nothing (its pass, targets or vertex data could not be made) prints, once,
  `RENDER_NOTICE: fallback=<name> could not be drawn over the picture after start: the in-game UI pass drew
  nothing; the render_path boot event still names it`; later presents still try to draw it. A
  host with neither presenter has no window to draw on and reports `window_unavailable`. A run that shows it
  prints `RENDER_NOTICE: fallback=<name> is shown over the picture until hidden`, and
  `RENDER_NOTICE: hidden for the rest of this run` when the person hides it.
- **Tests.** `gui-present-selftest` checks the words, when the notice shows, that the person's pause request hides
  it through the input path every present runs and that the pad going away does not, that a present whose UI pass
  drew nothing says so once by name while one that drew it says nothing (the rule the UI pass calls, not a failing
  Vulkan pass), that the memory notice becomes due after the GPU renderer's latch and is drawn, yields to the
  keyboard and the start-up notice, and hides at a pause (`gpu-coherence-selftest`'s `target-image-fail` checks that
  a render target's failure sets the latch and a texture's does not), and, on Windows, the GDI frame:
  byte for byte the earlier `StretchDIBits` call with nothing to say or after hiding, and only the band differing
  while it shows, at six window sizes. `ace-ui-selftest` lays the chip out at thirteen window sizes and display
  scales, alone and beside Ace Mode's chips, and draws it on a Vulkan device, where every pixel outside the chip
  stays the frame's. `gpu-capture-selftest` presents through a UI pass that paints the whole swapchain image and
  checks that the capture is the guest's frame, byte for byte the capture of a present without the pass.

### 10.25. Changing the Render Scale While a Game Runs

The Vulkan renderer sets the initial render scale at launch (`SR_GPU_SCALE`, `SR_RESOLUTION_SCALE`). An Enhanced or Ace
run can change it from the pause menu, **Settings > Render scale** (1x to 4x, or 8x; #3391, #6385), without a relaunch.
A session recorded with **Record the next session** has no such row (#4969): the recording could not hold the change.
If nobody uses the row, the renderer allocates no images, copies no bytes and prints no messages for a live change.
An Authentic run has no row, and the renderer refuses the change (`gegpu_set_render_scale` in `src/rt/gpu_sdl3vk/ge_gpu.c`).

- **What the guest sees.** What it sees in any run at the scale in force (section 10.3): above 1x a present commits
  the top-left device pixel of each guest pixel. The change itself writes no guest memory. A surface the GPU drew and
  the game has not read yet is carried across, and a read after the change gives the bytes a read before it would
  have. Guest logic, the generated code, the package key and the guest timing model are unchanged. No guest code runs
  while it happens. In a pause the game stands anyway. In a room the menu lies over the running game (#5853): there the
  change is made between two of the game's time slices, on the thread that draws, and the game sees one long frame.
- **How it is done.** Everything queued finishes first. Then every object whose size follows the scale is made new
  beside the one in use: the render targets and depth buffers with their host twins, Fill's wing canvases, the
  snapshot images, the staging and readback buffers and, on the interlock path, the shader-depth buffer. Each
  surface's pixels are copied into its new image, and only then are the two sets exchanged and the old one freed.
  Textures, pipelines and samplers do not depend on the scale and stay.
- **The picture carried over.** A device pixel of the new image takes the pixel of the old one at the same place in its
  guest pixel, rounded down, and the top-left one is always kept exactly. No pixels are mixed, so a 16-bit target's
  colours stay on its lattice and its stencil stays a stencil. Going up, a surface a game drew once and keeps (a
  reflection, a menu's background) stays as coarse as it was drawn until the game draws it again. A host twin starts
  again from the authentic image, so full 32-bit colour also returns with the next draw.
- **Refusals.** A change that cannot be made leaves the old scale in force with every object as it was. The row then
  says `Needs the Vulkan renderer.` when that renderer does not run, `Only Enhanced and Ace can change this.` in an
  Authentic run and `Couldn't change it. Try a lower scale.` for every other reason. The log has the exact reason:
  `gegpu: render scale stays <n>x (<reason>)`. For a moment both sets are in GPU memory, so a card close to full can
  refuse a change that a relaunch at that scale would take. With Fill, the wider picture must fit the device's
  image limit too. At launch or when the window grows, the renderer narrows the wings to fit and logs it.
- **The run's other parts.** 32-bit depth, the twin, texture filtering, texture scaling and the rest go on as they
  were. Supersampling keeps the factor the launch line asked for where it fits. A run started below 3x with 4x runs at
  2x while the scale is 3x or above, and at 4x again below that, whether the player chose 4x or 4x anyway: the launch
  line has only the factor (section 10.21). So a run with 4x anyway drops to 2x there until the next start, which
  draws 4x where it fits. A run started at 3x or above keeps the launch factor (2x from a plain 4x) where it
  fits. The renderer refuses a change if even 2x does not fit. Sharp game text drops its rebuilt glyphs and builds them at the
  new scale; at 1x it waits. A part the start could not give (sharp game text in a run started at 1x) stays off until
  the next start. Smooth lines need nothing made at the start, so they follow the scale (section 10.29).
- **After a graphics restart (#5857).** The renderer starts again as the launch did and then changes to the scale the
  player last picked, by the same steps, so the scale and its supersampling are what they were. A graphics card that
  can't have it stays at the launch's scale and logs the refusal. A higher picked scale may itself be what loses the device,
  so the restart gives it up before it gives up itself: in the ninth of its ten tries (section "A lost graphics device" of
  `src/rt/gpu_sdl3vk/README.md`) if a new device was lost before in the same count, and in the tenth in any case. The game
  then goes on at the launch's scale. A driver that was only slow, and is back for the first time in the ninth try, keeps
  the picked scale. A picked scale lower than the launch's always stays, since the launch's would only ask for more. The launcher has kept a given-up scale for the game all the same, so its next start uses it and may
  lose the device again. A change during which the device is lost is refused.
- **Kept for the game.** The runtime writes `BOOT_EVENT phase=render_scale scale=<n>` for each change that took. The
  player stores the scale as the title's own (`"render_scale"` in its `"title_play"` entry, section 10.9), which wins
  over the graphics preset's and the Resolution row's in that title's Enhanced and Ace launches. Picking the library's
  own scale removes it, and the game follows the library again. The game's page shows and changes it: **Render scale**,
  on its Enhanced options' Picture tab. A run started in Performance mode (section 10.9) is told
  `SR_RENDER_SCALE_NOT_KEPT=1`: its choice lasts until the game closes, the row does not say it is saved, and the
  player stores and removes nothing. The Android app does not read the event yet: there the choice lasts until the
  game closes, and the row does not say it is saved.
- **Stamps.** `gegpu: render scale <a>x -> <b>x (<w>x<h> internal) in <t> ms`, and `ACE_MODE: ssaa <f> (...)` when
  supersampling's factor moves.
- **Tests.** `gpu-coherence-selftest`'s `live-scale` changes the scale before each frame of one run, through 1x to 4x,
  8x and back, and compares it with fixed-scale runs of their own process: the guest memory of both drawn buffers and
  every device pixel shown are equal in each frame. The scene keeps a texture target and a depth buffer it draws only
  once and a CPU write not yet applied. Each change must leave guest VRAM as it was, a read after a change must give
  the pixels drawn before it, a blend after a change must not read a snapshot taken before it, Fill's picture must
  keep its wings, and a change made to fail at each of its steps must be refused with the old images in place. It runs
  on both destination-read paths, with supersampling, with the full-colour twin and `depth=32`, and under the
  Vulkan validation layer. At 8x the test checks device limits separately and expects a refusal if 2x cannot fit.
  `live-scale-fill` checks the cropped picture and a refused change with a 4096-pixel limit. `live-scale-submit`
  loses the device on each submission in turn, including the one that seeds the twin.
  `live-scale-owed` changes the scale between the steps of the depth and overlap scripts
  (`depth-partial-users`, `depth-partial-order`, `overlap-order`): the depth rows and columns, pictures and stores that
  only an image holds at that moment must still reach the game as `ge.c` leaves them. `live-scale-lost` loses the device at a picked scale, twice in a row and inside a change, and compares the frames after each restart with that scale's. `gpu-glyph-selftest` checks the
  glyphs after each change, `nk-ui-overlay-screens-selftest` the row, `gui-present-selftest` the event a change that
  took writes and a refused one does not, with the sentence for each refusal, and the player's
  `test_play_mode_render_scale` what is kept.

### 10.26. Low Latency

The Enhanced part "Low latency" (`"latency"`, off for a new library and left alone by every preset) takes away frames
that stay queued for the display ([#2299](https://github.com/Jstar269/Nakagawa-Recomp/issues/2299)). It reaches the
runtime as `SR_LOW_LATENCY=on`, which acts only in a run whose `SR_ACE` line is on, so an Authentic run never skips a
frame for it.

- **What it removes.** The scheduler paces the guest and a game-frame present never waits for the display. With VSync
  on, one late moment (a hitch, a window move) can leave one or more finished frames waiting for the display, and a
  display that runs at the game's rate never catches up: every later frame is shown that much later. With VSync off
  nothing queues, and the part does nothing.
- **How.** Each game frame carries a present id (`VK_KHR_present_id`), and before a present the presenter asks, without
  waiting, which ids have been shown (`VK_KHR_present_wait`). A count of waiting frames that never falls below n over
  60 presents, and was at least n in the 60 before, is a standing delay of n frames: one present is then skipped, as a
  present to a busy display already is. Only a queue is shorter right after a skip. If the count is not lower within
  24 presents, the delay is the compositor's own or the slow drift between a display and a game whose rates differ a
  little, and a count of that size is left alone until the swapchain is rebuilt. A count that comes back after a skip
  took it away has to stand for 300 presents before the next, and then for 480 (`sdl3vk_queue_drain_step`).
- **What it never changes.** The guest's clock, its input sampling, guest memory, captures and the picture drawn. A
  present that may wait for the display (a capture, a deterministic-clock or turbo run) is never skipped. A recording
  repeats the previous picture at a skipped frame, as it does for a busy display.
- **Without the extensions.** The path is chosen by what the device lists and supports, both extensions and both
  features (`sdl3vk_pick_latency_path`). Without them frames are shown as before, one log line names what is missing,
  and `BOOT_EVENT phase=display_option option=low_latency state=unavailable` makes the part's row say that it has no
  effect, until a later session reports `state=on`.
- **Measuring.** `SR_LOW_LATENCY=measure` counts the waiting frames and skips none, in any play mode: the "before"
  figure. The performance HUD's Queue row and a line at shutdown give the mean. The launcher passes `measure` on to an
  Enhanced or Ace game, whatever the part is set to; it still starts an Authentic one with `off`.
- **Limits.** Known by simulation only (`gpu-capture-selftest`): a display at 59 Hz or slower refills the queue as
  fast as it is drained, so nothing is gained there. On a display a little faster than the game up to three frames are
  skipped for nothing while the drift is learned, and again after each new swapchain. The latency on a real display has not been measured. NVIDIA
  Reflex (`VK_NV_low_latency2`) and AMD Anti-Lag (`VK_AMD_anti_lag`) are not used: both delay the start of a frame,
  which here is the guest's VBLANK clock.
- **Tests.** `gpu-capture-selftest` checks the choice over fake extension lists, the skip rule against simulated
  displays, and the real present path with a stand-in for the driver's answer; `test_player_state` and
  `test_launch_resolution` check the setting, the row's sentence and the exported value.

### 10.27. HDR Output

The Enhanced part "HDR output" (`"hdr"`: `200`, `300`, `400` or `off`; off for a new library and left alone by every
preset) shows the window on an HDR display through an HDR10 swapchain, with white at the chosen luminance in cd/m2
([#2298](https://github.com/Jstar269/Nakagawa-Recomp/issues/2298)). It reaches the runtime as `SR_HDR`, a whole number
from 80 to 500, which acts only in a run whose `SR_ACE` line is on, so an Authentic window is always SDR.

- **The mapping.** The finished picture is the SDR one, sRGB-encoded with BT.709 colours. One compute pass
  (`src/rt/gpu_sdl3vk/shaders/hdr10.comp`) decodes it with the sRGB curve (IEC 61966-2-1), multiplies it by the chosen
  luminance, converts it to BT.2020 primaries (ITU-R BT.2087) and encodes it with the PQ curve (SMPTE ST 2084) to 10
  bits. Black stays black, white is the chosen luminance and nothing is brighter: no highlight is invented, no colour is
  made stronger and no tone mapping runs. `VK_EXT_hdr_metadata`, where the device has it, tells the display the same.
- **One white for the window.** The game, the in-game UI, the performance HUD and the pause menu are drawn into one
  8-bit picture before the pass, so they share that white. The launcher is an SDR window of its own, at the brightness
  the system gives SDR windows.
- **When it runs.** The surface must offer A2B10G10R10 or A2R10G10B10 in `HDR10_ST2084`, through
  `VK_EXT_swapchain_colorspace` (`sdl3vk_pick_hdr10_pair`), and on Windows HDR must be on for the display the window is
  on (`hdr_system_on`). Every new swapchain is judged again. Otherwise, and when the pass or the swapchain cannot be made, the window is SDR as without
  the part, one log line says why, and `BOOT_EVENT phase=display_option option=hdr state=unavailable` makes the part's
  row grey and read-only until a later session reports `state=on`. Before a report, the launcher needs
  HDR on its SDL window or HDR10 in Android's display capabilities to enable the row.
- **What it never changes.** Guest memory, captures and recordings: they are read before the pass, and stay SDR.
- **Limits.** scRGB swapchains are not used. A system HDR switch flipped while a game runs, or a window moved to another
  display, acts at the next swapchain, such as a window resize. On Windows, SDL knows another display's HDR as it was
  when that display appeared: if it was switched after that and before the window moved there, the old state counts.
  SDL reports a switch made after the move only when it changes the HDR values the window last had, so HDR turned off
  on a display that took the window from an SDR one can be missed, and the next swapchain is then still HDR10. SDL
  also calls HDR off when the display's peak is not above the system's SDR white level, so a dim HDR display with the
  SDR brightness slider high stays SDR. The pass runs once per present at the window's size. On Vulkan 1.1
  it writes through an R32_UINT view of a matching 10-bit image when supported. Otherwise it copies from
  R32_UINT. The cost on Adreno 722 needs another measurement ([#6297](https://github.com/Jstar269/Nakagawa-Recomp/issues/6297)).
- **Tests.** `gpu-capture-selftest` checks the choice over fake surface lists, and presents a game frame, the UI pass
  and both pause overlays through the production path with a stand-in HDR10 swapchain. It compares the encoded texels
  with codes computed apart from the shader from the published formulas, and takes each way back to SDR.
  `test_player_state` and `test_launch_resolution` check the setting, the row's sentence and the exported value.

### 10.28. Movie Captions (`captions=on`)

The user's own caption file, shown over a game's movies
([#3401](https://github.com/Jstar269/nakagawa-recomp/issues/3401)): a translation of a movie that was never
translated, or subtitles for one that has none. The idea was reported from Lord of Apocalypse Recompiled
(GPL-3.0-or-later), which writes captions into the decoded picture; this is the project's own implementation, and it
draws at presentation. The project ships no caption text.

- **Movie captions (Experimental)** is off by default. Put `captions.txt` in your user data folder.
  Turn it on under Settings > Enhanced > On-screen or on a game's Enhanced options page.
  Enhanced and Ace use the same file. Authentic shows no captions. The launcher passes the path in
  `SR_MOVIE_CAPTIONS` only with `captions=on` and clears it otherwise. On a hand-written launch line
  the key accepts `on` or `off` and defaults to off.
- **The file** is UTF-8 text of at most 1 MiB. Its first line is `nakagawa-captions 1`; a line that begins with `#`
  and an empty line say nothing.

  ```text
  nakagawa-captions 1
  # the opening
  movie <64 lowercase hex digits>
  120 209 First line of words\nand a second one
  240 300 The next caption
  ```

  `movie` gives the SHA-256 of the 2,048-byte PSMF header the game hands the decoder, which the player's own log prints (below). A cue is the first and the last decoded picture it covers, counted from 0, and its words: at most 240
  bytes and three lines, with `\n` for a new line and `\\` for a backslash. A movie's cues come in rising order and do
  not overlap. At most 256 movies and 8,192 cues.
- **Finding a movie's digest.** With captions on, each movie prints `MOVIE_CAPTIONS: movie <digest> starts (<n> cues)`.
- **A bad file is refused whole**, by line and reason and never by its words: `ACE_MODE: captions unavailable (the
  caption file was refused: line 4: a cue starts before the one above it ends)`. The run goes on without captions.
- **What is drawn.** The words in one chip at the bottom centre of the window, through the in-game UI
  ([`src/rt/gpu_sdl3vk/ace_ui.h`](../src/rt/gpu_sdl3vk/ace_ui.h)), over the swapchain image. An open keyboard or
  system dialog takes its place, and the render notice stays under it. With the touch pad shown, the chip stands
  at the free place nearest to that, beside the pad's zones. A long line wraps, up to six lines in all.
- **When.** Each decoded picture carries its cue through buffering, pause and resume. The first and last
  pictures both count. The cue stays with a paused picture until the picture changes or the decoder closes
  or restarts. Smooth motion keeps the earlier cue on an in-between frame.
- **Matching.** Captions turn on the eight picture notes described under Movie frames the GE presents,
  even without upscaling. The GE uses the same texture and target rules. CPU presentation checks the
  displayed buffer for a noted picture or an exact copy. These checks read guest rows without preparing
  or writing them. A copy that matches different cues gets none. An unrecognised picture gets none.
  YCbCr buffers keep the cue with a hash of the decoded planes for conversion to 8888.
- **What never changes.** The decoded picture, guest memory, the guest's frame, captures and recordings, and every
  guest-visible result: a run with captions differs from the same run without them on the swapchain image alone.
- **Evidence.** The flight recorder's media class records each cue at decode (kind 37: the cue's number in the
  file, the picture and the decoder), never its words.
- **Limits.** Words are drawn with the fonts of the in-game UI, so a character they lack has no picture. A game that runs its own PSMF player module and never gives `sceMpeg` the movie's header has no digest
  to match, so it gets no captions. A movie that loops without its decoder being flushed keeps counting, so its
  captions show the first time only. The captions need the Vulkan presenter; the GDI window shows none and says so.
- **Tests.** `ace-selftest` checks the file format, each refusal and that a cue shows for its pictures alone.
  `psmf-media-selftest` buffers, pauses, resumes and restarts its synthetic movie and compares guest memory
  with and without captions. The GPU coherence tests check the cue on a texture and a target.
  `ace-ui-selftest` lays the chip out at every window size and checks that no pixel outside it changes.

### 10.29. Smooth Lines (`lines=smooth`)

The renderer draws a line as the PSP's own pixels, so above 1x a sloped line is a stair of squares
([#5871](https://github.com/Jstar269/nakagawa-recomp/issues/5871)). With `lines=smooth`, an Ace part, a sloped line is
one strip instead (`line_strip` in `src/rt/gpu_sdl3vk/ge_gpu.c`). Section 11.3.14 is what the guest can observe.

- **Shape.** Two triangles around the segment between the line's two ends (on the PSP's 1/16 grid), square across both
  ends and one PSP pixel wide measured across the line. The PSP's own line is one pixel wide along x or y, which at
  45 degrees is 0.71 across, so a slanted strip covers up to 1.41 times the PSP's area.
- **Values.** Colour, depth, fog and the texture coordinate run from end to end along the strip, with the perspective
  division a triangle has, and are constant across it. The texel is the nearest one, as before: a line that is filtered
  linearly is still `ge.c`'s.
- **Every pixel once.** A segment that starts where the one before it ended, in the same GE state, is joined to it. The
  two share the corner's mitre, or, past a right angle, its inner point, with a triangle on the outer side; a chain that
  returns to its first point is joined there too. So a blended chain draws no device pixel twice. Two exceptions
  overlap: a corner that turns back so sharply that a segment is shorter than the corner's reach (0.5 tan(turn / 2)
  pixels), and a chain whose vertices the renderer had to submit half-way. A closed chain longer than one submission
  is the second kind.
- **Horizontal and vertical lines** of a pixel or more keep their squares, so they stay sharp and in place, and a strip
  that meets one leaves out what its squares cover. Where a horizontal line meets a vertical one, both are the PSP's
  pixels, and its own rule can draw the corner's twice. A shorter step inside a curve is part of the curve's strip.
- **Lines that keep the PSP's pixels.** By state, a line drawn for something other than its picture: a clear-mode line
  and an antialiased one, one that writes no colour or only some channels (a depth-only line), a blend
  that keeps the destination, a stencil or colour test, a texture in VRAM (a copy of drawn pixels), and a texture with
  one linear and one nearest filter. By the line: one that draws at most one pixel and has nothing that goes on from it
  (a plotted pixel), one with an end more than 4096 pixels off, and one whose depth leaves 16 bits.
- **At 1x**, in Authentic and in Enhanced, no line changes. At 1x the run reports the part unavailable ("the render
  scale is 1x"). A change of the render scale in the pause menu (section 10.25) turns the part on above 1x, and off at 1x
  ("the render scale was changed to 1x"); the pause menu's list of parts and the report follow. Supersampling at a
  render scale of 1 (section 10.21) keeps the squares too.
- **Cost.** 10,000 lines on lavapipe at scale 4, lines and device readback together, with the part off and on: opaque
  separate lines 132 and 46 ms, opaque chains 84 and 52 ms, blended 5650 lines on the interlock path 183 and 102 ms
  (chains 120 and 104 ms). On the snapshot path blended chains take 927 and 749 ms, and blended separate lines 449 and
  542 ms: a strip touches more PSP pixels than the squares, so more lines wait for the one before them. No GPU has been
  measured.
- **Tests.** `gpu-coherence-selftest`'s `smooth-lines` checks 96 directions against the exact rectangle at every device
  pixel, chains (eight of them random) by counting draws per pixel, the values along a line, and that each state above
  draws the same bytes as without the part. It repeats them after changes of the render scale in the same run, and
  checks what the run then says of the part. `ace-selftest` and `test_play_mode_lines_settings` check the key and the settings.

### 10.30. Light for Every Pixel (`light=pixel`)

A PSP works its light out at the three corners of a triangle and blends the colours in between, so a bright spot in the
middle of a large triangle is missing and a round shape shows its flat parts
([#6401](https://github.com/Jstar269/nakagawa-recomp/issues/6401)). With `light=pixel`, an Enhanced part, the same
formula with the game's own lamps runs for every pixel. It needs no ray tracing, so it is for every graphics card,
phone and handheld that runs the Vulkan renderer. Section 11.3.17 is what the guest can observe.

**How light reaches the renderer.** Light for every pixel needs three things at each corner: a place, a normal and a
lamp that reaches it. A game draws in one of these ways:

| The game's triangles | What reaches `src/rt/ge.c` | With `light=pixel` |
| --- | --- | --- |
| Lighting on, with normals and a lamp | Lamps, material colours, normals | Lit for every pixel |
| The same as a Bezier or spline patch | The GE makes the normals | Lit for every pixel |
| Light painted into the corners, lighting off | Finished colours | No change |
| Light painted into the texture | Finished pictures | No change |
| Lighting on, but only ambient light, or only black lamps | One light for the whole surface | No change |
| Lighting on, no normals in the vertices | No direction to light | No change |
| 2D pictures and text (through mode, sprites) | Finished colours | No change |

Many games paint the light of their scenery into the corners or the textures and use no lamp there. **Those surfaces
stay exactly as they are.** No lamp can be recovered from a painted colour, and this part does not guess one. In some
games it lights only the characters, and in a game without lamps it does nothing. Each run says which: its last
`ACE_MODE: light pixel (...)` line counts the triangles it lit, and 0 means that the game gave it nothing.

- **What is calculated.** `ge.c` still moves and lights every corner on the processor. It also hands the renderer each
  corner's place and normal in the world, its colour before the light, and which lamps it faces (`GeLightVtx`), and, for
  the draw, the lamps and materials as its own light uses them (`GePixelLight`). `pixel_light` in
  `src/rt/gpu_sdl3vk/shaders/psp.frag` is `light_vertex` of `ge.c` again: emissive and ambient light, directional, point
  and spot lamps with their attenuation and cut-off, diffuse and powered diffuse light, the highlight, and the material
  colours the corners may replace. The place and the normal run across the triangle in perspective, and the normal gets
  its length of 1 back at each pixel. The corner's colour before the light runs straight across the screen, as a PSP
  blends colours.
- **Equal at the corners.** At a corner the place, the normal and the colour are the corner's own, so the formula gives
  the PSP's number there. Without full 32-bit colour the result is rounded to whole steps, as the PSP stores it.
  Graphics arithmetic is not the processor's bit for bit, so a corner can be one step of 255 off. The alpha stays the
  corners'.
- **Soft highlights.** A PSP gives a surface that faces a lamp the whole highlight and one that does not none of it. For
  every pixel that would cut a highlight off along a hard line. So where the light only grazes the surface
  (`abs(N·L) < 1/8`) the highlight fades, through the blend of what the three corners got, and each corner keeps its own. The edge of
  a spot lamp's cone stays as sharp as the game set it.
- **What keeps the corners' light:** through mode, sprites, lines, points, clears, flat shading, a draw without normals
  or without a lamp that reaches it, and a flat surface under directional lamps, where both ways
  agree. Also a draw with a color test, which picks pixels by colour and could lose others; a triangle with a corner
  behind the eye; a strip that goes on after its lamps changed; a draw that the software renderer makes; and every draw
  while smooth motion makes in-between pictures, which are drawn from the corners' colours.
- **Textures and fog.** Only the lit colour changes. The texture function, the separate highlight (LIGHTMODE 1), fog, the
  alpha test and blending come after it and are what they were.
- **Cost.** With the part off: none on the graphics card, where the shaders and the vertices are the same bytes. Each
  corner that `ge.c` holds is 32 bytes larger: 80,000 lit triangles took `ge.c` alone 14.3 ms instead of 13.8 on one
  cloud processor, and unlit ones the same time as before. With it on: 40 more bytes for each corner drawn, one 480-byte
  record for each set of lamps in a batch, about 50 MB of buffers, and the formula once for each pixel of a lit
  triangle, for each lamp. A draw that reads the colours below it takes the snapshot path, also where the interlock path
  is on. `SR_GPU_TNL=1` hands lit draws back to the processor. On an RTX 3080 at 4x, 24 untextured layers over the
  whole screen took 3.1 ms instead of 1.0 with one point lamp and its highlight, and 4.4 ms with four lamps. No weaker
  card, phone or handheld has been measured.
- **Ray traced light.** The two never run together. `light` is one key with one value: traced light
  ([#1330](https://github.com/Jstar269/nakagawa-recomp/issues/1330)) is to be another value of it, which a build that
  does not know it refuses, and not a second switch. A draw whose light is traced takes its lamps from the scene record,
  which holds the same registers, and must not get `GePixelLight` as well. A device that cannot trace uses
  `light=pixel`. Contact shadows ([#6388](https://github.com/Jstar269/nakagawa-recomp/issues/6388)) work from the
  finished picture's depth, which this part doesn't change, so the two can run together. Relief
  ([#6389](https://github.com/Jstar269/nakagawa-recomp/issues/6389)) would change the normal that `pixel_light` uses.
- **Tests.** `gpu-coherence-selftest`'s `pixel-light` draws a mesh of large triangles under each kind of lamp and
  compares it with `ge.c`'s own light on the same mesh cut 96 by 96. It checks the bright spot under a near lamp, the
  corners against the PSP's numbers, the edge of a highlight and of a cone, and that each draw in the list above gives
  the same bytes as without the part. With `light=off` nothing is made, and `ge-scene-selftest` compares the corners
  that `ge.c` hands over byte for byte. `ace-selftest`, `test_play_mode_lines_settings` and `test_graphics_presets`
  check the key and the settings; `tools.test_shader_embed` checks that the shaders a run without the part uses are the
  same bytes as before.
- **Not done.** No game has been run with it, and no picture of a real game compared. Ultra leaves it off until the runs
  of section 11.2, item 4, exist.

## 11. Guest-Visible Items

Sections 10.3, 10.6, 10.8, 10.11 and 10.22 describe host-only features: what the guest reads, in its registers, memory and timing, is the
same with them on or off. The owner's decision of 2026-11-04 (#2055) is that Enhanced does not have to stay fully
Authentic: a change that improves a game without making anything worse is allowed, even when the guest can observe
it. This section is the class for those changes. It adds to the classes above and removes none of them.

"Enhanced" here is the library-wide tier and "Ace" the per-title tier of #2055. In builds before that rename the
library-wide tier is the Ace Mode of section 10, and the identifiers keep `ace`. Enhanced applies to every game and
may offer switches to turn parts off; Ace is Enhanced plus extras for one title, overrides the library's Enhanced
choice when selected, and may also offer switches.

### 11.1. What Makes an Item Guest-Visible

An item is guest-visible when, with it on, any of the following differs from the same run with it off:

- the bytes of guest VRAM or any other guest memory the item writes;
- what a readback returns: a GE or display readback, a save picture, a screenshot the title takes of its own screen;
- timing the guest can measure: when a VBLANK, a DMA, a GE list or a media clock completes relative to the guest;
- the speed of I/O the guest performs: disc, Memory Stick or savedata reads and writes.

The item's contract entry (section 11.2) names each of these that applies. An item that changes none of them is
host-only and follows sections 10.2 to 10.6, 10.8 and 10.11, not this section. One existing feature already sits on this line:
texture filtering changes the frame that every present commits to guest VRAM, so a game that copies its screen keeps
the filtered picture (the "Pixels" bullet of section 10.3). It keeps that entry, and is not held to items 2 to 5 of
section 11.2 retroactively; a change to it is. A new item is not admitted by analogy with it. Render scale, below,
is the other existing feature on this line, with its own rule for changes.

A render scale above 1x (the player's Resolution row, used in Enhanced and Ace only) sits on the same line.
Its off switch is 1x, where the picture and every readback are the PSP's values. A change to how the renderer draws
above 1x is part of this render-scale item, not a new item or a new class, when it keeps 1x byte-identical and above
1x moves the picture toward the 1x picture. That is a claim about the picture, not about every pixel: the change's
pull request traces each device pixel that ends farther from its own 1x value and says why it does. Items 2 to 5 of
section 11.2 do not apply to such a change; its pull request still carries a test that fails without it and the
comparison runs that show it. A readback keeps the
top-left device pixel of each guest pixel, so the guest reads what the device drew there:

- Where the device image holds the PSP's own value, the readback returns it. That covers a target uploaded from
  guest memory, and a sprite sampled nearest at one texel per pixel in either direction, whatever its origin. Every
  device pixel of such a sprite shows the PSP's texel (`sprite-scaled` in `gpu-coherence-selftest`).
- Every other draw samples at each device pixel's own position. The readback returns the top-left device sample,
  which sits 0.5 - 0.5 / scale of a pixel before the PSP's pixel centre. At 4x that is 0.375 of a pixel: for a 1:1
  linear sprite or triangle the value moves by up to 0.375 of the step between neighbouring texels, and a minified
  nearest sprite can return a different texel. The exception is the left and top edge pixels of a clamped primitive
  (next bullet): there the top-left device sample lies in the clamped band, so the readback returns the PSP's value.
- Above 1x, a through-mode sprite can reach out to its snapped corner to close a gap with a triangle.
  The triangle must face away from the sprite and its edge must span the full side. This also works for a
  rectangle drawn as two triangles. Only consecutive triangles before or after the sprite in the same Vulkan
  batch qualify. Triangle vertices never move. The sprite keeps every 1x pixel. In the added strip, even a
  top-left sample in the next pixel can now show the sprite instead of the background. Where the sprite's 1x
  pixels reach past its corner, by up to half a pixel, the strip does too.
  Gaps across batches, partial matches, rebuilt glyphs and projected draws stay open. A strip too narrow
  to put a sprite at its far end in a different pixel also stays as drawn. An existing overlap can stay.
  At 2x a triangle ending at 10.5 and a sprite starting there both need sample 10.25 if the triangle
  keeps its edge and the sprite keeps its first readback sample. The software renderer draws at 1x.
  `sprite-scaled` counts hits in both orders at 1x, 2x, 3x, 4x and 8x and scales the ring vertices for 2.5x.
- At the edges of an axis-aligned through-mode primitive (a sprite, or a strip or quad drawn as screen-aligned
  rectangles, flipped or not), no device pixel samples outside the texture range the primitive's 1x pixel centres
  cover. Those centres follow the rasteriser's top-left rule. A device pixel in the outer part of an edge pixel shows
  that pixel's own sample, as the PSP does, instead of reaching past it (with repeat wrapping, into the texture's
  opposite edge), and is filtered with the primitive's own footprint. This change is part of the render-scale item
  above: 1x stays byte-identical, and above 1x it removes the edge bleed, moving the picture toward the 1x picture
  (`uv-edge-clamp` in `gpu-coherence-selftest`). A pixel that ends farther from its own 1x value comes from
  interpolation on the axis the clamp leaves free, or from content beneath the primitive; #2104 traces each one on
  its captures.
  What it does not do:
  - Rotated and sheared primitives, a strip half without both a horizontal and a vertical leg (a trapezoid), and
    transform-mode (3D) geometry are not clamped.
  - A sprite drawn from a rebuilt glyph tile (section 10.13) is not clamped: the tile holds only its own rectangle, so
    no neighbouring cell can reach an edge sample, and each device pixel samples its own rebuilt texel.
  - Where two clamped primitives meet with continuous texture coordinates, each keeps its edge pixel's sample over
    its outer band, so the seam shows the 1x step instead of a smooth upscaled blend across it.
  - A sprite that samples a render target at device resolution (a screen copy) is clamped the same way, so the copy's
    one-pixel border shows the guest-pixel sample instead of the upscaled detail.

Enhanced filters finer than a PSP above 1x, with no key of its own. A PSP, and Authentic at every render scale, blends two
texels in sixteenths of the distance between them; so does Enhanced at 1x. In Enhanced above 1x the card blends at the
pixel's own place, so a small texture shown very large is a smooth gradient and not 16 steps (`exact-modes` in
`gpu-coherence-selftest`; the renderer asks `psp_exact` in `ge_gpu.c`, and the host twin asks for its own scale). This is an
exception to the rule above: it moves the picture off the 1x picture's steps, by less than a sixteenth of the difference of
the two texels each way. The guest can read it: a readback returns the top-left device sample, which holds the
finer blend. Its off switches are 1x and Authentic. The color test compares the PSP's texel in either mode.
Textures whose mip levels share a sheet keep the PSP's sixteenths even above 1x and with Texture filtering on.

Enhanced does not cut a smooth vertex colour above 1x, with no key of its own. A PSP, and Authentic at every render scale, cuts it to
whole steps of 255; so does Enhanced at 1x. Above 1x Enhanced keeps the fraction, because a texture function that doubles the
colour would show every other step alone (`colour-modes` in `gpu-coherence-selftest`; `psp_exact` in `ge_gpu.c`). This is an
exception to the rule above: a channel can end up to two steps above the cut one, and a readback returns it. Its off
switches are 1x and Authentic.

Render targets keep the render scale when a later draw reads them as textures, when the read is one the renderer can
bind directly: the same pixel format as the target, not swizzled, mipmapping not active, the target's own buffer width
(or a buffer width of 0; for a target in main RAM only when the texture is as wide as that buffer) and a pixel-aligned
address. Then the draw samples the target's image at the render scale, on the PSP's sample lattice in guest texels:
linear filtering, in sixteenths of a guest texel (finer in Enhanced, as above), blends the device texels there, so an effect drawn into a smaller buffer and sampled back with linear filtering (a bloom or glow pass) keeps
its detail (`rtt-scale` in `gpu-coherence-selftest`). Nearest filtering takes each guest texel's centre, as the PSP
does, so it shows one device texel per guest texel. The texture's own width and height bound the read: each texel index
is clamped or wrapped at them, as the GE does, not at the target image's edge, so a texture inside a larger target never
shows the target's pixels beyond it (`rtt-edge`), and a texture at an offset inside a target scales the same way
(`rtt-scale-offset`).
Every other read of a render target, including a read in another format, a swizzled or mipmapped read, another buffer
width, a draw that samples rows below the target's 272 which no target of the same format and stride holds (`rtt-below-rows`; rows that one holds are copied from its image at the render scale) and a read through the 0x04200000 or 0x04600000 view of VRAM (`rtt-vram-view`; that the GE's texel fetch reorders
through a view as a CPU access does is inferred, not measured), decodes the target from guest memory at 1x. That is the
GE's own picture of it, so such an effect shows 1x detail at any render scale; it never shows a picture the PSP would
not draw. Where such a read takes texels of the pixels the draw itself writes, the software renderer draws it, at 1x
(`rtt-own-format`). A CPU read of a target a draw sampled returns its top-left device samples in its own format (the
readback rule above, `rtt-scale`). A render-target read is found by address: depth read as a texture decodes from guest memory at 1x
when its address lies outside every colour target's span. When it lies inside a colour target's span too, the read takes
whichever was written last: depth written after the target's image last changed makes it a depth read, decoded from
guest memory at 1x after the depth is committed there (`rtt-depth-alias`); otherwise the colour target's rules apply.
The cases, the depth rule and the debug switch are in `src/rt/gpu_sdl3vk/README.md` (#2052).

At 1x the readback is the PSP's value.

The render-target reads that decode at 1x (#2279; the README lists each with its reason) fall into two groups:

- no scaled form exists, because the texture's texels are not the target's pixels: 8888 read as 16-bit or CLUT16,
  16-bit as 8888 or CLUT32, CLUT4, CLUT8, DXT, an address off the target's pixel boundaries, and depth read in a
  format whose texel is not one depth value. The 1x decode is the read, swizzled, mipmapped or at another width too;
- a scaled form could exist but is not implemented, so these read at 1x and #2279 stays open for them, each in a
  format whose texel is one of the buffer's values: a 16-bit target read as another 16-bit format, CLUT16 and CLUT32
  at the target's pixel size (but for an 8888 target read as CLUT32 through an 8888 palette with nearest
  filtering, which binds the target's image and looks the palette up in the shader: `rtt-palette`, #3230), a
  swizzled read, a read with another non-zero buffer width, a read through the
  0x04200000 or 0x04600000 view, a mipmapped read, and a depth read in a 16-bit format (outside every colour target,
  or inside one whose depth was written last).

`rtt-1x-reads` in `gpu-coherence-selftest` runs twelve such reads at 1x, 2x and 4x (the README lists them): none
binds a target's image, each depth read commits the GPU's depth first, and the reading target's guest VRAM equals
the software renderer's.

### 11.2. What an Item Must Have

1. **Authentic stays byte-identical.** With the library choice or the title's choice at Authentic, a build behaves
   as section 10.2 describes: the item sits behind the one switch that stays false, the generated code, the package
   key, the guest's memory, its instruction trace and its timing are what they are without the item. The test that
   pins the item also runs with Authentic and compares against the item-less result byte for byte.
2. **Its own key and off switch.** The item has a key on the launch line (section 10.1), a library setting and a
   per-title setting, and each can turn the item off alone, without turning off the rest of Enhanced or Ace. A
   missing or unknown value reads as off, never as more permissive. A launch line that carries a key this build does
   not know is refused, as section 10.1 says.
3. **A contract entry that says what the guest can observe.** Each item is listed in this document, in its own
   subsection, with: its key; what it changes; for each of VRAM bytes, readbacks, timing and I/O speed, either
   "unchanged" or exactly what differs and by how much; the tier it belongs to (Enhanced for every game, or Ace for
   one title); and its default. An Ace-tier item is on only for a title whose Ace is selected, and Ace keeps every
   Enhanced off switch. An item without an entry is not admitted.
4. **"Nothing worse" is shown before it is on by default.** Until the evidence below exists, the item is off by
   default and a player may turn it on. To be on by default in Enhanced or Ace it needs all of:
   - a test that pins the new behaviour, in this repository, that fails without the item and passes with it;
   - private route or picture-gate runs (`tools/picture_gate.py` or the title's private route) on *Hot Shots Tennis*
     and on *LittleBigPlanet*, each compared with the same build and route with the item off, with no new failure;
   - for an item that applies to every game, a library sweep (`tools/library_sweep.py`) with the item on against the
     same sweep with it off, with no title that passed turning into a failure.

   The comparison runs are non-authentic evidence (section 3): they show the item made nothing worse and are not
   cited for PSP conformance. The pull request lists each run with its result and says which could not be run.
5. **A title where it breaks gets a per-title off switch in its package.** The switch is data in that title's own
   package (section 5), which the generic code reads as "this item is off here". Generic files
   contain no title ID, no address and no branch for it. When a regression is found for a title, the item stays
   admitted and the title's switch goes in with the fix; the item is not made title-aware.
6. **The evidence tools keep their answers.** An Enhanced or Ace run is stamped, labelled and refused as section 10.4
   says: `ACE_MODE: on (...)` carries the item's key and value, the flight recorder bundle lists it in
   `runtime.enhancements`, `tools/flight_diff.py` and `tools/boot_gate.py` refuse the run and the acceptance
   checkpoint refuses it. A guest-visible item never relaxes one of those checks, and none is changed to let an item
   through.

### 11.3. Where Items Are Listed

No guest-visible item is admitted by this section alone. Each lands in its own pull request with its entry added here
(`11.3.<n>`), following the order of section 11.2. This section is the template that entry is checked against.
The owner may admit an item that is off by default while its entry still lacks something section 11.2 asks for: the
entry then names the decision in its status and lists each missing thing as evidence owed, and the item stays off by
default until item 4 is met.

#### 11.3.1. Band-Limited SAS Resampling (`sas=sinc`)

- **Key.** `sas=off` or `sas=sinc` on the launch line (section 10.1), a required key (#2054). A line without it, or
  with any other value, is refused, and the run is Authentic.
- **Tier and default.** Enhanced: it applies to every game, in Enhanced and Ace runs alike (section 10.5). The
  default is off. It is the part "Clean pitched sound" (`"sas"`, `sinc` or `off`) on the library's Settings >
  Enhanced page and on each game's own page (section 10.9), so the library and each title can turn it on or off
  alone (section 11.2, item 2), and the launch line carries `sas=sinc` or `sas=off`. It stays off by default until
  the "nothing worse" runs below exist.
- **The authentic path.** Without the item each output sample is on the straight line between two decoded samples, at
  the voice's position and rounded up, as measured on a PSP (sas-voice,
  [#5653](https://github.com/Jstar269/nakagawa-recomp/issues/5653)). A 12-bit fraction advances by the pitch
  (0x1000 is one source sample per output sample). Above 0x1000 the voice skips samples with no low-pass filter, so
  it aliases. Below 0x1000 it draws the line out, so weaker images of its source band remain. Until #5653 the mixer held each sample.
- **What changes.** A VAG voice's output samples are a Kaiser-windowed sinc (24 zero crossings, beta 7) evaluated at
  the voice's exact position, with a DC gain of exactly 1. Above a pitch of 0x1000 the cutoff drops by the pitch
  ratio, so the source is low-passed below the output's Nyquist frequency before it is decimated. The code is in
  `src/rt/hle_audio.c`, next to the authentic mixer, and `src/rt/sas_resample.h`. PCM and noise voices are mixed as
  they are without the item: a PCM voice follows a pitch up to 0x1000, and a noise voice ignores the pitch. The
  fade of a voice that is paused or keyed on again is the authentic one.
- **Guest memory.** VRAM bytes are unchanged. The sample values the SAS core writes into the guest's output buffer
  change: by the measurements below, the energy aliased above the output's Nyquist frequency falls by 23 to 30 dB,
  and the images above the source's Nyquist frequency by 64 to 73 dB. A title that reads that buffer back (a level
  meter, its own effect chain) sees those values. Every other guest-readable SAS result is unchanged: the voice's
  decode position, fraction, envelope, end of sample, end flags and the grain run the authentic statements in the
  authentic order.
- **Readbacks.** Unchanged. The item touches no GE or display readback, save picture or screenshot.
- **Timing.** Unchanged. The grain, the SAS calls' return values, the end flags and the envelope heights are the
  authentic ones in every grain, and data that ends mid-grain ends on the same sample. The filter costs host time
  inside the SAS call, like any host cost.
- **I/O speed.** Unchanged. The item performs no disc, Memory Stick or savedata access.
- **Reading ahead.** Samples ahead of the position come from a copy of the voice that decodes ahead of it, reading
  the guest's VAG data in memory. The voice itself never decodes ahead. The copy decodes at most one sample past the
  farthest sample the filter can read (one spare). Past the last block the authentic decoder has read by the end of
  the same grain, it decodes at most 1 VAG block (16 bytes) at a pitch of 0x1000 or below, rising to 4 blocks
  (64 bytes) at 0x4000. A title that streams VAG data into its buffer just in time may not have written those blocks
  yet. The copy then mixes the stale bytes into the output samples at the end of the grain whose filter window
  reaches them. Only the mixed values are affected. The copy is discarded, so voice state never changes.
- **Authentic stays byte-identical (section 11.2, item 1).** `hle-thread-selftest` plays a two-voice authentic run
  (a loop, a key-off, an end of data) that must match a checksum. The one taken before #2054 held until the authentic mixer
  itself changed to play a PSP's in-between samples and key-on delay (#5653). A run switched on and then off gives it again, and a
  mutant that only rounds the authentic mix differently is caught by that checksum alone.
- **"Nothing worse" (section 11.2, item 4).** `hle-thread-selftest` plays synthetic VAG data through the guest
  calls, off and on, and fails without the item.
  - **Upward pitches.** A sweep lying wholly above the output's Nyquist frequency once pitched, so all of its
    output is alias. Against a mixer that holds each sample, as the authentic one did until #5653, the alias energy
    falls by 25.5 dB at pitch 0x1800 (floor 22), by 28.1 dB at 0x2A00 (floor 25) and by 29.8 dB at 0x4000 (floor 26).
    Against the authentic mixer as it is now it falls by 22.9, 25.1 and 29.9 dB.
  - **Downward pitches.** An in-band sweep, measuring the share of energy above the source's Nyquist frequency at
    that pitch, where only images land. It falls by 78.4 dB at 0x0B00 (floor 75) and 80.7 dB at 0x0800
    (floor 77) against held samples, and by 64.3 and 72.5 dB against the authentic mixer.
  - **Negative control.** A model of the authentic stepping replays the same stream. It matches the mixer within
    0.5 dB. On that model, linear interpolation and a 4-tap cubic reach at most 2.9 dB upward and 20.9 dB downward,
    so they fail every floor.
  - **Other cells.** A looped voice mixes the same samples as its data unrolled. A constant signal comes out
    unchanged at three pitches. Two voices mix to the sum of each alone. A key-on mid-play restarts the voice like a
    fresh one.
  - **The read bound.** A selftest-only counter checks the lookahead's read count against its bound. Stale data
    just past that bound changes nothing, and data inside it reaches only the mixed values.
  - **Mutants.** Each was built from a scratch copy, run, and failed for its intended reason: linear interpolation
    or a 4-tap cubic in place of the sinc (the floors and the model match), a key-on that keeps the filter history
    (the key-on cell), history not kept across grains (the constant-signal cells and the image floors), the
    rounding change above (the checksum), and a lookahead one block longer (the read-bound counter).
  - **Not run.** No private route or picture-gate run on *Hot Shots Tennis* or *LittleBigPlanet* and no library
    sweep, with the item on against off. Until they exist the item stays off by default.
- **Per-title off switch (section 11.2, item 5).** None. No title is known to regress with the item on.
- **Evidence tools (section 11.2, item 6).** `ACE_MODE: on (...)` and the flight recorder's `runtime.enhancements`
  carry `sas=` with the rest of the launch line, and section 10.4's refusals apply to the run unchanged.

#### 11.3.2. The 60 FPS logic transforms `count_x2_even` and `gate_30hz_hold`

Every section 9 transform rewrites guest code, so what the guest computes differs with it on. These two are the
first section 9 transforms admitted under this section; a later section 9 transform is admitted the same way, with
its own entry.

- **Key.** The title's "60 FPS game logic" of section 9.1, item 2, for a title that does not resolve to Authentic:
  Ace selected for it without `"logic_60": "off"` in its `"title_play"` entry (section 10.9), or
  `--experimental-60hz` for the session when its package is usable, which launches the title's enhanced package
  with `SR_EXPERIMENTAL_60HZ=1`. A transform acts only at the sites the title's package names with it, so each
  title's package is that title's switch for each transform.
- **Off switch.** The same setting, per title: turning a title's 60 FPS game logic off keeps Ace selected and
  writes `"logic_60": "off"`, and the title launches with `SR_EXPERIMENTAL_60HZ=0`; the session flag still runs it for that session. Authentic turns it off on both
  paths. Any value other than `1` runs every stock statement. This switch is
  coarser than section 11.2, item 2 asks: it turns off every section 9 transform of the title's package together,
  not these two alone, and there is no launch-line key or library setting for them alone. A package leaves either
  transform out for its title by not naming it (the site keeps its stock instruction, or names `count_x2` or
  `gate_30hz` instead); that is the per-title data of section 11.2, item 5.
- **What it changes.** `count_x2_even` doubles a `slti`/`sltiu` bound on a counter of logic updates and reads false
  on a non-negative odd count, so the window's events happen at the stock instants. `gate_30hz_hold` skips a call to
  an ease helper on odd logic updates and gives `f0` the value of `f12`, so each 30 Hz value shows for two updates.
- **What the guest can observe.**
  - Guest registers and memory: at a `count_x2_even` site, the compare's `rt` is 0 on an odd count below twice the
    bound, where `count_x2` would give 1. At a skipped `gate_30hz_hold` call, `f0` is the held value and the
    callee's other result registers keep their earlier values; no memory differs, because the resolver refuses a
    callee that writes memory. Everything the logic computes from these values, and so what it draws, follows them,
    as for every site of a 60 Hz package.
  - VRAM bytes: no transform writes VRAM; the frames drawn follow the logic, as above.
  - Readbacks: unchanged; neither transform reads or writes a GE or display readback.
  - Timing the guest can measure: no VBLANK, DMA, GE list or media clock changes. An odd update does less work, by
    the skipped call.
  - I/O speed: unchanged.
- **Tier and default.** Ace: on only for a title whose package names the sites and whose 60 FPS game logic is
  selected. Off by default, as 60 FPS game logic is.
- **Authentic stays byte-identical.** Without `--enhancement-package`, codegen output and the cache key's codegen
  options are those of a build without this feature (section 9.1, item 1). With the package built in and the toggle
  off, every site runs its stock statement. `test_count_x2_even_and_gate_30hz_hold_match_30hz_when_run` in
  `tools/test_enhancement_package.py` builds a fixture with the package and without it, checks that each site's
  toggle-off statement is the Authentic statement byte for byte, runs the same harness on both builds, and checks
  that the toggle-off output equals the Authentic output byte for byte.
- **Sampled checking.** With `SR_EXPERIMENTAL_60HZ=1`, the in-play verifier
  ([sampled in-play checking](DEBUGGING.md#sampled-in-play-checking)) compares the enhanced code with the stock
  reference interpreter, so a sampled call whose body holds any enhancement site, these two included, reports a
  mismatch there; there is no enhancement skip class. Run it with the toggle off, or read such a mismatch as
  expected. A skipped `gate_30hz` or `gate_30hz_hold` call never reaches its return boundary, so it starts no check.
- **"Nothing worse".** The transforms replace `count_x2` and `gate_30hz` where those were wrong, and their tests pin
  that: an event window keeps its stock count and instants, and a held ease keeps its 30 Hz values. The private
  comparison runs of section 11.2, item 4 are recorded in the pull request that turns a title's 60 FPS game logic
  on by default, not here; until they exist it stays off by default, as it is today.

##### 11.3.2.1. The 60 FPS logic transform `gate_30hz_alt`

The third section 9 transform admitted under this section, by its own entry as section 11.3.2 asks.

- **Key and off switch.** Those of section 11.3.2: the title's "60 FPS game logic" setting, which launches the
  enhanced package with `SR_EXPERIMENTAL_60HZ=1`, and per title the same setting off, which runs every stock statement.
  A package leaves the transform out for its title by not naming it.
- **What it changes.** At a `gate_30hz_alt` site the gated call keeps its stock instants, and on the updates it skips,
  the functions its `alternates` name are called in its place, in list order, each with `$a0` as it was at the site and
  `$ra` set to the site + 8. The site keeps its own phase (section 9.5), so the gated function runs first whenever the
  site is reached again. With `follows_gate` (#5612) it makes the stock call on the updates a `gate_30hz` runs on, and
  still first whenever it is reached again, so gates inside the gated function run with it.
  `test_follows_gate_runs_the_gates_inside_the_gated_function` pins this with the option of the shipped
  *Hot Shots Tennis* site.
- **What the guest can observe.**
  - Guest registers and memory: on an alternate update the gated function's work outside its alternates does not
    happen, and the alternates' does, twice as often as stock. After the site, `$v0`, `$v1`, `f0`-`f3`, HI and LO hold
    what the last alternate left; the resolver refuses a site whose caller reads them (section 9.2). Each alternate's
    other argument registers hold what the caller left there; the resolver refuses an alternate that reads them, three
    calls deep.
  - VRAM bytes: no transform writes VRAM; the frames drawn follow the logic.
  - Readbacks: unchanged.
  - Timing the guest can measure: no VBLANK, DMA, GE list or media clock changes. An alternate update does the
    alternates' work in place of the gated function's.
  - I/O speed: unchanged.
- **Tier and default.** Ace, off by default, as section 11.3.2.
- **Authentic stays byte-identical.** As section 11.3.2: without `--enhancement-package` codegen output is unchanged,
  and with the package built in and the toggle off the site runs its stock call.
  `test_gate_30hz_alt_runs_its_alternates_on_the_skipped_updates` in `tools/test_enhancement_package.py` builds a
  fixture with the package and without it, checks the toggle-off statement against the Authentic one byte for byte,
  runs both builds, and checks the toggle-on run's calls update by update against the site's phase.
- **Sampled checking.** A sampled alternate call is checked as a call of the alternate from the site, with the
  alternate as its target, never the target the site's own `jal` names. A skipped stock call starts no check.
- **"Nothing worse".** Not shown here: the private comparison runs of section 11.2, item 4 come with the pull request
  that turns a title's 60 FPS game logic on by default.

##### 11.3.2.2. The 60 FPS logic transform `gate_30hz_store`

The fourth section 9 transform admitted under this section, by its own entry as section 11.3.2 asks.

- **Key and off switch.** Those of section 11.3.2: the title's "60 FPS game logic" setting, which launches the
  enhanced package with `SR_EXPERIMENTAL_60HZ=1`, and per title the same setting off, which runs every stock statement.
  A package leaves the transform out for its title by not naming it.
- **What it changes.** A `gate_30hz_store` site runs its store (`sb`, `sh`, `sw` or `swc1`, never through `$sp`) on
  even logic updates only (section 9.5). On an odd update the store does not happen, so the field keeps the value
  it held unless another writer stores to it. The rest of the update runs as stock. The promises below rest on the
  site's evidence that the store writes a logic field in main RAM or the scratchpad (section 9.2): the resolver
  cannot see the store's address.
- **What the guest can observe.**
  - Guest registers and memory: on an odd update the stored field holds its earlier value; the register that would
    have been stored keeps the value the stock code computed. Everything the logic computes from the field, and so
    what it draws, follows the held value, as for every site of a 60 Hz package. Under `--lle-cpu`, a store that
    would fault (a misaligned address) does not fault on an odd update, because the whole statement is skipped, as
    for the `add`/`sub` forms of `gate_30hz`.
  - VRAM bytes: the store writes a logic field, never VRAM; the frames drawn follow the logic.
  - Readbacks: unchanged.
  - Timing the guest can measure: no VBLANK, DMA, GE list or media clock changes. An odd update does one store less.
  - I/O speed: unchanged.
- **Tier and default.** Ace, off by default, as section 11.3.2.
- **Authentic stays byte-identical.** As section 11.3.2: without `--enhancement-package` codegen output is unchanged,
  and with the package built in and the toggle off the site runs its stock store.
  `test_gate_30hz_store_holds_each_30hz_value_for_two_updates` in `tools/test_enhancement_package.py` builds a
  fixture with the package and without it, checks the toggle-off statement against the Authentic one byte for byte,
  runs both builds, and checks that the toggle-off run prints what the Authentic run prints and that the toggle-on
  run holds each 30 Hz value for two updates.
- **Sampled checking.** As section 11.3.2: a sampled call whose body holds the site reports a mismatch there while
  the toggle is on; run the verifier with the toggle off, or read such a mismatch as expected.
- **"Nothing worse".** Not shown here: the private comparison runs of section 11.2, item 4 come with the pull request
  that turns a title's 60 FPS game logic on by default.

##### 11.3.2.3. The 60 FPS logic transform `gate_30hz_phase`

Admitted under this section by its own entry, as section 11.3.2 asks.

- **Key and off switch.** Those of section 11.3.2: the title's "60 FPS game logic" setting, which launches the
  enhanced package with `SR_EXPERIMENTAL_60HZ=1`, and per title the same setting off, which runs every stock statement.
  A package leaves the transform out for its title by not naming it.
- **What it changes.** At a `gate_30hz_phase` site the stock instruction keeps the stock instants of one state. After
  an odd number of that state's updates a call is skipped, a compare reads as its `odd_phase_condition`, and a loaded
  value reads `+0.0` (section 9.2).
- **What it reads.** One float of guest memory, at the declared offset from the declared register, each time the site
  runs: through the guest accessors, as a load at the site would read it. No transform before this one reads guest
  memory at a declared register and offset to decide what a 60 Hz site does; `clip_x_widen` (section 11.3.6) does so
  for another class of package. The argument for allowing it is that the read replaces a counter the runtime would
  otherwise keep beside the guest (the update count of section 9.5) with the title's own record of the same thing,
  which is right where the count is wrong: after a state entered on an odd update, and across a pause that stops the
  state and not the count. The resolver proves the register holds one known value at the site. The phase is not
  estimated from the float: the float is matched exactly against the values the state's own float32 sum takes, so
  it is right for as long as the state lasts, and a float that is not one of those values is not guessed at: the
  site runs stock and reports. What the field means is the author's evidence, as for every site.
- **What the guest can observe.**
  - Guest registers and memory: no memory is written. After an odd number of updates a skipped call's work does not
    happen, and `$v0`, `$v1`, `f0`-`f3`, HI and LO keep their earlier values (the resolver refuses a site whose
    caller reads them); after a gated compare the FPU condition flag (`fpcond` and bit 23 of FCR31) holds
    `odd_phase_condition` and not the compare's result, for every later reader of the flag; after a gated `lwc1` or
    `lv.s` the loaded FPU or VFPU register holds `+0.0` and not the stored value, for every later reader of the
    register, while the memory it was loaded from is unchanged. The resolver refuses a gated load of the state's
    own time and one whose register the title stores right after it (section 9.2); what else the title does with
    the register is the site's evidence.
  - A fault stock does not have: the read is a guest access at an instruction that may have none (a `jal`, a
    compare). With a bad pointer in the declared register it faults there; under `--lle-cpu` that is an address
    error at that instruction, raised for a `jal` after its delay slot has run.
  - VRAM bytes: no transform writes VRAM; the frames drawn follow the logic.
  - Readbacks: unchanged.
  - Timing the guest can measure: no VBLANK, DMA, GE list or media clock changes. A skipped call is less work.
  - I/O speed: unchanged.
- **Lines a 60 Hz run is checked for.** `ENHANCEMENT_PHASE_KEPT: site <id> at 0x<pc> read the time <t>, which its
  state does not reach by adding <step> from zero; it runs its stock instruction`, once per site. It means a state's
  time left its sum (or reached the value where the sum stops advancing), and that the site's phases for that state
  are not to be trusted until the state is entered again. A tool that accepts a 60 Hz run checks for it.
- **Tier and default.** Ace, off by default, as section 11.3.2.
- **Authentic stays byte-identical.** As section 11.3.2: without `--enhancement-package` codegen output is unchanged,
  a package without such a site carries none of its run-time code, and with the package built in and the toggle off
  the site runs its stock statement, with no read (the `else` form of every rewritten statement).
  `test_generated_statements_match_the_rules_when_run` in `tools/test_enhancement_package.py` builds a fixture with
  the package and without it, runs both, and checks that the toggle-off output equals the Authentic output byte for
  byte, and the toggle-on run time by time against the rule, for both flag values, under `--lle-cpu`, and with
  sites held by `requires`. It also runs the generated lookup against the state's float32 sum for two million
  updates (nine hours of state time); `test_phase_follows_the_states_float32_time_for_hours` checks the rows
  themselves for five step values.
- **Sampled checking.** As section 11.3.2: a sampled call whose body holds the site reports a mismatch there with the
  toggle on. A skipped call starts no check.
- **"Nothing worse".** Not shown here: the private comparison runs of section 11.2, item 4 come with the pull request
  that turns a title's 60 FPS game logic on by default.

##### 11.3.2.4. The 60 FPS logic transform `velocity_source_x_kappa`

Admitted under this section by its own entry.

- **Key and off switch.** Those of section 11.3.2. A package leaves the transform out for its title by not naming it.
- **What it changes.** The value a site loads or stores, a source of velocity change, is multiplied by
  $\kappa = 2\mu / (1 + \mu)$, $\mu = \sqrt{1 - cL}$, where $c$ and $L$ are stock values of the title read from its
  executable's read-only data (section 9.2). For a lightly damped body $\kappa$ is just below 1.
- **What the guest can observe.**
  - Guest registers and memory: after an `lwc1`, `lv.s` or `lv.q` site the loaded FPU register, VFPU register or
    four VFPU lanes hold the stock value times $\kappa$; the memory they were loaded from is unchanged, so every
    other reader of it sees the stock value. A `swc1` site stores the scaled value and leaves its register alone, so
    every later reader of the stored field sees the scaled value. Everything computed from these follows. The
    multiply is the host's (section 9.2, "Host arithmetic").
  - VRAM bytes: no transform writes VRAM; the frames drawn follow the logic.
  - Readbacks: unchanged.
  - Timing the guest can measure: no VBLANK, DMA, GE list or media clock changes. What the logic does when differs
    in one way a player can meet (section 9.2, "Landing is not moved to the stock update"): with the arc at stock's
    positions on every second update, the character can be grounded one 60 Hz update (1/60 s) before stock would
    have grounded it. The next jump input can then be accepted one update sooner, the landing point shifts by up to
    the horizontal speed times 1/60 s, and a chain of jumps on a held button runs up to 1/60 s shorter per landing.
  - I/O speed: unchanged.
- **Tier and default.** Ace, off by default, as section 11.3.2.
- **Authentic stays byte-identical.** As section 11.3.2: every rewritten statement keeps its stock statement as its
  `else` form, and `test_emitted_forms` in `tools/test_enhancement_package.py` checks that for each site of the
  fixture and that a build without the package holds none of the rewrite.
  `test_kappa_scale_is_one_rounding_in_every_form` compiles the emitted scale of each form, runs it, and checks its
  bits against the rule and against a checked store's table.
- **Sampled checking.** As section 11.3.2.
- **"Nothing worse".** `test_emitted_statements_follow_the_stock_arc_in_float32` and
  `test_the_float32_model_stays_within_a_millionth_of_the_stock_arc` pin what the factor is for: with it, and the
  transforms of sections 11.3.2.3, 11.3.2.5 and 11.3.2.6, the emitted statements bring a float32 flight to within
  $10^{-6}$ of its height of the stock flight at the end of every pair of updates (section 9.2 states the
  conditions). The private comparison runs come with the pull request that turns a title's 60 FPS game logic on by
  default.

##### 11.3.2.5. The 60 FPS logic transform `launch_from_rest_60hz`

Admitted under this section by its own entry, and under the decision of section 9.2 ("Guest memory written by a
timing transform").

- **Key and off switch.** Those of section 11.3.2. A package leaves the transform out for its title by not naming it.
  A package that names it must also name the capability `launch_velocity_write`.
- **What it changes.** After the call at the site returns, the velocity the callee left on the body in `$a0` is mapped
  to its two-update image: on the gravity axis $\kappa v + q g$; on the other axis only the change the call made is
  scaled by $\kappa$ (section 9.2).
- **Every field read and written.** Read before the call: the float of the other axis, at `velocity_offset` or
  `velocity_offset + 4` from the site's `$a0`. Read after the call: both floats, at `velocity_offset` and
  `velocity_offset + 4`. Written after the call: the float of the gravity axis, always; the float of the other axis,
  when the call changed it. Nothing else is written. All of it goes through the guest accessors, once per run of the
  site.
- **Why a timing transform may write here.** A launch from rest is the one point where no scaling of a constant gives
  the image, because the image of a velocity that is set, not accumulated, has an additive term ($q g$, about a
  quarter of a step of gravity). The write replaces, at the same place, values the stock callee has just stored
  there: the resolver reads the callee and refuses the site unless it stores both floats, from its entry `$a0`, on
  every path that returns. The values come from those floats and from stock values read from the executable's
  read-only data. It is declared, digest-checked and fail-closed like every site. That `$a0` is the body and the
  offset its velocity is the author's evidence.
- **What the guest can observe.**
  - Guest registers and memory: the fields above; no register differs. Everything the logic computes from the
    velocity follows, as section 9.2 says of the velocity in flight. The two floats are written one after the
    other: a fault on the second leaves the first already mapped.
  - A fault stock does not have: the reads and writes are guest accesses at a `jal`. With a bad pointer in `$a0`
    they fault there; under `--lle-cpu` that is an address error at the `jal`, raised after its delay slot has run.
  - VRAM bytes: no transform writes VRAM; the frames drawn follow the logic.
  - Readbacks: unchanged.
  - Timing the guest can measure: no VBLANK, DMA, GE list or media clock changes. The launch is what puts the
    60 Hz arc on stock's positions at every second update, and with that arc the landing can come one 60 Hz update
    (1/60 s) before stock's: the next jump input can be accepted one update sooner and the landing point shifts by
    up to the horizontal speed times 1/60 s (section 9.2, "Landing is not moved to the stock update").
  - I/O speed: unchanged.
- **When the map is not applied.** The map belongs to the statement that makes the call. When the runtime does not
  continue the caller there, or a guest access of the map faults, the velocity keeps the value the call left, and
  the run's last lines say so: `ENHANCEMENT_LAUNCH_NOT_MAPPED: site <id> at 0x<pc>: <k> of <n> call(s) were not
  followed by the launch map; the velocity they left kept its stock value`. A tool that accepts a 60 Hz run checks
  for it.
- **Tier and default.** Ace, off by default, as section 11.3.2.
- **Authentic stays byte-identical.** As section 11.3.2. `test_generated_statements_match_the_rules_when_run` checks
  that the toggle-off statement leaves the body's floats, the words beside them and `$a0` as the Authentic statement
  does, byte for byte, and the toggle-on result bit for bit against the rule, for either gravity axis, with and
  without a carried velocity, and that two calls that do not return to the statement are named at the end of the run.
- **Sampled checking.** As section 11.3.2: a sampled call whose body holds the site reports a mismatch there with the
  toggle on.
- **"Nothing worse".** As section 11.3.2.4.

##### 11.3.2.6. `retention_m_to_sqrt(m)` on an Arithmetic Result

`retention_m_to_sqrt(m)` on a `lui`, an `lwc1` or an `lv.s` predates this section. Its form on `add.s`, `sub.s`,
`mul.s` or `div.s` is admitted here by its own entry.

- **Key and off switch.** Those of section 11.3.2. A package leaves the form out for its title by not naming it.
- **What it changes.** The result register of the arithmetic instruction, a per-update retention the title computes
  (such as $1 - cL$), is replaced by its square root when it lies in $(0, 1)$; outside that range it keeps its stock
  value and the site reports once (`ENHANCEMENT_FACTOR_KEPT`), as the `lwc1` form does.
- **What the guest can observe.**
  - Guest registers and memory: the one FPU register, and everything computed from it. No memory is written. The
    square root is the host's `sqrtf` (section 9.2, "Host arithmetic").
  - VRAM bytes, readbacks, timing the guest can measure and I/O speed: unchanged, as section 11.3.2.4.
- **Tier and default.** Ace, off by default, as section 11.3.2.
- **Authentic stays byte-identical.** As section 11.3.2; `test_emitted_forms` checks the emitted statement and its
  stock `else` form.
- **Sampled checking.** As section 11.3.2.
- **"Nothing worse".** As section 11.3.2.4; in the double-precision model the arc differs from stock's when the
  retention of half a step is $1 - cL/2$ in place of the square root.

##### 11.3.2.7. Decay and Retention on a Register Copy

`decay_k_to_1-sqrt(1-k)` and `retention_m_to_sqrt(m)` on a `mov.s fd, fs` that copies a per-update factor are
admitted here by their own entry. A title can load one constant once and use it twice, for example 0.2 as a blend
factor applied every update and 0.2 as a duration in seconds. A site on the load would change both; a site on the
copy changes only the factor.

- **Key and off switch.** Those of section 11.3.2. A package leaves the form out for its title by not naming it.
- **What it changes.** After the stock copy, the destination register `fd` is mapped as the `lwc1` form maps its
  loaded register: inside $(0, 1)$ to $1 - \sqrt{1-k}$ or $\sqrt{m}$; outside it, `fd` keeps its stock value and the
  site reports once (`ENHANCEMENT_FACTOR_KEPT`). The source register `fs` keeps its stock value, so a copy onto
  itself (`fd` equal to `fs`) refuses the package, as do `mov.d` and any other instruction this section and
  section 9.2 do not name.
- **What the guest can observe.**
  - Guest registers and memory: the one FPU register `fd`, and everything computed from it. No memory is written.
    The map is the one the `lwc1` form uses: the decay in double on the host, the square root the host's
    `sqrtf` (section 9.2, "Host arithmetic").
  - VRAM bytes, readbacks, timing the guest can measure and I/O speed: unchanged, as section 11.3.2.4.
- **Tier and default.** Ace, off by default, as section 11.3.2.
- **Authentic stays byte-identical.** As section 11.3.2. `test_mapped_register_copy_keeps_its_source_when_run`
  compiles the emitted statement and runs it: with the toggle off both registers hold the stock copy; with it on,
  `fd` is the mapped factor and `fs` keeps its stock bits.
- **Sampled checking.** As section 11.3.2.
- **"Nothing worse".** As section 11.3.2.4.

##### 11.3.2.8. The 60 FPS logic transform `vblank_wait_test_first`

A section 9 transform admitted under this section by its own entry, as section 11.3.2 asks (#4274).

- **Key and off switch.** Those of section 11.3.2: the title's "60 FPS game logic" setting, which launches the
  enhanced package with `SR_EXPERIMENTAL_60HZ=1`, and per title the same setting off, which runs every stock statement.
  A package leaves the transform out for its title by not naming it; its wait loop then waits before every test, as
  before.
- **What it changes.** At the `jal` of a title's frame-pacing wait, a do-while loop around `sceDisplayWaitVblankStart`
  whose compare is a `vblank_wait_2_to_1` site, the compare is tested before the wait as well as after it. On the
  first visit with waits permitted, a delivered VBLANK in the title's counter lets the loop skip the wait. If the
  edge has elapsed but delivery is pending and the counter is still zero, the ordinary wait runs.
  `sched_vblank_block` delivers pending edges before registering the thread, so it waits for the next edge.
  For example, starting at a VBLANK, 17 ms of work overruns one period and the ordinary wait takes the update to
  the second edge (about 33.4 ms). With 35 ms of work it takes the update to the third edge (about 50.1 ms).
  If dispatch or interrupts are disabled, the stock call returns `CAN_NOT_WAIT` without blocking.
  An interrupt handler has no thread to delay, so there too the stock call runs.
- **Counted, not inferred (#4716).** `test_flip_wait_cost_is_counted` in `hle-thread-selftest` runs 12 updates of the
  same work with each wait on the runtime's own scheduler, controller and display calls. Each update reads its pad,
  works, sets its frame for the next VBLANK (`sync` 1) and waits. The work ends with the crossed VBLANKs delivered
  to the title, or with them still pending. The controller samples handed to the reads are counted too, in the test.

  | Work of an update | Crossed VBLANKs | Wait first: periods, frames shown | Test first: periods, frames shown |
  | --- | --- | --- | --- |
  | 10 ms | none | 12, 12 | 12, 12 |
  | 17 ms | delivered | 24, 12 | 12, 12 |
  | 17 ms | pending | 24, 12 | 24, 12 |
  | 35 ms | delivered | 36, 12 | 25, 12 |
  | 35 ms | pending | 36, 12 | 36, 12 |
  | 20 ms, then 10 ms | delivered | 18, 12 | 12, 6 |
  | 20 ms, then 10 ms | pending | 18, 12 | 18, 12 |

  So a late update costs a wait-first loop one period, and costs a test-first loop one only while the VBLANK is
  pending. A late update by itself loses no frame. A skipped wait can: in the 20 and 10 ms row the short update after it
  sets its own frame before the VBLANK that would have shown the late one's, and that frame is never shown. These are
  the runtime's counts on a synthetic guest, not a PSP measurement. A title that sets its frame after the wait, or
  with `sync` 0, is not covered, and which of these a retail title does is unmeasured.
- **What does not change.** Never more than one update per VBLANK, and so never more than 59.94 updates a second: a
  skip needs the title's own VBLANK count to have reached 1 since the loop last cleared it, and a second visit in the
  same logic update always waits. Each update still advances the game by the 60 Hz step, so game time per update is
  unchanged; what changes is how many updates fit in a second of wall time when updates are late. Game time is counted
  in updates (the package's transforms rescale per-update steps; section 9.1, item 3: no guest clock runs faster), so
  over a stretch of play the game runs at (updates per second) / 59.94 of its true speed. The system clock, RTC,
  audio sample clocks and the VBLANK count the title keeps are untouched.
- **What the guest can observe.**
  - Guest registers and memory: at a skipped call `$v0` is 0, as the call returns. No memory is written; the counter is
    only read.
  - VRAM bytes: the transform writes no VRAM. After a skip, drawing can start before the next VBLANK, and a frame set
    with `sync` 1 can be replaced before it is shown (the table above).
    The effect on visible frame pacing in a retail match remains unverified.
  - Readbacks: unchanged.
  - Timing the guest can measure: on a skipped wait the thread blocks for 1 us instead of until the next VBLANK start,
    and ready threads of any priority run first, as during the wait. A lock the title releases just before the wait
    (*Hot Shots Tennis* signals a semaphore there) is therefore still taken by a thread that waits on it. The update
    after a skip begins part-way through a VBLANK interval, not at its start; sound threads, which run on their own
    timing, are not moved.
  - I/O speed: unchanged.
- **Tier and default.** Ace, off by default, as section 11.3.2.
- **Authentic stays byte-identical.** As section 11.3.2: without `--enhancement-package` codegen output is unchanged,
  and with the package built in and the toggle off the site runs its stock call.
  `test_a_late_update_starts_at_once_and_never_more_than_one_per_vblank` in `tools/test_enhancement_package.py`
  builds a fixture with the package and without it, checks that the Authentic call statement is the toggle-off branch
  of the site, compiles both into a fake-clock harness (a VBLANK every 16.683 ms raises the loop's counter, the wait
  blocks to the next VBLANK, each update costs a set time) and checks: toggle off, the two builds give the same
  updates and waits with no skip; toggle on, updates of 17 ms run at 588 or more per 600 VBLANKs where the stock call
  gives 300, an update never begins before a VBLANK of its own has come, and a second visit in one update waits.
- **Sampled checking.** A skipped call starts no check; a made call is checked as the stock call.
- **"Nothing worse".** Not shown here: the private comparison runs of section 11.2, item 4 come with the pull request
  that turns a title's 60 FPS game logic on by default. The loaded-host measurements of the pull request of #4274
  compare the same route with and without the site.

##### 11.3.2.9. Gated calls that run on a press (`runs_on_press`)

An option of the section 9 gates `gate_30hz` and `gate_30hz_alt`, admitted under this section by its own entry, as
section 11.3.2 asks (#5600).

- **Key and off switch.** Those of section 11.3.2: the title's "60 FPS game logic" setting, which launches the
  enhanced package with `SR_EXPERIMENTAL_60HZ=1`, and per title the same setting off, which runs every stock statement.
  A package leaves the option out for a site by not declaring it; the site is then a plain gate.
- **What it changes.** The gated call is also made on an update the gate would skip when that update handed the title
  a new button press, or, with `press_flag_offset`, while the title's own one-update flag is set (section 9.2). The
  gate's phase does not move.
- **What the guest can observe.**
  - Guest registers and memory: on such an update the gated function runs, as in stock, and at a `gate_30hz_alt` site
    its alternates are not called in its place. Its own per-update counts advance one 30 Hz step more for each press.
    The runtime reads the flag byte and writes no guest memory; the samples the title reads are not changed, held or
    repeated.
  - VRAM bytes: the option writes no VRAM; the frames drawn follow the logic.
  - Readbacks: unchanged.
  - Timing the guest can measure: no VBLANK, DMA, GE list or media clock changes. An update with a press does the
    gated function's work where a plain gate would skip it.
  - I/O speed: unchanged.
- **Tier and default.** Ace, off by default, as section 11.3.2.
- **Authentic stays byte-identical.** As section 11.3.2: without `--enhancement-package` codegen output is unchanged,
  and with the package built in and the toggle off the site makes its call in every update. The runtime notes a press
  in host memory only, and only while a 60 FPS package's update counter is registered.
  `test_a_press_reaches_the_shipped_gated_message_calls_in_every_update` in `tools/test_enhancement_package.py` runs
  the emitted statement with the options of the shipped *Hot Shots Tennis* sites, and
  `test_ctrl_new_press_marks_its_logic_update` in `tests/native/hle_thread_selftest.c` drives the controller calls.
- **Sampled checking.** A skipped call starts no check; a made call is checked as the stock call.
- **"Nothing worse".** The option replaces a plain gate only where that gate loses presses. The runs with and without
  it for the first title are in section 9.10.1.

##### 11.3.2.10. The version 2 transforms at any stock rate

The rate-neutral transforms of section 9.11 at a ratio `R` of 2 to 8. At 2 most of them are the version 1 transforms
already listed; the split step, the count that ends after its bound, the float set as a whole register and every
ratio above 2 are new here (#3291).

- **Key and off switch.** Those of section 11.3.2. No shipped package is a version 2 file.
- **What it changes.** One logic update takes one VBLANK in place of `R`, and each declared site takes its image for
  `R` updates (section 9.11).
- **What the guest can observe.**
  - Guest registers and memory: the values the declared sites compute, and what the logic makes of them. Where a
    lone `lui` builds a float whose image needs more than 16 bits, the register holds the whole float at once. The
    update's place in its block is host memory. No transform of this list writes guest memory by itself.
  - VRAM bytes: no transform writes VRAM; the frames drawn follow the logic.
  - Readbacks: unchanged.
  - Timing the guest can measure: no VBLANK, DMA, GE list or media clock changes, and a gate on a clock, display or
    audio import is refused.
  - I/O speed: unchanged.
- **Tier and default.** Ace, off by default, as section 11.3.2.
- **Authentic stays byte-identical.** As section 11.3.2. A version 1 package's generated code does not change either,
  and `test_an_r2_package_generates_the_version_1_code` in `tools/test_timing_package.py` compares every file of one
  title declared in both versions.
- **"Nothing worse".** `test_k_updates_do_what_one_stock_update_does` compiles the generated update and compares its
  state with the stock update's at the end of every block, at ratios of 2, 3, 4 and 8. The private comparison runs
  of section 11.2, item 4 are owed by the first title's package.

#### 11.3.3. Texture Scaling and the Smart 2D Filter (`texscale`, `smart2d`)

The two features of section 10.10 (#1273). Their presentation is described there; this entry is what the guest can
observe.

- **Status: guest-visible, admitted under section 11.2 by the owner's decision of 2026-11-14 for v0.0.3, off by
  default.** Each present commits the frame it shows to guest VRAM,
  so a frame drawn with a scaled copy, or with a 1:1 draw sampled nearest by smart 2D, is the frame the guest keeps.
  Their keys, their library and per-title settings and this entry are in place (section 11.2, items 2, 3 and 6).
  The decision admits them with three things section 11.2 asks for still owed (section 11.3); they are known limits,
  each described below, and no evidence for them exists yet: the comparison runs of item 4, the byte-for-byte
  authentic-picture test of item 1, and an off switch for smart 2D in the packages of the two titles it is known to
  make worse (item 5). Both parts stay off by default and in no preset until the runs of item 4 exist.
- **Key and off switch.** `texscale=off`, or `texscale=2` to `texscale=6` (the xBRZ factor), and `smart2d=on` or
  `smart2d=off` on the launch line (section 10.1), optional keys like `texpack`: a line without one, or with its
  `off`, has it off and formats byte for byte as a line from before the keys. Any other value (`texscale=1`,
  `texscale=7`, `smart2d=yes`) or either key twice refuses the line, and the run is Authentic (`ace-selftest`).
  Neither needs `tier=ace`: they are Enhanced parts. The library and each title can turn each on or off alone
  (section 11.2, item 2): the parts "Texture scaling" (`"texscale"`: `2` to `6` or `off`) and "Smart 2D filter"
  (`"smart2d"`: `on` or `off`) on Settings > Enhanced and on each game's own page (section 10.9). A missing or
  unknown value in a settings file reads as off. The launcher writes `;texscale=<factor>` and `;smart2d=on` only for
  an Enhanced or Ace launch with that part on, after `shadow` and before `cull`; no graphics preset sets either, and
  the acceptance checkpoint runs Authentic (`test_play_mode_texscale_settings`). No environment variable turns
  either on: `SR_TEX_SCALE` and `SR_SMART_2D`, which did before the keys existed, are retired, and a run started with
  either set to anything, `off` included, stops at start with a line that names the key (the `--retired-env` runs
  of `ace-selftest`).
- **Never silent.** A run with a key on prints `ACE_MODE: texscale <factor> (...)` or `ACE_MODE: smart2d on (...)`
  with the other Ace lines and, after its `TEX_SCALE: on` line, one line naming the features as guest-visible
  under this entry. The run's report carries
  `texscale` (the factor in effect, 0 when the renderer could not give it) and `smart2d`. A request the renderer
  refuses (a scaled-copy budget outside its range), or one no Vulkan renderer took, is reported at exit as a part that
  did not run (section 10.4). The `tex-scale-selftest` settings cell and `ace-selftest` pin these lines.
- **What it changes:** the frame a present commits, wherever a draw used a scaled copy or smart 2D at a render scale
  above 1x.
- **VRAM bytes:** differ in those frames, at those draws' pixels.
- **Readbacks:** differ the same way, for a GE or display readback, save picture or screenshot that covers them.
  Texture readbacks and render-to-texture results are unchanged (section 10.10).
- **Timing:** differs. Scaling runs on worker threads, but storing a finished copy is an upload on the renderer
  thread, the thread the guest runs on, and a budget reclaim drains the GE once (section 10.10), so a guest frame can
  take longer. Measured at render scale 4 with 4x texture scaling and smart 2D on (set through the environment variables of the time) against the same build with both
  off, in 200-second attract runs before the per-present store bound: *Hot Shots Tennis* presented 94.1% of its
  frame intervals at one VBLANK against 98.9% (625 two-VBLANK intervals against 99); *LittleBigPlanet* 98.7%
  against 97.1%, no loss. Storing is now bounded to 8 MiB of copies per present, the first copy of a present
  always (up to 16 MiB); the bounded build's pacing has not been measured. The VBLANK schedule, the GE timing model
  and the media clocks are unchanged.
- **I/O speed:** unchanged.
- **Tier:** Enhanced: Enhanced and Ace runs alike. **Default:** off, and in no graphics preset. An authentic run has
  no valid line with Ace on, so both stay off whatever the environment says.
- **Authentic stays byte-identical (section 11.2, item 1).** With the line `off`, `g_ace_on` stays 0, the renderer
  hands the scaler no request, no scaled image, job or thread is made and no draw's filter changes. The tests pin
  the switch, not a picture: `tex-scale-selftest`'s settings cell starts the scaler without Ace Mode with both
  features asked for and checks that neither takes, and `tex-scale-gate-mutant` removes that gate and passes only
  when the cell fails for it; `gpu-texscale-selftest`'s replace-only run starts the renderer on an Enhanced line
  without either key, with the retired variables set, and checks that both features are off. No test here draws a
  scene authentic and compares its framebuffer byte for byte with the same draw in a build without the features:
  that test is owed.
- **Nothing worse (section 11.2, item 4):** not shown; the runs are owed. *Hot Shots Tennis* and *LittleBigPlanet*
  keep smart 2D off (section 10.10), and neither feature may be on by default before the runs item 4 lists exist.
- **Per-title off switch (section 11.2, item 5).** None yet; it is owed. Smart 2D makes the text of *Hot Shots Tennis* and
  *LittleBigPlanet* worse (section 10.10). The part is off for every title unless the player turns it on, and each
  of those games' own pages can keep it off, but neither title's package carries the off switch item 5 asks for;
  the part needs it before it can be on by default.
- **Evidence tools (section 11.2, item 6).** The flight recorder's `runtime.enhancements` carries
  `texscale=<factor>` and `smart2d=on` with the rest of the launch line, the run's report names both and whether
  each ran, and section 10.4's refusals apply to the run unchanged.

#### 11.3.4. Texture Replacement (`texpack=on`)

The feature of section 10.12 (#1880). Its presentation is described there; this entry is what the guest can observe.

- **Status: guest-visible, admitted under section 11.2, off by default.** Each present commits the frame it shows to
  guest VRAM, so a frame drawn with a pack's image in place of a guest texture is the frame the guest keeps.
- **Key.** `texpack=on` or `texpack=off` on the launch line (section 10.1), an optional key: a line without it is
  off, and any other value refuses the line. The folder travels beside the line as `SR_TEX_REPLACE`, which the
  launcher exports empty unless the line carries `texpack=on`. The library and each title can turn it on or off
  alone (section 11.2, item 2): the part "Texture pack" on Settings > Enhanced and on each game's own page
  (section 10.9). The pack itself is the user's own: the project ships none.
- **Never silent.** A run with the key prints `ACE_MODE: texpack on (...)`; a run with a pack loaded prints, after
  its `TEX_REPLACE: on` line, one line naming the feature as guest-visible under this entry.
- **What it changes:** the frame a present commits, wherever a draw used a pack's image.
- **VRAM bytes:** differ in those frames, at those draws' pixels.
- **Readbacks:** differ the same way, for a GE or display readback, save picture or screenshot that covers them.
  Texture readbacks and render-to-texture results are unchanged: a render target is never replaced.
- **Timing:** differs. The first use of an image reads it (from a ZIP, unpacking it) and decodes it on the
  renderer thread, the thread the guest runs on, and storing the image is an upload there (section 10.10, "Never waited on", bounds it to 8 MiB per present
  for scaled copies; a replacement is normally stored in the draw that finds it, so a pack of large images can
  lengthen the frames that first draw them). The mip levels an image does not bring are made on worker threads. Not
  measured on a title. The VBLANK schedule, the GE timing model and the media
  clocks are unchanged.
- **I/O speed:** unchanged for the guest. The host reads the pack's files from its own disk, inside the
  pack's folder or ZIP only.
- **Tier:** Enhanced: Enhanced and Ace runs alike. **Default:** off, and in no graphics preset. In an authentic run
  the pack is not read whatever the environment says.
- **Authentic stays byte-identical (section 11.2, item 1).** With the line `off`, `g_ace_on` stays 0 and
  `tex_repl_init` reads no pack; `gpu-texscale-selftest`'s `replace` cell starts the renderer authentic and with an
  Enhanced line without the key, with `SR_TEX_REPLACE` set, and checks that neither reads the pack. It also draws a
  texture the pack lists after that authentic start and checks that the guest framebuffer is byte for byte the same
  draw's after a start without `SR_TEX_REPLACE`, and that the draw with the pack read differs, so the comparison can
  fail. The draws run in the cell's scaling state; only the start is authentic, and with the line `off` the rest of
  the frame is the renderer's authentic path, which the pack never reaches.
- **Nothing worse (section 11.2, item 4):** not shown. A pack is the user's own content, so what it does to a title
  is the pack's; the runs item 4 lists, for a title and a pack, do not exist yet, and the feature may not be on by
  default before they do.
- **Per-title off switch (section 11.2, item 5).** None. No title is known to regress with a pack on, and a pack is
  chosen title by title.
- **Evidence tools (section 11.2, item 6).** The flight recorder's `runtime.enhancements` carries `texpack=on` with the
  rest of the launch line (its `ace` string holds the parser's 191 characters, so a line with `cull=on` and
  `texpack=on` is kept whole), the run's report names `texpack` and whether it was available, and section 10.4's
  refusals apply to the run unchanged.

#### 11.3.5. Sharp Game Text (`glyphs`, Not Yet Admitted)

The feature of section 10.13 (#2110). Its presentation is described there; this entry is what the guest can observe.

- **Status: guest-visible, not yet admitted under section 11.2.** Each present commits the frame it shows to guest
  VRAM, so a frame drawn with a rebuilt glyph is the frame the guest keeps. Of what section 11.2 asks, the key, the
  library and per-title settings and this entry exist (items 2, 3 and 6) and the private runs of item 4 do not
  (below); the admission is the owner's.
- **Key and off switch.** `glyphs=on` on the launch line (section 10.1), an optional key: a line without it, or with
  `glyphs=off`, is off and formats byte for byte as a line from before the key, and any other value refuses the line.
  It needs no `tier=ace`: it is an Enhanced part. Its off switch is the key off or missing, and an authentic run,
  which has no valid line with Ace on. The library and each title can turn it on or off alone (section 11.2, item 2):
  the part "Sharp game text" (`"glyphs"`: `on` or `off`) on Settings > Enhanced and on each game's own page (section
  10.9); a missing or unknown value in a settings file reads as off, no graphics preset sets it, and the acceptance
  checkpoint runs Authentic (`test_play_mode_glyphs_settings`). The `SR_GLYPHS` environment
  variable it replaces is retired: set, the run refuses to start and names the key (section 10.13).
- **How it relates to the `text` key.** Not at all. `text` (section 10.1) draws the on-screen keyboard at the window's
  resolution on the presented image and changes no guest frame; `glyphs` rebuilds the game's own text inside the
  frame the game draws. Neither reads or implies the other, and `text=on` with `glyphs` off leaves a game's text as
  the game drew it.
- **The cost of adding a key to the `SR_ACE` launch line.** A required key would refuse every line an older launcher
  wrote and would have to be spelled out wherever a full line is built or checked (`src/player/player_state.h`, the
  launch-resolution, player-state, flight diff and package cache tests among them). `glyphs` is optional, as `stick`,
  `load`, `depth`, `ssaa`, `peak` and `cull` are, so it costs neither: a line without it is valid and unchanged, and only
  `ace_format` writes it, when on. What it did cost: its row in the parser's table in `src/rt/ace.c` (with `on`, its
  longest value, for `ace_longest_line`), `AceConfig` and `AceFeature`, the canonical line, the start line, the
  report's `glyphs` field, the feature words, the exit check that names a part no renderer started, and
  `ace-selftest`'s cells and worst-case line. A line with every part on is longer by `;glyphs=on` (10 characters);
  `ace-selftest` builds the worst-case report from that line and checks it fits `ACE_REPORT_MAX`, and checks that
  the longest line the key table makes fits `ACE_SPEC_MAX`. In the player it cost one row in the part table, its place
  in the launch line and one row on the Picture tab.
- **Never silent.** A run with the feature on prints `ACE_MODE: glyphs on (...)` with the other Ace lines and,
  after its `GLYPHS: on` line, one line naming it as guest-visible, on through the launch line's `glyphs` key and not
  admitted under section 11.2. The `glyph-recon-selftest` settings cell pins it, and the report carries `glyphs`.
- **What it changes:** the frame a present commits, wherever a sprite draw used a rebuilt glyph at a render scale of 2
  to 8.
- **VRAM bytes:** differ in those frames, at those draws' pixels.
- **Readbacks:** differ the same way, for a GE or display readback, save picture or screenshot that covers them.
  Texture readbacks and render-to-texture results are unchanged: a render target is never a page, and a page in VRAM
  is never read. The feature adds no renderer readback. With the key off or missing, and in an authentic run, every
  glyph branch sits behind one switch that stays 0, and `gpu-glyph-selftest` shows the picture of a scene is the same
  byte for byte with no key and with `glyphs=off`, at 1x authentic too, and differs with `glyphs=on`.
  `display-smoke-glyphs` shows the same of a whole run on the turbo and the deterministic clock, registers, memory,
  calls, guest clock and readback count included (section 10.13).
- **Timing:** differs. A rectangle is checked or rebuilt on the renderer thread, the thread the guest runs on, at
  most 48 new or changed ones per present (section 10.13), so a scene that first
  draws many new glyphs takes a little longer for its first frames. Not measured on a title. The VBLANK schedule, the
  GE timing model and the media clocks are unchanged, and on the turbo and the deterministic clock, which the host's
  speed does not reach, so is every guest clock value (`display-smoke-glyphs`).
- **I/O speed:** unchanged.
- **Tier:** Enhanced. **Default:** off, and in no graphics preset: only a line with `glyphs=on` turns it on, and an
  authentic run has no valid line with Ace on.
  Turning it on by default, or putting it in a preset, needs the owner's decision first, because of the trade-off in
  section 10.13 (some small, dense or filtered text is drawn smooth, and some soft art can still rib).
- **Nothing worse (section 11.2, item 4):** not shown. The tests are synthetic. The private runs item 4 lists, before
  and after at render scale 4 on *Hot Shots Tennis* and *LittleBigPlanet*, and the library sweep, do not exist for
  this item, and it may not be on by default without them.

#### 11.3.6. Widescreen Culling Widening (`clip_x_widen`, Not Yet Admitted)

The Layer 2 mechanism of section 10.8, for a title that skips objects outside its own view before they reach the GE.

- **Status: guest-visible, not admitted under section 11.2.** It is a `guest_memory_code_hook` package (section 2.3)
  built into the title's own AOT output, and it changes guest memory.
- **Mechanism.** A package site (`transform: "clip_x_widen"`, section 9.2) names the one `jal` where the title builds
  a camera's clip matrices, by symbolic function and offset with the stock word's digest. The stock call runs
  unchanged. When it returns, generated code calls `sr_enhancement_widen_clip_x` with the pointer the call returned
  (`clip_register`) and the offsets of the title's visibility matrices (`clip_offsets`). The runtime scales the x output
  row (elements 0, 4, 8 and 12 of each column-major 4x4 float matrix) by `480 / (480 + 2D)`, where `D` is the Widescreen
  wing width (section 10.8), so a bounds test against `-w <= x <= w` accepts the same extra width the wings draw. The
  matrices the GE receives are not touched, and the vertical extent and the HUD are unchanged.
- **Key.** `cull=on` or `cull=off` on the launch line (section 10.1), an optional key: a line without it reads as
  off, and `cull=on` is refused unless the line carries `tier=ace`. The player has a library setting and a per-title
  setting, "Wider culling", each able to turn it off alone (section 11.2, item 2); the line carries `;cull=on` only for
  an Ace launch with the part on, so every other line is as it was. The runtime scales only while the run asked for
  the key and Widescreen has a wing (`D` > 0); with either missing, the stock call runs and nothing is written. The run
  names it (`ACE_MODE: cull on (...)`, the report's `cull`), and reports it unavailable when no matrix was scaled by
  the end of the run: the title's build has no culling package, or Widescreen is off. The package build is chosen by
  the title's own data (section 5): `build-package --ace-cull` adds the title's culling package, beside the timing
  package when the build has one (`--experimental-60hz` or `--enhancement-package`) and as the build's one package
  otherwise (section 9.9). The player reads the title's `<disc id>-cull.json` beside its `-60hz.json`, from the
  user's `enhancements` folder, else the shipped one, and checks its `id`, `target_title_id` and `category`: it
  is usable when its category is `guest_memory_code_hook`, its target is the title, and beside a usable timing
  package its id differs from that package's and `<timing id>+<hook id>` has at most 64 characters. It also reads the
  `sites` of both packages, to find a pair that cannot be built together (section 9.9). The player
  selects the culling build exactly when the launch line carries `cull=on`: an Ace launch with the part on,
  including a title on Enhanced that the session's `--experimental-60hz` runs as Ace. It then builds and launches
  `<timing id>+<hook id>` when the 60 FPS game logic is on, else the culling package alone, which exports
  `SR_EXPERIMENTAL_60HZ=0`. Authentic and Enhanced never do. To offer Ace on its own, the hook needs
  a matching game version, a SHA-256 digest and one or more `clip_x_widen` sites. A published hook
  must also match the disc ID and revision. The build checks the executable and each site.
  A title without a usable culling package keeps its other build; when its culling file exists but cannot be used,
  the title page's play line names the reason while the part is on. The player checks only these fields:
  `build-package` checks the rest (section 9.9) and names any refusal in the build's own error. The row's text says the part acts only in games that have a culling build, and a run without
  one says so in the `ACE_MODE: cull unavailable (...)` line and the report. The runtime remembers at most 4096
  widened matrices still in guest memory (see Limits below); the report's
  `cull_untracked` counts the matrix uses it left alone once that table was full, and cull is confirmed only
  while that count is 0: a run with a nonzero count reports cull unavailable as `partial` (each matrix use that came
  while more than 4096 widened matrices were still in guest memory, after the call's one sweep had dropped those the
  title overwrote, was left alone; every other use inside guest RAM was widened), never as a complete run. The count
  is read
  again when the run ends, on every exit path that writes the report, so a table that fills in the last frame
  still reads partial.
- **What it changes:** for the matrices at `clip_offsets`, 4 floats per listed matrix (its x output row) of guest memory
  per call, only while Widescreen is on and the key is on; and so which objects the title submits, and any logic the
  title gates on the same visibility test (animation or AI updates on visible objects, fixed object or display-list
  budgets), which can change what the guest computes or draw objects in the centre that were skipped before.
- **VRAM bytes:** differ in the wings and nowhere else, as objects the title used to skip are drawn there, provided
  the package names matrices that only the title's own visibility test reads (below).
- **Readbacks:** unchanged in the centre picture on that same condition; the wings are host-only (section 10.8).
- **Timing:** differs: the title submits more objects, so its own submit time and the GE list grow. The GE timing
  model, the VBLANK schedule and the media clocks are unchanged. The one private run so far (a single title, the GPU
  renderer) measured +31% to +34% guest primitives in the wings and between +0.6 and +1.2 ms of mean frame time on a
  shared host, with a 30 Hz-class tail at one aspect that has not been re-run; these figures are indicative and do
  not establish the item's frame cost.
- **I/O speed:** unchanged.
- **Package obligations.** The mechanism cannot check these, so the package author shows them for the title: (1) the
  call at the site leaves every listed matrix describing the camera it was built for, either rewritten at each call or
  unchanged since the last one (the runtime does not scale a matrix whose x row still holds the words it wrote, so a
  matrix the call does not rebuild is not scaled twice), and never a saved copy of a matrix the hook already widened,
  whether at another address or put back where it was after something else was written there (the runtime knows
  its words only where they still are, so it would scale the copy again); (2) the
  listed offsets are matrices only the title's visibility
  test reads, so the matrices the GE receives, and with them the centre picture, are untouched; (3) the title's logic
  that depends on what is visible is not a behaviour change to guard against, or is guarded.
- **Limits.** It cannot create what the title never modelled, what it places only inside the original view, or what
  it hides by a rule that is not a horizontal clip test (a distance, a side-of-wall or a course-direction rule). The
  wing cap of section 10.8 is unchanged. The table that keeps a matrix from being scaled twice is keyed by the
  matrix's address and holds 4096 entries. An entry matters only while guest memory at its address still holds
  the x row the hook wrote: once the title writes anything else there, the next call at that address scales what
  it finds with or without the entry. So when a new address would take the table past three-quarters full, the
  entries whose words are gone are dropped first (at most once per call), which changes no call's outcome while
  package obligation (1) holds (no widened copy is put back where it was); a title that builds its
  matrices in per-frame scratch memory, at addresses that move from frame to frame, reuses that room instead of
  filling the table. Only when more than 4096 widened matrices are all still in guest memory at once is a new
  matrix left unscaled (said once on stderr, counted in the report's `cull_untracked`) instead of being scaled
  without a record.
- **Tier:** Ace (one title). **Default:** off.
- **Nothing worse (section 11.2, item 4):** not shown. The tests are synthetic.

#### 11.3.7. Finer Bezier and Spline Patches (`tess`)

The feature of section 10.14 (#2053). How it draws is described there; this entry is what the guest can observe.

- **Status: guest-visible, and it alters GE timing under `SR_GE_TIMING=1`.** Each present commits the frame it shows
  to guest VRAM, so a frame with a finer patch is the frame the guest keeps. Its key, its library and per-title
  settings and this entry are in place (section 11.2, items 2, 3 and 6). The runs of item 4 do not exist, so it stays
  off by default and in no preset.
- **Key and off switch.** `tess=off`, `tess=2`, `tess=3` or `tess=4` on the launch line (section 10.1), a required
  key. A line without it, or with any other value, is refused, and the run is Authentic. Its off switch is `tess=off`
  in a run, and `"tess": "off"` for the library or for one game (section 10.9); an unknown value in a settings
  file reads as off, an unset value in the library block is off, an unset value for one game follows the library
  setting, and an authentic run, which has no line, never has a factor. Section 11.3.5 lists what
  adding a key to the `SR_ACE` launch line costs.
- **Never silent.** A run with it on prints, after its `PATCH_TESS: on` line, one line naming the feature as
  guest-visible and as altering GE timing under `SR_GE_TIMING=1`, and at its end a `PATCH_TESS: exit` line with the
  quads drawn and the draws the vertex cap lowered, each of which can leave a crack (section 10.14).
- **What it changes:** the pixels of every triangle patch the game draws, in the frame a present commits: the curved
  surface is drawn with F x F times the triangles.
- **VRAM bytes:** differ in those frames, at the pixels where the finer surface differs from the PSP's facets.
- **Readbacks:** differ the same way, for a GE or display readback, save picture or screenshot that covers them, and
  for a render-to-texture pass that draws patches.
- **Timing:** differs with the GE timing model on. With `SR_GE_TIMING=1` every finer triangle's rows and spans are
  charged, so factor F on a division d costs what the division d x F costs, not what the PSP's division d costs
  (section 10.14). Where the fixed row charge applies (8888 without depth test, spans under 48 pixels),
  a list with small patches completes later in guest time, and `sceGeDrawSync`, `sceGeListSync` and the finish
  interrupt wait longer, and a list with large patches can complete earlier; elsewhere the change follows the
  finer surface's coverage, in either direction. With the model off (the
  default) the GE timing is the PSP path's. The VBLANK schedule and the media clocks are unchanged either way. The
  finer triangles are host work on the GE thread, the thread the guest runs on, so a guest frame with many patches
  can take longer in host time. Not measured on a title.
- **I/O speed:** unchanged.
- **Tier:** Enhanced. **Default:** off, and Ace-only: an authentic run has no launch line, so it is never on there.
  It is in no graphics preset, because it changes GE timing.
- **Nothing worse (section 11.2, item 4):** not shown. It may not be on by default before the runs item 4 lists
  exist.

#### 11.3.8. Smooth Far Textures (`mips`)

The feature of section 10.16 (#1273). How it draws is described there; this entry is what the guest can observe.

- **Status: guest-visible.** Each present commits the frame it shows to guest VRAM, so a frame with a smoothed
  texture is the frame the guest keeps, as with texture filtering. Its key, its library and per-title settings and
  this entry are in place (section 11.2, items 2, 3 and 6). The runs of item 4 do not exist, so it stays off by
  default and in no preset.
- **Key and off switch.** `mips=on` on the launch line (section 10.1), an optional key like `cull`: a line without it,
  or with `mips=off`, has it off, and any other value refuses the line. Its off switch is `"mips": "off"` for the
  library or for one game (section 10.9); an unknown value in a settings file reads as off, an unset value in the
  library block is off, an unset value for one game follows the library setting, and an authentic run, which has no
  line, never has a chain.
- **Never silent.** A run with it on prints, after its `HOST_MIPS: on` line, `HOST_MIPS: guest-visible: every present
  commits the smoothed frame to guest VRAM (ENHANCEMENT_CONTRACT.md 11.3.8)`, and at its end the `HOST_MIPS: exit`
  line with the entries, builds and binds, and the binds each rule kept at level 0 (section 10.16).
- **What it changes:** the pixels of transformed draws that minify a single-level texture with a linear filter, in
  the frames a present commits: they show the chain's filtered colour instead of a bilinear sample of level 0.
  Through-mode draws, colour-tested and alpha-tested draws, alpha-unused draws of a keyed texture, 1:1 draws,
  render targets and textures the game mips are unchanged.
- **VRAM bytes:** differ in those frames, at the colour of those draws' pixels. Depth and stencil do not change: a
  draw that binds the chain is not alpha-tested (section 10.16) and not colour-tested, so the chain decides no
  fragment's coverage. CLUT loads and CPU reads of VRAM see the changed colour like any other reader.
- **Readbacks:** differ the same way, for a GE or display readback, save picture or screenshot that covers them, and
  for a render-to-texture pass that draws such a texture minified.
- **Timing:** unchanged in guest time: the GE timing model (on or off) charges the draw by its texture and
  footprint, not by the level the host samples, and the VBLANK schedule and the media clocks are unchanged. A chain
  is built on the GE thread, the thread the guest runs on, at the first draw after each upload that samples it, so
  a frame that brings many new textures into such draws can take longer in host time. The build budget
  (section 10.16) bounds the builds: on the measured host (Windows 11, 2026-11-10) the builder read about 82
  million level-0 texels a second, so a guest frame's budget of builds costs about 1.6 ms, and the worst frame of
  builds, the budget plus one 512x512 build that starts just under it, about 4.8 ms. Chains taken from the cache
  and contents refused while streaming are charged a sixteenth of their texels but may each decode level 0 again,
  hash it and upload a kept chain; the exit stamp's `frame_peak_ms` is the measured worst frame of all of it. On LittleBigPlanet's first story level at 4x, before the
  budget, builds took 7.1 s of an 8,740-VBLANK run, all in its intro and loading screens; on Hot Shots Tennis, 25 to
  31 ms. With the budget (2026-11-12, the same host, an RTX 3080, render scale 4, nothing else running): on the same
  LittleBigPlanet run (8,730 VBLANKs) builds took 484 and 490 ms in all over two runs, 187 binds were drawn plain
  for the budget, and the worst frame (`frame_peak_ms`) took 1.9 and 2.3 ms; on a Hot Shots Tennis match (8,760
  VBLANKs) builds took 14.9 ms, 17 binds were drawn plain for the budget, and the worst frame took 3.9 ms.
- **I/O speed:** unchanged.
- **Tier:** Enhanced. **Default:** off. It is in no graphics preset.
- **Nothing worse (section 11.2, item 4):** not shown. It may not be on by default before the runs item 4 lists
  exist.

#### 11.3.9. Late Pad Sampling (`pad=late`, Not Yet Admitted)

An Ace part for a title with a 60 FPS timing package: each logic update starts closer to the VBLANK that shows it,
so the pad sample it reads is younger when its frame reaches the screen.

- **Status: guest-visible, not admitted under section 11.2.** It changes when, inside its VBLANK period, a logic
  update runs. Its key, its library and per-title settings and this entry are in place (section 11.2, items 2, 3
  and 6); the runs of item 4 exist for one title (below) and have not been reviewed, so it stays off by default and in
  no preset.
- **Mechanism.** The package's `update_boundary` (section 9.5) calls `sr_enhancement_update_begin()` on every update
  while 60 FPS game logic is on. Only in a run whose line carries `pad=late` does the call do anything: the runtime
  keeps the host cost of the last 64 updates, measured from the end of the update's hold (its boundary when it was not
  held) to its next display wait, and may hold an update. A display wait ends the update whether it blocks
  (`sched_vblank_block`) or not: a `sceDisplayWaitVblank` inside the VBLANK interval, a callback wait whose callback
  ran across a VBLANK, and a wait the runtime skips (`vblank_wait_test_first`, section 11.3.2.8, and `load=fast`,
  section 11.3.10) end it too. The first flip wait ends measurement even when the stock
  `sceDisplayWaitVblankStart` rejects it with `CAN_NOT_WAIT` (no block). An accepted skip ends measurement
  before its 1 µs block lets another thread run. Both preserve the update's own cost and late verdict
  (`test_a_skipped_wait_ends_the_late_pad_update_with_its_verdict` in `tools/test_enhancement_package.py`).
  After 30 consecutive measurements, an update that reaches the boundary with more than its reserve left before
  the next VBLANK deadline waits there.
  The reserve is the largest of those costs, a quarter of it again, and a 2 ms margin. The deadline is the next VBLANK
  on the host clock: the paced time left until it, moved to the host clock at the current speed, so it stays exact after
  a fast-forward span has put the paced clock ahead of the host's. It is never later than one VBLANK period after the
  last VBLANK the scheduler latched, and a deadline more than one period ahead is not planned against (no hold, and the
  30 updates are counted again). Every hold is shorter than one VBLANK period. The wait is an ordinary guest-thread
  delay (`sched_delay_current`) and is never shorter than 1 ms. It is taken only where the thread could wait anyway
  (never in an interrupt handler, a pending tail transfer, a pause request or the COSIM guest lane), not in fast forward
  (whose guest time, the delay's clock, runs ahead of the host time the hold is planned on), and only where the gates a
  refresh checks pass (the GDI window passes them, but its pump polls no input; see Limits): not under a route
  (`SR_PADSCRIPT`), a recording or replay, the headless START pulse or a non-zero sampling cycle, not with no window a
  person is at (the offscreen sink, a headless presenter) or while the on-screen keyboard is open, and not once the
  newest sample was handed to a guest call. After the wait, the runtime polls the host input once more and rewrites the
  newest controller sample in place, only if that poll read the host input (the GDI window reads its keys when it
  presents, so there the sample stays as latched) and no guest call has been handed the sample yet: a buffer read or
  peek, and a latch read or peek, all count. The rewritten sample is built as a VBLANK latch of the same host input is
  (buttons, and in analog mode the stick with the `stick=<counts>` remap of section 11.3.11 when the line carries it).
  It keeps every button its VBLANK latch took as a press,
  one down in it and up in the sample before, whatever its source (a key, a gamepad button, a trigger or a stick bound
  to a button), and one pressed and released since the sample before, and, while the sample before was handed to no
  guest call, the presses that sample kept or a refresh added to it that are still down (a read of one buffer skips it),
  so a press that sample carried is never lost to a release during the wait. A button pulse (a press and release) the
  refresh takes into a sample no guest call is then handed goes into the next VBLANK's sample as well, where it would
  have gone without the part, so a reader of one buffer still sees it. The sample whose press closed the on-screen
  keyboard, a sample a sampling cycle latched, and a pause requested, opened or closed by then leave the sample as
  latched. Its count of samples, its timestamp and its scripted-input id stay the same. An update whose work then ends
  after the deadline it was held for is late. Holding stops for 300 updates and the margin grows by 1 ms; the added part
  stops at 6 ms, so the margin reaches 8 ms at most. An update with a player pause or a change of speed (fast forward on
  or off, or both in turn) between its boundary and its display wait is dropped instead: no cost, no verdict, counted
  as `interrupted`.
- **Key.** `pad=late` or `pad=off` on the launch line (section 10.1), an optional key: a line without it reads as off,
  any other value refuses the whole line (`ACE_MODE: refused (bad value)`, and the run is Authentic), and `pad=late` is
  refused unless the line carries `tier=ace` (`ACE_MODE: refused (pad needs tier=ace)`). The player has a library
  setting and a per-title setting, "Late pad sampling", each able to turn it off alone (section 11.2, item 2); the line
  carries `;pad=late` only for an Ace launch with the part on. The run names it (`ACE_MODE: pad late (...)` at start, an
  `ACE_MODE: pad` line at exit and the report's `pad` object with updates, holds, mean and largest hold, late updates,
  refreshed samples, deadlines more than a period ahead and interrupted updates). It confirms the part when the
  boundary first runs; a run that asked for it and in which no update boundary ran (no 60 FPS package, or
  `SR_EXPERIMENTAL_60HZ` off) reports it unavailable at exit.
- **Off is off.** With `pad` missing or `pad=off`, in Enhanced, Ace or Authentic, the boundary call returns at once:
  no update is measured, held or refreshed, no latency is measured, and the start line, the exit lines and the report
  are those of a build without the part. The guest reads the sample its VBLANK latched, with its timestamp, as without
  the part (`hle-thread-selftest` and `ace-selftest` pin both). The one difference is in the generated code of a
  package with an `update_boundary`: the boundary's line calls `sr_enhancement_update_begin()` inside the same
  `nk_enhancement_on()` test that counts the update, so an Authentic run never reaches it.
- **What it changes:** the time inside each VBLANK period at which an update begins, and the pad state of the newest
  sample when no guest call has been handed it yet. A refreshed sample's content is up to one hold newer than its
  `TimeStamp`: stamps stay monotonic, but a stamp no longer says when its content was polled. While no hold overruns,
  the guest computes the same update from the input it reads, and the number of updates, the number of controller
  samples and every sample's timestamp are those of a run without it. If another VBLANK latches input before the
  next read, a read of two or more buffers can return an extra sample (a read of one returns the newest).
  The planner judges lateness by the deadline alone. In package 16.0.0-pre1 a held overrun can skip the flip wait
  when the counter shows a delivered edge. With delivery still pending and the counter zero, a permitted wait
  blocks until the following edge (section 11.3.2.8, which counts periods and shown frames for each). Both can be
  late. The verdict alone cannot establish whether an update or a displayed frame was lost.
- **VRAM bytes:** unchanged for the same input. A frame can show input from up to one period later than without it.
- **Readbacks:** unchanged.
- **Timing:** differs. A held update starts later in its period, by the hold, so the guest's system time read at its
  start is later. During the hold the update's thread is in a delay wait (`TH_WAIT_DELAY`), which a run without it never
  puts it in there: sceKernelReferThreadStatus and the thread lists show it waiting, and sceKernelReleaseWaitThread on
  it is refused as on a thread that is not waiting (the runtime releases only object waits), where without the part it
  would find the thread running or in its releasable VBLANK wait. Other guest threads that are ready while it waits run
  during the hold, before the update's work rather than after it. The VBLANK schedule, the RTC, the media clocks and the
  GE timing model are unchanged. The number of updates per second is unchanged unless a held update is late (an overrun,
  above), which the back-off limits.
- **I/O speed:** unchanged.
- **Package obligations:** the package's `update_boundary` runs once per logic update (section 9.5), and the title
  reads its pad after that point in the update. A title that reads the pad before its boundary gets no fresher sample
  and no hold: once a guest call was handed the newest sample, the update is not held.
- **Measured (Hot Shots Tennis, UCUS98701, 60 FPS package, Vulkan GE, hidden window, Windows 11, other builds running
  on the machine).** At the title screen with live input, two pairs of 3,600-VBLANK runs:
  - Sample-to-present latency (from the host poll behind the newest sample the guest read to the present of the frame
    it set; the runtime's poll-to-present age, not press-to-photon latency): mean 24.76 and 24.73 ms off, 15.08 and
    15.09 ms with `pad=late`; median 31.0 and 30.5 ms off, 19.0 and 19.5 ms on; 95th percentile 33.0 and 33.0 ms off,
    33.0 and 32.5 ms on.
  - About 84 % of updates were held (2,842 of 3,398 and 2,784 of 3,318), for a mean of 10 to 12 ms and at most 13.6 ms.
  - Late updates, off: 10 and 7. With `pad=late`: 2 and 2 late after a hold, plus 9 and 4 late without one.
  - In every run, every update was measured and none was left open (`unmeasured` 0), and each update set one new frame:
    the new frames presented are the updates less one.
  - One run on reported a largest latency of 1,275 ms that the repeat did not show (138 ms). It is a single frame
    outside the 99th percentile (34 ms in both).
  - These runs predate two corrections. The measure then also timed a frame the guest set with no pad read since the
    previous present, from the last read however old, which is the likely source of that 1,275 ms frame. It now
    times a present only when it shows a new frame set after a pad read, by any read path, that no earlier measured
    frame was charged with, and counts every other present apart (`frames_without_read`): a repeated frame, a refresh
    of the frame shown after the CPU changed its pixels, or a new frame with no such read. Only a present the presenter
    took is in either count; a new frame it refused keeps its read until that frame, or the one that replaces it, is
    shown. A read made after a frame was set is charged to the next new frame, which is the one it
    can reach. The latch reads did not yet count as reads, and a tap latched at a VBLANK could be dropped.
- **Measured again, quiet host.** The same title-screen run with live input, one 3,600-VBLANK pair at the corrected
  measure, run alone on the machine:
  - Sample-to-present latency over 3,521 and 3,528 measured frames: mean 16.81 ms off and 6.55 ms with `pad=late`,
    median 17.0 and 4.5 ms, 95th percentile 17.5 and 17.0 ms. The largest frame was 132.9 ms off and 119.9 ms on;
    which frame that is has not been traced.
  - 3,523 updates off and 3,530 on, every one measured (`unmeasured` 0), with 3,522 and 3,529 new frames, the
    updates less one. 2,872 updates were held (81 %), for a mean of 11.9 ms and at most 13.9 ms, under one period;
    no deadline was more than a period ahead (`far_deadline` 0), and all 2,872 held samples were refreshed.
  - Late updates: 2 off (without a hold), 2 on (both after a hold).
  On a scripted menu, match load and rally route of 12,000 VBLANKs (a route's samples are not refreshed, so it shows
  the hold's cost, not its gain), 8,744 updates off and 8,958 on, with 2,678 late updates off and 2,701 on, three and
  four slowed-logic notices, and latency percentiles within 1 ms. These runs share the machine with other work, so
  they show no regression at that load, not steady-state pacing. A route run is no longer held at all: the hold is
  now skipped wherever no refresh can follow it.
- **Limits.** The hold is planned from host costs, so a sudden expensive update after a run of cheap ones can be late
  once before the back-off. A latency gain needs live host input polled by the window, and the gates are checked
  when the update reaches its boundary: an input source that changes during the hold (the keyboard opens, a pause, a
  read from another thread) leaves the sample as latched, and the hold has then been taken for nothing; so does the
  GDI window, whose pump reads no input. The `SR_INLOG` log names a refresh in a `ctrl_refresh:` line, not a
  `ctrl_latch:` line, so `tools/padscript_from_log.py`, which reads only `ctrl_latch:` lines, rebuilds what each
  VBLANK latched from a log of a run with `pad=late`, not what the guest read. The latency measure and the plan's
  counts now run only with `pad=late` (off is off, above): the "off" figures above were taken by builds that measured
  every Ace run, and a run without the part no longer reports them.
- **Tier:** Ace. **Default:** off. **Nothing worse (section 11.2, item 4):** the runs above, which have not been
  reviewed.

#### 11.3.10. Short Loads (`load=fast`, Not Yet Admitted)

The `load` Ace part of section 9.8, for a title that paces a loading screen with display waits of its own.

- **Status: guest-visible, not admitted under section 11.2.** It changes guest timing. It is an Ace part of the
  title's own timing package, built into that title's AOT output; its key, its library and per-title settings and
  this entry are in place (section 11.2, items 2, 3 and 6); the runs of item 4 exist for one title (below) and have
  not been reviewed.
- **Mechanism.** Each `vblank_wait_skip` site in `ace_parts.load` names one `jal` to the executable's
  `sceDisplayWaitVblankStart` import stub, by symbolic function and offset with the stock word's digest (section 9.8).
  The site's delay slot runs as stock. Generated code then asks `nk_ace_load_skip_wait()` (`src/rt/hle_display.c`). It
  skips the call only where the stock call would block: waits are permitted (interrupts and thread dispatch are
  enabled), a thread is running (an interrupt handler has none to delay, so the stock call runs there), the run's line carries `load=fast` (`nk_ace_load_fast()`, `src/rt/ace.c`, which counts the skip), and
  the pacing guard (below) has not fired; in an online room no wait is skipped. Then the call is not made. The thread instead blocks for 1 µs, the shortest delay wait the scheduler has (that of
  `sceKernelDelayThread(1)`); for that moment it is visibly in a delay wait, not a display wait. Ready threads of any
  priority, lower ones included, can then run as they would during the stock wait, and the waiter resumes at its
  next scheduling point instead of the next VBLANK. The decision its block causes always runs another ready thread
  first, even when the 1 µs is already over by then (`sched_delay_current_dispatching()`, `src/rt/sched.c`). A zero delay or a ready-queue rotation would not do this: on the
  PSP, `sceKernelDelayThread(0)` returns without yielding even to a thread of equal priority (#340), and a rotation
  yields only to threads of equal or higher priority, so a lower-priority thread would not run. `$v0` is then 0,
  which is what the stock function returns after its wait. With the key
  off, or where waits are not permitted (the stock call then returns `SCE_KERNEL_ERROR_CAN_NOT_WAIT` without
  blocking), the skip steps aside and the stock call runs. Nothing else in the title's code changes.
- **Key.** `load=fast` selects the package-declared waits and requires `tier=ace`. `load=off` selects stock
  loading. Automatic uses the separate launcher variable described in section 10.15.1. A runtime started
  directly also accepts `load=auto`. The library setting and per-title override select the same behavior
  (sections 10.1 and 11.2).
  The run names it (`ACE_MODE: load fast (...)` at start, `ACE_MODE: load waits skipped <n> (longest run <m> logic
  updates; ...)` at exit, the report's `load`, `load_waits_skipped`, `load_skip_max_run` and `load_paced`), and
  confirms it the first time a declared wait is skipped. A run that asked for
  it and never reached a site reports it unavailable at exit (`ACE_MODE: load unavailable (...)`, the report's
  `unavailable.load`): the title's build has no load part, or none of its declared waits ran.
- **What it changes:** only the declared display waits, and only while the key is on and the wait would block: each
  returns with 0 after the 1 µs delay wait above, instead of blocking until the next VBLANK starts. A wait called where waits are not
  permitted runs as stock and returns `CAN_NOT_WAIT`, as it would without the key. The code before and after a wait runs as stock, including any fade
  or progress step the loading loop runs between waits. VBLANK interrupts, sub-interrupt handlers,
  `sceDisplayGetVcount` and the audio threads keep running on host time. So fewer VBLANKs pass during the shortened
  stretch, and the frames the wait would have shown are not presented: a fade or a progress bar can jump or finish
  before it is seen.
- **VRAM bytes:** the loop draws what it draws in stock, but fewer of its frames reach the screen, and a step the
  title counts in VBLANKs elsewhere (a fade timed by `sceDisplayGetVcount` or a VBLANK handler) can show fewer of its
  stages in the frames that are drawn.
- **Readbacks:** unchanged for a frame the loop draws; a readback of the display or of a counter the VBLANK handler
  advances sees fewer VBLANKs per pass of the loop.
- **Timing:** differs: each skipped wait shortens its pass of the loop by up to one VBLANK of guest time, and the
  loading stretch ends sooner in host time. The VBLANK schedule, the RTC and system time, the media clocks and the GE
  timing model are unchanged. A skipped wait that paced logic updates would run them unpaced, so the logic update
  counter of section 9.5 is unaffected only if each declared wait is reached only while loading.
- **What the tools check.** A package with a load part must declare an `update_boundary`, and no site may sit in
  the boundary's own function: the validator compares function names, and site-map addresses in a published
  package, and codegen compares resolved addresses, so a second name for that function does not pass. That is all
  they check. Nothing walks the call graph: a wait in a function that calls the boundary's function (a main loop
  that calls the update) or in one that function calls in every update (a present or flip helper) is accepted.
  Keeping such waits out rests on the site's own evidence (package obligation 1, below); the pacing guard only
  limits the damage at run time.
- **Pacing guard.** A package with a load part also calls `nk_ace_load_update()` at its `update_boundary`, ungated;
  it does nothing unless the run's `load=fast` is in effect, so every other run is unchanged. The runtime counts the
  consecutive logic updates in each of which at least one declared wait was skipped. When that run reaches
  `ACE_LOAD_PACING_UPDATES` (`src/rt/ace.h`, 8 updates: four times the longest run measured on the title's loads,
  2 updates, below), the site paces updates, not a load: nothing is skipped for the rest of the run, so every declared wait
  runs its stock call, and one `ENHANCEMENT_LOAD_PACING:` line names the site, by id and by its `jal`'s address,
  whose skip reached the threshold. The report's `load_skip_max_run` is the longest run seen and `load_paced` says
  whether the guard fired; the exit line names both. Until it fires, a pacing site runs that many updates unpaced,
  so the guard does not replace the evidence of obligation 1. It sees only waits skipped in consecutive updates
  that reach the boundary: a wait in a loop that never reaches it (a menu loop with its own logic) or one skipped
  only every other update does not fire it, and a real load that spans the threshold's updates (a loading loop
  that calls the update, or a loader thread) does, which turns the part off for the run and costs nothing else.
  The threshold is one value for every title, set from one title's loads; it is provisional until a second title
  is measured.
- **I/O speed:** unchanged. Reads take what they take; only the display waits between them are shorter.
- **Package obligations.** The mechanism cannot check these, so the package author shows them for the title: (1)
  each declared wait paces a loading screen only, not a loop that runs or reaches a logic update. The tools check
  only the boundary's own function (above), so the declaration shows that each wait is reached only while loading:
  the site's callers up to the title's main loop, from its decompilation or disassembly, and a run with `load=fast`
  through the title's loads and play whose report shows `load_paced` false and a `load_skip_max_run` below the
  guard's threshold; (2) the loop makes
  progress without a VBLANK: it ends on the load's own completion, not on a count of VBLANKs it waited for; (3) nothing
  the title keeps after the load depends on how many VBLANKs passed during it.
- **Limits.** It skips only the waits a package declares: a loading screen paced by another wait
  (`sceDisplayWaitVblankStartCB`, a semaphore its VBLANK handler signals, or a thread delay) is unchanged. It does
  not make a read faster. The section adds no code and changes no word when a package has no `ace_parts`, and with
  the key off the stock call runs.
- **Tier:** Ace (one title). **Default:** off, and in no graphics preset.
- **Measured (Hot Shots Tennis, UCUS98701, one declared wait, 60 FPS package, Vulkan GE, hidden window, Windows 11,
  other builds running on the machine), at the head with the shortest-delay skip and the pacing guard.** The title
  follows each file-binder open on its main thread with three passes of a fade step and a plain display wait; the
  open has completed before them. On a scripted 12,000-VBLANK route from boot through the menus, a match load and a
  rally, `load=fast` skipped 261 waits (87 opens). The longest run of consecutive logic updates with a skip was 2
  (`load_skip_max_run`), and the guard did not fire (`load_paced` false). Only the route's picture checkpoints were
  compared, and they stop at the match-type menu. Each was reached earlier, within its checkpoint's tolerance: the
  title screen at VBLANK 1,281 instead of 1,321 (40 VBLANKs, about 0.67 s sooner), the load dialog at 2,206 instead
  of 2,250, the main menu at 2,342 instead of 2,398 (56 VBLANKs, about 0.93 s), the single-player menu at 2,638
  instead of 2,686 and the match-type menu at 3,719 instead of 3,771 (52 VBLANKs, about 0.87 s). The match load and
  the rally were not compared by checkpoint. The fade step still runs three times per open, so each screen the route
  checks after a load shows the stock picture. The title's frame-pacing wait (its package's `vblank_wait_2_to_1`
  site) is not a load site and still paces every logic update.
- **Nothing worse (section 11.2, item 4):** the run above, which has not been reviewed.

#### 11.3.11. Stick Dead-Zone Remap (`stick`)

For a title whose stick reading ignores part of the stick's throw. *Hot Shots Tennis* (UCUS98701) centres each stick
byte `b` (0 to 255) as `x = b - (b > 128) - 127`, so 128 reads +1, 127 reads 0, 0 reads -127 and 255 reads +127. It
counts an axis only when `|x| >= 64`, and it moves the player by the direction of `(x, y)` scaled by `(m - 64) / 63`
with `m = max(|x|, |y|)`, nothing while `m <= 64`: a square dead zone of 64 counts, with 64 to 127 as its live range.
This reading is of the title's stick-reading function at `0x0001e268` in its `EBOOT.BIN`: it centres each axis as
`x = b - (b > 128) - 127`, treats `max(|x|, |y|) <= 64` (a magnitude of at most 64/127) as rest, and scales by `(m / 127 - 0.503937) / 0.496063`, which
is `(m - 64) / 63`. It comes from a decompilation of that function that is not yet byte-matched (a near miss), not from
a measurement. The host has its own dead zone (the input profile's per-axis `deadzone_inner`, 7849 of 32767 by
default, inside which the byte is 128, outside which the value is not rescaled), so a gamepad had to be pushed past
half its throw before the player moved. The remap maps the host's live range onto the game's: with the host's dead
zone smaller than the game's, the first live host count reaches the edge of the game's dead zone.

- **Status: guest-visible, not admitted under section 11.2.** The guest reads changed stick values. Its key, its
  library and per-title settings and this entry are in place (section 11.2, items 2, 3 and 6); the runs of item 4 do
  not exist.
- **Mechanism.** The dead zone is the title's own data: its public title manifest's optional
  `"input": {"analog_dead_zone": {"shape": "square", "counts": G}}` (`assets/title_manifest.schema.json`; `shape` is
  only `square`, `counts` an integer from 1 to 126), checked by `tools/title_manifest.py` and the native manifest
  parser alike and carried into the generated catalog as `NkTitleEntry.analog_dead_zone_counts` (0 when none is
  declared). An overlay manifest is checked the same way and carries its own value in its entry, as it carries every
  other field: nothing is merged from a public entry, so an overlay without the block has no dead zone and the line
  carries no `stick`. The player refuses an overlay for a disc the public catalog already names, so it cannot replace
  a public title's value; an overlay loaded with an override replaces the public entry whole. The runtime remaps the
  live host stick where the controller ring latches a sample in analog mode (`src/rt/hle_route.c`), before the sample
  is stored or recorded. `D` is the host's dead zone in centred counts: the larger of the X and Y axes'
  `deadzone_inner` from the active input profile through the host's own byte map, `round(deadzone_inner * 127 /
  32767)`, 30 by default, and 0 without an SDL3 presenter. That byte map (`nk_input_profile_axis_byte` in
  `src/core/nk_input_profile.h`, the one every module uses) is symmetric about 128: a host value `x` from 1 to 32767
  gives the byte `128 + round(x * 127 / 32767)` and `-x` gives 256 minus that, every value from -129 to 129 gives
  128, and -32768 alone gives 0. So with the default 7849 the first live value is 30 counts from rest on both sides: a push of 30 is still
  at `m = D` and reaches the game at `G - 1`, and both sides first move the player at 32 counts. A `D` below 0 or of
  127 or more reads as 0, and any `D` from 0 to 126 is used as it is, at or above `G` too. With `h = b - 128` per
  axis, clamped to -127..127, and `m = max(|hx|, |hy|)`:
  - `m = 0` (rest) leaves both bytes as they are, and an axis at rest keeps its byte;
  - past the host's dead zone, `m > D`: the target magnitude is `m' = G + (m - D) * (127 - G) / (127 - D)`, rounded down;
  - up to it, `0 < m <= D` (a source with less dead zone than the host's, such as the mouse): `m' = m * (G - 1) / D`,
    rounded down, still inside the game's dead zone;
  - both axes scale by `m' / m`, rounded to nearest, keep their signs (the direction is kept) and are clamped to 127,
    then go back to bytes through the exact inverse of the title's centring: `x >= 1` is `x + 128`, `x <= 0` is
    `x + 127`.

  So `m = 127` maps to 127 (bytes 0 and 255 are unchanged, and with them the keyboard's and the digital edges),
  `m = D` (for `D >= 1`) reaches the game at `G - 1`, and the game's movement scale becomes `(m - D) / (127 - D)`
  within one count. With `D < G` a push just past `D` reaches the game at `G` (scale 0). With `D >= G` the host has
  fewer live counts than the game, so the first one lands one slope step past the edge, at
  `G + floor((127 - G) / (127 - D))`: `G = 10` and `D = 30` give 9 at `m = 30` and 11 at `m = 31`; `G = 64` and
  `D = 100` give 63 at `m = 100` and 66 at `m = 101`.
  With `G = 64` and `D = 30`: `m` 0, 30, 31, 40, 64, 96 and 127 give the game 1 (rest, untouched), 63, 64,
  70, 86, 106 and 127, a scale of 0, 0, 0, 0.095, 0.349, 0.667 and 1.0 against the ideal 0, 0, 0.010, 0.103, 0.351,
  0.680 and 1.0. The curve is `ace_stick_remap` in `src/rt/ace.c`, a pure function.
- **Why square, not radial.** The title's own dead zone and scale use the Chebyshev magnitude `max(|x|, |y|)` against
  64, so the remap uses the same magnitude. A radial remap that put the host's dead-zone edge at radius `G` would
  leave a diagonal push there at about `(G / sqrt(2), G / sqrt(2))`, (45, 45) for `G = 64`, still inside the game's
  square dead zone, so diagonals would keep a dead band. With the host's dead zone smaller than the game's (`D < G`,
  the default), the Chebyshev remap puts the first live host push on the game's dead-zone edge in every direction;
  with `D >= G` it lands one slope step past the edge, as above. A per-axis remap, each axis on its own curve, would
  also fit the square dead zone and would not couple the axes, but it would bend the direction: (127, 40) would
  become (127, 70), and the title moves the player along the direction of `(x, y)`, so the player would go
  somewhere else. It is the faithful choice for this title's own dead-zone code.
- **Key.** `stick=<counts>` on the launch line (section 10.1), an optional key with the title's `G` as its value, 1 to
  126 in plain decimal: a line without it reads as off, any other value is refused, and `stick=<counts>` is refused
  unless the line carries `tier=ace`. The player has a library setting and a per-title setting, "Stick dead
  zone", each able to turn it off alone (section 11.2, item 2), off in a fresh file and in no graphics preset; the
  line carries `;stick=<counts>` only for an Ace launch with the part on of a title whose catalog entry declares a
  dead zone, so every other line is as it was. The runtime does not check the value against the title: a hand-written
  `SR_ACE` line with `stick=<counts>` applies that `G` to whatever title runs. The run names it (`ACE_MODE: stick remap <counts> (...)`, the
  report's `"stick": {"counts", "host_dead_zone", "samples_remapped"}`), and reports it unavailable when no live
  sample off rest was remapped by the end of the run. `samples_remapped` counts the live samples whose remapped stick
  a guest sample took, each once; a live stick that a route or a replay replaced is not one.
- **What it changes:** the left-stick bytes of every live host sample off rest that the guest latches in analog mode,
  and so how far the player moves for a given push, and which small pushes count in the title's menus. Because the
  remap scales both axes by one factor of the Chebyshev magnitude, it also changes two things a per-axis remap would
  not:
  - **A round host stick is pushed outward.** With `G = 64` and `D = 30`, the host diagonal (90, 90), about the full
    throw of a round gate, reaches the game as (102, 102), a Euclidean radius of about 144 counts. The game's scale
    there is `(102 - 64) / 63`, about 0.60 (0.41 without the remap), so a full host diagonal reaches only about 0.60
    of the game's full speed; only a host value of 127 on one axis reaches 1.0.
  - **Each axis's output depends on the other.** With `y` held at 40, `x` going from 40 to 127 takes `y`'s output
    from 70 down to 40 (with `x` at 40, 60, 90 and 127, the game reads `x` as 70, 83, 102 and 127 and `y` as 70, 55,
    45 and 40), so a
    per-axis test in the title, such as its `|x| >= 64` menu step, can switch off as the other axis is pushed further.

  Whether a PSP's own stick can produce such value pairs, such as (102, 102), is not measured.
- **What it never changes:** an Authentic run, an Enhanced run and an Ace run without the key latch the bytes the
  window gave, byte for byte. A sample in digital mode is not touched. A route's stick (`SR_PADSCRIPT`) and a
  replay's recorded sample (`SR_REPLAY`) are already the guest's bytes and pass through unchanged, so a replay, and
  a pad script while nobody moves the live stick, give the same samples with the item on or off (a route step that
  does not hold the stick lets the live stick through, and that is remapped); a recording made with it on records the remapped
  bytes, which its replay hands back as they are.
- **VRAM bytes:** unchanged by the item itself; the frames differ only where the game moves differently.
- **Readbacks:** unchanged by the item itself, as for VRAM.
- **Timing:** unchanged. The sample is latched at the same time; only its stick bytes differ. The VBLANK schedule,
  the GE timing model and the media clocks are unchanged.
- **I/O speed:** unchanged.
- **Tier:** Ace (one title). **Default:** off.
- **Nothing worse (section 11.2, item 4):** not shown. The tests are synthetic (`ace-selftest`'s stick cells,
  `hle-thread-selftest`'s latch cell, `gui-present-selftest`'s dead-zone cell, the player's
  `test_play_mode_stick_settings`, and the manifest tests).

#### 11.3.12. Higher-Precision Host Depth (`depth=32`, Not Yet Admitted)

The feature of section 10.20 (#2051). How it tests is described there; this entry is what the guest can observe.

- **Status: guest-visible, not admitted under section 11.2.** Each present commits the frame it shows to guest VRAM,
  so a frame whose z-fighting the key removed is the frame the guest keeps. Its key and this entry are in place
  (section 11.2, items 3 and 6), and so are the library and per-title settings of item 2: the player's **32-bit
  depth** part (section 10.20), off by default, whose launches carry the key. The runs of item 4 do not exist.
- **Key and off switch.** `depth=32` or `depth=off` on the launch line (section 10.1), an optional key; a line with
  any other value is refused, and the run is Authentic. `depth=off` and a line without the key are off. An authentic
  run has no line, so it never has the 32-bit buffer.
- **Never silent.** A run with it on prints `ACE_MODE: depth 32 (...)`, and `HOST_DEPTH: on (...)` when the renderer
  makes the buffer, or `ACE_MODE: depth unavailable (...)` when the device cannot.
- **What it changes:** the colour of pixels where two surfaces lie within one 16-bit depth step of each other, in the
  ways section 10.20 lists for each depth test: z-fighting surfaces show the nearer one, a draw that writes no depth
  with LEQUAL or GEQUAL can pass about a quarter step behind, and further on a steep surface, an EQUAL pass on a
  different surface can fail, and a coplanar surface that writes depth can speckle.
- **VRAM bytes:** the colour bytes of those pixels differ, in the frames a present commits. The depth bytes of 2D
  draws do not: the step stored at every pixel is the one the 16-bit buffer stores. Those of 3D draws can be some
  steps apart (section 10.20).
- **Readbacks:** a colour readback, save picture or screenshot that covers those pixels differs the same way, and so do a
  depth readback and depth read through guest memory where a 3D draw wrote it.
- **Timing:** unchanged. The GE timing model (`SR_GE_TIMING=1`) charges depth-tested spans whatever the host
  buffer's format. The larger buffer and its readbacks are host GPU time and memory (section 10.20).
- **I/O speed:** unchanged.
- **Tier:** Enhanced. **Default:** off, and in no graphics preset.
- **Nothing worse (section 11.2, item 4):** not shown. The tests are synthetic (`ace-selftest`, and
  `gpu-coherence-selftest`'s `host-depth`); no title has been run with it.

#### 11.3.13. Soft Shadows (`shadow=soft`, Not Yet Admitted)

The feature of section 10.23 (#1732). How it draws is described there; this entry is what the guest can observe.

- **Status: guest-visible, not admitted under section 11.2.** Each present commits the frame it shows to guest VRAM,
  so a frame drawn with a softened shadow is the frame the guest keeps. Its key, its library and per-title settings
  and this entry are in place (section 11.2, items 2, 3 and 6). Its declaration comes from the package's
  `ace_parts.soft_shadows` (section 9.8), which generated code passes to the runtime once at start. No title's
  package declares one yet, so every run with the part on reports it unavailable (`ACE_MODE: shadow unavailable
  (nothing declared: this build's package carries no ace_parts.soft_shadows textures)`), and the runs of item 4 do
  not exist.
- **Mechanism.** A one-level texture of at most 64 x 64 texels whose keyed digest the package declares is drawn from
  a 4x copy whose alpha edge is widened and smoothed (section 10.23), at every render scale, 1x included. The guest's
  texture, its CLUT and every other draw are unchanged.
- **Key and off switch.** `shadow=soft` or `shadow=off` on the launch line (section 10.1), an optional key: a line
  without it reads as off, `shadow=soft` is refused unless the line carries `tier=ace`, and any other value refuses
  the line. The player has a library setting and a per-title setting, "Soft shadows", each able to turn it off alone
  (section 11.2, item 2); an unknown value in a settings file reads as off. The line carries `;shadow=soft` only for an
  Ace launch with the part on, so every other line is as it was.
- **Never silent.** A run with it on prints `ACE_MODE: shadow soft (...)`, naming the committed frame as changed, and
  the renderer's `SOFT_SHADOWS: on` and `SOFT_SHADOWS: exit` lines. The report confirms the part on the first
  draw that binds a softened copy, and otherwise reports it unavailable with one of three reasons: nothing declared,
  the software renderer, or no declared texture drawn by the Vulkan GE renderer.
- **What it changes:** the pixels a declared texture covers, in the frame a present commits: around the shadow's rim,
  the stepped alpha becomes a smooth ramp. The interior and the clear surround keep their alpha (section 10.23). The
  copy's colour is interpolated bilinearly too, so a declared texture whose colour varies, drawn with a nearest
  filter, also changes inside its rim, where its colour steps between texels; a texture of one colour, such as a
  black blob, changes only at its rim.
- **VRAM bytes:** differ in those frames, at the pixels of draws that use a declared texture, where the softened rim
  blends differently from the stock one. Host memory holds the copy: at most 256 x 256 RGBA8888 texels (256 KiB) a
  texture, inside the scaled-copy budget.
- **Readbacks:** differ the same way, for a GE or display readback, save picture or screenshot that covers them, and
  for a render-to-texture pass that draws a declared texture. Texture readbacks are unchanged: the guest's texture is
  never written.
- **Timing:** differs in host time only. A candidate's digest is computed once per upload on the renderer thread, the
  thread the guest runs on, over at most 16 KiB of texels, and a match's copy is made and uploaded there the first
  time it is drawn. Not measured on a title. The GE timing model, the VBLANK schedule and the media clocks are
  unchanged.
- **I/O speed:** unchanged.
- **Package obligations.** The package declares only textures that are shadows: a texture drawn for anything else
  would be softened too. The published digest is keyed, so it names a texture without revealing it: the package
  publishes no size, palette or texel data. The edge width it declares is the width of the stock ramp, in source
  texels. The author finds each digest with `SR_ACE_SHADOW_CANDIDATES=1` (section 10.23), which changes nothing the
  guest observes: it only prints lines on stderr.
- **Limits.** It changes a shadow's edge, not its shape, position or the geometry it falls on. A shadow drawn as
  several textures, drawn with mip levels, larger than 64 x 64, or drawn by the software renderer is not softened.
  The digest is over the decoded texels, so a palette texture has one digest for each palette it is drawn with: a
  shadow whose palette the title animates needs a digest for each state, and a state left out is drawn stock. A
  change to how the renderer decodes a texture format (`ge_decode_tex_rgba`) changes the digests of every texture
  of that format, so a package's digests stop matching and the run reports no declared texture drawn.
  Real cast shadows are a separate, scene-level layer (section 10.23, "Next layer").
- **Tier:** Ace (one title). **Default:** off, and in no graphics preset.
- **Nothing worse (section 11.2, item 4):** not shown. The tests are synthetic.

#### 11.3.14. Smooth Lines (`lines=smooth`)

The feature of section 10.29 (#5871). How it draws is described there; this entry is what the guest can observe.

- **Status: guest-visible, admitted by the owner on 2026-12-24 as an opt-in part, before the runs of section 11.2,
  item 4.** Until those runs exist with Hot Shots Tennis and LittleBigPlanet, it stays off by default and in no graphics
  preset. Each present commits the frame it shows to guest VRAM, so a frame with a smoothed line is the frame the guest
  keeps. Its key, its library and per-title settings and this entry are in place (items 2, 3 and 6). It is not a
  render-scale change under section 11.1: a strip does not move the picture toward the 1x picture.
- **Key and off switch.** `lines=smooth` or `lines=off` on the launch line (section 10.1), an optional key: a line
  without it reads as off, `lines=smooth` is refused unless the line carries `tier=ace`, and any other value refuses the
  line. The player has a library setting and a per-title setting, "Smooth lines" (`"lines"`), each able to turn it off
  alone; an unknown value in a settings file reads as off. The line carries `;lines=smooth` only for an Ace launch with the
  part on. A game built before the key would refuse the whole line, so the player leaves the key out for it and says so.
- **Never silent.** A run with it on prints `ACE_MODE: lines smooth (...)`, naming the committed frame as changed, and the
  report carries `lines`. A run at 1x, or without the Vulkan renderer, reports it unavailable with the reason.
- **What it changes:** the pixels of sloped lines, and those beside them, in the frame a present commits at a render scale
  above 1x, and the depth those pixels hold. Section 10.29 lists the lines it leaves alone.
- **VRAM bytes:** differ in those frames, colour and depth, at and beside those lines. At 1x nothing differs.
- **Readbacks:** differ the same way, for a GE or display readback, save picture or screenshot that covers them, and for a
  render-to-texture pass that draws a sloped line. A readback keeps the top-left device pixel of each guest pixel, so a
  guest pixel the strip only partly covers can hold the line or what is under it.
- **Timing:** differs in host time only (section 10.29, "Cost"). Not measured on a title. The GE timing model, the VBLANK
  schedule and the media clocks are unchanged.
- **I/O speed:** unchanged.
- **Tier:** Ace. **Default:** off, and in no graphics preset.
- **Nothing worse (section 11.2, item 4):** not shown yet. The tests are synthetic; no title has been run with it.

#### 11.3.15. File Patches (`files=patch`, Not Yet Admitted)

The feature of section 9.6.1 (#3392). How a package is made and checked is described there; this entry is what the
guest can observe.

- **Status: Experimental, not admitted under section 11.2.** Maintainer decision of 2026-12-07 on
  [#3392](https://github.com/Jstar269/nakagawa-recomp/issues/3392): it ships as Experimental, for local packages
  first. Owed: a library and a per-title setting (section 11.2, item 2) and the runs of item 4.
- **Key and off switch.** `files=patch` or `files=off` on the launch line (section 10.1), an optional key: a line
  without it reads as off, `files=patch` is refused unless the line carries `tier=ace`, and any other value refuses the
  line. It is independent of 60 FPS game logic. No launcher writes it yet.
- **Never silent.** A run with it on prints `ACE_MODE: files patch (...)` and `FILE_PATCH: <n> disc file(s) patched in
  <n> place(s)`. With a build whose package patches nothing, the part is reported unavailable. A patch that cannot be
  applied stops the run (section 9.6.1).
- **What it changes:** the bytes the guest reads at the declared offsets of the declared files, and whatever the game
  makes of them.
- **VRAM bytes and readbacks:** not changed by the runtime; they differ where the game draws what it read.
- **Timing:** the modelled drive time, asynchronous completion and media clocks are unchanged. Host time at start
  grows by one read of each patched file, before the guest runs. A game that reads other text may take other paths.
- **I/O speed:** unchanged in guest time.
- **Tier:** Ace (one title). **Default:** off, and in no graphics preset.
- **Nothing worse (section 11.2, item 4):** not shown. The tests are synthetic: `hle-thread-selftest` compares every
  read near each edge with a file patched whole, by descriptor and by raw sector, and checks each refusal;
  `test_enhancement_package` checks the package, the payload rule and the generated tables; and
  `test_native_driver_hardening` checks that a refused patch ends the run before the guest starts.

#### 11.3.16. Media Hold (`hold_during_media`, Not Yet Admitted)

- **Status.** Guest-visible timing, not implemented or admitted under section 11.2. The maintainer accepted the design
  ([#3396](https://github.com/Jstar269/Nakagawa-Recomp/issues/3396)). Implementation waits for a game that
  needs it. The validator still refuses the field (section 6). The idea comes from Lord of Apocalypse Recompiled
  (GPL-3.0-or-later). The decoder activity rule is project-authored. No code is imported.

The rest of this entry specifies future work.

- **Declaration.** An optional boolean `hold_during_media` at the root of a version 1
  `timing_frame_presentation` package defaults to `false`. Reject other types and the field in any other
  category or format. Version 2 uses `wait_interval` and its own boundaries (section 9.11). Require `true`
  and the `media_hold` capability together or neither. With `true`, require an `update_boundary` and at least
  one `vblank_wait_2_to_1` site. Allow data sites, data files and publication (section 5.1). Include the
  declared field in the declaration digest and AOT cache key.
- **Tier and switch.** Ace, off by default. Use the title's "60 FPS game logic" switch, including the session
  rules of section 11.3.2. This shares that section's limit under section 11.2, item 2. There is no separate
  player key. Authentic always disables it. Only `SR_EXPERIMENTAL_60HZ=1` with the flag true can enable a hold.
  For comparisons, `SR_ENHANCEMENT_MEDIA_HOLD=0` disables just the hold. Unset or `1` follows the declaration.
  Treat any other value as `0`.
- **Authentic stays byte-identical.** Without `--enhancement-package`, keep the generated C and cache key
  unchanged. An absent or false flag must leave the package's generated C byte-identical. With 60 FPS logic
  off, run every timing site on its stock path and never query decoder activity.
- **Media is live** if any decoder accepted a video access unit or wrote a picture for the guest fewer than
  `SR_MEDIA_HOLD_VBLANKS` (16) guest VBLANKs ago. Use one provisional window until measured on two titles.
  Observe successful backend submissions in both `pump_program_stream` and `sr_h264_submit_au_timed`, and
  picture output from `sr_h264_frame_ex` in `src/rt/h264_null.c`. Feeding stream bytes alone need not submit
  a unit. Idle contexts, failed calls and empty output do not count. Preserve all results and errors.
  This covers HLE `sceMpeg` and `scePsmfPlayer` as well as game modules that call `sceVideocodecDecode`
  and bypass the high-level handlers.
- **At the boundary.** Sample once at `update_boundary` and keep that answer through the update's last wait.
  Start at the first boundary with recent activity. Release at the first boundary with none. The first picture
  can be one VBLANK short. Only `vblank_wait_2_to_1` sites take their stock path while held. Advance
  `nk_enhancement_updates` by one on every update. Keep all gates, phase rules, scaling, stores, data and
  launches in their 60 Hz form. A linked `vblank_wait_test_first` pre-test must respect the same bound as
  the compare it tests (section 11.3.2.8), or it could leave the loop after one VBLANK.
- **Guest registers and memory.** The pacing instruction uses its stock immediate 2 in place of 1. Its result
  and the path the game takes can differ. The hold itself writes no guest memory.
- **VRAM bytes and readbacks.** No direct change. What the game draws can change with the timing.
- **Timing.** The target wait is two guest VBLANKs per update instead of one (about 30 updates a second at
  normal speed). The game can see the extra time in the VBLANK count, system time and RTC. Overruns still
  cost time. The VBLANK schedule and clock rates stay the same. At that rate rescaled logic runs at half
  speed. This includes a menu if a movie plays in its background.
- **I/O speed and audio.** Drive speed, media clocks, audio sample rate, blocking audio calls and SAS grain
  size stay unchanged. Sound sequenced by rescaled logic can play at half tempo.
- **Late pad sampling.** Drop held updates from the `pad=late` plan as for a pause (section 11.3.9).
- **Replays and saves.** With the same settings (section 9.5), replay from boot must rebuild the last activity
  VBLANK, the saved answer and the update count from guest calls without new recording events. This includes
  replay-based saves. Direct saves currently refuse active timing packages (`src/rt/state_direct.c`). They
  would need to export and restore all three.
- **Never silent.** At startup report `ENHANCEMENT_MEDIA_HOLD: declared (window 16 vblanks)` for a declaration
  of `true`. Log the first 16 switches (`on at update <n> vblank <v>`, `off at update <n> vblank <v> after
  <k> updates`), then one notice that later switches are omitted. Record every switch in the flight recorder.
  At exit print `ENHANCEMENT_MEDIA_HOLD_REPORT: episodes=<e> held_updates=<u> longest=<m>` with lengths in
  updates. Keep the evidence checks of section 11.2, item 6.
- **Slowdown.** Exclude each window of 60 guest VBLANKs containing a held update from the slowdown check
  (section 9.5, item 4). Clear the slow streak and red warning as for an idle window. Show
  `60 FPS logic: held for a movie` on the F3 HUD during a hold. Have `--compare-rates` (section 9.7)
  distinguish held phases from `SLOWED` and keep reporting actual rates.
- **To the player.** Add this line by "60 FPS game logic" only for a package with the flag on.
  "Movies play at their usual speed. The game runs at about 30 updates a second while they play."
- **Package obligations.** Show that the paced loop decodes once per update and no site gates or rescales
  the movie path itself. A movie with its own clock needs no hold. Name the logic that slows during movies
  in the title's section 9.10 entry. LittleBigPlanet has no `vblank_wait_2_to_1` site and keeps its own movie
  rules (section 9.10.2).
- **Evidence before a title ships.** Run the tests below. Run a private movie route in Authentic, with
  60 FPS logic and the hold on, then with 60 FPS logic and `SR_ENHANCEMENT_MEDIA_HOLD=0`. Require duration within one
  stock frame of Authentic with the hold on, one episode per movie, none elsewhere and release within
  18 VBLANKs of the last picture. Use `SR_MPEGLOG` with decoder event VBLANKs to show that the largest gap
  during playback is below 16. These comparisons are non-authentic evidence (section 3). The "nothing worse"
  checks of section 11.2, item 4 remain due.

**Tests owed with the code** (synthetic fixtures only)

1. Use a native stub decoder. Check idle, create, start, stop and delete without input, refused submits,
   partial input and zero or failed output. Test each activity source alone, the union of two decoders,
   live at age 15 and expired at 16.
2. Test every declaration refusal and valid packages with and without data. Check schema, publication,
   audit, digest and cache key.
3. Pin generated C and the cache key for Authentic. Pin the old C for an absent or false field. With the
   timing toggle off, compare guest output byte for byte with Authentic. Check that disabled runs never
   query the predicate and that the comparison switch leaves other rewrites active.
4. Compile and run a boundary, wait, gate and value site. Flip activity mid-update in both directions.
   Check the wait immediate changes only at boundaries (1, 2, 1), including the pre-test. Compare the count
   and the fixture's gated and scaled state after every update with an unheld run.
5. Four held windows at 30 updates each must raise no `ENHANCEMENT_LOGIC_SLOWED`. Four unheld windows at
   that rate must still warn. Check the HUD, player line, late pad plan, rate report, switch log and totals.
6. Record and replay across a hold with `SR_DETERMINISTIC_CLOCK=1`. Compare switches and checkpoints.

#### 11.3.17. Light for Every Pixel (`light=pixel`, Not Yet Admitted)

The feature of section 10.30 ([#6401](https://github.com/Jstar269/nakagawa-recomp/issues/6401)). How it draws is described
there; this entry is what the guest can observe.

- **Status: guest-visible, not yet admitted.** It is off by default and in no graphics preset. The runs of section 11.2,
  item 4, do not exist yet. Each present commits the frame it shows to guest VRAM, so a frame with this light is the frame
  the guest keeps. Its key, its library and per-title settings and this entry are in place (items 2, 3 and 6).
- **Key and off switch.** `light=pixel` or `light=off` on the launch line (section 10.1), an optional key in an Enhanced or
  an Ace line: a line without it reads as off, and any other value refuses the line. The player has a library setting and a
  per-title setting, "Smooth light" (`"light"`), each able to turn it off alone; an unknown value in a settings file reads as
  off. A game built before the key would refuse the whole line, so the player leaves the key out for it and says so.
- **Never silent.** A run with it on prints `ACE_MODE: light pixel (...)`, naming the committed frame as changed, and the
  report carries `light`. A run without the Vulkan renderer, or on a card that cannot make what it needs, reports it
  unavailable with the reason.
- **What it changes:** the colours of the triangles that section 10.30 lights, in every frame, at every render scale. Their
  shape, depth, alpha and stencil are unchanged.
- **VRAM bytes:** differ in colour where those triangles are seen. Alpha and depth do not differ. A draw that blends over
  such a pixel, or uses the frame as a texture, carries the difference on.
- **Readbacks:** differ the same way, for a GE or display readback, save picture or screenshot that covers them.
- **Timing:** differs in host time only (section 10.30, "Cost"). Not measured on a title. The GE timing model, the VBLANK
  schedule and the media clocks are unchanged.
- **I/O speed:** unchanged.
- **Tier:** Enhanced, for every game. **Default:** off, and in no graphics preset.
- **Nothing worse (section 11.2, item 4):** not shown yet. The tests are synthetic; no title has been run with it.
