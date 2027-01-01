# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2025-2026 the psp-recomp authors
# Copyright (C) 2026 the Nakagawa Recomp authors
# Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
# Modified by Nakagawa Recomp contributors since 2026-07-19.
# See NOTICE.md for upstream lineage and modification provenance.

# Split out of the root Makefile (#1531), text unchanged: production, showcase, display and title smoke gates and the platform ladders.
# The root Makefile includes it at a fixed point among its mk/ files; make reads them in that order, so moving the include can change what `:=` assignments and rule prerequisites see.

# Two-phase build: `pipeline` (codegen) must finish and write the chunk .c files
# BEFORE `compile` is parsed, because CHUNK_OBJS is derived via $(wildcard) and is
# resolved at parse time. A single "all: pipeline compile" pass expands CHUNK_OBJS to
# empty (no .c exist yet) and never compiles the chunks on a clean build. Splitting into
# two make invocations makes a from-scratch build regenerate correctly.
all:
	$(MAKE) pipeline
	$(MAKE) compile

production-smoke:
	"$(PYTHON)" $(PRODUCTION_SMOKE_GENERATOR) generate --out-dir $(PRODUCTION_SMOKE_FIXTURE)
	$(MAKE) all \
		GAME_NAME=production_smoke \
		GAME_ELF=$(PRODUCTION_SMOKE_PRX) \
		GAME_BASE=0x08804000 \
		GAME_ENTRY=0x08804000 \
		GAME_PSP_HEADER=$(PRODUCTION_SMOKE_PSP) \
		GAME_EXTRA_ELFS= TITLE_MANIFEST= \
		BUILD_DIR=$(PRODUCTION_SMOKE_DIR) \
		FUNCS_PER_CHUNK=1 PUBLIC_SAFE=1 \
		LINK_MAP=$(PRODUCTION_SMOKE_MAP)
	"$(PYTHON)" $(PRODUCTION_SMOKE_GENERATOR) verify --build-dir $(PRODUCTION_SMOKE_DIR) --mode aot
	"$(PYTHON)" $(PRODUCTION_SMOKE_GENERATOR) run --build-dir $(PRODUCTION_SMOKE_DIR) --mode aot
	"$(PYTHON)" $(PRODUCTION_SMOKE_GENERATOR) refuse-channel --build-dir $(PRODUCTION_SMOKE_DIR) --mode aot

# Run the same smoke with the executable staged into a fresh directory outside
# the build tree (#294): a launcher/staging path bug must fail here, not only in
# the build-tree spelling.
production-smoke-staged: production-smoke
	"$(PYTHON)" $(PRODUCTION_SMOKE_GENERATOR) run-staged --build-dir $(PRODUCTION_SMOKE_DIR) --mode aot

production-smoke-clean:
	$(MAKE) BUILD_DIR=$(PRODUCTION_SMOKE_DIR) clean

showcase:
	"$(PYTHON)" tests/fixtures/showcase/showcase.py build
	"$(PYTHON)" tests/fixtures/showcase/showcase.py audit

# The smoke starts Breakout again from the launcher to check that its save loads (#5737).
showcase-smoke showcase-linux: export NK_SHOWCASE_PLAYER = $(PLAYER_EXE)
showcase-smoke: showcase player
	"$(PYTHON)" tests/fixtures/showcase/showcase.py smoke

# The same showcase route on a POSIX host, with no WSL hop: PSPDEV builds the
# guest PRX directly, `make all` (GAME_NAME/GAME_ELF/... exactly as the package
# route drives it) links the runtime with gcc/SDL3/Vulkan, and the smoke runs
# both demos headlessly. This is the Linux CI gate: it is the one target that
# proves the recompiled runtime builds AND boots AND reaches its first frame on
# Linux rather than only compiling.
#
# NK_SHOWCASE_DEMO_ROOT / NK_SHOWCASE_BUILD_ROOT move the staged output out of
# the repository for a source tree that is not a Git checkout; a real checkout
# uses the default ignored build/ tree.
showcase-linux: player
	"$(PYTHON)" tests/fixtures/showcase/showcase.py build
	"$(PYTHON)" tests/fixtures/showcase/showcase.py audit
	"$(PYTHON)" tests/fixtures/showcase/showcase.py smoke

# display-smoke builds the guest and asserts the presented framebuffer word
# headlessly. display-smoke-gui is the same image in the SDL3/Vulkan window and
# is deliberately NOT part of any aggregate gate: it needs a display.
display-smoke: DISPLAY_SMOKE_BUILD_FRAMES ?= $(DISPLAY_SMOKE_FRAMES)
display-smoke:
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) generate --out-dir $(DISPLAY_SMOKE_FIXTURE) \
		--frames $(DISPLAY_SMOKE_BUILD_FRAMES) $(DISPLAY_SMOKE_LAYOUT_FLAGS)
	$(MAKE) all \
		GAME_NAME=$(DISPLAY_SMOKE_NAME) \
		GAME_ELF=$(DISPLAY_SMOKE_PRX) \
		GAME_BASE=$(DISPLAY_SMOKE_BASE) \
		GAME_ENTRY=$(DISPLAY_SMOKE_BASE) \
		GAME_PSP_HEADER=$(DISPLAY_SMOKE_PSP) \
		GAME_EXTRA_ELFS= TITLE_MANIFEST= \
		BUILD_DIR=$(DISPLAY_SMOKE_DIR) \
		FUNCS_PER_CHUNK=1 PUBLIC_SAFE=1
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) verify --build-dir $(DISPLAY_SMOKE_DIR)

# display-smoke-run is the aggregate source-owned gate: it runs the guest-only
# scheduler route and the --sched --gui route through the explicit no-window
# presenter, then records and compares GE/present events from the same guest, and records a
# video (videorec, #1273) to prove a recording leaves the guest unchanged. The
# alternating-surface control records complete frames. The original guest paints
# its active surface, so its recorder check compares against submitted pictures.
# Both use the stalling fake encoder and deterministic clock. cheats-relocated runs the guest at its
# manifest's 0x08810000 with cheats on: a PSP loads the image at 0x08804000, so every cheat is
# refused by name and nothing is written.
display-smoke-run: display-smoke
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) run --build-dir $(DISPLAY_SMOKE_DIR)
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) run --build-dir $(DISPLAY_SMOKE_DIR) --gui --offscreen
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) vramdump --build-dir $(DISPLAY_SMOKE_DIR)
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) flight --build-dir $(DISPLAY_SMOKE_DIR)
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) cheats-relocated --build-dir $(DISPLAY_SMOKE_DIR)
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) savestate --build-dir $(DISPLAY_SMOKE_DIR)
	$(CC) -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/rt -DSR_VIDEOREC_SELFTEST -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		-o $(DISPLAY_SMOKE_DIR)/videorec_fake_ffmpeg.exe tests/native/videorec_selftest.c src/rt/videorec.c
	$(MAKE) DISPLAY_SMOKE_DIR="$(DISPLAY_SMOKE_RECORD_DIR)" DISPLAY_SMOKE_LAYOUT_FLAGS=--double-buffer display-smoke
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) videorec --build-dir $(DISPLAY_SMOKE_RECORD_DIR) \
		--fake-ffmpeg $(DISPLAY_SMOKE_DIR)/videorec_fake_ffmpeg.exe
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) videorec --build-dir $(DISPLAY_SMOKE_DIR) --in-place \
		--fake-ffmpeg $(DISPLAY_SMOKE_DIR)/videorec_fake_ffmpeg.exe
	$(MAKE) display-smoke-direct-state-run
	$(MAKE) display-smoke-timing-package
	$(MAKE) display-smoke-cheats-base0
	$(MAKE) display-smoke-twin-refusal-run
	$(MAKE) display-smoke-display-refusal-run
	$(MAKE) display-smoke-glyphs-run

# display-smoke-twin-refusal (#2150) links the display-smoke title's runtime objects, driver.c's
# main included, with a C guest in place of the recompiled one (generate.py twin-refusal-title), and
# runs it as the player starts a title whose Ace line asks for the twin, with the software
# renderer's twin allocation refused: the event file must hold the allocation_failed refusal that
# only driver.c's registration (ge_set_twin_refusal_report) writes. The guest's link wraps calloc
# with gpu-coherence-selftest's conditional option (GPU_COHERENCE_WRAP_CALLOC_LDFLAGS); Apple's ld64
# has no --wrap, so there it prints a named SKIP.
# display-smoke-run ends with it, so hosted CI runs it wherever it runs the display smoke.
DISPLAY_SMOKE_TWIN_TITLE = $(DISPLAY_SMOKE_DIR)/twin-refusal-title
DISPLAY_SMOKE_TITLE_ARGS = GAME_NAME=$(DISPLAY_SMOKE_NAME) GAME_ELF=$(DISPLAY_SMOKE_PRX) \
	GAME_BASE=$(DISPLAY_SMOKE_BASE) GAME_ENTRY=$(DISPLAY_SMOKE_BASE) GAME_PSP_HEADER=$(DISPLAY_SMOKE_PSP) \
	GAME_EXTRA_ELFS= TITLE_MANIFEST= BUILD_DIR=$(DISPLAY_SMOKE_DIR) FUNCS_PER_CHUNK=1 PUBLIC_SAFE=1
display-smoke-twin-refusal: display-smoke
	$(MAKE) display-smoke-twin-refusal-run

display-smoke-twin-refusal-run:
ifeq ($(NK_TARGET_OS)-$(HOST_KIND),posix-Darwin)
	@echo "DISPLAY_SMOKE_TWIN_REFUSAL status=SKIP reason=no_link_wrap (Apple's ld64 has no --wrap)"
else
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) twin-refusal-title --out $(DISPLAY_SMOKE_TWIN_TITLE).c
	$(MAKE) $(DISPLAY_SMOKE_TITLE_ARGS) display-smoke-twin-refusal-link
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) twin-refusal --build-dir $(DISPLAY_SMOKE_DIR)
endif

# nk_smoke_link_objects(response file, objects): the refusal links name the runtime's objects in a
# response file, as the title link does (LINK_OBJECTS_RSP): below a build folder with a long name
# the paths alone overrun the Windows command line (#5963). A dry run writes nothing.
nk_smoke_link_objects = $(if $(findstring n,$(firstword -$(MAKEFLAGS))),,$(file >$(1),$(subst \,/,$(2))))

# Only display-smoke-twin-refusal-run calls it, with the display-smoke title's arguments, so the
# runtime objects are the ones display-smoke built and nothing is compiled again.
display-smoke-twin-refusal-link: $(RT_GE_O) $(RT_OBJS) $(ATRAC3P_OBJS) $(BUILD_DIR)/atrac3p_bridge.o
	$(call nk_smoke_link_objects,$(BUILD_DIR)/twin-refusal-title.rsp,$(RT_GE_O) $(RT_OBJS) $(ATRAC3P_OBJS) $(BUILD_DIR)/atrac3p_bridge.o)
	$(CC) $(CFLAGS) $(LDFLAGS) $(RUNTIME_RUNPATH_FLAGS) $(GPU_COHERENCE_WRAP_CALLOC_LDFLAGS) -o $(BUILD_DIR)/twin-refusal-title$(EXE_EXT) \
		$(BUILD_DIR)/twin-refusal-title.c @$(BUILD_DIR)/twin-refusal-title.rsp $(LIBS)

# display-smoke-display-refusal (#4545) links the display-smoke title's runtime objects, driver.c's
# main included, with a C guest (generate.py display-refusal-title) and wraps
# vkGetPhysicalDeviceSurfaceFormatsKHR so the game window's surface format list grows on every
# read, and starts it in a window as the player does: the launch must end with status 2 and one
# display-unsupported stop event before the game's first instruction, never in the GDI window or
# with no window. It needs a Vulkan device and a window (NOT_RUN without them, as on hosted CI's
# display-smoke legs); Apple's ld64 has no --wrap, so there it prints a named SKIP.
# display-smoke-run ends with it.
DISPLAY_SMOKE_DISPLAY_REFUSAL_TITLE = $(DISPLAY_SMOKE_DIR)/display-refusal-title
ifeq ($(NK_TARGET_OS)-$(HOST_KIND),posix-Darwin)
DISPLAY_SMOKE_SURFACE_FORMATS_WRAP_LDFLAGS :=
else
DISPLAY_SMOKE_SURFACE_FORMATS_WRAP_LDFLAGS := -Wl,--wrap=vkGetPhysicalDeviceSurfaceFormatsKHR
endif
display-smoke-display-refusal: display-smoke
	$(MAKE) display-smoke-display-refusal-run

display-smoke-display-refusal-run:
ifeq ($(NK_TARGET_OS)-$(HOST_KIND),posix-Darwin)
	@echo "DISPLAY_SMOKE_DISPLAY_REFUSAL status=SKIP reason=no_link_wrap (Apple's ld64 has no --wrap)"
else
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) display-refusal-title --out $(DISPLAY_SMOKE_DISPLAY_REFUSAL_TITLE).c
	$(MAKE) $(DISPLAY_SMOKE_TITLE_ARGS) display-smoke-display-refusal-link
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) display-refusal --build-dir $(DISPLAY_SMOKE_DIR)
endif

# Only display-smoke-display-refusal-run calls it, with the display-smoke title's arguments.
display-smoke-display-refusal-link: $(RT_GE_O) $(RT_OBJS) $(ATRAC3P_OBJS) $(BUILD_DIR)/atrac3p_bridge.o
	$(call nk_smoke_link_objects,$(BUILD_DIR)/display-refusal-title.rsp,$(RT_GE_O) $(RT_OBJS) $(ATRAC3P_OBJS) $(BUILD_DIR)/atrac3p_bridge.o)
	$(CC) $(CFLAGS) $(LDFLAGS) $(RUNTIME_RUNPATH_FLAGS) $(DISPLAY_SMOKE_SURFACE_FORMATS_WRAP_LDFLAGS) -o $(BUILD_DIR)/display-refusal-title$(EXE_EXT) \
		$(BUILD_DIR)/display-refusal-title.c @$(BUILD_DIR)/display-refusal-title.rsp $(LIBS)

# display-smoke-glyphs (#2110) links the display-smoke title's runtime objects, driver.c's main
# included, with a C guest that draws text through the GE (generate.py ge-scene-title), and runs it
# on the turbo and the deterministic clock Authentic, without the glyphs key and with glyphs=off. At 1x
# the three must be one run byte for byte. At 4x the last two must be; Authentic may differ there in the
# picture, which Enhanced filters finer, and glyphs=on must, and in nothing else a game can tell (its
# calls, its registers, the clock, main RAM, the readbacks).
# It needs a Vulkan device (NOT_RUN without one). display-smoke-run ends with it.
DISPLAY_SMOKE_SCENE_TITLE = $(DISPLAY_SMOKE_DIR)/ge-scene-title
display-smoke-glyphs: display-smoke
	$(MAKE) display-smoke-glyphs-run

display-smoke-glyphs-run: display-smoke-scene-title
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) glyph-scene --build-dir $(DISPLAY_SMOKE_DIR)

display-smoke-scene-title:
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) ge-scene-title --out $(DISPLAY_SMOKE_SCENE_TITLE).c
	$(MAKE) $(DISPLAY_SMOKE_TITLE_ARGS) display-smoke-scene-link

# display-smoke-movie (#2111) runs the same guest's movies: a picture a frame, converted by its own
# sceMpegAvcCsc calls and shown as a GE texture, then converted into a framebuffer the GE has drawn. Each
# runs on the deterministic clock and is recorded with SR_MOVIE_UPSCALE off, fsr1 and anime4k: the guest is
# the same run with each, VRAM included, and every recorded movie picture is another one. Then a renderer
# built with NK_MOVIE_MUTANT_NO_MATCH, which never matches a decoded picture, must fail each scene. It needs
# a Vulkan device (NOT_RUN without one) and about a minute on lavapipe, so like display-smoke-anime4k it is
# part of no aggregate gate; hosted CI checks the match itself with gpu-coherence-selftest.
display-smoke-movie: display-smoke
	$(MAKE) display-smoke-scene-title
	$(MAKE) $(DISPLAY_SMOKE_TITLE_ARGS) display-smoke-scene-mutant-link
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) movie-scene --build-dir $(DISPLAY_SMOKE_DIR)
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) movie-scene-mutant --build-dir $(DISPLAY_SMOKE_DIR)

# Only display-smoke-movie calls it, after display-smoke-scene-title wrote the guest.
display-smoke-scene-mutant-link: $(RT_GE_O) $(RT_OBJS) $(ATRAC3P_OBJS) $(BUILD_DIR)/atrac3p_bridge.o
	$(CC) $(CFLAGS) -DNK_MOVIE_MUTANT_NO_MATCH -c src/rt/gpu_sdl3vk/ge_gpu.c -o $(BUILD_DIR)/ge_gpu_no_movie_match.o
	$(CC) $(CFLAGS) $(LDFLAGS) $(RUNTIME_RUNPATH_FLAGS) -o $(BUILD_DIR)/ge-scene-title-no-movie-match$(EXE_EXT) \
		$(BUILD_DIR)/ge-scene-title.c $(BUILD_DIR)/ge_gpu_no_movie_match.o $(RT_GE_O) \
		$(filter-out $(BUILD_DIR)/ge_gpu.o,$(RT_OBJS)) $(ATRAC3P_OBJS) $(BUILD_DIR)/atrac3p_bridge.o $(LIBS)

# Only display-smoke-scene-title calls it, with the display-smoke title's arguments.
display-smoke-scene-link: $(RT_GE_O) $(RT_OBJS) $(ATRAC3P_OBJS) $(BUILD_DIR)/atrac3p_bridge.o
	$(CC) $(CFLAGS) $(LDFLAGS) $(RUNTIME_RUNPATH_FLAGS) -o $(BUILD_DIR)/ge-scene-title$(EXE_EXT) \
		$(BUILD_DIR)/ge-scene-title.c $(RT_GE_O) $(RT_OBJS) $(ATRAC3P_OBJS) $(BUILD_DIR)/atrac3p_bridge.o $(LIBS)

# display-smoke-direct-state builds a guest of its own, translated with
# --state-resume, and saves it in the middle of a run (SR_DIRECT_STATE=1, #2146, #2172): a fresh
# process loads the state, replays nothing, and every later checkpoint equals the uninterrupted
# run's. Each load and each save that must be refused is refused by name, the display-smoke build,
# which has no resume points, among them. No window, GPU or game is needed, and display-smoke-run
# runs it, so hosted CI runs it wherever it runs the display smoke.
display-smoke-direct-state: display-smoke
	$(MAKE) display-smoke-direct-state-run

display-smoke-direct-state-run:
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) generate-direct --out-dir $(DISPLAY_SMOKE_DIRECT_FIXTURE)
	$(MAKE) all \
		GAME_NAME=$(DISPLAY_SMOKE_DIRECT_NAME) \
		GAME_ELF=$(DISPLAY_SMOKE_DIRECT_FIXTURE)/guest.prx \
		GAME_BASE=$(DISPLAY_SMOKE_BASE) \
		GAME_ENTRY=$(DISPLAY_SMOKE_BASE) \
		GAME_PSP_HEADER=$(DISPLAY_SMOKE_DIRECT_FIXTURE)/guest.psp \
		GAME_EXTRA_ELFS="$(DISPLAY_SMOKE_DIRECT_FIXTURE)/one.prx@runtime $(DISPLAY_SMOKE_DIRECT_FIXTURE)/two.prx@runtime" \
		TITLE_MANIFEST=$(DISPLAY_SMOKE_DIRECT_FIXTURE)/title.json \
		BUILD_DIR=$(DISPLAY_SMOKE_DIRECT_DIR) \
		FUNCS_PER_CHUNK=1 PUBLIC_SAFE=1 \
		CODEGEN_USER_ARGS=--state-resume
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) direct-state --build-dir $(DISPLAY_SMOKE_DIRECT_DIR) \
		--plain-build-dir $(DISPLAY_SMOKE_DIR)

# display-smoke-timing-package builds the same guest with a synthetic timing package (category
# timing_frame_presentation) and runs the full runtime on the no-window presenter (#3946). A run
# with the package on (SR_EXPERIMENTAL_60HZ=1) executes rewritten game logic, so it is never
# Authentic evidence: asked for the acceptance checkpoint it must refuse and name the package
# (gui.c), and its flight bundle must name the package beside an Ace line in one block that is
# valid JSON and passes the schema. The same build with the package off (the switch unset, 0 or
# 01) must not name it: its checkpoint launch gets the no-window presenter's reason, and its
# bundle has no enhancements block. No window, GPU or game is needed, and display-smoke-run runs
# it, so hosted CI runs it wherever it runs the display smoke.
display-smoke-timing-package:
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) generate --out-dir $(DISPLAY_SMOKE_TIMING_FIXTURE) \
		--frames $(DISPLAY_SMOKE_FRAMES) --timing-package
	$(MAKE) all \
		GAME_NAME=$(DISPLAY_SMOKE_TIMING_NAME) \
		GAME_ELF=$(DISPLAY_SMOKE_TIMING_FIXTURE)/guest.prx \
		GAME_BASE=$(DISPLAY_SMOKE_BASE) \
		GAME_ENTRY=$(DISPLAY_SMOKE_BASE) \
		GAME_PSP_HEADER=$(DISPLAY_SMOKE_TIMING_FIXTURE)/guest.psp \
		GAME_EXTRA_ELFS= TITLE_MANIFEST= \
		BUILD_DIR=$(DISPLAY_SMOKE_TIMING_DIR) \
		FUNCS_PER_CHUNK=1 PUBLIC_SAFE=1 \
		ENHANCEMENT_PACKAGE=$(DISPLAY_SMOKE_TIMING_FIXTURE)/timing.json
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) timing-package --build-dir $(DISPLAY_SMOKE_TIMING_DIR)

# display-smoke-cheats-base0 builds the same guest with its image at 0, as a title manifest with
# "base": 0 has its image loaded, and runs the full runtime with a CWCheat file (#2639). A cheat
# names PSP addresses, and in this layout the image is not where a PSP has it: the run must move
# the cheat that writes the image's data with the image, refuse by name the one that writes its
# translated code and the one that names memory outside the image, and leave the guest's last
# frame as it is; a second run with cheats off, and a third whose cheats are all refused, must
# leave the data byte unwritten. Only the first run's log is refused by tools/boot_gate.py
# (cheats-applied-run) and only its flight bundle carries the cheats_applied stamp (#4117). Then
# cheats-windowed runs it with cheats on in the GDI window and in a Vulkan window whose in-game
# UI cannot be made: neither can show the cheats marker, so each must refuse the cheats by name
# and leave the data byte unwritten (GDI: Windows only; Vulkan: NOT_RUN without a device).
# display-smoke-run ends with it, so hosted CI runs it wherever it runs the display smoke.
display-smoke-cheats-base0:
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) generate --out-dir $(DISPLAY_SMOKE_BASE0_FIXTURE) \
		--frames $(DISPLAY_SMOKE_FRAMES)
	$(MAKE) all \
		GAME_NAME=$(DISPLAY_SMOKE_BASE0_NAME) \
		GAME_ELF=$(DISPLAY_SMOKE_BASE0_FIXTURE)/guest.prx \
		GAME_BASE=0 \
		GAME_ENTRY=0 \
		GAME_PSP_HEADER=$(DISPLAY_SMOKE_BASE0_FIXTURE)/guest.psp \
		GAME_EXTRA_ELFS= TITLE_MANIFEST= \
		BUILD_DIR=$(DISPLAY_SMOKE_BASE0_DIR) \
		FUNCS_PER_CHUNK=1 PUBLIC_SAFE=1
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) cheats-base0 --build-dir $(DISPLAY_SMOKE_BASE0_DIR)
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) cheats-windowed --build-dir $(DISPLAY_SMOKE_BASE0_DIR)

# display-smoke-picture-gate runs the picture gate (#1845) headless: no reference gives SKIP, a run
# accepted as the reference then matches at 0.00%, and a one-pixel change to it is reported.
display-smoke-picture-gate: display-smoke
	"$(PYTHON)" tools/picture_gate.py display-smoke --build-dir $(DISPLAY_SMOKE_DIR)

display-smoke-gui:
	$(MAKE) display-smoke DISPLAY_SMOKE_BUILD_FRAMES=$(DISPLAY_SMOKE_DEMO_FRAMES)
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) run --build-dir $(DISPLAY_SMOKE_DIR) --gui

# display-smoke-fsr1 runs the fixture twice on the Vulkan presenter in a hidden window, with
# SR_PRESENT_UPSCALE off and fsr1 (#1273): the guest's flight events, its first frame and guest VRAM
# match; the fsr1 run upscaled its presents and is stamped as enhanced, and the off run is not. It
# needs a Vulkan device and a display, so like display-smoke-gui it is not part of any aggregate
# gate. Hosted CI checks the present path with gpu-capture-selftest on lavapipe instead.
display-smoke-fsr1:
	$(MAKE) display-smoke
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) fsr1 --build-dir $(DISPLAY_SMOKE_DIR)

# display-smoke-anime4k is the same two runs with SR_MOVIE_UPSCALE off and anime4k, plus a third with
# SR_PRESENT_UPSCALE=fsr1 as well, whose flight bundle must carry the stamp fsr1+movie-anime4k: the
# fixture's frames are CPU-presented, the movie upscaler's input, so the on run must count presents
# through Anime4K (#1273). Like display-smoke-fsr1 it needs a Vulkan device and a display and is part
# of no aggregate gate.
display-smoke-anime4k:
	$(MAKE) display-smoke
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) anime4k --build-dir $(DISPLAY_SMOKE_DIR)

# display-smoke-quit closes the window while the long guest still runs: the quit must stop the
# scheduler and end through the driver's teardown with exit 0 (#1377). It needs a display, so it
# is not part of any aggregate gate either. SR_VIDEO=gdi runs it on the GDI fallback. The window
# is made hidden and must not be visible (#3347); SR_WINDOW_HIDDEN=0 shows it and checks that it is.
display-smoke-quit:
	$(MAKE) display-smoke DISPLAY_SMOKE_BUILD_FRAMES=$(DISPLAY_SMOKE_DEMO_FRAMES)
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) quit --build-dir $(DISPLAY_SMOKE_DIR)

# Drive the actual native-player PLAY NOW path against the launchable fixture.
# The child opens a real window, so this is a developer/display gate rather than
# part of the headless CI aggregate. The fixture generator records the child's
# machine-readable window/first-frame evidence.
display-smoke-player: player display-smoke-run
	"$(PYTHON)" $(DISPLAY_SMOKE_GENERATOR) run-player --build-dir $(DISPLAY_SMOKE_DIR)

# A cheat file placed for the game, its cheats turned on and off in the player's Cheats panel, and two
# games the player starts (#4321): with the choice on, the guest's word holds the cheat's value and the
# marker is in a presented frame; with it off, the word is the guest's own and no marker is shown. It
# needs the package route's tools, a Vulkan device and a display (on Linux Xvfb works), so it is part of
# no aggregate gate and hosted CI does not run it. Without them it prints status=SKIP, which is not a pass.
.PHONY: display-smoke-player-cheats
display-smoke-player-cheats: private export NK_DISPLAY_SMOKE_PLAYER_CHEATS := 1
display-smoke-player-cheats:
	"$(PYTHON)" -m unittest -v tools.test_player_package_route.TestPlayerPackageRoute.test_player_cheats_file_choice_reaches_windowed_guest

display-smoke-clean:
	$(MAKE) BUILD_DIR=$(DISPLAY_SMOKE_DIR) clean
	$(MAKE) BUILD_DIR=$(DISPLAY_SMOKE_RECORD_DIR) clean
	$(MAKE) BUILD_DIR=$(DISPLAY_SMOKE_BASE0_DIR) clean
	$(MAKE) BUILD_DIR=$(DISPLAY_SMOKE_TIMING_DIR) clean
	$(MAKE) BUILD_DIR=$(DISPLAY_SMOKE_DIRECT_DIR) clean

# Public title qualification (issue #699). title-qualification validates the checked-in
# public manifests, input profiles and staging declarations without building or launching.
# title-qualification-smoke builds the source-owned display fixture and the native player,
# then launches the fixture through the player in a sandboxed user-data root and writes a
# bring-up-schema report under build/<title id>/title-qualification/.
title-qualification:
	"$(PYTHON)" tools/title_qualification.py validate

title-qualification-smoke:
	"$(PYTHON)" tools/title_qualification.py build-smoke --make "$(MAKE)" --compiler "$(CC)"

# AOT-gap mode of the same fixture: the helper is omitted from native emission
# (build-time codegen choice), so region A reaches it through the typed production
# dispatch_call() seam. Generated registration owns the executable span; the
# interpreter executes the helper and hands off to registered AOT region B, whose
# final value is asserted by the production driver.
production-smoke-gap:
	"$(PYTHON)" $(PRODUCTION_SMOKE_GENERATOR) generate --out-dir $(PRODUCTION_SMOKE_GAP_FIXTURE) --mode aot-gap
	$(MAKE) all \
		GAME_NAME=production_smoke_gap \
		GAME_ELF=$(PRODUCTION_SMOKE_GAP_FIXTURE)/guest.prx \
		GAME_BASE=0x08804000 \
		GAME_ENTRY=0x08804000 \
		GAME_PSP_HEADER=$(PRODUCTION_SMOKE_GAP_FIXTURE)/guest.psp \
		GAME_EXTRA_ELFS= TITLE_MANIFEST= \
		BUILD_DIR=$(PRODUCTION_SMOKE_GAP_DIR) \
		FUNCS_PER_CHUNK=1 PUBLIC_SAFE=1 \
		CODEGEN_USER_ARGS=$(PRODUCTION_SMOKE_GAP_CODEGEN_ARGS) \
		LINK_MAP=$(PRODUCTION_SMOKE_GAP_MAP)
	"$(PYTHON)" $(PRODUCTION_SMOKE_GENERATOR) verify --build-dir $(PRODUCTION_SMOKE_GAP_DIR) --mode aot-gap
	"$(PYTHON)" $(PRODUCTION_SMOKE_GENERATOR) run --build-dir $(PRODUCTION_SMOKE_GAP_DIR) --mode aot-gap

production-smoke-gap-clean:
	$(MAKE) BUILD_DIR=$(PRODUCTION_SMOKE_GAP_DIR) clean

perf-benchmark:
	"$(PYTHON)" tools/run_perf_benchmarks.py --make "$(MAKE)" --python "$(PYTHON)" --output "$(BUILD_DIR)/perf-benchmark" --overhead

# ---------------------------------------------------------------------------
# Source-owned second-platform workload ladder.
#
# tests/fixtures/platform_ladder/generate.py emits seven deliberately non-HST guest
# identities (see that module's docstring) and drives each one through the
# ordinary two-phase `all` target with PUBLIC_SAFE=1, no title manifest, no
# SR_DATAROOT, no extra spans, and no compatibility overrides. Each workload
# has its own base address, entry placement, import identity, segment/BSS
# layout, and expected result word. Every positive workload, ladder-gap
# included, is an ordinary PASS; the Title-2 unsupported-NID control must exit
# through the production fatal boundary.
# ---------------------------------------------------------------------------
PLATFORM_LADDER_DIR       := $(BUILD_ROOT)/platform-ladder
PLATFORM_LADDER_GENERATOR := tests/fixtures/platform_ladder/generate.py

PL_ZERO_BASE   := 0x08940000
PL_RELOC_BASE  := 0x088C0000
PL_SCHED_BASE  := 0x08900000
PL_FPU_BASE    := 0x08980000
PL_FS_BASE     := 0x089C0000
PL_TITLE2_BASE := 0x08A40000
PL_TITLE2_NEGATIVE_BASE := 0x08A80000
PL_OVERLAY_BASE := 0x08804000
PL_OVERLAY_FIXTURE := $(PLATFORM_LADDER_DIR)/ladder-overlay/fixture
PL_TWINS_BASE := 0x08B00000
PL_TWINS_FIXTURE := $(PLATFORM_LADDER_DIR)/ladder-twins/fixture

platform-ladder: platform-ladder-zero platform-ladder-reloc platform-ladder-gap platform-ladder-sched platform-ladder-fpu platform-ladder-fs platform-ladder-fs-negative platform-ladder-title2 platform-ladder-title2-negative platform-ladder-overlay platform-ladder-twins

platform-ladder-zero:
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) generate --workload ladder-zero --out-dir $(PLATFORM_LADDER_DIR)/ladder-zero/fixture
	$(MAKE) all \
		GAME_NAME=pl_zero \
		GAME_ELF=$(PLATFORM_LADDER_DIR)/ladder-zero/fixture/guest.prx \
		GAME_BASE=$(PL_ZERO_BASE) \
		GAME_ENTRY=0x08940040 \
		GAME_EXTRA_ELFS= TITLE_MANIFEST= \
		BUILD_DIR=$(PLATFORM_LADDER_DIR)/ladder-zero \
		FUNCS_PER_CHUNK=2 PUBLIC_SAFE=1
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) verify --workload ladder-zero --build-dir $(PLATFORM_LADDER_DIR)/ladder-zero
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) run --workload ladder-zero --build-dir $(PLATFORM_LADDER_DIR)/ladder-zero

platform-ladder-reloc:
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) generate --workload ladder-reloc --out-dir $(PLATFORM_LADDER_DIR)/ladder-reloc/fixture
	$(MAKE) all \
		GAME_NAME=pl_reloc \
		GAME_ELF=$(PLATFORM_LADDER_DIR)/ladder-reloc/fixture/guest.prx \
		GAME_PSP_HEADER=$(PLATFORM_LADDER_DIR)/ladder-reloc/fixture/guest.psp \
		GAME_BASE=$(PL_RELOC_BASE) \
		GAME_ENTRY=0x088C0020 \
		GAME_EXTRA_ELFS= TITLE_MANIFEST= \
		BUILD_DIR=$(PLATFORM_LADDER_DIR)/ladder-reloc \
		FUNCS_PER_CHUNK=2 PUBLIC_SAFE=1
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) verify --workload ladder-reloc --build-dir $(PLATFORM_LADDER_DIR)/ladder-reloc
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) run --workload ladder-reloc --build-dir $(PLATFORM_LADDER_DIR)/ladder-reloc

# AOT-gap mode of ladder-reloc's tier chain: the interior callee is omitted
# from native emission so the call reaches the ordinary production dispatch()
# interpreter seam. Expected result is byte-identical to the intended guest.
platform-ladder-gap:
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) generate --workload ladder-gap --out-dir $(PLATFORM_LADDER_DIR)/ladder-gap/fixture
	$(MAKE) all \
		GAME_NAME=pl_gap_chain \
		GAME_ELF=$(PLATFORM_LADDER_DIR)/ladder-gap/fixture/guest.prx \
		GAME_PSP_HEADER=$(PLATFORM_LADDER_DIR)/ladder-gap/fixture/guest.psp \
		GAME_BASE=0x08A00000 \
		GAME_ENTRY=0x08A00010 \
		GAME_EXTRA_ELFS= TITLE_MANIFEST= \
		BUILD_DIR=$(PLATFORM_LADDER_DIR)/ladder-gap \
		FUNCS_PER_CHUNK=2 PUBLIC_SAFE=1 \
		CODEGEN_USER_ARGS=--omit-aot=0x08A00060
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) verify --workload ladder-gap --build-dir $(PLATFORM_LADDER_DIR)/ladder-gap
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) run --workload ladder-gap --build-dir $(PLATFORM_LADDER_DIR)/ladder-gap

platform-ladder-sched:
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) generate --workload ladder-sched --out-dir $(PLATFORM_LADDER_DIR)/ladder-sched/fixture
	$(MAKE) all \
		GAME_NAME=pl_sched \
		GAME_ELF=$(PLATFORM_LADDER_DIR)/ladder-sched/fixture/guest.prx \
		GAME_PSP_HEADER=$(PLATFORM_LADDER_DIR)/ladder-sched/fixture/guest.psp \
		GAME_BASE=$(PL_SCHED_BASE) \
		GAME_ENTRY=0x08900010 \
		GAME_EXTRA_ELFS= TITLE_MANIFEST= \
		BUILD_DIR=$(PLATFORM_LADDER_DIR)/ladder-sched \
		FUNCS_PER_CHUNK=2 PUBLIC_SAFE=1
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) verify --workload ladder-sched --build-dir $(PLATFORM_LADDER_DIR)/ladder-sched
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) run --workload ladder-sched --build-dir $(PLATFORM_LADDER_DIR)/ladder-sched

platform-ladder-fpu:
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) generate --workload ladder-fpu --out-dir $(PLATFORM_LADDER_DIR)/ladder-fpu/fixture
	$(MAKE) all \
		GAME_NAME=pl_fpu \
		GAME_ELF=$(PLATFORM_LADDER_DIR)/ladder-fpu/fixture/guest.prx \
		GAME_PSP_HEADER=$(PLATFORM_LADDER_DIR)/ladder-fpu/fixture/guest.psp \
		GAME_BASE=$(PL_FPU_BASE) \
		GAME_ENTRY=0x08980008 \
		GAME_EXTRA_ELFS= TITLE_MANIFEST= \
		BUILD_DIR=$(PLATFORM_LADDER_DIR)/ladder-fpu \
		FUNCS_PER_CHUNK=2 PUBLIC_SAFE=1
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) verify --workload ladder-fpu --build-dir $(PLATFORM_LADDER_DIR)/ladder-fpu
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) run --workload ladder-fpu --build-dir $(PLATFORM_LADDER_DIR)/ladder-fpu

platform-ladder-fs:
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) generate --workload ladder-fs --out-dir $(PLATFORM_LADDER_DIR)/ladder-fs/fixture
	$(MAKE) all \
		GAME_NAME=pl_fs \
		GAME_ELF=$(PLATFORM_LADDER_DIR)/ladder-fs/fixture/guest.prx \
		GAME_PSP_HEADER=$(PLATFORM_LADDER_DIR)/ladder-fs/fixture/guest.psp \
		GAME_BASE=$(PL_FS_BASE) \
		GAME_ENTRY=0x089C0018 \
		GAME_EXTRA_ELFS= TITLE_MANIFEST= \
		BUILD_DIR=$(PLATFORM_LADDER_DIR)/ladder-fs \
		FUNCS_PER_CHUNK=2 PUBLIC_SAFE=1
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) verify --workload ladder-fs --build-dir $(PLATFORM_LADDER_DIR)/ladder-fs
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) run --workload ladder-fs --build-dir $(PLATFORM_LADDER_DIR)/ladder-fs

# Negative control: same executable and guest, but the payload file is absent.
# sceIoOpen must fail visibly and the guest must store the failure sentinel.
platform-ladder-fs-negative: platform-ladder-fs
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) run --workload ladder-fs --build-dir $(PLATFORM_LADDER_DIR)/ladder-fs --negative

platform-ladder-title2:
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) generate --workload ladder-title2 --out-dir $(PLATFORM_LADDER_DIR)/ladder-title2/fixture
	$(MAKE) all \
		GAME_NAME=pl_title2 \
		GAME_ELF=$(PLATFORM_LADDER_DIR)/ladder-title2/fixture/guest.prx \
		GAME_PSP_HEADER=$(PLATFORM_LADDER_DIR)/ladder-title2/fixture/guest.psp \
		GAME_BASE=$(PL_TITLE2_BASE) \
		GAME_ENTRY=0x08A40020 \
		GAME_EXTRA_ELFS= TITLE_MANIFEST= \
		BUILD_DIR=$(PLATFORM_LADDER_DIR)/ladder-title2 \
		FUNCS_PER_CHUNK=2 PUBLIC_SAFE=1 \
		CODEGEN_USER_ARGS=--omit-aot=0x08A40220
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) verify --workload ladder-title2 --build-dir $(PLATFORM_LADDER_DIR)/ladder-title2
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) run --workload ladder-title2 --build-dir $(PLATFORM_LADDER_DIR)/ladder-title2

# Negative control: a real mapped import stub dispatches an absent NID through
# sr_syscall() and the production unknown-HLE scheduler boundary must exit 7.
platform-ladder-title2-negative:
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) generate --workload ladder-title2-negative --out-dir $(PLATFORM_LADDER_DIR)/ladder-title2-negative/fixture
	$(MAKE) all \
		GAME_NAME=pl_title2_negative \
		GAME_ELF=$(PLATFORM_LADDER_DIR)/ladder-title2-negative/fixture/guest.prx \
		GAME_PSP_HEADER=$(PLATFORM_LADDER_DIR)/ladder-title2-negative/fixture/guest.psp \
		GAME_BASE=$(PL_TITLE2_NEGATIVE_BASE) \
		GAME_ENTRY=0x08A80020 \
		GAME_EXTRA_ELFS= TITLE_MANIFEST= \
		BUILD_DIR=$(PLATFORM_LADDER_DIR)/ladder-title2-negative \
		FUNCS_PER_CHUNK=2 PUBLIC_SAFE=1
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) verify --workload ladder-title2-negative --build-dir $(PLATFORM_LADDER_DIR)/ladder-title2-negative
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) run --workload ladder-title2-negative --build-dir $(PLATFORM_LADDER_DIR)/ladder-title2-negative --negative

# Guest-placed modules (#704): three source-owned overlays are translated without a
# load address (@runtime) and declared runtime-placed by the fixture's title manifest.
# Together they exceed the user partition; the guest loads, starts, stops and unloads
# them in sequence, and each lands wherever the partition allocator puts it.
platform-ladder-overlay:
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) generate --workload ladder-overlay --out-dir $(PL_OVERLAY_FIXTURE)
	$(MAKE) all \
		GAME_NAME=pl_overlay \
		GAME_ELF=$(PL_OVERLAY_FIXTURE)/guest.prx \
		GAME_PSP_HEADER=$(PL_OVERLAY_FIXTURE)/guest.psp \
		GAME_BASE=$(PL_OVERLAY_BASE) \
		GAME_ENTRY=0x08804010 \
		GAME_EXTRA_ELFS="$(foreach overlay,a b c,$(PL_OVERLAY_FIXTURE)/overlay_$(overlay).prx@runtime)" \
		TITLE_MANIFEST=$(PL_OVERLAY_FIXTURE)/title.json \
		BUILD_DIR=$(PLATFORM_LADDER_DIR)/ladder-overlay \
		FUNCS_PER_CHUNK=2 PUBLIC_SAFE=1
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) verify --workload ladder-overlay --build-dir $(PLATFORM_LADDER_DIR)/ladder-overlay
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) run --workload ladder-overlay --build-dir $(PLATFORM_LADDER_DIR)/ladder-overlay

# One module with several live instances (#3974), the last one loaded from guest memory (#2640).
platform-ladder-twins:
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) generate --workload ladder-twins --out-dir $(PL_TWINS_FIXTURE)
	$(MAKE) all \
		GAME_NAME=pl_twins \
		GAME_ELF=$(PL_TWINS_FIXTURE)/guest.prx \
		GAME_PSP_HEADER=$(PL_TWINS_FIXTURE)/guest.psp \
		GAME_BASE=$(PL_TWINS_BASE) \
		GAME_ENTRY=0x08B00010 \
		GAME_EXTRA_ELFS="$(PL_TWINS_FIXTURE)/twin.prx@runtime" \
		TITLE_MANIFEST=$(PL_TWINS_FIXTURE)/title.json \
		BUILD_DIR=$(PLATFORM_LADDER_DIR)/ladder-twins \
		FUNCS_PER_CHUNK=2 PUBLIC_SAFE=1
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) verify --workload ladder-twins --build-dir $(PLATFORM_LADDER_DIR)/ladder-twins
	"$(PYTHON)" $(PLATFORM_LADDER_GENERATOR) run --workload ladder-twins --build-dir $(PLATFORM_LADDER_DIR)/ladder-twins

platform-ladder-clean:
	$(MAKE) BUILD_DIR=$(PLATFORM_LADDER_DIR) clean

# This target is the explicit request to run the profile-zero package and runtime route, so it
# runs the route case that the Python discover suite defers to its nightly tier (docs/CI.md,
# "Python test tiers"). Without NK_TEST_TIER=full here, the hosted Windows routes step and every
# local `make profile-zero-e2e` skipped the route itself (#306).
profile-zero-e2e: export NK_TEST_TIER := full
profile-zero-e2e:
	"$(PYTHON)" -m unittest tools.test_profile_zero_e2e -v

# The generator the codegen rule runs. Overridable so the cosim mutation
# campaign can mutate the GENERATOR as well as the interpreter -- a
# differential proven against one side only is half proven. It MUST be
# defined above the codegen profile hash and the codegen rule: both expand
# it immediately, so a later definition would silently expand to empty.
CODEGEN_TOOL ?= tools/codegen.py

# Resolve the build-profile inputs before hashing so one Python process can reuse
# compiler identities and the shared ABI-header digest for all three profiles.
# Keep these definitions before the profile stamp targets below; their values and
# order are part of the existing profile identities.
# ge.c: software comparison rasterizer with PPSSPP-derived behavior. -O2 for speed.
GE_CFLAGS ?= -O2 -fno-math-errno -Wall -Wextra -Isrc/rt -DSR_SDL3VK
# Optional sparse front-end attribution is absent from normal GE builds. ge.c is also a
# portable-core source, so the define reaches both compilations or neither.
GE_FRONTEND_PROFILE ?= 0
ifeq ($(GE_FRONTEND_PROFILE),1)
override GE_CFLAGS += -DSR_GE_FRONTEND_PROFILE
override PORTABLE_CORE_CFLAGS += -DSR_GE_FRONTEND_PROFILE
endif
override GE_CFLAGS += -DSR_FLIGHT_RECORDER_LINKED $(FP_CONTRACT_FLAG)
ifneq ($(strip $(REPRODUCIBLE_COMPILE_FLAG)),)
ifeq ($(filter $(REPRODUCIBLE_COMPILE_FLAG),$(GE_CFLAGS)),)
override GE_CFLAGS += $(REPRODUCIBLE_COMPILE_FLAG)
endif
endif
# A trace build compiles the runtime with the trace writer too. This must precede the
# runtime profile hash so switching TRACE rebuilds the runtime objects.
TRACE ?= 0
ifeq ($(TRACE),1)
override CFLAGS += -DSR_INSTRUCTION_TRACE
endif
# Optimization and memory-saving flags for massive machine-generated files.
# -O0: the default for ad-hoc and selftest builds. A package build passes the measured level
#   (tools/nk_core/package_cache.py PACKAGE_RECOMP_OPT, #1730).
# -fno-strict-aliasing: as the runtime. Generated code passes integer register arrays to the
#   VFPU helpers as float pointers, which -O2's type-based alias analysis must not exploit.
# -fno-var-tracking: Saves significant memory on huge functions.
# -ftrack-macro-expansion=0: Reduces memory overhead for macro-heavy code. GCC only: Clang
#   refuses the option, so it is passed only when $(CC) is not Clang (#317). GCC builds are unchanged.
RECOMP_OPT ?= -O0
# RECOMP_CC_IS_CLANG is resolved in the root Makefile beside REPRODUCIBLE_COMPILE_FLAG.
RECOMP_GCC_ONLY_FLAGS := $(if $(RECOMP_CC_IS_CLANG),,-ftrack-macro-expansion=0)
RECOMP_FLAGS ?= $(RECOMP_OPT) -w -fno-strict-aliasing -fno-var-tracking $(RECOMP_GCC_ONLY_FLAGS) $(NAN_TRAP_CFLAG)

# All three flag sets enter the object cache keys.
ifneq ($(filter 64 76,$(GAME_RAM_MIB)),)
override CFLAGS += -DSR_GAME_RAM_MIB=$(GAME_RAM_MIB)
override GE_CFLAGS += -DSR_GAME_RAM_MIB=$(GAME_RAM_MIB)
override RECOMP_FLAGS += -DSR_GAME_RAM_MIB=$(GAME_RAM_MIB)
endif

# Lite and its PC fixtures share the layout across the runtime, GE and generated code.
ifeq ($(LITE_COMPACT_MEMORY),1)
override CFLAGS += -DSR_LITE_COMPACT_MEMORY
override GE_CFLAGS += -DSR_LITE_COMPACT_MEMORY
override RECOMP_FLAGS += -DSR_LITE_COMPACT_MEMORY
endif
# An Android title is a shared library: its generated and GE objects are position
# independent, hide their symbols and keep atomics inline like the runtime's (the root Makefile
# adds the same three to CFLAGS).
ifeq ($(NK_TARGET_OS),android)
override GE_CFLAGS += -fPIC -fvisibility=hidden -mno-outline-atomics
override RECOMP_FLAGS += -fPIC -fvisibility=hidden -mno-outline-atomics
endif
override RECOMP_FLAGS += $(STACK_CENSUS_CFLAG)
override RECOMP_FLAGS += -DSR_FLIGHT_RECORDER_LINKED $(FP_CONTRACT_FLAG)
ifneq ($(strip $(REPRODUCIBLE_COMPILE_FLAG)),)
ifeq ($(filter $(REPRODUCIBLE_COMPILE_FLAG),$(RECOMP_FLAGS)),)
override RECOMP_FLAGS += $(REPRODUCIBLE_COMPILE_FLAG)
endif
endif
ifeq ($(TRACE),1)
override RECOMP_FLAGS += -DSR_INSTRUCTION_TRACE
endif
ifeq ($(PERF_AOT_INSTRUCTIONS),1)
override RECOMP_FLAGS += -DPERF_AOT_INSTRUCTIONS=1
endif
ifeq ($(VERIFY),1)
override RECOMP_FLAGS += -DSR_VERIFY
endif
export NK_RUNTIME_PROFILE_ENTRIES := CFLAGS=$(CFLAGS)$(NEWLINE)GE_CFLAGS=$(GE_CFLAGS)$(NEWLINE)TITLE_CONFIG_DIGEST=$(TITLE_CONFIG_DIGEST)$(NEWLINE)SDL3_PROVIDER=$(SDL3_PROVIDER)$(NEWLINE)SDL3_VERSION=$(SDL3_VERSION)$(NEWLINE)SDL3_DIR=$(SDL3_DIR)$(NEWLINE)SDL3_TTF=$(SDL3_TTF_AVAILABLE)$(NEWLINE)SDL3_TTF_CFLAGS=$(SDL3_TTF_CFLAGS)$(NEWLINE)PERF_AOT_INSTRUCTIONS=$(PERF_AOT_INSTRUCTIONS)

# The codegen profile's entries never travel on a command line: EXTRA_ELF_ARGS names
# every guest module, and a title with a hundred modules under a long private path
# overruns the command line a shell will accept. The entries and their order are the
# ones the --entry form used, so the hash is unchanged.
export NK_CODEGEN_PROFILE_ENTRIES := GAME_NAME=$(GAME_NAME)$(NEWLINE)GAME_BASE=$(GAME_BASE)$(NEWLINE)CODEGEN_PROFILE_ARG=$(CODEGEN_PROFILE_ARG)$(NEWLINE)EXTRA_ELF_ARGS=$(EXTRA_ELF_ARGS)$(NEWLINE)EXTRA_SPAN_ARG=$(EXTRA_SPAN_ARG)$(NEWLINE)FUNCS_PER_CHUNK=$(FUNCS_PER_CHUNK)$(NEWLINE)CODEGEN_USER_ARGS=$(CODEGEN_USER_ARGS)$(NEWLINE)CODEGEN_TOOL=$(CODEGEN_TOOL)$(CHUNK_TARGET_PROFILE_LINE)$(SYMBOL_MAP_PROFILE_LINE)$(NAME_IMPORTS_PROFILE_LINE)$(ENHANCEMENT_PACKAGE_PROFILE_LINE)
# Recipes read the exported entries from their environment (--entries-env), but GNU
# Make before 4.4 -- the Linux runners' 4.3 among them -- does not hand exported
# variables to $(shell ...), which silently hashed an empty profile there. So the
# build parse writes the same text with $(file ...) (no command line, no quoting, any
# length) beside the profile stamps in $(BUILD_DIR), which the parse-time mkdir
# creates, and hashes those files.
ifdef NK_BUILD_DIR_READY
$(file >$(BUILD_DIR)/.codegen-profile-entries,$(NK_CODEGEN_PROFILE_ENTRIES))
$(file >$(BUILD_DIR)/.runtime-profile-entries,$(NK_RUNTIME_PROFILE_ENTRIES))
_PROFILE_HASHES := $(shell "$(PYTHON)" $(BUILD_PROFILE_TOOL) hash-profiles --codegen-compiler "$(PYTHON)" --codegen-entries-file "$(BUILD_DIR)/.codegen-profile-entries" --runtime-compiler "$(CC)" --runtime-entries-file "$(BUILD_DIR)/.runtime-profile-entries" --recomp-compiler "$(CC)" --recomp-entry "RECOMP_FLAGS=$(RECOMP_FLAGS)" --recomp-entry "TRACE=$(TRACE)" --recomp-entry "PERF_AOT_INSTRUCTIONS=$(PERF_AOT_INSTRUCTIONS)" $(RECOMP_LLVM_HASH_ARG) --file "$(CPU_STATE_ABI_HEADER)")
CODEGEN_PROFILE_HASH := $(word 1,$(_PROFILE_HASHES))
RUNTIME_PROFILE_HASH := $(word 2,$(_PROFILE_HASHES))
RECOMP_PROFILE_HASH := $(word 3,$(_PROFILE_HASHES))
endif
CODEGEN_PROFILE_STAMP := $(BUILD_DIR)/.codegen-profile-$(CODEGEN_PROFILE_HASH)

$(CODEGEN_PROFILE_STAMP): $(BUILD_PROFILE_TOOL)
	"$(PYTHON)" $(BUILD_PROFILE_TOOL) record --output "$(CODEGEN_PROFILE_MANIFEST)" --section codegen --compiler "$(PYTHON)" --entries-env NK_CODEGEN_PROFILE_ENTRIES --file "$(CPU_STATE_ABI_HEADER)" --stamp "$@" --stale-glob ".codegen-profile-*" --invalidate-glob "$(BUILD_DIR)/$(GAME_NAME)_recomp*.o" --invalidate-glob "$(BUILD_DIR)/nk_lib_*.o"
