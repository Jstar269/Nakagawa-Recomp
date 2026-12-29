# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors
#
# From the repository root in a devkitPro POSIX shell:
#   make -j4 -f mk/lite_3ds.mk lite-3ds
# The installed PSPDEV supplies the corpus's pinned gu-cube. SDL3 is a
# build-time dependency compiled for 3DS; never use the host SDL installation.
BUILD_ROOT ?= build
LITE_ROOT := $(BUILD_ROOT)/lite-3ds
LITE_TITLE ?= 0
ifeq ($(LITE_TITLE),1)
ifeq ($(strip $(TITLE_MANIFEST)),)
$(error LITE_TITLE_MANIFEST_REQUIRED: pass TITLE_MANIFEST and the existing generated BUILD_DIR)
endif
NK_AOT_PREGENERATED := 1
LITE_APP = $(GAME_NAME)
LITE_OUT = $(LITE_ROOT)/$(GAME_NAME)
LITE_PROGRAM = $(BUILD_DIR)/$(GAME_NAME)_image.bin
LITE_LAYOUT = $(LITE_OUT)/arm/title-layout.h
LITE_LINEAR_BYTES := 4194304
else ifeq ($(LITE_TITLE),0)
BUILD_DIR ?= $(LITE_ROOT)/cube/generated
GAME_NAME := cube
GAME_BASE := 0x08804000
GAME_ELF := $(LITE_ROOT)/cube/input/cube.elf
LITE_APP := gu-cube
LITE_OUT := $(LITE_ROOT)/cube
LITE_PROGRAM := $(GAME_ELF)
LITE_LINEAR_BYTES := 33554432
else
$(error LITE_TITLE must be 0 or 1)
endif
# The name the Homebrew Launcher shows for a disc title.
LITE_SMDH_TITLE ?= $(LITE_APP)
# A 3DS program is mapped from 0x00100000 and the heap starts at 0x04000000, so the whole image
# (code, data and bss) has to fit in between.
LITE_CODE_WINDOW_BYTES := 66060288
PSPDEV ?= /usr/local/pspdev
DEVKITPRO ?= /opt/devkitpro
LITE_SDL_PREFIX ?= $(LITE_ROOT)/sdk/sdl3-3ds-3.4.22-ctru2.7.1
LITE_ARM := $(DEVKITPRO)/devkitARM/bin/arm-none-eabi
LITE_CTRU ?= $(LITE_ROOT)/sdk/libctru-2.7.1-prefix
LITE_SDL := $(LITE_SDL_PREFIX)/lib/libSDL3.a
LITE_TOOLS := $(DEVKITPRO)/tools/bin

.DEFAULT_GOAL := lite-3ds
include Makefile

# Discover the cube chunks after codegen, including on the first build.
.PHONY: lite-3ds lite-3ds-size lite-3ds-abi lite-3ds-image lite-3ds-package
ifeq ($(LITE_TITLE),1)
LITE_VFPU_MANIFEST := assets/vfpu/PROVENANCE.json
LITE_VFPU_TABLES := $(shell "$(PYTHON)" -c "import json; print(' '.join('assets/vfpu/' + row['path'] for row in json.load(open('$(LITE_VFPU_MANIFEST)', encoding='utf-8'))['files']))")
ifeq ($(strip $(LITE_VFPU_TABLES)),)
$(error LITE_VFPU_TABLE_MANIFEST_UNREADABLE)
endif
ifeq ($(wildcard $(BUILD_DIR)/$(GAME_NAME)_recomp.c),)
$(error LITE_TITLE_GENERATED_INPUT_MISSING: $(BUILD_DIR)/$(GAME_NAME)_recomp.c)
endif
ifeq ($(wildcard $(LITE_PROGRAM)),)
$(error LITE_TITLE_IMAGE_MISSING: $(LITE_PROGRAM))
endif
lite-3ds: lite-3ds-package
lite-3ds-size: lite-3ds-image

$(LITE_LAYOUT): $(LITE_PROGRAM) $(TITLE_MANIFEST) tools/title_manifest.py FORCE
	"$(PYTHON)" tools/title_manifest.py "$(TITLE_MANIFEST)" \
		--lite-3ds-layout "$(LITE_PROGRAM)" --output "$@"
else
$(GAME_ELF): tools/homebrew_corpus.py tests/fixtures/homebrew_corpus/corpus.json assets/upstream/pspdev.lock.json
	@mkdir -p "$(@D)"
	@set -e; tmp=$$(mktemp -d "$(@D)/sample.XXXXXX"); \
	trap 'rm -f "$$tmp/cube.elf"; rmdir "$$tmp"' EXIT; \
	"$(PYTHON)" tools/homebrew_corpus.py build gu-cube --pspdev "$(PSPDEV)" --out "$$tmp/cube.elf"; \
	mv "$$tmp/cube.elf" "$@"

lite-3ds lite-3ds-size: $(GAME_ELF)
	+$(MAKE) -f mk/lite_3ds.mk pipeline "$(TITLE_CONFIG_HEADER)"
	+$(MAKE) -f mk/lite_3ds.mk $(if $(filter lite-3ds-size,$@),lite-3ds-image,lite-3ds-package)
endif

LITE_ARCH := -march=armv6k -mtune=mpcore -mfpu=vfp -mfloat-abi=hard -mtp=soft
# Initial gu-cube capacities from PC stack observations and ARM frame sizes.
# The device log measures the actual high-water marks.
LITE_STACK_BYTES := 393216
LITE_CFLAGS := $(LITE_ARCH) -Os -fno-strict-aliasing $(FP_CONTRACT_FLAG) -fstack-clash-protection -ffunction-sections -fdata-sections \
	-fstack-usage -fcallgraph-info=su \
	-D__3DS__ -DSR_LITE_COMPACT_MEMORY -DSR_PUBLIC_SAFE -DSR_FLIGHT_RECORDER_LINKED \
	-DSR_LITE_CORO_STACK_BYTES=$(LITE_STACK_BYTES) -DSR_LITE_MAIN_STACK_BYTES=$(LITE_STACK_BYTES) \
	-Isrc/core -Isrc/rt -Isrc/ui -Isrc/rt/overlay -Ithird_party/clay -I$(BUILD_DIR) \
	-I$(LITE_CTRU)/include -I$(LITE_SDL_PREFIX)/include $(HLE_INCLUDES)
ifeq ($(LITE_TITLE),1)
LITE_CFLAGS += -include "$(LITE_LAYOUT)" -DSR_LITE_LINEAR_HEAP_BYTES=$(LITE_LINEAR_BYTES)
endif

# Start with the software core and the normal HLE registry. Keep the real guest
# scheduler, module loader, decoder interfaces and audio backend. The null H.264
# selection visibly refuses video on this build. GUI and OS services come from
# libctru; none of the desktop launcher, graphics backends or overlay is used.
LITE_RT := $(PORTABLE_CORE_SRCS) $(HLE_SRCS) \
	src/rt/driver.c src/rt/sched.c src/rt/ge_capture.c src/rt/ace.c \
	src/rt/audio_resample.c src/rt/audio_sdl3.c src/rt/atrac3p_bridge.c $(ATRAC3P_SRCS) \
	src/rt/mp3_bridge.c src/rt/nk_jpeg.c src/rt/flash0_font.c src/rt/prx_loader.c src/rt/psmf_producer.c \
	src/rt/fbcap.c src/rt/fbcap_policy.c src/rt/replay_checkpoint.c src/rt/cheats.c \
	src/rt/videorec.c src/rt/texrepl.c src/rt/texrepl_dds.c src/rt/osk_win.c src/rt/osk_text_entry.c src/rt/osk_overlay.c \
	src/rt/nkstate.c src/rt/msgdialog_overlay.c src/rt/dialog_ui.c
LITE_CORE := nk_platform_n3ds nk_shared_helpers nk_input_profile nk_font nk_json \
	nk_xb nk_zip nk_psp_inflate nk_cheats nk_adhoc_net nk_adhoc_relay
LITE_SRCS := $(sort $(LITE_RT) $(PGD_CRYPTO_SRCS) $(addprefix src/core/,$(addsuffix .c,$(LITE_CORE))) \
	src/platform/n3ds/lite_main.c src/platform/n3ds/lite_present.c)
LITE_OBJS := $(LITE_SRCS:%.c=$(LITE_OUT)/arm/%.o)
LITE_GENERATED := $(wildcard $(BUILD_DIR)/$(GAME_NAME)_recomp*.c)
ifeq ($(LITE_TITLE),1)
LITE_GENERATED += $(wildcard $(BUILD_DIR)/nk_lib_*.c)
endif
LITE_GUEST_OBJS := $(patsubst $(BUILD_DIR)/%.c,$(LITE_OUT)/arm/generated/%.o,$(LITE_GENERATED))
LITE_ELF := $(LITE_OUT)/$(LITE_APP).elf
LITE_SMDH := $(LITE_OUT)/$(LITE_APP).smdh
LITE_3DSX := $(LITE_OUT)/$(LITE_APP).3dsx

LITE_DRIVER_CFLAGS := -Dmain=nk_lite_driver_main
LITE_GE_CFLAGS := -O2
LITE_GENERATED_CFLAGS := -fno-var-tracking -ftrack-macro-expansion=0
# A change to the compiler, its flags or LITE_INPUT_DIGEST recompiles the objects. Build for 3DS
# passes a digest of the sources and libraries there, because a release dates its files at the
# source commit: a newer file can have an older date than an object.
LITE_INPUT_DIGEST ?=
LITE_COMPILE_HASH := $(shell "$(PYTHON)" $(BUILD_PROFILE_TOOL) hash --compiler "$(LITE_ARM)-gcc" \
	--entry "flags=$(LITE_CFLAGS)" --entry "driver=$(LITE_DRIVER_CFLAGS)" --entry "generated=$(LITE_GENERATED_CFLAGS)" \
	--entry "ge=$(LITE_GE_CFLAGS)" --entry "inputs=$(LITE_INPUT_DIGEST)")
ifeq ($(strip $(LITE_COMPILE_HASH)),)
$(error Could not calculate the Lite ARM compile profile)
endif
LITE_COMPILE_STAMP := $(LITE_OUT)/arm/.lite-compile-$(LITE_COMPILE_HASH)
# With global .SECONDARY (mk/public_targets.mk), make can take a missing stamp for made and keep
# the objects of the last flags. FORCE makes a missing one; a repeat build leaves it alone.
$(LITE_COMPILE_STAMP): $(BUILD_PROFILE_TOOL) $(if $(wildcard $(LITE_COMPILE_STAMP)),,FORCE)
	"$(PYTHON)" $(BUILD_PROFILE_TOOL) stamp --output "$@" --stale-glob ".lite-compile-*" --value "$(LITE_COMPILE_HASH)"

$(LITE_OUT)/arm/src/rt/driver.o: private LITE_CFLAGS += $(LITE_DRIVER_CFLAGS)
$(LITE_OUT)/arm/src/rt/ge.o: private LITE_CFLAGS += $(LITE_GE_CFLAGS)
$(LITE_OUT)/arm/%.o: %.c $(LITE_COMPILE_STAMP) $(TITLE_CONFIG_HEADER) $(LITE_LAYOUT)
	@mkdir -p "$(@D)"
	$(LITE_ARM)-gcc $(LITE_CFLAGS) -MMD -MP -c "$<" -o "$@"
$(LITE_OUT)/arm/generated/%.o: $(BUILD_DIR)/%.c $(LITE_COMPILE_STAMP) $(BUILD_DIR)/$(GAME_NAME)_recomp_opt.mk $(LITE_LAYOUT)
	@mkdir -p "$(@D)"
	$(LITE_ARM)-gcc $(LITE_CFLAGS) $(RECOMP_UNIT_OPT) $(LITE_GENERATED_CFLAGS) -MMD -MP -c "$<" -o "$@"
-include $(LITE_OBJS:.o=.d) $(LITE_GUEST_OBJS:.o=.d)

# The SDK's generic 3dsx.specs selects the ARMv7 DMB instruction. ARM11 uses
# libgcc's CP15 barrier. Use the installed ARMv6K helper spec and 3DS startup
# object with the original SDK link script; its .crt0 is first in .text.
LITE_CRT0 := $(shell $(LITE_ARM)-gcc $(LITE_ARCH) -print-file-name=3dsx_crt0.o)
LITE_SCRIPT := $(shell $(LITE_ARM)-gcc $(LITE_ARCH) -print-file-name=3dsx.ld)
# The objects go through a response file, because the names of a title's many
# generated units are longer than a Windows command line can be. The stamp
# relinks when a library changed, whatever its date. FORCE makes make look for
# an SDL3 that is not there; it would take a finished program for up to date.
$(LITE_ELF): $(LITE_OBJS) $(LITE_GUEST_OBJS) $(LITE_SDL) $(LITE_CTRU)/lib/libctru.a $(LITE_CRT0) $(LITE_SCRIPT) $(LITE_COMPILE_STAMP) mk/lite_3ds.mk $(if $(wildcard $(LITE_SDL)),,FORCE)
	$(file >$(@:.elf=.rsp),$(subst \,/,$(LITE_OBJS) $(LITE_GUEST_OBJS)))
	$(LITE_ARM)-gcc $(LITE_ARCH) -specs=sync-cp15dmb.specs \
		-Wl,-T,"$(LITE_SCRIPT)",-d,--emit-relocs,--use-blx,--gc-sections \
		-Wl,--require-defined=__sync_synchronize_cp15dmb,-Map,"$(@:.elf=.map)" \
		-Wl,--wrap=exit,--wrap=_Exit,--wrap=ge_run_list_until,--wrap=mappableInit \
		"$(LITE_CRT0)" @"$(@:.elf=.rsp)" $(LITE_SDL) $(LITE_CTRU)/lib/libctru.a -lm -o "$@"

# Check the merged ELF, which also carries the ISA of extracted SDK members.
lite-3ds-abi: $(LITE_ELF)
	@set -eu; attrs=$$(LC_ALL=C $(LITE_ARM)-readelf -A "$<"); \
	printf '%s\n' "$$attrs"; \
	for field in 'Tag_CPU_arch: v6K' 'Tag_ARM_ISA_use: Yes' 'Tag_THUMB_ISA_use: Thumb-1' \
	             'Tag_FP_arch: VFPv2' 'Tag_ABI_VFP_args: VFP registers'; do \
		printf '%s\n' "$$attrs" | grep -Fxq "  $$field" || \
			{ echo "LITE_ARM11_ABI_REFUSED: expected $$field" >&2; exit 1; }; \
	done; \
	$(LITE_ARM)-nm "$<" | awk '$$3 == "__sync_synchronize" { alias = $$1 } \
		$$2 == "T" && $$3 == "__sync_synchronize_cp15dmb" { code = $$1 } \
		END { if (!length(code) || code ~ /^0+$$/ || alias != code) { \
			print "LITE_ARM11_BARRIER_REFUSED" > "/dev/stderr"; exit 1 } }'

lite-3ds-image: $(LITE_ELF) $(LITE_PROGRAM) lite-3ds-abi
	$(LITE_ARM)-size @"$(<:.elf=.rsp)" "$<"
	$(LITE_ARM)-readelf -lW "$<"
	@set -eu; \
	start=$$($(LITE_ARM)-nm "$<" | awk '$$3 == "__start__" {print "0x" $$1}'); \
	end=$$($(LITE_ARM)-nm "$<" | awk '$$3 == "__end__" {print "0x" $$1}'); \
	test -n "$$start" && test -n "$$end"; \
	image=$$(( (end - start + 4095) / 4096 * 4096 )); \
	if [ "$$image" -gt $(LITE_CODE_WINDOW_BYTES) ]; then \
		echo "LITE_CODE_WINDOW_EXCEEDED: $$image of $(LITE_CODE_WINDOW_BYTES) bytes" >&2; exit 1; \
	fi; \
	low=0; \
	if [ "$(LITE_TITLE)" = 1 ]; then \
		low=$$(awk '$$2 == "SR_LITE_FLAT_IMAGE_BYTES" {print $$3}' "$(LITE_LAYOUT)"); \
		test -n "$$low"; \
	fi; \
	guest=$$(( 32 * 1048576 + 2 * 1048576 + 16384 + low )); \
	stacks=$$(( $(LITE_STACK_BYTES) + 3 * ($(LITE_STACK_BYTES) + 4096) )); \
	guards=$$(( 4 * 65536 )); \
	workers=$$(( 2 * 80 * 1024 )); \
	linear=$(LITE_LINEAR_BYTES); \
	input=$$(wc -c < "$(LITE_PROGRAM)"); \
	vfpu=0; \
	for file in $(LITE_VFPU_TABLES); do vfpu=$$((vfpu + $$(wc -c < "$$file"))); done; \
	app_heap=$$((124 * 1048576 - image - linear)); \
	if [ "$$app_heap" -gt 100663296 ]; then app_heap=100663296; fi; \
	free=$$((app_heap - guest - stacks - workers - input - vfpu)); \
	printf 'Lite size budget (bytes)\n  application ceiling: %u\n  page-rounded native image: %u\n  guest backing: %u\n  main + three guest stack backings with alignment: %u\n  four unmapped stack guard bands (virtual only): %u\n  two SDL scheduler worker stacks: %u\n  libctru linear heap including framebuffers: %u\n  temporary guest input: %u\n  VFPU lookup tables: %u\n  remaining for other host allocations: %d\n' \
		130023424 "$$image" "$$guest" "$$stacks" "$$guards" "$$workers" "$$linear" "$$input" "$$vfpu" "$$free"; \
	test "$$free" -gt 0 || { echo 'LITE_MEMORY_BUDGET_EXCEEDED' >&2; exit 1; }

$(LITE_SMDH): $(LITE_CTRU)/default_icon.png $(LITE_COMPILE_STAMP) mk/lite_3ds.mk | lite-3ds-image
	@mkdir -p "$(@D)"
ifeq ($(LITE_TITLE),1)
	$(LITE_TOOLS)/smdhtool --create "$(LITE_SMDH_TITLE)" 'Single-title Nakagawa Lite' 'Nakagawa Recomp' "$<" "$@"
else
	$(LITE_TOOLS)/smdhtool --create 'GU Cube' 'PSPSDK gu-cube on Nakagawa Lite' 'Nakagawa Recomp' "$<" "$@"
endif
# The cube carries its pinned sample in RomFS. A disc title reads its program
# and data from SD. Both RomFS routes carry the identity of the native ELF.
$(LITE_3DSX): $(LITE_ELF) $(LITE_SMDH) $(LITE_PROGRAM) $(LITE_VFPU_TABLES) $(LITE_VFPU_MANIFEST) | lite-3ds-image
	@set -eu; d=$$(mktemp -d "$(@D)/romfs.XXXXXX"); \
	trap 'rm -f "$$d/program.elf" "$$d/build.txt"; if [ -d "$$d/vfpu" ]; then rm -f "$$d/vfpu/"*.dat "$$d/vfpu/PROVENANCE.json"; rmdir "$$d/vfpu"; fi; rmdir "$$d"' EXIT; \
	$(if $(filter 0,$(LITE_TITLE)),cp "$(LITE_PROGRAM)" "$$d/program.elf";,mkdir "$$d/vfpu"; cp $(LITE_VFPU_TABLES) "$(LITE_VFPU_MANIFEST)" "$$d/vfpu/";) \
	digest=$$(sha256sum "$<" | cut -d' ' -f1); \
	set -- $$($(LITE_ARM)-size "$<" | awk 'NR == 2 {print $$1, $$2, $$3}'); \
	test "$$#" -eq 3; \
	printf 'NK_LITE_BUILD_V1 %s %s %s %s\n' "$$digest" "$$1" "$$2" "$$3" > "$$d/build.txt"; \
	$(LITE_TOOLS)/3dsxtool "$<" "$@" --smdh="$(LITE_SMDH)" --romfs="$$d"
lite-3ds-package: $(LITE_3DSX)
