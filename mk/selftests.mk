# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2025-2026 the psp-recomp authors
# Copyright (C) 2026 the Nakagawa Recomp authors
# Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
# Modified by Nakagawa Recomp contributors since 2026-07-19.
# See NOTICE.md for upstream lineage and modification provenance.

# Split out of the root Makefile (#1531), text unchanged: the native runtime self-tests and the native-core-tests aggregate.
# The root Makefile includes it where the text used to be, so evaluation order is unchanged.

# The libraries a core-only selftest links: those of the host platform, and neither SDL3 nor
# Vulkan, which $(LIBS) names (#3603). heap-selftest, profiler-selftest, vfpu-tables-selftest,
# vfpu-interp-selftest, watchpoints-file-selftest and dispatch-isolation-selftest call neither,
# so they build and run on a host that has neither installed.
NK_CORE_SELFTEST_LIBS = $(WIN_ONLY_LIBS) $(POSIX_RUNTIME_LIBS)

# NK_HEADLESS_SDL3=1 -- run the selftests below on a POSIX host that has no SDL3 installed (a
# container or a cloud agent, where their results were otherwise NOT_RUN). They open no window
# and touch no GPU or audio device; they use only SDL3's mutexes, conditions, semaphores,
# threads, atomics and clock. tests/native/sdl3_headless.{h,c} declare and implement that part
# on pthreads; the switch puts the header behind the <SDL3/...> names those sources include and
# links the shim in place of -lSDL3 (its functions are weak, so a selftest's own SDL_GetTicksNS
# still wins, as it does over the shared library), and drops -lvulkan, which none of them uses.
# tests/native/sdl3_headless_selftest.c checks the shim's SDL3 contracts before any of them runs.
# It is opt-in and changes nothing unless set: no other target, and no build with a real SDL3,
# ever sees the shim. Make refuses the switch where SDL3 was found, under NK_REQUIRE_SDL3=1, and
# off POSIX, and beside a clean goal, which skips build discovery (Makefile), so the check below
# could not see an installed SDL3. Without the switch only the two stand-in targets exist, and
# each stops with an error naming the switch, so neither reports success having built nothing
# (the public target catalog lists both); no other target, variable or flag changes. A Python
# test covers the refusals and runs the stand-in's own selftest.
# A target that needs a window, a GPU or audio (native-core-tests as a whole, psmf-media-selftest,
# which links the presenter) is not in the list and still needs SDL3. The core-only selftests
# (NK_CORE_SELFTEST_LIBS above) need no stand-in: they link no SDL3 with or without the switch.
ifeq ($(NK_HEADLESS_SDL3),1)
NK_HEADLESS_SDL3_TARGETS := sched-selftest-one hle-thread-selftest-build
ifneq ($(NK_TARGET_OS),posix)
$(error NK_HEADLESS_SDL3=1 is for a POSIX host without SDL3 (this build targets $(NK_TARGET_OS)); build with the real SDL3 instead)
endif
ifeq ($(NK_REQUIRE_SDL3),1)
$(error NK_HEADLESS_SDL3=1 and NK_REQUIRE_SDL3=1 contradict each other: the first stands in for SDL3, the second requires it)
endif
ifneq ($(and $(filter clean distclean clean-preview,$(MAKECMDGOALS)),$(filter-out clean distclean clean-preview,$(MAKECMDGOALS))),)
$(error NK_HEADLESS_SDL3=1 is refused beside a clean goal, which skips the build discovery that checks for SDL3; run the clean goal on its own first)
endif
ifneq ($(and $(filter-out none,$(SDL3_PROVIDER)),$(if $(strip $(SDL3_ERROR)),,yes)),)
$(error NK_HEADLESS_SDL3=1 is refused: build discovery found SDL3 ($(SDL3_PROVIDER) $(SDL3_VERSION)), and a build with SDL3 uses it; drop NK_HEADLESS_SDL3)
endif
NK_HEADLESS_SDL3_DIR := $(BUILD_ROOT)/sdl3-headless
NK_HEADLESS_SDL3_HEADERS := SDL.h SDL_atomic.h SDL_error.h SDL_mutex.h SDL_stdinc.h SDL_thread.h SDL_timer.h SDL_video.h
$(NK_HEADLESS_SDL3_TARGETS): override CFLAGS += -I$(NK_HEADLESS_SDL3_DIR)/include
$(NK_HEADLESS_SDL3_TARGETS): LIBS = $(NK_HEADLESS_SDL3_DIR)/libsdl3_headless.a -lpthread $(POSIX_RUNTIME_LIBS)
$(NK_HEADLESS_SDL3_TARGETS): sdl3-headless-selftest
.PHONY: sdl3-headless-shim sdl3-headless-selftest
# Each forwarding header names the shim by its absolute path, so it resolves from any BUILD_ROOT.
sdl3-headless-shim: tests/native/sdl3_headless.h tests/native/sdl3_headless.c
	$(NK_REQUIRE_POSIX_SHELL)
	@$(call nk_mkdir,$(NK_HEADLESS_SDL3_DIR)/include/SDL3)
	@for h in $(NK_HEADLESS_SDL3_HEADERS); do \
		printf '#include "%s"\n' "$(abspath tests/native/sdl3_headless.h)" > "$(NK_HEADLESS_SDL3_DIR)/include/SDL3/$$h" || exit 1; \
	done
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -c tests/native/sdl3_headless.c -o $(NK_HEADLESS_SDL3_DIR)/sdl3_headless.o
	$(AR) rcs $(NK_HEADLESS_SDL3_DIR)/libsdl3_headless.a $(NK_HEADLESS_SDL3_DIR)/sdl3_headless.o
# The stand-in's own contract check; each headless selftest above runs it first.
sdl3-headless-selftest: sdl3-headless-shim tests/native/sdl3_headless_selftest.c
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -I$(NK_HEADLESS_SDL3_DIR)/include -o $(NK_HEADLESS_SDL3_DIR)/sdl3_headless_selftest.exe \
		tests/native/sdl3_headless_selftest.c $(NK_HEADLESS_SDL3_DIR)/libsdl3_headless.a -lpthread
	$(NK_HEADLESS_SDL3_DIR)/sdl3_headless_selftest.exe
else
sdl3-headless-shim sdl3-headless-selftest:
	$(error $@ needs NK_HEADLESS_SDL3=1, on a POSIX host without SDL3; a build with SDL3 needs no stand-in)
endif

# One configuration of the matrix. SCHED_SELFTEST_CONFIG names the flavour; the title
# configuration is generated fresh into build/<game>/title-config/<flavour>/.
SCHED_SELFTEST_CONFIG ?= generic
SCHED_SELFTEST_DIR := $(BUILD_DIR)/title-config/$(SCHED_SELFTEST_CONFIG)
SCHED_SELFTEST_MANIFEST := $(SCHED_SELFTEST_MANIFEST_$(SCHED_SELFTEST_CONFIG))
SCHED_SELFTEST_CONFIG_ARG := $(if $(strip $(SCHED_SELFTEST_MANIFEST)),--manifest $(strip $(SCHED_SELFTEST_MANIFEST)),)

# The argv-only modes (--test-pace-setup: the SR_NOVBPACE values, invalid ones exit; and
# --pause-forbidden-vtime: vtime_refresh aborts while paused) cannot run in-process, so the two
# execution tests in tools/test_sched_invariants.py run them against the binary just built.
sched-selftest-one: export NK_SCHED_SELFTEST_EXE = $(BUILD_DIR)/sched_selftest_$(SCHED_SELFTEST_CONFIG).exe
sched-selftest-one: $(TITLE_CONFIG_TOOL) tools/title_manifest.py src/rt/nested_frames.c src/rt/nested_frames.h
	"$(PYTHON)" $(TITLE_CONFIG_TOOL) $(SCHED_SELFTEST_CONFIG_ARG) --output $(SCHED_SELFTEST_DIR)/sr_title_config.h
	$(CC) $(CFLAGS) -I$(SCHED_SELFTEST_DIR) -DSR_SCHED_LIVENESS_TEST $(LDFLAGS) -o $(BUILD_DIR)/sched_selftest_$(SCHED_SELFTEST_CONFIG).exe \
		tests/native/sched_selftest.c src/rt/nested_frames.c src/rt/sr_coro.c src/rt/flight_recorder.c src/rt/title_config.c src/rt/ace.c $(LIBS)
	$(BUILD_DIR)/sched_selftest_$(SCHED_SELFTEST_CONFIG).exe
	"$(PYTHON)" -m unittest tools.test_sched_invariants.NovbpaceSemanticsTests.test_pace_setup_binary_execution tools.test_sched_invariants.PauseRuntimeAssertionTests.test_time_refresh_aborts_inside_the_pause_loop

# selftest-repeat — rerun the already built scheduler and HLE thread selftests until one fails
# (#1846). A rare ordering bug in the cooperative scheduler or the thread HLE can pass the single
# run each CI leg makes for weeks; the nightly matrix repeats them SELFTEST_REPEAT times and
# names the iteration and binary that failed. It builds nothing: run sched-selftest and
# hle-thread-selftest first, with the same GAME_NAME/BUILD_DIR. Output of a passing run is
# discarded; a failing run's output is printed. POSIX shell recipe (Linux nightly leg).
SELFTEST_REPEAT ?= 20
SELFTEST_REPEAT_EXES = $(foreach cfg,$(SCHED_SELFTEST_CONFIGS),$(BUILD_DIR)/sched_selftest_$(cfg).exe) $(BUILD_DIR)/hle_thread_selftest.exe

selftest-repeat:
	$(NK_REQUIRE_POSIX_SHELL)
	@case "$(SELFTEST_REPEAT)" in ''|*[!0-9]*|0) echo "selftest-repeat: SELFTEST_REPEAT must be a positive integer, got '$(SELFTEST_REPEAT)'" >&2; exit 2;; esac
	@for exe in $(SELFTEST_REPEAT_EXES); do \
		[ -x "$$exe" ] || { echo "selftest-repeat: $$exe is missing; run sched-selftest and hle-thread-selftest first" >&2; exit 2; }; \
	done
	@log="$(BUILD_DIR)/selftest-repeat.log"; i=1; \
	while [ "$$i" -le "$(SELFTEST_REPEAT)" ]; do \
		for exe in $(SELFTEST_REPEAT_EXES); do \
			if ! "$$exe" >"$$log" 2>&1; then \
				cat "$$log"; \
				echo "selftest-repeat: FAILED on iteration $$i of $(SELFTEST_REPEAT): $$exe" >&2; \
				exit 1; \
			fi; \
		done; \
		echo "selftest-repeat: iteration $$i of $(SELFTEST_REPEAT) passed"; \
		i=$$((i + 1)); \
	done

# heap-selftest — white-box unit tests for the guest heap allocator's boundary-tag
# coalescing (tests/native/heap_selftest.c). No game inputs needed; #includes recomp.c for
# direct access to the allocator statics and sr_heap_stats(), and drives the
# sr_newlib_malloc/free entry points (no generated code calls them since the Hot Shots
# Tennis allocator bridges were retired, #363). Asserts forward and
# backward merges, the #122 regression (a large allocation must succeed after the
# arena is fragmented and released), refusal to merge across a live block even with
# a forged boundary tag, clean payload across merge seams, bounded free-list growth
# under randomized churn, and corruption/overflow guardrails. Exit code 0 = all
# invariants hold. vfpu_tables.c is linked because the inlined recomp.c now calls
# sr_vfpu_load() and reads the VFPU LUT pointers (issue #187); without it the
# standalone binary fails to link after the table-loader integration.
heap-selftest: $(GENERIC_TITLE_CONFIG_HEADER)
	$(CC) $(CFLAGS) -I$(GENERIC_TITLE_CONFIG_DIR) $(LDFLAGS) -o $(BUILD_DIR)/heap_selftest.exe \
		tests/native/heap_selftest.c src/rt/sr_coro.c src/rt/flight_recorder.c src/rt/guest_interp.c src/rt/cpu_lle.c src/rt/domain_mode.c src/rt/stale_code.c src/rt/vfpu_tables.c src/rt/title_config.c src/rt/perf.c $(NK_CORE_SELFTEST_LIBS) -lm
	$(BUILD_DIR)/heap_selftest.exe

native-core-tests: heap-selftest

# profiler-selftest — production profiler hash-table regression suite. Exercises PC zero as a
# real key and a deliberately saturated 64-probe collision window without game inputs.
profiler-selftest: $(GENERIC_TITLE_CONFIG_HEADER)
	$(CC) $(CFLAGS) -I$(GENERIC_TITLE_CONFIG_DIR) -DSR_PROFILER_SELFTEST \
		-ffunction-sections -fdata-sections \
		-fno-asynchronous-unwind-tables -fno-unwind-tables $(LDFLAGS) \
		$(LD_GC_SECTIONS) -o $(BUILD_DIR)/profiler_selftest.exe \
		tests/native/profiler_selftest.c src/rt/recomp.c src/rt/sr_coro.c src/rt/flight_recorder.c src/rt/guest_interp.c src/rt/cpu_lle.c src/rt/domain_mode.c src/rt/stale_code.c src/rt/vfpu_tables.c src/rt/title_config.c src/rt/perf.c $(NK_CORE_SELFTEST_LIBS) -lm
	$(BUILD_DIR)/profiler_selftest.exe

# Also covers the SR_PERF line formats, PERF_AUDIO included (#1296).
native-core-tests: profiler-selftest

gui-present-selftest:
	$(CC) $(CFLAGS) -Isrc/ui -DSR_GUI_PRESENT_SELFTEST -DSR_VIDEOREC_SELFTEST -ffunction-sections -fdata-sections \
		$(LDFLAGS) $(LD_GC_SECTIONS) -o $(BUILD_DIR)/gui_present_selftest.exe \
		src/rt/gui.c src/rt/sr_coro.c src/rt/ace.c src/rt/videorec.c src/core/nk_shared_helpers.c $(LIBS)
	$(BUILD_DIR)/gui_present_selftest.exe

# vfpu-tables-selftest — fail-closed VFPU table loader regression suite (issue #187):
# SHA-256 known-answer vectors, value-domain validators against synthetic corrupt
# buffers, file-level loader tests against temporary table roots (truncated, extra
# data, wrong content of the same length, endian-swapped, missing files), repeated
# initialization and concurrent first use. No game inputs required; the success
# path validates against the committed assets/vfpu/ tables.
vfpu-tables-selftest:
	$(CC) $(CFLAGS) $(LDFLAGS) -o $(BUILD_DIR)/vfpu_tables_selftest.exe -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		tests/native/vfpu_tables_selftest.c src/rt/vfpu_tables.c $(NK_CORE_SELFTEST_LIBS)
	$(BUILD_DIR)/vfpu_tables_selftest.exe

# strbuf-selftest — unit and adversarial tests for sr_buf_append / strbuf.h.
# Exercises bounded formatting, hostile cursors, negative returns, canary bounds,
# and golden trace formatting invariants.
strbuf-selftest:
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -Isrc/rt $(REPRODUCIBLE_COMPILE_FLAG) $(REPRODUCIBLE_LINK_FLAG) \
		-o $(BUILD_DIR)/strbuf_selftest.exe tests/native/strbuf_selftest.c
	$(BUILD_DIR)/strbuf_selftest.exe

# xr-selftest — the OpenXR (VR) module in src/rt/xr/ against a fake OpenXR runtime (issue
# #791): named refusals, the session state machine, the latest-frame mailbox, frame-loop
# decoupling from the producer, and the layout maths. No headset, loader or game needed;
# not reachable from the player. Built with -Wpedantic: the module converts no function
# pointer to or from an object pointer.
xr-selftest:
	$(CC) -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/rt $(REPRODUCIBLE_COMPILE_FLAG) $(REPRODUCIBLE_LINK_FLAG) \
		-o $(BUILD_DIR)/xr_selftest.exe tests/native/xr_selftest.c \
		src/rt/xr/nk_xr.c src/rt/xr/nk_xr_mailbox.c src/rt/xr/nk_xr_layout.c -lm
	$(BUILD_DIR)/xr_selftest.exe

native-core-tests: xr-selftest

# watchpoints-file-selftest — bounded parser regression for the derived
# watchpoints.json runtime artifact (issue #188): the canonical JSON
# fixture round-trips into the expected native watchpoint set, plus fail-closed
# cases (wrong version/format, malformed JSON, out-of-range/reversed/oversized
# spans, bad labels, duplicates, over-capacity lists, escapes) and the legacy
# bare-array form. No game inputs required.
watchpoints-file-selftest:
	$(CC) $(CFLAGS) $(LDFLAGS) -o $(BUILD_DIR)/watchpoints_file_selftest.exe \
		tests/native/watchpoints_file_selftest.c src/rt/watchpoints_file.c $(NK_CORE_SELFTEST_LIBS)
	$(BUILD_DIR)/watchpoints_file_selftest.exe

# ge-texture-ref-selftest — project-authored GE texture sampling reference model
# (issue #703): 5650/5551/4444 unpacking, CLUT shift/mask, power-of-two wrap and
# clamp, and 4-bit bilinear filtering under every SPEC_AMBIGUITY reading.
# Strict C99; not wired into the renderer.  No game inputs.
ge-texture-ref-selftest:
	$(CC) -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/rt \
		-o $(BUILD_DIR)/ge_texture_ref_selftest.exe tests/native/ge_texture_ref_selftest.c src/rt/ge_texture_ref.c -lm
	$(BUILD_DIR)/ge_texture_ref_selftest.exe

native-core-tests: ge-texture-ref-selftest fbcap-selftest

# fbcap-selftest — the presenter-neutral frame capture service (src/rt/fbcap.c, issue #57)
# driven through its public API with synthetic frames: exact P6 header, size, channel order
# and pixels for host-served and read-back captures (one frame publishes identical bytes
# either way), skipped-present cancel, refused re-arm, failed publication resolving as
# failed, and the parent-directory contract; the texture dump's PNG encoder against the in-tree
# inflater, and its no-replace publish into a non-ASCII folder. Strict C99; no GPU, window or game input.
fbcap-selftest:
	$(CC) -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/rt -Isrc/core -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		-o $(BUILD_DIR)/fbcap_selftest.exe \
		tests/native/fbcap_selftest.c src/rt/fbcap.c src/rt/fbcap_policy.c src/core/nk_psp_inflate.c \
		src/core/nk_shared_helpers.c $(PLAYER_PLATFORM_SRC) $(PLAYER_PLATFORM_LIBS)
	$(BUILD_DIR)/fbcap_selftest.exe $(BUILD_DIR)/fbcap_selftest

# videorec-selftest - the run recorder (src/rt/videorec.c, #1273) driven with synthetic pictures,
# VBLANKs and audio hand-offs: one frame per VBLANK (new, repeat and gap frames), audio exactly as
# long as the video, impulses landing on the samples their guest time names, channel volume,
# summing and clipping, RGBX order, refused sizes, and the guest's buffers left alone. With FFmpeg
# on PATH it also encodes FFV1 and muxes; without it that part reports SKIP. No GPU or game input.
native-core-tests: videorec-selftest
videorec-selftest:
	$(CC) -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/rt -DSR_VIDEOREC_SELFTEST -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		-o $(BUILD_DIR)/videorec_selftest.exe tests/native/videorec_selftest.c src/rt/videorec.c
	$(BUILD_DIR)/videorec_selftest.exe $(BUILD_DIR)/videorec_selftest
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc/rt -DSR_VIDEOREC_SELFTEST -DNK_HAS_SPAWN=0 \
		-o $(BUILD_DIR)/videorec_disabled.exe tests/native/videorec_selftest.c src/rt/videorec.c
	$(BUILD_DIR)/videorec_disabled.exe $(BUILD_DIR)/videorec_disabled

# osk-text-entry-selftest - the on-screen keyboard's text entry (src/rt/osk_text_entry.c)
# with a fake native input box: a poll never waits for the person, the box runs off the
# polling thread, answers are handed over once, an abandoned box is closed whether or not it
# exists yet, and neither the offscreen presenter nor a hidden window that draws no keyboard
# (SR_WINDOW_HIDDEN, #3347) opens a box. Windows uses a real, never-shown
# window for the abandon cases; other hosts check the no-box path. No game data.
native-core-tests: osk-text-entry-selftest
osk-text-entry-selftest:
	$(CC) -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/rt \
		-o $(BUILD_DIR)/osk_text_entry_selftest$(EXE_EXT) \
		tests/native/osk_text_entry_selftest.c src/rt/osk_text_entry.c src/rt/osk_overlay.c
	$(BUILD_DIR)/osk_text_entry_selftest$(EXE_EXT)

# savecrypt-selftest - reading a save a PSP encrypted (src/core/nk_psp_savecrypt.c, #2577): the
# published AES, CBC and CMAC vectors, the KIRK passes 4 and 7, a round trip per mode, PARAM.SFO's
# hashes, hostile sizes and missing keys. The keys are made up in the test; the encrypting side is in
# the test only. With the address and undefined-behaviour checks where the toolchain has them.
native-core-tests: savecrypt-selftest
savecrypt-selftest:
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(CC) -std=gnu11 -O1 -g -Wall -Wextra -Werror $(FUZZ_SAN_FLAGS) -Isrc/core \
		-o $(BUILD_ROOT)/savecrypt_selftest$(EXE_EXT) tests/native/savecrypt_selftest.c \
		src/core/nk_psp_savecrypt.c $(PGD_CRYPTO_SRCS) src/core/nk_json.c src/core/nk_shared_helpers.c
	$(BUILD_ROOT_RUN)/savecrypt_selftest$(EXE_EXT)

# ace-selftest - Ace Mode's CPU-only cells (src/rt/ace.c): the SR_ACE line fails closed, the
# 30 Hz detector's classes, hysteresis and feed, the speed readout's definitions, the per-run
# report and an off run's silence. Built from ace.c and its test alone: a reference from ace.c
# to anything but the C library fails this link, which is the S1 link test for ace.c. Then the
# retired SR_GLYPHS (#2110): with it set, starting Ace Mode as a run does stops the process with
# exit 1 and the line that names glyphs=on, before SR_ACE is read. The same for SR_TEX_SCALE and
# SR_SMART_2D, which the line's texscale and smart2d keys replaced.
native-core-tests: ace-selftest
ace-selftest:
	$(NK_REQUIRE_POSIX_SHELL)
	$(CC) -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/rt \
		-o $(BUILD_DIR)/ace_selftest$(EXE_EXT) tests/native/ace_selftest.c src/rt/ace.c
	$(BUILD_DIR)/ace_selftest$(EXE_EXT) $(BUILD_DIR)
	@rc=0; $(BUILD_DIR)/ace_selftest$(EXE_EXT) --retired-env on > $(BUILD_DIR)/ace_retired_env.log 2>&1 || rc=$$?; \
	if [ $$rc -ne 1 ] || ! grep -aq "^SR_GLYPHS: retired, and set to 'on'; .*glyphs=on" $(BUILD_DIR)/ace_retired_env.log; then \
		cat $(BUILD_DIR)/ace_retired_env.log; echo "FAIL ace-selftest --retired-env (exit $$rc): a set SR_GLYPHS did not stop the run with its line"; exit 1; fi; \
	echo "PASS ace-selftest --retired-env: SR_GLYPHS=on stops the run at start (exit 1) and names glyphs=on"
	@rc=0; $(BUILD_DIR)/ace_selftest$(EXE_EXT) --retired-env 4 SR_TEX_SCALE > $(BUILD_DIR)/ace_retired_env_texscale.log 2>&1 || rc=$$?; \
	if [ $$rc -ne 1 ] || ! grep -aq "^SR_TEX_SCALE: retired, and set to '4'; .*texscale=2\.\.6" $(BUILD_DIR)/ace_retired_env_texscale.log; then \
		cat $(BUILD_DIR)/ace_retired_env_texscale.log; echo "FAIL ace-selftest --retired-env (exit $$rc): a set SR_TEX_SCALE did not stop the run with its line"; exit 1; fi; \
	echo "PASS ace-selftest --retired-env: SR_TEX_SCALE=4 stops the run at start (exit 1) and names texscale=2..6"
	@rc=0; $(BUILD_DIR)/ace_selftest$(EXE_EXT) --retired-env off SR_SMART_2D > $(BUILD_DIR)/ace_retired_env_smart2d.log 2>&1 || rc=$$?; \
	if [ $$rc -ne 1 ] || ! grep -aq "^SR_SMART_2D: retired, and set to 'off'; .*smart2d=on" $(BUILD_DIR)/ace_retired_env_smart2d.log; then \
		cat $(BUILD_DIR)/ace_retired_env_smart2d.log; echo "FAIL ace-selftest --retired-env (exit $$rc): a set SR_SMART_2D did not stop the run with its line"; exit 1; fi; \
	echo "PASS ace-selftest --retired-env: SR_SMART_2D=off stops the run at start (exit 1) and names smart2d=on"

# motion-match-selftest - the draw matcher of render-state motion (src/rt/motion_match.c, #2081):
# anchors, reorder, spawn and despawn, rebuilds at a new address, ties, teleports and each
# frame cut, plus matrix interpolation (#1272) on synthetic scene records.
native-core-tests: motion-match-selftest
motion-match-selftest:
	$(CC) -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/rt -DGE_INTERP_SELFTEST \
		-o $(BUILD_DIR)/motion_match_selftest$(EXE_EXT) tests/native/motion_match_selftest.c \
		src/rt/motion_match.c src/rt/ge_interp.c -lm
	$(BUILD_DIR)/motion_match_selftest$(EXE_EXT)

# motion-tap-selftest - the frame store, the bridge to the matcher and the in-between builder of
# render-state motion (src/rt/motion_tap.c, #2081) on synthetic tap records, with the real matcher
# between the two frames: built positions against a double-precision reference (a translating
# quad, a strip skinned by two bones, a morph), the 28.4 tie, the sprite floor rule, fog, t = 1
# giving B bit for bit, the index-hash gate, an unpaired draw drawn as in B, a held frame, each
# reason that stops a frame, and overflow. Built from motion_tap.c, motion_match.c and its test
# alone (pure C); ge-cpu-profile-validate-selftest runs the tap and the builder on the real ge.o.
native-core-tests: motion-tap-selftest
motion-tap-selftest:
	$(CC) -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/rt \
		-o $(BUILD_DIR)/motion_tap_selftest$(EXE_EXT) tests/native/motion_tap_selftest.c \
		src/rt/motion_tap.c src/rt/motion_match.c -lm
	$(BUILD_DIR)/motion_tap_selftest$(EXE_EXT)

# fsr3-host-selftest - FSR 3's CPU side (src/rt/fsr3_host.c, src/rt/fsr3_jitter.c) against the record
# of AMD's own host code (tests/native/fsr3_host_oracle.md): every clear, discard and dispatch, the
# resource behind each binding, the staged constants, the jitter and the f16 and RCAS helpers. Pure C,
# no GPU and no game data. fsr3-mutants then requires 19 semantic defects in copies of the port to
# build and fail it on the line each one changes; the one inside libm's last unit runs only against
# a C library the selftest compares exactly (UCRT) and is NOT_RUN elsewhere.
native-core-tests: fsr3-host-selftest fsr3-mutants
.PHONY: fsr3-host-selftest fsr3-mutants
# Optional argv flags for the exhaustive 2^32-input f16 check; set on the make command line.
FSR3_HOST_SELFTEST_ARGS =
fsr3-host-selftest:
	$(CC) -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/rt \
		-Ithird_party/fidelityfx_sdk/upscalers/fsr3/include/gpu -o $(BUILD_DIR)/fsr3_host_selftest$(EXE_EXT) \
		tests/native/fsr3_host_selftest.c src/rt/fsr3_host.c src/rt/fsr3_jitter.c -lm
	$(BUILD_DIR)/fsr3_host_selftest$(EXE_EXT) tests/native/fsr3_host_oracle.txt $(FSR3_HOST_SELFTEST_ARGS)
fsr3-mutants: fsr3-host-selftest
	"$(PYTHON)" tools/fsr3_mutants.py --build-dir $(BUILD_DIR)/fsr3-mutants --cc "$(CC)"

# dmac-mutants - prove the sceDmacMemcpy/sceDmacTryMemcpy regression in hle-thread-selftest is load-bearing
# (#303). tools/test_dmac_semantics.py TestDmacMutationCampaign builds the real selftest against copies of
# src/rt/hle_cache_dma.c, each with one semantic defect (a 0xC000 ceiling, a clamped GPU dirty range, a Try
# that copies the wrong bytes, ...), and requires every one to build and fail the assertion it names. It
# compiles the selftest once per mutant, so it is not part of native-core-tests. Set NK_DMAC_MUTANTS_ONLY
# to a part of a mutant's name to run just that one.
.PHONY: dmac-mutants
dmac-mutants:
	$(NK_REQUIRE_POSIX_SHELL)
	NK_DMAC_MUTANTS_BUILD_DIR="$(BUILD_ROOT)/dmac-mutants" NK_DMAC_MUTANTS_MAKE="$(MAKE)" "$(PYTHON)" -m unittest tools.test_dmac_semantics.TestDmacMutationCampaign

# fsr3-fg-host-selftest - FSR 3 frame generation's CPU side (src/rt/fsr3_fg_host.c) against the record
# of AMD's own frame interpolation and optical flow, driven as AMD's frame generation provider drives
# them (tests/native/fsr3_fg_host_oracle.md): every staged constant buffer, clear, barrier, discard,
# copy and dispatch, and the resource behind each binding, line for line; then the refusals. Pure C, no
# GPU and no game data.
# fsr3-fg-state-selftest - G-S: frame generation's state machine (src/rt/fsr3_fg_state.c), when it runs,
# its frame IDs and resets, and which image each flip and VBLANK presents, against a table written
# from the FSR 3 design (section 10.2) and Smooth Motion's pacing. Pure C.
# fsr3-fg-mutants then requires 35 semantic defects in copies of the two to build and fail their
# cell on the line each one changes.
native-core-tests: fsr3-fg-host-selftest fsr3-fg-state-selftest fsr3-fg-mutants
.PHONY: fsr3-fg-host-selftest fsr3-fg-state-selftest fsr3-fg-mutants
fsr3-fg-host-selftest:
	$(CC) -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/rt \
		-Ithird_party/fidelityfx_sdk/framegeneration/fsr3/include/gpu \
		-o $(BUILD_DIR)/fsr3_fg_host_selftest$(EXE_EXT) tests/native/fsr3_fg_host_selftest.c src/rt/fsr3_fg_host.c -lm
	$(BUILD_DIR)/fsr3_fg_host_selftest$(EXE_EXT) tests/native/fsr3_fg_host_oracle.txt
fsr3-fg-state-selftest:
	$(CC) -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/rt \
		-o $(BUILD_DIR)/fsr3_fg_state_selftest$(EXE_EXT) tests/native/fsr3_fg_state_selftest.c src/rt/fsr3_fg_state.c
	$(BUILD_DIR)/fsr3_fg_state_selftest$(EXE_EXT)
fsr3-fg-mutants: fsr3-fg-host-selftest fsr3-fg-state-selftest
	"$(PYTHON)" tools/fsr3_mutants.py --fg --build-dir $(BUILD_DIR)/fsr3-fg-mutants --cc "$(CC)"

# fsr3-shader-verify - the FSR 3 shader sets, the upscaler (fsr3) and frame generation (fsr3fg)
# (schema 2: sources, include closures, embeddings, the pinned DXC's options and defines).
# fsr3-shader-repro-verify also recompiles both with DXC and requires the same bytes; a DXC that is
# not the pinned release is a SKIP, printed, and the tool's exit 77 (the hosted job runs the tool
# itself, so there a SKIP fails).
# fsr3-pass-selftest - FSR 3's eight passes (src/rt/gpu_sdl3vk/fsr3_pass.c) on a headless Vulkan
# device under the validation layers, synchronisation validation of shader accesses included: P-0
# creates the pipelines, and F-S, F-M, F-R, F-T, F-C and F-D run synthetic scenes drawn as the GE
# draws them against their truth. Linked from the pass, the host and the C library alone. No Vulkan
# headers, loader, device or validation layer, or no synchronisation validation: SKIP (exit 77),
# visible in the log; NK_UI_VK_REQUIRE=1 makes a skip fail. fsr3-pass-mutants runs each cell's mutants (minutes on a GPU, longer on
# lavapipe), so it is not part of native-core-tests.
native-core-tests: fsr3-pass-selftest
.PHONY: fsr3-shader-verify fsr3-shader-repro-verify fsr3-pass-selftest fsr3-pass-mutants
DXC ?= dxc
fsr3-shader-verify:
	"$(PYTHON)" tools/shader_embed.py verify --shader-set fsr3
	"$(PYTHON)" tools/shader_embed.py verify --shader-set fsr3fg
fsr3-shader-repro-verify:
	$(NK_REQUIRE_POSIX_SHELL)
	@for set in fsr3 fsr3fg; do \
		rc=0; "$(PYTHON)" tools/shader_embed.py verify --shader-set $$set --recompile --dxc "$(DXC)" || rc=$$?; \
		if [ $$rc -eq 77 ]; then echo "SKIP fsr3-shader-repro-verify $$set (exit 77; the reason is printed above)"; \
		elif [ $$rc -ne 0 ]; then exit $$rc; fi; \
	done
fsr3-pass-selftest: fsr3-shader-verify
	$(NK_REQUIRE_POSIX_SHELL)
	@if ! printf '%s\n' '#include <vulkan/vulkan.h>' | $(CC) -E -x c $(VULKAN_INC_FLAGS) - >/dev/null 2>&1; then \
		echo "SKIP fsr3-pass-selftest (the Vulkan headers were not found)"; \
		if [ "$(NK_UI_VK_REQUIRE)" = 1 ]; then exit 1; fi; exit 0; \
	fi; \
	$(CC) -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/rt -Isrc/rt/gpu_sdl3vk \
		-Ithird_party/fidelityfx_sdk/upscalers/fsr3/include/gpu $(VULKAN_INC_FLAGS) \
		src/rt/gpu_sdl3vk/fsr3_pass.c src/rt/gpu_sdl3vk/fsr3_pass_selftest.c src/rt/fsr3_host.c \
		src/rt/fsr3_jitter.c -lm $(NK_UI_VK_SELFTEST_LIBS) -o $(BUILD_DIR)/fsr3_pass_selftest$(EXE_EXT) || exit 1; \
	rc=0; $(BUILD_DIR)/fsr3_pass_selftest$(EXE_EXT) || rc=$$?; \
	if [ $$rc -eq 77 ] && [ "$(NK_UI_VK_REQUIRE)" = 1 ]; then \
		echo "FAIL fsr3-pass-selftest (skipped, but NK_UI_VK_REQUIRE=1 requires a Vulkan device)"; exit 1; \
	elif [ $$rc -eq 77 ]; then echo "SKIP fsr3-pass-selftest (exit 77; the reason is printed above)"; \
	elif [ $$rc -ne 0 ]; then echo "FAIL fsr3-pass-selftest (exit $$rc)"; exit $$rc; fi
fsr3-pass-mutants: fsr3-shader-verify
	"$(PYTHON)" tools/fsr3_mutants.py --pass --build-dir $(BUILD_DIR)/fsr3-pass-mutants --cc "$(CC)"

# fsr3-fg-pass-selftest - FSR 3 frame generation's seventeen passes (src/rt/gpu_sdl3vk/fsr3_fg_pass.c)
# on a headless Vulkan device under the validation layers, synchronisation validation of shader
# accesses included: G-R refuses devices without what optical flow needs (subgroups of 32) with one
# reason and no Vulkan call, G-0 creates the pipelines and runs whole frames, and G-M, G-D, G-H and
# G-C generate frames of synthetic scenes (a moving quad, what it uncovers, a static HUD over a pan
# with and without its HUD-less colour, a cut) against their truth. Linked from the pass, its host and
# the C library alone. Skips (exit 77) as fsr3-pass-selftest does, and on a device the pass refuses,
# where G-R still runs; FSR3FG_PASS_ARGS="--cell G-R" runs that cell alone, which a refused device
# passes. fsr3-fg-pass-mutants runs each cell's mutants on a GPU, so it is not part of
# native-core-tests.
native-core-tests: fsr3-fg-pass-selftest
.PHONY: fsr3-fg-pass-selftest fsr3-fg-pass-mutants
FSR3FG_PASS_ARGS ?=
fsr3-fg-pass-selftest: fsr3-shader-verify
	$(NK_REQUIRE_POSIX_SHELL)
	@if ! printf '%s\n' '#include <vulkan/vulkan.h>' | $(CC) -E -x c $(VULKAN_INC_FLAGS) - >/dev/null 2>&1; then \
		echo "SKIP fsr3-fg-pass-selftest (the Vulkan headers were not found)"; \
		if [ "$(NK_UI_VK_REQUIRE)" = 1 ]; then exit 1; fi; exit 0; \
	fi; \
	$(CC) -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/rt -Isrc/rt/gpu_sdl3vk \
		-Ithird_party/fidelityfx_sdk/framegeneration/fsr3/include/gpu $(VULKAN_INC_FLAGS) \
		src/rt/gpu_sdl3vk/fsr3_fg_pass.c src/rt/gpu_sdl3vk/fsr3_fg_pass_selftest.c src/rt/fsr3_fg_host.c \
		-lm $(NK_UI_VK_SELFTEST_LIBS) -o $(BUILD_DIR)/fsr3_fg_pass_selftest$(EXE_EXT) || exit 1; \
	rc=0; $(BUILD_DIR)/fsr3_fg_pass_selftest$(EXE_EXT) $(FSR3FG_PASS_ARGS) || rc=$$?; \
	if [ $$rc -eq 77 ] && [ "$(NK_UI_VK_REQUIRE)" = 1 ]; then \
		echo "FAIL fsr3-fg-pass-selftest (skipped, but NK_UI_VK_REQUIRE=1 requires a Vulkan device)"; exit 1; \
	elif [ $$rc -eq 77 ]; then echo "SKIP fsr3-fg-pass-selftest (exit 77; the reason is printed above)"; \
	elif [ $$rc -ne 0 ]; then echo "FAIL fsr3-fg-pass-selftest (exit $$rc)"; exit $$rc; fi
fsr3-fg-pass-mutants: fsr3-shader-verify
	"$(PYTHON)" tools/fsr3_mutants.py --fg-pass --build-dir $(BUILD_DIR)/fsr3-fg-pass-mutants --cc "$(CC)"

# osk-overlay-selftest - the in-window on-screen keyboard's state machine (src/rt/osk_overlay.c):
# navigation, typing, the guest's length bound with UTF-16 pairs, backspace, confirm and cancel,
# the UTF-16 answer, the inputtype rules, edge-based pad input and the session the HLE keyboard
# polls. Pure C with no window, no SDL and no game data, so it runs on every host.
native-core-tests: osk-overlay-selftest
osk-overlay-selftest:
	$(CC) -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/rt \
		-o $(BUILD_DIR)/osk_overlay_selftest$(EXE_EXT) \
		tests/native/osk_overlay_selftest.c src/rt/osk_overlay.c
	$(BUILD_DIR)/osk_overlay_selftest$(EXE_EXT)

# msgdialog-overlay-selftest - the in-window message dialog's state machine
# (src/rt/msgdialog_overlay.c, imported from pataport with this test: src/rt/PROVENANCE.md): the
# message copy and its cap, the options' buttons and default, cursor moves, Cross confirming,
# Circle answering No (and doing nothing on an OK-only dialog), edge-based pad input, the PSP
# button codes the answer carries, and the session the HLE dialog polls. Pure C with no window,
# no SDL and no game data.
native-core-tests: msgdialog-overlay-selftest
msgdialog-overlay-selftest:
	$(CC) -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/rt \
		-o $(BUILD_DIR)/msgdialog_overlay_selftest$(EXE_EXT) \
		tests/native/msgdialog_overlay_selftest.c src/rt/msgdialog_overlay.c
	$(BUILD_DIR)/msgdialog_overlay_selftest$(EXE_EXT)

# dialog-ui-selftest - the in-window system dialogs' own rules (src/rt/dialog_ui.c, #3389): a
# hidden or automated run never waits on a dialog, the save list chooser (moving, choosing a row,
# cancelling, the overwrite and delete questions with the cursor on No), one press per pad
# sample, the message dialog that refuses Circle, and the session the HLE dialogs poll. Pure C
# with no window, no SDL and no game data.
native-core-tests: dialog-ui-selftest
dialog-ui-selftest:
	$(CC) -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror -DSR_DIALOG_UI_SELFTEST -Isrc/rt \
		-o $(BUILD_DIR)/dialog_ui_selftest$(EXE_EXT) \
		tests/native/dialog_ui_selftest.c src/rt/dialog_ui.c src/rt/msgdialog_overlay.c
	$(BUILD_DIR)/dialog_ui_selftest$(EXE_EXT)

# atrac3p-selftest — standalone ATRAC3+ decoder regression suite (PR-A,
# src/rt/atrac3p/). Public checks are source-owned (create validation, NULL/
# oversized/garbage rejection with the nb_samples=0 contract, a deterministic
# terminator-frame decode through the production entry point, determinism
# across instances/reset/flush, destroy(NULL)). The optional private fixture
# hook (ATRAC3P_FIXTURE=<dir> with stream.bin + meta.txt, see
# tests/native/atrac3p_selftest.c) decodes and SHA-256s the whole stream with the
# same hash primitive as the VFPU table loader; it is reported as SKIP when
# unset and must never be committed. No game inputs required.

atrac3p-selftest:
	$(CC) -Isrc/rt/atrac3p -Isrc/rt/atrac3p/libavcodec \
		-Isrc/rt/atrac3p/libavutil $(CFLAGS) $(LDFLAGS) \
		-o $(BUILD_DIR)/atrac3p_selftest.exe \
		tests/native/atrac3p_selftest.c $(ATRAC3P_SRCS) src/rt/vfpu_tables.c -lm
	$(BUILD_DIR)/atrac3p_selftest.exe

# atrac3p-bridge-selftest — regression suite for the PSP ATRAC3+ HLE decode
# bridge (PR-B, src/rt/atrac3p_bridge.c). Source-owned tests: create
# validation, NULL/contract-violation rejection, the deterministic terminator
# and MONO transform-path canaries through the production bridge entry point,
# determinism across instances/reset/recreate, destroy(NULL). No game inputs,
# no fixtures required. With NK_PCM_WAV_DIR=<dir> it also writes the decoded canary
# PCM there as WAV files (tests/native/pcm_wav_dump.c), to listen to while debugging.
atrac3p-bridge-selftest:
	$(CC) -Isrc/rt/atrac3p -Isrc/rt/atrac3p/libavcodec \
		-Isrc/rt/atrac3p/libavutil -Itests/native $(CFLAGS) $(LDFLAGS) \
		-o $(BUILD_DIR)/atrac3p_bridge_selftest.exe \
		tests/native/atrac3p_bridge_selftest.c src/rt/atrac3p_bridge.c src/rt/perf.c tests/native/pcm_wav_dump.c \
		$(ATRAC3P_SRCS) src/rt/vfpu_tables.c -lm
	$(BUILD_DIR)/atrac3p_bridge_selftest.exe

# atrac3p-title-accept — PRIVATE title acceptance (PR-C, #286/#32). Decodes the
# lawful private title ATRAC3+ stream (canonically the extracted bgm_title.sgb)
# through the production PR-A decoder/PR-B bridge and asserts valid, nonzero,
# deterministic PCM. Prints aggregate statistics only; never writes or hashes
# retail content. SKIPs (exit 77) when the private input is absent — never a
# pass. NOT part of CI; the evidence is the user's private title route only.
ATRAC3P_TITLE ?= place_game_here/EXTRACTED/PSP_GAME/USRDIR/data/sound/bgm/bgm_title.sgb

atrac3p-title-accept:
	$(CC) -Isrc/rt/atrac3p -Isrc/rt/atrac3p/libavcodec \
		-Isrc/rt/atrac3p/libavutil $(CFLAGS) $(LDFLAGS) \
		-o $(BUILD_DIR)/atrac3p_title_accept.exe \
		src/rt/atrac3p_title_accept.c src/rt/atrac3p_bridge.c src/rt/perf.c \
		$(ATRAC3P_SRCS) src/rt/vfpu_tables.c -lm
	$(BUILD_DIR)/atrac3p_title_accept.exe "$(ATRAC3P_TITLE)"

# vfpu-interp-selftest — executable regression for issue #184: quad/vector VFPU
# memory ops are all-or-nothing (span preflight before any lane commit, no prefix
# consumption on rejection), plus the vcrs width guard and vrot active-lane
# overlap scan, plus the issue #40 codegen-vs-interpreter differential for
# vhdp/vmscl overlap encodings. The white-box TU includes the real
# recomp.c/vfpu_tables.c/vfpu_interp.c (heap_selftest pattern); only
# scheduler/driver plumbing is stubbed. No game inputs or private data required.
vfpu-interp-selftest: $(GENERIC_TITLE_CONFIG_HEADER) $(BUILD_DIR)/vfpu_overlap_diff_cases.h
	$(CC) $(CFLAGS) -DSR_FLIGHT_RECORDER_STANDALONE -I$(GENERIC_TITLE_CONFIG_DIR) -I$(BUILD_DIR) $(LDFLAGS) -o $(BUILD_DIR)/vfpu_interp_selftest.exe \
		tests/native/vfpu_interp_selftest.c src/rt/guest_interp.c src/rt/cpu_lle.c src/rt/domain_mode.c src/rt/stale_code.c src/rt/title_config.c src/rt/perf.c $(NK_CORE_SELFTEST_LIBS) -lm
	$(BUILD_DIR)/vfpu_interp_selftest.exe

$(BUILD_DIR)/vfpu_overlap_diff_cases.h: tools/vfpu_overlap_diff_gen.py tools/codegen.py
	"$(PYTHON)" tools/vfpu_overlap_diff_gen.py $@

# Canonical Allegrex/VFPU float-to-word fixed-vector regression. Expected
# results are explicit source-owned constants and the same vectors run under
# every available host rounding mode. CI adds the UBSan float-cast-overflow gate.
fp-convert-selftest:
	$(CC) $(CFLAGS) $(LDFLAGS) -o $(BUILD_DIR)/fp_convert_selftest.exe \
		tests/native/fp_convert_selftest.c -lm
	$(BUILD_DIR)/fp_convert_selftest.exe

# ge-float24-selftest — project-authored GE float24, row-sum transform and
# reciprocal-framework reference model (issue #695): exhaustive format checks,
# contract vectors and a differential against a second, host-double model of the
# same rules under every SPEC_AMBIGUITY policy reading.  Strict C99; not wired into the renderer.
ge-float24-selftest:
	$(CC) -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/rt \
		-o $(BUILD_DIR)/ge_float24_selftest.exe tests/native/ge_float24_selftest.c src/rt/ge_float24.c -lm
	$(BUILD_DIR)/ge_float24_selftest.exe

native-core-tests: ge-float24-selftest

# ge-cpu-profile-validate-selftest — ge_cpu_profile_validate() (issue #282) against the
# counters the production GE object produces for source-owned display lists: every
# primitive type in both modes, indexed draws, clipped and rejected triangles, rejected
# points and sprite corners, patches, block transfer and CLUT load, the GPU hook seam, and
# each profile switch; then faults injected into copies of those blocks, each of which
# must fail exactly the checks it breaks.  Also the VRAM viewer's sources and decode, and its
# SR_VRAMDUMP captures (#314): two captures are written next to the binary and removed.  Run
# twice because ge.c latches the strip-cache switch per process, and a third time with the
# per-draw vertex cache off for the scenes (its own case compares the cache on and off in
# every run).  The binary sets both switches from its arguments, so an SR_GE_*_DISABLE the
# caller exported cannot turn a run into another leg.  No game input.
# It is also where the render-state motion tap (#2081) meets that object: one list drawn with
# no listener, with one and with none again must leave the same guest VRAM, depth, GE state,
# counters and GE clock, and the listener's store (src/rt/motion_tap.c) must hold what ge.c
# drew and give frame B's own vertices back at t = 1, bit for bit.
GE_CPU_PROFILE_VALIDATE_SELFTEST := $(BUILD_DIR)/ge_cpu_profile_validate_selftest$(EXE_EXT)

ge-cpu-profile-validate-selftest: $(RT_GE_O)
	$(CC) $(CFLAGS) -Werror $(LDFLAGS) -o $(GE_CPU_PROFILE_VALIDATE_SELFTEST) \
		tests/native/ge_cpu_profile_validate_selftest.c $(RT_GE_O) src/rt/ge_capture.c \
		src/rt/flight_recorder.c src/rt/perf.c src/rt/motion_tap.c src/rt/motion_match.c src/rt/ace.c -lm
	$(GE_CPU_PROFILE_VALIDATE_SELFTEST)
	$(GE_CPU_PROFILE_VALIDATE_SELFTEST) --strip-cache-disabled
	$(GE_CPU_PROFILE_VALIDATE_SELFTEST) --vertex-cache-disabled

native-core-tests: ge-cpu-profile-validate-selftest ge-vertex-cache-mutants

# ge-vertex-cache-mutants — the selftest's vertex cache case must kill each
# SR_GE_VERTEX_CACHE_MUTANT in ge.c: 1 never starts a new epoch, so a draw reuses vertices an
# earlier draw transformed at the same address under another world matrix; 2 does not check
# the address, so a vertex whose index shares a table slot gets another vertex's result; 3
# caches vertices outside plain RAM, so a draw whose VRAM target covers its own VRAM vertices
# reuses vertices its pixels rewrote; 4 caches while the colour target is in RAM, the same
# hazard for RAM vertices; 5 drops the check that a VRAM target's rows end below main RAM, so a
# 65535-pixel-wide VRAM target whose last row covers plain-RAM vertices reuses vertices its
# pixels rewrote. Each builds its own ge.c object and binary in its own subdirectory (the
# selftest writes its VRAM captures next to its binary) and must fail with its own message (2
# also by pixels, 3, 4 and 5 by target bytes that differ from the cache-off draw); mutant 1
# must also fail every state-change pair (vertex data, matrices, lights, material, vertex type,
# morph weights and the rest) with pixels that differ from the cache-off draw.
ge-vertex-cache-mutants: $(RT_GE_O)
	$(NK_REQUIRE_POSIX_SHELL)
	@"$(PYTHON)" -c "from pathlib import Path; Path('$(BUILD_DIR)/ge-vertex-cache-mutants').mkdir(parents=True, exist_ok=True)"
	@for m in 1 2 3 4 5; do \
		case $$m in \
			1) kill="FAIL vertex_cache\[epoch-second\]: a distinct vertex was not transformed in its draw";; \
			2) kill="FAIL vertex_cache\[u16-list-texgen1\]: a distinct vertex was not transformed in its draw";; \
			3) kill="FAIL vertex_cache_overwrite\[vram-target\]: cache on and off differ";; \
			4) kill="FAIL vertex_cache_overwrite\[ram-target\]: cache on and off differ";; \
			*) kill="FAIL vertex_cache_overwrite\[wide-vram-target\]: cache on and off differ";; \
		esac; \
		changes=0; if test $$m -eq 1; then changes=16; fi; \
		pixels=""; if test $$m -eq 2; then pixels="^FAIL vertex_cache: cache on and off differ: [1-9][0-9]* framebuffer pixels"; fi; \
		obj=$(BUILD_DIR)/ge-vertex-cache-mutants/ge_vertex_cache_mutant$$m.o; \
		bin=$(BUILD_DIR)/ge-vertex-cache-mutants/ge_vertex_cache_mutant$$m$(EXE_EXT); \
		$(CC) $(GE_CFLAGS) -DSR_GE_VERTEX_CACHE_MUTANT=$$m -c src/rt/ge.c -o $$obj || exit 1; \
		$(CC) $(CFLAGS) -Werror $(LDFLAGS) -o $$bin tests/native/ge_cpu_profile_validate_selftest.c \
			$$obj src/rt/ge_capture.c src/rt/flight_recorder.c src/rt/perf.c src/rt/motion_tap.c src/rt/motion_match.c src/rt/ace.c -lm || exit 1; \
		$$bin > $$bin.log 2>&1; result=$$?; \
		if test $$result -eq 0; then cat $$bin.log; echo "vertex cache mutant $$m unexpectedly passed" >&2; exit 1; fi; \
		if ! grep -Eq "$$kill" $$bin.log; then cat $$bin.log; echo "vertex cache mutant $$m failed for another reason" >&2; exit 1; fi; \
		if test -n "$$pixels" && ! grep -Eq "$$pixels" $$bin.log; then cat $$bin.log; echo "vertex cache mutant $$m: no pixel differs from the cache-off draw" >&2; exit 1; fi; \
		differ=$$(grep -Ec "^FAIL vertex_cache_change\[[a-z-]+\]: cache on and off differ" $$bin.log); \
		if test $$changes -ne 0 && test "$$differ" -ne $$changes; then cat $$bin.log; echo "vertex cache mutant $$m: $$differ of $$changes state-change pairs differ" >&2; exit 1; fi; \
		echo "ge-vertex-cache-mutants: mutant $$m killed ($$kill)"; \
	done

native-core-tests: ge-list-window-mutants

# ge-list-window-mutants — the selftest's list-window cases (#3288) must kill each
# SR_GE_LIST_WINDOW_MUTANT in ge.c: 1 keeps the window across a draw, 2 does not check its
# lower bound, 3 checks only the first word of the span it serves and 4 serves a window
# without checking it, so a list word in a depth surface the list's own clear rewrote is read
# stale (the depth case draws its red marker); 5 never opens a window, the per-word load every
# VRAM word took before it, so the skinned case's VRAM words cost one check each; 6 to 9 keep
# the window across VAP, BEZIER and SPLINE, BOUNDINGBOX, and TRANSFERSTART and LOADCLUT, 10
# serves the word just past the window and 11 checks one word less than it opens, so a list
# word the backend stand-in holds pending is read stale (the material stays red). Each builds
# its own ge.c object and binary in its own subdirectory and must fail with its own message.
ge-list-window-mutants: $(RT_GE_O)
	$(NK_REQUIRE_POSIX_SHELL)
	@"$(PYTHON)" -c "from pathlib import Path; Path('$(BUILD_DIR)/ge-list-window-mutants').mkdir(parents=True, exist_ok=True)"
	@for m in 1 2 3 4 5 6 7 8 9 10 11; do \
		pend="a list word was read past the backend"; \
		case $$m in \
			5) kill="FAIL list_window\[skinned\]: VRAM list words cost more than one check per eight words";; \
			6) kill="FAIL list_window\[after-vap\]: $$pend";; \
			7) kill="FAIL list_window\[after-(bezier|spline)\]: $$pend";; \
			8) kill="FAIL list_window\[after-boundingbox\]: $$pend";; \
			9) kill="FAIL list_window\[after-(transfer|loadclut)\]: $$pend";; \
			10) kill="FAIL list_window\[end-past-window\]: $$pend";; \
			11) kill="FAIL list_window\[end-last-word\]: $$pend";; \
			*) kill="FAIL list_window\[depth\]: a list word read stale depth bytes";; \
		esac; \
		obj=$(BUILD_DIR)/ge-list-window-mutants/ge_list_window_mutant$$m.o; \
		bin=$(BUILD_DIR)/ge-list-window-mutants/ge_list_window_mutant$$m$(EXE_EXT); \
		$(CC) $(GE_CFLAGS) -DSR_GE_LIST_WINDOW_MUTANT=$$m -c src/rt/ge.c -o $$obj || exit 1; \
		$(CC) $(CFLAGS) -Werror $(LDFLAGS) -o $$bin tests/native/ge_cpu_profile_validate_selftest.c \
			$$obj src/rt/ge_capture.c src/rt/flight_recorder.c src/rt/perf.c src/rt/motion_tap.c src/rt/motion_match.c src/rt/ace.c -lm || exit 1; \
		$$bin > $$bin.log 2>&1; result=$$?; \
		if test $$result -eq 0; then cat $$bin.log; echo "list window mutant $$m unexpectedly passed" >&2; exit 1; fi; \
		if ! grep -Eq "$$kill" $$bin.log; then cat $$bin.log; echo "list window mutant $$m failed for another reason" >&2; exit 1; fi; \
		echo "ge-list-window-mutants: mutant $$m killed ($$kill)"; \
	done

native-core-tests: ge-aa-line-mutants

# ge-aa-line-mutants — the selftest's antialiased-line cases (#3325, PSP-GE-AALINE-001) must kill
# each SR_GE_AA_LINE_MUTANT in ge.c: 1 ignores ANTIALIASENABLE, 2 keeps the vertex alpha, 3 moves
# the texel point the other way across the line, 4 moves a pixel centre on the line +1, 5 forces
# bilinear filtering, 6 samples at the pixel's centre, 7 drops the size / 512 scale, 8 moves the
# texel point along the line, 9 applies the coverage after the texture function, 10 measures the
# distance to the line in float32 instead of on the 1/16 grid, 11 scales u by the texture's height,
# 12 flips the side of a line drawn in reverse, 13 applies the coverage before flat shading picks
# the alpha, 14 counts a segment that ends on a pixel's diamond as leaving it before its end and 15
# steps (int) len pixels from the first vertex's instead of the diamond-exit rule (#3340). Each
# builds its own ge.c object and binary in its own subdirectory and must fail with its own message.
ge-aa-line-mutants: $(RT_GE_O)
	$(NK_REQUIRE_POSIX_SHELL)
	@"$(PYTHON)" -c "from pathlib import Path; Path('$(BUILD_DIR)/ge-aa-line-mutants').mkdir(parents=True, exist_ok=True)"
	@for m in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do \
		case $$m in \
			1|2) kill="FAIL aa_line\[alpha-through\]: a coverage alpha is not the measured one";; \
			3|5|8) kill="FAIL aa_line\[texel-nearest-through\]: a texel is not the measured one";; \
			4) kill="FAIL aa_line\[texel-on-line\]: a texel is not the measured one";; \
			6|7) kill="FAIL aa_line\[texel-bilinear\]: a bilinear texel is not the measured one";; \
			10) kill="FAIL aa_line\[texel-diagonal\]: a texel is not the measured rule's";; \
			11) kill="FAIL aa_line\[texel-256\]: a texel is not the measured one";; \
			12) kill="FAIL aa_line\[texel-reverse\]: a texel is not the measured one";; \
			13) kill="FAIL aa_line\[alpha-flat-shading\]: a coverage alpha is not the rule's";; \
			14) kill="FAIL line_pixels\[py13-through-plain\]: a pixel the segment never leaves the diamond of was drawn";; \
			15) kill="FAIL line_pixels\[st-through-plain\]: a pixel the segment leaves the diamond of was not drawn";; \
			*) kill="FAIL aa_line\[replace-rgba\]: a pixel's alpha after the texture function is not the measured one";; \
		esac; \
		obj=$(BUILD_DIR)/ge-aa-line-mutants/ge_aa_line_mutant$$m.o; \
		bin=$(BUILD_DIR)/ge-aa-line-mutants/ge_aa_line_mutant$$m$(EXE_EXT); \
		$(CC) $(GE_CFLAGS) -DSR_GE_AA_LINE_MUTANT=$$m -c src/rt/ge.c -o $$obj || exit 1; \
		$(CC) $(CFLAGS) -Werror $(LDFLAGS) -o $$bin tests/native/ge_cpu_profile_validate_selftest.c \
			$$obj src/rt/ge_capture.c src/rt/flight_recorder.c src/rt/perf.c src/rt/motion_tap.c src/rt/motion_match.c src/rt/ace.c -lm || exit 1; \
		$$bin > $$bin.log 2>&1; result=$$?; \
		if test $$result -eq 0; then cat $$bin.log; echo "antialiased-line mutant $$m unexpectedly passed" >&2; exit 1; fi; \
		if ! grep -Eq "$$kill" $$bin.log; then cat $$bin.log; echo "antialiased-line mutant $$m failed for another reason" >&2; exit 1; fi; \
		echo "ge-aa-line-mutants: mutant $$m killed ($$kill)"; \
	done

native-core-tests: ge-specular-skip-mutants

# ge-specular-skip-mutants — the selftest's black-specular cases (#1296) must kill each
# SR_GE_SPECULAR_SKIP_MUTANT in ge.c: 2, 4 and 5 leave the green, blue or red channel untested, so
# a material specular of that channel alone is dropped; 3 tests the specular colour register where
# MATERIALUPDATE takes the vertex colour; 6 never skips, which only the skip count shows. Each builds
# its own ge.c object and binary and must fail the one expected specular_skip check (the PSP
# recordings in the same selftest catch mutant 5 as well).
ge-specular-skip-mutants: $(RT_GE_O)
	$(NK_REQUIRE_POSIX_SHELL)
	@"$(PYTHON)" -c "from pathlib import Path; Path('$(BUILD_DIR)/ge-specular-skip-mutants').mkdir(parents=True, exist_ok=True)"
	@for m in 2 3 4 5 6; do \
		case $$m in \
			2) kill="FAIL specular_skip\[green-material\]: a lit colour is not the specular term's";; \
			3) kill="FAIL specular_skip\[vertex-colour\]: a lit colour is not the specular term's";; \
			4) kill="FAIL specular_skip\[blue-material\]: a lit colour is not the specular term's";; \
			5) kill="FAIL specular_skip\[red-material\]: a lit colour is not the specular term's";; \
			*) kill="FAIL specular_skip\[mixed-lights\]: a black specular term's power was computed";; \
		esac; \
		obj=$(BUILD_DIR)/ge-specular-skip-mutants/ge_specular_skip_mutant$$m.o; \
		bin=$(BUILD_DIR)/ge-specular-skip-mutants/ge_specular_skip_mutant$$m$(EXE_EXT); \
		$(CC) $(GE_CFLAGS) -DSR_GE_SPECULAR_SKIP_MUTANT=$$m -c src/rt/ge.c -o $$obj || exit 1; \
		$(CC) $(CFLAGS) -Werror $(LDFLAGS) -o $$bin tests/native/ge_cpu_profile_validate_selftest.c \
			$$obj src/rt/ge_capture.c src/rt/flight_recorder.c src/rt/perf.c src/rt/motion_tap.c src/rt/motion_match.c src/rt/ace.c -lm || exit 1; \
		$$bin > $$bin.log 2>&1; result=$$?; \
		if test $$result -eq 0; then cat $$bin.log; echo "specular skip mutant $$m unexpectedly passed" >&2; exit 1; fi; \
		if ! grep -Eq "$$kill" $$bin.log; then cat $$bin.log; echo "specular skip mutant $$m failed for another reason" >&2; exit 1; fi; \
		if test $$(grep -c "^FAIL specular_skip" $$bin.log) -ne 1; then cat $$bin.log; echo "specular skip mutant $$m failed an unexpected number of checks" >&2; exit 1; fi; \
		echo "ge-specular-skip-mutants: mutant $$m killed ($$kill)"; \
	done

# ge-tnl-census-selftest -- why ge.c keeps its own T&L for a PRIM it could offer to the GPU T&L
# route (#318): the production ge.o with SR_GPU_TNL's switch on and a backend stand-in, one
# source-owned list per reason (clear, flat, texgen, matrix, viewport, texcoord, fog, specular,
# light, vertex, clip, backend), each counted under its own reason only; the counts sum to
# ge_tnl_counts' cpu, an eligible PRIM is taken, and nothing is counted with the switch off. Random
# PRIMs under large translations that cancel lie in the box they are offered with (#5437). No game
# input, no GPU.
GE_TNL_CENSUS_SELFTEST := $(BUILD_DIR)/ge_tnl_census_selftest$(EXE_EXT)

ge-tnl-census-selftest: $(RT_GE_O)
	$(CC) $(CFLAGS) -Werror $(LDFLAGS) -o $(GE_TNL_CENSUS_SELFTEST) \
		tests/native/ge_tnl_census_selftest.c $(RT_GE_O) src/rt/ge_capture.c \
		src/rt/flight_recorder.c src/rt/perf.c src/rt/ace.c -lm
	$(GE_TNL_CENSUS_SELFTEST)

native-core-tests: ge-tnl-census-selftest

# ge-patch-tess-selftest - finer Bezier and spline patches (#2053, ENHANCEMENT_CONTRACT.md 10.14)
# on the production GE object's software renderer: the factor the tess launch-line key carries
# (ace-selftest pins the key and its Ace gate); factor F on a guest division d draws byte for byte what this renderer draws at division
# d*F; F*F times the quads; factor 1 is the default path; no background pixel between neighbouring
# patches at every factor, and a crack the check finds when the two are drawn at different
# factors; line and point patches keep the PSP's division; the vertex cap lowers the factor
# along its divisor chain, after the PSP's own cap; with the GE timing model on, factor F costs
# the clocks of division d*F, not the PSP's d; a draw whose buffers cannot be allocated (where
# the linker takes -Wl,--wrap=malloc, malloc is wrapped so one chosen call fails) is counted and
# draws nothing, and a build whose linker cannot wrap prints a named SKIP for that case; the
# PATCH_TESS: exit line. It writes one scratch file under BUILD_ROOT. No game input.
GE_PATCH_TESS_SELFTEST := $(BUILD_DIR)/ge_patch_tess_selftest$(EXE_EXT)

ge-patch-tess-selftest: $(RT_GE_O)
	$(CC) $(CFLAGS) -Werror -DSR_PROFILER_SELFTEST -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(LDFLAGS) -o $(GE_PATCH_TESS_SELFTEST) \
		tests/native/ge_patch_tess_selftest.c $(RT_GE_O) src/rt/ge_capture.c \
		src/rt/flight_recorder.c src/rt/perf.c src/rt/ace.c -lm $(GE_PATCH_TESS_WRAP_MALLOC)
	$(GE_PATCH_TESS_SELFTEST)

native-core-tests: ge-patch-tess-selftest

# ge-scene-selftest -- the GE scene record (src/rt/ge_scene.h, #1330 phase 1) on the production
# ge.o: source-owned display lists (static, indexed, skinned, morphed, lit, a second target, a
# through-mode sprite) through ge_run_list() with a GPU backend stand-in. The record's vertices,
# projected by ge.c's own T&L, must equal every triangle the backend received, bit for bit; the
# same lists with no consumer must submit the same bytes; and the SR_GESCENE dump written to
# $(GE_SCENE_SELFTEST_DIR) must hold every record of the frame. It also holds the fixed-function
# plan of the fragment colour stage (src/rt/gpu_fixed/ff_plan.c, #3494) to ge.c's arithmetic over
# every input of each row of its feature map. No game input.
GE_SCENE_SELFTEST := $(BUILD_DIR)/ge_scene_selftest$(EXE_EXT)
GE_SCENE_SELFTEST_DIR := $(BUILD_DIR)/ge-scene-selftest

ge-scene-selftest: $(RT_GE_O)
	"$(PYTHON)" -c "import pathlib, sys; d = pathlib.Path(sys.argv[1]); d.mkdir(parents=True, exist_ok=True); [p.unlink() for p in d.glob('gescene_f*.bin')]" "$(GE_SCENE_SELFTEST_DIR)"
	$(CC) $(CFLAGS) -Werror $(LDFLAGS) -o $(GE_SCENE_SELFTEST) \
		tests/native/ge_scene_selftest.c $(RT_GE_O) src/rt/ge_capture.c \
		src/rt/flight_recorder.c src/rt/perf.c src/rt/ace.c src/rt/gpu_fixed/ff_plan.c -lm
	$(GE_SCENE_SELFTEST) "$(GE_SCENE_SELFTEST_DIR)"

native-core-tests: ge-scene-selftest

# ge-flight-overhead -- cost of the disarmed flight recorder on the GE paths (#320): the
# ge-cpu-profile-validate-selftest harness's --bench mode on the production ge.c, built once
# with the recorder linked (SR_FLIGHT unset) and once with -USR_FLIGHT_RECORDER_LINKED, run
# in alternating pairs.  Not part of native-core-tests: it measures, it does not gate.
# GE_FLIGHT_ROUNDS is the samples per workload and pair; GE_FLIGHT_PAIRS the pair count.
GE_FLIGHT_DIR := $(BUILD_DIR)/ge-flight-overhead
GE_FLIGHT_ROUNDS ?= 30
GE_FLIGHT_PAIRS ?= 5
GE_FLIGHT_SRCS := tests/native/ge_cpu_profile_validate_selftest.c src/rt/ge_capture.c src/rt/flight_recorder.c src/rt/perf.c src/rt/motion_tap.c src/rt/motion_match.c src/rt/ace.c

ge-flight-overhead:
	"$(PYTHON)" -c "import os, sys; [os.makedirs(d, exist_ok=True) for d in sys.argv[1:]]" $(GE_FLIGHT_DIR)/linked $(GE_FLIGHT_DIR)/absent
	$(CC) $(GE_CFLAGS) -c src/rt/ge.c -o $(GE_FLIGHT_DIR)/linked/ge.o
	$(CC) $(GE_CFLAGS) -USR_FLIGHT_RECORDER_LINKED -c src/rt/ge.c -o $(GE_FLIGHT_DIR)/absent/ge.o
	$(CC) $(CFLAGS) -O2 $(LDFLAGS) -o $(GE_FLIGHT_DIR)/linked/bench$(EXE_EXT) $(GE_FLIGHT_SRCS) $(GE_FLIGHT_DIR)/linked/ge.o -lm
	$(CC) $(CFLAGS) -O2 -USR_FLIGHT_RECORDER_LINKED $(LDFLAGS) -o $(GE_FLIGHT_DIR)/absent/bench$(EXE_EXT) $(GE_FLIGHT_SRCS) $(GE_FLIGHT_DIR)/absent/ge.o -lm
	"$(PYTHON)" tools/ge_flight_overhead.py --dir "$(GE_FLIGHT_DIR)" --rounds $(GE_FLIGHT_ROUNDS) --pairs $(GE_FLIGHT_PAIRS)

# Production-backend regression for the historical repeated-adoption RAM runaway.
# This intentionally does not link HLE or define SR_CORO_LIFECYCLE_TEST: it proves
# the ordinary coroutine implementation itself keeps one stable main identity.
coro-selftest:
	$(CC) $(CFLAGS) -o $(BUILD_DIR)/coro_selftest.exe \
		tests/native/sr_coro_selftest.c src/rt/sr_coro.c $(LDFLAGS) \
		$(if $(filter Windows_NT,$(OS)),-lpsapi,-lm)
	$(BUILD_DIR)/coro_selftest.exe

# The same selftest on the stack-switch backend Android uses (bionic has no swapcontext), built
# for this POSIX host with SR_CORO_BACKEND_ASM. x86-64 and AArch64 System V hosts only; the
# Windows fiber backend has no such variant, so the target refuses there.
coro-selftest-asm:
ifeq ($(OS),Windows_NT)
	$(error coro-selftest-asm needs a POSIX host (Linux or WSL); Windows uses Win32 fibers)
else
	$(CC) $(CFLAGS) -DSR_CORO_BACKEND_ASM -o $(BUILD_DIR)/coro_selftest_asm.exe \
		tests/native/sr_coro_selftest.c src/rt/sr_coro.c $(LDFLAGS) -lm
	$(BUILD_DIR)/coro_selftest_asm.exe
endif

native-core-tests: coro-selftest
ifneq ($(OS),Windows_NT)
native-core-tests: coro-selftest-asm
endif

# ge-raster-ref-selftest — project-authored GE triangle setup and rasterization
# reference model (issue #696): 12.4 snapping, top-left coverage with a tiling
# oracle, affine planes anchored on the long edge, the 256-segment setup reciprocal
# framework and signed colour products. Strict C99. No game inputs.
ge-raster-ref-selftest:
	$(CC) -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/rt \
		-o $(BUILD_DIR)/ge_raster_ref_selftest.exe tests/native/ge_raster_ref_selftest.c src/rt/ge_raster_ref.c -lm
	$(BUILD_DIR)/ge_raster_ref_selftest.exe

native-core-tests: ge-raster-ref-selftest

# hle-thread-selftest — executable production-HLE ThreadMan/IoFileMgr regression suite.
# Links real hle.c, includes real sched.c for a controlled synthetic scheduler
# world. ThreadMan handlers use sr_syscall's registered-NID path; the focused
# IoFileMgr fixture calls test-only wrappers around the same production handlers.
# No game input is required. The PGD implementation is linked for the production
# HLE descriptor teardown path; unrelated host subsystems are supplied by narrow stubs.
# hle-thread-selftest-build -- compile and link the bounded production-HLE selftest.
#
# The executable is split from its run because this test previously exhausted host RAM
# (a joiner parked with a loop that re-adopted the main coroutine every iteration). The
# corrected lifecycle path is now bounded from the inside: `16fbb0a` made main-coroutine
# adoption idempotent and `1d8d494` added lifecycle counters that fail fast if the runaway
# pattern returns. The instrumentation macro is defined by this target alone; no production
# target compiles it, and the test refuses to build without it. The normal target is a safe,
# bounded runnable gate (45603 checks in the current measured run, of which 82 come from the
# issue #88 interrupt-context conformance matrix in src/rt/intr_conformance.h); the --psp-oracle
# sub-mode below
# remains available when only one scalar production-HLE stream is needed.
# The selftest's scratch tree is the caller's BUILD_ROOT (tests/native/hle_thread_selftest.c,
# SR_SELFTEST_BUILD_ROOT), so a run from a scratch root never writes the checkout's build/.
HLE_SELFTEST_DEFINES := -DSR_HLE_THREAD_SELFTEST -DSR_CORO_LIFECYCLE_TEST -DSR_SCHED_LIVENESS_TEST -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\"
HLE_AOT_BOUNDARY_SELFTEST ?= 0
HLE_AOT_BOUNDARY_DEFINE := $(if $(filter 1,$(HLE_AOT_BOUNDARY_SELFTEST)),-DSR_HLE_AOT_BOUNDARY_TEST,)
HLE_THREAD_SELFTEST_SOURCE ?= tests/native/hle_thread_selftest.c
# hle.c includes atrac3p_bridge.h and calls into the PR-B decode bridge, so any
# target that compiles it needs the same include paths and bridge/decoder
# sources the $(BUILD_DIR)/hle.o rule and `compile` already use. Without the
# -I flags this target does not even reach the linker: avcodec.h fails on
# libavutil/attributes.h.

PSMF_FUZZ_ITERS ?= 0
MEDIA_FUZZ_ITERS ?= 0

# $(1) is the optional fuzz iteration count. native-core-tests expands this macro
# instead of recursing into $(MAKE), which would re-parse this Makefile (#735 item 7).
define PSMF_PRODUCER_SELFTEST_CMD
$(CC) $(CFLAGS) $(FUZZ_SAN_FLAGS) -Isrc/rt -std=c11 -Werror -o $(BUILD_DIR)/psmf_producer_selftest.exe src/rt/psmf_producer.c tests/native/psmf_producer_selftest.c
$(BUILD_DIR)/psmf_producer_selftest.exe $(if $(1),--fuzz-iters $(1),)
endef

psmf-producer-selftest:
	$(call PSMF_PRODUCER_SELFTEST_CMD,$(PSMF_FUZZ_ITERS))

# psmf-media-selftest -- the synthetic PSMF fixture through the real H.264 backend and into a
# guest display buffer.  The fixture is generated by the selftest itself (no retail media, no
# checked-in bitstream), so this target needs nothing but a compiler and, on Windows, the
# Media Foundation libraries the runtime already links.  Off Windows h264_null.c supplies the
# seam, the decode half reports SKIP, and the demux half still runs.
# With FFmpeg the whole set runs a second time with a decoder that holds a group of pictures back,
# as Media Foundation does (--hold-groups), so a rule that counts on a picture at once fails here too.
ifeq ($(OS),Windows_NT)
PSMF_MEDIA_LIBS := -lmfplat -lole32
else
PSMF_MEDIA_LIBS :=
endif

PSMF_MEDIA_RUNTIME_OBJS := $(filter-out $(BUILD_DIR)/driver.o $(HLE_OBJS) $(BUILD_DIR)/mpeg.o $(BUILD_DIR)/psmf_producer.o,$(RT_OBJS))
# iso_public.o is filtered out with the rest of the production-only objects: the fixture
# serves its synthetic PSMF through its own memory-backed iso_lookup/iso_read (the same
# pattern the executable HLE harness uses), so the player's source boundary stays testable
# without mounting an image.  Kept as a second pass rather than folded into the list above
# so the canonical filter-out tail stays byte-identical for tools/test_build_truth.py.
# state_direct.o, which driver.c alone starts, goes with driver.o: it calls every HLE file, the
# focused link below has six, and the Windows linker asks for those names though nothing uses it.
PSMF_MEDIA_RUNTIME_OBJS := $(filter-out $(BUILD_DIR)/iso_public.o $(BUILD_DIR)/iso_dir_walk.o $(BUILD_DIR)/iso_mods.o $(BUILD_DIR)/iso_unavailable.o $(BUILD_DIR)/state_direct.o,$(PSMF_MEDIA_RUNTIME_OBJS))

# The link's object list goes through a response file. The shell silently drops the tail of a
# command longer than about 8191 bytes, and an absolute BUILD_ROOT puts 55 object paths on the
# link line (about 10.6 KB under a long scratch root, cut inside the last object name). make
# writes the list itself, so the link command carries one @file argument whatever the root length.
# -Wno-unused-function: unused static helpers, mostly src/rt/hle.c; 103 warnings without it (#735 item 9).
psmf-media-selftest: $(PSMF_MEDIA_RUNTIME_OBJS) $(RT_GE_O) $(GENERIC_TITLE_CONFIG_HEADER) $(ATRAC3P_OBJS) $(BUILD_DIR)/atrac3p_bridge.o
	$(CC) $(CFLAGS) $(FUZZ_SAN_FLAGS) -Isrc/rt -std=c11 -Werror -c src/rt/psmf_producer.c -o $(BUILD_DIR)/psmf_producer_media_selftest.o
	$(CC) $(CFLAGS) $(FLIGHT_IDENTITY_DEFS) $(FUZZ_SAN_FLAGS) -DSR_MPEG_MEDIA_SELFTEST -Isrc/rt -std=c11 -Werror -ffunction-sections -fdata-sections -c tests/native/psmf_media_selftest.c -o $(BUILD_DIR)/psmf_media_selftest.o
	$(file >$(BUILD_DIR)/psmf_media_selftest.rsp,$(BUILD_DIR)/psmf_producer_media_selftest.o $(BUILD_DIR)/psmf_media_selftest.o $(PSMF_MEDIA_RUNTIME_OBJS) $(RT_GE_O) $(ATRAC3P_OBJS) $(BUILD_DIR)/atrac3p_bridge.o)
	$(CC) $(HLE_INCLUDES) $(CFLAGS) -I$(GENERIC_TITLE_CONFIG_DIR) $(FLIGHT_IDENTITY_DEFS) $(FUZZ_SAN_FLAGS) -DSR_MPEG_MEDIA_SELFTEST -Isrc/rt -std=c11 -Wno-unused-function -ffunction-sections -fdata-sections \
		-o $(BUILD_DIR)/psmf_media_selftest.exe \
		$(HLE_SRCS) @$(BUILD_DIR)/psmf_media_selftest.rsp \
		$(PSMF_MEDIA_LIBS) $(LDFLAGS) $(LIBS) $(LD_GC_SECTIONS)
	$(BUILD_DIR)/psmf_media_selftest.exe $(if $(MEDIA_FUZZ_ITERS),--fuzz-iters $(MEDIA_FUZZ_ITERS),)
	$(if $(filter 1,$(H264_FFMPEG)),$(BUILD_DIR)/psmf_media_selftest.exe --hold-groups)

# Prove the guest pixel assertion detects a Csc implementation that returns success but writes
# nothing. The mutation is compiled only into this synthetic fixture translation unit.
# -Wno-unused-function: unused static helpers, mostly src/rt/hle.c; 103 warnings without it (#735 item 9).
psmf-media-selftest-csc-mutant: $(PSMF_MEDIA_RUNTIME_OBJS) $(RT_GE_O) $(GENERIC_TITLE_CONFIG_HEADER) $(ATRAC3P_OBJS) $(BUILD_DIR)/atrac3p_bridge.o
	$(NK_REQUIRE_POSIX_SHELL)
	$(CC) $(CFLAGS) $(FUZZ_SAN_FLAGS) -Isrc/rt -std=c11 -Werror -c src/rt/psmf_producer.c -o $(BUILD_DIR)/psmf_producer_media_selftest_csc_mutant.o
	$(CC) $(CFLAGS) $(FLIGHT_IDENTITY_DEFS) $(FUZZ_SAN_FLAGS) -DSR_MPEG_MEDIA_SELFTEST -Isrc/rt -std=c11 -Werror -ffunction-sections -fdata-sections -DSR_MPEG_CSC_NO_WRITE_MUTANT -c tests/native/psmf_media_selftest.c -o $(BUILD_DIR)/psmf_media_selftest_csc_mutant.o
	$(CC) $(HLE_INCLUDES) $(CFLAGS) -I$(GENERIC_TITLE_CONFIG_DIR) $(FLIGHT_IDENTITY_DEFS) $(FUZZ_SAN_FLAGS) -DSR_MPEG_MEDIA_SELFTEST -Isrc/rt -std=c11 -Wno-unused-function -ffunction-sections -fdata-sections \
		-o $(BUILD_DIR)/psmf_media_selftest_csc_mutant.exe \
		$(BUILD_DIR)/psmf_producer_media_selftest_csc_mutant.o $(BUILD_DIR)/psmf_media_selftest_csc_mutant.o \
		$(HLE_SRCS) $(PSMF_MEDIA_RUNTIME_OBJS) $(RT_GE_O) $(ATRAC3P_OBJS) $(BUILD_DIR)/atrac3p_bridge.o \
		$(PSMF_MEDIA_LIBS) $(LDFLAGS) $(LIBS) $(LD_GC_SECTIONS)
	@$(BUILD_DIR)/psmf_media_selftest_csc_mutant.exe > $(BUILD_DIR)/psmf_media_selftest_csc_mutant.log 2>&1; result=$$?; \
		if test $$result -eq 0; then cat $(BUILD_DIR)/psmf_media_selftest_csc_mutant.log; echo "Csc no-write mutant unexpectedly passed" >&2; exit 1; fi; \
		if ! grep -Fq "FAIL: ycbcr: CSC converts every pixel of a varied picture from the guest planes, nearest chroma" $(BUILD_DIR)/psmf_media_selftest_csc_mutant.log; then cat $(BUILD_DIR)/psmf_media_selftest_csc_mutant.log; echo "Csc mutant was not killed by the decoder-independent CSC write assertion" >&2; exit 1; fi; \
		if ! grep -Fq "SKIP: the YCbCr decode layout needs a real H.264 backend" $(BUILD_DIR)/psmf_media_selftest_csc_mutant.log && \
		   ! grep -Fq "FAIL: ycbcr-decode: CSC writes the measured conversion of the decoded samples" $(BUILD_DIR)/psmf_media_selftest_csc_mutant.log; then cat $(BUILD_DIR)/psmf_media_selftest_csc_mutant.log; echo "Csc mutant was not killed by the guest pixel assertion" >&2; exit 1; fi; \
		echo "psmf-media-selftest-csc-mutant: killed by the CSC write assertions"

# psmf-media-focused-selftest -- the same media selftest (#307), linked against six HLE files, not
# all twenty-seven: hle_mpeg.c and the presentation boundary its A/V measurement drives
# (display, audio, audio_codec, route, input), plus tests/native/hle_focus_media_stubs.c for the
# calls into the rest of HLE. tools/hle_focus_check.py then reads the executable's symbol table
# and fails if any excluded HLE file was linked. The three --videorec-audio runs record two guest threads,
# one of which plays through the production sceAudioOutputBlocking, sceAudioOutput2OutputBlocking (44.1 kHz) or
# 48000 Hz sceAudioSRCOutputBlocking handler: each fails if its recorder hook in
# hle_audio.c is gone or skips its channel (#1273). $(HLE_OBJS) are only the symbol reference.
# The runtime's src/core objects (nk_font, nk_json, nk_xb, nk_input_profile and the platform file)
# come from native-core-objects-core, which native-core-tests builds for the product core tests
# already: the same sources, no runtime-only define, so the focused link does not compile them a
# third time (tools/test_native_core_build.py counts one compile per flag set).
HLE_MEDIA_FOCUS_SRCS := src/rt/hle_mpeg.c src/rt/hle_display.c src/rt/hle_audio.c \
                        src/rt/hle_audio_codec.c src/rt/hle_route.c src/rt/hle_input.c
# NC_OBJ_DIR is set here because the prerequisite list below is read before the Native Product Core
# Tests block that used to define it.
NC_OBJ_DIR := $(BUILD_ROOT)/native-core
PSMF_MEDIA_FOCUSED_SHARED_SRCS := $(filter $(PLAYER_CORE_SOURCES) $(PLAYER_PLAT_SOURCES),$(filter src/core/%,$(RT_SRCS)))
PSMF_MEDIA_FOCUSED_CORE_RT := $(addprefix $(BUILD_DIR)/,$(notdir $(patsubst %.c,%.o,$(PSMF_MEDIA_FOCUSED_SHARED_SRCS))))
PSMF_MEDIA_FOCUSED_RT_OBJS := $(filter-out $(PSMF_MEDIA_FOCUSED_CORE_RT),$(PSMF_MEDIA_RUNTIME_OBJS))
PSMF_MEDIA_FOCUSED_OBJS := $(PSMF_MEDIA_FOCUSED_RT_OBJS) \
                           $(patsubst $(BUILD_DIR)/%,$(NC_OBJ_DIR)/core/%,$(PSMF_MEDIA_FOCUSED_CORE_RT))
psmf-media-focused-selftest: native-core-objects-core $(PSMF_MEDIA_FOCUSED_RT_OBJS) $(HLE_OBJS) $(RT_GE_O) $(GENERIC_TITLE_CONFIG_HEADER) $(ATRAC3P_OBJS) $(BUILD_DIR)/atrac3p_bridge.o tests/native/hle_focus_media_stubs.c tools/hle_focus_check.py
	$(CC) $(CFLAGS) $(FUZZ_SAN_FLAGS) -Isrc/rt -std=c11 -Werror -c src/rt/psmf_producer.c -o $(BUILD_DIR)/psmf_producer_media_selftest.o
	$(CC) $(CFLAGS) $(FLIGHT_IDENTITY_DEFS) $(FUZZ_SAN_FLAGS) -DSR_MPEG_MEDIA_SELFTEST -Isrc/rt -std=c11 -Werror -ffunction-sections -fdata-sections -c tests/native/psmf_media_selftest.c -o $(BUILD_DIR)/psmf_media_selftest.o
	$(CC) $(HLE_INCLUDES) $(CFLAGS) -I$(GENERIC_TITLE_CONFIG_DIR) -DSR_MPEG_MEDIA_SELFTEST -Isrc/rt -std=c11 -Werror -c tests/native/hle_focus_media_stubs.c -o $(BUILD_DIR)/hle_focus_media_stubs.o
	$(file >$(BUILD_DIR)/psmf_media_focused_selftest.rsp,$(BUILD_DIR)/psmf_producer_media_selftest.o $(BUILD_DIR)/psmf_media_selftest.o $(PSMF_MEDIA_FOCUSED_OBJS) $(RT_GE_O) $(ATRAC3P_OBJS) $(BUILD_DIR)/atrac3p_bridge.o)
	$(CC) $(HLE_INCLUDES) $(CFLAGS) -I$(GENERIC_TITLE_CONFIG_DIR) $(FLIGHT_IDENTITY_DEFS) $(FUZZ_SAN_FLAGS) -DSR_MPEG_MEDIA_SELFTEST -Isrc/rt -std=c11 -Wno-unused-function -ffunction-sections -fdata-sections \
		-o $(BUILD_DIR)/psmf_media_focused_selftest.exe \
		$(HLE_MEDIA_FOCUS_SRCS) $(BUILD_DIR)/hle_focus_media_stubs.o @$(BUILD_DIR)/psmf_media_focused_selftest.rsp \
		$(PSMF_MEDIA_LIBS) $(LDFLAGS) $(LIBS) $(LD_GC_SECTIONS)
	$(PYTHON) tools/hle_focus_check.py --exe $(BUILD_DIR)/psmf_media_focused_selftest.exe --objdir $(BUILD_DIR) \
		--include $(HLE_MEDIA_FOCUS_SRCS) --stub $(BUILD_DIR)/hle_focus_media_stubs.o --require hle_register_psmf_player_handlers sr_hle_test_psmf_av_reset
	$(BUILD_DIR)/psmf_media_focused_selftest.exe $(if $(MEDIA_FUZZ_ITERS),--fuzz-iters $(MEDIA_FUZZ_ITERS),)
	$(BUILD_DIR)/psmf_media_focused_selftest.exe --videorec-audio $(BUILD_DIR)/videorec_audio_channel channel
	$(BUILD_DIR)/psmf_media_focused_selftest.exe --videorec-audio $(BUILD_DIR)/videorec_audio_output2 output2
	$(BUILD_DIR)/psmf_media_focused_selftest.exe --videorec-audio $(BUILD_DIR)/videorec_audio_src src

# The focused link (#307) builds the runtime scheduler and SDL3 audio backend. Only the
# Linux aggregate can omit it, and only after discovery. A clean goal bypasses discovery.
# An explicit media goal must never be announced as skipped, even in a mixed invocation.
NATIVE_CORE_NO_SDL3 := $(filter posix-Linux-none,$(NK_TARGET_OS)-$(HOST_KIND)-$(SDL3_PROVIDER))
ifneq ($(strip $(SDL3_EXPLICIT_REQUEST) $(filter 1,$(NK_REQUIRE_SDL3)) \
    $(filter clean distclean clean-preview psmf-media-focused-selftest,$(MAKECMDGOALS))),)
NATIVE_CORE_NO_SDL3 :=
endif
ifeq ($(NATIVE_CORE_NO_SDL3),)
native-core-tests: psmf-media-focused-selftest
endif

audio-selftest:
	$(CC) $(CFLAGS) $(LDFLAGS) -Isrc/rt -DSR_AUDIO_SELFTEST \
		src/rt/audio_sdl3.c src/rt/perf.c -lSDL3 -lm \
		-o $(BUILD_DIR)/audio_selftest$(EXE_EXT)
	$(BUILD_DIR)/audio_selftest$(EXE_EXT)

# audio-resampler-bench -- fixed-seed, synthetic-input timing and bit-exact hash of the
# sr_audio_resampler_* streaming converter. Uses $(CFLAGS) so RUNTIME_OPT (default -O0)
# selects the optimisation level for both sides of a comparison.
audio-resampler-bench:
	$(CC) $(CFLAGS) $(LDFLAGS) -Isrc/rt -o $(BUILD_DIR)/audio_resampler_bench$(EXE_EXT) \
		tests/fixtures/audio_resampler_bench/audio_resampler_bench.c src/rt/audio_resample.c src/rt/perf.c -lm
	$(BUILD_DIR)/audio_resampler_bench$(EXE_EXT)

# -Wno-unused-function: unused static helpers, mostly src/rt/hle.c; 75 warnings without it (#735 item 9).
HLE_THREAD_SELFTEST_BIN = $(BUILD_DIR)/hle_thread_selftest.exe

# Exercise real SDL events, the GUI's dialog pass and present completion, and guest
# savedata Updates in one process. Only this variant links the window and Ace UI.
# gui.c calls the Anime4K movie pass, which SDL3VK_SRCS does not carry and the dialog build does not
# stub, so the list names it; only --gc-sections hid the gap on Linux (#5115). It links no GE renderer:
# gui.c has the stand-ins, and tools/test_build_truth.py checks that none is missing (#6118).
HLE_DIALOG_RENDER_SOURCES = $(filter-out src/rt/fbcap_policy.c src/rt/videorec.c src/rt/sr_coro.c src/rt/ace.c src/core/nk_shared_helpers.c src/core/nk_json.c $(PLAYER_PLATFORM_SRC),$(SDL3VK_SRCS)) \
	src/rt/gpu_sdl3vk/ace_ui.c $(NK_UI_CORE_SRCS) src/ui/backend/nk_ui_vk.c \
	src/rt/overlay/overlay_host.c src/rt/gpu_sdl3vk/anime4k_pass.c

$(BUILD_DIR)/gui_dialog_render_selftest.o: src/rt/gui.c src/rt/gpu_sdl3vk/ace_ui.h src/rt/gpu_sdl3vk/sdl3vk.h src/rt/dialog_ui.h
	$(CC) $(CFLAGS) -Isrc/ui -DSR_GUI_PRESENT_SELFTEST -DSR_GUI_DIALOG_RENDER_SELFTEST \
		-ffunction-sections -fdata-sections -Wno-unused-function -Wno-unused-variable -c $< -o $@

.PHONY: hle-dialog-render-selftest hle-dialog-render-selftest-build
hle-dialog-render-selftest hle-dialog-render-selftest-build: HLE_THREAD_SELFTEST_BIN = $(BUILD_DIR)/hle_dialog_render_selftest.exe
hle-dialog-render-selftest hle-dialog-render-selftest-build: HLE_THREAD_SELFTEST_EXTRA = $(BUILD_DIR)/gui_dialog_render_selftest.o $(HLE_DIALOG_RENDER_SOURCES)
hle-dialog-render-selftest hle-dialog-render-selftest-build: HLE_THREAD_SELFTEST_FLAGS = -DSR_GUI_DIALOG_RENDER_SELFTEST -DNK_UI_WITH_VULKAN -Isrc/ui -Isrc/rt/overlay -Ithird_party/clay
hle-dialog-render-selftest: hle-dialog-render-selftest-build
	$(NK_REQUIRE_POSIX_SHELL)
	@for case in scrim-only no-glyphs partial-glyphs recover device-lost success touch terminal-present terminal-submit; do \
		SR_WINDOW_HIDDEN=1 $(HLE_THREAD_SELFTEST_BIN) --dialog-renderer $$case || exit $$?; \
	done
	@status=0; for case in msg-no-glyphs msg-partial-glyphs msg-next msg-success msg-touch msg-still-picture; do \
		SR_WINDOW_HIDDEN=1 $(HLE_THREAD_SELFTEST_BIN) --dialog-renderer $$case || status=$$?; \
	done; exit $$status

# The dialog variant links with hle-thread-selftest-build's own rule, run as a sub-make with
# this variant's binary, flags and extra sources once gui_dialog_render_selftest.o exists.
# A target-specific variable cannot add a prerequisite to that shared rule, and naming the
# object beside it left the order to make: on a clean Windows tree the link ran first (#3753).
hle-dialog-render-selftest-build: $(BUILD_DIR)/gui_dialog_render_selftest.o
	$(MAKE) --no-print-directory hle-thread-selftest-build \
		"HLE_THREAD_SELFTEST_BIN=$(HLE_THREAD_SELFTEST_BIN)" \
		"HLE_THREAD_SELFTEST_EXTRA=$(HLE_THREAD_SELFTEST_EXTRA)" \
		"HLE_THREAD_SELFTEST_FLAGS=$(HLE_THREAD_SELFTEST_FLAGS)"

# The production-HLE selftest executables (hle-thread-selftest-build with its variants, and
# hle-title-selftest-one) compile each source to an object of its own, then link the objects, so
# make -j spreads the compiles and a compiler cache can keep them (#4169). They used to compile
# and link every source in one compiler run, which neither could split. Each source gets the
# flags that run gave it, and the link names the objects in the order it named the sources.
#
# One variant's objects share a folder beneath $(BUILD_DIR)/selftest-obj. An object compiles
# again when its source, a header it read (its .d file) or the folder's compile record changes.
# The record (compile.cmd) holds the compiler command, the runtime profile (which names the
# compiler's identity) and the input list: a run whose record differs deletes the folder's objects
# first, so an object compiled without a define, a flag, a harness copy or a compiler the run
# names is never linked. The executable's command record and the object prerequisites
# decide whether its link can be reused.

# The shared inputs, in link order: every runtime source, then the objects other rules build.
HLE_SELFTEST_LINK_INPUTS := $(HLE_SRCS) src/rt/ace.c src/rt/videorec.c src/rt/replay_checkpoint.c src/rt/nkstate.c src/rt/cheats.c src/core/nk_cheats.c src/rt/audio_resample.c src/rt/osk_overlay.c src/rt/msgdialog_overlay.c src/rt/dialog_ui.c src/rt/flash0_font.c src/rt/pgf_public.c src/rt/guest_printf.c src/rt/archive_vfs.c src/core/nk_xb.c src/core/nk_adhoc_relay.c src/core/nk_adhoc_net.c src/core/nk_adhoc_relay_client.c src/core/nk_adhoc_lan_host.c src/core/nk_json.c src/core/nk_memstick_layout.c src/core/nk_font.c src/core/nk_shared_helpers.c $(PLAYER_PLAT_SOURCES) src/rt/prx_loader.c src/rt/flight_recorder.c src/rt/nested_frames.c src/rt/stale_code.c src/rt/guest_interp.c src/rt/cpu_lle.c src/rt/domain_mode.c src/rt/sr_coro.c src/rt/title_config.c src/rt/psmf_producer.c src/rt/savedata.c $(PGD_BACKEND_SRC) $(PGD_CRYPTO_SRCS) \
	src/rt/atrac3p_bridge.c $(ATRAC3P_SRCS) src/rt/mp3_bridge.c src/rt/nk_jpeg.c src/rt/vfpu_tables.c \
	src/rt/h264_mf.c src/rt/h264_null.c src/rt/h264_ffmpeg.c $(H264_SUB_OBJS) \
	src/rt/fbcap_policy.c $(RT_GE_O) src/rt/ge_capture.c src/rt/ge_thread.c
HLE_SELFTEST_CODE_FLAGS := -ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables -fno-unwind-tables -Wno-unused-function

# nk_selftest_obj(folder, source): the source's object, at the source's own path beneath folder;
# a source outside the checkout (a mutant's copy in a scratch folder) goes to abs/<its name>.
nk_selftest_obj = $(1)/$(if $(filter /%,$(2))$(findstring :,$(2)),abs/$(notdir $(basename $(2))),$(subst ../,up/,$(basename $(2)))).o
# nk_selftest_objs(folder, inputs): each .c input's object and each object input, in input order.
nk_selftest_objs = $(foreach input,$(2),$(if $(filter %.c,$(input)),$(call nk_selftest_obj,$(1),$(input)),$(input)))
# The compile record's writer: it creates the object folders, and when NK_SELFTEST_COMMAND plus
# the text of the NK_SELFTEST_FOLD files differs from the record it deletes the objects and
# dependency (and coverage) files beneath the record, then writes it. It also writes the link's
# response file (link.rsp, the NK_SELFTEST_OBJS list) beside it: under a long scratch BUILD_ROOT
# the link line is longer than the 8191 bytes cmd.exe runs (see psmf-media-selftest).
NK_SELFTEST_RECORD_PY := import os, sys, pathlib; record = pathlib.Path(sys.argv[1]); [pathlib.Path(f).mkdir(parents=True, exist_ok=True) for f in sys.argv[2:]]; text = os.environ['NK_SELFTEST_COMMAND'] + ''.join(pathlib.Path(f).read_text(encoding='utf-8') for f in os.environ['NK_SELFTEST_FOLD'].split()); stale = not (record.is_file() and record.read_text(encoding='utf-8') == text); [p.unlink() for p in (sorted(record.parent.rglob('*')) if stale else []) if p.suffix in ('.o', '.d', '.gcno', '.gcda')]; stale and record.write_text(text, encoding='utf-8'); (record.parent / 'link.rsp').write_text(os.environ['NK_SELFTEST_OBJS'], encoding='utf-8')

# nk_selftest_rules(folder, flags variable, inputs, what every compile waits for, configure
# variable, configured header): the compile record, one compile rule per .c input and the
# dependency files the compiles wrote. A missing dependency file forces just its object to
# rebuild so absent header prerequisites cannot make stale inputs look current.
# Two inputs that would share one object stop the build by name. The configure variable,
# if named, is a command the record runs first: it writes the
# configured header, whose text the record holds, so every object is compiled after it and a
# changed configuration recompiles them all. (A rule of its own for that header would clash with
# the runtime's $(TITLE_CONFIG_HEADER) rule when a caller names the same file.)
define nk_selftest_rules
$(1)/compile.cmd: export NK_SELFTEST_COMMAND = $$(CC) $$($(2)) $$(RUNTIME_PROFILE_HASH) $(3)
$(1)/compile.cmd: export NK_SELFTEST_FOLD = $(6)
$(1)/compile.cmd: export NK_SELFTEST_OBJS = $(call nk_selftest_objs,$(1),$(3))
$(1)/compile.cmd: FORCE
	$(if $(5),$$($(5)))
	$(if $(filter-out $(words $(call nk_selftest_objs,$(1),$(3))),$(words $(sort $(call nk_selftest_objs,$(1),$(3))))),$$(error two selftest inputs compile to one object in $(1)))"$$(PYTHON)" -c "$$(NK_SELFTEST_RECORD_PY)" "$$@" $(sort $(dir $(filter $(1)/%,$(call nk_selftest_objs,$(1),$(3)))))
$(foreach source,$(filter %.c,$(3)),
$(call nk_selftest_obj,$(1),$(source)): $(source) $(1)/compile.cmd \
	$(if $(wildcard $(basename $(call nk_selftest_obj,$(1),$(source))).d),,FORCE) | $(4)
	$$(CC) $$($(2)) $$(DEPFLAGS) -c $(source) -o $$@
)
-include $(patsubst %.o,%.d,$(filter $(1)/%,$(call nk_selftest_objs,$(1),$(3))))
endef

# The thread selftest and its variants (the dialog renderer's, the AOT boundary's) each keep their
# own objects, so switching between them relinks without recompiling.
HLE_THREAD_SELFTEST_CFLAGS = $(HLE_INCLUDES) $(CFLAGS) -I$(GENERIC_TITLE_CONFIG_DIR) -DSR_HLE_THREAD_SELFTEST -DSR_CORO_LIFECYCLE_TEST -DSR_SCHED_LIVENESS_TEST -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(HLE_AOT_BOUNDARY_DEFINE) $(HLE_THREAD_SELFTEST_FLAGS) \
	$(HLE_SELFTEST_CODE_FLAGS)
HLE_THREAD_SELFTEST_OBJ_DIR := $(BUILD_DIR)/selftest-obj/$(basename $(notdir $(HLE_THREAD_SELFTEST_BIN)))$(if $(HLE_AOT_BOUNDARY_DEFINE),-aot-boundary)
HLE_THREAD_SELFTEST_INPUTS := $(HLE_THREAD_SELFTEST_SOURCE) $(HLE_THREAD_SELFTEST_EXTRA) $(HLE_SELFTEST_LINK_INPUTS)
HLE_THREAD_SELFTEST_OBJS := $(call nk_selftest_objs,$(HLE_THREAD_SELFTEST_OBJ_DIR),$(HLE_THREAD_SELFTEST_INPUTS))
$(eval $(call nk_selftest_rules,$(HLE_THREAD_SELFTEST_OBJ_DIR),HLE_THREAD_SELFTEST_CFLAGS,$(HLE_THREAD_SELFTEST_INPUTS),$(GENERIC_TITLE_CONFIG_HEADER)))

# The objects' compile record writes link.rsp, and the executable depends on every
# object the response file names. The recorded signature also names the ordered inputs
# and compiler profile, so falling back to an older variant's objects still relinks.
HLE_THREAD_SELFTEST_LINK = $(CC) $(HLE_THREAD_SELFTEST_CFLAGS) $(LDFLAGS) $(LD_GC_SECTIONS) $(REPRODUCIBLE_LINK_FLAG) -o $(HLE_THREAD_SELFTEST_BIN) @$(HLE_THREAD_SELFTEST_OBJ_DIR)/link.rsp $(LIBS)
HLE_THREAD_SELFTEST_SIGNATURE = $(HLE_THREAD_SELFTEST_LINK) $(RUNTIME_PROFILE_HASH) $(HLE_THREAD_SELFTEST_INPUTS)
# A dialog sub-make printed by make -n has not built the parent's extra object yet.
HLE_THREAD_SELFTEST_EXTRA_FILES := $(filter-out %.c,$(HLE_THREAD_SELFTEST_EXTRA))
HLE_THREAD_SELFTEST_DRY_RUN := $(findstring n,$(firstword -$(MAKEFLAGS)))
HLE_THREAD_SELFTEST_MISSING = $(filter-out $(wildcard $(HLE_THREAD_SELFTEST_EXTRA_FILES)),$(HLE_THREAD_SELFTEST_EXTRA_FILES))
HLE_THREAD_SELFTEST_LINK_OBJS := $(if $(HLE_THREAD_SELFTEST_DRY_RUN),$(filter-out $(HLE_THREAD_SELFTEST_MISSING),$(HLE_THREAD_SELFTEST_OBJS)),$(HLE_THREAD_SELFTEST_OBJS))
-include $(HLE_THREAD_SELFTEST_BIN).link-record
# A deleted executable is forced too: under the global .SECONDARY (mk/public_targets.mk) Make
# skips a missing prerequisite while the .recorded file that needs it is current (#5963).
ifneq ($(or $(call nk_command_stale,$(HLE_THREAD_SELFTEST_RECORDED),$(HLE_THREAD_SELFTEST_SIGNATURE),$(HLE_THREAD_SELFTEST_BIN).link-record),$(HLE_THREAD_SELFTEST_MISSING),$(if $(wildcard $(HLE_THREAD_SELFTEST_BIN)),,no-executable)),)
$(HLE_THREAD_SELFTEST_BIN) $(HLE_THREAD_SELFTEST_BIN).recorded: FORCE
endif

hle-thread-selftest-build: $(HLE_THREAD_SELFTEST_BIN).recorded

$(HLE_THREAD_SELFTEST_BIN): $(HLE_THREAD_SELFTEST_LINK_OBJS)
	$(if $(HLE_THREAD_SELFTEST_DRY_RUN),,$(if $(HLE_THREAD_SELFTEST_MISSING),$(error missing selftest link input(s): $(HLE_THREAD_SELFTEST_MISSING))))
	$(HLE_THREAD_SELFTEST_LINK)

# The record is written only after the prerequisite link succeeds.
$(HLE_THREAD_SELFTEST_BIN).recorded: $(HLE_THREAD_SELFTEST_BIN)
	$(call nk_record_command,$(HLE_THREAD_SELFTEST_BIN).link-record,HLE_THREAD_SELFTEST_RECORDED,$(HLE_THREAD_SELFTEST_SIGNATURE))
	$(call nk_record_command,$(HLE_THREAD_SELFTEST_BIN).recorded,HLE_THREAD_SELFTEST_LINKED,$(HLE_THREAD_SELFTEST_SIGNATURE))

hle-thread-selftest: hle-thread-selftest-build
	$(call nk_run,$(BUILD_DIR)/hle_thread_selftest.exe)

# hle-thread-compact-selftest -- the same fixture in Lite's compact 32 MiB layout (#3492). It
# builds under a build root of its own, because LITE_COMPACT_MEMORY changes every runtime object,
# runs the whole fixture, then the two modes only that layout compiles: where the user partition
# starts and ends (--compact-partition-bounds) and the exit dumps of the scratchpad and swizzled
# VRAM windows (--compact-exit-dump). hle-title-selftest runs it, so hosted Linux does too.
HLE_COMPACT_BUILD_ROOT = $(BUILD_ROOT)/lite-compact
HLE_COMPACT_BUILD_DIR = $(HLE_COMPACT_BUILD_ROOT)/$(GAME_NAME)
hle-thread-compact-selftest:
	$(MAKE) --no-print-directory LITE_COMPACT_MEMORY=1 BUILD_ROOT=$(HLE_COMPACT_BUILD_ROOT) \
		BUILD_DIR=$(HLE_COMPACT_BUILD_DIR) hle-thread-selftest-build
	$(call nk_run,$(HLE_COMPACT_BUILD_DIR)/hle_thread_selftest.exe)
	$(call nk_run,$(HLE_COMPACT_BUILD_DIR)/hle_thread_selftest.exe) --compact-partition-bounds
	$(call nk_run,$(HLE_COMPACT_BUILD_DIR)/hle_thread_selftest.exe) --compact-exit-dump

aot-return-boundary-thread-selftest:
	$(MAKE) --no-print-directory hle-thread-selftest-build HLE_AOT_BOUNDARY_SELFTEST=1
	$(call nk_run,$(BUILD_DIR)/hle_thread_selftest.exe) --aot-return-boundary
	$(call nk_run,$(BUILD_DIR)/hle_thread_selftest.exe) --resume-describe

# hle-title-selftest — run the same production-HLE executable against the generic
# profile and both public fixture profiles, then the fixture in Lite's compact layout,
# its other build-time configuration (hle-thread-compact-selftest). The optional
# configured profile is invoked by tools/test_hle_title_config_behavior.py with a
# temporary synthetic manifest; no title-specific fixture is committed merely to make
# this gate pass.
HLE_TITLE_SELFTEST_CONFIGS := generic fixture-a fixture-b
HLE_TITLE_SELFTEST_MANIFEST_generic :=
HLE_TITLE_SELFTEST_MANIFEST_fixture-a := assets/titles/pspdev-phase5.json
HLE_TITLE_SELFTEST_MANIFEST_fixture-b := assets/titles/synthetic.json
HLE_TITLE_CONFIG ?= generic
HLE_TITLE_MANIFEST ?= $(HLE_TITLE_SELFTEST_MANIFEST_$(HLE_TITLE_CONFIG))
HLE_TITLE_SELFTEST_DIR := $(BUILD_DIR)/title-config/hle-$(HLE_TITLE_CONFIG)
HLE_TITLE_SELFTEST_HEADER := $(HLE_TITLE_SELFTEST_DIR)/sr_title_config.h
HLE_TITLE_SELFTEST_CONFIG_ARG := $(if $(strip $(HLE_TITLE_MANIFEST)),--manifest $(strip $(HLE_TITLE_MANIFEST)),)
HLE_TITLE_SELFTEST_EXE := $(BUILD_DIR)/hle_title_production_selftest_$(HLE_TITLE_CONFIG).exe

# The generic configuration's sub-make builds and runs the thread selftest's executable, so that
# executable is built here first. Named beside hle-thread-selftest under -j, the two would else
# link one file at once, and run at once in the one scratch folder the harness uses (#5963).
hle-title-selftest: hle-thread-selftest-build $(filter hle-thread-selftest,$(MAKECMDGOALS))
	$(MAKE) --no-print-directory hle-title-selftest-one HLE_TITLE_CONFIG=generic HLE_TITLE_MANIFEST=
	$(MAKE) --no-print-directory hle-title-selftest-one HLE_TITLE_CONFIG=fixture-a HLE_TITLE_MANIFEST=assets/titles/pspdev-phase5.json
	$(MAKE) --no-print-directory hle-title-selftest-one HLE_TITLE_CONFIG=fixture-b HLE_TITLE_MANIFEST=assets/titles/synthetic.json
	$(MAKE) --no-print-directory hle-thread-compact-selftest

# -Wno-unused-function: unused static helpers, mostly src/rt/hle.c; 225 warnings without it across the three hle-title-selftest configs (#735 item 9).
# Each configuration compiles its objects beside the others' (see hle-thread-selftest-build); its
# compile record runs the configuration tool first and holds the header it writes.
HLE_TITLE_SELFTEST_CFLAGS = $(HLE_INCLUDES) $(CFLAGS) -I$(HLE_TITLE_SELFTEST_DIR) $(HLE_SELFTEST_DEFINES) $(HLE_SELFTEST_CODE_FLAGS)
HLE_TITLE_SELFTEST_OBJ_DIR := $(BUILD_DIR)/selftest-obj/hle-title-$(HLE_TITLE_CONFIG)
HLE_TITLE_SELFTEST_INPUTS := tests/native/hle_thread_selftest.c $(HLE_SELFTEST_LINK_INPUTS)
HLE_TITLE_SELFTEST_OBJS := $(call nk_selftest_objs,$(HLE_TITLE_SELFTEST_OBJ_DIR),$(HLE_TITLE_SELFTEST_INPUTS))
HLE_TITLE_SELFTEST_CONFIGURE = "$(PYTHON)" $(TITLE_CONFIG_TOOL) $(HLE_TITLE_SELFTEST_CONFIG_ARG) --output $(HLE_TITLE_SELFTEST_HEADER)
$(eval $(call nk_selftest_rules,$(HLE_TITLE_SELFTEST_OBJ_DIR),HLE_TITLE_SELFTEST_CFLAGS,$(HLE_TITLE_SELFTEST_INPUTS),,HLE_TITLE_SELFTEST_CONFIGURE,$(HLE_TITLE_SELFTEST_HEADER)))

# With a stock thread harness and no title manifest or title output override, the
# generic configuration runs the same executable. The separate title object rules
# remain addressable, and a configured title build always uses its own objects.
HLE_TITLE_SELFTEST_REUSES_THREAD_BIN := $(and $(filter generic,$(HLE_TITLE_CONFIG)),$(if $(strip $(HLE_TITLE_MANIFEST)),,yes),$(if $(filter-out file,$(origin HLE_TITLE_SELFTEST_DIR) $(origin HLE_TITLE_SELFTEST_HEADER) $(origin HLE_TITLE_SELFTEST_EXE) $(origin HLE_TITLE_SELFTEST_CFLAGS) $(origin HLE_TITLE_SELFTEST_INPUTS) $(origin HLE_SELFTEST_DEFINES) $(origin HLE_THREAD_SELFTEST_CFLAGS) $(origin HLE_THREAD_SELFTEST_INPUTS) $(origin GENERIC_TITLE_CONFIG_DIR) $(origin GENERIC_TITLE_CONFIG_HEADER)),,yes),$(filter tests/native/hle_thread_selftest.c,$(HLE_THREAD_SELFTEST_SOURCE)),$(if $(strip $(HLE_AOT_BOUNDARY_DEFINE)$(HLE_THREAD_SELFTEST_FLAGS)$(HLE_THREAD_SELFTEST_EXTRA)),,yes))
ifneq ($(HLE_TITLE_SELFTEST_REUSES_THREAD_BIN),)
hle-title-selftest-one: hle-thread-selftest-build
	$(call nk_run,$(HLE_THREAD_SELFTEST_BIN)) --title-config
else
hle-title-selftest-one: $(HLE_TITLE_SELFTEST_EXE).recorded
	$(call nk_run,$(HLE_TITLE_SELFTEST_EXE)) --title-config
endif

HLE_TITLE_SELFTEST_LINK = $(CC) $(HLE_TITLE_SELFTEST_CFLAGS) $(LDFLAGS) $(LD_GC_SECTIONS) $(REPRODUCIBLE_LINK_FLAG) -o $(HLE_TITLE_SELFTEST_EXE) @$(HLE_TITLE_SELFTEST_OBJ_DIR)/link.rsp $(LIBS)
HLE_TITLE_SELFTEST_SIGNATURE = $(HLE_TITLE_SELFTEST_LINK) $(RUNTIME_PROFILE_HASH) $(HLE_TITLE_SELFTEST_INPUTS)
-include $(HLE_TITLE_SELFTEST_EXE).link-record
ifneq ($(or $(call nk_command_stale,$(HLE_TITLE_SELFTEST_RECORDED),$(HLE_TITLE_SELFTEST_SIGNATURE),$(HLE_TITLE_SELFTEST_EXE).link-record),$(if $(wildcard $(HLE_TITLE_SELFTEST_EXE)),,no-executable)),)
$(HLE_TITLE_SELFTEST_EXE) $(HLE_TITLE_SELFTEST_EXE).recorded: FORCE
endif

$(HLE_TITLE_SELFTEST_EXE): $(HLE_TITLE_SELFTEST_OBJS)
	$(HLE_TITLE_SELFTEST_LINK)

$(HLE_TITLE_SELFTEST_EXE).recorded: $(HLE_TITLE_SELFTEST_EXE)
	$(call nk_record_command,$(HLE_TITLE_SELFTEST_EXE).link-record,HLE_TITLE_SELFTEST_RECORDED,$(HLE_TITLE_SELFTEST_SIGNATURE))
	$(call nk_record_command,$(HLE_TITLE_SELFTEST_EXE).recorded,HLE_TITLE_SELFTEST_LINKED,$(HLE_TITLE_SELFTEST_SIGNATURE))

# Emit one scalar production-HLE comparison stream. Keep this target separate from the normal
# selftest so a deliberate FAIL remains visible in the record without turning the build recipe
# into a second standalone oracle implementation.
psp-oracle-nakagawa: hle-thread-selftest-build
	"$(PYTHON)" tools/psp_oracle/run_nakagawa.py --executable "$(BUILD_DIR)/hle_thread_selftest.exe" --output "$(PSP_ORACLE_OUTPUT)" -- --psp-oracle --case "$(PSP_ORACLE_CASE)" --artifact "$(BUILD_DIR)/hle_thread_selftest.exe" --source-commit "$(PSP_ORACLE_SOURCE_COMMIT)" --model "$(PSP_ORACLE_MODEL)" --firmware "$(PSP_ORACLE_FIRMWARE)"

psp-oracle: psp-oracle-nakagawa

# Production generated-code smoke stream.  The PSP-side ELF must be built from
# tests/fixtures/psp_oracle with CASE=smoke first; this target then runs the normal
# codegen on that exact ELF and links the generated guest body into the existing
# production-HLE selftest executable.  No host-side sum implementation is used.
psp-oracle-nakagawa-smoke-generate: $(PSP_ORACLE_SMOKE_STAMP)

$(PSP_ORACLE_SMOKE_STAMP): $(PSP_ORACLE_SMOKE_ELF) tools/psp_oracle/build_nakagawa_smoke.py tools/codegen.py tools/analyze.py tools/analyze_cfg.py
	"$(PYTHON)" tools/psp_oracle/build_nakagawa_smoke.py --elf "$(PSP_ORACLE_SMOKE_ELF)" --out-dir "$(PSP_ORACLE_SMOKE_DIR)"
	"$(PYTHON)" -c "from pathlib import Path; Path(r'$(PSP_ORACLE_SMOKE_STAMP)').write_text('generated\n', encoding='ascii')"

$(PSP_ORACLE_SMOKE_HEADER) $(PSP_ORACLE_SMOKE_CHUNK) $(PSP_ORACLE_SMOKE_ADAPTER): $(PSP_ORACLE_SMOKE_STAMP)

# Smoke compile warnings (issue #735 item 9): no blanket -w.  The -Wno-<warning> flags on
# the compile line below are the only suppressions; each one has its reason here.
#   -Wno-unused-function: hle.c static helpers unused in this configuration (77 sites), as in the sibling selftest recipes.
#   -Wno-format-truncation: hle_thread_selftest.c test-path snprintf calls into 256/260-byte buffers; gcc cannot bound the %s arguments (13 sites).
#   -Wno-missing-field-initializers: intr_conformance.h IcProbe rows omit the trailing skip field on purpose.
#   -Wno-infinite-recursion: a generated guest loop in smoke_recomp_0.c ends in a dead tail call after an unconditional branch.
#   -Wno-sign-compare -Wno-unused-parameter -Wno-parentheses -Wno-pointer-sign: FFmpeg n4.4 ATRAC3/ATRAC3+ subset sources in src/rt/atrac3p; import deltas are documented there.
$(PSP_ORACLE_SMOKE_EXE): $(PSP_ORACLE_SMOKE_STAMP) $(H264_SUB_OBJS) $(PSP_ORACLE_SMOKE_HEADER) $(PSP_ORACLE_SMOKE_CHUNK) $(PSP_ORACLE_SMOKE_ADAPTER) tests/native/hle_thread_selftest.c $(HLE_SRCS) $(HLE_HDRS) src/core/nk_shared_helpers.c src/core/nk_adhoc_relay.c src/core/nk_adhoc_net.c src/core/nk_adhoc_relay_client.c src/core/nk_adhoc_lan_host.c src/rt/audio_resample.c src/rt/audio_resample.h src/rt/osk_overlay.c src/rt/flash0_font.c src/rt/pgf_public.c src/rt/guest_printf.c src/rt/archive_vfs.c src/core/nk_xb.c src/core/nk_json.c src/core/nk_memstick_layout.c src/rt/prx_loader.c src/rt/nested_frames.c src/rt/stale_code.c src/rt/guest_interp.c src/rt/cpu_lle.c src/rt/domain_mode.c src/rt/sr_coro.c $(PGD_BACKEND_SRC) $(PGD_CRYPTO_SRCS) $(RT_GE_O) $(GENERIC_TITLE_CONFIG_HEADER)
	$(CC) $(HLE_INCLUDES) $(CFLAGS) -I$(GENERIC_TITLE_CONFIG_DIR) $(HLE_SELFTEST_DEFINES) -DSR_PSP_ORACLE_SMOKE \
		-ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables -fno-unwind-tables \
		-Wno-unused-function -Wno-format-truncation -Wno-missing-field-initializers \
		-Wno-infinite-recursion -Wno-sign-compare -Wno-unused-parameter -Wno-parentheses -Wno-pointer-sign \
		-I"$(PSP_ORACLE_SMOKE_DIR)" $(LDFLAGS) \
		$(LD_GC_SECTIONS) $(REPRODUCIBLE_LINK_FLAG) -o "$(PSP_ORACLE_SMOKE_EXE)" \
		tests/native/hle_thread_selftest.c $(HLE_SRCS) src/rt/ace.c src/rt/videorec.c src/rt/replay_checkpoint.c src/rt/nkstate.c src/rt/cheats.c src/core/nk_cheats.c src/rt/audio_resample.c src/rt/osk_overlay.c src/rt/msgdialog_overlay.c src/rt/dialog_ui.c src/rt/flash0_font.c src/rt/pgf_public.c src/rt/guest_printf.c src/rt/archive_vfs.c src/core/nk_xb.c src/core/nk_adhoc_relay.c src/core/nk_adhoc_net.c src/core/nk_adhoc_relay_client.c src/core/nk_adhoc_lan_host.c src/core/nk_json.c src/core/nk_memstick_layout.c src/core/nk_font.c src/core/nk_shared_helpers.c $(PLAYER_PLAT_SOURCES) src/rt/prx_loader.c src/rt/flight_recorder.c src/rt/nested_frames.c src/rt/stale_code.c src/rt/guest_interp.c src/rt/cpu_lle.c src/rt/domain_mode.c src/rt/sr_coro.c src/rt/title_config.c src/rt/psmf_producer.c src/rt/savedata.c $(PGD_BACKEND_SRC) $(PGD_CRYPTO_SRCS) \
		src/rt/atrac3p_bridge.c $(ATRAC3P_SRCS) src/rt/mp3_bridge.c src/rt/nk_jpeg.c src/rt/vfpu_tables.c \
		src/rt/h264_mf.c src/rt/h264_null.c src/rt/h264_ffmpeg.c $(H264_SUB_OBJS) \
		src/rt/fbcap_policy.c $(RT_GE_O) src/rt/ge_capture.c src/rt/ge_thread.c \
		"$(PSP_ORACLE_SMOKE_DIR)/smoke_entry.c" "$(PSP_ORACLE_SMOKE_DIR)/smoke_recomp_0.c" $(LIBS)

psp-oracle-nakagawa-smoke-build: $(PSP_ORACLE_SMOKE_EXE)

psp-oracle-nakagawa-smoke: psp-oracle-nakagawa-smoke-build
	"$(PYTHON)" tools/psp_oracle/run_nakagawa.py --executable "$(PSP_ORACLE_SMOKE_EXE)" --output "$(PSP_ORACLE_SMOKE_OUTPUT)" -- --psp-oracle --case sum-1-to-100 --artifact "$(PSP_ORACLE_SMOKE_EXE)" --source-commit "$(PSP_ORACLE_SOURCE_COMMIT)" --model "$(PSP_ORACLE_MODEL)" --firmware "$(PSP_ORACLE_FIRMWARE)"

# dispatch-selftest — host-neutral unit tests for the guest code-address table (issue #45).# No game inputs needed; compiles tests/native/dispatch_selftest.c against the real primitives in
# dispatch_table.h. Asserts that guest address 0 is a first-class key (register/look up,
# hash collisions involving 0 in both orders, L1 caching, re-registration), that a real
# function at address 0 executes while an unregistered lookup does not, and that occupancy
# is independent of the key. Exit code 0 = all invariants hold.
dispatch-selftest:
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -Isrc/rt \
		-o $(BUILD_DIR)/dispatch_selftest.exe tests/native/dispatch_selftest.c
	$(BUILD_DIR)/dispatch_selftest.exe

# Host-neutral, so the aggregate runs it (audit 2026-11-17 F-803b2d02; .github/REVIEW.md names it).
native-core-tests: dispatch-selftest

# stale-code-selftest — host-neutral unit tests for the TD-27 opt-in stale
# translated-code detector (src/rt/stale_code.*). No game inputs needed; links
# only the standalone detector TU. Runs twice: gate off (an overwritten
# invalidate must stay silent) and SR_STALE_DETECT=1 (an overwritten
# translated block must fire loudly, pristine invalidates must stay silent).
# Exit code 0 = all invariants hold.
stale-code-selftest:
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -Isrc/rt \
		-o $(BUILD_DIR)/stale_code_selftest.exe tests/native/stale_code_selftest.c src/rt/stale_code.c
	$(BUILD_DIR)/stale_code_selftest.exe
	"$(PYTHON)" -c "import os,subprocess,sys; e=dict(os.environ); e['SR_STALE_DETECT']='1'; p=os.path.abspath(r'$(BUILD_DIR)/stale_code_selftest.exe'); sys.exit(subprocess.run([p], env=e).returncode)"

native-core-tests: stale-code-selftest

# cpu-lle-selftest — host-neutral unit tests for the LLE Phase 1 COP0,
# exception, and eret helpers (spec 3.2/3.3) plus the interpreter lane
# (spec 3.5). No game inputs needed; #includes recomp.c/cpu_lle.c for direct
# access to the exact helpers the generated code calls and links the real
# guest_interp.c, proving helper and interpreter behavior from one binary.
# Asserts exception EPC/Cause/EXL/BD (including delay-slot faults), eret
# return + EXL clear, user-mode traps, RI on unsupported encodings, Status /
# Cause write masking, vector selection/validation, and the LLE gate that
# keeps default-lane syscall/break fail-closed. Exit code 0 = all hold.
CPU_LLE_AOT_FIXTURE_C := $(BUILD_DIR)/cpu_lle_aot_flow_fixture.c

$(CPU_LLE_AOT_FIXTURE_C): tools/test_cpu_lle.py tools/codegen.py tools/analyze.py tools/analyze_cfg.py
	"$(PYTHON)" tools/test_cpu_lle.py --generate-lle-aot-flow-fixture $@

cpu-lle-selftest: $(GENERIC_TITLE_CONFIG_HEADER) $(CPU_LLE_AOT_FIXTURE_C)
	$(CC) $(CFLAGS) -DSR_INSTRUCTION_TRACE -I$(GENERIC_TITLE_CONFIG_DIR) $(LDFLAGS) -o $(BUILD_DIR)/cpu_lle_selftest.exe -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		tests/native/cpu_lle_selftest.c $(CPU_LLE_AOT_FIXTURE_C) src/rt/sr_coro.c src/rt/flight_recorder.c src/rt/guest_interp.c src/rt/domain_mode.c src/rt/stale_code.c src/rt/vfpu_tables.c src/rt/title_config.c src/rt/perf.c -lm
	$(BUILD_DIR)/cpu_lle_selftest.exe

# domain-mode-selftest — host-neutral unit tests for the LLE Phase 1
# per-domain HLE/LLE table and the sr_import_call() seam (spec section 4).
# Same white-box shape as cpu-lle-selftest: #includes recomp.c/cpu_lle.c/
# domain_mode.c for direct access to the exact seam the generated stubs call
# and links the real guest_interp.c, proving the LLE guest-export lane runs
# through the production linked-call boundary. No game inputs needed. Asserts
# HLE-everywhere defaults, set/get/reset/lock, the library table, NID/export
# registries (conflicts fail closed), HLE passthrough, COSIM accounting, LLE
# hit/miss/dispatch-reject, and fallback hit/miss/reject. Exit code 0 = all.
domain-mode-selftest: $(GENERIC_TITLE_CONFIG_HEADER)
	$(CC) $(CFLAGS) -I$(GENERIC_TITLE_CONFIG_DIR) $(LDFLAGS) -o $(BUILD_DIR)/domain_mode_selftest.exe \
		tests/native/domain_mode_selftest.c src/rt/sr_coro.c src/rt/flight_recorder.c src/rt/guest_interp.c src/rt/stale_code.c src/rt/vfpu_tables.c src/rt/title_config.c src/rt/perf.c -lm
	$(BUILD_DIR)/domain_mode_selftest.exe

# nkstate-selftest — the save-state/replay container (#2146, #2147), src/rt/nkstate.c. No
# game inputs needed. A synthetic guest decoder runs through production dispatch (the
# interpreter floor), is saved mid-run, restored into a clobbered arena and continued; the
# trace, CpuState and memory must equal an uninterrupted run. Also every load refusal (each
# names its field), a missing exporter and a busy subsystem blocking a capture, a lossy
# loader caught by the save-back check, and one golden file tools/test_nkstate.py also
# builds; and the replay checkpoints (src/rt/replay_checkpoint.c): two identical runs
# match, and an injected RAM or register difference is named by chunk or thread at the
# frame it happened. SR_RECORD/SR_REPLAY run in fresh child processes: a replay ends in the
# recorded state without asking the (fake) keyboard user, and a changed word, an extra poll,
# an early stop, an edited or truncated file and the host clock each end in their own named
# verdict. The record and replay children are processes of their own. Under SR_FLIGHT the first
# divergent checkpoint freezes the flight record at its newest event, in the same bytes as a run
# armed with that checkpoint trigger from the start (this fixture has no thread table and no
# refusals, which are read when a bundle is written); when the ring lost the last matching
# checkpoint, the trigger it names for the next run keeps the first events after that
# checkpoint. Save states (#2146 stage 1): a child saves at frame 12 (SR_SAVESTATE_DIR) and plays
# on; a fresh child loads the state (SR_LOADSTATE), is checked at frame 12 and plays on; both end
# in the uninterrupted run's state with its checkpoint stream, a load chains into a second save,
# and each save and load refusal is named. Exit code 0 = all hold.
# The save-state children need a runtime identity (save states refuse a build without one): a
# fixed one, so the test depends neither on git nor on the commit it runs at.
NKSTATE_SELFTEST_BUILD_ID := 0123456789abcdef0123456789abcdef01234567
nkstate-selftest: $(GENERIC_TITLE_CONFIG_HEADER)
	$(CC) $(CFLAGS) -I$(GENERIC_TITLE_CONFIG_DIR) $(LDFLAGS) -o $(BUILD_DIR)/nkstate_selftest.exe \
		-DNK_NKSTATE_TEST_SEAMS -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" -DSR_BUILD_ID=\"$(NKSTATE_SELFTEST_BUILD_ID)\" \
		tests/native/nkstate_selftest.c src/rt/nkstate.c src/rt/replay_checkpoint.c \
		src/rt/sr_coro.c src/rt/flight_recorder.c src/rt/guest_interp.c src/rt/domain_mode.c src/rt/stale_code.c \
		src/rt/vfpu_tables.c src/rt/title_config.c src/rt/perf.c -lm
	$(BUILD_DIR)/nkstate_selftest.exe

# dispatch-isolation-selftest — executable proof that dispatch() treats every target by
# the generic rules alone. No game inputs needed; tests/native/dispatch_isolation_selftest.c
# #includes recomp.c and drives the real dispatch() entry point, asserting its observable
# effect on CpuState.
#
# One configuration, the generic one. Until #363 removed the dispatch-alias collection this
# was the same generic/fixture-a/fixture-b matrix as sched-selftest, because dispatch()
# read a title binding. It reads none now, so a build against a title fixture would behave
# exactly as the generic build and prove nothing; the selftest refuses such a build by name.
# tools/test_title_runtime_config.py (DispatchReadsNoTitleConfiguration) fails when recomp.c
# reads title configuration again: that change brings the fixture builds back, with a test
# of its binding. Exit code 0 = all invariants hold.
DISPATCH_ISO_CONFIGS := generic
DISPATCH_ISO_MANIFEST_generic :=

dispatch-isolation-selftest:
	@$(foreach cfg,$(DISPATCH_ISO_CONFIGS),$(MAKE) --no-print-directory dispatch-isolation-selftest-one DISPATCH_ISO_CONFIG=$(cfg)$(NEWLINE)	)

# One configuration. The generated header lands in a directory named for it.
DISPATCH_ISO_CONFIG ?= generic
DISPATCH_ISO_DIR := $(BUILD_DIR)/title-config/$(DISPATCH_ISO_CONFIG)
DISPATCH_ISO_MANIFEST := $(DISPATCH_ISO_MANIFEST_$(DISPATCH_ISO_CONFIG))
DISPATCH_ISO_CONFIG_ARG := $(if $(strip $(DISPATCH_ISO_MANIFEST)),--manifest $(strip $(DISPATCH_ISO_MANIFEST)),)

dispatch-isolation-selftest-one: $(TITLE_CONFIG_TOOL) tools/title_manifest.py
	"$(PYTHON)" $(TITLE_CONFIG_TOOL) $(DISPATCH_ISO_CONFIG_ARG) --output $(DISPATCH_ISO_DIR)/sr_title_config.h
	$(CC) $(CFLAGS) -I$(DISPATCH_ISO_DIR) $(LDFLAGS) \
		-o $(BUILD_DIR)/dispatch_isolation_selftest_$(DISPATCH_ISO_CONFIG).exe \
		tests/native/dispatch_isolation_selftest.c src/rt/sr_coro.c src/rt/flight_recorder.c src/rt/guest_interp.c src/rt/cpu_lle.c src/rt/domain_mode.c src/rt/stale_code.c src/rt/title_config.c src/rt/vfpu_tables.c src/rt/perf.c \
		$(NK_CORE_SELFTEST_LIBS) -lm
	$(BUILD_DIR)/dispatch_isolation_selftest_$(DISPATCH_ISO_CONFIG).exe

# memory-watch-selftest — exercise the opt-in shared AOT/interpreter store hook
# against the source-owned synthetic guest in dispatch_isolation_selftest.c: once with the
# watch on the interpreter's data word, once on a main-RAM word, where a store with nothing
# armed takes the accessors' inline path (every width there must still be reported).
memory-watch-selftest: export SR_WATCH = 0x00601000:4
memory-watch-selftest: DISPATCH_ISO_CONFIG = generic
memory-watch-selftest: dispatch-isolation-selftest-one
	$(BUILD_DIR)/dispatch_isolation_selftest_$(DISPATCH_ISO_CONFIG).exe --watch 0x08801000:4

native-core-tests: memory-watch-selftest

# code-capture-selftest — code a game installs at run time (#1933), end to end with no game
# inputs: tests/native/code_capture_selftest.c installs a synthetic routine in unowned RAM and
# calls it, which stops and, under SR_CODE_CAPTURE, writes a capture; tools/code_capture.py
# translates the capture; the same harness linked with that translation proves the binding
# takes the call only while memory holds the captured code. Exit code 0 = all hold.
CODE_CAPTURE_SELFTEST_DIR := $(BUILD_DIR)/code-capture-selftest
CODE_CAPTURE_SELFTEST_SRCS := src/rt/sr_coro.c src/rt/flight_recorder.c src/rt/guest_interp.c \
	src/rt/cpu_lle.c src/rt/domain_mode.c src/rt/stale_code.c src/rt/title_config.c \
	src/rt/vfpu_tables.c src/rt/perf.c

code-capture-selftest: $(GENERIC_TITLE_CONFIG_HEADER)
	"$(PYTHON)" -c "import pathlib, sys; d = pathlib.Path(sys.argv[1]); d.mkdir(parents=True, exist_ok=True); [p.unlink() for p in d.glob('*.nkcap')]" "$(CODE_CAPTURE_SELFTEST_DIR)"
	$(CC) $(CFLAGS) -I$(GENERIC_TITLE_CONFIG_DIR) $(LDFLAGS) -o $(BUILD_DIR)/code_capture_selftest_capture.exe \
		tests/native/code_capture_selftest.c $(CODE_CAPTURE_SELFTEST_SRCS) -lm
	$(BUILD_DIR)/code_capture_selftest_capture.exe $(CODE_CAPTURE_SELFTEST_DIR)
	"$(PYTHON)" tools/code_capture.py translate --out $(CODE_CAPTURE_SELFTEST_DIR)/code_capture_unit.c $(CODE_CAPTURE_SELFTEST_DIR)
	$(CC) $(RECOMP_FLAGS) -Isrc/rt -DSR_SDL3VK -c $(CODE_CAPTURE_SELFTEST_DIR)/code_capture_unit.c \
		-o $(CODE_CAPTURE_SELFTEST_DIR)/code_capture_unit.o
	$(CC) $(CFLAGS) -I$(GENERIC_TITLE_CONFIG_DIR) $(LDFLAGS) -DCODE_CAPTURE_TRANSLATED \
		-o $(BUILD_DIR)/code_capture_selftest_bound.exe tests/native/code_capture_selftest.c \
		$(CODE_CAPTURE_SELFTEST_DIR)/code_capture_unit.o $(CODE_CAPTURE_SELFTEST_SRCS) -lm
	$(BUILD_DIR)/code_capture_selftest_bound.exe $(CODE_CAPTURE_SELFTEST_DIR)

native-core-tests: code-capture-selftest

# asset-index-selftest — host-neutral dynamic extracted-data index regression (issue #223).
# The production Windows HLE supplies the path enumeration and wide I/O; this target proves the
# shared ownership/growth/sort/lookup core with a synthetic long host path and no game input.
asset-index-selftest:
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -Isrc/rt \
		-o $(BUILD_DIR)/asset_index_selftest.exe tests/native/asset_index_selftest.c
	$(BUILD_DIR)/asset_index_selftest.exe

native-core-tests: asset-index-selftest

# These targets build or run a binary linking the SDL3/Vulkan presenter ($(SDL3VK_SRCS)), and they
# create its window hidden (#3342): SR_WINDOW_HIDDEN=1, the same presenter, swapchain, input and
# frame capture with a window that is never shown or raised (sdl3vk.c). Without it every run, and
# every leg of a run, opened a window on the desktop of the machine running the gate. No cell needs
# the window on screen: surface loss, minimise and present pacing run through their own seams.
# `make SR_WINDOW_HIDDEN=0 <target>`, or SR_WINDOW_HIDDEN=0 in the environment, shows the window.
# tools/test_build_truth.py checks that every such target is listed here.
HIDDEN_WINDOW_TARGETS := \
	ge-first-bad-draw-selftest \
	ge-replay \
	ge-thread-replay-selftest \
	gpu-ace-selftest \
	gpu-capture-selftest \
	gpu-coherence-pcache-mutant \
	gpu-coherence-selftest \
	gpu-coherence-selftest-movie-mutant \
	gpu-coherence-selftest-snapbar-mutants \
	gpu-coherence-twin-mutants \
	gpu-dst-read-mutants \
	gpu-glyph-mutant \
	gpu-glyph-selftest \
	gpu-line-mutants \
	gpu-logic-op-mutants \
	gpu-mips-mutant \
	gpu-mips-selftest \
	gpu-selftest-status \
	gpu-snapsync-selftest \
	gpu-special-mutants \
	gpu-stencil-once-mutants \
	gpu-texrepl-mutant \
	gpu-texscale-mutant \
	gpu-texscale-selftest \
	vram-view-identity-selftest
$(HIDDEN_WINDOW_TARGETS): export SR_WINDOW_HIDDEN ?= 1

# Mesa's software Vulkan driver compiles every pipeline with LLVM, which is nearly all of a run's time there. Without LLVM's
# optimization passes (GALLIVM_PERF=nopt) gpu-coherence-selftest's write-mask leg took a fifth of the time and drew the same
# pixels. No other driver reads the variable, and one set in the shell stays. Hosted CI runs the two targets named here on
# that driver as well.
$(HIDDEN_WINDOW_TARGETS) fsr3-pass-selftest hle-dialog-render-selftest: export GALLIVM_PERF ?= nopt

# gpu-coherence-selftest — Vulkan-backed production-path regression for CPU writes that
# overlap persistent GPU targets. The harness owns synthetic guest memory only; target
# acquire, dirty notification, reacquire, and readback all execute ge_gpu.c's real path.
# The scaled-upload case (#1296), the per-fragment mip level case (#1373), the readback-rows
# case (#323, also on its SR_GPU_READBACK_FULL reference path), depth-small-access,
# depth-partial-users and depth-partial-order (#3322: a depth buffer the CPU touches between draws),
# the undrawn-rows case, the widescreen Fill case (#1881), the write-back-order and stacked-pictures
# cases (#3972, #5937: pictures that share guest bytes, and the write-backs they cost) and detail-kept
# (#5937: a write-back keeps the other picture's detail beside it) run again alone at render scales 2 and 4,
# and so does mip-span
# (#5779: a triangle's mip level is ge.c's, one per 4-pixel span; its random meshes at 1x only) and mip-sheet (#6074:
# mip levels no halving chain holds; above 1x only which level a pixel shows); the sprite-scaled and
# uv-edge-clamp cases (#2110) and rtt-scale and rtt-scale-offset (#2052:
# a quarter-size render target, its own or a sub-rectangle of a larger one, sampled back, linear,
# at the render scale and not at 1x, then read by the CPU) run alone at scales 2, 3 and 4; rtt-edge (a texture inside a target
# clamps and repeats at its own size) run alone at scales 2 and 4, rtt-palette (#3216: an 8888
# target read as CLUT32, bound directly with the palette looked up in the shader, plain and blended
# against the destination) at 2 and 4, with the native twin and on the snapshot path, rtt-depth-alias (a depth read
# inside a colour target's span) at 4, rtt-1x-reads (#2279: the render-target reads that
# decode guest VRAM at 1x at every scale), rtt-own-format (#5780: such a read of the target being
# drawn, which goes to ge.c where it meets the pixels drawn) and rtt-vram-view (a target read
# through each view of VRAM) at 2 and 4 (the whole-suite run covers 1x). wide-stride (#3287: a target whose rows are wider than its
# image) runs alone at 4, and at 1 with the native twin under the validation layer, which finds a copy past the image, and so
# does ram-target (#3286: a framebuffer in main RAM, held only inside a GE run). points (#3239: points drawn on the GPU,
# no readback, equal to ge.c) runs alone at 2 and 4, with the native twin at 4, and on each
# destination-read path at 1 and 4. The 32-bit host depth buffer (#2051) runs
# host-depth with the key off and then on (`--depth 32`) at scales 1 and 4, the key-off run
# writing the depth readback's hash that the key-on run must match (`--depth-ref`), then the
# whole suite with the key on, and host-depth once more with the native twin. live-scale (#3391)
# changes the render scale while one run draws, against live-scale-ref's fixed runs at 1x to 4x and 8x: an
# Authentic run's references for a plain Enhanced run on each destination-read path, supersampling's
# (4x at 1x and 2x, lowered to 2x from 3x up; from starts at 1x and at 2x, which has no vertices of the
# twin's own until it changes to 1x) and the full-colour twin's with depth=32; two of them
# under the validation layer, which finds what a change leaks, and one with a supersampling budget
# that 4x does not fit, where the change must be refused. live-scale-owed changes it between the steps of
# depth-partial-users, depth-partial-order and overlap-order, under the layer and with the native twin and
# depth=32: what guest VRAM is still owed must survive. soft-shadow (Ace's
# shadow=soft) runs alone at scales 1 and 4, three times at each: without the key (`--soft-shadow
# off`, which writes its stock and part-off frames' hashes to a reference file), with two synthetic
# discs declared, CLUT4 and 4444 (`on`: soft edges, stock interiors, an undeclared disc as with the
# part off, guest VRAM untouched, a freed copy made again without a second hash, the copy's size
# change when the guest rewrites a texture, a replacement pack before a soft copy, a texture dump
# writing the stock texture beside a soft copy and a pack) and with the key
# but nothing declared (`undeclared`: the part unavailable); both later runs draw the off run's
# frames. It runs again with xBRZ on (`--tex-scale`) at every factor the scaler takes, off and on
# at scale 1 (undeclared too at 2) and at factor 4 at scale 4: a declared disc stays the soft frame
# xBRZ-off draws. Three more runs set SR_ACE_SHADOW_CANDIDATES (`--shadow-candidates`): exactly 1
# with the part on lists each distinct content hashed once; `yes`, or the part off, lists nothing.
# Each is selected by arguments: a
# VAR=value prefix needs a POSIX shell, and cmd.exe does not take one. The host twin (#2050) runs
# after them: twin-off runs of twin-scene write reference files that the twin-on runs at the
# same scale check (guest VRAM always, the shown images for the native twin), `--twin native`
# runs the whole suite with every twin checked against its image after each case, twin-gate
# checks the switch's values and its Ace gate (`--authentic`), twin-alloc-fail injects a
# failed twin allocation, twin-drain-fail one whose drain fails too (nothing may be freed),
# twin-soft runs the software renderer's twin (ge.c) on twin-scene's list against the twin-off
# software run and the Vulkan twin, twin-key turns the twin on through the launch line's `twin=on`
# (`--twin-key on`) in both renderers and checks the Ace report, with the variable unset and set
# (`--twin-key off --twin 1` has the variable alone turn it on, and the report must say it runs),
# and gpu-timestamps runs once more with the twin shown. Supersampling
# (#2073) follows: ssaa-edge runs without it to write a reference at scales 1 and 2 and at 2x and
# 4x against it (guest VRAM identical, edges filtered only when on), twin-scene and the whole
# suite run with it at 2x and 4x, ssaa-sprite checks that textured one-texel-per-pixel sprites are
# shown as the authentic image (at render scale 1, where the twin draws from its own vertices, and
# at 2), twin-alloc-fail with it on checks that the Ace report gives it as off once the twin is,
# ssaa-limit checks the size check with forced limits, host-depth runs with depth=32 and
# ssaa=4 against the key-off depth reference (a 4-byte depth twin, guest depth unchanged), and
# twin-key with ssaa=2 checks that supersampling's own twin is not reported as full colour. The dst-read
# cells (#2109) run alone at scales 1 and 4 on each destination-read path (`--dst-read snapshot`,
# `--dst-read interlock`; a device that refuses the interlock prints a SKIP line), and so does
# stencil-once (write-once stencil batches: at scales 1 and 4 on the snapshot path, where they are
# drawn last to first, and at scale 1 on the interlock path), and so does stencil-order (#3244:
# stencil states that read their own writes, split on the snapshot path and one batch in interlock
# order on the interlock path, at scales 1 and 4 on each, and with depth=32 on the interlock path,
# where the shader-depth list keeps the snapshot path and splits), and so does stencil-parity (#3282:
# every stencil state against ge.c, with the depth-tested states drawn as stencil passes over one
# snapshot, on the snapshot path at scales 1 and 4, on the interlock path, which those passes refuse,
# and with depth=32), and so does write-mask (#3294: masks that keep some bits of a channel, on each
# path at scales 1 and 4, with depth=32 and with the native twin). tnl-parity runs alone on each path,
# because which GPU T&L primitives the backend takes depends on it (#3297), and stencil-own-texture (#3282:
# alpha-tested stencil draws of more than one batch that texture from a part of their framebuffer outside the
# scissor) on the snapshot path and at scale 4 with the native twin. The dst-read cells run once more on
# the interlock path with depth=32 (`--depth 32`): the depth-writing kill cells must keep the
# snapshot path there, since the shader's depth copy is 16-bit. The dst-read cells then run with the
# host twin on, native and full colour, on both paths at scales 1 and 4 (the twin's pass takes the
# path the op took), stencil-once with the native twin on the interlock path, and stencil-order
# with it on the interlock path at scales 1 and 4 and on the snapshot path at 4.
# smooth-lines (the Ace part lines=smooth) runs alone on an Ace line with the key at scales 1, 2 and 4, on both
# destination-read paths and with the native twin, and at scale 4 without the key; the lines case runs once
# with the key at scale 1, where every line must still be ge.c's.
# contact (contact shadows, contact=on) runs on an Enhanced line with the key at scales 1 (which changes to 2, 3, 4, 5
# and 8 while it runs), 2 and 4, on the snapshot path, with depth=32, the host twin and supersampling, under the
# validation layer, and then without the key and as an Authentic run, where nothing of it may run.
# gpu-coherence-twin-mutants (below) proves the twin cells kill the twin's mutants. The pipeline
# gpu-coherence-twin-mutants (below) proves the twin cells kill the twin's mutants. The whole suite
# runs twice more with the discard-free pipelines on (`--kill-variants 1`, #2578) and the list of pipelines made
# ahead (`--prewarm 1`): the first run writes the list, the second starts its worker from it. kill-variants,
# which draws each PSP test on both sides of its border, on the snapshot path, where the stencil cells
# take those pipelines too, runs alone there. pipeline-prewarm-cold, -warm and -reject run in that order over one
# data root, and pipeline-prewarm-exit ends its process by exit() while the worker makes a pipeline.
# Over the same list kill-variants runs on the other destination-read path, where the interlock's keys must be left
# out, and device-lost, live-scale and live-scale-lost run with the worker at work.
# Every leg over a pipeline cache or a list, but for pipeline-clear-prewarm-cold and -warm and special-cache, draws with a pipeline for each
# PSP state (`--dynamic-state 0`), as a device
# without the extensions of #4076 does; the others take the shared pipelines on the drivers that have them on, and
# pipe-shared compares the two ways, once more with them asked for. It and kill-variants run above 1x as well, where the measure is
# the device's own picture with a pipeline for each state, or with the switch off, because ge.c draws at 1x.
# Without `--special` every leg draws with the general pipelines. With `--special 2` each state gets a pipeline of psp.frag made for it
# (src/rt/gpu_sdl3vk/README.md, Special pipelines): one whole suite runs so, and the cases whose pictures hang on what such a
# pipeline leaves out, above 1x, with depth=32, with the host twin and with the discard-free pipelines.
# special-mixed holds the keys of batches that mix kinds of primitives and plants a fault for most of what a key holds, on both
# destination-read paths. special-worker and special-exit hold the worker that makes these pipelines beside a game, and device-lost
# runs with it at work. special-first draws a new state on a device that keeps the blending in its pipelines (`--dynamic-state 0`, and
# `depth` for one that sets culling and depth alone): the game waits for the state's own pipeline, and for a general one only while the worker
# is at it. general-dear and general-dear-warm, two starts over one folder, hold how the renderer finds out on which drivers that is the
# better way, and that the second start takes the general pipelines out of the cache.
# startup-check holds the start-up check's pictures to ge.c's and to the
# device's on both destination-read paths, and `--startup-check fail` its way back to the software
# renderer. The pipeline
# cache (#2149) runs last, as three processes over one empty data root: a cold run saves the
# cache, a warm run must start from it and draw the same frames, and a reject run re-opens it
# over damaged, foreign and other-driver files and with the switch off or refused. target-image-fail
# (#3783) then runs once more under the validation layer (`--validation`): the case finds a Vulkan
# object left in a slot, but only the layer's count of objects left at device destroy finds an
# image a failed allocation did not free. Five cells then
# run alone, each in its own process: tex-evict-bound fills the texture cache and bounds how many
# textures one lookup destroys, tex-evict-draw draws with textures that are then evicted (under the
# validation layer, which also finds any left at device destroy), tex-evict-submit-fail fails the
# submit an eviction waits for (the same), tex-evict-fail injects a failed eviction wait, and submit-fail injects a failed queue submit, after which the backend records
# nothing more. device-lost (#5857) then loses the graphics device at every place of the GE that can
# see it, and restarts it, under the validation layer, with and without the native twin and on each
# destination-read path: the second frame after a restart must equal a run without a loss.
# live-scale-lost (#3391) does so with a render scale picked while the game runs, which a restart must keep, with
# supersampling too, live-scale-heavy with a picked scale that loses the device each time, live-scale-slow and
# live-scale-last with a driver that comes back only in the ninth and in the tenth try, live-scale-lower with a
# picked scale below the launch's, and live-scale-same with the launch's own scale picked. Last, init-fail runs gegpu_init with depth=32 and a failure injected after every
# part is set up: the Ace report must find no part confirmed by the failed init.
# Selected legs run under the Khronos validation layer with synchronization validation on
# (`--validation`, #3479), where an error the layer reports fails the leg: tile-chain-evict-depths and
# target-evict-source with the native twin (#3752: a target's slot is reused after its write-back),
# fb-retire-full with and without it (#3752: a target's framebuffers are replaced while the open
# recording and those on the GPU still use them, until their list is full), rtt-vram-view (a target
# read back while draws that bind its image are queued), rtt-below-rows (#3311: a texture put together from
# two targets' images, or read back for the rows below one; also at scales 2 and 4, where the rows keep the
# picture's own detail), and the dst-read and logic-op cells on
# the snapshot path with the native twin (the selftest reads the twin's depth there), sampling a
# finished target in rtt-depth-alias (scales 1 and 4) and snapshot rtt-palette (the colour pass's
# final layout transition), the 4x snapshot points leg, whose destination snapshot copies the
# layer tracks (#3552), and submit-batch at scale 1 and with the native twin at 4x (#3559): the
# case that batches snapshot copies and counts their barriers, where the layer also judges the
# passes that sample a finished target and the twin's depth readback.
# Those legs also turn on the layer's shader-access heuristic, without which
# newer layers do not check a draw's reads through its descriptors (the sampled targets here);
# layer 1.3.275 (Ubuntu 24.04's, which hosted CI installs) checks them by default. A machine
# without the layer prints a SKIP line for each. The whole target runs under the layer, and fails
# the same way, when SR_VULKAN_VALIDATION=1 is set for it (docs/DEBUGGING.md).
# The dst-read cells also run under the layer on the interlock path, plain and with the native twin
# (#6076). There the Vulkan SDK's layer reports WRITE_AFTER_WRITE between two draws of one render
# pass on the target's storage image, which the fragment shader interlock orders and the layer does
# not model. The selftest knows that one message and counts it apart; any other fails the leg.
GPU_COHERENCE_BIN := $(BUILD_DIR)/gpu_coherence_selftest.exe
# One leg of gpu-coherence-selftest: the binary's output as it printed it, and every SKIP line it printed (a device
# that refuses the interlock, supersampling or the twin returns exit 0 with that line) added to GPU_COHERENCE_SKIPS
# under the leg's arguments, which the recipe's last line names: the exit status alone cannot tell a SKIP from a PASS.
GPU_COHERENCE_SKIPS := $(BUILD_DIR)/gpu_coherence_skips.txt
# GPU_COHERENCE_RUN prints the leg's command itself, as make would.
GPU_COHERENCE_LEG = nk_leg() { echo "$(GPU_COHERENCE_BIN) $$*"; leg_rc=0; \
	"$(GPU_COHERENCE_BIN)" "$$@" > "$(GPU_COHERENCE_SKIPS).leg" 2>&1 || leg_rc=$$?; \
	cat "$(GPU_COHERENCE_SKIPS).leg"; grep -a "gpu coherence selftest: SKIP" "$(GPU_COHERENCE_SKIPS).leg" | \
	sed "s|^|  [$$*] |" >> "$(GPU_COHERENCE_SKIPS)"; return $$leg_rc; }; nk_leg
GPU_COHERENCE_RUN = @$(GPU_COHERENCE_LEG)

# GPU_COHERENCE_BIN's compile flags, its link flags, and its inputs in link order; the mutant families
# below build from the same three, so their binaries cannot drift from it.
# The twin-refusal software-allocation leg refuses the software renderer's twin allocation by
# wrapping calloc, as GE_PATCH_TESS_WRAP_MALLOC wraps malloc (Makefile); Apple's ld64 has no
# --wrap, so there that leg prints a named SKIP.
ifeq ($(NK_TARGET_OS)-$(HOST_KIND),posix-Darwin)
GPU_COHERENCE_WRAP_CALLOC_CFLAGS :=
GPU_COHERENCE_WRAP_CALLOC_LDFLAGS :=
else
GPU_COHERENCE_WRAP_CALLOC_CFLAGS := -DNK_TEST_WRAP_CALLOC
GPU_COHERENCE_WRAP_CALLOC_LDFLAGS := -Wl,--wrap=calloc
endif
GPU_COHERENCE_CFLAGS = $(CFLAGS) -DSR_GPU_COHERENCE_SELFTEST -ffunction-sections -fdata-sections \
	-DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(GPU_COHERENCE_WRAP_CALLOC_CFLAGS)
GPU_COHERENCE_LDFLAGS = $(LDFLAGS) $(LD_GC_SECTIONS) $(GPU_COHERENCE_WRAP_CALLOC_LDFLAGS)
GPU_COHERENCE_LINK_INPUTS = tests/native/gpu_coherence_selftest.c src/rt/ge_capture.c src/rt/ge_raster_ref.c \
	$(RT_GE_O) src/rt/flight_recorder.c src/rt/perf.c $(SDL3VK_SRCS) $(GEGPU_SRCS)

$(GPU_COHERENCE_BIN): shader-verify $(RT_GE_O)
	$(CC) $(GPU_COHERENCE_CFLAGS) $(GPU_COHERENCE_LDFLAGS) -o $(GPU_COHERENCE_BIN) $(GPU_COHERENCE_LINK_INPUTS) $(LIBS)

# The mutant families that build one binary per mutant (gpu-coherence-selftest-snapbar-mutants,
# gpu-dst-read-mutants, gpu-stencil-once-mutants, gpu-logic-op-mutants, gpu-line-mutants) link what
# GPU_COHERENCE_BIN links, in its order, and each switches on a macro only GPU_COHERENCE_MUTANT_TU
# reads. So a family compiles the other sources once and each mutant compiles that one file with its
# macro: the other sources were about half of every mutant's build, again for each of 44 mutants.
# nk_mutant_objects MACRO DIR stops by name unless GPU_COHERENCE_MUTANT_TU is the only C source,
# header or .inc file under src/, tests/native/ and third_party/ that names MACRO (so a .inc file
# only GPU_COHERENCE_MUTANT_TU includes is refused too: the guard reads files, not includes), then
# compiles each other source into DIR,
# replacing the object an earlier run left; DIR's name says mutant, so the C coverage collection
# skips its notes files as it skips a mutant's own. nk_mutant_link BIN DIR MACRO=VALUE compiles
# GPU_COHERENCE_MUTANT_TU with the macro into BIN.o and links BIN from the objects it names.
GPU_COHERENCE_MUTANT_TU := src/rt/gpu_sdl3vk/ge_gpu.c
GPU_COHERENCE_MUTANT_FNS = nk_mutant_object() { printf '%s/%s.o' "$$1" "$$(printf '%s' "$$2" | tr / _)"; }; \
	nk_mutant_objects() { \
		nk_readers=$$(grep -rlw --include='*.[ch]' --include='*.inc' -e "$$1" src tests/native third_party); \
		if [ "$$nk_readers" != "$(GPU_COHERENCE_MUTANT_TU)" ]; then \
			echo "$$1 is named in" $${nk_readers:-no source} "and not in $(GPU_COHERENCE_MUTANT_TU) alone: its mutants must compile every source with it" >&2; \
			return 1; \
		fi; \
		"$(PYTHON)" -c "import sys; from pathlib import Path; Path(sys.argv[1]).mkdir(parents=True, exist_ok=True)" "$$2" \
			|| return 1; \
		for nk_input in $(GPU_COHERENCE_LINK_INPUTS); do \
			case "$$nk_input" in *.o|$(GPU_COHERENCE_MUTANT_TU)) continue;; esac; \
			$(CC) $(GPU_COHERENCE_CFLAGS) -c "$$nk_input" -o "$$(nk_mutant_object "$$2" "$$nk_input")" || return 1; \
		done; }; \
	nk_mutant_link() { \
		$(CC) $(GPU_COHERENCE_CFLAGS) -D"$$3" -c $(GPU_COHERENCE_MUTANT_TU) -o "$$1.o" || return 1; \
		nk_linked=; \
		for nk_input in $(GPU_COHERENCE_LINK_INPUTS); do \
			case "$$nk_input" in \
				*.o) nk_linked="$$nk_linked $$nk_input";; \
				$(GPU_COHERENCE_MUTANT_TU)) nk_linked="$$nk_linked $$1.o";; \
				*) nk_linked="$$nk_linked $$(nk_mutant_object "$$2" "$$nk_input")";; \
			esac; \
		done; \
		$(CC) $(CFLAGS) $(GPU_COHERENCE_LDFLAGS) -o "$$1" $$nk_linked $(LIBS); }

gpu-coherence-selftest: $(GPU_COHERENCE_BIN)
	$(NK_REQUIRE_POSIX_SHELL)
	@: > "$(GPU_COHERENCE_SKIPS)"
	$(GPU_COHERENCE_RUN)
	$(GPU_COHERENCE_RUN) --case fallback-counts
	$(GPU_COHERENCE_RUN) --case fallback-counts --twin-key off
	$(GPU_COHERENCE_RUN) --case fallback-counts --smooth-lines off
	$(GPU_COHERENCE_RUN) --case fallback-counts-timing
	@export SR_GPU_STATS=1; $(GPU_COHERENCE_LEG) --case shutdown-diagnostics
	@export SR_GPU_STATS=0 SR_GPU_LOG=1; $(GPU_COHERENCE_LEG) --case shutdown-diagnostics
	$(GPU_COHERENCE_RUN) --case image-failure-restart
	@d=$$(mktemp -d "$(BUILD_DIR)/ngef-ram.XXXXXX") || exit $$?; \
	unset SR_GE_CAPTURE_EXIT SR_GE_CAPTURE_MIN_PRIMS SR_GPU_TEX_SHADOW_DISABLE; \
	for cell in ngef-cold ngef-warm ngef-resident ngef-no-capture ngef-clut8 ngef-clut8-masked \
		  ngef-palette ngef-mip ngef-conflict ngef-scratch-cold ngef-scratch-warm \
		  ngef-scratch-dxt1 ngef-scratch-ram ngef-scratch-vram ngef-vram-eager ngef-no-shadow; do \
		export SR_GE_CAPTURE_PATH="$$d/$$cell.ngef"; \
		if [ "$$cell" = ngef-no-capture ]; then unset SR_GE_CAPTURE_FRAME; \
		else export SR_GE_CAPTURE_FRAME=2; fi; \
		if [ "$$cell" = ngef-no-shadow ]; then export SR_GPU_TEX_SHADOW_DISABLE=1; fi; \
		$(GPU_COHERENCE_LEG) --authentic --scale 1 --case "$$cell" || exit $$?; \
	done
	@for scale in 2 3 4; do for cell in psp-raster psp-dxt; do \
		$(GPU_COHERENCE_LEG) --scale "$$scale" --case "$$cell" || exit $$?; \
	done; done
	$(GPU_COHERENCE_RUN) --scale 2 --case exact-modes
	$(GPU_COHERENCE_RUN) --scale 4 --case exact-modes
	$(GPU_COHERENCE_RUN) --scale 2 --case primitives
	$(GPU_COHERENCE_RUN) --scale 4 --case primitives
	$(GPU_COHERENCE_RUN) --scale 8 --case primitives
	$(GPU_COHERENCE_RUN) --scale 2 --case colour-modes
	$(GPU_COHERENCE_RUN) --scale 4 --case colour-modes
	$(GPU_COHERENCE_RUN) --scale 2 --case scaled-upload
	$(GPU_COHERENCE_RUN) --scale 4 --case scaled-upload
	$(GPU_COHERENCE_RUN) --scale 4 --case wide-stride
	$(GPU_COHERENCE_RUN) --scale 4 --case ram-target
	$(GPU_COHERENCE_RUN) --validation --dst-read snapshot --twin native --case ram-target
	$(GPU_COHERENCE_RUN) --validation --dst-read snapshot --twin native --case wide-stride
	$(GPU_COHERENCE_RUN) --scale 2 --case target-rekey
	$(GPU_COHERENCE_RUN) --scale 4 --case target-rekey
	$(GPU_COHERENCE_RUN) --twin native --scale 2 --case target-rekey
	$(GPU_COHERENCE_RUN) --scale 2 --case write-back-order
	$(GPU_COHERENCE_RUN) --scale 4 --case write-back-order
	$(GPU_COHERENCE_RUN) --scale 2 --case stacked-pictures
	$(GPU_COHERENCE_RUN) --scale 4 --case stacked-pictures
	$(GPU_COHERENCE_RUN) --scale 2 --case detail-kept
	$(GPU_COHERENCE_RUN) --scale 4 --case detail-kept
	$(GPU_COHERENCE_RUN) --validation --twin native --scale 2 --case tile-chain-evict-depths
	$(GPU_COHERENCE_RUN) --validation --twin native --scale 2 --case target-evict-source
	$(GPU_COHERENCE_RUN) --validation --case fb-retire-full
	$(GPU_COHERENCE_RUN) --validation --twin native --case fb-retire-full
	$(GPU_COHERENCE_RUN) --scale 2 --case mip-lod
	$(GPU_COHERENCE_RUN) --scale 4 --case mip-lod
	$(GPU_COHERENCE_RUN) --scale 1 --case mip-scale --twin-key off --tex-scale 2
	$(GPU_COHERENCE_RUN) --scale 4 --case mip-scale --twin-key off --tex-scale 2
	$(GPU_COHERENCE_RUN) --scale 2 --case mip-span
	$(GPU_COHERENCE_RUN) --scale 4 --case mip-span
	$(GPU_COHERENCE_RUN) --scale 2 --case mip-sheet
	$(GPU_COHERENCE_RUN) --scale 4 --case mip-sheet
	$(GPU_COHERENCE_RUN) --scale 4 --case mip-clut
	$(GPU_COHERENCE_RUN) --scale 2 --case readback-rows
	$(GPU_COHERENCE_RUN) --scale 4 --case readback-rows
	$(GPU_COHERENCE_RUN) --scale 4 --case readback-rows --readback-full 1
	$(GPU_COHERENCE_RUN) --scale 2 --case depth-small-access
	$(GPU_COHERENCE_RUN) --scale 4 --case depth-small-access --readback-full 1
	$(GPU_COHERENCE_RUN) --scale 4 --twin native --case depth-small-access
	$(GPU_COHERENCE_RUN) --scale 4 --case depth-partial-users
	$(GPU_COHERENCE_RUN) --scale 4 --case depth-partial-order
	$(GPU_COHERENCE_RUN) --scale 2 --case undrawn-rows
	$(GPU_COHERENCE_RUN) --scale 4 --case undrawn-rows
	$(GPU_COHERENCE_RUN) --scale 4 --case undrawn-rows --readback-full 1
	$(GPU_COHERENCE_RUN) --scale 2 --case wide-fill
	$(GPU_COHERENCE_RUN) --scale 4 --case wide-fill
	$(GPU_COHERENCE_RUN) --gpu-timestamps unset --case gpu-timestamps-off
	$(GPU_COHERENCE_RUN) --gpu-timestamps 0 --case gpu-timestamps-off
	@rc=0; $(GPU_COHERENCE_LEG) --gpu-timestamps 1 --case gpu-timestamps || rc=$$?; \
	if [ $$rc -eq 77 ]; then echo "SKIP gpu-coherence-selftest gpu-timestamps (exit 77; the reason is printed above)"; \
	elif [ $$rc -ne 0 ]; then echo "FAIL gpu-coherence-selftest gpu-timestamps (exit $$rc)"; exit $$rc; fi
	$(GPU_COHERENCE_RUN) --scale 2 --case sprite-scaled
	$(GPU_COHERENCE_RUN) --scale 3 --case sprite-scaled
	$(GPU_COHERENCE_RUN) --scale 4 --case sprite-scaled
	$(GPU_COHERENCE_RUN) --scale 8 --case sprite-scaled
	$(GPU_COHERENCE_RUN) --scale 2 --case uv-edge-clamp
	$(GPU_COHERENCE_RUN) --scale 3 --case uv-edge-clamp
	$(GPU_COHERENCE_RUN) --scale 4 --case uv-edge-clamp
	$(GPU_COHERENCE_RUN) --scale 2 --case rtt-scale
	$(GPU_COHERENCE_RUN) --scale 3 --case rtt-scale
	$(GPU_COHERENCE_RUN) --scale 4 --case rtt-scale
	$(GPU_COHERENCE_RUN) --scale 8 --case rtt-scale
	$(GPU_COHERENCE_RUN) --scale 8 --depth 32 --case rtt-scale
	$(GPU_COHERENCE_RUN) --scale 2 --case rtt-scale-offset
	$(GPU_COHERENCE_RUN) --scale 3 --case rtt-scale-offset
	$(GPU_COHERENCE_RUN) --scale 4 --case rtt-scale-offset
	$(GPU_COHERENCE_RUN) --scale 8 --case rtt-scale-offset
	$(GPU_COHERENCE_RUN) --scale 8 --depth 32 --case rtt-scale-offset
	$(GPU_COHERENCE_RUN) --scale 2 --case tile-texture-read-box
	$(GPU_COHERENCE_RUN) --scale 4 --case tile-texture-read-box
	$(GPU_COHERENCE_RUN) --scale 8 --case tile-texture-read-box
	$(GPU_COHERENCE_RUN) --scale 2 --case rtt-edge
	$(GPU_COHERENCE_RUN) --scale 4 --case rtt-edge
	$(GPU_COHERENCE_RUN) --scale 2 --case rtt-palette
	$(GPU_COHERENCE_RUN) --scale 4 --case rtt-palette
	$(GPU_COHERENCE_RUN) --twin native --case rtt-palette
	$(GPU_COHERENCE_RUN) --dst-read snapshot --case rtt-palette
	$(GPU_COHERENCE_RUN) --scale 4 --case rtt-depth-alias
	$(GPU_COHERENCE_RUN) --scale 4 --case overlap-order
	$(GPU_COHERENCE_RUN) --twin native --scale 2 --case overlap-order
	$(GPU_COHERENCE_RUN) --scale 2 --case rtt-1x-reads
	$(GPU_COHERENCE_RUN) --scale 4 --case rtt-1x-reads
	$(GPU_COHERENCE_RUN) --scale 2 --case rtt-own-format
	$(GPU_COHERENCE_RUN) --scale 4 --case rtt-own-format
	$(GPU_COHERENCE_RUN) --scale 2 --case rtt-vram-view
	$(GPU_COHERENCE_RUN) --scale 4 --case rtt-vram-view
	$(GPU_COHERENCE_RUN) --validation --case rtt-vram-view
	$(GPU_COHERENCE_RUN) --validation --case fb-address-switch
	$(GPU_COHERENCE_RUN) --validation --case rtt-below-rows
	$(GPU_COHERENCE_RUN) --scale 2 --case rtt-below-rows
	$(GPU_COHERENCE_RUN) --scale 4 --case rtt-below-rows
	$(GPU_COHERENCE_RUN) --scale 2 --case rtt-rows-random
	$(GPU_COHERENCE_RUN) --validation --case rtt-depth-alias
	$(GPU_COHERENCE_RUN) --validation --scale 4 --case rtt-depth-alias
	$(GPU_COHERENCE_RUN) --validation --dst-read snapshot --case rtt-palette
	$(GPU_COHERENCE_RUN) --scale 2 --case points
	$(GPU_COHERENCE_RUN) --scale 4 --case points
	$(GPU_COHERENCE_RUN) --twin native --scale 4 --case points
	$(GPU_COHERENCE_RUN) --dst-read snapshot --case points
	$(GPU_COHERENCE_RUN) --dst-read snapshot --scale 4 --case points
	$(GPU_COHERENCE_RUN) --validation --dst-read snapshot --scale 4 --case points
	$(GPU_COHERENCE_RUN) --validation --scale 4 --twin native --case depth-small-access
	$(GPU_COHERENCE_RUN) --validation --case submit-batch
	$(GPU_COHERENCE_RUN) --validation --twin native --scale 4 --case submit-batch
	$(GPU_COHERENCE_RUN) --dst-read interlock --case points
	$(GPU_COHERENCE_RUN) --dst-read interlock --scale 4 --case points
	$(GPU_COHERENCE_RUN) --scale 4 --case lines
	$(GPU_COHERENCE_RUN) --dst-read snapshot --case lines
	$(GPU_COHERENCE_RUN) --dst-read interlock --case lines
	$(GPU_COHERENCE_RUN) --smooth-lines on --case lines
	$(GPU_COHERENCE_RUN) --smooth-lines on --case smooth-lines
	$(GPU_COHERENCE_RUN) --smooth-lines on --scale 2 --case smooth-lines
	$(GPU_COHERENCE_RUN) --smooth-lines on --scale 4 --dst-read snapshot --case smooth-lines
	$(GPU_COHERENCE_RUN) --smooth-lines on --scale 4 --dst-read interlock --case smooth-lines
	$(GPU_COHERENCE_RUN) --smooth-lines on --twin native --scale 2 --case smooth-lines
	$(GPU_COHERENCE_RUN) --smooth-lines off --scale 4 --case smooth-lines
	$(GPU_COHERENCE_RUN) --contact on --case contact
	$(GPU_COHERENCE_RUN) --contact on --scale 2 --case contact
	$(GPU_COHERENCE_RUN) --contact on --scale 2 --dst-read snapshot --case contact
	$(GPU_COHERENCE_RUN) --contact on --scale 2 --depth 32 --case contact
	$(GPU_COHERENCE_RUN) --contact on --scale 2 --twin-key on --case contact
	$(GPU_COHERENCE_RUN) --contact on --scale 2 --ssaa 2 --case contact
	$(GPU_COHERENCE_RUN) --contact on --scale 4 --case contact
	$(GPU_COHERENCE_RUN) --contact on --scale 2 --validation --case contact
	$(GPU_COHERENCE_RUN) --contact on --scale 2 --twin-key on --validation --case contact
	$(GPU_COHERENCE_RUN) --contact off --case contact
	$(GPU_COHERENCE_RUN) --contact off --scale 2 --case contact
	$(GPU_COHERENCE_RUN) --contact on --authentic --case contact
	$(GPU_COHERENCE_RUN) --case host-depth --depth-ref $(BUILD_DIR)/depth_ref_s1.txt
	$(GPU_COHERENCE_RUN) --depth 32 --case host-depth --depth-ref $(BUILD_DIR)/depth_ref_s1.txt
	$(GPU_COHERENCE_RUN) --scale 4 --case host-depth --depth-ref $(BUILD_DIR)/depth_ref_s4.txt
	$(GPU_COHERENCE_RUN) --depth 32 --scale 4 --case host-depth --depth-ref $(BUILD_DIR)/depth_ref_s4.txt
	$(GPU_COHERENCE_RUN) --depth 32
	$(GPU_COHERENCE_RUN) --twin native --depth 32 --case host-depth
	$(GPU_COHERENCE_RUN) --scale 1 --live-scale-ref $(BUILD_DIR)/live_scale_ref --case live-scale-ref
	$(GPU_COHERENCE_RUN) --scale 2 --live-scale-ref $(BUILD_DIR)/live_scale_ref --case live-scale-ref
	$(GPU_COHERENCE_RUN) --scale 3 --live-scale-ref $(BUILD_DIR)/live_scale_ref --case live-scale-ref
	$(GPU_COHERENCE_RUN) --scale 4 --live-scale-ref $(BUILD_DIR)/live_scale_ref --case live-scale-ref
	$(GPU_COHERENCE_RUN) --scale 8 --live-scale-ref $(BUILD_DIR)/live_scale_ref --case live-scale-ref
	$(GPU_COHERENCE_RUN) --validation --live-scale-ref $(BUILD_DIR)/live_scale_ref --case live-scale
	$(GPU_COHERENCE_RUN) --scale 3 --dst-read snapshot --live-scale-ref $(BUILD_DIR)/live_scale_ref --case live-scale
	$(GPU_COHERENCE_RUN) --validation --case live-scale-owed
	$(GPU_COHERENCE_RUN) --twin native --depth 32 --case live-scale-owed
	$(GPU_COHERENCE_RUN) --scale 1 --ssaa 4 --live-scale-ref $(BUILD_DIR)/live_scale_ref_ssaa --case live-scale-ref
	$(GPU_COHERENCE_RUN) --scale 2 --ssaa 4 --live-scale-ref $(BUILD_DIR)/live_scale_ref_ssaa --case live-scale-ref
	$(GPU_COHERENCE_RUN) --scale 3 --ssaa 2 --live-scale-ref $(BUILD_DIR)/live_scale_ref_ssaa --case live-scale-ref
	$(GPU_COHERENCE_RUN) --scale 4 --ssaa 2 --live-scale-ref $(BUILD_DIR)/live_scale_ref_ssaa --case live-scale-ref
	$(GPU_COHERENCE_RUN) --scale 8 --ssaa 2 --live-scale-ref $(BUILD_DIR)/live_scale_ref_ssaa --case live-scale-ref
	$(GPU_COHERENCE_RUN) --validation --ssaa 4 --live-scale-ref $(BUILD_DIR)/live_scale_ref_ssaa --case live-scale
	$(GPU_COHERENCE_RUN) --scale 2 --ssaa 4 --live-scale-ref $(BUILD_DIR)/live_scale_ref_ssaa --case live-scale
	$(GPU_COHERENCE_RUN) --ssaa 4 --ssaa-budget-mb 48 --case live-scale
	$(GPU_COHERENCE_RUN) --scale 1 --depth 32 --twin 1 --live-scale-ref $(BUILD_DIR)/live_scale_ref_d32 --case live-scale-ref
	$(GPU_COHERENCE_RUN) --scale 2 --depth 32 --twin 1 --live-scale-ref $(BUILD_DIR)/live_scale_ref_d32 --case live-scale-ref
	$(GPU_COHERENCE_RUN) --scale 3 --depth 32 --twin 1 --live-scale-ref $(BUILD_DIR)/live_scale_ref_d32 --case live-scale-ref
	$(GPU_COHERENCE_RUN) --scale 4 --depth 32 --twin 1 --live-scale-ref $(BUILD_DIR)/live_scale_ref_d32 --case live-scale-ref
	$(GPU_COHERENCE_RUN) --scale 8 --depth 32 --twin 1 --live-scale-ref $(BUILD_DIR)/live_scale_ref_d32 --case live-scale-ref
	$(GPU_COHERENCE_RUN) --depth 32 --twin 1 --live-scale-ref $(BUILD_DIR)/live_scale_ref_d32 --case live-scale
	$(GPU_COHERENCE_RUN) --scale 1 --soft-shadow off --soft-ref $(BUILD_DIR)/soft_shadow_ref_s1.txt --case soft-shadow
	$(GPU_COHERENCE_RUN) --scale 1 --soft-shadow on --soft-ref $(BUILD_DIR)/soft_shadow_ref_s1.txt --case soft-shadow
	$(GPU_COHERENCE_RUN) --scale 1 --soft-shadow undeclared --soft-ref $(BUILD_DIR)/soft_shadow_ref_s1.txt --case soft-shadow
	$(GPU_COHERENCE_RUN) --scale 4 --soft-shadow off --soft-ref $(BUILD_DIR)/soft_shadow_ref.txt --case soft-shadow
	$(GPU_COHERENCE_RUN) --scale 4 --soft-shadow on --soft-ref $(BUILD_DIR)/soft_shadow_ref.txt --case soft-shadow
	$(GPU_COHERENCE_RUN) --scale 4 --soft-shadow undeclared --soft-ref $(BUILD_DIR)/soft_shadow_ref.txt --case soft-shadow
	$(GPU_COHERENCE_RUN) --scale 1 --tex-scale 2 --soft-shadow off --soft-ref $(BUILD_DIR)/soft_shadow_ref_s1_x2.txt --case soft-shadow
	$(GPU_COHERENCE_RUN) --scale 1 --tex-scale 2 --soft-shadow on --soft-ref $(BUILD_DIR)/soft_shadow_ref_s1_x2.txt --case soft-shadow
	$(GPU_COHERENCE_RUN) --scale 1 --tex-scale 2 --soft-shadow undeclared --soft-ref $(BUILD_DIR)/soft_shadow_ref_s1_x2.txt --case soft-shadow
	$(GPU_COHERENCE_RUN) --scale 1 --tex-scale 3 --soft-shadow off --soft-ref $(BUILD_DIR)/soft_shadow_ref_s1_x3.txt --case soft-shadow
	$(GPU_COHERENCE_RUN) --scale 1 --tex-scale 3 --soft-shadow on --soft-ref $(BUILD_DIR)/soft_shadow_ref_s1_x3.txt --case soft-shadow
	$(GPU_COHERENCE_RUN) --scale 1 --tex-scale 4 --soft-shadow off --soft-ref $(BUILD_DIR)/soft_shadow_ref_s1_x4.txt --case soft-shadow
	$(GPU_COHERENCE_RUN) --scale 1 --tex-scale 4 --soft-shadow on --soft-ref $(BUILD_DIR)/soft_shadow_ref_s1_x4.txt --case soft-shadow
	$(GPU_COHERENCE_RUN) --scale 1 --tex-scale 5 --soft-shadow off --soft-ref $(BUILD_DIR)/soft_shadow_ref_s1_x5.txt --case soft-shadow
	$(GPU_COHERENCE_RUN) --scale 1 --tex-scale 5 --soft-shadow on --soft-ref $(BUILD_DIR)/soft_shadow_ref_s1_x5.txt --case soft-shadow
	$(GPU_COHERENCE_RUN) --scale 1 --tex-scale 6 --soft-shadow off --soft-ref $(BUILD_DIR)/soft_shadow_ref_s1_x6.txt --case soft-shadow
	$(GPU_COHERENCE_RUN) --scale 1 --tex-scale 6 --soft-shadow on --soft-ref $(BUILD_DIR)/soft_shadow_ref_s1_x6.txt --case soft-shadow
	$(GPU_COHERENCE_RUN) --scale 4 --tex-scale 4 --soft-shadow off --soft-ref $(BUILD_DIR)/soft_shadow_ref_x4.txt --case soft-shadow
	$(GPU_COHERENCE_RUN) --scale 4 --tex-scale 4 --soft-shadow on --soft-ref $(BUILD_DIR)/soft_shadow_ref_x4.txt --case soft-shadow
	$(GPU_COHERENCE_RUN) --scale 1 --soft-shadow on --shadow-candidates 1 --case soft-shadow
	$(GPU_COHERENCE_RUN) --scale 1 --soft-shadow on --shadow-candidates yes --case soft-shadow
	$(GPU_COHERENCE_RUN) --scale 1 --soft-shadow off --shadow-candidates 1 --case soft-shadow
	$(GPU_COHERENCE_RUN) --case twin-scene --twin-ref $(BUILD_DIR)/twin_ref_s1.txt
	$(GPU_COHERENCE_RUN) --scale 2 --case twin-scene --twin-ref $(BUILD_DIR)/twin_ref_s2.txt
	$(GPU_COHERENCE_RUN) --scale 4 --case twin-scene --twin-ref $(BUILD_DIR)/twin_ref_s4.txt
	$(GPU_COHERENCE_RUN) --twin native
	$(GPU_COHERENCE_RUN) --twin native --scale 2 --case twin-scene --twin-ref $(BUILD_DIR)/twin_ref_s2.txt
	$(GPU_COHERENCE_RUN) --twin native --scale 4 --case twin-scene --twin-ref $(BUILD_DIR)/twin_ref_s4.txt
	$(GPU_COHERENCE_RUN) --twin 1 --case twin-scene --twin-ref $(BUILD_DIR)/twin_ref_s1.txt
	$(GPU_COHERENCE_RUN) --twin 1 --scale 2 --case twin-scene --twin-ref $(BUILD_DIR)/twin_ref_s2.txt
	$(GPU_COHERENCE_RUN) --twin 1 --scale 4 --case twin-scene --twin-ref $(BUILD_DIR)/twin_ref_s4.txt
	$(GPU_COHERENCE_RUN) --twin 1 --case twin-gate
	$(GPU_COHERENCE_RUN) --twin native --case twin-gate
	$(GPU_COHERENCE_RUN) --twin 1 --authentic --case twin-gate
	$(GPU_COHERENCE_RUN) --twin off --case twin-gate
	$(GPU_COHERENCE_RUN) --twin yes --case twin-gate
	$(GPU_COHERENCE_RUN) --twin 1 --scale 4 --case twin-alloc-fail --twin-ref $(BUILD_DIR)/twin_ref_s4.txt
	$(GPU_COHERENCE_RUN) --twin native --scale 2 --case twin-alloc-fail --twin-ref $(BUILD_DIR)/twin_ref_s2.txt
	$(GPU_COHERENCE_RUN) --twin 1 --scale 4 --case twin-drain-fail --twin-ref $(BUILD_DIR)/twin_ref_s4.txt
	$(GPU_COHERENCE_RUN) --twin native --scale 2 --case twin-drain-fail --twin-ref $(BUILD_DIR)/twin_ref_s2.txt
	$(GPU_COHERENCE_RUN) --twin 1 --case twin-soft
	$(GPU_COHERENCE_RUN) --twin native --case twin-soft
	$(GPU_COHERENCE_RUN) --twin-key on --case twin-key
	$(GPU_COHERENCE_RUN) --twin-key on --twin native --case twin-key
	$(GPU_COHERENCE_RUN) --twin-key on --twin 0 --case twin-key
	$(GPU_COHERENCE_RUN) --twin-key on --twin off --case twin-key
	$(GPU_COHERENCE_RUN) --twin-key off --twin 1 --case twin-key
	$(GPU_COHERENCE_RUN) --twin-key off --twin native --case twin-key
	$(GPU_COHERENCE_RUN) --twin-key off --case twin-key
	$(GPU_COHERENCE_RUN) --case ssaa-edge --ssaa-ref $(BUILD_DIR)/ssaa_ref_s1.txt
	$(GPU_COHERENCE_RUN) --ssaa 2 --case ssaa-edge --ssaa-ref $(BUILD_DIR)/ssaa_ref_s1.txt
	$(GPU_COHERENCE_RUN) --ssaa 4 --case ssaa-edge --ssaa-ref $(BUILD_DIR)/ssaa_ref_s1.txt
	$(GPU_COHERENCE_RUN) --scale 2 --case ssaa-edge --ssaa-ref $(BUILD_DIR)/ssaa_ref_s2.txt
	$(GPU_COHERENCE_RUN) --ssaa 2 --scale 2 --case ssaa-edge --ssaa-ref $(BUILD_DIR)/ssaa_ref_s2.txt
	$(GPU_COHERENCE_RUN) --ssaa 4 --scale 2 --case ssaa-edge --ssaa-ref $(BUILD_DIR)/ssaa_ref_s2.txt
	@if [ "$$OS" = "Windows_NT" ] || [ ! -c /dev/full ]; then echo "SKIP gpu-coherence-selftest ssaa-edge /dev/full: no /dev/full for this binary"; \
	else rc=0; $(GPU_COHERENCE_BIN) --case ssaa-edge --ssaa-ref /dev/full > $(BUILD_DIR)/ssaa_ref_full.log 2>&1 || rc=$$?; \
	if [ $$rc -eq 0 ] || ! grep -aq "ssaa-edge\]: FAIL cannot write /dev/full" $(BUILD_DIR)/ssaa_ref_full.log; then \
		cat $(BUILD_DIR)/ssaa_ref_full.log; echo "FAIL gpu-coherence-selftest ssaa-edge: a reference whose write fails at close was reported written (exit $$rc)"; exit 1; fi; \
	echo "PASS gpu-coherence-selftest ssaa-edge: a reference the device cannot hold (/dev/full) fails by name"; fi
	$(GPU_COHERENCE_RUN) --ssaa 2 --case twin-scene --twin-ref $(BUILD_DIR)/twin_ref_s1.txt
	$(GPU_COHERENCE_RUN) --ssaa 4 --twin 1 --scale 2 --case twin-scene --twin-ref $(BUILD_DIR)/twin_ref_s2.txt
	$(GPU_COHERENCE_RUN) --ssaa 2
	$(GPU_COHERENCE_RUN) --ssaa 4
	$(GPU_COHERENCE_RUN) --ssaa 2 --case ssaa-sprite
	$(GPU_COHERENCE_RUN) --ssaa 4 --case ssaa-sprite
	$(GPU_COHERENCE_RUN) --ssaa 4 --scale 2 --case ssaa-sprite
	$(GPU_COHERENCE_RUN) --ssaa 2 --twin native --scale 2 --case twin-alloc-fail --twin-ref $(BUILD_DIR)/twin_ref_s2.txt
	$(GPU_COHERENCE_RUN) --ssaa 4 --ssaa-budget-mb 48 --ssaa-expect 2 --case ssaa-limit
	$(GPU_COHERENCE_RUN) --ssaa 2 --ssaa-budget-mb 8 --ssaa-expect 1 --case ssaa-limit
	$(GPU_COHERENCE_RUN) --ssaa 4 --scale 4 --ssaa-max-dim 4096 --ssaa-expect 2 --case ssaa-limit
	$(GPU_COHERENCE_RUN) --ssaa 4 --scale 8 --ssaa-max-dim 8192 --ssaa-expect 2 --case ssaa-limit
	$(GPU_COHERENCE_RUN) --depth 32 --ssaa 4 --case host-depth --depth-ref $(BUILD_DIR)/depth_ref_s1.txt
	$(GPU_COHERENCE_RUN) --ssaa 2 --twin-key off --case twin-key
	$(GPU_COHERENCE_RUN) --ssaa 2 --twin-key on --case twin-key
	@rc=0; $(GPU_COHERENCE_LEG) --twin 1 --gpu-timestamps 1 --case gpu-timestamps || rc=$$?; \
	if [ $$rc -eq 77 ]; then echo "SKIP gpu-coherence-selftest twin gpu-timestamps (exit 77; the reason is printed above)"; \
	elif [ $$rc -ne 0 ]; then echo "FAIL gpu-coherence-selftest twin gpu-timestamps (exit $$rc)"; exit $$rc; fi
	$(GPU_COHERENCE_RUN) --dst-read snapshot --case dst-read
	$(GPU_COHERENCE_RUN) --dst-read snapshot --scale 4 --case dst-read
	$(GPU_COHERENCE_RUN) --dst-read interlock --case dst-read
	$(GPU_COHERENCE_RUN) --validation --dst-read interlock --case dst-read
	$(GPU_COHERENCE_RUN) --dst-read interlock --scale 4 --case dst-read
	$(GPU_COHERENCE_RUN) --depth 32 --dst-read interlock --case dst-read
	$(GPU_COHERENCE_RUN) --dst-read snapshot --case stencil-once
	$(GPU_COHERENCE_RUN) --dst-read snapshot --scale 4 --case stencil-once
	$(GPU_COHERENCE_RUN) --dst-read interlock --case stencil-once
	$(GPU_COHERENCE_RUN) --dst-read snapshot --case stencil-order
	$(GPU_COHERENCE_RUN) --dst-read snapshot --scale 4 --case stencil-order
	$(GPU_COHERENCE_RUN) --dst-read interlock --case stencil-order
	$(GPU_COHERENCE_RUN) --dst-read interlock --scale 4 --case stencil-order
	$(GPU_COHERENCE_RUN) --depth 32 --dst-read interlock --case stencil-order
	$(GPU_COHERENCE_RUN) --dst-read snapshot --case tnl-parity
	$(GPU_COHERENCE_RUN) --dst-read interlock --case tnl-parity
	$(GPU_COHERENCE_RUN) --dst-read snapshot --case stencil-parity
	$(GPU_COHERENCE_RUN) --dst-read snapshot --scale 4 --case stencil-parity
	$(GPU_COHERENCE_RUN) --dst-read interlock --case stencil-parity
	$(GPU_COHERENCE_RUN) --depth 32 --case stencil-parity
	$(GPU_COHERENCE_RUN) --dst-read snapshot --case stencil-own-texture
	$(GPU_COHERENCE_RUN) --twin native --scale 4 --case stencil-own-texture
	$(GPU_COHERENCE_RUN) --dst-read snapshot --case logic-op
	$(GPU_COHERENCE_RUN) --dst-read snapshot --scale 4 --case logic-op
	$(GPU_COHERENCE_RUN) --dst-read interlock --case logic-op
	$(GPU_COHERENCE_RUN) --dst-read interlock --scale 4 --case logic-op
	$(GPU_COHERENCE_RUN) --twin native --dst-read snapshot --case logic-op
	$(GPU_COHERENCE_RUN) --validation --twin native --dst-read snapshot --case logic-op
	$(GPU_COHERENCE_RUN) --twin native --dst-read interlock --case logic-op
	$(GPU_COHERENCE_RUN) --dst-read snapshot --case write-mask
	$(GPU_COHERENCE_RUN) --dst-read snapshot --scale 4 --case write-mask
	$(GPU_COHERENCE_RUN) --dst-read interlock --case write-mask
	$(GPU_COHERENCE_RUN) --dst-read interlock --scale 4 --case write-mask
	$(GPU_COHERENCE_RUN) --depth 32 --case write-mask
	$(GPU_COHERENCE_RUN) --twin native --dst-read snapshot --case write-mask
	$(GPU_COHERENCE_RUN) --validation --twin native --dst-read snapshot --case write-mask
	$(GPU_COHERENCE_RUN) --twin native --dst-read interlock --case write-mask
	$(GPU_COHERENCE_RUN) --twin native --dst-read snapshot --case dst-read
	$(GPU_COHERENCE_RUN) --validation --twin native --dst-read snapshot --case dst-read
	$(GPU_COHERENCE_RUN) --twin native --dst-read snapshot --scale 4 --case dst-read
	$(GPU_COHERENCE_RUN) --twin native --dst-read interlock --case dst-read
	$(GPU_COHERENCE_RUN) --validation --twin native --dst-read interlock --case dst-read
	$(GPU_COHERENCE_RUN) --twin native --dst-read interlock --scale 4 --case dst-read
	$(GPU_COHERENCE_RUN) --twin 1 --dst-read snapshot --case dst-read
	$(GPU_COHERENCE_RUN) --twin 1 --dst-read snapshot --scale 4 --case dst-read
	$(GPU_COHERENCE_RUN) --twin 1 --dst-read interlock --case dst-read
	$(GPU_COHERENCE_RUN) --twin 1 --dst-read interlock --scale 4 --case dst-read
	$(GPU_COHERENCE_RUN) --twin native --dst-read interlock --case stencil-once
	$(GPU_COHERENCE_RUN) --twin native --dst-read interlock --case stencil-order
	$(GPU_COHERENCE_RUN) --twin native --dst-read interlock --scale 4 --case stencil-order
	$(GPU_COHERENCE_RUN) --twin native --dst-read snapshot --scale 4 --case stencil-order
	$(GPU_COHERENCE_RUN) --case pipeline-minmax
	$(GPU_COHERENCE_RUN) --dynamic-state 1 --case pipe-shared
	$(GPU_COHERENCE_RUN) --dynamic-state depth --case pipe-shared
	$(GPU_COHERENCE_RUN) --scale 2 --case pipe-shared
	$(GPU_COHERENCE_RUN) --special 2
	$(GPU_COHERENCE_RUN) --special 2 --case special-mixed
	$(GPU_COHERENCE_RUN) --special 2 --dst-read snapshot --case special-mixed
	$(GPU_COHERENCE_RUN) --special 2 --case kill-variants
	$(GPU_COHERENCE_RUN) --special 2 --scale 2 --case uv-edge-clamp
	$(GPU_COHERENCE_RUN) --special 2 --depth 32 --case host-depth
	$(GPU_COHERENCE_RUN) --special 2 --twin 1 --case twin-scene
	$(GPU_COHERENCE_RUN) --special 1 --case special-worker
	$(GPU_COHERENCE_RUN) --validation --special 1 --case special-worker
	$(GPU_COHERENCE_RUN) --dynamic-state 0 --special 1 --case special-first
	$(GPU_COHERENCE_RUN) --validation --dynamic-state depth --dst-read snapshot --special 1 --case special-first
	$(GPU_COHERENCE_RUN) --case special-exit
	$(GPU_COHERENCE_RUN) --validation --special 1 --case device-lost
	$(GPU_COHERENCE_RUN) --dst-read snapshot --case kill-variants
	$(GPU_COHERENCE_RUN) --scale 2 --case kill-variants
	$(GPU_COHERENCE_RUN) --scale 2 --dst-read snapshot --case kill-variants
	$(GPU_COHERENCE_RUN) --validation --kill-variants 1 --dst-read snapshot --case kill-variants
	$(GPU_COHERENCE_RUN) --startup-check 1 --dst-read snapshot --case startup-check
	$(GPU_COHERENCE_RUN) --startup-check 1 --depth 32 --kill-variants 1 --case startup-check
	$(GPU_COHERENCE_RUN) --validation --startup-check 1 --case startup-check
	$(GPU_COHERENCE_RUN) --validation --startup-check fail
	@"$(PYTHON)" -c "import shutil; shutil.rmtree('$(BUILD_DIR)/pipeline_cache_test', ignore_errors=True)"
	$(GPU_COHERENCE_RUN) --dynamic-state 0 --pipeline-cache $(BUILD_DIR)/pipeline_cache_test --case pipeline-cache-cold
	$(GPU_COHERENCE_RUN) --dynamic-state 0 --pipeline-cache $(BUILD_DIR)/pipeline_cache_test --case pipeline-cache-warm
	$(GPU_COHERENCE_RUN) --dynamic-state 0 --pipeline-cache $(BUILD_DIR)/pipeline_cache_test --case pipeline-cache-reject
	$(GPU_COHERENCE_RUN) --pipeline-cache $(BUILD_DIR)/pipeline_cache_test/prewarm --case pipeline-clear-prewarm-cold
	$(GPU_COHERENCE_RUN) --pipeline-cache $(BUILD_DIR)/pipeline_cache_test/prewarm --case pipeline-clear-prewarm-warm
	$(GPU_COHERENCE_RUN) --case pipeline-clear-prewarm-retry
	$(GPU_COHERENCE_RUN) --dynamic-state 0 --pipeline-cache $(BUILD_DIR)/pipeline_cache_test/ahead --prewarm 1 --case pipeline-prewarm-cold
	$(GPU_COHERENCE_RUN) --dynamic-state 0 --dst-read snapshot --pipeline-cache $(BUILD_DIR)/pipeline_cache_test/ahead --prewarm 1 --case kill-variants
	$(GPU_COHERENCE_RUN) --dynamic-state 0 --pipeline-cache $(BUILD_DIR)/pipeline_cache_test/ahead --prewarm 1 --case pipeline-prewarm-warm
	$(GPU_COHERENCE_RUN) --dynamic-state 0 --pipeline-cache $(BUILD_DIR)/pipeline_cache_test/ahead --prewarm 1 --case pipeline-prewarm-reject
	$(GPU_COHERENCE_RUN) --dynamic-state 0 --validation --pipeline-cache $(BUILD_DIR)/pipeline_cache_test/ahead --prewarm 1 --case device-lost
	$(GPU_COHERENCE_RUN) --dynamic-state 0 --validation --kill-variants 1 --pipeline-cache $(BUILD_DIR)/pipeline_cache_test/ahead --prewarm 1 --live-scale-ref $(BUILD_DIR)/live_scale_ref --case live-scale
	$(GPU_COHERENCE_RUN) --dynamic-state 0 --validation --kill-variants 1 --pipeline-cache $(BUILD_DIR)/pipeline_cache_test/ahead --prewarm 1 --case live-scale-lost
	$(GPU_COHERENCE_RUN) --dynamic-state 0 --pipeline-cache $(BUILD_DIR)/pipeline_cache_test/ahead_exit --prewarm 1 --case pipeline-prewarm-exit
	$(GPU_COHERENCE_RUN) --dynamic-state 0 --validation --dst-read snapshot --pipeline-cache $(BUILD_DIR)/pipeline_cache_test/ahead_snap --prewarm 1 --case pipeline-prewarm-cold
	$(GPU_COHERENCE_RUN) --dynamic-state 0 --validation --dst-read snapshot --pipeline-cache $(BUILD_DIR)/pipeline_cache_test/ahead_snap --prewarm 1 --case pipeline-prewarm-warm
	$(GPU_COHERENCE_RUN) --special 2 --pipeline-cache $(BUILD_DIR)/pipeline_cache_test/special --case special-cache
	$(GPU_COHERENCE_RUN) --special 1 --dynamic-state 0 --pipeline-cache $(BUILD_DIR)/pipeline_cache_test/dear --case general-dear
	$(GPU_COHERENCE_RUN) --special 1 --dynamic-state 0 --pipeline-cache $(BUILD_DIR)/pipeline_cache_test/dear --case general-dear-warm
	$(GPU_COHERENCE_RUN) --dynamic-state 0 --kill-variants 1 --pipeline-cache $(BUILD_DIR)/pipeline_cache_test/suite --prewarm 1
	$(GPU_COHERENCE_RUN) --dynamic-state 0 --kill-variants 1 --pipeline-cache $(BUILD_DIR)/pipeline_cache_test/suite --prewarm 1
	$(GPU_COHERENCE_RUN) --validation --case target-image-fail
	$(GPU_COHERENCE_RUN) --case tex-evict-bound
	$(GPU_COHERENCE_RUN) --validation --case tex-evict-draw
	$(GPU_COHERENCE_RUN) --validation --case tex-evict-submit-fail
	$(GPU_COHERENCE_RUN) --case tex-evict-fail
	$(GPU_COHERENCE_RUN) --case submit-fail
	$(GPU_COHERENCE_RUN) --validation --case device-lost
	$(GPU_COHERENCE_RUN) --validation --scale 2 --twin native --case device-lost
	$(GPU_COHERENCE_RUN) --validation --dst-read snapshot --case device-lost
	$(GPU_COHERENCE_RUN) --validation --case live-scale-lost
	$(GPU_COHERENCE_RUN) --validation --twin 1 --case live-scale-submit
	$(GPU_COHERENCE_RUN) --validation --scale 8 --case live-scale-fill
	$(GPU_COHERENCE_RUN) --validation --ssaa 4 --dst-read snapshot --case live-scale-lost
	$(GPU_COHERENCE_RUN) --validation --case live-scale-heavy
	$(GPU_COHERENCE_RUN) --validation --case live-scale-slow
	$(GPU_COHERENCE_RUN) --validation --ssaa 4 --dst-read snapshot --case live-scale-slow
	$(GPU_COHERENCE_RUN) --validation --case live-scale-last
	$(GPU_COHERENCE_RUN) --validation --scale 3 --case live-scale-lower
	$(GPU_COHERENCE_RUN) --validation --case live-scale-same
	$(GPU_COHERENCE_RUN) --depth 32 --init-fail
	$(GPU_COHERENCE_RUN) --twin-refusal format $(BUILD_DIR)/preset-twin-format.events
	$(GPU_COHERENCE_RUN) --twin-refusal startup $(BUILD_DIR)/preset-twin-startup.events
	$(GPU_COHERENCE_RUN) --twin-refusal allocation $(BUILD_DIR)/preset-twin-allocation.events
	$(GPU_COHERENCE_RUN) --twin-refusal supported $(BUILD_DIR)/preset-twin-supported.events
	$(GPU_COHERENCE_RUN) --twin-refusal authentic $(BUILD_DIR)/preset-twin-authentic.events
	$(GPU_COHERENCE_RUN) --twin-refusal off $(BUILD_DIR)/preset-twin-off.events
	$(GPU_COHERENCE_RUN) --twin-refusal renderer-failed $(BUILD_DIR)/preset-twin-renderer-failed.events
	$(GPU_COHERENCE_RUN) --twin-refusal software-allocation $(BUILD_DIR)/preset-twin-software-allocation.events
	$(GPU_COHERENCE_RUN) --twin-refusal software-fallback $(BUILD_DIR)/preset-twin-software-fallback.events
	@$(MAKE) --no-print-directory gpu-coherence-selftest-snapbar-mutants
	@$(MAKE) --no-print-directory gpu-coherence-pcache-mutant
	@$(MAKE) --no-print-directory gpu-dst-read-mutants
	@$(MAKE) --no-print-directory gpu-stencil-once-mutants
	@$(MAKE) --no-print-directory gpu-logic-op-mutants
	@$(MAKE) --no-print-directory gpu-line-mutants
	@$(MAKE) --no-print-directory gpu-special-mutants
	@$(MAKE) --no-print-directory ge-first-bad-draw-selftest GE_FBD_SKIP_STATUS=0
	@if [ -s "$(GPU_COHERENCE_SKIPS)" ]; then \
		echo "SKIP gpu-coherence-selftest: $$(wc -l < "$(GPU_COHERENCE_SKIPS)" | tr -d ' ') SKIP lines from legs that exited 0 without running their path (not a PASS):"; \
		cat "$(GPU_COHERENCE_SKIPS)"; \
	else echo "PASS gpu-coherence-selftest: every leg ran its path (no SKIP line)"; fi

# gpu-coherence-pcache-mutant - pipeline-cache-cold must kill SR_PCACHE_SELFTEST_NULL_MUTANT, a
# build whose pipe_create passes VK_NULL_HANDLE instead of the pipeline cache (#2149): no create
# then takes the cache's handle, on any driver (lavapipe keeps no pipeline data, so the cache's
# size cannot tell). Exit 77 (no Vulkan device) prints a SKIP line and fails the target with status
# 77 (make reports Error 77), so a host without a device never counts the mutant killed.
gpu-coherence-pcache-mutant: shader-verify $(RT_GE_O)
	$(NK_REQUIRE_POSIX_SHELL)
	@"$(PYTHON)" -c "import shutil; shutil.rmtree('$(BUILD_DIR)/pipeline_cache_mutant', ignore_errors=True)"
	@bin=$(BUILD_DIR)/gpu_coherence_pcache_mutant.exe; kill="the pipelines did not go through it"; \
	$(CC) $(CFLAGS) -DSR_GPU_COHERENCE_SELFTEST -DSR_PCACHE_SELFTEST_NULL_MUTANT -ffunction-sections -fdata-sections \
		-DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(LDFLAGS) $(LD_GC_SECTIONS) -o $$bin \
		tests/native/gpu_coherence_selftest.c src/rt/ge_capture.c src/rt/ge_raster_ref.c $(RT_GE_O) src/rt/flight_recorder.c src/rt/perf.c \
		$(SDL3VK_SRCS) $(GEGPU_SRCS) $(LIBS) || exit 1; \
	$$bin --dynamic-state 0 --pipeline-cache $(BUILD_DIR)/pipeline_cache_mutant --case pipeline-cache-cold > $$bin.log 2>&1; result=$$?; \
	if test $$result -eq 77; then echo "pcache mutant: SKIP (no Vulkan device)"; exit 77; fi; \
	if test $$result -eq 0; then cat $$bin.log; echo "pcache mutant unexpectedly passed" >&2; exit 1; fi; \
	if ! grep -Fq "$$kill" $$bin.log; then cat $$bin.log; echo "pcache mutant failed for another reason" >&2; exit 1; fi; \
	echo "gpu-coherence-pcache-mutant: mutant killed ($$kill)"

# gpu-coherence-selftest-snapbar-mutants — the submit-batch case must kill each
# SR_GPU_SNAPBAR_MUTANT in ge_gpu.c: 1 records one barrier command per image (the stream before
# the pair), 2 leaves the target SHADER_READ_ONLY after a copy op, 3 drops the write from the
# barriers' destination access. Each builds its own binary and must fail with its own message;
# exit 77 (no Vulkan device) prints a SKIP line and fails the target with status 77.
gpu-coherence-selftest-snapbar-mutants: shader-verify $(RT_GE_O)
	$(NK_REQUIRE_POSIX_SHELL)
	@$(GPU_COHERENCE_MUTANT_FNS); nk_objdir=$(BUILD_DIR)/gpu_coherence_snapbar_mutant_objects; \
	nk_mutant_objects SR_GPU_SNAPBAR_MUTANT "$$nk_objdir" || exit 1; \
	for m in 1 2 3; do \
		case $$m in \
			1) kill="barrier commands, want";; \
			2) kill="copy ops left the target outside COLOR_ATTACHMENT_OPTIMAL";; \
			*) kill="weaker than to_layout";; \
		esac; \
		bin=$(BUILD_DIR)/gpu_coherence_snapbar_mutant$$m.exe; \
		nk_mutant_link "$$bin" "$$nk_objdir" SR_GPU_SNAPBAR_MUTANT=$$m || exit 1; \
		$$bin --case submit-batch > $$bin.log 2>&1; result=$$?; \
		if test $$result -eq 77; then echo "snapbar mutant $$m: SKIP (no Vulkan device)"; exit 77; fi; \
		if test $$result -eq 0; then cat $$bin.log; echo "snapbar mutant $$m unexpectedly passed" >&2; exit 1; fi; \
		if ! grep -Fq "$$kill" $$bin.log; then cat $$bin.log; echo "snapbar mutant $$m failed for another reason" >&2; exit 1; fi; \
		echo "gpu-coherence-selftest-snapbar-mutants: mutant $$m killed ($$kill)"; \
	done

# gpu-coherence-twin-mutants - the host twin's (#2050) selftest cells must kill each compile-time
# mutant in ge_gpu.c. SR_TWIN_SELFTEST_NATIVE_MUTANT keeps the 16-bit colour snap in the
# full-colour twin: twin-scene at scale 2 against a twin-off reference. Each
# SR_TWIN_SELFTEST_SKIP_SITE_<site> leaves one authentic write without its mirror
# (RENDER, UPLOAD, PATCH, DEPTH_UPLOAD, XFER, SNAPSHOT): the whole suite with `--twin native` (its
# identity checks). SR_TWIN_SELFTEST_GPU_KEY_REQUEST and SR_TWIN_SELFTEST_SOFT_KEY_REQUEST leave the
# launch line's twin=on unread in ge_gpu.c and in ge.c, and the two KEY_CONFIRM mutants leave a
# running twin unconfirmed: the twin-key case. The two TWIN_REPORT mutants leave a running twin
# unreported (the call to ace_set_twin_running) when only SR_GPU_TWIN_COLOR turned it on:
# `--twin-key off --twin 1`. GPU_SSAA_REPORT reports the twin that supersampling runs for its
# samples as full colour: `--ssaa 2 --twin-key off`. The ge.c mutants build their own ge.o. Each builds
# its own binary, so fourteen are built; the target is not part of
# gpu-coherence-selftest or native-core-tests. Each mutant must fail with its own message; exit 77
# (no Vulkan device) prints a SKIP line and fails the target with status 77.
gpu-coherence-twin-mutants: $(GPU_COHERENCE_BIN)
	$(NK_REQUIRE_POSIX_SHELL)
	@rc=0; $(GPU_COHERENCE_BIN) --scale 2 --case twin-scene --twin-ref $(BUILD_DIR)/twin_ref_mutant_s2.txt || rc=$$?; \
	if [ $$rc -eq 77 ]; then echo "twin mutants: SKIP (no Vulkan device)"; exit 77; fi; \
	if [ $$rc -ne 0 ]; then echo "twin mutants: the twin-off reference run failed (exit $$rc)" >&2; exit $$rc; fi
	@for m in NATIVE_MUTANT SKIP_SITE_RENDER SKIP_SITE_UPLOAD SKIP_SITE_PATCH SKIP_SITE_DEPTH_UPLOAD SKIP_SITE_XFER SKIP_SITE_SNAPSHOT \
			GPU_KEY_REQUEST GPU_KEY_CONFIRM SOFT_KEY_REQUEST SOFT_KEY_CONFIRM GPU_TWIN_REPORT SOFT_TWIN_REPORT \
			GPU_SSAA_REPORT; do \
		case $$m in \
			NATIVE_MUTANT) kill="the shown gradient is not full colour"; args="--twin 1 --scale 2 --case twin-scene --twin-ref $(BUILD_DIR)/twin_ref_mutant_s2.txt";; \
			SKIP_SITE_RENDER) kill="twin of target 0x100000 differs in 100 pixels"; args="--twin native";; \
			SKIP_SITE_UPLOAD) kill="twin of target 0x100000 is behind"; args="--twin native";; \
			SKIP_SITE_PATCH) kill="differs in 1 pixels, first (137,91)"; args="--twin native";; \
			SKIP_SITE_DEPTH_UPLOAD) kill="twin of depth 0x080000 differs"; args="--twin native";; \
			SKIP_SITE_XFER) kill="twin of target 0x060000 differs in 65280 pixels"; args="--twin native";; \
			GPU_KEY_REQUEST) kill="FAIL gpu renderer: the launch line's twin=on did not turn the twin on"; args="--twin-key on --case twin-key";; \
			GPU_KEY_CONFIRM) kill="FAIL gpu renderer: the report names the twin unavailable: did not run"; args="--twin-key on --case twin-key";; \
			SOFT_KEY_REQUEST) kill="FAIL software renderer: the launch line's twin=on did not turn the twin on"; args="--twin-key on --case twin-key";; \
			SOFT_KEY_CONFIRM) kill="FAIL software renderer: the report names the twin unavailable: did not run"; args="--twin-key on --case twin-key";; \
			GPU_TWIN_REPORT) kill="FAIL gpu renderer: the report names the twin available (effective twin off), want it on and not unavailable"; args="--twin-key off --twin 1 --case twin-key";; \
			GPU_SSAA_REPORT) kill="FAIL gpu renderer: the report names the twin available (effective twin on), want it off and not unavailable"; args="--ssaa 2 --twin-key off --case twin-key";; \
			SOFT_TWIN_REPORT) kill="FAIL software renderer: the report names the twin available (effective twin off), want it on and not unavailable"; args="--twin-key off --twin 1 --case twin-key";; \
			*) kill="twin of target 0x000000 differs in"; args="--twin native";; \
		esac; \
		geobj=$(RT_GE_O); \
		case $$m in SOFT_KEY_*|SOFT_TWIN_*) geobj=$(BUILD_DIR)/ge_twin_mutant_$$m.o; \
			$(CC) $(GE_CFLAGS) -DSR_TWIN_SELFTEST_$$m -c src/rt/ge.c -o $$geobj || exit 1;; esac; \
		bin=$(BUILD_DIR)/gpu_coherence_twin_mutant_$$m.exe; \
		$(CC) $(CFLAGS) -DSR_GPU_COHERENCE_SELFTEST -DSR_TWIN_SELFTEST_$$m -ffunction-sections -fdata-sections \
			-DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(LDFLAGS) $(LD_GC_SECTIONS) -o $$bin \
			tests/native/gpu_coherence_selftest.c src/rt/ge_capture.c src/rt/ge_raster_ref.c $$geobj src/rt/flight_recorder.c src/rt/perf.c \
			$(SDL3VK_SRCS) $(GEGPU_SRCS) $(LIBS) || exit 1; \
		$$bin $$args > $$bin.log 2>&1; result=$$?; \
		if test $$result -eq 77; then echo "twin mutant $$m: SKIP (no Vulkan device)"; exit 77; fi; \
		if test $$result -eq 0; then cat $$bin.log; echo "twin mutant $$m unexpectedly passed" >&2; exit 1; fi; \
		if ! grep -Fq "$$kill" $$bin.log; then cat $$bin.log; echo "twin mutant $$m failed for another reason" >&2; exit 1; fi; \
		echo "gpu-coherence-twin-mutants: mutant $$m killed ($$kill)"; \
	done

# gpu-coherence-selftest-movie-mutant - the movie-texture and movie-target cases (#2111) must kill
# NK_MOVIE_MUTANT_NO_MATCH in ge_gpu.c, which drops movie provenance's match at the texture upload and
# at the present: each case's picture is then left to the GE (no movie upscaling), and the case must
# fail with "movie frame not found". A second build, NK_MOVIE_MUTANT_COPY_HASH in ge.c, judges a copy of a
# picture by the word-wise FNV fold instead of comparing bytes: movie-texture's alpha-bit cell (two pixels
# that differ only in their top bit) must then fail with "a copy that differs from the picture was found
# (two alpha bits)". Two more builds of ge.c must fail movie-forms: NK_MOVIE_MUTANT_NO_STRIPS, where every
# strip is a picture of its own (seventeen strips evict their first), and NK_MOVIE_MUTANT_ONE_COLOUR, where a
# black picture is found in any black texture.
# Exit 77 (no Vulkan device) prints a SKIP line and fails the target with status 77.
gpu-coherence-selftest-movie-mutant: shader-verify $(RT_GE_O)
	$(NK_REQUIRE_POSIX_SHELL)
	@bin=$(BUILD_DIR)/gpu_coherence_movie_mutant.exe; kill="FAIL movie frame not found"; \
	$(CC) $(CFLAGS) -DSR_GPU_COHERENCE_SELFTEST -DNK_MOVIE_MUTANT_NO_MATCH -ffunction-sections -fdata-sections \
		-DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(LDFLAGS) $(LD_GC_SECTIONS) -o $$bin \
		tests/native/gpu_coherence_selftest.c src/rt/ge_capture.c src/rt/ge_raster_ref.c $(RT_GE_O) src/rt/flight_recorder.c src/rt/perf.c \
		$(SDL3VK_SRCS) $(GEGPU_SRCS) $(LIBS) || exit 1; \
	for c in movie-texture movie-target; do \
		$$bin --case $$c > $$bin.$$c.log 2>&1; result=$$?; \
		if test $$result -eq 77; then echo "movie mutant ($$c): SKIP (no Vulkan device)"; exit 77; fi; \
		if test $$result -eq 0; then cat $$bin.$$c.log; echo "movie mutant ($$c) unexpectedly passed" >&2; exit 1; fi; \
		if ! grep -Fq "$$kill" $$bin.$$c.log; then cat $$bin.$$c.log; echo "movie mutant ($$c) failed for another reason" >&2; exit 1; fi; \
		echo "gpu-coherence-selftest-movie-mutant: $$c killed ($$kill)"; \
	done; \
	for m in "COPY_HASH movie-texture a copy that differs from the picture was found (two alpha bits)" \
		"NO_STRIPS movie-forms seventeen strips, drawn whole: present" \
		"ONE_COLOUR movie-forms a black background beside a black picture: present"; do \
	macro=$${m%% *}; rest=$${m#* }; c=$${rest%% *}; kill=$${rest#* }; \
	bin=$(BUILD_DIR)/gpu_coherence_movie_$$macro.exe; geobj=$(BUILD_DIR)/ge_movie_$$macro.o; \
	$(CC) $(GE_CFLAGS) -DNK_MOVIE_MUTANT_$$macro -c src/rt/ge.c -o $$geobj || exit 1; \
	$(CC) $(CFLAGS) -DSR_GPU_COHERENCE_SELFTEST -ffunction-sections -fdata-sections \
		-DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(LDFLAGS) $(LD_GC_SECTIONS) -o $$bin \
		tests/native/gpu_coherence_selftest.c src/rt/ge_capture.c src/rt/ge_raster_ref.c $$geobj src/rt/flight_recorder.c src/rt/perf.c \
		$(SDL3VK_SRCS) $(GEGPU_SRCS) $(LIBS) || exit 1; \
	$$bin --case $$c > $$bin.log 2>&1; result=$$?; \
	if test $$result -eq 77; then echo "movie mutant $$macro: SKIP (no Vulkan device)"; exit 77; fi; \
	if test $$result -eq 0; then cat $$bin.log; echo "movie mutant $$macro unexpectedly passed" >&2; exit 1; fi; \
	if ! grep -Fq "$$kill" $$bin.log; then cat $$bin.log; echo "movie mutant $$macro failed for another reason" >&2; exit 1; fi; \
	echo "gpu-coherence-selftest-movie-mutant: $$macro killed ($$kill)"; \
	done

# vram-view-identity-selftest — the sources and decode the pause menu's VRAM viewer runs
# (ge_vram_view_sources, ge_vram_view_decode, with gui.c's arguments) name the expected surfaces and
# leave later frames, guest memory and the GE state unchanged (#314; timing is not covered).
# ge.c's lists run on ge_gpu.c's real targets: each frame draws a target, stores into it
# from the CPU, draws it as a texture into the shown target and presents that with a capture
# armed. A run without the viewer writes the digest (every presented frame, the lists' return
# codes, then all of guest VRAM and RAM as a guest read sees them and the GE state); runs with the
# viewer's decodes at one frame's VBLANK must match it, and the decodes must show the scene and
# move bytes into guest VRAM, so the match is not trivial. Again at render scale 2. Last, a
# mutant whose viewer stores one byte into guest VRAM must fail on the next presented frame, and
# the same mutant storing past the depth buffer or into RAM no list uses must fail on the
# end-of-run vram or ram line.
# Exit 77 (no Vulkan device) fails the recipe, as gpu-coherence-selftest's does on hosted CI.
VRAM_VIEW_BIN := $(BUILD_DIR)/vram_view_identity_selftest.exe

$(VRAM_VIEW_BIN): shader-verify $(RT_GE_O)
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections $(LDFLAGS) $(LD_GC_SECTIONS) -o $(VRAM_VIEW_BIN) \
		tests/native/vram_view_identity_selftest.c src/rt/ge_capture.c $(RT_GE_O) src/rt/flight_recorder.c src/rt/perf.c \
		$(SDL3VK_SRCS) $(GEGPU_SRCS) $(LIBS)

vram-view-identity-selftest: $(VRAM_VIEW_BIN)
	$(NK_REQUIRE_POSIX_SHELL)
	$(VRAM_VIEW_BIN) --write $(BUILD_DIR)/vram_view_ref_s1.txt
	$(VRAM_VIEW_BIN) --check $(BUILD_DIR)/vram_view_ref_s1.txt
	$(VRAM_VIEW_BIN) --check $(BUILD_DIR)/vram_view_ref_s1.txt --view-at 1
	$(VRAM_VIEW_BIN) --check $(BUILD_DIR)/vram_view_ref_s1.txt --view-at 4
	$(VRAM_VIEW_BIN) --scale 2 --write $(BUILD_DIR)/vram_view_ref_s2.txt
	$(VRAM_VIEW_BIN) --scale 2 --check $(BUILD_DIR)/vram_view_ref_s2.txt --view-at 2
	$(CC) $(CFLAGS) -DNK_VRAM_VIEW_MUTANT -ffunction-sections -fdata-sections $(LDFLAGS) $(LD_GC_SECTIONS) \
		-o $(BUILD_DIR)/vram_view_identity_mutant.exe \
		tests/native/vram_view_identity_selftest.c src/rt/ge_capture.c $(RT_GE_O) src/rt/flight_recorder.c src/rt/perf.c \
		$(SDL3VK_SRCS) $(GEGPU_SRCS) $(LIBS)
	@log=$(BUILD_DIR)/vram_view_identity_mutant.log; \
	if $(BUILD_DIR)/vram_view_identity_mutant.exe --check $(BUILD_DIR)/vram_view_ref_s1.txt --view-at 1 > $$log 2>&1; then \
		cat $$log; echo "vram-view-identity-selftest: the writing-viewer mutant passed" >&2; exit 1; fi; \
	if ! grep -Fq 'FAIL want "present 2 ' $$log; then \
		cat $$log; echo "vram-view-identity-selftest: the mutant failed for another reason" >&2; exit 1; fi; \
	echo "vram-view-identity-selftest: the writing-viewer mutant is caught at the next presented frame"
	@for spec in "0x041F0000 vram" "0x09000000 ram"; do \
		set -- $$spec; log=$(BUILD_DIR)/vram_view_identity_mutant_$$2.log; \
		if $(BUILD_DIR)/vram_view_identity_mutant.exe --check $(BUILD_DIR)/vram_view_ref_s1.txt --view-at 1 \
			--mutant-store $$1 > $$log 2>&1; then \
			cat $$log; echo "vram-view-identity-selftest: the mutant storing at $$1 passed" >&2; exit 1; fi; \
		if ! grep -Fq "FAIL want \"$$2 " $$log; then \
			cat $$log; echo "vram-view-identity-selftest: the mutant storing at $$1 failed for another reason" >&2; \
			exit 1; fi; \
		echo "vram-view-identity-selftest: a viewer store at $$1 no frame presents is caught on the $$2 line"; \
	done

# gpu-dst-read-mutants — the dst-read cells must kill each SR_GPU_DSTREAD_MUTANT in ge_gpu.c (#2109):
# 1 merges every channel from the loaded destination, so the RMW store has no effect
# (dst-read-order), 2 swaps the RMW batches' source and destination blend factors (dst-read-order),
# 3 lets every batch the rmwzfb rule names test depth early, so an alpha-rejected fragment writes
# depth (dst-read-depth), 4 gives colour targets STORAGE_BIT on the snapshot path (dst-read-pins), 5
# turns the RMW pipelines' depth test off, so a sprite behind the wall blends (dst-read-ztest), 6
# drops the rmwzfb rule's color-test line, so a fragment the color test rejects writes depth
# (dst-read-ctest), 7 drops rmw_refuses's own-target line, so a sprite that textures from its own
# target samples texels older than the sprite before it (dst-read-feedback), 8 keeps every op of a run
# with the host twin on the snapshot path, so the image blends the pair against the pre-batch
# destination again (dst-read-order with the native twin), and 9 records the twin's pass of an
# interlock op as one pass that reads the twin snapshot, so the twin differs from its image
# (dst-read-order with the native twin).
# 10 is mutant 9's build run with the full-colour twin, whose check must fail too.
# 11 drops the rmwzfb rule's depth-range line, so a fragment outside the depth range writes depth
# (dst-read-zrange), 12 its stencil-fail line, so a stencil-rejected fragment writes depth
# (dst-read-sfail), 13 makes the shader's depth test always pass in a shader-depth run, so a sprite
# behind the first one in its batch blends over it (dst-read-depth), and 14 skips that run's copy of
# its depth back to the depth image, so the opaque sprite behind them shows through (dst-read-depth).
# 15 restores the rule before shader-owned depth, so such an op keeps the snapshot path and its
# overlapping pair blends against the pre-batch destination (dst-read-depth: the failing-before state).
# 16 copies the twin's pass of a shader-depth run back into the image's depth, so the twin's depth
# and the sprite behind it differ from the image (dst-read-depth with the native twin), and 17 lets a
# shader-depth run write depth for a batch whose depth writes are off (dst-read-depth: Q's depth).
# Mutants 1 to 3 and 5 to 17 run on the interlock path, 4 on the snapshot path. Each builds its own
# binary and must fail with its own message. Exit 77 for 1 to 3 and 5 to 17 (no Vulkan device, or a
# device without the interlock) is a SKIP of that mutant; for 4, which needs only a device, it prints
# a SKIP line and fails the target with status 77.
gpu-dst-read-mutants: shader-verify $(RT_GE_O)
	$(NK_REQUIRE_POSIX_SHELL)
	@$(GPU_COHERENCE_MUTANT_FNS); nk_objdir=$(BUILD_DIR)/gpu_coherence_dstread_mutant_objects; \
	nk_mutant_objects SR_GPU_DSTREAD_MUTANT "$$nk_objdir" || exit 1; \
	for m in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17; do \
		case $$m in \
			1) args="--dst-read interlock --case dst-read-order"; kill="the RMW store had no effect";; \
			2) args="--dst-read interlock --case dst-read-order"; kill="differs from ge.c in [0-9]+ pixels .* on the interlock path";; \
			3) args="--dst-read interlock --case dst-read-depth"; kill="depth differs from ge.c in [1-9]";; \
			5) args="--dst-read interlock --case dst-read-ztest"; kill="colour differs from ge.c in [0-9]+ pixels .* on the interlock path";; \
			6) args="--dst-read interlock --case dst-read-ctest"; kill="dst-read-ctest\]: colour differs from ge.c in [0-9]+ pixels, depth differs from ge.c in [1-9]";; \
			7) args="--dst-read interlock --case dst-read-feedback"; kill="dst-read-feedback\]: [1-9][0-9]* pixels differ from ge.c";; \
			8) args="--twin native --dst-read interlock --case dst-read-order"; kill="differs from ge.c in [1-9][0-9]* pixels \(0 outside the overlap\) on the interlock path \(host twin on\)";; \
			9) args="--twin native --dst-read interlock --case dst-read-order"; kill="host twin \(native colour\) differs from its image in [1-9][0-9]* device pixels";; \
			10) args="--twin 1 --dst-read interlock --case dst-read-order"; kill="host twin \(full colour\) differs from the ordered 8-bit blend in [1-9][0-9]* device pixels";; \
			11) args="--dst-read interlock --case dst-read-zrange"; kill="dst-read-zrange\]: colour differs from ge.c in [0-9]+ pixels, depth differs from ge.c in [1-9]";; \
			12) args="--dst-read interlock --case dst-read-sfail"; kill="dst-read-sfail\]: colour differs from ge.c in [0-9]+ pixels, depth differs from ge.c in [1-9]";; \
			13) args="--dst-read interlock --case dst-read-depth"; kill="dst-read-depth\]: colour differs from ge.c in [1-9][0-9]* pixels";; \
			14) args="--dst-read interlock --case dst-read-depth"; kill="dst-read-depth\]: colour differs from ge.c in [1-9][0-9]* pixels, depth differs from ge.c in [1-9]";; \
			15) args="--dst-read interlock --case dst-read-depth"; kill="dst-read-depth\]: the alpha-tested depth-writing op took [0-9]+ interlock ops \(want 1 or more\), [1-9][0-9]* snapshot copies";; \
			16) args="--twin native --dst-read interlock --case dst-read-depth"; kill="twin identity\]: before a case frees its targets \(5650 alpha-tested\): twin of (target|depth) 0x[0-9a-f]+ differs";; \
			17) args="--dst-read interlock --case dst-read-depth"; kill="dst-read-depth\]: colour differs from ge.c in [0-9]+ pixels, depth differs from ge.c in [1-9]";; \
			*) args="--dst-read snapshot --case dst-read-pins"; kill="the snapshot path made interlock state";; \
		esac; \
		bin=$(BUILD_DIR)/gpu_coherence_dstread_mutant$$m.exe; \
		nk_mutant_link "$$bin" "$$nk_objdir" SR_GPU_DSTREAD_MUTANT=$$(test $$m -eq 10 && echo 9 || echo $$m) || exit 1; \
		$$bin $$args > $$bin.log 2>&1; result=$$?; \
		if test $$result -eq 77 && test $$m -eq 4; then echo "dst-read mutant 4: SKIP (no Vulkan device)"; exit 77; fi; if test $$result -eq 77; then echo "dst-read mutant $$m: SKIP (no Vulkan device, or no interlock)"; continue; fi; \
		if test $$result -eq 0; then cat $$bin.log; echo "dst-read mutant $$m unexpectedly passed" >&2; exit 1; fi; \
		if ! grep -Eq "$$kill" $$bin.log; then cat $$bin.log; echo "dst-read mutant $$m failed for another reason" >&2; exit 1; fi; \
		echo "gpu-dst-read-mutants: mutant $$m killed ($$kill)"; \
	done

# gpu-line-mutants — the lines case must kill each SR_GPU_LINE_MUTANT in ge_gpu.c (#3284), each of which
# breaks the line path one way: 1 draws one pixel past ge_line_span's last, 2 samples each pixel at its
# leading edge instead of its centre, 3 moves each pixel's depth half a pixel along the line, 4 picks the
# major axis by a wrong rule, 5 ignores the line's footprint (magnification everywhere), 6 hands psp.frag
# the raw texel coordinate instead of the centre of the texel ge.c picks, 7 drops the batch placement of
# a line that reads the destination (the snapshot route), 8 drops the rule that keeps a line whose
# texture overlaps its own framebuffer on ge.c, 9 sizes an 8888 framebuffer at 2 bytes a pixel, 10
# sees only a texture that starts inside the framebuffer (fallback-reasons catches 9 and 10), 11 leaves
# psp.frag's integer texel path off, so a line's filter is picked from derivatives that a line's pixels don't have, 12 calls exactly one texel
# per pixel minified, 13 keeps the vertex alpha of an antialiased line, 14 samples an antialiased line at
# its vertices' texture coordinates, and 15 sends clear-mode lines back to ge.c (#3249). Each builds its
# own binary and must fail with its own message. Exit 77 (no Vulkan device) prints a SKIP line and fails the
# target with status 77.
gpu-line-mutants: shader-verify $(RT_GE_O)
	$(NK_REQUIRE_POSIX_SHELL)
	@$(GPU_COHERENCE_MUTANT_FNS); nk_objdir=$(BUILD_DIR)/gpu_coherence_line_mutant_objects; \
	nk_mutant_objects SR_GPU_LINE_MUTANT "$$nk_objdir" || exit 1; \
	for m in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do \
		args="--case lines"; \
		case $$m in \
			3) kill="lines\]: tex-(transform-8888|blend-twice-5551): read back, [1-9][0-9]* depth values differ";; \
			5) kill="lines\]: tex-mag-linear-8888: [1-9][0-9]* pixels differ from ge.c";; \
			7) args="--dst-read snapshot --case lines"; kill="lines\]: tex-blend-twice-5551: [1-9][0-9]* pixels differ from ge.c";; \
			8) kill="lines\]: tex-feedback-8888 list took the software fallback for [0-9]+ primitives";; \
			9) args="--case fallback-reasons"; kill="fallback-reasons\]: line texture in the second half of an 8888 framebuffer gave -1";; \
			10) args="--case fallback-reasons"; kill="fallback-reasons\]: line texture running into the framebuffer from below it gave -1";; \
			11) kill="lines\]: tex-mixed-8888: [1-9][0-9]* pixels differ from ge.c";; \
			12) kill="lines\]: tex-mixed-8888: [1-9][0-9]* pixels differ from ge.c";; \
			13) kill="lines\]: aa-5551: [1-9][0-9]* pixels differ from ge.c";; \
			14) kill="lines\]: tex-aa-8888: [1-9][0-9]* pixels differ from ge.c";; \
			15) kill="lines\]: clear-8888 list took the software fallback for 160 primitives";; \
			*) kill="lines\]: tex-[a-z0-9-]*: [1-9][0-9]* pixels differ from ge.c";; \
		esac; \
		bin=$(BUILD_DIR)/gpu_coherence_line_mutant$$m.exe; \
		nk_mutant_link "$$bin" "$$nk_objdir" SR_GPU_LINE_MUTANT=$$m || exit 1; \
		$$bin $$args > $$bin.log 2>&1; result=$$?; \
		if test $$result -eq 77; then echo "line mutant $$m: SKIP (no Vulkan device)"; exit 77; fi; \
		if test $$result -eq 0; then cat $$bin.log; echo "line mutant $$m unexpectedly passed" >&2; exit 1; fi; \
		if ! grep -Eq "$$kill" $$bin.log; then cat $$bin.log; echo "line mutant $$m failed for another reason" >&2; exit 1; fi; \
		echo "gpu-line-mutants: mutant $$m killed ($$kill)"; \
	done

# gpu-stencil-once-mutants — the stencil-once case must kill each SR_GPU_STENCIL_ONCE_MUTANT in
# ge_gpu.c: 1 draws a write-once stencil batch first to last (the mesh keeps the later triangle
# where two overlap), 2 calls every stencil state with a KEEP stencil-fail op write-once (the
# matrix), and 3 drops the depth condition (the GEQUAL depth leg with depth writes on). All run on
# the snapshot path, where the batch is reordered. Each builds its own binary and must fail with
# its own message. Exit 77 (no Vulkan device: the snapshot path needs nothing more) prints a SKIP
# line and fails the target with status 77.
gpu-stencil-once-mutants: shader-verify $(RT_GE_O)
	$(NK_REQUIRE_POSIX_SHELL)
	@$(GPU_COHERENCE_MUTANT_FNS); nk_objdir=$(BUILD_DIR)/gpu_coherence_stencil_once_mutant_objects; \
	nk_mutant_objects SR_GPU_STENCIL_ONCE_MUTANT "$$nk_objdir" || exit 1; \
	for m in 1 2 3; do \
		case $$m in \
			1) kill="stencil-once\]: mesh: [1-9][0-9]* pixels differ from ge.c";; \
			2) kill="stencil-once\]: matrix fmt=[0-3]: [1-9][0-9]* pixels differ from ge.c";; \
			*) kill="stencil-once\]: depth leg 'GEQUAL, depth writes on' fmt=[13]: colour differs from ge.c in [1-9]";; \
		esac; \
		bin=$(BUILD_DIR)/gpu_coherence_stencil_once_mutant$$m.exe; \
		nk_mutant_link "$$bin" "$$nk_objdir" SR_GPU_STENCIL_ONCE_MUTANT=$$m || exit 1; \
		$$bin --dst-read snapshot --case stencil-once > $$bin.log 2>&1; result=$$?; \
		if test $$result -eq 77; then echo "stencil-once mutant $$m: SKIP (no Vulkan device)"; exit 77; fi; \
		if test $$result -eq 0; then cat $$bin.log; echo "stencil-once mutant $$m unexpectedly passed" >&2; exit 1; fi; \
		if ! grep -Eq "$$kill" $$bin.log; then cat $$bin.log; echo "stencil-once mutant $$m failed for another reason" >&2; exit 1; fi; \
		echo "gpu-stencil-once-mutants: mutant $$m killed ($$kill)"; \
	done

# gpu-logic-op-mutants — the logic-op case (#3285) must kill each SR_GPU_LOGIC_MUTANT in ge_gpu.c: 1 lets
# a logic-op batch's primitives share it where they meet (the second reads the destination from before
# the first), 2 keeps the fixed-function blend for a blended 8888 logic-op state (the blend then runs
# after the logic op: the blended cells differ), 3 hands psp.frag the operation with its lowest bit
# flipped, 4 runs the logic op in clear mode (the clear cells differ), and 5 leaves logic-op states out
# of batch_reads_dst (their batches read a stale destination copy), 6 draws the colour batch of a set of
# stencil passes without the logic op, 7 leaves the logic op out of the built-state template's key, so a
# cell reuses the state of the cell before it, and 8 draws the colour batch of a depth-blind pair
# without the logic op, all on the snapshot path. Each builds its own binary and
# must fail with its own message. Exit 77 (no Vulkan device: the snapshot path needs nothing more)
# prints a SKIP line and fails the target with status 77.
gpu-logic-op-mutants: shader-verify $(RT_GE_O)
	$(NK_REQUIRE_POSIX_SHELL)
	@$(GPU_COHERENCE_MUTANT_FNS); nk_objdir=$(BUILD_DIR)/gpu_coherence_logic_mutant_objects; \
	nk_mutant_objects SR_GPU_LOGIC_MUTANT "$$nk_objdir" || exit 1; \
	for m in 1 2 3 4 5 6 7 8; do \
		args="--dst-read snapshot --case logic-op"; \
		case $$m in \
			1) kill="logic-op\]: fmt=[0-3]: [1-9][0-9]* pixels differ from ge.c";; \
			2) kill="logic-op\]: fmt=3 cell=[0-9]+ \(op [0-9]+, variant 1\)";; \
			3) kill="logic-op\]: fmt=0: [1-9][0-9]* pixels differ from ge.c";; \
			4) kill="logic-op\]: fmt=0 cell=[0-9]+ \(op [0-9]+, variant 4\)";; \
			5) kill="logic-op\]: fmt=0: [1-9][0-9]* pixels differ from ge.c";; \
			7) kill="logic-op\]: fmt=0 cell=1 \(op 1, variant 0\)";; \
			6) kill="logic-op\]: fmt=0 depth cell=[0-9]+ \(op [0-9]+, variant ([6-9]|10|11)\)";; \
			*) kill="logic-op\]: fmt=0 depth cell=[0-9]+ \(op [0-9]+, variant [0-5]\)";; \
		esac; \
		bin=$(BUILD_DIR)/gpu_coherence_logic_mutant$$m.exe; \
		nk_mutant_link "$$bin" "$$nk_objdir" SR_GPU_LOGIC_MUTANT=$$m || exit 1; \
		$$bin $$args > $$bin.log 2>&1; result=$$?; \
		if test $$result -eq 77; then echo "logic-op mutant $$m: SKIP (no Vulkan device)"; exit 77; fi; \
		if test $$result -eq 0; then cat $$bin.log; echo "logic-op mutant $$m unexpectedly passed" >&2; exit 1; fi; \
		if ! grep -Eq "$$kill" $$bin.log; then cat $$bin.log; echo "logic-op mutant $$m failed for another reason" >&2; exit 1; fi; \
		echo "gpu-logic-op-mutants: mutant $$m killed ($$kill)"; \
	done

# gpu-special-mutants — the faults of a special pipeline's key (ge_gpu.c s_selftest_special_fault, special_key) that need another case than
# special-mixed, which plants the other ones itself: 1 leaves out that a render target is bound, 3 the highlight, 4 the edge clamp, 15 the
# render scale, 20 takes the authentic image's state in the host twin's pass, and 22 makes them without the title's cache, whose file would
# then hold nothing. `--special-fault` plants each into the selftest's own
# binary, and its case must fail with its own message. Exit 77 (no Vulkan device) prints a SKIP line and fails the target with status 77.
gpu-special-mutants: $(GPU_COHERENCE_BIN)
	$(NK_REQUIRE_POSIX_SHELL)
	@for m in 1 3 4 15 20 22; do \
		case $$m in \
			1) args="--case rtt-1x-reads"; kill="rtt-1x-reads\]: CLUT32 read: guest pixel";; \
			3) args="--case lighting"; kill="lighting/highlight-separate\]: FAIL";; \
			4) args="--scale 2 --case uv-edge-clamp"; kill="uv-edge-clamp/[a-z-]*\]: scale=2 device pixel";; \
			15) args="--scale 2 --case rtt-edge"; kill="rtt-edge\]: clamp linear: guest pixel";; \
			20) args="--twin 1 --case twin-scene"; kill="twin-scene\]: FAIL the shown gradient is not full colour";; \
			22) args="--pipeline-cache $(BUILD_DIR)/pipeline_cache_mutant --case special-cache"; kill="0 of [0-9]* pipelines were made with the title's cache";; \
		esac; \
		log=$(BUILD_DIR)/gpu_coherence_special_mutant$$m.log; \
		$(GPU_COHERENCE_BIN) --special 2 --special-fault $$m $$args > $$log 2>&1; result=$$?; \
		if test $$result -eq 77; then echo "special mutant $$m: SKIP (no Vulkan device)"; exit 77; fi; \
		if test $$result -eq 0; then cat $$log; echo "special mutant $$m unexpectedly passed" >&2; exit 1; fi; \
		if ! grep -Eq "$$kill" $$log; then cat $$log; echo "special mutant $$m failed for another reason" >&2; exit 1; fi; \
		echo "gpu-special-mutants: mutant $$m killed ($$kill)"; \
	done

# gpu-snapsync-selftest — production-path regression for the explicit guest-VRAM
# snapshot boundary. It proves ordinary presentation remains async, then verifies
# target-scoped synchronization closes the generation gap and rejects unsafe geometry. It runs
# again with the host twin (#2050) shown, at scales 1 and 2, so the Ace HUD mask stays keyed by
# the image the present showed.
# gpu-ace-selftest - Ace Mode's texture filtering (src/rt/ace.h) on a real device: SR_ACE asks for
# 16x before the device is made; through-mode draws keep the measured PSP sample points and get
# no anisotropic sampler, a transformed linear draw gets one, a nearest one does not. With it a
# slanted surface has to come out smoother, at 1x and in a second run at 2x: Mesa's software driver
# filters it only at 2x, where the shader leaves the footprint to the driver, and the run at 1x names
# that as a SKIP. Exit 77 (SKIP) without Vulkan or without anisotropic filtering.
gpu-ace-selftest: shader-verify $(RT_GE_O)
	$(NK_REQUIRE_POSIX_SHELL)
	$(CC) $(CFLAGS) -DSR_GPU_COHERENCE_SELFTEST -DSR_GPU_ACE_SELFTEST -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		-ffunction-sections -fdata-sections $(LDFLAGS) $(LD_GC_SECTIONS) \
		-o $(BUILD_DIR)/gpu_ace_selftest.exe \
		tests/native/gpu_coherence_selftest.c src/rt/ge_capture.c src/rt/ge_raster_ref.c $(RT_GE_O) src/rt/flight_recorder.c src/rt/perf.c \
		$(SDL3VK_SRCS) $(GEGPU_SRCS) $(LIBS)
	@for scale in 1 2; do rc=0; $(BUILD_DIR)/gpu_ace_selftest.exe --scale $$scale || rc=$$?; \
	if [ $$rc -eq 77 ]; then echo "SKIP gpu-ace-selftest scale $$scale (exit 77; the reason is printed above)"; \
	elif [ $$rc -ne 0 ]; then echo "FAIL gpu-ace-selftest scale $$scale (exit $$rc)"; exit $$rc; fi; done

# tex-scale-selftest - texture scaling's CPU side (src/rt/gpu_sdl3vk/tex_scale.h): the C port of
# xBRZ 1.9 (third_party/xbrz) against goldens from the pinned upstream C++ (xbrz_golden.cpp), the
# wrap and clamp borders, the job queue, the settings and the smart 2D classifier, and soft
# shadows' copy (exact texels of a synthetic disc, the interior and mass rules, the bounds) and
# their texture digest (RFC 4231 HMAC-SHA-256 vectors, then the match rule). No GPU; the
# worker threads need SDL3, so without it the recipe reports SKIP. NK_REQUIRE_SDL3=1 makes that
# SKIP a failure, for a job that installs SDL3: a build discovery that misses it must not pass.
NK_REQUIRE_SDL3 ?=
TEX_SCALE_SDL_READY := $(and $(filter-out none,$(SDL3_PROVIDER)),$(if $(strip $(SDL3_ERROR)),,yes))
tex-scale-selftest:
	$(NK_REQUIRE_POSIX_SHELL)
	@"$(PYTHON)" -c "from pathlib import Path; Path('$(BUILD_DIR)').mkdir(parents=True, exist_ok=True)"
	@if [ -z "$(TEX_SCALE_SDL_READY)" ] && [ "$(NK_REQUIRE_SDL3)" = 1 ]; then \
		echo "FAIL tex-scale-selftest (SDL3 not found by build discovery, but NK_REQUIRE_SDL3=1 requires it)"; exit 1; fi; \
	if [ -z "$(TEX_SCALE_SDL_READY)" ]; then echo "SKIP tex-scale-selftest (SDL3 not found by build discovery)"; exit 0; fi; \
	$(CC) $(CFLAGS) -O2 -ffunction-sections -fdata-sections $(LDFLAGS) $(LD_GC_SECTIONS) \
		-o $(BUILD_DIR)/tex_scale_selftest$(EXE_EXT) \
		src/rt/gpu_sdl3vk/tex_scale_selftest.c src/rt/gpu_sdl3vk/tex_scale.c third_party/xbrz/xbrz.c src/rt/vfpu_tables.c \
		$(LIBS) -lm && $(BUILD_DIR)/tex_scale_selftest$(EXE_EXT)

native-core-tests: tex-scale-selftest

# tex-mips-selftest - host-built mip chains' CPU side (src/rt/gpu_sdl3vk/tex_mips.h, contract 10.16):
# the level count, the linear-light box filter, alpha weighting, the colour-key fill and a texture
# with no alpha. No GPU and no SDL3. tex-mips-mutant builds it without the colour-key fill and passes
# only when the key-edge cell fails for that reason.
tex-mips-selftest:
	@"$(PYTHON)" -c "from pathlib import Path; Path('$(BUILD_DIR)').mkdir(parents=True, exist_ok=True)"
	$(CC) $(CFLAGS) -O2 -o $(BUILD_DIR)/tex_mips_selftest$(EXE_EXT) src/rt/gpu_sdl3vk/tex_mips_selftest.c -lm
	$(BUILD_DIR)/tex_mips_selftest$(EXE_EXT)

tex-mips-mutant:
	$(NK_REQUIRE_POSIX_SHELL)
	@"$(PYTHON)" -c "from pathlib import Path; Path('$(BUILD_DIR)').mkdir(parents=True, exist_ok=True)"
	$(CC) $(CFLAGS) -O2 -DNK_TEX_MIPS_MUTANT_NO_FILL -o $(BUILD_DIR)/tex_mips_mutant$(EXE_EXT) \
		src/rt/gpu_sdl3vk/tex_mips_selftest.c -lm
	@rc=0; out=$$($(BUILD_DIR)/tex_mips_mutant$(EXE_EXT) 2>&1) || rc=$$?; \
	if [ $$rc -ne 0 ] && printf '%s\n' "$$out" | grep -q "FAIL key edge texel .* the key's colour reached it"; then \
		echo "PASS tex-mips-mutant (the key-edge cell fails without the colour-key fill)"; \
	else printf '%s\n' "$$out"; echo "FAIL tex-mips-mutant (exit $$rc: the missing fill went unnoticed)"; exit 1; fi

native-core-tests: tex-mips-selftest tex-mips-mutant

# gpu-mips-selftest - host-built mip chains (mips=on) through ge_gpu.c's own hooks on a real Vulkan
# device, read at device resolution (tex_mips_gpu_selftest.inc): a minified single-level CLUT texture
# samples the chain, the level of detail follows the render scale (level 0 alone, pixel for pixel,
# from 2x), a second palette gets its own chain, a rewrite rebuilds it, contents seen before take
# their cached chain, a colour-keyed edge takes no key colour, through-mode, alpha-unused and
# color-tested draws keep level 0 (the color-tested one on the GPU, no fallback). It runs at render scales
# 4, 2 and 1, with 16x texture filtering, and once with mips off, where the minified cell must show
# level 0's aliasing and no chain may exist. Exit 77 (SKIP) without Vulkan.
GPU_MIPS_LINE := v1;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off
gpu_mips_run = rc=0; $(BUILD_DIR)/gpu_mips_selftest.exe $(1) || rc=$$?; \
	if [ $$rc -eq 77 ]; then echo "SKIP gpu-mips-selftest $(2) (exit 77; the reason is printed above)"; \
	elif [ $$rc -ne 0 ]; then echo "FAIL gpu-mips-selftest $(2) (exit $$rc)"; exit $$rc; fi
gpu-mips-selftest: shader-verify $(RT_GE_O)
	$(CC) $(CFLAGS) -DSR_GPU_COHERENCE_SELFTEST -DSR_GPU_MIPS_SELFTEST -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		-ffunction-sections -fdata-sections $(LDFLAGS) $(LD_GC_SECTIONS) \
		-o $(BUILD_DIR)/gpu_mips_selftest.exe \
		tests/native/gpu_coherence_selftest.c src/rt/ge_capture.c src/rt/ge_raster_ref.c $(RT_GE_O) src/rt/flight_recorder.c src/rt/perf.c \
		$(SDL3VK_SRCS) $(GEGPU_SRCS) $(LIBS)
	@$(call gpu_mips_run,--scale 4,scale 4)
	@$(call gpu_mips_run,--scale 2,scale 2)
	@$(call gpu_mips_run,--scale 1,scale 1)
	@$(call gpu_mips_run,--scale 1 --ace '$(GPU_MIPS_LINE);af=0;texscale=2',guest mips 1)
	@$(call gpu_mips_run,--scale 4 --ace '$(GPU_MIPS_LINE);af=0;texscale=2',guest mips 4)
	@$(call gpu_mips_run,--scale 4 --ace '$(GPU_MIPS_LINE);af=16;mips=on',scale 4 af 16)
	@$(call gpu_mips_run,--scale 4 --ace '$(GPU_MIPS_LINE);af=0',scale 4 mips off)

# gpu-mips-mutant - the selftest above built with SR_GPU_MIPS_MUTANT, each of which one cell must
# kill: 1 records the late build's layout barrier before any reservation begins a command buffer (the
# order that aborted a title in the Vulkan loader once a submit had closed s_cmd), 2 builds the chain
# at every decode instead of at the first bind it applies to (both the deferred cell), 3 gives an
# entry chain levels with the key off (the key-off cell, in a run without mips), 4 keys the budget
# window on host presents instead of guest flips (the budget-tx cell), 5 lets a color-tested draw bind
# a chain (the gates cell).
gpu-mips-mutant: shader-verify $(RT_GE_O)
	$(NK_REQUIRE_POSIX_SHELL)
	@for n in 1 2 3 4 5; do \
		args='--scale 4'; \
		case $$n in 1) want='Invalid commandBuffer';; 2) want='want no build for the through-mode draw (BAD)';; \
			3) want='[key off]: the image has chain levels'; args="--scale 4 --ace $(GPU_MIPS_LINE);af=0";; \
			4) want='gpu mips selftest [budget-texels]:';; 5) want='color test BAD';; esac; rc=0; \
		$(CC) $(CFLAGS) -DSR_GPU_COHERENCE_SELFTEST -DSR_GPU_MIPS_SELFTEST -DSR_GPU_MIPS_MUTANT=$$n \
			-DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" -ffunction-sections -fdata-sections $(LDFLAGS) $(LD_GC_SECTIONS) \
			-o $(BUILD_DIR)/gpu_mips_mutant_$$n.exe \
			tests/native/gpu_coherence_selftest.c src/rt/ge_capture.c src/rt/ge_raster_ref.c $(RT_GE_O) src/rt/flight_recorder.c src/rt/perf.c \
			$(SDL3VK_SRCS) $(GEGPU_SRCS) $(LIBS) || exit 1; \
		$(BUILD_DIR)/gpu_mips_mutant_$$n.exe $$args > $(BUILD_DIR)/gpu_mips_mutant_$$n.log 2>&1 || rc=$$?; \
		if [ $$rc -eq 77 ]; then echo "SKIP gpu-mips-mutant $$n (exit 77; the reason is printed above)"; \
		elif [ $$rc -eq 0 ]; then echo "FAIL gpu-mips-mutant $$n (the mutant passed: its cell is untested)"; exit 1; \
		elif ! grep -aqF "$$want" $(BUILD_DIR)/gpu_mips_mutant_$$n.log; then \
			cat $(BUILD_DIR)/gpu_mips_mutant_$$n.log; echo "FAIL gpu-mips-mutant $$n (exit $$rc, but not from its cell)"; exit 1; \
		else echo "PASS gpu-mips-mutant $$n (killed by its cell, exit $$rc)"; fi; \
	done

# glyph-recon-selftest - sharp game text's CPU side (src/rt/gpu_sdl3vk/glyph_recon.h, #2110) on
# synthetic glyphs only: the setting and its Ace gate, every source the rebuild refuses by name (VRAM,
# a 4-bit reversed buffer, a 24-bit buffer, a mip chain, render scale 1, formats with no usable
# coverage), the rectangle classifier, the rebuild at every factor for every accepted pixel format,
# and the downsample check against tampered and stale tiles. No GPU and no SDL3.
glyph-recon-selftest:
	@"$(PYTHON)" -c "from pathlib import Path; Path('$(BUILD_DIR)').mkdir(parents=True, exist_ok=True)"
	$(CC) $(CFLAGS) -O2 -ffunction-sections -fdata-sections $(LDFLAGS) $(LD_GC_SECTIONS) \
		-o $(BUILD_DIR)/glyph_recon_selftest$(EXE_EXT) \
		src/rt/gpu_sdl3vk/glyph_recon_selftest.c src/rt/gpu_sdl3vk/glyph_recon.c -lm
	$(BUILD_DIR)/glyph_recon_selftest$(EXE_EXT)

native-core-tests: glyph-recon-selftest glyph-recon-mutant

# glyph-recon-mutant - the selftest above built once per removed guard, each with a macro that
# generates a glyph_recon.c without that guard. A build passes only when the run fails and prints the
# named cell's FAIL line: the Ace gate, the VRAM refusal, the render scale 1 refusal, the mip chain
# refusal, the two buffer refusals, the downsample check, the colour check, the hard-edge check, the
# size check, a rebuild that steepens every block (a ribbed gradient), a rebuild that treats soft art as text
# (a two-texel ramp becomes two edges), a soft-art threshold of 1.0 (real text with strokes goes smooth), and a
# rebuild that does not keep each block's mean.
GLYPH_RECON_MUTANTS := \
	NO_ACE_GATE:"FAIL settings: glyphs=on with Ace Mode off" \
	ALLOW_VRAM:"FAIL refuse-vram: a page in VRAM is refused" \
	ALLOW_SCALE1:"FAIL refuse-scale: render scale 1 is refused" \
	ALLOW_MIP:"FAIL refuse-mip: a mip chain is refused" \
	ALLOW_BUFFERS:"FAIL refuse-reversed: a 4-bit reversed buffer is refused" \
	NO_DOWNSAMPLE_CHECK:"FAIL downsample: a tampered tile (a block blanked)" \
	NO_COLOUR_CHECK:"FAIL refuse-colour: two inked colours" \
	NO_HARD_EDGE_CHECK:"FAIL refuse-hard-edge: a bitmap font" \
	NO_SIZE_CHECK:"FAIL refuse-size: 3 texels wide" \
	NO_SMOOTH_MODE:"FAIL gradient: fade bar at factor 3" \
	NO_SOFT_RECT:"FAIL gradient: 2-texel fade at factor" \
	SOFT_RATIO_LOW:"FAIL text: only " \
	PLAIN_BICUBIC:"FAIL rebuild: 4444 glyph 0 at factor 2: downsample"
glyph-recon-mutant:
	$(NK_REQUIRE_POSIX_SHELL)
	@"$(PYTHON)" -c "from pathlib import Path; Path('$(BUILD_DIR)').mkdir(parents=True, exist_ok=True)"
	@for m in $(GLYPH_RECON_MUTANTS); do \
		name=$${m%%:*}; want=$${m#*:}; rc=0; \
		$(CC) $(CFLAGS) -O2 -DNK_GLYPH_MUTANT_$$name \
			-o $(BUILD_DIR)/glyph_recon_mutant_$$name$(EXE_EXT) \
			src/rt/gpu_sdl3vk/glyph_recon_selftest.c src/rt/gpu_sdl3vk/glyph_recon.c -lm || exit 1; \
		$(BUILD_DIR)/glyph_recon_mutant_$$name$(EXE_EXT) > $(BUILD_DIR)/glyph_recon_mutant_$$name.log 2>&1 || rc=$$?; \
		if [ $$rc -eq 0 ]; then echo "FAIL glyph-recon-mutant $$name (the mutant passed: the guard is untested)"; exit 1; \
		elif ! grep -q "$$want" $(BUILD_DIR)/glyph_recon_mutant_$$name.log; then \
			cat $(BUILD_DIR)/glyph_recon_mutant_$$name.log; \
			echo "FAIL glyph-recon-mutant $$name (exit $$rc, but not from the intended check)"; exit 1; \
		else echo "PASS glyph-recon-mutant $$name (killed by the intended check, exit $$rc)"; fi; \
	done

# pipeline-cache-selftest - the checks a Vulkan pipeline cache file passes before its data reaches
# the driver (src/rt/gpu_sdl3vk/pipeline_cache.h, #2149), with no GPU: another device, driver,
# cache UUID, shader set or schema, foreign, short, truncated, oversized and corrupt files, and the
# driver's own header, each refused with its reason; then the write-through-rename round trip.
pipeline-cache-selftest:
	@"$(PYTHON)" -c "from pathlib import Path; Path('$(BUILD_DIR)').mkdir(parents=True, exist_ok=True)"
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Isrc/rt -Isrc/core \
		-o $(BUILD_DIR)/pipeline_cache_selftest$(EXE_EXT) \
		src/rt/gpu_sdl3vk/pipeline_cache_selftest.c src/core/nk_shared_helpers.c \
		$(PLAYER_PLATFORM_SRC) $(PLAYER_PLATFORM_LIBS)
	$(BUILD_DIR)/pipeline_cache_selftest$(EXE_EXT) $(BUILD_DIR)/pipeline_cache_scratch

native-core-tests: pipeline-cache-selftest
# texrepl-selftest - texture replacement packs (src/rt/texrepl.h, #1880): PPSSPP's texture hashes
# against reference values, the pack's ini and file-name rules, every key form and mip chain PPSSPP
# reads, the wildcard lookup order, the palette identity, ZIP packs read in place (nk_zip.c and its
# inflater), malformed packs and archives refused whole, and the decoded-image budget. Synthetic
# packs written by the test; no GPU, no SDL, no game data. Once built, the same program measures a
# large synthetic pack: $(BUILD_DIR)/texrepl_selftest$(EXE_EXT) --bench 10000. Exit 77 is a Windows
# host that could not make a link a hostile case needs (a file symbolic link without Developer
# Mode): the SKIP is printed with the cases left out. On POSIX a link that cannot be made fails.
texrepl-selftest:
	$(NK_REQUIRE_POSIX_SHELL)
	@"$(PYTHON)" -c "from pathlib import Path; Path('$(BUILD_DIR)').mkdir(parents=True, exist_ok=True)"
	$(CC) -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/core -Isrc/rt -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		-DNK_SORT_COUNT_COMPARES -DNK_INFLATE_COUNT_BUILDS -DNK_TEXREPL_TEST_HOOKS tests/native/texrepl_selftest.c src/rt/texrepl.c src/rt/texrepl_dds.c src/core/nk_zip.c src/core/nk_psp_inflate.c \
		src/core/nk_shared_helpers.c \
		$(PLAYER_PLATFORM_SRC) $(PLAYER_PLATFORM_LIBS) \
		-o $(BUILD_DIR)/texrepl_selftest$(EXE_EXT)
	@rc=0; $(BUILD_DIR)/texrepl_selftest$(EXE_EXT) || rc=$$?; \
	if [ $$rc -eq 77 ]; then echo "SKIP texrepl-selftest link containment (exit 77; the hostile cases this host could not set up are printed above)"; \
	elif [ $$rc -ne 0 ]; then exit $$rc; fi

native-core-tests: texrepl-selftest

# texrepl-mutant - the selftest above built with NK_TEXREPL_MUTANT_NO_CLUTFORMAT_XOR, which leaves
# the CLUTFORMAT word out of a palette texture's identity. The palette identity cell must fail, and
# for that reason: its expected values were worked out from PPSSPP's formula, not from this code.
texrepl-mutant:
	$(NK_REQUIRE_POSIX_SHELL)
	@"$(PYTHON)" -c "from pathlib import Path; Path('$(BUILD_DIR)').mkdir(parents=True, exist_ok=True)"
	@$(CC) -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/core -Isrc/rt -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		-DNK_SORT_COUNT_COMPARES -DNK_INFLATE_COUNT_BUILDS -DNK_TEXREPL_TEST_HOOKS -DNK_TEXREPL_MUTANT_NO_CLUTFORMAT_XOR tests/native/texrepl_selftest.c src/rt/texrepl.c src/rt/texrepl_dds.c \
		src/core/nk_zip.c src/core/nk_psp_inflate.c src/core/nk_shared_helpers.c $(PLAYER_PLATFORM_SRC) \
		$(PLAYER_PLATFORM_LIBS) -o $(BUILD_DIR)/texrepl_mutant$(EXE_EXT)
	@rc=0; $(BUILD_DIR)/texrepl_mutant$(EXE_EXT) > $(BUILD_DIR)/texrepl_mutant.log 2>&1 || rc=$$?; \
	cat $(BUILD_DIR)/texrepl_mutant.log; \
	if [ $$rc -eq 0 ]; then echo "FAIL texrepl-mutant (the mutant passed: the palette identity is untested)"; exit 1; \
	elif ! grep -q "palette identity" $(BUILD_DIR)/texrepl_mutant.log; then \
		echo "FAIL texrepl-mutant (exit $$rc, but not from the palette identity check)"; exit 1; \
	else echo "PASS texrepl-mutant (killed by the palette identity check, exit $$rc)"; fi

# tex-scale-gate-mutant - the selftest above built with NK_TEX_SCALE_MUTANT_NO_ACE_GATE, which lets
# an authentic start take a texscale and smart2d request. It passes only when the settings cell fails
# for that reason, so the Ace gate is under test (contract section 11.2, item 1).
tex-scale-gate-mutant:
	$(NK_REQUIRE_POSIX_SHELL)
	@"$(PYTHON)" -c "from pathlib import Path; Path('$(BUILD_DIR)').mkdir(parents=True, exist_ok=True)"
	@if [ -z "$(TEX_SCALE_SDL_READY)" ]; then echo "SKIP tex-scale-gate-mutant (SDL3 not found by build discovery)"; exit 0; fi; \
	$(CC) $(CFLAGS) -O2 -ffunction-sections -fdata-sections $(LDFLAGS) $(LD_GC_SECTIONS) -DNK_TEX_SCALE_MUTANT_NO_ACE_GATE \
		-o $(BUILD_DIR)/tex_scale_gate_mutant$(EXE_EXT) \
		src/rt/gpu_sdl3vk/tex_scale_selftest.c src/rt/gpu_sdl3vk/tex_scale.c third_party/xbrz/xbrz.c src/rt/vfpu_tables.c \
		$(LIBS) -lm || exit 1; \
	rc=0; $(BUILD_DIR)/tex_scale_gate_mutant$(EXE_EXT) > $(BUILD_DIR)/tex_scale_gate_mutant.log 2>&1 || rc=$$?; \
	if [ $$rc -eq 0 ]; then echo "FAIL tex-scale-gate-mutant (the mutant passed: the Ace gate is untested)"; exit 1; \
	elif ! grep -q "FAIL settings: texscale=4 smart2d=on with Ace Mode off" $(BUILD_DIR)/tex_scale_gate_mutant.log; then \
		cat $(BUILD_DIR)/tex_scale_gate_mutant.log; echo "FAIL tex-scale-gate-mutant (exit $$rc, but not from the gate check)"; exit 1; \
	else grep "FAIL settings" $(BUILD_DIR)/tex_scale_gate_mutant.log; echo "PASS tex-scale-gate-mutant (killed by the gate check, exit $$rc)"; fi

# gpu-texscale-selftest - texture scaling and the smart 2D filter on the Vulkan GE renderer's
# production path (src/rt/gpu_sdl3vk/tex_scale_gpu_selftest.inc), at render scales 1 and 4: the
# xBRZ copy is drawn on its own lattice, an unfinished scale draws unscaled, a rewritten or
# re-paletted texture is rescaled and its old copy never drawn, render targets are never scaled,
# guest VRAM is untouched, and a 1:1 sprite samples nearest. It runs again with the host twin (#2050):
# `--twin native` checks every twin against its image pixel for pixel, so the copies, their factor and
# the 1:1 swap reach the twin pass, and `--twin 1` checks that every twin keeps in step. Exit 77 (SKIP)
# without Vulkan.
GPU_TEXSCALE_BUILD = $(CC) $(CFLAGS) -DSR_GPU_COHERENCE_SELFTEST -DSR_GPU_TEXSCALE_SELFTEST \
		-DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" -ffunction-sections -fdata-sections $(LDFLAGS) $(LD_GC_SECTIONS) \
		tests/native/gpu_coherence_selftest.c src/rt/ge_capture.c src/rt/ge_raster_ref.c $(RT_GE_O) src/rt/flight_recorder.c src/rt/perf.c \
		$(SDL3VK_SRCS) $(GEGPU_SRCS) $(LIBS)
gpu-texscale-selftest: shader-verify $(RT_GE_O)
	$(NK_REQUIRE_POSIX_SHELL)
	$(GPU_TEXSCALE_BUILD) -o $(BUILD_DIR)/gpu_texscale_selftest.exe
	@for args in "--scale 1" "--scale 4" "--scale 2 --tex-scale 4" "--twin native --scale 1" "--twin native --scale 4" \
		"--twin native --scale 2 --tex-scale 4" "--twin 1 --scale 4" "--repl-only --scale 1"; do \
		rc=0; $(BUILD_DIR)/gpu_texscale_selftest.exe $$args || rc=$$?; \
		if [ $$rc -eq 77 ]; then echo "SKIP gpu-texscale-selftest $$args (exit 77; the reason is printed above)"; \
		elif [ $$rc -ne 0 ]; then echo "FAIL gpu-texscale-selftest $$args (exit $$rc)"; exit $$rc; fi; \
	done

# gpu-texrepl-mutant - the selftest above built twice, each time with a change that must fail the
# replace cells for the intended reason: NK_TEXREPL_MUTANT_NO_LOOKUP, a stub whose texture lookup
# never finds the pack (the listed texture is then drawn as the game made it), and
# NK_TEXREPL_MUTANT_NO_CLUTFORMAT_XOR, a palette identity without the CLUTFORMAT word (the CLUT8
# texture a PPSSPP-named file lists is then never found).
gpu-texrepl-mutant: shader-verify $(RT_GE_O)
	$(NK_REQUIRE_POSIX_SHELL)
	$(GPU_TEXSCALE_BUILD) -DNK_TEXREPL_MUTANT_NO_LOOKUP -o $(BUILD_DIR)/gpu_texrepl_mutant_lookup.exe
	$(GPU_TEXSCALE_BUILD) -DNK_TEXREPL_MUTANT_NO_CLUTFORMAT_XOR -o $(BUILD_DIR)/gpu_texrepl_mutant_xor.exe
	@for m in lookup:"FAIL replace: the first draw of a listed texture is not its replacement" \
		xor:"FAIL replace-palette: a CLUT8 texture a PPSSPP-named file lists is not drawn from the pack"; do \
		name=$${m%%:*}; want=$${m#*:}; rc=0; \
		$(BUILD_DIR)/gpu_texrepl_mutant_$$name.exe > $(BUILD_DIR)/gpu_texrepl_mutant_$$name.log 2>&1 || rc=$$?; \
		cat $(BUILD_DIR)/gpu_texrepl_mutant_$$name.log; \
		if [ $$rc -eq 77 ]; then echo "SKIP gpu-texscale gpu-texrepl-mutant $$name (exit 77; the reason is printed above)"; \
		elif [ $$rc -eq 0 ]; then echo "FAIL gpu-texrepl-mutant $$name (the mutant passed: the replace cells are untested)"; exit 1; \
		elif ! grep -q "$$want" $(BUILD_DIR)/gpu_texrepl_mutant_$$name.log; then \
			echo "FAIL gpu-texrepl-mutant $$name (exit $$rc, but not from the intended check)"; exit 1; \
		else echo "PASS gpu-texrepl-mutant $$name (killed by the intended check, exit $$rc)"; fi; \
	done

# gpu-texscale-mutant - the selftest above built with NK_TEX_SCALE_MUTANT_SKIP_CONTENT_CHECK, which
# binds a scaled copy without its state, serial and hash checks, so without checking that it was
# made from the texture's current content. The rewrite cell must fail, and for that reason: the
# build passes only when the run fails and prints that the stale copy was drawn.
gpu-texscale-mutant: shader-verify $(RT_GE_O)
	$(NK_REQUIRE_POSIX_SHELL)
	$(GPU_TEXSCALE_BUILD) -DNK_TEX_SCALE_MUTANT_SKIP_CONTENT_CHECK -o $(BUILD_DIR)/gpu_texscale_mutant.exe
	@rc=0; $(BUILD_DIR)/gpu_texscale_mutant.exe > $(BUILD_DIR)/gpu_texscale_mutant.log 2>&1 || rc=$$?; \
	cat $(BUILD_DIR)/gpu_texscale_mutant.log; \
	if [ $$rc -eq 77 ]; then echo "SKIP gpu-texscale-mutant (exit 77; the reason is printed above)"; \
	elif [ $$rc -eq 0 ]; then echo "FAIL gpu-texscale-mutant (the mutant passed: the hash check is untested)"; exit 1; \
	elif ! grep -q "FAIL rewrite: stale scaled copy" $(BUILD_DIR)/gpu_texscale_mutant.log; then \
		echo "FAIL gpu-texscale-mutant (exit $$rc, but not from the stale-copy check)"; exit 1; \
	else echo "PASS gpu-texscale-mutant (killed by the stale-copy check, exit $$rc)"; fi
	@$(MAKE) --no-print-directory texrepl-mutant gpu-texrepl-mutant gpu-glyph-selftest gpu-glyph-mutant

# gpu-glyph-selftest - sharp game text (glyph_recon.h, glyph_gpu.inc, #2110) on the Vulkan GE renderer's
# production path, at render scales 2, 3, 4 and 8 (the renderer's most): a 1:1 sprite over a glyph cell draws the rebuilt tile
# and nothing beside it changes it; a page in VRAM, a hard-edged or two-colour page, a magnified sprite
# and a too-small or off-page rectangle draw exactly as without the feature and make no image; fade bars of
# one colour (shallow, steep, four texels, two) draw without a ribbed row; a rewritten page draws its
# new tile, never the old, also when the rewrite misses the bytes the cache's content hash samples; more new rectangles than the per-present count are rebuilt over two presents;
# no guest byte changes. At render scale 1 the setting is idle. The key off is byte-identical: one scene drawn
# in an Ace run whose line has no glyphs key and in one with glyphs=off rebuilds and decodes nothing and has one
# picture hash; with glyphs=on it draws rebuilt glyphs and another hash, so the hash can tell. An authentic run rebuilds
# nothing either; above 1x its picture is another, because Ace filters finer there (ge_gpu.c psp_exact). At 1x an Ace run
# with every option off must draw the authentic run's picture, bit for bit. In an Ace run with the key off (`--glyphs off`) the sharp cell must fail, which shows it is
# not vacuous. Exit 77 (SKIP) without Vulkan.
GPU_GLYPH_BUILD = $(CC) $(CFLAGS) -DSR_GPU_COHERENCE_SELFTEST -DSR_GPU_TEXSCALE_SELFTEST -DSR_GPU_GLYPH_SELFTEST \
		-DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" -ffunction-sections -fdata-sections $(LDFLAGS) $(LD_GC_SECTIONS) \
		tests/native/gpu_coherence_selftest.c src/rt/ge_capture.c src/rt/ge_raster_ref.c $(RT_GE_O) src/rt/flight_recorder.c src/rt/perf.c \
		$(SDL3VK_SRCS) $(GEGPU_SRCS) $(LIBS)
gpu-glyph-selftest: shader-verify $(RT_GE_O)
	$(NK_REQUIRE_POSIX_SHELL)
	$(GPU_GLYPH_BUILD) -o $(BUILD_DIR)/gpu_glyph_selftest.exe
	@for args in "--scale 4" "--scale 2" "--scale 3" "--scale 8" "--scale 1"; do \
		rc=0; $(BUILD_DIR)/gpu_glyph_selftest.exe $$args || rc=$$?; \
		if [ $$rc -eq 77 ]; then echo "SKIP gpu-texscale gpu-glyph-selftest $$args (exit 77; the reason is printed above)"; exit 0; \
		elif [ $$rc -ne 0 ]; then echo "FAIL gpu-glyph-selftest $$args (exit $$rc)"; exit $$rc; fi; \
	done
	@rc=0; $(BUILD_DIR)/gpu_glyph_selftest.exe --glyphs off --scale 4 > $(BUILD_DIR)/gpu_glyph_off.log 2>&1 || rc=$$?; \
	if [ $$rc -eq 77 ]; then echo "SKIP gpu-texscale gpu-glyph-selftest --glyphs off (exit 77; the reason is printed above)"; exit 0; \
	elif [ $$rc -eq 0 ]; then echo "FAIL gpu-glyph-selftest --glyphs off (the sharp cell passes without the feature: it is vacuous)"; exit 1; \
	elif ! grep -aq "FAIL sharp: " $(BUILD_DIR)/gpu_glyph_off.log; then cat $(BUILD_DIR)/gpu_glyph_off.log; echo "FAIL gpu-glyph-selftest --glyphs off (exit $$rc, but not from the sharp cell)"; exit 1; \
	else grep -a "FAIL sharp: " $(BUILD_DIR)/gpu_glyph_off.log; echo "PASS gpu-glyph-selftest --glyphs off (the sharp cell fails without the feature, exit $$rc)"; fi
	@for run in "authentic:--authentic" "absent:--scene-hash --glyphs absent" "off:--scene-hash --glyphs off" "on:--scene-hash --glyphs on"; do \
		name=$${run%%:*}; args=$${run#*:}; rc=0; \
		$(BUILD_DIR)/gpu_glyph_selftest.exe $$args --scale 4 > $(BUILD_DIR)/gpu_glyph_scene_$$name.log 2>&1 || rc=$$?; \
		if [ $$rc -eq 77 ]; then echo "SKIP gpu-texscale gpu-glyph-selftest scene $$name (exit 77; the reason is printed above)"; exit 0; \
		elif [ $$rc -ne 0 ]; then cat $(BUILD_DIR)/gpu_glyph_scene_$$name.log; echo "FAIL gpu-glyph-selftest scene $$name (exit $$rc)"; exit $$rc; fi; \
	done; \
	h() { grep -a '^GLYPH-SCENE-HASH ' $(BUILD_DIR)/gpu_glyph_scene_$$1.log; }; \
	a=$$(h authentic); b=$$(h absent); c=$$(h off); d=$$(h on); \
	if [ -z "$$a" ] || [ -z "$$b" ] || [ "$$b" != "$$c" ]; then echo "FAIL gpu-glyph-selftest key-off: the picture differs (no key '$$b', glyphs=off '$$c'; authentic '$$a')"; exit 1; fi; \
	if [ -z "$$d" ] || [ "$$d" = "$$b" ]; then echo "FAIL gpu-glyph-selftest key-on: glyphs=on draws the same picture ('$$d'): the hash cannot see the feature"; exit 1; fi; \
	echo "PASS gpu-glyph-selftest key-off: the same picture with no glyphs key and with glyphs=off ($$b); glyphs=on differs ($$d)"
	@for run in "authentic:--authentic" "absent:--scene-hash --glyphs absent"; do \
		name=$${run%%:*}; args=$${run#*:}; rc=0; \
		$(BUILD_DIR)/gpu_glyph_selftest.exe $$args --scale 1 > $(BUILD_DIR)/gpu_glyph_scene1_$$name.log 2>&1 || rc=$$?; \
		if [ $$rc -eq 77 ]; then echo "SKIP gpu-texscale gpu-glyph-selftest scene $$name at 1x (exit 77; the reason is printed above)"; exit 0; \
		elif [ $$rc -ne 0 ]; then cat $(BUILD_DIR)/gpu_glyph_scene1_$$name.log; echo "FAIL gpu-glyph-selftest scene $$name at 1x (exit $$rc)"; exit $$rc; fi; \
	done; \
	h() { grep -a '^GLYPH-SCENE-HASH ' $(BUILD_DIR)/gpu_glyph_scene1_$$1.log; }; \
	a=$$(h authentic); b=$$(h absent); \
	if [ -z "$$a" ] || [ "$$a" != "$$b" ]; then echo "FAIL gpu-glyph-selftest all off at 1x: an Ace run with every option off draws another picture ('$$b') than an authentic one ('$$a')"; exit 1; fi; \
	echo "PASS gpu-glyph-selftest all off at 1x: an Ace run with every option off draws an authentic run's picture ($$a)"

# gpu-glyph-mutant - the selftest above built with one guard removed per build, each of which must fail
# the cell that names it: no entry-content check on a bound tile (rewrite), tiles keyed on the cache's sampled
# content hash instead of its generation (rewrite-gap), no per-present count (cap), no
# VRAM refusal, no hard-edge check, no colour check (refuse), and a renderer that ignores the line's glyphs key
# (key-off). The unit's own Ace gate is glyph-recon-mutant's NO_ACE_GATE: an authentic run has no line to carry
# the key, so the renderer cannot ask for the feature there.
GPU_GLYPH_MUTANTS := \
	NK_GLYPH_GPU_MUTANT_NO_HASH_CHECK@--scale,4@"FAIL rewrite:" \
	NK_GLYPH_GPU_MUTANT_KEY_ON_HASH@--scale,4@"FAIL rewrite-gap:" \
	NK_GLYPH_GPU_MUTANT_NO_CAP@--scale,4@"FAIL cap:" \
	NK_GLYPH_MUTANT_ALLOW_VRAM@--scale,4@"FAIL refuse: a page in VRAM" \
	NK_GLYPH_MUTANT_NO_HARD_EDGE_CHECK@--scale,4@"FAIL refuse: a hard-edged page" \
	NK_GLYPH_MUTANT_NO_COLOUR_CHECK@--scale,4@"FAIL refuse: a two-colour page" \
	NK_GLYPH_GPU_MUTANT_IGNORE_KEY@--scene-hash,--glyphs,absent,--scale,4@"FAIL key-off:"
gpu-glyph-mutant: shader-verify $(RT_GE_O)
	$(NK_REQUIRE_POSIX_SHELL)
	@for m in $(GPU_GLYPH_MUTANTS); do \
		macro=$${m%%@*}; rest=$${m#*@}; args=$$(echo "$${rest%%@*}" | tr ',' ' '); want=$${rest#*@}; rc=0; \
		$(GPU_GLYPH_BUILD) -D$$macro -o $(BUILD_DIR)/gpu_glyph_mutant_$$macro.exe || exit 1; \
		$(BUILD_DIR)/gpu_glyph_mutant_$$macro.exe $$args > $(BUILD_DIR)/gpu_glyph_mutant_$$macro.log 2>&1 || rc=$$?; \
		if [ $$rc -eq 77 ]; then echo "SKIP gpu-texscale gpu-glyph-mutant $$macro (exit 77; the reason is printed above)"; \
		elif [ $$rc -eq 0 ]; then echo "FAIL gpu-glyph-mutant $$macro (the mutant passed: the guard is untested)"; exit 1; \
		elif ! grep -aq "$$want" $(BUILD_DIR)/gpu_glyph_mutant_$$macro.log; then \
			cat $(BUILD_DIR)/gpu_glyph_mutant_$$macro.log; echo "FAIL gpu-glyph-mutant $$macro (exit $$rc, but not from the intended check)"; exit 1; \
		else echo "PASS gpu-glyph-mutant $$macro (killed by the intended check, exit $$rc)"; fi; \
	done

gpu-snapsync-selftest: shader-verify $(RT_GE_O)
	$(CC) $(CFLAGS) -DSR_GPU_COHERENCE_SELFTEST -DSR_GPU_SNAPSHOT_SYNC_SELFTEST -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		-ffunction-sections -fdata-sections $(LDFLAGS) $(LD_GC_SECTIONS) \
		-o $(BUILD_DIR)/gpu_snapsync_selftest.exe \
		tests/native/gpu_coherence_selftest.c src/rt/ge_capture.c src/rt/ge_raster_ref.c $(RT_GE_O) src/rt/flight_recorder.c src/rt/perf.c \
		$(SDL3VK_SRCS) $(GEGPU_SRCS) $(LIBS)
	$(BUILD_DIR)/gpu_snapsync_selftest.exe
	$(BUILD_DIR)/gpu_snapsync_selftest.exe --twin 1
	$(BUILD_DIR)/gpu_snapsync_selftest.exe --twin 1 --scale 2

# gpu-capture-selftest — deterministic present-source capture regression (issue #57): the
# production present path is armed and driven with synthetic pixels; the published P6 PPMs
# are byte-checked (header, channel order, row pitch, no trailing bytes). Exit 77 = SKIP
# when Vulkan or the validation layer is unavailable. SR_VIDEOREC_SELFTEST opens the recorder's
# test seams for the cell that records through the FSR 1 upscaler (#2138).
GPU_CAPTURE_BIN := $(BUILD_DIR)/gpu_capture_selftest.exe

$(GPU_CAPTURE_BIN): shader-verify
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		-DSR_VIDEOREC_SELFTEST -DSR_WINDOW_SELFTEST $(RT_NK_UI_FLAGS) \
		$(LDFLAGS) $(LD_GC_SECTIONS) -o $(GPU_CAPTURE_BIN) \
		tests/native/gpu_capture_selftest.c src/rt/perf.c \
		$(if $(filter yes,$(SDL3_TTF_AVAILABLE)),$(filter-out src/ui/backend/nk_ui_vk.c,$(RT_NK_UI_SRCS))) \
		$(SDL3VK_SRCS) $(LIBS)

# The present-fault legs gpu-capture-selftest runs after its default run: unclassified and
# device-lost turn the renderer terminal; surface-lost replaces the window's surface and goes on
# (#360). gpu-selftest-status runs the same legs, so the manager's gate covers them too.
GPU_CAPTURE_TERMINAL_CASES := surface-lost unclassified device-lost

gpu-capture-selftest: $(GPU_CAPTURE_BIN)
	$(NK_REQUIRE_POSIX_SHELL)
	$(GPU_CAPTURE_BIN)
	SR_GPU_CAPTURE_TERMINAL_CASE=surface-lost $(GPU_CAPTURE_BIN)
	SR_GPU_CAPTURE_TERMINAL_CASE=unclassified $(GPU_CAPTURE_BIN)
	SR_GPU_CAPTURE_TERMINAL_CASE=device-lost $(GPU_CAPTURE_BIN)

# gpu-selftest-status — outcome-preserving status seam for the GPU selftest binaries.
# A failing recipe always leaves Make with its own generic status, so a child SKIP
# (exit 77, "Vulkan or the validation layer unavailable") cannot travel out through a
# Make exit code and would be misread as a failure. This target therefore prints one
# machine-readable line per binary and leg:
#
#     GPU_SELFTEST_RESULT <name>[:<leg>] PASS|SKIP|FAIL <exit-code>
#
# A binary named gpu_capture_selftest.exe also runs each GPU_CAPTURE_TERMINAL_CASES leg
# (as gpu-capture-selftest does), reported as gpu_capture_selftest.exe:<case>, so the
# manager's gpu-capture-selftest gate covers its terminal-fault handling as well.
# and exits nonzero only when a binary ran and failed for a real reason, so a build
# failure and an executed semantic failure stay failures while a runtime SKIP stays a
# SKIP. GPU_SELFTEST_BINS/GPU_SELFTEST_PREREQS are overridable so the status logic can
# be exercised with synthetic children on hosts without Vulkan.
GPU_SELFTEST_BINS ?= $(GPU_COHERENCE_BIN) $(GPU_CAPTURE_BIN)
GPU_SELFTEST_PREREQS ?= $(GPU_COHERENCE_BIN) $(GPU_CAPTURE_BIN)

gpu-selftest-status: $(GPU_SELFTEST_PREREQS)
	$(NK_REQUIRE_POSIX_SHELL)
	@status=0; \
	for sr_bin in $(GPU_SELFTEST_BINS); do \
	  sr_base=`basename $$sr_bin`; \
	  sr_legs=default; \
	  if [ "$$sr_base" = "$(notdir $(GPU_CAPTURE_BIN))" ]; then \
	    sr_legs="default $(GPU_CAPTURE_TERMINAL_CASES)"; \
	  fi; \
	  for sr_leg in $$sr_legs; do \
	    sr_rc=0; \
	    if [ "$$sr_leg" = default ]; then \
	      sr_name=$$sr_base; \
	      "$$sr_bin" || sr_rc=$$?; \
	    else \
	      sr_name=$$sr_base:$$sr_leg; \
	      SR_GPU_CAPTURE_TERMINAL_CASE=$$sr_leg "$$sr_bin" || sr_rc=$$?; \
	    fi; \
	    case $$sr_rc in \
	      0) sr_verdict=PASS ;; \
	      77) sr_verdict=SKIP ;; \
	      *) sr_verdict=FAIL; status=1 ;; \
	    esac; \
	    echo "GPU_SELFTEST_RESULT $$sr_name $$sr_verdict $$sr_rc"; \
	  done; \
	done; \
	exit $$status

# Standalone seconds-scale GE fixture replay. Fixtures are private game-derived inputs and
# stay ignored; this target builds only the generic reader/rasterizer/backend executable.
ge-replay: shader-verify $(RT_GE_O)
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections $(LDFLAGS) $(LD_GC_SECTIONS) \
		-o $(BUILD_DIR)/ge_replay.exe \
		src/rt/ge_replay.c src/rt/ge_capture.c src/rt/ge_thread.c $(RT_GE_O) src/rt/flight_recorder.c src/rt/perf.c \
		$(SDL3VK_SRCS) $(GEGPU_SRCS) $(LIBS)

# ge-thread-replay-selftest — ge_replay --ge-thread (#4276) on every generated capture (no game
# data): each one replayed on one thread and then with its lists on the GE thread must run the same
# runs and leave the same frame and the same 2 MiB of VRAM, through the software GE and then
# through the Vulkan backend, which records and submits on the GE thread and is reset, read back
# and shut down on the main one. The Vulkan half is a SKIP (GE_FBD_SKIP_STATUS) without a device.
# hle-thread-selftest proves the order of what the guest sees; this proves the pictures.
GE_THREAD_REPLAY_DIR = $(BUILD_DIR)/ge_thread_replay
GE_THREAD_REPLAY_KINDS = basic overlap wide past narrow empty many deep stall
ge-thread-replay-selftest: ge-replay
	$(NK_REQUIRE_POSIX_SHELL)
	@"$(PYTHON)" -c "from pathlib import Path; Path('$(GE_THREAD_REPLAY_DIR)').mkdir(parents=True, exist_ok=True)"
	@for kind in $(GE_THREAD_REPLAY_KINDS); do \
		$(BUILD_DIR)/ge_replay.exe --write-synthetic $(GE_THREAD_REPLAY_DIR)/$$kind.ngef $$kind > /dev/null || exit 1; done
	@for backend in software vulkan; do \
		for kind in $(GE_THREAD_REPLAY_KINDS); do \
			for side in one two; do \
				out=$(GE_THREAD_REPLAY_DIR)/$$kind-$$backend-$$side; result=0; \
				if test $$side = two; then thread=--ge-thread; else thread=; fi; \
				$(BUILD_DIR)/ge_replay.exe $(GE_THREAD_REPLAY_DIR)/$$kind.ngef --backend $$backend --repeat 3 --runs $$thread \
					--output $$out.ppm --vram $$out.vram > $$out.log 2>&1 || result=$$?; \
				if test $$result -eq 2 && test $$backend = vulkan && grep -Fq "Vulkan initialization failed" $$out.log; then \
					cat $$out.log; echo "SKIP ge-thread-replay-selftest vulkan (no Vulkan device); the software half passed"; exit $(GE_FBD_SKIP_STATUS); fi; \
				if test $$result -ne 0; then \
					cat $$out.log; echo "FAIL ge-thread-replay-selftest: $$kind did not replay on $$backend (side $$side, exit $$result)" >&2; exit 1; fi; \
				grep -E '^GE_REPLAY_(RUN|STALLED) ' $$out.log > $$out.facts; \
			done; \
			base=$(GE_THREAD_REPLAY_DIR)/$$kind-$$backend; \
			if ! cmp $$base-one.facts $$base-two.facts || ! cmp $$base-one.ppm $$base-two.ppm || \
			   ! cmp $$base-one.vram $$base-two.vram; then \
				echo "FAIL ge-thread-replay-selftest: $$kind differs on $$backend with its lists on the GE thread" >&2; exit 1; fi; \
		done; \
		echo "ge-thread-replay-selftest: $(words $(GE_THREAD_REPLAY_KINDS)) captures leave the same runs, frame and VRAM on $$backend"; \
	done

# ge-first-bad-draw-selftest — ge_replay --first-bad-draw (#2141) on a generated capture (no game
# data): the comparison rules without a GPU, NO_DIFFERENCE from the unchanged backend, then each
# executed SR_GE_FBD_MUTANT (1: a blend draw 3 does not have, 2: draw 3's depth writes off) builds
# its own binary and must be named as draw 3 in linear and bisect mode, mutant 2 in depth alone.
# Last, the "overlap" capture: one PRIM of two overlapping 50% blends on 5650 (#2109). On the
# snapshot destination-read path every primitive of the shader-blend batch reads one pre-batch
# copy of the target, a known difference no mutant made: it must be found as draw 1, its 100x100
# overlap and nothing else. On the interlock path the capture must be NO_DIFFERENCE; a device
# without the interlock refuses that path (sdl3vk prints the reason) and the leg is a SKIP.
# The wide capture (a 512 scissor on a 512 stride) must compare clean, and so must the narrow one
# (a 480 scissor on a 256 stride reaches row 272, #6300). A scissor past 512 columns
# (the past capture: x2 600 on a 512 stride), 33 targets
# (one past the limit) and a stride past 1024 are INCOMPLETE (exit 5), and a capture with no
# draw is NO_DRAWS (exit 6); none is ever NO_DIFFERENCE.
# Before any of that, and with no Vulkan device: the stall capture (#3476), a list the runtime's
# own capture recorded stopping at a stall address, going on when the address moved and left
# stalled in front of stale words. Each replay must run the same two runs (14 and 2 command
# words), name the list as still stalled, log nothing from the stale words and write the frame
# the live GE drew: twice in separate processes and once as the third pass of --repeat 3. The
# same capture must then compare as NO_DIFFERENCE with its 4 draws.
# Four edited copies of the stall and synthetic captures pin each part of the run records
# (#3563), also with no Vulkan device: a run the scheduler stopped short of a later stall address
# stops where it stopped and is named run-stopped-at-capture-end; a run that reached its END
# stays off the stalled list; a run with nothing recorded that does not reach END fails as did
# not terminate; and a run resumed inside a CALLed list returns through the call stack the
# earlier run left, so a replay that started it afresh would stop at an empty-stack RET.
# Exit 77 (no Vulkan device) is a SKIP, as for gpu-coherence-selftest (GE_FBD_SKIP_STATUS).
GE_FBD_DIR = $(BUILD_DIR)/ge_first_bad_draw
# The exit status of a skip: 77 run alone, which fails the target. gpu-coherence-selftest passes
# 0, so these legs print SKIP lines there instead; a host with no Vulkan device never reaches
# them, because the selftest's first leg has already failed the target with status 77.
GE_FBD_SKIP_STATUS ?= 77
ge-first-bad-draw-selftest: ge-replay
	$(NK_REQUIRE_POSIX_SHELL)
	@"$(PYTHON)" -c "from pathlib import Path; Path('$(GE_FBD_DIR)').mkdir(parents=True, exist_ok=True)"
	@$(BUILD_DIR)/ge_replay.exe --fbd-self-check
	@$(BUILD_DIR)/ge_replay.exe --write-synthetic $(GE_FBD_DIR)/stall.ngef stall
	@for n in 1 2 3; do \
		log=$(GE_FBD_DIR)/stall-$$n.log; result=0; repeat=1; if test $$n -eq 3; then repeat=3; fi; \
		$(BUILD_DIR)/ge_replay.exe $(GE_FBD_DIR)/stall.ngef --runs --repeat $$repeat \
			--output $(GE_FBD_DIR)/stall-$$n.ppm > $$log 2>&1 || result=$$?; \
		if test $$result -ne 0 || test "$$(grep -c '^GE_REPLAY_RUN ' $$log)" -ne 2 || \
		   ! grep -Fq "GE_REPLAY_RUN list=0 addr=0x08800000 resume=0 stall=0x08800038 end=0x08800038 commands=14" $$log || \
		   ! grep -Fq "GE_REPLAY_RUN list=1 addr=0x08800038 resume=1 stall=0x08800040 end=0x08800040 commands=2" $$log || \
		   ! grep -Fq "GE_REPLAY_STALLED list=1 start=0x08800038 addr=0x08800040 stall=0x08800040 reason=stall-address-not-moved" $$log || \
		   grep -Eq "unhandled command|out-of-range|did not terminate" $$log; then \
			cat $$log; echo "FAIL ge-first-bad-draw-selftest: the stalled list was not replayed run by run to its stall address (replay $$n)" >&2; exit 1; fi; \
		if ! "$(PYTHON)" -c "import filecmp, sys; sys.exit(not filecmp.cmp(sys.argv[1], sys.argv[2], shallow=False))" \
			$(GE_FBD_DIR)/stall.ngef.live.ppm $(GE_FBD_DIR)/stall-$$n.ppm; then \
			echo "FAIL ge-first-bad-draw-selftest: replay $$n of the stalled list is not the frame the live GE drew" >&2; exit 1; fi; \
	done; \
	echo "ge-first-bad-draw-selftest: the stalled list stops at each stall address and stays stalled; three replays draw the live frame"
	@# Capture header: two GE states, list addresses, then 16-byte run records. Run 0's count is at +8.
	@"$(PYTHON)" -c "from pathlib import Path; import struct, sys; source, output = map(Path, sys.argv[1:]); data = bytearray(source.read_bytes()); h, state = struct.unpack_from('<II', data, 12); lists, = struct.unpack_from('<I', data, 28); struct.pack_into('<I', data, h + 2 * state + 4 * lists + 8, 13); output.write_bytes(data)" $(GE_FBD_DIR)/stall.ngef $(GE_FBD_DIR)/stall-mismatch.ngef
	@log=$(GE_FBD_DIR)/stall-mismatch.log; result=0; \
	$(BUILD_DIR)/ge_replay.exe $(GE_FBD_DIR)/stall-mismatch.ngef --output $(GE_FBD_DIR)/stall-mismatch.ppm > $$log 2>&1 || result=$$?; \
	if test $$result -ne 3 || ! grep -Fq 'GE_REPLAY_RUN_MISMATCH: list 0 stopped at 0x08800038 after 14 commands; the captured run stopped at 0x08800038 after 13' $$log; then \
		cat $$log; echo "FAIL ge-first-bad-draw-selftest: the altered run count must exit 3 and name the mismatch" >&2; exit 1; fi; \
	echo "ge-first-bad-draw-selftest: the altered run count exits 3 and names the mismatch"
	@$(BUILD_DIR)/ge_replay.exe --write-synthetic $(GE_FBD_DIR)/synthetic.ngef
	@# Version 2 has the same payload except for the run records and its magic and version fields.
	@"$(PYTHON)" -c "from pathlib import Path; import struct, sys; source, output = map(Path, sys.argv[1:]); data = bytearray(source.read_bytes()); h, state = struct.unpack_from('<II', data, 12); lists, = struct.unpack_from('<I', data, 28); runs = h + 2 * state + 4 * lists; del data[runs:runs + 16 * lists]; struct.pack_into('<8sI', data, 0, b'NGEF0002', 2); output.write_bytes(data)" $(GE_FBD_DIR)/synthetic.ngef $(GE_FBD_DIR)/synthetic-v2.ngef
	@log=$(GE_FBD_DIR)/synthetic-v2.log; \
	if ! $(BUILD_DIR)/ge_replay.exe $(GE_FBD_DIR)/synthetic-v2.ngef --runs --output $(GE_FBD_DIR)/synthetic-v2.ppm > $$log 2>&1 || \
	   ! grep -Eq '^GE_REPLAY_RUN list=0 .* end=0x00000000 commands=[1-9][0-9]*$$' $$log; then \
		cat $$log; echo "FAIL ge-first-bad-draw-selftest: the version 2 capture must replay to END" >&2; exit 1; fi; \
	echo "ge-first-bad-draw-selftest: the version 2 capture replays to END"
	@# Run records (#3563): the header gives the GE state size and the list count; the 16-byte
	@# records (stall, end, commands, flags) follow the list addresses.
	@"$(PYTHON)" -c "from pathlib import Path; import struct, sys; source, output = map(Path, sys.argv[1:]); data = bytearray(source.read_bytes()); h, state = struct.unpack_from('<II', data, 12); lists, = struct.unpack_from('<I', data, 28); struct.pack_into('<I', data, h + 2 * state + 4 * lists + 16, 0x08800048); output.write_bytes(data)" $(GE_FBD_DIR)/stall.ngef $(GE_FBD_DIR)/stall-end.ngef
	@log=$(GE_FBD_DIR)/stall-end.log; result=0; \
	$(BUILD_DIR)/ge_replay.exe $(GE_FBD_DIR)/stall-end.ngef --runs --output $(GE_FBD_DIR)/stall-end.ppm > $$log 2>&1 || result=$$?; \
	if test $$result -ne 0 || test "$$(grep -c '^GE_REPLAY_RUN ' $$log)" -ne 2 || \
	   ! grep -Fq "GE_REPLAY_RUN list=1 addr=0x08800038 resume=1 stall=0x08800048 end=0x08800040 commands=2" $$log || \
	   test "$$(grep -c '^GE_REPLAY_STALLED ' $$log)" -ne 1 || \
	   ! grep -Fq "GE_REPLAY_STALLED list=1 start=0x08800038 addr=0x08800040 stall=0x08800048 reason=run-stopped-at-capture-end" $$log || \
	   grep -Eq "unhandled command|out-of-range|did not terminate" $$log || \
	   ! "$(PYTHON)" -c "import filecmp, sys; sys.exit(not filecmp.cmp(sys.argv[1], sys.argv[2], shallow=False))" \
		$(GE_FBD_DIR)/stall.ngef.live.ppm $(GE_FBD_DIR)/stall-end.ppm; then \
		cat $$log; echo "FAIL ge-first-bad-draw-selftest: a run stopped short of its later stall address must stop where the capture stopped and be named run-stopped-at-capture-end" >&2; exit 1; fi; \
	echo "ge-first-bad-draw-selftest: a run stopped short of its stall address stops there and is named run-stopped-at-capture-end"
	@log=$(GE_FBD_DIR)/synthetic-runs.log; result=0; \
	$(BUILD_DIR)/ge_replay.exe $(GE_FBD_DIR)/synthetic.ngef --runs --output $(GE_FBD_DIR)/synthetic-runs.ppm > $$log 2>&1 || result=$$?; \
	commands=$$(sed -n 's/^GE_REPLAY_RUN list=0 addr=0x08800000 resume=0 stall=0x00000000 end=0x00000000 commands=\([1-9][0-9]*\)$$/\1/p' $$log); \
	if test $$result -ne 0 || test -z "$$commands"; then \
		cat $$log; echo "FAIL ge-first-bad-draw-selftest: the synthetic capture must replay to END" >&2; exit 1; fi; \
	"$(PYTHON)" -c "from pathlib import Path; import struct, sys; source, output = map(Path, sys.argv[1:3]); data = bytearray(source.read_bytes()); h, state = struct.unpack_from('<II', data, 12); lists, = struct.unpack_from('<I', data, 28); struct.pack_into('<IIII', data, h + 2 * state + 4 * lists, 0, 0, int(sys.argv[3]), 2); output.write_bytes(data)" \
		$(GE_FBD_DIR)/synthetic.ngef $(GE_FBD_DIR)/synthetic-ended.ngef $$commands || exit 1; \
	log=$(GE_FBD_DIR)/synthetic-ended.log; result=0; \
	$(BUILD_DIR)/ge_replay.exe $(GE_FBD_DIR)/synthetic-ended.ngef --runs --output $(GE_FBD_DIR)/synthetic-ended.ppm > $$log 2>&1 || result=$$?; \
	if test $$result -ne 0 || \
	   ! grep -Fq "GE_REPLAY_RUN list=0 addr=0x08800000 resume=0 stall=0x00000000 end=0x00000000 commands=$$commands" $$log || \
	   grep -q '^GE_REPLAY_STALLED' $$log; then \
		cat $$log; echo "FAIL ge-first-bad-draw-selftest: a run recorded as reaching its END must replay to END and stay off the stalled list" >&2; exit 1; fi; \
	echo "ge-first-bad-draw-selftest: a run recorded as reaching its END ($$commands commands) is not named as stalled"
	@"$(PYTHON)" -c "from pathlib import Path; import struct, sys; source, output = map(Path, sys.argv[1:]); data = bytearray(source.read_bytes()); h, state = struct.unpack_from('<II', data, 12); lists, = struct.unpack_from('<I', data, 28); struct.pack_into('<III', data, h + 2 * state + 4 * lists + 20, 0, 0, 1); output.write_bytes(data)" $(GE_FBD_DIR)/stall.ngef $(GE_FBD_DIR)/stall-unrecorded.ngef
	@log=$(GE_FBD_DIR)/stall-unrecorded.log; result=0; \
	$(BUILD_DIR)/ge_replay.exe $(GE_FBD_DIR)/stall-unrecorded.ngef --runs --output $(GE_FBD_DIR)/stall-unrecorded.ppm > $$log 2>&1 || result=$$?; \
	if test $$result -ne 3 || ! grep -Fq "ge_replay: list 1 did not terminate" $$log; then \
		cat $$log; echo "FAIL ge-first-bad-draw-selftest: a run with nothing recorded that stops short of END must exit 3 as did not terminate" >&2; exit 1; fi; \
	echo "ge-first-bad-draw-selftest: a run with nothing recorded that stops short of END exits 3"
	@# The stall capture with sprite 1 moved into a CALLed list at 0x08800100 (sprites 1-3, then
	@# RET): run 0 stops after sprite 1 there, and run 1 resumes inside the CALLed list and returns
	@# through the earlier run's stack to the second stall address, the word after the CALL.
	@"$(PYTHON)" -c "from pathlib import Path; import struct, sys; source, output = map(Path, sys.argv[1:]); data = bytearray(source.read_bytes()); h, state, page = struct.unpack_from('<III', data, 12); lists, zbuf, _, vram, pages = struct.unpack_from('<IIIII', data, 28); runs = h + 2 * state + 4 * lists; struct.pack_into('<I', data, runs - 4, 0x08800104); struct.pack_into('<8I', data, runs, 0x08800104, 0x08800104, 15, 2, 0x08800038, 0x08800038, 3, 3); at = runs + 16 * lists + zbuf + vram; at = next(at + i * (4 + page) for i in range(pages) if struct.unpack_from('<I', data, at + i * (4 + page))[0] == 0x08800000) + 4; sprite, = struct.unpack_from('<I', data, at + 0x34); struct.pack_into('<I', data, at + 0x34, 0x0A800100); struct.pack_into('<4I', data, at + 0x100, sprite, sprite, sprite, 0x0B000000); output.write_bytes(data)" $(GE_FBD_DIR)/stall.ngef $(GE_FBD_DIR)/stall-call.ngef
	@log=$(GE_FBD_DIR)/stall-call.log; result=0; \
	$(BUILD_DIR)/ge_replay.exe $(GE_FBD_DIR)/stall-call.ngef --runs --output $(GE_FBD_DIR)/stall-call.ppm > $$log 2>&1 || result=$$?; \
	if test $$result -ne 0 || test "$$(grep -c '^GE_REPLAY_RUN ' $$log)" -ne 2 || \
	   ! grep -Fq "GE_REPLAY_RUN list=0 addr=0x08800000 resume=0 stall=0x08800104 end=0x08800104 commands=15" $$log || \
	   ! grep -Fq "GE_REPLAY_RUN list=1 addr=0x08800104 resume=1 stall=0x08800038 end=0x08800038 commands=3" $$log || \
	   ! grep -Fq "GE_REPLAY_STALLED list=1 start=0x08800104 addr=0x08800038 stall=0x08800038 reason=stall-address-not-moved" $$log || \
	   grep -Eq "unhandled command|out-of-range|did not terminate" $$log || \
	   ! "$(PYTHON)" -c "import filecmp, sys; sys.exit(not filecmp.cmp(sys.argv[1], sys.argv[2], shallow=False))" \
		$(GE_FBD_DIR)/stall.ngef.live.ppm $(GE_FBD_DIR)/stall-call.ppm; then \
		cat $$log; echo "FAIL ge-first-bad-draw-selftest: a run resumed inside a CALLed list must return through the earlier run's call stack" >&2; exit 1; fi; \
	echo "ge-first-bad-draw-selftest: a run resumed inside a CALLed list returns through the earlier run's call stack"
	@for mode in linear bisect; do \
		log=$(GE_FBD_DIR)/clean-$$mode.log; result=0; \
		$(BUILD_DIR)/ge_replay.exe $(GE_FBD_DIR)/synthetic.ngef --first-bad-draw --mode $$mode \
			--report $(GE_FBD_DIR)/clean-$$mode > $$log 2>&1 || result=$$?; \
		if test $$result -eq 77; then cat $$log; echo "SKIP ge-first-bad-draw-selftest (exit 77; no Vulkan device)"; exit $(GE_FBD_SKIP_STATUS); fi; \
		if test $$result -ne 0 || ! grep -Fq "result=NO_DIFFERENCE draws=6 " $$log; then \
			cat $$log; echo "FAIL ge-first-bad-draw-selftest: the unchanged backend did not report NO_DIFFERENCE ($$mode)" >&2; exit 1; fi; \
		echo "ge-first-bad-draw-selftest: unchanged backend NO_DIFFERENCE ($$mode)"; \
	done
	@for m in 1 2; do \
		bin=$(BUILD_DIR)/ge_replay_fbd_mutant$$m.exe; \
		$(CC) $(CFLAGS) -DSR_GE_FBD_MUTANT=$$m -ffunction-sections -fdata-sections $(LDFLAGS) $(LD_GC_SECTIONS) \
			-o $$bin src/rt/ge_replay.c src/rt/ge_capture.c src/rt/ge_thread.c $(RT_GE_O) src/rt/flight_recorder.c src/rt/perf.c \
			$(SDL3VK_SRCS) $(GEGPU_SRCS) $(LIBS) || exit 1; \
		for mode in linear bisect; do \
			log=$(GE_FBD_DIR)/mutant$$m-$$mode.log; result=0; \
			$$bin $(GE_FBD_DIR)/synthetic.ngef --first-bad-draw --mode $$mode \
				--report $(GE_FBD_DIR)/mutant$$m-$$mode > $$log 2>&1 || result=$$?; \
			if test $$result -eq 77; then cat $$log; echo "SKIP ge-first-bad-draw-selftest mutant $$m (no Vulkan device)"; exit $(GE_FBD_SKIP_STATUS); fi; \
			if test $$result -ne 1 || ! grep -Fq "result=FIRST_BAD_DRAW index=3 " $$log || \
			   ! grep -Fq "GE_FBD_DRAW index=3 command=PRIM" $$log || \
			   ! grep -Fq "GE_FBD_CROP image=diff" $$log; then \
				cat $$log; echo "FAIL ge-first-bad-draw-selftest: mutant $$m was not named as draw 3 ($$mode)" >&2; exit 1; fi; \
			if test $$m -eq 1 && ! grep -Fq "GE_FBD_REGION kind=color" $$log; then \
				cat $$log; echo "FAIL ge-first-bad-draw-selftest: mutant 1 left colour equal ($$mode)" >&2; exit 1; fi; \
			if test $$m -eq 2 && { ! grep -Fq "GE_FBD_REGION kind=depth" $$log || grep -Fq "GE_FBD_REGION kind=color" $$log; }; then \
				cat $$log; echo "FAIL ge-first-bad-draw-selftest: mutant 2 was not a depth-only difference ($$mode)" >&2; exit 1; fi; \
			echo "ge-first-bad-draw-selftest: mutant $$m named as draw 3 ($$mode)"; \
		done; \
	done
	@$(BUILD_DIR)/ge_replay.exe --write-synthetic $(GE_FBD_DIR)/overlap.ngef overlap
	@for path in snapshot interlock; do for mode in linear bisect; do \
		log=$(GE_FBD_DIR)/overlap-$$path-$$mode.log; result=0; \
		$(BUILD_DIR)/ge_replay.exe $(GE_FBD_DIR)/overlap.ngef --first-bad-draw --mode $$mode --dst-read $$path \
			--report $(GE_FBD_DIR)/overlap-$$path-$$mode > $$log 2>&1 || result=$$?; \
		if test $$result -eq 77; then cat $$log; echo "SKIP ge-first-bad-draw-selftest overlap (no Vulkan device)"; exit $(GE_FBD_SKIP_STATUS); fi; \
		if ! grep -Fq "sdl3vk: destination reads: $$path" $$log; then \
			if test $$path = interlock && grep -Fq "SR_GPU_DST_READ=interlock refused" $$log; then \
				echo "SKIP ge-first-bad-draw-selftest overlap on the interlock path (the device refused it; $$mode)"; continue; fi; \
			cat $$log; echo "FAIL ge-first-bad-draw-selftest: the overlap did not run on the $$path path ($$mode)" >&2; exit 1; fi; \
		if test $$path = interlock; then \
			if test $$result -ne 0 || ! grep -Fq "result=NO_DIFFERENCE draws=2 " $$log; then \
				cat $$log; echo "FAIL ge-first-bad-draw-selftest: the #2109 overlap differs on the interlock path ($$mode)" >&2; exit 1; fi; \
			echo "ge-first-bad-draw-selftest: the #2109 overlap is NO_DIFFERENCE on the interlock path ($$mode)"; continue; fi; \
		if test $$result -ne 1 || ! grep -Fq "result=FIRST_BAD_DRAW index=1 draws=2 " $$log || \
		   ! grep -Fq "pixels=10000 max_diff=" $$log || ! grep -Fq "bbox=140,100,239,199" $$log; then \
			cat $$log; echo "FAIL ge-first-bad-draw-selftest: the #2109 overlap was not found as draw 1, exactly the overlap ($$mode)" >&2; exit 1; fi; \
		echo "ge-first-bad-draw-selftest: known difference #2109 on the snapshot path found at draw 1, the 100x100 overlap only ($$mode)"; \
	done; done
	@for v in wide narrow past empty many deep; do \
		$(BUILD_DIR)/ge_replay.exe --write-synthetic $(GE_FBD_DIR)/$$v.ngef $$v || exit 1; \
	done
	@log=$(GE_FBD_DIR)/wide.log; result=0; \
	$(BUILD_DIR)/ge_replay.exe $(GE_FBD_DIR)/wide.ngef --first-bad-draw --report $(GE_FBD_DIR)/wide > $$log 2>&1 || result=$$?; \
	if test $$result -eq 77; then cat $$log; echo "SKIP ge-first-bad-draw-selftest wide (no Vulkan device)"; exit $(GE_FBD_SKIP_STATUS); fi; \
	if test $$result -ne 0 || ! grep -Fq "result=NO_DIFFERENCE draws=4 " $$log; then \
		cat $$log; echo "FAIL ge-first-bad-draw-selftest: the wide capture (scissor 512 on a 512 stride) was not compared as NO_DIFFERENCE" >&2; exit 1; fi; \
	echo "ge-first-bad-draw-selftest: the wide capture is compared across its 512 columns, NO_DIFFERENCE"; \
	for m in 1; do \
		log=$(GE_FBD_DIR)/wide-mutant$$m.log; result=0; \
		$(BUILD_DIR)/ge_replay_fbd_mutant$$m.exe $(GE_FBD_DIR)/wide.ngef --first-bad-draw \
			--report $(GE_FBD_DIR)/wide-mutant$$m > $$log 2>&1 || result=$$?; \
		if test $$result -ne 1 || ! grep -Fq "result=FIRST_BAD_DRAW index=3 " $$log; then \
			cat $$log; echo "FAIL ge-first-bad-draw-selftest: mutant $$m's draw right of x 480 was not named as draw 3 on the wide capture" >&2; exit 1; fi; \
		echo "ge-first-bad-draw-selftest: mutant $$m named as draw 3 on the wide capture, right of x 480"; \
	done
	@log=$(GE_FBD_DIR)/narrow.log; result=0; \
	$(BUILD_DIR)/ge_replay.exe $(GE_FBD_DIR)/narrow.ngef --first-bad-draw --report $(GE_FBD_DIR)/narrow > $$log 2>&1 || result=$$?; \
	if test $$result -eq 77; then cat $$log; echo "SKIP ge-first-bad-draw-selftest narrow (no Vulkan device)"; exit $(GE_FBD_SKIP_STATUS); fi; \
	if test $$result -ne 0 || ! grep -Fq "result=NO_DIFFERENCE draws=4 " $$log; then \
		cat $$log; echo "FAIL ge-first-bad-draw-selftest: the narrow capture (scissor 480 on a 256 stride) was not compared as NO_DIFFERENCE" >&2; exit 1; fi; \
	echo "ge-first-bad-draw-selftest: the narrow capture includes row 272, NO_DIFFERENCE"
	@log=$(GE_FBD_DIR)/stall-fbd.log; result=0; \
	$(BUILD_DIR)/ge_replay.exe $(GE_FBD_DIR)/stall.ngef --first-bad-draw --report $(GE_FBD_DIR)/stall-fbd > $$log 2>&1 || result=$$?; \
	if test $$result -eq 77; then cat $$log; echo "SKIP ge-first-bad-draw-selftest stall (no Vulkan device)"; exit $(GE_FBD_SKIP_STATUS); fi; \
	if test $$result -ne 0 || ! grep -Fq "result=NO_DIFFERENCE draws=4 " $$log; then \
		cat $$log; echo "FAIL ge-first-bad-draw-selftest: the stalled capture was not compared as NO_DIFFERENCE up to its stall address" >&2; exit 1; fi; \
	echo "ge-first-bad-draw-selftest: the stalled capture is compared up to its stall address, NO_DIFFERENCE"
	@for cell in "past 5 reason=raster-bound" "empty 6 result=NO_DRAWS" "many 5 reason=region-limit" "deep 5 reason=stride"; do \
		set -- $$cell; log=$(GE_FBD_DIR)/$$1.log; result=0; \
		$(BUILD_DIR)/ge_replay.exe $(GE_FBD_DIR)/$$1.ngef --first-bad-draw --report $(GE_FBD_DIR)/$$1 > $$log 2>&1 || result=$$?; \
		if test $$result -eq 77; then cat $$log; echo "SKIP ge-first-bad-draw-selftest $$1 (no Vulkan device)"; exit $(GE_FBD_SKIP_STATUS); fi; \
		if test $$result -ne $$2 || ! grep -Fq "$$3" $$log || grep -Fq "result=NO_DIFFERENCE" $$log; then \
			cat $$log; echo "FAIL ge-first-bad-draw-selftest: the $$1 capture was not refused with exit $$2 ($$3)" >&2; exit 1; fi; \
		echo "ge-first-bad-draw-selftest: the $$1 capture is refused with exit $$2 ($$3)"; \
	done

# selftest — compile and run the C++ reference interpreter unit tests.
# Requires g++ with C++17. Exit code 0 = all tests passed.
selftest:
	g++ -std=c++17 -O1 -Isrc/ref -Isrc/rt -o $(BUILD_DIR)/selftest.exe \
		src/ref/selftest.cpp src/ref/interp.cpp src/ref/run_elf.cpp src/ref/snapshot_ref.cpp \
		-DSR_SELFTEST_ONLY -fno-exceptions
	$(BUILD_DIR)/selftest.exe
	@echo "selftest passed"

# videocodec-selftest -- the Media Engine boundary a disc mpeg.prx calls as LLE (#286):
# sceVideocodec, sceMpegbase and sceAudiocodec (ATRAC3plus) in src/rt/hle_videocodec.c, over the host ME RAM model and the
# H.264 backend seam. The harness #includes recomp.c, cpu_lle.c and hle_videocodec.c, so a scratch
# copy of hle_videocodec.c earlier on the include path replaces it for a mutation run, and links
# the backend this build selects: Media Foundation on Windows, the FFmpeg subset where
# H264_FFMPEG=1. With neither, h264_null.c fails closed and the decode cases report SKIP.
videocodec-selftest: $(GENERIC_TITLE_CONFIG_HEADER) $(H264_SUB_OBJS)
	$(CC) $(HLE_INCLUDES) $(CFLAGS) -I$(GENERIC_TITLE_CONFIG_DIR) $(LDFLAGS) -o $(BUILD_DIR)/videocodec_selftest.exe \
		tests/native/videocodec_selftest.c src/rt/sr_coro.c src/rt/flight_recorder.c src/rt/guest_interp.c src/rt/domain_mode.c src/rt/stale_code.c src/rt/vfpu_tables.c src/rt/title_config.c src/rt/perf.c \
		src/rt/psmf_producer.c src/rt/h264_null.c src/rt/h264_mf.c src/rt/h264_ffmpeg.c $(H264_SUB_OBJS) \
		src/rt/atrac3p_bridge.c $(ATRAC3P_SRCS) $(PSMF_MEDIA_LIBS) -lm
	$(BUILD_DIR)/videocodec_selftest.exe

# The hosted gate for the boundary: native-core-tests runs on every pull request.
native-core-tests: videocodec-selftest
