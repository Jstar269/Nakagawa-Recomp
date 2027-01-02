# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2025-2026 the psp-recomp authors
# Copyright (C) 2026 the Nakagawa Recomp authors
# Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
# Modified by Nakagawa Recomp contributors since 2026-07-19.
# See NOTICE.md for upstream lineage and modification provenance.

# Split out of the root Makefile (#1531), text unchanged: guest-input tracking, the codegen pipeline, the player link and the player UI regressions.
# The root Makefile includes it at a fixed point among its mk/ files; make reads them in that order, so moving the include can change what `:=` assignments and rule prerequisites see.

.DELETE_ON_ERROR:

# Re-checked on every invocation that needs a guest input (hence FORCE), but rewritten
# only when an input's identity actually changed, so dependents do not rebuild spuriously.
# GAME_PSP_HEADER and GAME_EXTRA_ELFS_ENV are optional; GAME_ELF is not.
$(GAME_INPUT_STAMP): $(BUILD_PROFILE_TOOL) FORCE
	"$(PYTHON)" $(BUILD_PROFILE_TOOL) stamp-inputs --env GAME_ELF --optional-env GAME_PSP_HEADER --optional-env GAME_EXTRA_ELFS_ENV --list-env GAME_EXTRA_ELFS_ENV --out $@

FORCE:

pipeline: $(BUILD_DIR)/$(GAME_NAME)_image.bin $(BUILD_DIR)/$(GAME_NAME)_recomp.c $(BUILD_DIR)/$(GAME_NAME)_imports.toml

$(BUILD_DIR)/$(GAME_NAME)_image.bin: $(GAME_INPUT_PREREQ) tools/prxload.py
	"$(PYTHON)" tools/prxload.py --env-elf $(GAME_BASE) $(PSP_HEADER_ENV_ARG) --out=$@

# An LLVM build's .ll files also come from the LLVM lowering (#330), so editing it
# regenerates them; a C build does not depend on these files. CODEGEN_BACKEND=llvm adds
# --backend=llvm to CODEGEN_USER_ARGS (Makefile), so this sees either spelling.
CODEGEN_LLVM_PREREQ := $(if $(filter --backend=llvm,$(CODEGEN_USER_ARGS)),tools/codegen_llvm.py tools/llvm_ir.py tools/lowering_plan.py)
# The enhancement and code-hook packages codegen reads, and the package's <name>.symbols.json
# sidecar when one exists, so editing a package in place regenerates: the codegen profile
# records only their paths. Backslashes become slashes, the spelling a prerequisite needs.
ENHANCEMENT_PACKAGE_PATH := $(subst \,/,$(strip $(ENHANCEMENT_PACKAGE)))
ENHANCEMENT_PACKAGE_PREREQ := $(ENHANCEMENT_PACKAGE_PATH) $(subst \,/,$(strip $(ENHANCEMENT_CODE_HOOK_PACKAGE))) \
	$(if $(ENHANCEMENT_PACKAGE_PATH),$(wildcard $(basename $(ENHANCEMENT_PACKAGE_PATH)).symbols.json))

# Editing an import regenerates the code (#5696). Only the package planner needs title_manifest.py.
# Codegen reads the VFPU table and uses the NID corpus for import names and timing packages.
# test_package_cache checks the imports below (#5696).
CODEGEN_SOURCES := $(addprefix tools/,codegen.py \
	analyze.py analyze_cfg.py build_profile.py code_capture.py codegen_hst_stubs.py \
	compat_overrides.py elf_bounds.py enhancement_package.py entry_frame_balance.py \
	gen_nidnames.py host_stubs.py imports.py lowering_plan.py miss_seeds.py \
	nid_name_proof.py prx_reloc_model.py prxload.py psp_import_table.py \
	timing_package.py)
CODEGEN_SOURCES += src/rt/hle_evidence.h tools/nid_corpus.json

ifeq ($(NK_AOT_PREGENERATED),1)
$(BUILD_DIR)/$(GAME_NAME)_recomp.c $(BUILD_DIR)/$(GAME_NAME)_recomp_funcs.h:
	$(if $(wildcard $@),,$(error NK_AOT_PREGENERATED requires $@))
else
CODEGEN_RUN = "$(PYTHON)" $(CODEGEN_TOOL) --env-elf $(BUILD_DIR)/$(GAME_NAME)_recomp.c --base=$(GAME_BASE) $(CODEGEN_PROFILE_ARG) $(EXTRA_SPAN_ARG) $(EXTRA_ELF_ENV_ARG) --funcs-per-chunk=$(FUNCS_PER_CHUNK) $(CHUNK_BYTES_ARG) $(SYMBOL_MAP_ARG) $(NAME_IMPORTS_ARG) $(ENHANCEMENT_PACKAGE_ARG) $(CODEGEN_USER_ARGS)
$(BUILD_DIR)/$(GAME_NAME)_recomp.c: $(GAME_INPUT_PREREQ) $(CODEGEN_TOOL) $(CODEGEN_SOURCES) $(CODEGEN_LLVM_PREREQ) $(CODEGEN_PROFILE_STAMP) $(SYMBOL_MAP) $(NAME_IMPORTS_PREREQ) $(ENHANCEMENT_PACKAGE_PREREQ)
	$(CODEGEN_RUN)
# Codegen keeps the shared header, like each chunk, when its bytes are unchanged (#3399), so a
# regeneration recompiles only the chunks that changed. _recomp.c, which it always rewrites,
# stands for the run. The header's own rule runs codegen only when the header is missing, and
# otherwise leaves it, and its time, as codegen wrote it. Make-level, so cmd.exe runs it too.
$(BUILD_DIR)/$(GAME_NAME)_recomp_funcs.h: $(BUILD_DIR)/$(GAME_NAME)_recomp.c
	$(if $(wildcard $@),,$(CODEGEN_RUN))
endif

$(BUILD_DIR)/$(GAME_NAME)_imports.toml: $(GAME_INPUT_PREREQ) tools/imports.py tools/analyze.py tools/analyze_cfg.py tools/prxload.py
	"$(PYTHON)" tools/imports.py --env-elf $(GAME_BASE) --toml=$@

RUNTIME_PROFILE_STAMP := $(BUILD_DIR)/.runtime-profile-$(RUNTIME_PROFILE_HASH)
# The objects the runtime profile invalidates go in a list file that make writes (see the record
# below): one --invalidate per object repeats the whole BUILD_DIR prefix, and under a long
# scratch BUILD_ROOT that line overran the shell's limit and was cut without an error.
RUNTIME_INVALIDATE_LIST := $(BUILD_DIR)/.runtime-invalidate.lst

$(RUNTIME_PROFILE_STAMP): $(BUILD_PROFILE_TOOL)
	$(file >$(RUNTIME_INVALIDATE_LIST),$(RT_GE_O) $(RT_OBJS))
	"$(PYTHON)" $(BUILD_PROFILE_TOOL) record --output "$(RUNTIME_PROFILE_MANIFEST)" --section runtime --compiler "$(CC)" --entries-env NK_RUNTIME_PROFILE_ENTRIES --file "$(CPU_STATE_ABI_HEADER)" --stamp "$@" --stale-glob ".runtime-profile-*" --invalidate-file "$(RUNTIME_INVALIDATE_LIST)"

$(RT_GE_O): src/rt/ge.c src/rt/recomp.h $(RUNTIME_PROFILE_STAMP)
	$(CC) $(GE_CFLAGS) $(DEPFLAGS) -c src/rt/ge.c -o $@

# Make the object flavour explicit. Switching TRACE forces only the generated
# chunks to rebuild, avoiding a stale trace-enabled object in a release binary
# (or a trace-disabled object in an oracle run).
TRACE_STAMP := $(BUILD_DIR)/.recomp-trace-$(TRACE)
$(TRACE_STAMP):
	"$(PYTHON)" $(BUILD_PROFILE_TOOL) stamp --output "$@" --stale-glob ".recomp-trace-*" --value "$(TRACE)"

RECOMP_PROFILE_STAMP := $(BUILD_DIR)/.recomp-profile-$(RECOMP_PROFILE_HASH)
$(RECOMP_PROFILE_STAMP): $(BUILD_PROFILE_TOOL)
	"$(PYTHON)" $(BUILD_PROFILE_TOOL) record --output "$(RECOMP_PROFILE_MANIFEST)" --section generated --compiler "$(CC)" --entry "RECOMP_FLAGS=$(RECOMP_FLAGS)" --entry "TRACE=$(TRACE)" --entry "PERF_AOT_INSTRUCTIONS=$(PERF_AOT_INSTRUCTIONS)" $(RECOMP_LLVM_ENTRY_ARG) --file "$(CPU_STATE_ABI_HEADER)" --stamp "$@" --stale-glob ".recomp-profile-*" --invalidate-glob "$(BUILD_DIR)/$(GAME_NAME)_recomp*.o" --invalidate-glob "$(BUILD_DIR)/nk_lib_*.o"

# Compile the chunked generated C code.
#
# A unit holding one generated body over codegen's BODY_FALLBACK_BYTES compiles at codegen's
# fallback level (#1730): <game>_recomp_opt.mk sets RECOMP_UNIT_OPT_<object stem>, which comes
# after RECOMP_FLAGS (the last -O wins), so the level is in the command and its cache key.
-include $(BUILD_DIR)/$(GAME_NAME)_recomp_opt.mk
RECOMP_UNIT_OPT = $(RECOMP_UNIT_OPT_$(basename $(notdir $@)))

$(BUILD_DIR)/$(GAME_NAME)_recomp_%.o: $(BUILD_DIR)/$(GAME_NAME)_recomp_%.c src/rt/recomp.h $(BUILD_DIR)/$(GAME_NAME)_recomp_funcs.h $(TRACE_STAMP) $(RECOMP_PROFILE_STAMP)
	$(CC) $(RECOMP_FLAGS) $(RECOMP_UNIT_OPT) -I$(BUILD_DIR) -Isrc/rt -DSR_SDL3VK $(DEPFLAGS) -c $< -o $@

$(BUILD_DIR)/$(GAME_NAME)_recomp.o: $(BUILD_DIR)/$(GAME_NAME)_recomp.c src/rt/recomp.h $(BUILD_DIR)/$(GAME_NAME)_recomp_funcs.h $(TRACE_STAMP) $(RECOMP_PROFILE_STAMP)
	$(CC) $(RECOMP_FLAGS) -I$(BUILD_DIR) -Isrc/rt -DSR_SDL3VK $(DEPFLAGS) -c $< -o $@

# --backend=llvm (#330). The runtime ABI shim is compiled once to bitcode with the
# generated-code flags (TRACE, PERF_AOT_INSTRUCTIONS and the stack census change what
# its macros expand to). Each chunk's IR is linked with only the shim functions it
# uses, internalized as the C chunks' static inline helpers are; llvm-link verifies the
# input and the linked module, and Clang compiles the result at RECOMP_OPT.
#
# Rounding (#5863): in the last step Clang joins a multiply and an add only where the IR
# allows it (a `contract` or `fast` mark, or llvm.fmuladd), and -ffp-contract there changes
# nothing. So FP_CONTRACT_FLAG acts in LLVM_RECOMP_FLAGS, which keeps the marks out of the
# shim's bitcode, and tools/codegen_llvm.py writes none (tools/test_codegen_llvm.py).
LLVM_RECOMP_FLAGS = $(filter-out -ftrack-macro-expansion=0,$(RECOMP_FLAGS))
LLVM_ABI_BC := $(BUILD_DIR)/llvm_abi.bc
$(LLVM_ABI_BC): src/rt/llvm_abi.c src/rt/llvm_abi.h src/rt/recomp.h $(TRACE_STAMP) $(RECOMP_PROFILE_STAMP)
	"$(LLVM_CLANG)" $(LLVM_RECOMP_FLAGS) -Isrc/rt -DSR_SDL3VK -emit-llvm -c $< -o $@

$(BUILD_DIR)/$(GAME_NAME)_recomp_%_ll.o: $(BUILD_DIR)/$(GAME_NAME)_recomp_%.ll $(LLVM_ABI_BC) $(TRACE_STAMP) $(RECOMP_PROFILE_STAMP)
	"$(LLVM_LINK)" $< --only-needed --internalize $(LLVM_ABI_BC) -o $(@:.o=.bc)
	"$(LLVM_CLANG)" $(RECOMP_OPT) -Wno-override-module -c $(@:.o=.bc) -o $@

# A system library carried once is its own translation unit (tools/codegen.py
# shared_library_source_text), named by the module's bytes and including only the
# runtime header, so every game's build compiles the identical file and a package
# build reuses its object (#1306).
$(BUILD_DIR)/nk_lib_%.o: $(BUILD_DIR)/nk_lib_%.c src/rt/recomp.h $(TRACE_STAMP) $(RECOMP_PROFILE_STAMP)
	$(CC) $(RECOMP_FLAGS) $(RECOMP_UNIT_OPT) -Isrc/rt -DSR_SDL3VK $(DEPFLAGS) -c $< -o $@

# Compile runtime sources.
$(BUILD_DIR)/%.o: src/rt/%.c src/rt/recomp.h $(RUNTIME_PROFILE_STAMP)
	$(CC) $(CFLAGS) $(DEPFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: src/rt/gpu_sdl3vk/%.c src/rt/recomp.h $(RUNTIME_PROFILE_STAMP)
	$(CC) $(CFLAGS) $(DEPFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: src/core/%.c $(RUNTIME_PROFILE_STAMP)
	$(CC) $(CFLAGS) $(DEPFLAGS) -c $< -o $@

# A port's own C files (NK_PORT_SOURCES, mk/runtime_sources.mk), one object each. The object has the
# file's name without its folder, so the files of the last build are recorded and every object depends
# on a stamp that is written again when they change: another port's start.c, however old, never passes
# for the one compiled before. The record itself has no rule, or make would rebuild it as a makefile.
ifneq ($(NK_PORT_FILES),)
NK_PORT_RECORD := $(BUILD_DIR)/port-sources.record
NK_PORT_STAMP := $(BUILD_DIR)/port-sources.stamp
NK_PORT_RECORDED :=
-include $(NK_PORT_RECORD)
.PHONY: NK_PORT_FILES_CHANGED
$(NK_PORT_STAMP): $(if $(call nk_command_stale,$(NK_PORT_RECORDED),$(abspath $(NK_PORT_FILES)),$(NK_PORT_RECORD)),NK_PORT_FILES_CHANGED)
	$(call nk_record_command,$(NK_PORT_RECORD),NK_PORT_RECORDED,$(abspath $(NK_PORT_FILES)))
	$(call nk_record_command,$(NK_PORT_STAMP),NK_PORT_STAMPED,$(abspath $(NK_PORT_FILES)))
endif
define NK_PORT_RULE
$(BUILD_DIR)/port_$(basename $(notdir $(1))).o: $(1) $(NK_PORT_STAMP) src/rt/nk_port.h $(RUNTIME_PROFILE_STAMP)
	$$(CC) $$(CFLAGS) $$(DEPFLAGS) -c $$< -o $$@
endef
$(foreach file,$(NK_PORT_FILES),$(eval $(call NK_PORT_RULE,$(file))))

# The xBRZ texture scaler (third_party/xbrz) runs on worker threads in every build: -O2 keeps
# it about six times faster than -O0, and its output is the same at every level (its selftest
# checks it against upstream's goldens).
$(BUILD_DIR)/xbrz.o: third_party/xbrz/xbrz.c third_party/xbrz/xbrz.h $(RUNTIME_PROFILE_STAMP)
	$(CC) $(CFLAGS) -O2 $(DEPFLAGS) -c $< -o $@

# The pause overlay draws its pages with nk_ui (src/ui, src/rt/overlay); only the window
# presenter and those sources see the UI include path. SDL3_TTF_AVAILABLE comes from
# mk/build_common.mk, and the runtime profile hashes it with SDL3_TTF_CFLAGS, so a change in
# SDL3_ttf rebuilds these objects.
RT_NK_UI_FLAGS = -Isrc/ui -Isrc/rt/overlay -Ithird_party/clay -DNK_UI_WITH_SDL -DNK_UI_WITH_SDL3 \
                 $(if $(filter yes,$(SDL3_TTF_AVAILABLE)),$(SDL3_TTF_CFLAGS) -DNK_UI_WITH_SDL_TTF,)

$(BUILD_DIR)/%.o: src/ui/%.c $(RUNTIME_PROFILE_STAMP)
	$(CC) $(CFLAGS) $(RT_NK_UI_FLAGS) $(DEPFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: src/ui/backend/%.c $(RUNTIME_PROFILE_STAMP)
	$(CC) $(CFLAGS) $(RT_NK_UI_FLAGS) $(DEPFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: src/rt/overlay/%.c $(RUNTIME_PROFILE_STAMP)
	$(CC) $(CFLAGS) $(RT_NK_UI_FLAGS) $(DEPFLAGS) -c $< -o $@

$(BUILD_DIR)/gui.o: src/rt/gui.c src/rt/recomp.h $(RUNTIME_PROFILE_STAMP)
	$(CC) $(CFLAGS) $(RT_NK_UI_FLAGS) $(DEPFLAGS) -c $< -o $@

# Ace Mode's in-game UI (src/rt/gpu_sdl3vk/ace_ui.c) and the nk_ui Vulkan backend it draws
# through, which is built in only here (NK_UI_WITH_VULKAN; it loads Vulkan at run time).
$(BUILD_DIR)/ace_ui.o: src/rt/gpu_sdl3vk/ace_ui.c src/rt/recomp.h $(RUNTIME_PROFILE_STAMP)
	$(CC) $(CFLAGS) $(RT_NK_UI_FLAGS) $(DEPFLAGS) -c $< -o $@

$(BUILD_DIR)/nk_ui_vk.o: src/ui/backend/nk_ui_vk.c $(RUNTIME_PROFILE_STAMP)
	$(CC) $(CFLAGS) $(RT_NK_UI_FLAGS) -DNK_UI_WITH_VULKAN $(DEPFLAGS) -c $< -o $@

# The one translation unit that reads the build-local generated configuration. Every
# other runtime source consumes the generic accessors in src/rt/title_config.h, so the
# generated include path stops here rather than leaking into CFLAGS.
$(BUILD_DIR)/title_config.o: src/rt/title_config.c src/rt/title_config.h $(TITLE_CONFIG_HEADER) $(RUNTIME_PROFILE_STAMP)
	$(CC) $(CFLAGS) -I$(TITLE_CONFIG_DIR) $(DEPFLAGS) -c $< -o $@

# The portable-core objects (portability gate) are built with their own compiler and flags, which
# no other profile stamp covers. The stamp is checked on every build of them and rewritten only
# when CC, its version or PORTABLE_CORE_CFLAGS changed (GE_FRONTEND_PROFILE=1 adds a define),
# so `make portable-core-objects CC=clang` after a gcc run compiles again instead of passing on
# the gcc objects.
PORTABLE_CORE_PROFILE_STAMP := $(PORTABLE_CORE_DIR)/.portable-core-profile
$(PORTABLE_CORE_PROFILE_STAMP): $(BUILD_PROFILE_TOOL) FORCE
	"$(PYTHON)" $(BUILD_PROFILE_TOOL) record --output "$(PORTABLE_CORE_DIR)/portable_core_profile.json" --section portable-core --compiler "$(CC)" --entry "PORTABLE_CORE_CFLAGS=$(PORTABLE_CORE_CFLAGS)" --stamp "$@" --stale-glob ".portable-core-profile"

$(PORTABLE_CORE_DIR)/title_config.o: src/rt/title_config.c src/rt/title_config.h $(TITLE_CONFIG_HEADER) $(PORTABLE_CORE_PROFILE_STAMP)
	$(CC) $(PORTABLE_CORE_CFLAGS) -I$(TITLE_CONFIG_DIR) $(DEPFLAGS) -c $< -o $@

$(BUILD_DIR)/nk_jpeg.o $(BUILD_DIR)/hle_mpeg.o: src/rt/nk_jpeg.h

$(HLE_OBJS): $(BUILD_DIR)/%.o: src/rt/%.c $(HLE_HDRS) src/rt/audio_resample.h src/rt/osk_overlay.h src/rt/osk_text_entry.h src/rt/msgdialog_overlay.h src/rt/dialog_ui.h src/rt/flash0_font.h src/rt/asset_index.h src/rt/archive_vfs.h src/rt/pgf_api.h src/rt/atrac3p_bridge.h src/rt/mp3_bridge.h src/rt/gpu_sdl3vk/ge_gpu.h src/rt/scripted_input.h src/rt/recomp.h $(RUNTIME_PROFILE_STAMP)
	$(CC) $(HLE_INCLUDES) $(CFLAGS) $(DEPFLAGS) -c $< -o $@
$(BUILD_DIR)/pgf_public.o: src/rt/pgf_public.c src/rt/pgf_api.h src/rt/recomp.h src/rt/ge_shared.h

runtime-objects: shader-verify $(RT_GE_O) $(RT_OBJS) $(ATRAC3P_OBJS) $(BUILD_DIR)/atrac3p_bridge.o

$(PORTABLE_CORE_DIR)/%.o: src/rt/%.c src/rt/recomp.h $(PORTABLE_CORE_PROFILE_STAMP)
	$(CC) $(PORTABLE_CORE_CFLAGS) $(DEPFLAGS) -c $< -o $@

# The portable-core objects are the runtime's no-SDL3 configuration (#3734). Compiling them on a
# host that has SDL3 proves nothing about that: the compiler finds SDL3 in its default include
# path, as it found the unconditional SDL3 includes of sched.c, which then stopped every build
# on a host without SDL3. So the gate first has the preprocessor list every header each source
# reaches with the portable flags, found or not (-M -MG), and stops by name when one is an SDL3
# header. A test of whether SDL3 is installed (`__has_include(<SDL3/...>)`) in the source or a
# header it reaches would make that answer depend on the host, so it counts as reaching SDL3 too.
# The answer is the same whether SDL3 is installed, hidden or absent.
PORTABLE_CORE_SDL3_AUDIT_SRCS = $(filter %.c,$(PORTABLE_CORE_SRCS))
portable-core-sdl3-audit: $(TITLE_CONFIG_HEADER)
	$(NK_REQUIRE_POSIX_SHELL)
	@reached=; \
	for src in $(PORTABLE_CORE_SDL3_AUDIT_SRCS); do \
		deps=$$($(CC) $(PORTABLE_CORE_CFLAGS) -I$(TITLE_CONFIG_DIR) -M -MG "$$src") || exit 1; \
		case " $$deps " in *" SDL3/"*|*"/SDL3/"*) reached="$$reached $$src"; continue;; esac; \
		files=$$(printf '%s\n' $$deps | sed -e '/:$$/d' -e '/^\\$$/d'); \
		if grep -qsE '__has_include[[:space:]]*\([[:space:]]*[<"]SDL3/' $$files; then \
			reached="$$reached $$src"; \
		fi; \
	done; \
	if [ -n "$$reached" ]; then \
		echo "portable-core-sdl3-audit: FAIL: these no-SDL3 sources reach an SDL3 header:$$reached" >&2; \
		echo "  Guard the SDL3 use by the runtime that has SDL3 (see NK_HOST_THREADS in src/rt/sched.c)," >&2; \
		echo "  or take the source out of PORTABLE_CORE_SRCS." >&2; \
		exit 1; \
	fi; \
	echo "portable-core-sdl3-audit: PASS: $(words $(PORTABLE_CORE_SDL3_AUDIT_SRCS)) no-SDL3 sources reach no SDL3 header"

portable-core-objects: portable-core-sdl3-audit $(PORTABLE_CORE_OBJS)

# Fixed-width values printed with plain %u/%x/%d compile silently where uint32_t is
# unsigned int and fail on 32-bit newlib targets; the checker reproduces that with a
# shim and a 32-bit long (-m32 on LP64 hosts, see tools/format_portability_check.py).
format-portability-check:
	"$(PYTHON)" tools/format_portability_check.py

# Only the flight recorder embeds the reproducible build identity. A stamp named
# after the identity makes flight_recorder.o rebuild when the commit or
# SOURCE_DATE_EPOCH changes, without touching the other runtime objects.
# The stamp is one of the profile stamps that mk/housekeeping.mk includes as a
# generated makefile, and a new identity's stamp deletes both recorder objects
# (#4889). As a plain prerequisite it did nothing: `.SECONDARY:` with no names
# (mk/public_targets.mk) makes a missing prerequisite with no prerequisites of
# its own count as made, so an incremental build kept the recorder of the last
# identity.
FLIGHT_IDENTITY := $(or $(SR_SOURCE_COMMIT),none)-$(or $(SR_SOURCE_DATE_EPOCH),none)
FLIGHT_IDENTITY_STAMP := $(BUILD_DIR)/.flight-identity-$(FLIGHT_IDENTITY)
$(FLIGHT_IDENTITY_STAMP): $(BUILD_PROFILE_TOOL)
	"$(PYTHON)" $(BUILD_PROFILE_TOOL) stamp --output "$@" --stale-glob ".flight-identity-*" --value "$(FLIGHT_IDENTITY)" --invalidate "$(BUILD_DIR)/flight_recorder.o" --invalidate "$(PORTABLE_CORE_DIR)/flight_recorder.o"

# Explicit rules (not target-specific variables, which would also leak into the
# runtime-profile stamp prerequisite and record a different CFLAGS than it hashes).
$(BUILD_DIR)/flight_recorder.o: src/rt/flight_recorder.c src/rt/recomp.h $(RUNTIME_PROFILE_STAMP) $(FLIGHT_IDENTITY_STAMP)
	$(CC) $(CFLAGS) $(FLIGHT_IDENTITY_DEFS) $(DEPFLAGS) -c $< -o $@

$(PORTABLE_CORE_DIR)/flight_recorder.o: src/rt/flight_recorder.c src/rt/recomp.h $(FLIGHT_IDENTITY_STAMP) $(PORTABLE_CORE_PROFILE_STAMP)
	$(CC) $(PORTABLE_CORE_CFLAGS) $(FLIGHT_IDENTITY_DEFS) $(DEPFLAGS) -c $< -o $@

atrac3p-objects: $(ATRAC3P_OBJS)

# A clear player-target failure when no usable SDK resolved (see the Windows
# branch above), or when an explicit VULKAN_SDK, which skips discovery, is
# unusable. On Linux the Vulkan loader is a system library, so the check is
# an empty recipe and the player links -lvulkan directly.
.PHONY: player-vulkan-check
ifeq ($(OS),Windows_NT)
ifeq ($(NK_TARGET_OS),windows)
# Check before any of the title's Vulkan users can start in parallel. (An Android title's
# Vulkan comes from the NDK.)
VK_SOURCES := $(filter src/rt/gpu_sdl3vk/%,$(RT_SRCS)) src/rt/gui.c src/ui/backend/nk_ui_vk.c
$(addprefix $(BUILD_DIR)/,$(notdir $(VK_SOURCES:.c=.o))): | player-vulkan-check
endif
player-vulkan-check:
	$(if $(strip $(VULKAN_SDK)),,$(error No usable Vulkan SDK found; set VULKAN_SDK to the SDK root (e.g. mingw32-make player VULKAN_SDK=C:/path/to/VulkanSDK/<version>) or install a current SDK))
	@"$(PYTHON)" -c "import sys; sys.path.insert(0, 'tools'); from vulkan_sdk import vulkan_sdk_build_error; sys.exit(vulkan_sdk_build_error(sys.argv[1]) or None)" "$(VULKAN_SDK)"
else
player-vulkan-check: ;
endif

# A clear failure when SDL3 dependency is missing or invalid.
.PHONY: sdl3-check
sdl3-check:
	@"$(PYTHON)" -c "import sys; sys.exit(sys.argv[1] or None)" "$(SDL3_ERROR)"

# libchdr (third_party/libchdr, BSD-3-Clause; see its PROVENANCE.md) reads CHD disc images
# for the import step (src/core/nk_disc_chd.c). It is built once into its own archive with
# upstream's default configuration: the bundled miniz, single-file zstd decompressor and LZMA
# SDK decoder, no assembly, and upstream code compiled without the project's warning flags.
# Only the player, the player UI test binary and the disc-expansion selftest link it; the
# runtime never does.
LIBCHDR_DIR := third_party/libchdr
LIBCHDR_SRCS := $(addprefix $(LIBCHDR_DIR)/src/,libchdr_bitstream.c libchdr_cdrom.c libchdr_chd.c \
	libchdr_codec_avhuff.c libchdr_codec_cdfl.c libchdr_codec_cdlz.c libchdr_codec_cdzl.c \
	libchdr_codec_cdzs.c libchdr_codec_flac.c libchdr_codec_huff.c libchdr_codec_lzma.c \
	libchdr_codec_zlib.c libchdr_codec_zstd.c libchdr_flac.c libchdr_huffman.c) \
	$(LIBCHDR_DIR)/deps/lzma-26.02/src/LzmaDec.c $(LIBCHDR_DIR)/deps/miniz-3.1.2/miniz.c \
	$(LIBCHDR_DIR)/deps/zstd-1.5.7/zstddeclib.c
LIBCHDR_OBJ_DIR := $(BUILD_ROOT)/libchdr
LIBCHDR_OBJS := $(addprefix $(LIBCHDR_OBJ_DIR)/,$(notdir $(LIBCHDR_SRCS:.c=.o)))
LIBCHDR_LIB := $(LIBCHDR_OBJ_DIR)/libnkchdr.a
LIBCHDR_INC := -I$(LIBCHDR_DIR)/include
LIBCHDR_CFLAGS := -std=c99 -O2 $(LIBCHDR_INC) -I$(LIBCHDR_DIR)/deps/lzma-26.02/include \
	-I$(LIBCHDR_DIR)/deps/miniz-3.1.2 -I$(LIBCHDR_DIR)/deps/zstd-1.5.7 \
	-DMINIZ_NO_ARCHIVE_APIS -DMINIZ_NO_DEFLATE_APIS -DMINIZ_NO_STDIO -DMINIZ_NO_TIME
ifneq ($(strip $(REPRODUCIBLE_COMPILE_FLAG)),)
LIBCHDR_CFLAGS += $(REPRODUCIBLE_COMPILE_FLAG)
endif
# The CHD backend over libchdr, compiled into the programs that read CHD.
PLAYER_CHD_SRCS := src/core/nk_disc_chd.c
LIBCHDR_PUBLIC_HDRS := $(wildcard $(LIBCHDR_DIR)/include/libchdr/*.h)

$(LIBCHDR_OBJ_DIR):
	@$(call nk_mkdir,$(LIBCHDR_OBJ_DIR))

# One object per source, from each folder libchdr keeps its sources in. Each records the headers
# it read (DEPFLAGS, included through DEP_FILES), so a header-only re-pin or local delta rebuilds
# the archive. The programs that compile nk_disc_chd.c against libchdr's public headers list them.
$(LIBCHDR_OBJ_DIR)/%.o: $(LIBCHDR_DIR)/src/%.c | $(LIBCHDR_OBJ_DIR)
	$(CC) $(LIBCHDR_CFLAGS) $(DEPFLAGS) -c $< -o $@
$(LIBCHDR_OBJ_DIR)/%.o: $(LIBCHDR_DIR)/deps/lzma-26.02/src/%.c | $(LIBCHDR_OBJ_DIR)
	$(CC) $(LIBCHDR_CFLAGS) $(DEPFLAGS) -c $< -o $@
$(LIBCHDR_OBJ_DIR)/%.o: $(LIBCHDR_DIR)/deps/miniz-3.1.2/%.c | $(LIBCHDR_OBJ_DIR)
	$(CC) $(LIBCHDR_CFLAGS) $(DEPFLAGS) -c $< -o $@
$(LIBCHDR_OBJ_DIR)/%.o: $(LIBCHDR_DIR)/deps/zstd-1.5.7/%.c | $(LIBCHDR_OBJ_DIR)
	$(CC) $(LIBCHDR_CFLAGS) $(DEPFLAGS) -c $< -o $@

$(LIBCHDR_LIB): $(LIBCHDR_OBJS)
	$(AR) rcs $@ $(LIBCHDR_OBJS)

PLAYER_EXE ?= $(BUILD_ROOT)/nakagawa_player$(EXE_EXT)
PLAYER_UI_TEST_EXE ?= $(BUILD_ROOT)/nakagawa_player_ui_test$(EXE_EXT)
PLAYER_CORE_SOURCES := src/core/nk_shared_helpers.c src/core/nk_font.c src/rt/pgf_public.c src/rt/texrepl.c src/rt/texrepl_dds.c src/core/nk_pgf_host.c src/core/nk_iso.c src/core/nk_library.c src/core/nk_launch.c src/core/nk_title_manifest.c src/core/nk_xb.c src/core/nk_input_profile.c src/core/nk_json.c src/core/nk_adhoc_relay.c src/core/nk_cheats.c src/core/nk_psp_crypto.c src/core/nk_psp_keystore.c src/core/nk_psp_builtin_keys.c src/core/nk_psp_aes.c src/core/nk_psp_sha1.c src/core/nk_psp_ec.c src/core/nk_psp_kirk.c src/core/nk_psp_prx.c src/core/nk_psp_kle.c src/core/nk_psp_inflate.c src/core/nk_psp_container.c src/core/nk_psp_amctrl.c src/core/nk_psp_lzrc.c src/core/nk_psp_npumdimg.c src/core/nk_psp_psar_fonts.c src/core/nk_pbp_homebrew.c src/core/nk_disc_expand.c src/core/nk_disc_verify.c src/core/nk_zip.c src/core/nk_steam_shortcuts.c src/core/nk_data_migrate.c src/core/nk_memstick_layout.c src/core/generated/nk_title_catalog.c
PLAYER_RCHEEVOS_SOURCES := $(wildcard third_party/rcheevos/src/*.c) \
	$(wildcard third_party/rcheevos/src/rapi/*.c) \
	$(wildcard third_party/rcheevos/src/rcheevos/*.c) \
	third_party/rcheevos/src/rhash/md5.c
PLAYER_ACHIEVEMENTS_SOURCES := src/core/nk_achievements.c $(PLAYER_RCHEEVOS_SOURCES)
PLAYER_CORE_SRCS := $(PLAYER_CORE_SOURCES) $(PLAYER_PLATFORM_SRC)
PLAYER_NK_UI_SRCS := $(NK_UI_CORE_SRCS) $(NK_UI_EDGE_SRCS) src/ui/backend/nk_ui_sdlr.c $(NK_UI_PLAYER_C5_SRCS) $(NK_UI_PLAYER_HOST_SRCS)
# The player's About page shows "v<version> (MM-DD-YYYY)" (the version itself is
# NK_PLAYER_VERSION in src/player/ui/player_ui_nk.h). The date is
# SOURCE_DATE_EPOCH when the build sets it, else the source commit's time, so
# two builds of one commit show the same date; a tree without git shows
# "dev build". Only the player's compile sees these defines.
# One interpreter start yields both: the date (a "-" placeholder when there is none) and then the
# short commit.
NK_PLAYER_IDENTITY := $(shell "$(PYTHON)" -c "import shutil, subprocess, sys; epoch, commit, git = sys.argv[1:4]; exe = None if epoch else shutil.which(git); out = subprocess.run([exe, 'log', '-1', '--format=%ct'], capture_output=True, text=True).stdout.strip() if exe else ''; print(epoch or (out if out.isdigit() else '-'), commit[:7])" "$(SR_SOURCE_DATE_EPOCH)" "$(SR_SOURCE_COMMIT)" "$(GIT)")
NK_PLAYER_BUILD_EPOCH := $(filter-out -,$(firstword $(NK_PLAYER_IDENTITY)))
NK_PLAYER_BUILD_COMMIT := $(wordlist 2,$(words $(NK_PLAYER_IDENTITY)),$(NK_PLAYER_IDENTITY))
NK_PLAYER_IDENTITY_DEFS := $(if $(NK_PLAYER_BUILD_EPOCH),-DNK_PLAYER_BUILD_EPOCH=$(NK_PLAYER_BUILD_EPOCH)LL,) $(if $(strip $(NK_PLAYER_BUILD_COMMIT)),-DNK_PLAYER_BUILD_COMMIT=\"$(strip $(NK_PLAYER_BUILD_COMMIT))\",)
# The player and its UI test compile those defines in, so a stamp named after them makes both
# relink when the commit or the date changes, as FLIGHT_IDENTITY_STAMP does for the recorder.
PLAYER_IDENTITY_STAMP := $(BUILD_ROOT)/.player-identity-$(or $(subst $() ,_,$(strip $(NK_PLAYER_BUILD_COMMIT))),none)-$(or $(NK_PLAYER_BUILD_EPOCH),none)
# With global .SECONDARY, Make can skip a missing stamp when the player already
# exists. Force only a missing identity so a repeat build leaves the stamp alone.
$(PLAYER_IDENTITY_STAMP): $(if $(wildcard $(PLAYER_IDENTITY_STAMP)),,FORCE)
	@"$(PYTHON)" -c "from pathlib import Path; p = Path(r'$@'); p.parent.mkdir(parents=True, exist_ok=True); [s.unlink() for s in p.parent.glob('.player-identity-*') if s != p]; p.touch()"
# The application identity (APP_NAME and APP_ID, #3395) the player, its UI test and the
# version resources compile in. Each scope owns one stamp file holding the validated pair's
# key (build_profile.app_identity_key), or "default": the build root's for the player, its UI
# test and the player's resource; the title's build folder's for that title's resource. A
# stamp is checked (FORCE) only when a build needs one of its outputs, and rewritten only when
# the identity changed, so a newer stamp rebuilds exactly that scope: building a second title
# never touches the player, a read-only goal or a dry run (-n) changes nothing, and nothing is
# deleted. A folder that holds no stamp of its own has never had a renamed build, so a default
# build there adds no stamp and no step and is unchanged; one that has goes back to "default".
# A missing stamp with no FORCE would not do: .SECONDARY (mk/public_targets.mk) lets Make
# skip a missing prerequisite instead of making it.
nk_app_identity_stamp = $(if $(or $(NK_APP_IDENTITY_KEY),$(wildcard $(1))),$(1))
NK_APP_PLAYER_IDENTITY_STAMP := $(call nk_app_identity_stamp,$(BUILD_ROOT)/.app-identity-player)
NK_APP_TITLE_IDENTITY_STAMP := $(call nk_app_identity_stamp,$(BUILD_DIR)/.app-identity-title)
ifneq ($(NK_APP_PLAYER_IDENTITY_STAMP)$(NK_APP_TITLE_IDENTITY_STAMP),)
$(NK_APP_PLAYER_IDENTITY_STAMP) $(NK_APP_TITLE_IDENTITY_STAMP): FORCE
	"$(PYTHON)" $(BUILD_PROFILE_TOOL) stamp --output "$@" --stale-glob "$(notdir $@)" --value "$(or $(NK_APP_IDENTITY_KEY),default)"
endif
PLAYER_NK_UI_DEFS = -DNK_UI_WITH_SDL -DNK_UI_WITH_SDL3 $(if $(filter yes,$(SDL3_TTF_AVAILABLE)),-DNK_UI_WITH_SDL_TTF,) $(NK_PLAYER_IDENTITY_DEFS)
# A renamed build (APP_NAME and APP_ID, see the Makefile): the player compiles the same
# identity defines as the runtime. A default build adds nothing here.
ifdef NK_APP_IDENTITY_FLAGS
PLAYER_NK_UI_DEFS += $(NK_APP_IDENTITY_FLAGS)
endif
# Check for updates verifies two minisign signatures over each release's checksum file
# (src/player/update_check.h): the Ed25519 one with nk_minisign_verify on the vendored
# Monocypher Ed25519 and BLAKE2b code, and the post-quantum SLH-DSA-SHA2-128s one of
# minisign 2 with nk_minisign2_verify (both in src/core/nk_sig.c).
UPDATE_SIG_SRCS := src/core/nk_sig.c third_party/monocypher/monocypher.c third_party/monocypher/monocypher-ed25519.c
# The update-signing public keys (docs/RELEASE_SIGNING.md): the two minisign public keys
# the owner commits as these files, the Ed25519 one (minisign -G -E) and the
# SLH-DSA-SHA2-128s one (minisign 2's default -G). When both are there, their base64
# lines are compiled into the player and the update check's test as
# NK_UPDATE_SIGNING_KEY and NK_UPDATE_SIGNING_KEY_PQ; when neither is, the build carries
# no key and the player never downloads an update. Only one of the two, or a file that is
# not a minisign public key of its kind (an optional "untrusted comment: " line, then one
# base64 line of "Ed" or "SL", an 8-byte key ID and a 32-byte key), stops the build. The
# keys come only from these committed files, so two builds of one commit embed the same
# keys. The reader takes the file and the two-letter kind; it prints the base64 line, or
# nothing.
NK_UPDATE_KEY_FILE := assets/update_signing_key.pub
NK_UPDATE_KEY_PQ_FILE := assets/update_signing_key_pq.pub
NK_UPDATE_KEY_READER := import base64, sys; lines = [l.strip() for l in open(sys.argv[1], encoding='ascii').read().splitlines() if l.strip()]; key = lines[-1] if 1 <= len(lines) <= 2 and (len(lines) == 1 or lines[0].startswith('untrusted comment: ')) else ''; raw = base64.b64decode(key, validate=True) if len(key) == 56 else b''; print(key if len(raw) == 42 and raw[:2] == sys.argv[2].encode('ascii') else '')
NK_UPDATE_KEY_LINE := $(if $(wildcard $(NK_UPDATE_KEY_FILE)),$(strip $(shell "$(PYTHON)" -c "$(NK_UPDATE_KEY_READER)" "$(NK_UPDATE_KEY_FILE)" Ed)),)
NK_UPDATE_KEY_PQ_LINE := $(if $(wildcard $(NK_UPDATE_KEY_PQ_FILE)),$(strip $(shell "$(PYTHON)" -c "$(NK_UPDATE_KEY_READER)" "$(NK_UPDATE_KEY_PQ_FILE)" SL)),)
ifneq ($(wildcard $(NK_UPDATE_KEY_FILE)),)
ifeq ($(NK_UPDATE_KEY_LINE),)
$(error $(NK_UPDATE_KEY_FILE) is not a minisign public key; see docs/RELEASE_SIGNING.md)
endif
endif
ifneq ($(wildcard $(NK_UPDATE_KEY_PQ_FILE)),)
ifeq ($(NK_UPDATE_KEY_PQ_LINE),)
$(error $(NK_UPDATE_KEY_PQ_FILE) is not a minisign 2 SLH-DSA public key; see docs/RELEASE_SIGNING.md)
endif
endif
ifneq ($(if $(NK_UPDATE_KEY_LINE),yes,no),$(if $(NK_UPDATE_KEY_PQ_LINE),yes,no))
$(error the update-signing keys $(NK_UPDATE_KEY_FILE) and $(NK_UPDATE_KEY_PQ_FILE) are committed together or not at all; see docs/RELEASE_SIGNING.md)
endif
NK_UPDATE_KEY_DEFS := $(if $(NK_UPDATE_KEY_LINE),-DNK_UPDATE_SIGNING_KEY=\"$(NK_UPDATE_KEY_LINE)\" -DNK_UPDATE_SIGNING_KEY_PQ=\"$(NK_UPDATE_KEY_PQ_LINE)\",)
NK_UPDATE_KEY_DEPS := $(wildcard $(NK_UPDATE_KEY_FILE) $(NK_UPDATE_KEY_PQ_FILE))
PLAYER_SRCS := src/player/main.c src/player/player_host.c src/player/player_state.c src/player/input_settings.c src/player/iso_reader.c src/player/player_collection.c src/player/setup_staging.c src/player/package_builder.c src/player/update_check.c src/player/discord_presence.c $(PLAYER_ACHIEVEMENTS_SOURCES) src/player/cover_art.c src/player/steam_art.c src/player/adhoc_servers.c src/core/nk_adhoc_relay_client.c src/core/nk_adhoc_lan_host.c src/player/cheat_db.c src/player/news.c $(UPDATE_SIG_SRCS) $(PLAYER_NK_UI_SRCS) $(PLAYER_CORE_SRCS)
# The UI regression tests and pseudo launcher use the same scripted-event harness.
PLAYER_UI_TEST_SRCS := src/player/player_ui_test.c
PLAYER_INCLUDES := -Isrc/player -Isrc/player/ui -Isrc/ui -Ithird_party/clay -Isrc/core -Isrc/core/generated -Isrc/rt -Ithird_party/monocypher -Ithird_party/rcheevos/include -Ithird_party/rcheevos/src $(SDL3_INC_FLAGS) $(PLAYER_VULKAN_INC)
# Adding a compressed disc image or a PSN package reads every byte of it for its SHA-256
# (nk_disc_file_identity in nk_disc_expand.c). At the player's RUNTIME_OPT default of -O0 that
# hash runs five to six times slower than at -O2 (about 21 s against 4 s per GiB), so this one
# unit is compiled on its own at -O2, like ge.c's GE_CFLAGS; every other player source keeps
# RUNTIME_OPT. CMakeLists.txt gives the same file the same level
# (tools/test_build_system_parity.py).
PLAYER_DISC_EXPAND_OPT ?= -O2
PLAYER_DISC_EXPAND_SRC := src/core/nk_disc_expand.c
PLAYER_DISC_EXPAND_O := $(BUILD_ROOT)/player-objects/nk_disc_expand.o
$(PLAYER_DISC_EXPAND_O): $(PLAYER_DISC_EXPAND_SRC)
	@$(call nk_mkdir,$(@D))
	$(CC) $(PLAYER_DISC_EXPAND_OPT) -Wall -Wextra $(PLAYER_INCLUDES) $(DEPFLAGS) -c $(PLAYER_DISC_EXPAND_SRC) -o $@
-include $(PLAYER_DISC_EXPAND_O:.o=.d)
# A highlighted game's startup clip (PSP_GAME/SND0.AT3, src/player/ui/player_ui_snd0.h) is
# decoded with the runtime's ATRAC import (ATRAC3P_SRCS, FFmpeg n4.4). Those units and the
# player's wrapper over them (player_ui_at3.c) are compiled on their own with the import's
# include paths, which no other player unit sees (its libavutil/ headers would shadow
# others), at the runtime's level for them. CMakeLists.txt builds the same set the same way.
PLAYER_ATRAC_INCLUDES := -Isrc/player/ui -Isrc/rt/atrac3p -Isrc/rt/atrac3p/libavcodec -Isrc/rt/atrac3p/libavutil
PLAYER_ATRAC_SRC := src/player/ui/player_ui_at3.c
PLAYER_ATRAC_DIR := $(BUILD_ROOT)/player-objects/atrac
PLAYER_ATRAC_IMPORT_OBJS := $(patsubst src/rt/atrac3p/%.c,$(PLAYER_ATRAC_DIR)/%.o,$(ATRAC3P_SRCS))
PLAYER_ATRAC_O := $(PLAYER_ATRAC_DIR)/player_ui_at3.o
PLAYER_ATRAC_OBJS := $(PLAYER_ATRAC_IMPORT_OBJS) $(PLAYER_ATRAC_O)
$(PLAYER_ATRAC_IMPORT_OBJS): $(PLAYER_ATRAC_DIR)/%.o: src/rt/atrac3p/%.c
	@$(call nk_mkdir,$(@D))
	$(CC) -O2 -fno-strict-aliasing -w $(PLAYER_ATRAC_INCLUDES) $(DEPFLAGS) -c $< -o $@
$(PLAYER_ATRAC_O): $(PLAYER_ATRAC_SRC) src/player/ui/player_ui_at3.h src/player/ui/player_ui_vorbis.h
	@$(call nk_mkdir,$(@D))
	$(CC) -std=c99 -O2 -Wall -Wextra $(PLAYER_ATRAC_INCLUDES) $(DEPFLAGS) -c $(PLAYER_ATRAC_SRC) -o $@
-include $(PLAYER_ATRAC_OBJS:.o=.d)

PLAYER_H264_DIR := $(BUILD_ROOT)/player-objects/h264
PLAYER_H264_OBJS := $(patsubst $(H264_SUB_DIR)/%.c,$(PLAYER_H264_DIR)/%.o,$(PLAYER_H264_SRCS))
$(PLAYER_H264_OBJS): $(PLAYER_H264_DIR)/%.o: $(H264_SUB_DIR)/%.c
	@$(call nk_mkdir,$(@D))
	$(CC) -I$(H264_SUB_DIR) -O2 -fno-strict-aliasing $(if $(filter %/nk_h264_api.c,$<),-Wall -Wextra,-w) $(H264_SUB_BUILD_FLAGS) $(DEPFLAGS) -c $< -o $@
-include $(PLAYER_H264_OBJS:.o=.d)
PLAYER_H264_LIB := $(PLAYER_H264_DIR)/libh264.a
$(PLAYER_H264_LIB): $(PLAYER_H264_OBJS)
	$(file >$(BUILD_ROOT)/player-h264.rsp,$(subst \,/,$^))
	$(AR) rcs $@ @$(BUILD_ROOT)/player-h264.rsp

# The UI units (the nk_ui core, its SDL edge and renderer backend, and the launcher's screens
# and host pieces) are compiled on their own at NK_UI_OPT (mk/nk_ui.mk), not on the player's
# one compile line at RUNTIME_OPT: layout, text measuring, the draw list and the background
# waves run on every launcher frame (#4027). Each program that compiles them with different
# defines has its own object folder: the player, the UI test build
# (NK_PLAYER_UI_REGRESSION_TEST) and the pseudo-launcher (that define and the generated pseudo
# catalog). CMakeLists.txt gives the same files the same options
# (tools/test_build_system_parity.py).
PLAYER_UI_UNIT_SRCS := $(PLAYER_NK_UI_SRCS)
PLAYER_UI_OBJ_DIR := $(BUILD_ROOT)/player-objects/ui
PLAYER_UI_TEST_OBJ_DIR := $(BUILD_ROOT)/player-objects/ui-test
PLAYER_UI_PSEUDO_OBJ_DIR := $(BUILD_ROOT)/player-objects/ui-pseudo
PLAYER_UI_OBJS := $(patsubst %.c,$(PLAYER_UI_OBJ_DIR)/%.o,$(PLAYER_UI_UNIT_SRCS))
PLAYER_UI_TEST_OBJS := $(patsubst %.c,$(PLAYER_UI_TEST_OBJ_DIR)/%.o,$(PLAYER_UI_UNIT_SRCS))
PLAYER_UI_PSEUDO_OBJS := $(patsubst %.c,$(PLAYER_UI_PSEUDO_OBJ_DIR)/%.o,$(PLAYER_UI_UNIT_SRCS))
PLAYER_UI_UNIT_DEPS = $(PLAYER_IDENTITY_STAMP) $(NK_APP_PLAYER_IDENTITY_STAMP)
PLAYER_UI_UNIT_COMPILE = $(CC) $(NK_UI_OPT) -Wall -Wextra $(PLAYER_NK_UI_DEFS) $(PLAYER_INCLUDES) $(DEPFLAGS)
$(PLAYER_UI_OBJS) $(PLAYER_UI_TEST_OBJS) $(PLAYER_UI_PSEUDO_OBJS): | player-vulkan-check sdl3-check
$(PLAYER_UI_OBJS): $(PLAYER_UI_OBJ_DIR)/%.o: %.c $(PLAYER_UI_UNIT_DEPS)
	@$(call nk_mkdir,$(@D))
	$(PLAYER_UI_UNIT_COMPILE) -c $< -o $@
$(PLAYER_UI_TEST_OBJS): $(PLAYER_UI_TEST_OBJ_DIR)/%.o: %.c $(PLAYER_UI_UNIT_DEPS)
	@$(call nk_mkdir,$(@D))
	$(PLAYER_UI_UNIT_COMPILE) -DNK_PLAYER_UI_REGRESSION_TEST -c $< -o $@
-include $(PLAYER_UI_OBJS:.o=.d) $(PLAYER_UI_TEST_OBJS:.o=.d) $(PLAYER_UI_PSEUDO_OBJS:.o=.d)
PLAYER_LINK_SRCS = $(filter-out $(PLAYER_DISC_EXPAND_SRC) $(PLAYER_UI_UNIT_SRCS),$(PLAYER_SRCS)) $(PLAYER_DISC_EXPAND_O) $(PLAYER_ATRAC_OBJS) $(PLAYER_H264_LIB)
# An absolute BUILD_ROOT is repeated in every UI and ATRAC object path and can push
# the link past the Windows shell limit. Give each program its own GCC response file,
# with forward slashes so GCC does not read Windows separators as escapes.
PLAYER_LINK_RSP := $(BUILD_ROOT)/player-link.rsp
PLAYER_UI_TEST_LINK_RSP := $(BUILD_ROOT)/player-ui-test-link.rsp
PLAYER_UI_PSEUDO_LINK_RSP := $(BUILD_ROOT)/player-ui-pseudo-link.rsp

# Both icon objects come from one rule over a per-target generated script: the player's
# says the build's display name ("Nakagawa Recomp" unless APP_NAME renames it), a title's
# "<display name> (<that name>)" from its manifest (or GAME_NAME when the build has no
# manifest). The version is NK_PLAYER_VERSION. Each script has its scope's application
# identity stamp as a prerequisite, so a build never keeps another name's script.
# windres finds the icon through --include-dir.
ifeq ($(OS),Windows_NT)
NK_VERSION_RESOURCE_TOOL := tools/make_app_icon.py
NK_VERSION_RESOURCE_DEPS := $(NK_VERSION_RESOURCE_TOOL) tools/build_profile.py src/core/nk_platform.h src/player/ui/player_ui_nk.h
$(BUILD_ROOT)/nakagawa_icon.rc: $(NK_VERSION_RESOURCE_DEPS) $(NK_APP_PLAYER_IDENTITY_STAMP)
	"$(PYTHON)" $(NK_VERSION_RESOURCE_TOOL) --version-rc $@ --original-filename "$(notdir $(PLAYER_EXE))" --player
$(BUILD_DIR)/nakagawa_icon.rc: $(NK_VERSION_RESOURCE_DEPS) $(NK_APP_TITLE_IDENTITY_STAMP) $(strip $(TITLE_MANIFEST))
	"$(PYTHON)" $(NK_VERSION_RESOURCE_TOOL) --version-rc $@ --original-filename "$(GAME_NAME)$(EXE_EXT)" $(if $(strip $(TITLE_MANIFEST)),--manifest "$(strip $(TITLE_MANIFEST))",--title-name "$(GAME_NAME)")
$(sort $(PLAYER_ICON_OBJ) $(TITLE_ICON_OBJ)): %/nakagawa_icon.o: %/nakagawa_icon.rc assets/brand/nakagawa.rc assets/brand/nakagawa.ico
	$(WINDRES) --input-format=rc --output-format=coff --include-dir=assets/brand -i $< -o $@
endif

# Only the Windows player and title links need the startup check. Selftests
# that use SDL directly keep the normal import library.
ifeq ($(NK_TARGET_OS),windows)
NK_SDL_STARTUP := src/core/nk_sdl_startup_win32.c
NK_SDL_DELAY := $(BUILD_ROOT)/nk_sdl_delay.a
# The library that the discovery found: an SDL3 folder can keep it in lib/x64 or call it SDL3.lib.
# Without an SDL3 it is empty, and sdl3-check says what to install.
$(NK_SDL_DELAY): tools/stage_runtime_dlls.py $(subst $(nk_space),\ ,$(SDL3_IMPORT_LIB)) | sdl3-check
	"$(PYTHON)" $< --target "$@" --sdl-delay-lib "$(SDL3_IMPORT_LIB)"
NK_SDL_LINK := -Isrc/ui -Ithird_party/clay $(NK_SDL_STARTUP) $(NK_SDL_DELAY) -ldelayimp
# A game has its own copies of the DLLs, so its startup text names another repair.
NK_SDL_GAME_LINK := -DNK_SDL_STARTUP_GAME $(NK_SDL_LINK)
$(PLAYER_EXE) compile: $(NK_SDL_STARTUP) $(NK_SDL_DELAY)
else
NK_SDL_LINK := -lSDL3
NK_SDL_GAME_LINK := $(NK_SDL_LINK)
endif

$(PLAYER_EXE): | player-vulkan-check sdl3-check

$(PLAYER_EXE): $(PLAYER_SRCS) $(PLAYER_UI_OBJS) $(PLAYER_DISC_EXPAND_O) $(PLAYER_ATRAC_OBJS) $(PLAYER_CHD_SRCS) $(LIBCHDR_LIB) $(LIBCHDR_PUBLIC_HDRS) $(PLAYER_IDENTITY_STAMP) $(NK_APP_PLAYER_IDENTITY_STAMP) src/core/nk_disc_expand.h src/core/nk_disc_chd.h src/player/player_state.h src/player/player_host.h src/player/input_settings.h src/player/iso_reader.h src/player/setup_staging.h src/player/ui/player_ui_nk.h src/ui/nk_ui.h src/ui/nk_ui_text.h src/ui/backend/nk_ui_sdlr.h src/player/package_builder.h src/player/update_check.h src/player/discord_presence.h src/player/cover_art.h src/player/steam_art.h src/player/adhoc_servers.h src/player/cheat_db.h src/player/news.h src/core/nk_types.h src/core/nk_font.h src/core/nk_iso.h src/core/nk_library.h src/core/nk_launch.h src/core/nk_title_manifest.h src/core/nk_xb.h src/core/nk_input_profile.h src/core/nk_json.h src/core/generated/nk_title_catalog.h src/core/nk_user_data_schema.h src/core/nk_sig.h $(NK_UPDATE_KEY_DEPS) $(PLAYER_ICON_OBJ)
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(file >$(PLAYER_LINK_RSP),$(subst \,/,$(PLAYER_UI_OBJS) $(PLAYER_LINK_SRCS)))
	$(CC) $(RUNTIME_OPT) -Wall -Wextra $(PLAYER_NK_UI_DEFS) $(NK_UPDATE_KEY_DEFS) $(PLAYER_INCLUDES) $(LDFLAGS) $(PLAYER_VULKAN_LIB) $(PLAYER_GUI_LDFLAGS) $(PLAYER_CHD_SRCS) $(LIBCHDR_INC) @$(PLAYER_LINK_RSP) $(PLAYER_ICON_OBJ) $(NK_SDL_LINK) $(LIBCHDR_LIB) $(PLAYER_EXTRA_LIBS) $(REPRODUCIBLE_LINK_FLAG) $(PLAYER_RUNPATH_FLAGS) -o $@

# Stage the SDL3/SDL3_ttf runtime DLL closure and its licence notices beside
# the player (#421) so launches from Explorer or a plain cmd.exe (no MSYS2 on
# PATH) find the SDL3_ttf the launcher needs.
# NK_LOCAL_BUILD_NOTICES: a player for this computer takes the licence texts of its own
# MSYS2 libraries (tools/package_notices.py); the release staging compares them (#5710).
.PHONY: player
player: export H264_FFMPEG := 1
player: export NK_LOCAL_BUILD_NOTICES := 1
player: $(PLAYER_EXE)
	"$(PYTHON)" tools/stage_runtime_dlls.py --target $(patsubst %/,%,$(dir $(PLAYER_EXE))) --include-ui-fonts --refresh

# linux-portable (#4257, Experimental) writes a tar.gz of the player that runs without a compiler:
# the bundled SDL3 and SDL3_ttf, the fonts, the notices, source/ and the nakagawa-recomp launcher
# (tools/linux_portable.py). LINUX_PORTABLE_OUT moves the output folder.
LINUX_PORTABLE_OUT ?= $(BUILD_ROOT)/linux-portable
linux-portable: player
	"$(PYTHON)" tools/linux_portable.py --player $(PLAYER_EXE) --out-dir $(LINUX_PORTABLE_OUT)

PLAYER_UI_TEST_DEPS := $(PLAYER_DISC_EXPAND_O) $(PLAYER_ATRAC_OBJS) $(PLAYER_UI_TEST_SRCS) $(PLAYER_CHD_SRCS) $(LIBCHDR_LIB) $(LIBCHDR_PUBLIC_HDRS) $(PLAYER_IDENTITY_STAMP) $(NK_APP_PLAYER_IDENTITY_STAMP) src/player/player_ui_test.h src/core/nk_disc_expand.h src/core/nk_disc_chd.h src/player/player_state.h src/player/player_host.h src/player/input_settings.h src/player/iso_reader.h src/player/setup_staging.h src/player/ui/player_ui_nk.h src/ui/nk_ui.h src/ui/nk_ui_text.h src/ui/backend/nk_ui_sdlr.h src/player/package_builder.h src/player/update_check.h src/player/discord_presence.h src/player/cover_art.h src/player/steam_art.h src/player/adhoc_servers.h src/player/cheat_db.h src/player/news.h src/core/nk_types.h src/core/nk_font.h src/core/nk_iso.h src/core/nk_library.h src/core/nk_launch.h src/core/nk_title_manifest.h src/core/nk_xb.h src/core/nk_input_profile.h src/core/nk_json.h src/core/generated/nk_title_catalog.h src/core/nk_user_data_schema.h src/core/nk_sig.h $(NK_UPDATE_KEY_DEPS)
PLAYER_UI_TEST_LINK_FLAGS = $(NK_UPDATE_KEY_DEFS) $(PLAYER_INCLUDES) $(LDFLAGS) $(PLAYER_VULKAN_LIB)
PLAYER_UI_TEST_SUPPORT = $(PLAYER_UI_TEST_SRCS) $(PLAYER_CHD_SRCS) $(LIBCHDR_INC) $(LIBCHDR_LIB) $(NK_SDL_LINK) $(PLAYER_EXTRA_LIBS)
PLAYER_UI_PSEUDO_EXE := $(BUILD_ROOT)/nakagawa_player_ui_pseudo_test$(EXE_EXT)
PLAYER_UI_PSEUDO_DIR := $(BUILD_ROOT)/player-ui-pseudo
PLAYER_UI_PSEUDO_CATALOG := $(PLAYER_UI_PSEUDO_DIR)/nk_ui_pseudo_text.h

$(PLAYER_EXE) $(PLAYER_UI_TEST_EXE) $(PLAYER_UI_PSEUDO_EXE): $(PLAYER_H264_LIB)
$(PLAYER_UI_TEST_EXE) $(PLAYER_UI_PSEUDO_EXE): $(NK_SDL_STARTUP) $(NK_SDL_DELAY) | player-vulkan-check sdl3-check

$(PLAYER_UI_TEST_EXE): export NK_LOCAL_BUILD_NOTICES := 1
$(PLAYER_UI_TEST_EXE): $(PLAYER_SRCS) $(PLAYER_UI_TEST_OBJS) $(PLAYER_UI_TEST_DEPS)
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(file >$(PLAYER_UI_TEST_LINK_RSP),$(subst \,/,$(PLAYER_UI_TEST_OBJS) $(PLAYER_LINK_SRCS)))
	$(CC) $(RUNTIME_OPT) -Wall -Wextra -DNK_PLAYER_UI_REGRESSION_TEST $(PLAYER_NK_UI_DEFS) \
		$(PLAYER_UI_TEST_LINK_FLAGS) @$(PLAYER_UI_TEST_LINK_RSP) $(PLAYER_UI_TEST_SUPPORT) $(REPRODUCIBLE_LINK_FLAG) -o $@
# The build-tools tests run this player with an empty PATH to hide the host's tools, so on
# Windows it finds SDL3 and its closure only in its own folder: stage them there, as the player
# target does (#5295). Elsewhere the system loader finds them without PATH.
ifeq ($(OS),Windows_NT)
	"$(PYTHON)" tools/stage_runtime_dlls.py --target $(patsubst %/,%,$(dir $@)) --include-ui-fonts --refresh
# One call that also makes the player makes it first, order-only (#6229). Each stages the same files into
# the same folder and reads every program and DLL there, and one that is still being written can't be read.
$(PLAYER_UI_TEST_EXE): | $(if $(filter player display-smoke-player showcase-smoke $(PLAYER_EXE),$(MAKECMDGOALS)),player)
endif

$(PLAYER_UI_PSEUDO_CATALOG): src/ui/nk_ui_text.h tests/native/test_player_ui.py
	"$(PYTHON)" tests/native/test_player_ui.py --write-pseudo-catalog "$@"

PLAYER_UI_PSEUDO_DEFS = -DNK_PLAYER_UI_REGRESSION_TEST -I"$(PLAYER_UI_PSEUDO_DIR)" -DNK_UI_TRANSLATION_HEADER=\"nk_ui_pseudo_text.h\"

# An object does not depend on the command it was compiled with, so a changed option, a probed
# feature (SDL3_ttf headers found or not, in PLAYER_NK_UI_DEFS), an include path or a define of
# one program, and a change back, would leave the UI objects as they were. The stamp is a hash of
# the whole compile command of each of the three object sets (the player, its UI test and the
# pseudo-launcher), PLAYER_UI_UNIT_COMPILE and what each adds, so no input of the command can be
# left out of it. The entries are written with $(file ...), as the runtime profile's are: they
# hold quotes and spaces. A profile stamp named after the hash, included by mk/housekeeping.mk like
# the others: a new hash writes its stamp, deletes the old one and deletes the three sets of
# objects (deletion, not a newer time, is what makes them out of date), and Make restarts before
# it looks at them.
# Include the public player aliases that reach these objects through prerequisites.
# Keep their bookkeeping in the shared player build root even when the same invocation
# also prepares a title in BUILD_DIR.
PLAYER_UI_PROFILE_GOALS := player display-smoke-player player-ui-regressions player-ui-pseudo-smoke \
	$(PLAYER_EXE) $(PLAYER_UI_TEST_EXE) $(PLAYER_UI_PSEUDO_EXE) \
	$(PLAYER_UI_OBJS) $(PLAYER_UI_TEST_OBJS) $(PLAYER_UI_PSEUDO_OBJS)
ifdef NK_BUILD_DIR_READY
ifneq ($(filter $(PLAYER_UI_PROFILE_GOALS),$(MAKECMDGOALS)),)
NK_PLAYER_UI_FLAGS_ENTRIES := PLAYER=$(PLAYER_UI_UNIT_COMPILE)$(NEWLINE)TEST=$(PLAYER_UI_UNIT_COMPILE) -DNK_PLAYER_UI_REGRESSION_TEST$(NEWLINE)PSEUDO=$(PLAYER_UI_UNIT_COMPILE) $(PLAYER_UI_PSEUDO_DEFS)
PLAYER_UI_FLAGS_ENTRIES_FILE := $(BUILD_ROOT)/.player-ui-flags-entries
$(file >$(PLAYER_UI_FLAGS_ENTRIES_FILE),$(NK_PLAYER_UI_FLAGS_ENTRIES))
PLAYER_UI_FLAGS_HASH := $(shell "$(PYTHON)" $(BUILD_PROFILE_TOOL) hash --compiler "$(CC)" --entries-file "$(PLAYER_UI_FLAGS_ENTRIES_FILE)")
PLAYER_UI_FLAGS_STAMP := $(BUILD_ROOT)/.player-ui-flags-stamp-$(PLAYER_UI_FLAGS_HASH)
PLAYER_UI_INVALIDATE_LIST := $(BUILD_ROOT)/.player-ui-invalidate.lst
$(PLAYER_UI_FLAGS_STAMP): $(BUILD_PROFILE_TOOL)
	$(file >$(PLAYER_UI_INVALIDATE_LIST),$(PLAYER_UI_OBJS) $(PLAYER_UI_TEST_OBJS) $(PLAYER_UI_PSEUDO_OBJS))
	"$(PYTHON)" $(BUILD_PROFILE_TOOL) stamp --output "$@" --stale-glob ".player-ui-flags-stamp-*" --value "$(PLAYER_UI_FLAGS_HASH)" --invalidate-file "$(PLAYER_UI_INVALIDATE_LIST)"
endif
endif
$(PLAYER_UI_PSEUDO_OBJS): $(PLAYER_UI_PSEUDO_OBJ_DIR)/%.o: %.c $(PLAYER_UI_UNIT_DEPS) $(PLAYER_UI_PSEUDO_CATALOG)
	@$(call nk_mkdir,$(@D))
	$(PLAYER_UI_UNIT_COMPILE) $(PLAYER_UI_PSEUDO_DEFS) -c $< -o $@

$(PLAYER_UI_PSEUDO_EXE): $(PLAYER_SRCS) $(PLAYER_UI_PSEUDO_OBJS) $(PLAYER_UI_TEST_DEPS) $(PLAYER_UI_PSEUDO_CATALOG)
	$(file >$(PLAYER_UI_PSEUDO_LINK_RSP),$(subst \,/,$(PLAYER_UI_PSEUDO_OBJS) $(PLAYER_LINK_SRCS)))
	$(CC) $(RUNTIME_OPT) -Wall -Wextra $(PLAYER_UI_PSEUDO_DEFS) $(PLAYER_NK_UI_DEFS) \
		$(PLAYER_UI_TEST_LINK_FLAGS) @$(PLAYER_UI_PSEUDO_LINK_RSP) $(PLAYER_UI_TEST_SUPPORT) $(REPRODUCIBLE_LINK_FLAG) -o $@

.PHONY: player-ui-pseudo-smoke
player-ui-pseudo-smoke: private export NAKAGAWA_PLAYER_UI_TEST_EXE := $(PLAYER_UI_PSEUDO_EXE)
player-ui-pseudo-smoke: $(PLAYER_UI_PSEUDO_EXE)
	"$(PYTHON)" -X utf8 tests/native/test_player_ui.py --check-pseudo-launcher

# The regressions are independent player processes, so they run as parallel shards
# (tests/native/test_player_ui.py, NAKAGAWA_PLAYER_UI_SHARD): every shard runs side by
# side and together they run each test exactly once. --output-sync keeps each shard's
# report in one piece. The shard rules name their targets literally, so an edit to the
# recipe stays recipe-only for tools/ci_paths.py.
PLAYER_UI_SHARDS := 0 1 2 3
.PHONY: player-ui-regressions player-ui-regressions-shard-0 player-ui-regressions-shard-1 player-ui-regressions-shard-2 player-ui-regressions-shard-3
player-ui-regressions: $(PLAYER_UI_TEST_EXE)
	$(MAKE) --no-print-directory -j$(words $(PLAYER_UI_SHARDS)) --output-sync=target $(addprefix player-ui-regressions-shard-,$(PLAYER_UI_SHARDS))

# Target-specific export puts the variables into the recipe's child process
# environment across platforms, avoiding POSIX shell syntax (e.g. VAR=val cmd)
# that fails under Windows cmd.exe.
player-ui-regressions-shard-0 player-ui-regressions-shard-1 player-ui-regressions-shard-2 player-ui-regressions-shard-3: export NAKAGAWA_PLAYER_UI_TEST_EXE := $(PLAYER_UI_TEST_EXE)
player-ui-regressions-shard-0 player-ui-regressions-shard-1 player-ui-regressions-shard-2 player-ui-regressions-shard-3: export NAKAGAWA_PLAYER_UI_SHARD = $(patsubst player-ui-regressions-shard-%,%,$@)/$(words $(PLAYER_UI_SHARDS))
player-ui-regressions-shard-0 player-ui-regressions-shard-1 player-ui-regressions-shard-2 player-ui-regressions-shard-3:
	"$(PYTHON)" -m unittest discover -s tests/native -p "test_player_ui.py" -v

CHUNK_OBJS = $(patsubst %.c,%.o,$(wildcard $(BUILD_DIR)/$(GAME_NAME)_recomp_*.c))
# --backend=llvm: the LLVM IR half of a chunk is its own object (#330).
CHUNK_OBJS += $(patsubst %.ll,%_ll.o,$(wildcard $(BUILD_DIR)/$(GAME_NAME)_recomp_*.ll))
LIBRARY_OBJS = $(patsubst %.c,%.o,$(wildcard $(BUILD_DIR)/nk_lib_*.c))
# The title link passes its objects through a GCC response file. A package build
# under the player's user-data folder has long object paths, and the expanded list
# overran the Windows command-line limit: the command was cut mid-path and ld
# reported a missing ".../atrac3p" input. GCC reads backslashes in a response file
# as escapes, so the paths are written with forward slashes; BUILD_DIR is already
# refused when it contains whitespace, so each object stays one argument.
LINK_OBJECTS = $(BUILD_DIR)/$(GAME_NAME)_recomp.o $(CHUNK_OBJS) $(LIBRARY_OBJS) $(RT_GE_O) $(RT_OBJS) $(ATRAC3P_OBJS) $(BUILD_DIR)/atrac3p_bridge.o $(TITLE_ICON_OBJ) $(TITLE_ANDROID_OBJ) $(NK_PORT_OBJS)
LINK_OBJECTS_RSP = $(BUILD_DIR)/link-objects.rsp
DEP_FILES = $(patsubst %.o,%.d,$(RT_GE_O) $(RT_OBJS) $(ATRAC3P_OBJS) $(BUILD_DIR)/atrac3p_bridge.o $(PORTABLE_CORE_OBJS) $(LIBCHDR_OBJS) $(CHUNK_OBJS) $(LIBRARY_OBJS) $(BUILD_DIR)/$(GAME_NAME)_recomp.o $(BUILD_DIR)/vfpu_fuzz.o $(NK_PORT_OBJS))
