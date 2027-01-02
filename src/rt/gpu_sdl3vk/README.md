# SDL3 + Vulkan GPU renderer

GPU renderer for the recompiled runtime. It replaces the Win32/GDI presentation path and, with
`SR_GPU_GE=1` (which the player sets for every launch), the software GE rasterizer in `src/rt/ge.c`,
which stays as the fallback. Built from scratch in this
directory — it is the project's own Vulkan backend and does **not** reuse PPSSPP's GPU. (An
earlier PPSSPP-GPU bridge under `src/rt/gpu_vk/` was a frozen experiment and has been removed.)

> **AI disclosure:** this renderer was written with substantial assistance from an LLM
> (Anthropic Claude). It is an original implementation, but it reproduces PSP/GE pixel
> semantics derived from PPSSPP's software renderer (through `ge.c`), so the renderer itself
> (`ge_gpu.c`, `sdl3vk.c`, their headers and selftests) is GPL-2.0-or-later. The presentation and
> enhancement passes beside it (`ace_*`, `anime4k_*`, `fsr1_*`, `fsr3*`, `glyph_*`, `tex_scale*`,
> `tex_mips*`, `pipeline_cache*`) are GPL-3.0-or-later, and the FSR 3 passes also carry AMD's MIT
> notice; each file's SPDX line is authoritative.
> See [`../../../NOTICE.md`](../../../NOTICE.md). Treat "faithfulness" claims below as
> intent, not an audited guarantee.

## Why this shape

The software GE in `ge.c` is now the reference-correct implementation (clipping, PSP
primitive acceptance, strip cull parity, depth semantics — all validated against PPSSPP's
software renderer and in-game). The GPU renderer is introduced *under* it in phases, so at
every step there is a known-good fallback and an A/B comparison target. `ge.c` stays the
arbiter of GE semantics; this backend starts as a presenter and absorbs stages of the
pipeline one at a time.

## Build / toolchain

- SDL3 (`mingw-w64-ucrt-x86_64-sdl3`) and Vulkan headers + loader
  (`mingw-w64-ucrt-x86_64-vulkan-headers`, `-vulkan-loader`) from MSYS2 UCRT64.
  Use the versions resolved by the supported setup; do not treat a local package version as a
  repository compatibility promise. Link: `-lSDL3 -lvulkan-1`. Deploy `SDL3.dll` beside the exe.
- Shader compiler for Phase 1+: `glslc` from the current Vulkan SDK's `Bin` directory; it is only
  needed when regenerating the checked-in shader headers.
- Built into the game exe by the top-level `Makefile` (the runtime always links this SDL3 +
  Vulkan backend; `-DSR_SDL3VK`). Inside that build, `SR_VIDEO=gdi` falls back to the classic
  Win32/GDI window at runtime.

## Phases

### Phase 0 — presentation (DONE, this directory)

SDL3 window + Vulkan instance/device/swapchain. The software GE keeps rasterizing into
guest VRAM; `gui_present` converts the flipped framebuffer to BGRA once (same loop as the
GDI path) and `sdl3vk_present_rgba()` uploads + blits it to the swapchain (FIFO/vsync,
aspect-correct letterbox). Input moves to SDL3 (keyboard + SDL_Gamepad, same PSP-bit
mapping as gui.c). Deliverable: pixel-identical output to the GDI build at lower CPU cost,
resizable window, fullscreen-capable.

Device choice (#3187): among the first 16 physical devices the instance lists, those with a
graphics queue that can present to the window are candidates. A discrete GPU wins, then an
integrated GPU, a virtual GPU, any other type, and last a CPU (software) implementation such
as llvmpipe, lavapipe or SwiftShader; devices of equal rank keep the loader's order. There is
no device override setting. Init logs `sdl3vk: device <n> of <count> presentable: <type>`
before `sdl3vk: using <name>`.

### Phase 1 — GE draw capture → Vulkan rasterization (DONE, `ge_gpu.c`)

Enabled with `SR_GPU_GE=1`. Implementation:

- Capture seam: runtime hooks (`GeGpuHooks` in `src/rt/ge_shared.h`, registered via
  `ge_set_gpu_hooks`) at the top of `raster_tri` and `fill_sprite`. ge.c still does
  vertex decode, T&L, near-clipping, primitive acceptance and cull-order reordering;
  the backend receives finished screen-space primitives. The GDI build registers
  nothing and is bit-identical to before.
- Vulkan side: 512x272 RGBA8 + D16 offscreen target, classic render pass (LOAD/STORE),
  one uber fragment shader (`shaders/psp.frag`: texfunc 0-7 + RGBA/double bits, alpha
  test, fog, minz/maxz discard, clear mode; [special pipelines](#special-pipelines) take the choices out of it), pipelines cached per
  blend/depth/cull/write-mask key, dynamic viewport/scissor/blend-constants, vertices
  pre-snapped to the 28.4 grid. The first vertex carries the texture planes at 1x.
- Targets at different addresses may share guest bytes. At most one of them owes a byte to guest VRAM, and
  among the colour targets it holds the newest pixels there (#3972). `vram_box_settle` asks who that is
  before a box is drawn over, copied by a block transfer or shown, and writes that target back (#5936).
  When colour and depth share bytes, the older writes go to VRAM first (#6176). Before a depth buffer
  is reused, it takes any colour written there since its last use. Before drawing colour, showing a
  picture or copying a block, the renderer submits queued depth draws over those bytes and writes back
  the depth it still owes. Pictures that share those blocks take the updated bytes from VRAM. The
  `overlap-order` cell of `gpu-coherence-selftest` compares such orders with `ge.c`, and `overlap-plain`
  checks that frames without overlaps cost no more write-backs, submits or waits.
- **Guest VRAM stays authoritative**: at every flush point (GE list END, framebuffer
  retarget, texture-from-VRAM, CLUT-from-VRAM, present, software fallback) the target
  is rendered and written back to guest VRAM + the software z-buffer in the native
  format (16-bit round trip is lossless). Lines and points with mip levels and lines
  textured from their own framebuffer flush and fall back to the software rasterizer
  in order. Presentation/snapshot code is unchanged.
- A target is known by its address. When the GE draws at that address with another stride or format,
  as a glow pass draws its smaller 8888 copies over the 5650 back buffer several times a frame, the
  target is written back to guest VRAM, keeps its image and every Vulkan object made for it, and is
  seeded from guest VRAM at the new stride and format: what a new target there would hold (#3288).
  Freeing it and making another drained the device and made those objects again each time. The
  `target-rekey` cell of `gpu-coherence-selftest` checks guest VRAM and every device pixel on both
  sides of each change, at render scales 1, 2 and 4 and with the twin, and that no target is made.
- The renderer holds 16 targets (`MAX_TGT`). A title that draws to more evicts the least recently used
  one the same way (#3752): it is written back when its pixels are newer than guest VRAM, and its slot,
  with its image and Vulkan objects, takes the new address and is seeded from guest VRAM. Nothing drains
  the GPU, because the seed is recorded on the queue after all earlier work that uses the image. The
  write-back itself still waits for its copy. A framebuffer a target gives up for another depth surface
  is destroyed once the GPU has finished with it. The `tile-chain-evict`, `tile-chain-evict-depths` and
  `target-evict-source` cells check the pixels, and that no target is made and no wait retires an object;
  `fb-retire-full` replaces framebuffers until their list is full. The slot keeps its last depth surface
  for its framebuffers, but Ace smooth motion gets no depth for the new address until a draw there.
- A draw past the colour or depth stride uses the next rows of that buffer (`y * stride + x`,
  PSP-GE-RASTER-002 and -004). The primitive hooks hand those draws to `ge.c` (`wide_stride`).
  An open scissor alone keeps the draw on the GPU. Colour stops at the end of VRAM.
  The ordinary raster limit is still column 511. The records do not settle later columns.
- A target's rows may be wider than its image, up to 1024 pixels (#3287). The image holds the first 512
  pixels of each row, and the rest of the row stays in guest VRAM alone, where another buffer of the
  same stride may stand beside it. A wider stride stays on `ge.c`, and so does a depth stride (`zbw`, or
  the colour stride when `zbw` is 0) above 512, which no depth surface holds (`wide_stride`).
  `wide-stride` in `gpu-coherence-selftest` compares the whole span. A draw under a drawing region that
  does not start at 0 (REGION1, #5717) stays on `ge.c` too, and counts as `wide_stride`: some of its
  pixels land past the end of their row.
- A framebuffer in main RAM is a target too (#3286), but only inside one `ge_run_list`. The guest's loads
  and stores of main RAM call no hook, and no guest code runs inside a run, so the run's end writes every
  RAM target back and gives it up (`hook_ram_release`), and the next run that draws there seeds it from
  guest memory again: one upload and one readback a run, however many primitives it draws. Inside the run
  a draw may bind its image as a texture if every texel lies in the image, once any texel another RAM target
  drew is written back and copied into it, and with a buffer width of 0 only if the texture is as wide as
  the stride, because `ge.c` then reads rows of the texture's own width (a VRAM target's bind has none of
  these rules), and any other read of its bytes by the GE (a decoded texture, vertices, indices, a palette,
  list words) has them written back first (`hook_ram_prepare`, by the span in `g_ge_ram_lo` and
  `g_ge_ram_hi`). A framebuffer whose 272 rows leave main RAM stays on `ge.c` (`ram_fb`), and so does a draw
  into one that textures, at any level, from rows of it inside the scissor, where `ge.c` samples pixels the
  same draw has stored. A blend into an 8888 RAM framebuffer that fixed function can express uses the
  fixed-function blend where one in VRAM does (`blend_exact`), so guest memory may then differ from `ge.c`'s by up
  to 2 a colour channel for each blend over a pixel (the bound below), never in alpha. `ram-target` in
  `gpu-coherence-selftest` compares guest memory at each run's end, and holds its blended 8888 cell to that bound.
- A write mask that keeps some bits of a channel and writes others (#3294) is applied in
  `psp.frag`, as the last step of the pixel, from the destination it reads (`BL_WMASK`); the
  Vulkan colour write mask takes the channels that are kept or written whole, judged on the bits
  the framebuffer format stores. Blended primitives of such a state split where they meet on the
  snapshot path; unblended ones share a batch, because none of them changes a kept bit.
  Under such a mask the texture function runs in `ge.c`'s integers, because a colour one step away
  before the merge can differ in the highest bit the mask lets through. The `write-mask` cell of
  `gpu-coherence-selftest` compares it with `ge.c` bit for bit, for flat colours and for every
  texture function over a flat colour and a nearest-filtered texture. A linear-filtered or mipmapped
  texel, an interpolated vertex colour and a fog factor can still be a step away, and the mask can
  then show that as a larger difference.
- At 1x triangles transformed on the CPU use the same integer texture planes as `ge.c`, within the range that
  `ge_uvq_measured` in `ge_shared.h` allows. A textured draw keeps ge.c's T&L there, because the planes need a
  triangle's three corners. The steps round down to 1/1024. At each pixel `planes16` uses the 128 pieces
  of `ge_corner_rw` and cuts the product towards zero to a sixteenth of a texel before filtering
  (PSP-GE-EXACT-009, PSP-GE-EXACT-007). When every corner has 1/w = 1 the lookup is skipped.
  The table is for 1x only. Higher scales keep floating-point interpolation.
  At 1x the nearest 2D pictures in #6244 use the PSP's texel edges even a quarter of a pixel off the grid. Half a
  pixel off isn't measured and keeps the plain pixel-centre rule.
  A nonzero region start still sends the draw to `ge.c`.
  A smooth colour can differ by one because the software renderer rounds its steps down to 1/1024.
- A smooth vertex colour is cut to whole steps, as `ge.c` and a PSP cut it, where `psp_exact(scale)` says so: in Authentic always, in
  Enhanced at 1x. In Enhanced above 1x it is not cut, because a texture function that doubles the colour would show every other step
  alone (`vertex-colour`, `colour-modes`).
- Ordered dithering is reproduced: `psp.frag` adds the GE's 4x4 matrix (the `dith` push
  constant, enabled by flag bit 512) at the guest pixel position, after the shader blend and
  before the 16-bit store quantization, as `ge.c` does. Fixed-function
  blends differ from the software blender's truncating integer products by at most 2 LSB
  (analytic bound: truncation of two products plus round-to-nearest). Shader blends are
  bit-exact to `ge.c` for non-overlapping primitives. Measured by the
  `gpu-coherence-selftest` blend-parity matrix (968 factor/equation states on synthetic
  draws). In Authentic on the interlock path below, sums and differences on an 8888 target blend in
  the shader too (`blend_exact`): the PSP cuts each product before it adds. Overlapping primitives inside one batch (#2109) depend on the destination-read
  path below.
- Destination reads (shader blends and the stencil test, #2109). On the snapshot path every
  primitive of a batch reads one copy of the target taken before the batch, so a primitive
  drawn over an earlier one of the same batch blends against the pre-batch pixels, not
  against what that primitive stored. A stencil state that reads its own writes therefore
  starts a new batch, with a new copy, wherever a primitive's box meets the earlier ones. A
  write-once stencil state is the exception (`stencil_write_once`: the first fragment to pass
  at a pixel stores a stencil that rejects every later one, with no depth write that could
  change which fragment passes): the pixel is that one fragment over the pre-batch
  destination, so its primitives share the batch, drawn last to first, and match `ge.c` with
  one copy. Points that read the destination share a batch until one lands on a guest pixel
  an earlier point of the batch drew; that point opens the next batch, with a new copy
  (`point_batch_place`), so points match `ge.c` on this path too. A copy takes the whole target,
  or, when the snapshot already holds the target, only the rows drawn into since, each row whole
  (#3552): the validation layer's synchronization validation tracks a narrower region as one range
  per row and carries those ranges into every later render pass of the command buffer.
  On the interlock path (`VK_EXT_fragment_shader_interlock`
  with `fragmentShaderPixelInterlock` and `fragmentStoresAndAtomics`) such batches run
  `psp_frag_rmw.inc`, `psp.frag` built with `-DSR_DST_INTERLOCK` and optimised (`-O`): NVIDIA's compiler
  (driver 621.47) now and then crashed while it built the unoptimised one (#6291). A fragment that is
  still there after the alpha and color tests loads the target as a storage image, blends where the
  state asks for it, and stores what the tests allow, all inside a pixel-ordered interlock, so
  overlapping primitives match `ge.c`, and a stencil state that reads its own writes keeps its
  overlapping primitives in one batch (#3244; a depth-blind pair still splits, and a list that
  also holds a batch the interlock refuses records the two in separate ops). These batches
  record in a depth-only render pass with the colour image in `GENERAL`. The other batches of the op keep the fixed-function pass, with
  a barrier at each switch, and the op takes no snapshot copy. The variant tests depth early.
  A run of these batches that holds one that writes depth and may still kill a fragment in the
  shader (the alpha test, the color test, the transform-mode depth range when it is narrower
  than 0–65535, a fragment outside its clipped triangle, or a stencil-fail KEEP) tests and writes depth in the shader instead, inside the
  interlock and after those kills: the run's box of the D16 depth image is copied into a storage
  buffer before its pass and back after it, bit for bit, and its pipelines test no depth. With
  depth=32 (#2051) the depth image is D32, which that copy does not pack, so such an op keeps
  the snapshot path. An op
  keeps the snapshot path when its destination-reading batch textures from its own target (the
  destination copy is its texture), and every op into a widescreen wing canvas does (it has no
  RMW objects). The host twin (#2050) does not change the path: the image is drawn as in a
  twin-off run, and the twin's pass of an interlock op records the same runs into the twin, which
  it loads and stores as a storage image in place of the twin snapshot. The `submit-batch` and
  `gpu-timestamps` cells hold the
  snapshot path on every device, since they count and time snapshot copies. The interlock path is
  taken where the device has it; `SR_GPU_DST_READ` forces a path. On the snapshot path the
  device, images, render passes and default shader are made exactly as before. The
  `gpu-coherence-selftest` dst-read cells check both paths against `ge.c`.
- Source-premultiplied states (src factor 2·α or 1−2α with a dst factor that reads the
  source colour, and min/max with those src factors) go through the shader or drop the
  premultiply, because fixed-function blending would otherwise read the premultiplied
  colour that `ge.c` never uses.
- The R6 colour product in `ge_raster_ref.c` (SPEC_ASSUMPTION until the #343 P8/P9 oracle
  cells run) is not the software blender's product. On the same synthetic draws both the
  GPU and `ge.c` differ from R6 by at most 2 LSB, so R6 is not a parity target until a
  hardware cell settles which product the PSP uses.
- A/B harness: run twice with `SR_FBSNAP=1` (once `SR_GPU_GE=0`), then
  `python tools/ppmdiff.py dirA dirB`. Title/menu sequence matches pixel-exactly
  except dithering. Measured GE cost on the intro: ~1700ms/60-frames software →
  ~330ms/60-frames GPU (~5x).

### Phase 2 — textures on GPU (DONE, folded into Phase 1)

- Texture cache keyed by (addr, fmt, dims, bufw, swizzle, wrap, filter) + a sparse FNV
  content hash (CLUT RAM + format word included for CLUT4/CLUT8). Decode goes through
  `ge_decode_tex_rgba()` in ge.c — the exact software sampler path — so swizzle/CLUT
  behaviour is reference-correct by construction. 1024 entries (`MAX_TEX`); when the cache is
  full, `tex_evict_lru` evicts the 8 least recently used (`TEX_EVICT_STEP`), oldest first, and
  destroys them once the GPU has finished with them. Destroying a texture blocks the thread that
  runs the game's threads, so at most 8 go at one draw (#1296). Up to 64 (`TEX_RETIRE_MAX`)
  can wait for the GPU; the recording that holds back half of them is submitted early, so an
  eviction seldom waits.
- Invalidation is the content hash ("hash on use", PPSSPP-style). Render-to-texture
  works because texturing from VRAM forces a flush+writeback first, then the hash
  sees the new pixels.
- The hash samples 65 places. A guest may rewrite a main-RAM texture between them through the
  uncached address, with no cache call (#5676), so `tex_source_rewritten` compares the whole
  source with the kept copy (or its full hash when there is no copy) at a texture's first use in each
  run of the GE, before which the guest may have written it. No bound on the bytes a frame compares: with
  one, what is drawn last, the text and the menus, showed late, or on a still screen never.
  `tex_check_due` alone decides when a comparison is due. When a PSP shows such a rewrite, given the
  GE's own texture cache, is not measured.

- The automatic and slope modes' mip level is picked in `psp.frag`. A triangle takes one level for
  each span of 4 pixels in a row, from the span's reference pixel, as `ge.c` does
  (`raster_tri_lod_span`, `PSP-GE-MIP-001`, #5779): `hook_tri` puts the triangle's other two
  positions and its texture gradient in the vertex field the edge clamp leaves free
  (`tri_lod_box`), and the shader finds the reference pixel and its 1/w from them, not from screen
  derivatives. Above 1x the spans are still 4 PSP pixels wide, with the 1x picture's coverage; each
  device row reads 1/w at its own height. GPU T&L declines such a draw, because its vertex shader
  sees one vertex at a time. `mip-span` in `gpu-coherence-selftest` compares the levels with `ge.c`.

- A projected texture coordinate (texture map mode 1) is divided by its q at every pixel (#5673). `ge.c`
  hands over s, t and q undivided (`GeVtx.proj`, `rq`), and `hook_tri` puts q/w where the shader expects
  1/w. Where q is zero or below, a PSP shows the texture's last texel (public pspautotests recording, not
  a measurement of this project): a triangle all behind the projection gets that texel here, and one that
  q = 0 crosses goes to `ge.c` for the `texture` reason, as does a slope level of detail, which reads 1/w.
- A side declared larger than 512 (up to 32768) decodes its first 512 texels, and the coordinates follow
  the declared size (`ge_tex_fetch_size`, #5675): a clamped axis repeats texel 511, as a PSP does in the
  public pspautotests recording. The [four PS3 HD editions](../../../docs/YOUR_OWN_GAMES.md#ps3-hd-editions)
  that double 16-bit texture coordinates fetch up to 1024 texels per axis (#6283). Both renderers use
  the same vertex decoder. HD draws with a colour test on a larger texture or a mip chain that needs
  a sheet use `ge.c`, because those shader paths still wrap at 512.
- A PSP texture gives every mip level a size of its own, and may have more levels than halving gives. Vulkan's
  chain can't hold such a texture, or one with mip levels and a side above 512, so its levels lie side by
  side in one image (`tex_sheet_upload`, #6074). A first row holds each level's declared size and first column.
  `psp.frag` (`sheet_level`) picks the level as for any other texture, reads single texels and filters them
  in whole numbers, as `ge.c` does. It takes one binding like any texture, and at most 4096 x 513 texels,
  which every Vulkan device holds. Texture packs, scaled copies and host-built chains leave it alone, as
  they do every texture with mip levels, and anisotropic filtering has no sampler to apply to. `mip-sheet` in
  `gpu-coherence-selftest` compares sizes, wraps, filters, modes and formats with `ge.c`. A chain that
  halves is sampled as before.

### Phase 3 — full GE on GPU / cleanup

- T&L in the vertex shader (#318), opt-in with `SR_GPU_TNL=1`. ge.c decodes the vertices of a
  transform-mode triangle draw (morphing included) and hands them, with the draw's matrices,
  fog and light constants, to `hook_tnl_prim`; `shaders/psp_tnl.vert` then skins, transforms,
  fogs, lights and projects them. ge.c offers a
  draw only when a clip-space bound shows that no vertex is clipped, dropped or non-finite, and
  only in states the shader repeats exactly: texture map mode 0, gouraud shading, no clear mode, every
  float input zero or of magnitude 2^-40..2^40. The shader evaluates ge.c's arithmetic in C's
  order with `precise` (Vulkan rounds add and multiply correctly; the reference has no fused
  multiply-add) and divides and takes square roots exactly in integer arithmetic, subnormal
  operands included, so its vertices reach the rasterizer with the bits the CPU T&L gives them.
  Intermediate values can be subnormal even with every input in range (the squared length of
  a small transformed normal), and the CPU keeps them, so the shader declares DenormPreserve:
  the stage runs only on a device that enables `VK_KHR_shader_float_controls` with
  `shaderDenormPreserveFloat32`. On other devices, NVIDIA's among them, ge.c keeps T&L and
  `SR_GPU_TNL=1` says so once. Everything else, and a draw the fragment state sends to
  software, keeps ge.c's T&L. The `tnl-parity` cells of `gpu-coherence-selftest` compare the
  two routes byte for byte (on a device without the feature, every cell on ge.c's route).
  The untextured transform triangles in `corner-grid` use model z as w, so even at 1x ge.c
  offers them to the vertex shader. Adding a constant to w would keep them on the CPU.
  `ge_tnl_reason_counts` counts each draw ge.c keeps under the first reason that rules the route
  out (clear, flat, diagnostic, texgen, matrix, viewport, texcoord, fog, light, alloc,
  vertex, clip, backend). With `SR_GESTAT=1` as well, each stat window from the first
  transform-mode triangle draw prints that window's counts as
  `GESTAT-TNL f=N taken=N cpu=N: clear=N flat=N ... backend=N`, every reason in that order.
  `ge-tnl-census-selftest` drives one draw per reason through ge.c and checks the line over two
  windows. The bound counts the T&L's float rounding (`tnl_row_err`), which is pixels wide where a
  large translation is added and taken away again (#5437): the box a draw is offered with, and so
  its write-back, holds every vertex, and a draw whose rounding could cross a clip or grid limit
  keeps ge.c's T&L. The same selftest checks both on random draws, and the `far-world` parity cell
  compares guest VRAM. Left:
  texgen, flat shading, sprites, lines, points, clipped draws, and
  devices that flush fp32 subnormals.
- `ge_light_pow`, the specular and powered-diffuse power, is one text in ge.c and `psp_tnl.vert`
  (between the `BEGIN ge_light_pow` and `END ge_light_pow` markers): the PSP's own rough power, a
  straight line between powers of two, from one integer-to-float conversion and one product.
  `tools/test_ge_light_curves.py` keeps the two copies identical and runs the shader's copy as C
  against ge.c's, and the `specular`, `specular-fraction` and `light-4-power` parity cells compare
  the routes on a device that runs the T&L stage. The `lighting` cells of `gpu-coherence-selftest`
  compare both renderers with recorded PSP colours, and its `lighting-highlight` shapes hold a
  separate highlight that varies over a primitive to the same colours drawn as vertex colours.
- With LIGHTMODE 1 a textured draw's highlight is a second colour per vertex (`GeVtx.highlight`),
  which `psp.frag` adds after the texture function, as ge.c's `shade()` does. It is 0 for every other
  draw. The motion tap (`motion_tap.h`) does not carry it.
- Not done: render-to-texture chains (the hangar uses fbp swaps), depth readbacks if any game code
  reads zbuf, small-tri rasterization rules (top-left bias already documented in
  raster_tri) via conservative settings.
- The GDI presenter and the software GE stay in the build. The software GE is never deleted:
  it is the documentation of GE semantics.

## Files

- `sdl3vk.h` — C ABI used by `gui.c` (`-DSR_SDL3VK`); also exports the shared Vulkan
  device handles (`sdl3vk_get_vk`). Frame capture is armed and reported through the
  presenter-neutral `src/rt/fbcap.h`, not through this header.
- `sdl3vk.c` — Phase 0: window, device, swapchain, upload/blit presenter, SDL input,
  validation messenger, and the present-truthful frame capture.
- `ge_gpu.h` / `ge_gpu.c` — Phase 1+2: capture, batching, pipeline/texture caches,
  flush + guest-VRAM writeback. Hooks defined in `src/rt/ge_shared.h`.
- `pipeline_cache.h` — the on-disk Vulkan pipeline cache (#2149): the file's header (GPU,
  driver, pipeline cache UUID and shader set), its checks, and the atomic write. `ge_gpu.c`
  loads it at start and saves it at exit; `pipeline_cache_selftest.c` checks every refusal. The list of
  pipeline keys `SR_GPU_PREWARM=1` keeps beside it has the same header and checks.
- `shaders/psp.vert`, `shaders/psp.frag` — compiled by glslc (`GLSLC` in the Makefile)
  into `psp_{vert,frag}.inc` at build time.
- `shaders/psp_tnl.vert` — the GPU transform-and-lighting vertex stage (`SR_GPU_TNL=1`, #318), a GLSL
  translation of ge.c's T&L; compiled the same way into `psp_tnl_vert.inc`.
- `tex_scale.h` / `tex_scale.c` — texture scaling (xBRZ, from `third_party/xbrz`) and the smart
  2D filter, the CPU half of the GE renderer's texture enhancement (#1273); `ge_gpu.c` owns the
  Vulkan objects. In the player. Selftests: `tex-scale-selftest` (CPU) and
  `gpu-texscale-selftest` (`tex_scale_gpu_selftest.inc`, on a device).
- `tex_mips.h` — host-built mip chains for one-level textures (Ace "Smooth far textures"),
  header only and included by `ge_gpu.c`. In the player. Selftests: `tex-mips-selftest` (CPU)
  and `gpu-mips-selftest` (`tex_mips_gpu_selftest.inc`, on a device). At 4x the test compares
  a zero LOD limit and a single-level view, then colours the smaller levels red to detect their use.
- `glyph_recon.h` / `glyph_recon.c`, `glyph_gpu.inc` — sharp game text (#2110): the setting, the
  refusals and the rebuild in C, and the Vulkan half that `ge_gpu.c` includes. In the player.
  Selftests: `glyph-recon-selftest` (CPU) and `gpu-glyph-selftest` (`glyph_gpu_selftest.inc`).
- `ace_ui.h` / `ace_ui.c` — Ace Mode's in-game UI (the launch notice, the speed readout and the
  on-screen keyboard), drawn through `src/ui/backend/nk_ui_vk.c` over the presented frame. In the
  player. Selftest: `ace-ui-selftest`.
- `ace_smooth.h` / `ace_smooth.c`, `ace_hud.h` / `ace_hud.c` — Ace Mode's in-between frames
  (block-matched motion) and the HUD mask and depth they read; shaders `shaders/ace_*.comp`,
  embedded as `ace_{match,compose,measure}_comp.inc`. In the player (`ace_hud.c` also in the GE
  renderer's sources). Selftest: `ace-smooth-selftest`.
- `hdr_pass.h` / `hdr_pass.c` — the last step of an HDR10 present (`SR_HDR`, #2298). With HDR on, every
  present path draws the window into the pass's 8-bit picture instead of the swapchain image
  (`present_canvas`), and `present_canvas_finish` encodes it with `shaders/hdr10.comp`, embedded as
  `hdr10_comp.inc`, into the texels of a 10-bit HDR10 image and copies them to the swapchain. `s_swap_fmt` is
  then the picture's format, so nothing drawn into the window knows of HDR.
- `fsr1_pass.h` / `fsr1_pass.c` — the presentation upscaler (#1273), AMD FSR 1 EASU then RCAS;
  shaders `shaders/fsr1_{easu,rcas}.comp` bind the algorithm of `third_party/fidelityfx_sdk`
  (MIT) and are embedded as `fsr1_{easu,rcas}_comp.inc`. In the player (`SR_PRESENT_UPSCALE`, and
  the movie path's last step). Selftest: `fsr1-selftest`.
- `anime4k_pass.h` / `anime4k_pass.c`, `anime4k_passes.h` — the movie upscaler (#1273), Anime4K's
  CNN x2 from `third_party/anime4k` (MIT). `anime4k_passes.h` and `shaders/anime4k_cnn_x2_m_*.comp`
  are generated by `tools/anime4k_port.py`; the shaders keep the MIT notice and are embedded as
  `anime4k_cnn_x2_m_*_comp.inc`. In the player (`SR_MOVIE_UPSCALE=anime4k`). Selftest:
  `anime4k-selftest`, which also runs FSR 1 after it.
- `fsr3_pass.h` / `fsr3_pass.c` — FSR 3.1.6's upscaler, AMD's eight compute passes from
  `third_party/fidelityfx_sdk` (MIT; the C is derived from the SDK and says so in its header),
  run on the plan of `src/rt/fsr3_host.c`. Embedded as `fsr3_*_comp.inc`, compiled by DXC with
  the options in `fsr3_shader_manifest.json`. Not in the player: selftest only
  (`fsr3-pass-selftest`, and `fsr3-pass-mutants` on a GPU).
- `fsr3_fg_pass.h` / `fsr3_fg_pass.c` — FSR 3.1.6's frame generation, seventeen compute passes
  from `third_party/fidelityfx_sdk` (MIT, derived as above), run on the plan of
  `src/rt/fsr3_fg_host.c`. Embedded as `fsr3fg_*_comp.inc` with `fsr3fg_shader_manifest.json`.
  Not in the player: selftest only (`fsr3-fg-pass-selftest`, and `fsr3-fg-pass-mutants`).
- `shader_manifest.json`, `fsr3_shader_manifest.json`, `fsr3fg_shader_manifest.json` — the
  compiler, its options, and the source, SPIR-V and embedded hashes of every `*.inc` shader;
  `tools/shader_embed.py verify` (the `shader-verify` and `fsr3-shader-verify` targets) checks them.
- The project-authored files here are GPL-3.0-or-later. The files that hold third-party work
  name it in their header; `third_party/anime4k/PROVENANCE.md`,
  `third_party/fidelityfx_sdk/PROVENANCE.md` and `CREDITS.md` record the imports and their
  revisions.
- `tools/ppmdiff.py`, `tools/ppm2png.py` (repo root) — A/B snapshot comparison.

## Present-truthful frame capture

The old `sdl3vk_capture_swapchain_ppm` was an invalid acquisition: it could read a stale or
UNDEFINED-layout image and published a PPM under a `.png` name. It is gone. In its place:

- Capture state and the P6 publisher are presenter-neutral and live in `src/rt/fbcap.{h,c}`:
  `sr_capture_arm(path)` arms a capture for the *next* present, `sr_capture_result()`,
  `sr_capture_cancel()` and `sr_capture_source_label()` expose and resolve the outcome, and the
  publisher writes an exact P6 `.ppm` (verified header, atomic temp+rename). The offscreen and
  GDI presenters in `gui.c` publish their converted frame through the same service, so a
  capture means the same thing whichever presenter showed the frame.
- This presenter's part is the readback. When a capture is armed, `cap_record` runs inside the
  presenting command buffer, immediately after the blit, so the buffer content is exactly what
  was presented — no extra acquire, no layout discard, tight `w*4` pitch, no UNDEFINED
  transitions anywhere on the capture path. The `VkBuffer` is created from its own
  `VkBufferMemoryRequirements` (HOST_VISIBLE+HOST_COHERENT with a non-coherent fallback) and
  released by `sdl3vk_shutdown`. Once the frame is known to have reached the presentation
  engine, the readback is handed to `fbcap.c` with its source label (`cpu-framebuffer` or
  `gpu-render-target`) and byte order.
- Slot policy (which env var owns the next present, paths, FBDUMP exit status) lives in
  `src/rt/fbcap_policy.{h,c}`; the hle.c integration is `fbcap_arm_for_present`.
- `sdl3vk_capture_selftest()` (standalone binary via the Makefile `gpu-capture-selftest` target)
  exercises policy, CPU- and GPU-source captures, cancel, scale, and byte-checks the published
  PPMs; under `SR_VULKAN_VALIDATION=1` it also asserts zero validation-layer errors. It also
  checks present pacing (below) against a fake display that holds every image. Exit 77
  means SKIP (Vulkan unavailable).
- Present pacing: while the scheduler paces the guest to real time (the default), a game-frame
  present never waits for the presentation engine (`sdl3vk_set_present_nowait`, set by
  `gui_present`). The present polls its frame slot's fence and acquires with timeout 0; when a
  FIFO (VSync) display still holds every image, or the frame slot's earlier submission is still
  pending (under MAILBOX, a GPU frames behind), it returns `SDL3VK_PRESENT_DISPLAY_BUSY`. It does
  not wait for the last submission that drew to the image it acquired either: the acquire
  semaphore orders the new submission after it on the GPU (#5228). The
  window keeps the frame it has, and the guest's VBLANK clock goes on. These frames count as
  `vblanks.present_busy` in the perf JSON (apart from the output cap's `present_skips`), and
  shutdown prints how many there were, by cause. A frame not shown is not recorded either, so a
  VSync-on video recording repeats the previous picture at that VBLANK. Two kinds of present
  still wait: a frame an armed file or evidence capture is waiting for (the picture probe is not
  one), and every present in a deterministic-clock or turbo run (`SR_DETERMINISTIC_CLOCK=1`,
  `SR_NOVBPACE=1`), which has no real-time clock to protect and keeps every frame. `vkQueuePresentKHR` itself has no
  no-wait form, so smooth motion makes no in-between and no held present while `sdl3vk_present_backlog` counts two
  or more unfinished present submissions (contract section 10.6). `fbcap-selftest` covers the presenter-neutral service itself
  without a GPU.
- Shown pictures (#5856): in an Enhanced or Ace run with VSync on, a device with `VK_KHR_present_id` and
  `VK_KHR_present_wait` gets both, each game frame carries an id, and one thread (`nk-shown`) waits for the ids in
  turn and notes when each picture reached the screen. `sdl3vk_take_shown` hands those times to the scheduler, which
  paces the run by the screen (`docs/ENHANCEMENT_CONTRACT.md` section 10.15.2). An Authentic run asks for neither.
  `gpu-capture-selftest` runs the thread against a pretend screen.

- Low latency (`SR_LOW_LATENCY`, #2299): where a game-frame present may be left out, it is also left out
  when frames stay queued for a FIFO display. `latency_skip_present` counts the presents not yet shown
  (`vkWaitForPresentKHR` with timeout 0) and `sdl3vk_queue_drain_step` decides; a skipped present returns
  `SDL3VK_PRESENT_DISPLAY_BUSY` like the ones above. The device gets `VK_KHR_present_id` and
  `VK_KHR_present_wait` only in a run that asks.

## Widescreen Fill wings (#1881)

Off by default; the contract is `docs/ENHANCEMENT_CONTRACT.md` section 10.8. ge.c decides which
primitives reach a display framebuffer's wing canvas and moves their vertices there; this backend
draws them through `hook_wing_tri` / `hook_wing_sprite`, which run the ordinary `hook_tri` /
`hook_sprite` with `s_wing_dst` set. That records into `s_wbatch` instead of `s_batch`, with the
canvas columns as the scissor's x and the guest scissor's rows, and `submit_pending` submits those
batches after the target's own, so every resource a pending batch names is released at the same
boundaries as before. A canvas (`WingEnt`) is a 512x272 colour and depth pair at render scale,
the size of every target, so both wings of up to 256 columns each fit (32:9 uses 240). It is never
in `s_tgts` or `s_deps`: no readback, upload, coherence or texture path reaches it. It is cleared
whenever ge.c clears its own (`ge_wide_epoch`), which ge.c does on the first draw into the
framebuffer after it was shown. A state this backend would draw in software is dropped from the
wings with no flush or readback: `wing_drop` counts it and names each cause once on stderr, and the
wing hook returns 0, so ge.c does not mark the canvas drawn. `gegpu_wide_read` reads a canvas back
for `gpu-coherence-selftest`'s `wide-fill` case, which compares it with the software rasterizer's.

With Fill on, `gegpu_present` blits the left wing, the shown image and the right wing into one
(480 + 2D) x 272 image at the shown image's scale (`wide_compose`, on the GE chain ahead of the
presenter's work) and presents that; wings the frame did not draw are black. The window fits it
by its own shape (`sdl3vk_present_plan`). The software renderer's picture is composed in
`src/rt/gui.c` and presented with `sdl3vk_present_rgba_ex`.

## Startup render status (#2151)

`sdl3vk_missing_features` reports requested capabilities that the Vulkan device cannot provide.
`gui.c` stores them in `NkRenderPath.missing_features` and appends `missing_features=<names>` to
the existing `BOOT_EVENT phase=render_path` line. The presenter, GE and fallback values keep their
meaning, including `vulkan_cpu`; missing features do not replace the CPU fallback. No features
missing means the original event is emitted unchanged. Older players ignore the added field;
new players treat an absent field as an empty list and ignore future feature names individually.

The list uses stable Vulkan names, separated by commas:

| Name | Reported when requested and unavailable |
| --- | --- |
| `samplerAnisotropy` | Enhanced texture filtering cannot be enabled. |
| `maxSamplerAnisotropy` | Filtering is supported, but not at the requested level. |
| `VK_KHR_shader_float_controls` | GPU T&L was requested, but the required extension is absent. |
| `shaderDenormPreserveFloat32` | That extension is present, but it does not preserve fp32 subnormals. |
| `VK_EXT_fragment_shader_interlock` | The default or forced interlock path lacks its extension. |
| `fragmentShaderPixelInterlock` | That extension is present, but pixel interlock is unavailable. |
| `fragmentStoresAndAtomics` | The queried interlock path lacks fragment storage operations. |
| `rgba8StorageImage` | The queried interlock path lacks RGBA8 storage images. |

No GPU GE request means no missing-feature report. Filtering follows the existing Ace/Enhanced
request and records its limit before clamping; float controls follow `ge_tnl_enabled`, the same
request the draw path uses. Explicit `SR_GPU_DST_READ=snapshot` requests no interlock features.
Only queried capabilities are named: an absent extension does not invent values for its unqueried
feature bits, and an extension query failure is logged as unknown. Startup failure and shutdown
clear the device's status. None of this changes which renderer or device feature is enabled.

The library shows a Graphics Note indicator on fixed-size cards and keeps the package status visible.
The game page explains the active fallback and lists visible missing features, including when a CPU
Vulkan device lacks requested capabilities. Hide dismisses the listed features for that game during
the player session. The boot event retains the full device status.
`gpu-capture-selftest` checks the request/support policy with synthetic capabilities before
opening a device. `gui-present-selftest` writes the real startup event for missing-feature and
CPU cases. `shared-helpers-selftest` covers extended and legacy event records, and the native
player state and screen tests cover missing features, CPU Vulkan, hiding, relaunches and fixed card
bounds. These synthetic tests do not measure fallback costs or recalibrate the thresholds below.

## Present and swapchain failures (#1377)

Every state-changing Vulkan result on the present, pause-overlay and swapchain paths is checked.
A failed present returns -1 and resolves an armed capture as failed. Whether the renderer can
go on decides the transition:

- Nothing is lost when an acquire fails with out-of-memory (no image was acquired), or a present
  fails before it is enqueued: `recover_unenqueued_present` waits for the frame and replaces its
  semaphore, and the swapchain is rebuilt, which hands back the image the present still held.
  The next present tries again.
- A lost window surface (`VK_ERROR_SURFACE_LOST_KHR` from an acquire or a present, or SDL's
  background events: Android destroys the window's surface in the background) is replaced
  (#360): once the queue is idle the swapchain and the `VkSurfaceKHR` are destroyed, a new
  surface is made for the same window with `SDL_Vulkan_CreateSurface` (on Android from the
  activity's `Surface`, whose `ANativeWindow` the presenter holds with a reference of its own until
  the `VkSurfaceKHR` is destroyed, because SDL can release its window at any time, #5435), its
  present support is
  checked, and a swapchain is built on it. The device and everything made on it stay. The
  present that met the loss returns -1 and the next one is shown. While the app is in the
  background (`SDL_EVENT_WILL_ENTER_BACKGROUND` or `SDL_EVENT_DID_ENTER_BACKGROUND` until
  `SDL_EVENT_DID_ENTER_FOREGROUND`), or on Android while SDL holds no native window, a present
  returns `SDL3VK_PRESENT_DISPLAY_BUSY`; one line marks when frames start being held back, naming
  why (the background, no window surface, or a minimized window), and one when presenting
  resumes, and shutdown prints how many were held back. SDL gives those events to event watches
  only and queues none of them, so the window's watch records them and the poll acts on the record
  (#5929); an app closed while away gets no foreground event, so the game's hold ends with the
  quit. A swapchain rebuild (a suboptimal or
  out-of-date result, such as a rotation, or a present that was not enqueued) that finds the
  surface lost, at its capabilities query or at `vkCreateSwapchainKHR`, marks it lost the same
  way instead of turning the renderer terminal; the next present replaces it. A new surface that
  cannot be made, or cannot be presented to, with the window in the foreground is terminal, as
  is a swapchain that cannot be made on it for a window with pixels, and a new surface lost as
  its swapchain is made while the platform still has a window (otherwise every present would
  replace the surface again). Likewise a surface made to replace a lost one that is lost again,
  at an acquire, a present or a rebuild, before any frame was shown on it, while the platform
  still has a window, is terminal with one line instead of being replaced again; a frame shown on
  it, or the platform taking the window away in between, lets it be replaced. The pause overlay
  replaces the surface the same way and asks for its image to be composed again (2). Its extent
  query replaces a lost surface first; when that turns the renderer terminal the query returns
  -1, and the pause ends so the game meets the terminal renderer, as after a failed overlay
  present.
- A lost device (`VK_ERROR_DEVICE_LOST`) makes the renderer terminal until the graphics are made
  again ([below](#a-lost-graphics-device-5857)); the rest of this list is terminal for good.
- The renderer turns terminal (`sdl3vk_renderer_terminal()`; every later present returns -1 at
  once) when a fence wait fails (the frame's work may still run),
  or any step between a successful acquire and the submit fails (the image stays acquired and its
  semaphore stays to be signalled, and neither can be handed back without a present). It also
  turns terminal when the swapchain cannot be rebuilt: the queue-idle wait fails,
  `vkCreateSwapchainKHR` fails with anything but a lost surface (the old swapchain is retired
  anyway, so it is destroyed), or
  its images cannot be read.
- A suboptimal acquire has acquired its image: the frame is presented and the present, which
  reports it again, rebuilds the swapchain. When that rebuild finds the window minimized (a 0x0
  surface) or the surface query fails, the old swapchain stays and the next acquire rebuilds it;
  the frame was presented and the renderer goes on.
- The swapchain is made with the identity pre-transform whenever the surface offers it
  (`sdl3vk_pick_swap_transform`), at the window's own orientation: a surface that reports a 90 or
  270 degree transform (Android with the phone turned to landscape) may give its extent in the
  display's native orientation (a phone's driver) or the window's (the emulator's), so the extent
  is swapped when its orientation differs from SDL's window size, and the compositor rotates the
  finished image. A new window pixel size from SDL also rebuilds the swapchain at the next present
  or pause-overlay query, for drivers that report neither suboptimal nor out of date (a Wayland
  surface has no size of its own), unless the swapchain already has that size. On Android a new
  display orientation does so too, and there the rebuild is made at an equal size as well. Android's
  surface can still have its old size when SDL reports the window's new one (#6222), so each present
  and pause-overlay query after that rebuild looks at the surface again, and rebuilds when its size
  has changed, until it has the window's size or two seconds have passed
  (`sdl3vk_surface_has_window_size`, `sdl3vk_resize_look`). The picture is letterboxed upright in that image and is never
  pre-rotated, so creating the swapchain with the surface's own transform, as before, showed it on
  its side and stretched. Android reports a swapchain whose transform differs from the display's as
  suboptimal on every frame; when the compositor rotates by design, such a result rebuilds only if
  the extent the swapchain would be made with (`sdl3vk_swap_extent`, clamped to the surface's image
  extent limits as the swapchain's own is) differs from the one it has. The decisions are the pure
  functions `sdl3vk_swap_extent`, `sdl3vk_suboptimal_needs_rebuild` and
  `sdl3vk_resize_rebuild_due`, which `tests/native/gpu_capture_selftest.c` drives, and the
  lifecycle selftest runs them through the game-frame and pause-overlay presents. The swapchain
  line on stderr (surface extent, transform, the transform it was created with) is printed on
  Android; elsewhere only for a surface whose transform is not the identity.
- The swapchain takes only a format every part of the presenter draws into: the frame blit, the
  HUD's and the pause overlay's 8-bit texel copies and the UI pass (`sdl3vk_swap_format_order`).
  Those are `B8G8R8A8_UNORM`, else `R8G8B8A8_UNORM`, else `B8G8R8A8_SRGB`, else `R8G8B8A8_SRGB`,
  each in the `SRGB_NONLINEAR` colour space and with the blit, copy and colour-attachment features
  for optimal tiling (`sdl3vk_pick_surface_pair`, #4545). Every pair the surface offers is read:
  a read that comes back `VK_INCOMPLETE` (the list grew between the count and the read) is made
  again, up to 8 times, and only a whole list decides an sRGB pick or that no pair is usable. A
  list still incomplete after the last read gives only a `B8G8R8A8_UNORM` or `R8G8B8A8_UNORM`
  pick from the part read, or no swapchain (terminal, with a line saying the list kept growing).
  The surface must also allow the `TRANSFER_DST` and `COLOR_ATTACHMENT` image usages the
  swapchain is made with (`SDL3VK_SWAP_IMAGE_USAGE`); Vulkan guarantees only the second.
- An sRGB pick encodes the already sRGB-encoded frame a second time, and so does the in-game UI
  drawn over it as a render pass (dialogs, notices), so both look too light; the pause menu and
  the HUD are copied and look as drawn. Such a swapchain prints a line at every creation and
  recreation (`sdl3vk_surface_format_line`) naming the pair taken and every pair offered, with
  why each one that cannot be taken was passed over; a pair the presenter could use, ranked below
  the one taken, is listed without a reason.
- A display the presenter cannot use (no usable pair in the whole list, such as a surface that
  offers only 10-bit, float or HDR pairs while HDR output is off or cannot run, or no `TRANSFER_DST` usage) gets no swapchain, and a
  line names why. The game never runs without its pause menu. When the window opens
  (`sdl3vk_init` fails and `sdl3vk_display_unsupported` stays set after the unwind), `gui_init`
  takes no other window, neither the GDI one nor none; it prints `DISPLAY_UNSUPPORTED`, and the
  driver ends the run with status 2 before the game starts. A list that kept growing on every
  read, with no `B8G8R8A8_UNORM` or `R8G8B8A8_UNORM` pair in the part read, is not known to be
  unusable (`sdl3vk_display_unsettled`, not `sdl3vk_display_unsupported`), but it ends the same
  way: no window, a named stop, status 2. While the game runs, the renderer turns terminal and
  the run stops at the same named stop, then shuts down in order as a closed window does, so the
  run ends with status 0: status 2 belongs to the refusal at the start only. Every such stop is
  named `display-unsupported`, and the launcher's card says the game can't be shown on this
  display and to try HDR off or another display.
- An armed capture's readback buffer is made before the acquire, so a failure to make it fails
  the capture and nothing else.
- The present that turns the renderer terminal prints one line naming why
  (`sdl3vk: <reason>; the renderer is terminal`): the line of the step that failed (a fence
  wait with its `VkResult`, a swapchain rebuild step), or the present's own reason when no step
  below it printed one. The lifecycle and terminal-fault cells count these lines.
- Only `sdl3vk_shutdown`, after which a later `sdl3vk_init` starts afresh, and the restart of a
  lost device leave the terminal state.

`sdl3vk_lifecycle_selftest` (inside `gpu-capture-selftest`) checks two kinds of fault with the
validation layer on, and expects no leaked object and no validation error from either:

- an init failure at each step;
- a failure at each checked present step, through a one-shot present-step fault seam, and the
  two faults above the renderer goes on from (a capture buffer that cannot be made, a suboptimal
  present whose rebuild finds a minimized window).

`sdl3vk_app_edges_selftest` (inside `gpu-capture-selftest`, no Vulkan needed) sends the background
and foreground events through SDL's own entry points, which reach the watch alone: a trip over two
polls and inside one, two trips in one poll, a missing return, closing while away, leaving with the
pause menu or a keyboard dialog open, events told twice, sent by another thread, and more than the
record holds.

`sdl3vk_surface_selftest` (also inside `gpu-capture-selftest`) checks the window-surface cases
with the validation layer on: a surface lost at the acquire and at the present, twice each in
one session; SDL's background and foreground events, and a loss while the platform has no window
surface (a seam), each twice; the pause overlay meeting a loss at its acquire or its present; a
loss at the rebuild's capabilities query and at its `vkCreateSwapchainKHR`, after a suboptimal
present and after a present that was not enqueued (a game frame and the pause overlay); a new
surface lost at once as the window goes; a surface lost again as the window goes, and lost and
shown in turn; a loss followed by a background and return in one event poll; the pause overlay
alone losing its surface, showing a frame and losing it again; the window changing before, while
and after a surface is made from it, with every reference to it counted; and the terminal cases (a new
surface that cannot be made, after a lost acquire, a lost present, in the pause overlay or in
the pause overlay's extent query after a background and return, cannot be presented to (also
in that query), or is lost at once with the window still there or minimized; a surface
lost at every acquire, at every present, or at every pause-overlay present; a device lost at the
acquire or the present), each with one line. The minimized window is a seam that exists only in
the selftest build (`SR_VIDEOREC_SELFTEST`), so that case runs on every host. The
`surface-lost` leg of `gpu-capture-selftest` checks that a present that met the loss is not
shown, the renderer is not terminal and the next present is shown. These run on desktop
drivers; they do not show what an Android device does.

## A lost graphics device (#5857)

A driver that restarts (an update, a crash, a graphics card taken away) loses the device and all
that was made on it. The game goes on:

- **One answer.** Every call that can return `VK_ERROR_DEVICE_LOST` reports it to
  `sdl3vk_device_lost_at` with the step that saw it: the presents, the pause overlay's and their
  waits in `sdl3vk.c`; every `VKC` call, submit, wait, readback and memory allocation in `ge_gpu.c`;
  and the waits of the in-game UI, smooth motion, FSR 1 and Anime4K, which get theirs through
  `sdl3vk_get_vk`'s `get_instance_proc_addr`. The first report prints one line with the step and
  the last work given to the graphics card (`sdl3vk_note_gpu_work`), so a draw of ours that loses
  the device is not hidden by the restart.
- **Until the restart** nothing is recorded, submitted, waited for or read back. Vulkan counts
  everything on a lost device as finished ("Lost Device" in the specification), so objects are
  destroyed without a wait. A CPU read of pixels only the lost device had gets what guest VRAM
  holds, said once for each loss; the game's next frames draw the rest anew.
- **The restart** (`sdl3vk_device_restart`, called by `gui_renderer_lost_check` at the end of a
  present, before the next one, in the pause menu and before a dialog opens) releases the users'
  objects and the presenter's, then makes a new instance and surface, picks the graphics card again,
  and makes the device, the swapchain and the users' objects. The GE's pictures come from guest
  VRAM; textures and pipelines are made again when a draw needs them. The pipeline cache file is
  read again if the card and driver still match its header, and is not written from the lost device.
- **Tries.** One at once, then at most one a second, ten in all; the count starts over only after 30
  seconds without a loss, so a driver that loses the device again at once ends the tries. In the
  first five a card of a lower kind than the run had is not taken: the driver may still be on its
  way back. While the app is in the background no try is spent. After the last try the run ends at
  the `graphics-device-lost` stop.
- **Meanwhile** the guest's time and the sound stand still (`sched_host_pump_held`), and presses
  made then reach neither the game nor a dialog. A window closed then ends the run.
- **Who comes back.** The GE and the in-game UI must, or the try failed. Smooth motion and the
  upscalers say so and stay off when the new device cannot run them; a texture dump ends with its
  exit line and can be started again; the recorder goes on in the size it had, without the pictures
  the lost device still held.

The restart cells of `gpu-capture-selftest` (`sdl3vk_restart_selftest`) and the `device-lost` cell
of `gpu-coherence-selftest` make the loss up at each place, under the validation layer. A made-up
loss leaves a working device with work on it, so `sdl3vk_device_lost_at` waits for that work, once,
and only then: from there on both look the same. A real driver restart has to be tried by hand: on
Windows, `Win+Ctrl+Shift+B` restarts the graphics driver.

## Linear filtering (#6099)

`psp.frag` mixes the four texels itself, in whole numbers, as `ge.c` does: each row's pair at a weight in
sixteenths, cut to 8 bits, then the two results, cut again (`mix16`, `ge_bilinear_mix`). That is what a
PSP does (PSP-GE-EXACT-006: eight pictures of 65,536 pixels, compared by digest in `bilinear-exact` at 1x); a Vulkan
sampler mixes all four at once and rounds as the GPU likes. The rule holds for every texture from the cache at the guest's own
size, with its mip levels, and for a picture bound directly. Above 1x each device pixel mixes by it, at its own place, so there
is no PSP picture to equal.

When it holds is one question, `psp_exact(scale)`: in Authentic always, in Enhanced at 1x. In Enhanced above 1x (the host twin asks for
its own scale) the sampler blends at the coordinate itself, not cut to a sixteenth, so a small texture shown very large is a
smooth gradient and not 16 steps; `exact-modes` counts them. The color test keeps the PSP's texel in either mode.

This runs for every textured pixel, so it is written for speed. A place in the texture is a whole number of sixteenths from the
start (`texel_place`), for a triangle at 1x straight from its planes with the PSP's reciprocal (`planes16`).
Every texture image has a second view that gives a texel's four bytes as one number (`u_words`; `image_has_words`,
`make_texture_descriptor`): one gather reads all four texels, clamped or wrapped by that view's own sampler, and one multiplication mixes two
channels. A sheet of levels has no such view.

A replacement of another size, a
scaled copy, a host mip chain and a draw under Texture filtering (`tex_af_applies`) keep the sampler, which alone can filter
anisotropically; `gpu-ace-selftest` holds that in pixels. The sampler's footprint comes from the interpolated coordinate, not from one the
shader has worked on: beside a triangle's edge Intel's compiler gave a wrong one for that, and 16x filtering drew a grey diagonal through an
enlarged picture (#6049, `gpu-mips-selftest`). `cfg.x` bits 3 to 7
carry the wrap modes, the two filters and the switch for it. Between two mip levels each level is filtered and cut first; a PSP's
blend of two flat levels is measured, that order is not.

## Special pipelines

`psp.frag` chooses between everything a PSP can draw while it draws. Each pixel pays for those choices, and for the registers of the
paths it doesn't take. So each draw state gets a pipeline in which the words the choices read (`cfg.x`, the alpha
function and the top byte of `cfg.y`, the blend, the stencil functions, the render scale) are constants, and
one more word says what the batch's primitives use: sprites, triangles with or without planes, an edge clamp, a highlight, a level of detail
(`special_key`, `psp.frag` `k_special` and `need`). The driver then compiles only what that state runs. What is data in those words, a reference or
a mask, still comes from the push constants, so states that differ only in it share a pipeline.

Nothing waits for one. The first draw of a state goes on with the general pipeline, a worker with low priority makes the special one, the most drawn
state first, and the draws after that take it. The pixels are the same, so the change shows nowhere. A cache file for each title
(`gegpu-<vendor>-<device>-<disc ID>.vkps`, with the pipeline cache's header and checks) keeps them for its next start: they take up to 50 KB
each, too much for the one file that all titles share. At most 1,024 states of a run get one.

On a device that keeps the blending in its pipelines, a state may have no general pipeline yet (#4076), and the game must wait for one.
Drivers differ in what that costs, so the renderer makes a second general pipeline before the game starts and takes the time. Where that is quick
(Qualcomm's driver keeps the compiled shader: 1 ms), the game makes the general one and the worker the special one. Where each
general one is compiled again (Intel's Windows driver: a second), the renderer first asks the driver for one that needs no compiling
(`VK_EXT_pipeline_creation_cache_control`, `pipe_from_caches`), because another title may have left it in the cache. Where there is none, the
game makes the special one, which takes a fifth of the time, and the worker the general one, which later states that blend alike start with
(`special_first`). Once the worker has been at that one for as long as one takes, the game makes nothing more itself and goes on with
whichever is ready first. A line at the start says which way the run takes.

A quick creation proves nothing, because a cache may have answered. So it takes two slow ones in a row, each of a shader the driver had compiled
before and with no worker in the driver, and then `gegpu-<vendor>-<device>.vkpd` beside the pipeline cache keeps the time for later starts,
under the cache's header: another driver version or shader finds out again (`general_timed`, `general_load`). Two quick ones in a row take it
back, if the worker made them after the driver had said that no cache holds them (`general_made`).

The self-test draws a whole suite with them (`--special 2`: each made at its first draw). `special-mixed` and `gpu-special-mutants` leave one
thing after the other out of the keys, and a picture must change; for the mark of a triangle past the target, which some devices don't need, it is
the key. `special-worker` and `special-exit` hold the worker, `special-first` a state that no pipeline draws
yet, `general-dear` what another general pipeline costs, and `special-cache` the file.

## Render scale and render targets read as textures (#2052)

At a render scale above 1x (`SR_GPU_SCALE`, the player's Internal Render Resolution) every render
target and its depth buffer are allocated at that scale. Guest VRAM keeps the 1x frame: a CPU
readback takes the top-left device pixel of each guest pixel (`readback-rows`). Effects that draw
into one target and read it back as a texture keep the scale in these cases:

- **A target sampled as a texture** is bound directly: the draw samples the target's own image at
  render scale, with no readback and no decode. When another target that shares the texture's rows
  owns newer pixels among the texels a primitive reads, those pixels are written back and patched
  into the sampled image first, at 1x detail (`tile-texture-shared-rows`, `tile-texture-read-box`).
  A draw that samples the target it renders into reads a snapshot copy of it. Sample positions
  keep the PSP's lattice in guest texels (`psp.frag`):
  - Linear filtering steps in sixteenths of a guest texel and blends the device texels around
    each position. A bloom-like pass into a quarter-size buffer, sampled back with linear
    filtering, keeps its render-scale detail (`rtt-scale` in `gpu-coherence-selftest`, at 1x
    through 4x). At 3x a device texel is not a whole number of sixteenths (16/3), so the sample
    positions fall unevenly across device texels and the detail is finer than 1x but uneven.
  - Nearest filtering takes the centre of each guest texel, as the PSP does, so a nearest read of
    a target shows one device texel per guest texel at any render scale.
  - The texture's own width and height bound the read, as on the PSP: each texel index is clamped
    or wrapped at them (the texture's clamp bits), not at the edge of the target's image, so a
    texture inside a larger target never shows the target's pixels beyond it (`rtt-edge`, clamped
    and repeated, linear and nearest). `psp.frag` gets the size in `texenv.a` and `fogcol.a`, the
    clamp bits in `cfg.y` bits 24 and 25 and the minification and magnification filters in bits
    26 and 27, lanes the per-fragment level of detail uses only for a mipmapped read, which is
    never bound directly. Each fragment picks its filter from its footprint per guest pixel, as
    `ge.c` does. With different minification and magnification filters the shader fetches every
    sample itself (for nearest the device texel at the guest texel's centre, as below; for linear
    the four taps), since a Vulkan sampler may judge the footprint another way. The four taps are
    mixed in the shader, wrapped in device texels, by the PSP's rule ("Linear filtering" above).
  - A texture that starts inside the target, at a pixel-aligned offset, is read through that
    offset (`texsize.zw`): `rtt-scale-offset` runs the bloom-like pass with its buffer as a
    sub-rectangle of a 512-wide target.
- **An 8888 target read as CLUT32 through an 8888 palette, with nearest filtering both ways**, is
  bound directly too (#3230): a colour ramp a title applies to its own picture, one pass per
  channel, many draws a frame. Each texel's four bytes are the index (red lowest, as in guest
  VRAM), and CLUTFORMAT's shift and mask pick the byte that reads the palette. `psp.frag` shifts
  the texel and reads `u_pal` (descriptor set 3, a 256 x 1 image `pal_get` builds from CLUT RAM
  with the mask and start offset already applied); the shift rides in `cfg.x` bits 3 to 7 and
  `cfg.y` bit 28 marks the read. Nothing is read back or decoded (`rtt-palette`, at 1x, 2x and
  4x and with the native twin; four of its eight reads blend against the destination, on the
  interlock path by default and on the snapshot path in its own leg). A filtered read, a 16-bit
  palette, or a CLUT16 read of a 16-bit target still decodes from guest VRAM.
- **A CPU read of a target a draw sampled** returns its top-left device samples in the target's own
  format, the readback-rows contract: 1x pixels, the software renderer's except where an edge
  passes between a guest pixel's centre and its top-left device sample (`rtt-scale` reads its
  quarter-size buffer back after sampling it).
- **A block transfer between targets** copies at render scale (`hook_xfer`).

A texture is a render-target read when its address lies inside the span of a colour target the
GPU has drawn (one whose image is valid): from the target's base address, its stride times 272
rows (`target_containing` in `ge_gpu.c`). The direct
bind then needs all of these: the texture format equals the target's pixel format (or the read
is the palette read below), the texture is
not swizzled and mipmapping is not active (a mipmap filter with a maximum level above 0), its
buffer width equals the target's stride (or is 0), that stride is a whole number of a texture row's
16-byte lines, the texture lies inside the image's 512 columns where the rows are wider, the texture
address is pixel-aligned inside the target and in the 0x04000000 or 0x04400000 view of VRAM, and the target's image holds the guest's
latest CPU writes. Any other read of a render
target reads the target back to guest VRAM and decodes it there at 1x, the way the GE drew it, so
the effect shows 1x detail at any render scale. Those reads include:

- a read in any texture format other than the target's pixel format: CLUT4, CLUT8, CLUT16,
  CLUT32 (but for the palette read below), DXT, or another direct-colour format (a 16-bit target
  read as 8888 or as another 16-bit format, an 8888 target read as 16-bit);
- a swizzled read;
- a read with mipmapping active;
- a read with another buffer width;
- a draw that samples rows below the target's 272, unless pictures of the same format hold them (below);
- a read through the 0x04200000 or 0x04600000 view of VRAM (below);
- a read of a target whose CPU writes could not be copied into its image.

Such a read of the target being drawn is decoded once, before the draw, where `ge.c` reads guest VRAM
while it draws. So a primitive goes to `ge.c`, for the `texture` reason, when the texels it samples
share a byte with the pixels it draws, or with those of earlier primitives drawn since that decode
(`tex_own_forced`, #5780). Each side counts its rows by its own stride and format, a swizzled texture
in whole 16-byte by 8-row blocks. Texels beside the pixels, or anywhere else in VRAM, stay on the GPU,
and so does a target read in its own format, which binds a copy of its image. `rtt-own-format` in
`gpu-coherence-selftest` compares these with `ge.c`; no PSP measurement is involved.

A texture may declare more rows than the target's image holds: a 512 x 512 texture at a 272-row frame
buffer has another frame buffer, a depth buffer or other data in rows 272 to 511, and `ge.c` reads
those bytes (#3311). Many titles declare 512 rows and read only the 272 they drew, so `ge_gpu.c`
judges each primitive by the texel rows its pixel centres sample (`tex_reads_below`). One that stays on
the target's rows keeps the direct bind. One that reaches below them gets the texture put together on the
GPU (`span_texture`), when every row it samples is in the image of a target of the texture's format and
stride: those rows are copied from the targets' images into an image of 512 rows, at the render scale, and
nothing is read back. An image remembers which write of which target each row shows, so an unchanged
picture is copied once. `span_image` in the `SR_GPU_STATS` line counts such binds and the copies. Where a
row is in no such picture, or another target's pixels or depth lie over it, the whole texture is decoded
from guest VRAM at 1x, after the pixels and depth the GPU holds in the sampled rows are written back
(`tex_bind_span`; `rtt_span` counts these). Above 1x every row of the texture counts as sampled, as samples
lie between the pixel centres. A row where depth was drawn stays out of such a copy. A texture that stays on the target's rows
asks `target_image_settle` first: depth newer than the image on those rows makes it a decode. Another picture's
newer pixels there are written back, which brings them into the image, for the texels each primitive reads
(`rtt_sync_shared_rows`, #5361; `tile-texture-read-box`). The primitive goes to `ge.c` instead, for
the `texture` reason, when the texture overlaps the draw's own colour target or a depth buffer it
writes, or runs past the end of VRAM. `rtt-below-rows` in `gpu-coherence-selftest` compares all of
these with `ge.c`. `rtt-rows-random` checks every sequence of draws, CPU writes and reads against `ge.c`,
with and without depth over the pictures. Before reusing a depth surface the renderer writes back
older depth owed by another surface over the same bytes (#6252). These tests compare renderers without a PSP.

The PSP maps its 2 MiB of VRAM four times. Measured with CPU loads and stores
(`docs/HARDWARE_ORACLE.md`, `PSP-VRAM-MIRROR-001`): the 0x04000000 and 0x04400000 views read each
offset where it is, the 0x04200000 view reads offset `o` at `o ^ 0x2040`, and the 0x04600000 view
rotates bits 5..9 of `o` left one and then XORs `0x2040` (the uncached 0x44xxxxxx aliases alike).
`ge.c` decodes a texture given through a view with the same transforms (`sr_vram_cpu_address`, issue
1049). That the GE's own texel fetch applies them is inferred, not measured: a title draws its movie
as a texture through a view after writing the frames there with the CPU (#1049), which shows only if
the fetch undoes the write's transform. A read through 0x04200000 or 0x04600000 therefore never
binds the target's image, whose pixels are in plain order. Both views change only offset bits 5..9
and 13, so a texture read through one reads bytes of the 16 KiB-aligned blocks around it: the read,
from a target or not, first reads back every target's pixels in those blocks, then decodes guest
VRAM through the view at 1x. Such a source usually has no content hash, so the texture cache keeps
its decode current another way: its source range is those blocks, so a notified CPU write to any
byte the view reads makes it stale, and so does a readback, which marks every cached texture over
the guest VRAM it writes stale (one with a content hash revalidates against its copy). The cell
`rtt-vram-view` in `gpu-coherence-selftest` runs at 1x, 2x and 4x against the software renderer: an
8888 and a 5650 target read through each view, then the 8888 target redrawn and read through
0x04200000 again, and a texture in no target read through 0x04200000 before and after a CPU write to
bytes that only the 16 KiB blocks cover.

Depth is matched by address like any texture. A depth buffer read as a texture decodes guest VRAM
at 1x when its address lies outside every colour target's span. When the texture's address lies
inside both a colour target's span and a depth buffer the renderer holds (its stride times 272 rows
of 16-bit values from its base; `depth_containing`: the texture's start address decides, as for
colour targets), the read takes whichever of the two buffers was written last. Each change to a
target's image takes the next value of one count (`cseq`), a batch that writes depth stamps its
depth buffer with its own (`zseq`), and queued batches are submitted first. Depth written after the
target last changed makes it a depth read: it commits what a CPU read would (the targets' drawn
pixels in the span, then the rows of depth drawn there) and decodes guest VRAM at 1x, through the depth
buffer's own address or a mirror view (`rtt-depth-alias`). Otherwise the
target's colour is the newer content and the rules above apply, so a title that leaves its depth
address on a colour buffer it draws (and writes no depth there) keeps the direct bind
(`rtt-depth-alias` draws the colour target over the depth buffer's rows and reads it again). The
choice is per buffer, not per pixel: of a depth buffer some batch wrote after the colour target
changed, every row drawn since it was last written back is taken over the target's pixels, as a CPU
read of it does (#3322); and a
colour target that changed after the depth was written is bound whole, its rows where depth was
written later than its last draw there included (those rows show the target's colour where the
PSP's VRAM holds depth).

`SR_GPU_NORTT=1` sends every render-target read through that 1x path, for bisecting.

### The reads that decode at 1x (#2279)

Each read below decodes guest VRAM at 1x at every render scale: the GE's own decode of the target's
memory, exact, but with 1x detail (a depth read outside every colour target may then be upscaled by
texture scaling, below). The reads fall into two groups.

**No scaled form exists.** The texture's texel grid is not the target's pixel grid, so a texel has
no device samples of its own, and the 1x decode is the read:

- an 8888 target read as a 16-bit format or CLUT16 (a texel is half a pixel), and a 16-bit target
  read as 8888 or CLUT32 (a texel spans two pixels);
- CLUT4 and CLUT8 (a texel is a nibble or a byte of a pixel);
- DXT (a 4 x 4 block of texels is 8 or 16 bytes of pixels);
- an address that is not on a pixel boundary of the target (each texel straddles two pixels);
- a depth buffer read as 8888, CLUT32, CLUT4, CLUT8 or DXT (a texel is not one depth value).

These stay in this group when the read is also swizzled, mipmapped, at another buffer width or
through the 0x04200000 or 0x04600000 view.

**A scaled form could exist, but the renderer has none.** Here each texel is one pixel, or one
depth value, of a buffer the GPU holds at render scale: the read is in a format whose texel is one
of the buffer's values (the target's own format, another format of the same size, CLUT16 of a
16-bit target or CLUT32 of an 8888 target; for depth, a 16-bit format or CLUT16), so a scaled read
is possible. These read at 1x only because no such path is implemented; #2279 stays open for them.
One has its path: CLUT32 of an 8888 target through an 8888 palette with nearest filtering binds the
target's image (the palette read above, #3230).
What each path would need:

- a 16-bit target read as another 16-bit format (5650, 5551, 4444): repack each filter tap from
  the target's format into the texture's, in the shader, before filtering;
- CLUT16 of a 16-bit target, and CLUT32 of an 8888 target with linear filtering or a 16-bit
  palette: take each tap's value in the target's format and look it up in the palette before
  filtering (the shader's lookup handles one nearest tap of an 8888 target through an 8888
  palette);
- a swizzled read, or a read with another non-zero buffer width: find the target pixel that holds
  each tap's texel (a swizzled texture takes the buffer's 16-byte by 8-row blocks in another order;
  another width puts texture rows across the target's rows), and filter only between texels,
  whose neighbours are not the target's neighbouring pixels;
- a read through the 0x04200000 or 0x04600000 view: each texel is still one target pixel, only
  reordered in 32- or 64-byte pieces and 8 KiB halves of each 16 KiB block, so a scaled path would
  map each tap's address through the view's mapping (`sr_vram_cpu_address`) to the target pixel
  that holds it, and filter only between texels, as for a swizzled read;
- a mipmapped read (a mipmap filter and a highest level above 0): the texture cache builds the
  whole chain from guest VRAM and a target image has no mip levels, so level 0 would come from the
  target's image and each other level from its own address, at its own scale;
- a depth read, outside every colour target or inside one whose depth was written last
  (`rtt-depth-alias`): the renderer never samples a depth image as a texture. A scaled read would
  sample it, take the 16-bit value guest VRAM would hold, and repack it into the texture's format,
  through the address order of the view it is read through (the depth address's stored order, the
  0x04200000 view or the 0x04600000 view).

The CPU and textures see depth in pixel order through 0x04200000 beside a 16-bit picture
and through 0x04600000 beside an 8888 picture (`PSP-GE-DEPTHMAP-001`). Switching between
these layouts writes back the old depth and loads the same bytes in the new order.

A depth read outside every colour target goes through the GE's CPU-read path
(`sr_ge_vram_read_prepare`), which commits the GPU's depth to guest VRAM first, and decodes there
at 1x through each of the three views. Like any texture outside every colour target, that 1x decode
may then be upscaled by texture scaling when it is on; a read inside a colour target never is.

`rtt-1x-reads` in `gpu-coherence-selftest` runs twelve of these reads at 1x, 2x and 4x: an 8888
target read as 4444, CLUT8, CLUT4, DXT1, and in its own format swizzled, mipmapped and at
half its buffer width; a 5650 target read as 5551 and as 8888; and Z, the targets' depth buffer,
outside every colour target, as 4444 through the three views. None binds a target's image, each
depth read commits depth the GPU wrote since the last commit, and the reading target's guest VRAM
equals the software renderer's exactly. A control read in the target's own format binds its image
directly, and so does the cell's nearest CLUT32 read of the 8888 target (the palette read above),
kept here as a second control beside `rtt-palette`. A read that gains a scaled path leaves this cell for one like `rtt-scale`. The reads the
cell does not run, among them an unaligned read, CLUT16, DXT3 and DXT5, the other pairs of formats,
and swizzled, mipmapped or other-width reads of a 16-bit target, take the same 1x path by the bind
rule above.

## Software fallback report (#2151)

A primitive in a state this renderer cannot draw goes to `ge.c`'s software rasterizer
(`software_fallback_begin`), with a synchronous colour and depth readback when its target was on the
GPU. `gegpu_fallback_counts` counts both by reason (`GEGPU_FALLBACK_*`), always: one increment per
software primitive, on top of the `fallback_prims` count that was already unconditional. A T&L
primitive that falls back is not counted itself: its triangles reach `hook_tri`, which counts those it
hands to `ge.c` (it may draw some on the GPU instead), and the readback its fallback took is counted. The
GPU's T&L primitives count by their triangles, so both sides count triangles. Not counted: block transfers
`ge.c` runs on the CPU (`hook_xfer` declining) and the readbacks of guest VRAM reads
(`hook_vram_read`), which are not primitives.

After each accepted present `gui.c` steps `nk_render_fallback_window_step` (`src/core/nk_shared_helpers.c`):
tumbling windows of `NK_RENDER_FALLBACK_WINDOW_FRAMES` presents. A reason is over the rule in a window
when its estimated cost there reaches the budget: its readbacks times `NK_RENDER_FALLBACK_READBACK_US`
plus its software primitives times `NK_RENDER_FALLBACK_PRIM_US`, at least `NK_RENDER_FALLBACK_BUDGET_US`
(`nk_render_fallback_cost_us`, integer microseconds, saturating at the 64-bit limit). The cost does not
depend on how busy the rest of the scene is. Over the rule in `NK_RENDER_FALLBACK_WINDOWS` windows in a
row, it is reported once per run as `BOOT_EVENT phase=render_fallback` (`docs/DEBUGGING.md`), and the
native player names it on the game's page. It is not named over the picture: the render notice in the game
window is only for a run that started on a slower path (`docs/ENHANCEMENT_CONTRACT.md`, section 10.24). The event's `share_pm` (the reason's share of all primitives)
is reported for the reader; the rule does not use it. Its `frames` is the span the rule watched, always
`NK_RENDER_FALLBACK_WINDOWS` x `NK_RENDER_FALLBACK_WINDOW_FRAMES` (360) under this rule.

The budget is per effect: costs of different effects do not add up. The report names an effect, and an
effect that costs the budget on its own is one the person can be told about; a sum would also name
effects whose own cost is negligible. Two effects each just under the budget are therefore not reported,
which is the deliberate limit of this rule (`shared-helpers-selftest` checks it).

Where the boundary lies: one kind alone reaches the budget at exactly `NK_RENDER_FALLBACK_READBACKS` (30)
readbacks or `NK_RENDER_FALLBACK_MIN_PRIMS` (4,000) software primitives a window, the two limits the rule
had before the kinds were added up; with both kinds, at `readbacks x 3,200 + primitives x 24 >= 96,000`,
so 29 readbacks and 3,999 primitives (188,776 µs) are reported, and one cheap primitive a present with no
readback (120 x 24 = 2,880 µs) never is.

Reading the counts and stepping the rule change nothing the renderer draws: `fallback-notice` in
`gpu-coherence-selftest` draws 361 frames that fall back through `ge.c` and `hook_tri`, with the rule
run after each frame and without it, and requires one `color_test` report on the last frame with the
frames' exact counts, and the same picture both ways, equal to `ge.c`'s alone.

### The values and their basis (2026-11-12)

Each figure is **measured** (taken directly from a run), **derived** (computed from measured figures,
arithmetic shown) or **chosen** (a rule parameter, a budget, or one value picked inside a derived range).

| Figure | Value | Kind | Basis |
| --- | --- | --- | --- |
| Cost of a fallback readback | 1.8 to 3.5 ms | Derived | A least-squares fit of each perf interval's `vulkan_readback_ms` against its fallback readbacks, in six earlier private runs with fallback readbacks (Hot Shots Tennis on an older build, four runs, and two other titles); any other readback fitted under 0.02 ms. |
| Cost of a software primitive | 22 to 28 µs | Derived | The same fit of `ge_cpu_ms` against software primitives, in the three of those runs where it could separate the primitives from their readbacks (in the other three it could not). |
| `NK_RENDER_FALLBACK_BUDGET_US` | 96,000 µs a window | Chosen | About 0.8 ms a present, 5 % of a 16.7 ms present period at 60 presents a second: 0.8 ms x 120 presents. |
| `NK_RENDER_FALLBACK_READBACK_US` | 3,200 µs | Chosen | One value inside the derived 1,800 to 3,500 µs, toward the costlier end, so readbacks are not undercounted; it divides the budget exactly. |
| `NK_RENDER_FALLBACK_PRIM_US` | 24 µs | Chosen | One value inside the derived 22 to 28 µs, near the middle; it divides the budget exactly. |
| `NK_RENDER_FALLBACK_READBACKS` | 30 a window | Derived | 96,000 / 3,200 = 30: readbacks alone at the budget. At the derived range, 30 x 1.8 to 3.5 ms / 120 = 0.45 to 0.88 ms a present. |
| `NK_RENDER_FALLBACK_MIN_PRIMS` | 4,000 a window | Derived | 96,000 / 24 = 4,000: primitives alone at the budget. At the derived range, 4,000 x 22 to 28 µs / 120 = 0.73 to 0.93 ms a present. |
| `NK_RENDER_FALLBACK_WINDOW_FRAMES` | 120 presents | Chosen | 2 s at 60 presents a second, 4 s at 30, so a single transition or menu frame does not fill a window. |
| `NK_RENDER_FALLBACK_WINDOWS` | 3 in a row | Chosen | A report needs at least 6 s of sustained cost, the kind that makes a game run slower. |

The largest window cost the rule computes without saturating is 2^64 - 1 µs; a window's counts would need
more than 5.7 x 10^15 readbacks to reach it, and `nk_render_fallback_cost_us` returns that limit rather
than a wrapped value if they ever did.

For scale (measured with this report's first version, on the GPU GE with `SR_GPU_STATS=1`): the Hot Shots Tennis rally drew
39,283,321 GPU primitives over 11,674 presents, 3,365 a present (its title screen 33,953 over 3,507,
about 10 a present; both routes together 39,317,274 over 15,181, 2,590 a present). LittleBigPlanet, a
play route run twice in Authentic, drew 33,945,546 over 10,243 presents, 3,314 a present (3,366 and 3,262
in the two runs). The primitive threshold, about 33 a present, is then about 1 % of such a scene; the
rule does not depend on that share.

Neither title drew a primitive in software or took a fallback readback on those routes, so neither
reports anything and no new renderer code runs for them. Their data cannot place the thresholds (no
fallback to measure); the costs come from the earlier runs, and the thresholds should be checked again on
a title whose GPU path falls back.

To measure again: run a title on the GPU GE with `SR_GPU_STATS=1`. Each accepted present that handed
anything to the software renderer prints `GEGPU_FALLBACK present gpu=<n>` followed by
`<reason>=<software primitives>/<readbacks>` for each reason it had, then, when `color_test` was one,
its causes in a token of their own, `color_test_cause=<cause>:<software primitives>/<readbacks>,...`
(`GEGPU_CTEST_*` in `ge_gpu.h`, `gegpu_color_test_counts`, #3283: `gouraud`, `fog`, `mip_levels`,
`filter`, `line_func`, `run`; a primitive with more than one counts under the first). A present that
did not hand anything over prints nothing. Count the presents (the perf CSV or the run's frame count), sum the lines over windows of
presents and compare with the rule. At shutdown the `GEGPU_FALLBACK_SUMMARY` lines give the whole run's
totals by reason and cause.

## Environment variables

- `SR_GPU_GE=1` — enable the GPU rasterizer (SDL3 build only). The runtime's default is off,
  but the player sets it for every launch, so a player run always has it on.
- `SR_GPU_SCALE=1..8` — the integer render scale the renderer starts with (`SR_RESOLUTION_SCALE` is the
  other spelling); default 1. An Enhanced or Ace run can change it from the pause menu
  (`gegpu_set_render_scale`, `docs/ENHANCEMENT_CONTRACT.md` 10.25). See [Render scale and render targets read as textures](#render-scale-and-render-targets-read-as-textures-2052).
- `SR_GPU_NORTT=1` — read every render target used as a texture back through guest VRAM at 1x,
  instead of binding the target image (debug bisect).
- `SR_GPU_LOG=1` — one line per flush (reason, batches, verts, target).
- `SR_GPU_SUBMIT_BATCH=1..128` — recorded GE ops (render batches, destination snapshot
  copies, ring uploads) that share one `vkQueueSubmit`; default 128, out-of-range values keep
  the default, and `8` restores the schedule used before #827. A submission granularity, not
  an ordering boundary: all GE work stays on one queue with its barriers recorded in the
  stream, and every CPU-visible consumer (readback, presentation, capture, destruction,
  software fallback) closes the open command buffer itself. A larger limit trades CPU/GPU
  overlap inside one command buffer for fewer submits and fence waits.
- `SR_GPU_SYNC_SUBMIT=1` — exact synchronous fallback: one op per submit, each waited on.
- `SR_GPU_DST_READ=snapshot|interlock` — the destination-read path (#2109), read before the
  device is made. Unset, the interlock is taken where the device has it; an unknown value says
  so once and gets the same default. A forced path the device lacks is refused with its reason,
  and the snapshot path runs.
- `SR_GPU_DYNAMIC_STATE=0|1|depth` — one pipeline for each PSP state, or one that all of them share (#4076); read
  before the device is made. With `1`, a device with `VK_EXT_extended_dynamic_state`,
  `VK_EXT_extended_dynamic_state3` and their features for the blend enable, the blend equation and the write
  mask gets blend, culling and depth while the batches are recorded. By default a game then needs three pipelines at
  most, one for ordinary draws and two for the interlock's (depth tested by the pipeline or by the shader),
  and the renderer makes them at its start, so the first draw of a new state has nothing to compile. With `depth=32` there are
  up to four, made at the start too; those that `SR_GPU_TNL` and `SR_GPU_KILL_VARIANTS` add are made at
  their first draw. A device with the first extension alone (Intel's Windows driver, phones) gets culling and depth so, and
  needs a pipeline for each way to blend and each write mask; `depth` takes that way on any device. Unset, it is on for NVIDIA's own
  driver, Intel's Windows driver (culling and depth) and Mesa's software driver, where the self-test draws the
  same pictures both ways (`gpu-coherence-selftest`, `pipe-shared`; the legs over a pipeline cache or a list of
  pipelines run with one for each state, except for `pipeline-clear-prewarm-cold`, `-warm` and `special-cache`).
  To add a driver, run `gpu_coherence_selftest --dynamic-state 1` on it and name it in `sdl3vk.c`,
  `dynamic_state_most`. `gegpu: pipelines:` says at the start which way the run takes.
- `SR_GPU_SPECIAL_PIPELINES=0|1|2` — [special pipelines](#special-pipelines): 0 makes none, 1 (as unset) has the worker make them, 2 makes
  each at the first draw that needs it, which waits for it (the self-tests). `gegpu: special pipelines: exit` says how many states got one,
  how long that took, how long the game waited for first ones, and how many batches came before theirs was ready.
- `SR_GPU_READBACK_FULL=1` — copy the whole scaled target on a readback to guest memory, the
  reference path for the default copy of the rows guest memory keeps (#323).
- `SR_GPU_PIPELINE_CACHE=0` — run without the pipeline cache in `<data root>/cache/gegpu`
  (on by default; `on` or `1` keep it, any other value is refused). One start line says
  whether the file was loaded, absent or discarded and why; one exit line says whether it was
  saved and how long pipeline creation took, in all and at the longest. The guest waits for a
  pipeline the cache does not hold, so in play one creation longer than a display period (16.7 ms) prints
  its own line when it happens, with the pipeline's key (#4076). After 32 such lines the rest are only
  counted in the exit line.
- In **Settings > Performance mode > Experimental**, Discard-free draws, Check graphics and Prepare pipelines
  set the next three variables to `1` or `0` for each game. Each inherits its value until the player
  changes that switch. The launcher leaves `SR_GPU_NO_PREWARM` alone.
- `SR_GPU_KILL_VARIANTS=1` — discard-free pipelines (#2578), off by default; unset it to go back. A
  shader that may discard keeps many GPUs from finishing the depth test before it runs, so a batch
  whose PSP state can drop no pixel is drawn with a module that has no discard. `frag_may_kill` decides
  from the state alone: the depth range is the whole 0-65535 or the draw is in through mode; the alpha
  test is off or passes every alpha (ALWAYS, GEQUAL 0, LEQUAL the mask, EQUAL under an empty mask);
  there is no color test and no logic operation; and the stencil test is off, ALWAYS, or stores on a
  fail. The module is the embedded `psp_frag.inc` with each `OpKill` replaced by `OpUnreachable` at
  start, so it needs no shader file of its own. The interlock variant (`psp_frag_rmw.inc`) has none:
  the batches it draws keep their discards. The picture is the same bytes either way
  (`gpu-coherence-selftest`, `kill-variants` and the whole suite with the switch on). At 2x the test
  compares the two settings at the same scale. Only 1x also compares against `ge.c`. The
  `tex-projection` and `tex-declared-size` checks skip higher scales because their pixels assume
  a sample at the centre. One start line and one exit line give the counts.
- `SR_GPU_STARTUP_CHECK=1` — the start-up check (#2578), off by default; unset it or set `0` to skip
  it. Before the first frame the GPU draws six 16x4 pictures into an image of the check's own (a
  texture, the dither onto a 5650 target, the alpha test, the depth test, a fixed-function blend, and a
  stencil test with a blend on this run's destination-read path) and each is compared with what `ge.c`
  gives: equal, or within 2 per channel for the fixed-function blend. When one differs the renderer
  prints one line, does not start, and the run goes on with the software renderer and the notice it
  shows for any renderer that did not start. A good device logs one line with the time. `fail` pretends
  a wrong picture; another value is refused and nothing is checked. The check touches no guest memory,
  cache or counter; one that cannot run says so and decides nothing.
- `SR_GPU_PREWARM=1` — pipelines made ahead (#2578), off by default; `SR_GPU_NO_PREWARM=1` keeps it off
  whatever this says. The keys of the pipelines a title used are kept in
  `gegpu-<vendor>-<device>-<disc ID>.vkpk` beside the pipeline cache, behind the same header and checks
  (GPU, driver, shader set, size, checksum) and a schema of its own, and every field of every key is
  checked before use. At the next start one low-priority worker thread makes them while the game loads. A
  draw takes a finished pipeline, and makes its own when the worker has not finished it: it never waits.
  The renderer's shutdown and a run that ends by `exit()` join the worker before anything it uses goes
  (`docs/ARCHITECTURE.md`, "Runtime host-thread audit"). A refused list is one line and a new list at exit. It needs the pipeline cache. A new `PipeKey` field
  needs its range in `prewarm_rec_valid`, which a static assertion asks for. One start line and one
  exit line give the counts.
- `SR_VIDEO=gdi` — Phase-0 fallback to the classic GDI window.
- `SR_VULKAN_VALIDATION=1` — enable the `VK_LAYER_KHRONOS_validation` messenger (fail-closed
  if the layer is requested but missing). `gpu-coherence-selftest` fails a leg in which the layer
  reported an error, and runs selected legs under it with synchronization validation by itself
  (`--validation`). See `docs/DEBUGGING.md` (Quick recipes) for that run and for FBSNAP/FBDUMP
  capture controls.

## PSP/GE semantics that MUST carry over (hard-won, see ge.c comments)

1. Primitive acceptance: whole-triangle drops on out-of-grid / z-range vertices
   (oor/ozp/ozn, depth-clamp on/off variants) happen **before** rasterization.
2. Near clip only against z >= -w; clip-created vertices outside the 4096-grid kill their
   sub-triangle (PPSSPP `clip_interpolate` rule).
3. Culling is submission-order: rasterizer keeps positive-winding only; cull mode reverses
   order, strips flip per parity. Map to VK_CULL_MODE with care (or pre-flip on CPU).
4. Depth: 16-bit, often inverted range (viewport zscale < 0), GEQUAL tests, minz/maxz is a
   per-pixel *discard* range, not a clamp.
5. CLUT-format quirks, swizzled textures, color-double texfunc bit, alpha 0..0xFF with
   0x80 = 1.0 semantics in blending.
