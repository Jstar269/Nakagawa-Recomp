# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

# Keep compiler-discovered transitive header dependencies beside each object.
DEPFLAGS = -MMD -MP -MF $(@:.o=.d) -MT $@

# Create a directory and its parents in a recipe, the same under cmd.exe and sh, where
# `mkdir -p` is not: `@$(call nk_mkdir,$(BUILD_ROOT))`.
nk_mkdir = "$(PYTHON)" -c "from pathlib import Path; Path('$(1)').mkdir(parents=True, exist_ok=True)"

# An executable linked from source in one compiler run is reused only when its inputs are the
# ones it was linked from (mk/selftests.mk, the production-HLE selftest). File times cover the
# files it reads: the link's own compile lists every header it opened (nk_link_depflags). The command
# line is recorded beside it after each successful link, as a make assignment the next run
# includes, and a different command line (a define, a flag, a source list, the compiler) or a
# missing record or dependency list relinks it whatever the times say: mingw32-make compares
# times to the second, so a time alone cannot tell a flag change in the same second apart.
#
# nk_command_stale(recorded command, current command, dependency list): non-empty when the
# output must be linked again.
nk_command_stale = $(or $(if $(wildcard $(3)),,no-dependency-list),$(if $(strip $(1)),,no-record),$(if $(subst x$(strip $(1)),,x$(strip $(2)))$(subst x$(strip $(2)),,x$(strip $(1))),command-changed))
# nk_record_command(file, variable, command): write `variable := command` to file, escaped so
# that make reads back exactly the command. A dry run (-n) records nothing: it linked nothing.
# Never name that file `<exe>.cmd` or any other Windows PATHEXT suffix (.com .bat .cmd .vbs .js ...): a
# recipe line that runs `<exe>` without its shell finds `<exe>.cmd` first and hands it to cmd.exe, which fails.
nk_hash_char := \#
nk_record_command = $(if $(findstring n,$(firstword -$(MAKEFLAGS))),,$(file >$(1),$(2) := $(subst $$,$$$$,$(subst $(nk_hash_char),\$(nk_hash_char),$(strip $(3))))))
# nk_link_depflags(output): the flags that make one compile-and-link run print the headers of every
# source it compiles to stdout, as one make rule per source for output (redirect it to a file).
# A shared -MF names one file for every source, which each source's compile would overwrite.
nk_link_depflags = -MMD -MP -MT $(1) -MF -
# nk_keep_rules(from, to, target): from the redirected stdout of that link, write to only the lines
# make can read as dependency rules: a line of target's own rule, its continuation lines (one leading
# space), and the phony `header:` lines -MP adds. The linker prints to stdout too (GNU ld's note after
# a warning, `/usr/bin/ld: x.o: note: the message above does not take linker garbage collection into
# account`, reads to make as a static pattern rule and stops it, #4200). The result replaces `to` in one
# step and `from` is removed, the same under cmd.exe and sh (no quote inside but the single quote).
nk_keep_rules = "$(PYTHON)" -c "import os,sys; t=sys.argv[3]; ok=lambda s: s.startswith(t+':') or (s.startswith(' ') and s.strip()!='') or (s.endswith(':') and ' ' not in s.replace(chr(92)+' ','')); keep=[s for s in (l.rstrip(chr(13)) for l in open(sys.argv[1],encoding='utf-8',errors='replace').read().split(chr(10))) if ok(s)]; open(sys.argv[2]+'.part','w',encoding='utf-8',newline=chr(10)).write(chr(10).join(keep)+chr(10)); os.replace(sys.argv[2]+'.part',sys.argv[2]); os.remove(sys.argv[1])" "$(1)" "$(2)" "$(3)"

# Resolve the already-supported SDL3_ttf dependency (the font selftest, the player and the
# pause overlay's text). Linux CI installs sdl3-ttf in the SDL3_ttf job; Windows uses the
# discovered UCRT64 SDK. It is resolved here, before mk/smoke_gates.mk, because the runtime
# profile hashes it: the UI and overlay objects compile with or without NK_UI_WITH_SDL_TTF.
ifeq ($(NK_TARGET_OS),android)
# An Android title loads the APK's own libSDL3_ttf.so by name at run time (nk_ui_ttf.c), so only the
# pinned SDL_ttf headers are needed to build with the text engine: the checkout that sits beside
# SDL's (<deps>/SDL/include, <deps>/SDL_ttf/include; android/app/deps.cmake fetches both), or the
# folder ANDROID_SDL3_TTF_INCLUDE names. Without them the run has no pause menu or dialog text.
ANDROID_SDL3_TTF_INCLUDE ?= $(abspath $(ANDROID_SDL3_INCLUDE)/../../SDL_ttf/include)
SDL3_TTF_AVAILABLE := $(if $(and $(wildcard $(ANDROID_SDL3_TTF_INCLUDE)/SDL3_ttf/SDL_ttf.h),$(wildcard $(ANDROID_SDL3_TTF_INCLUDE)/SDL3_ttf/SDL_textengine.h)),yes)
SDL3_TTF_CFLAGS := -I"$(ANDROID_SDL3_TTF_INCLUDE)"
SDL3_TTF_LIBS :=
else ifeq ($(OS),Windows_NT)
SDL3_TTF_AVAILABLE := $(shell "$(PYTHON)" -c "from pathlib import Path; import sys; root=Path(r'$(SDL3_DIR)'); sys.exit(0 if (root/'include/SDL3_ttf/SDL_ttf.h').is_file() and (root/'lib/libSDL3_ttf.dll.a').is_file() and (root/'bin/SDL3_ttf.dll').is_file() else 1)" && echo yes)
SDL3_TTF_CFLAGS := $(SDL3_INC_FLAGS)
SDL3_TTF_LIBS := $(SDL3_LDFLAGS) -lSDL3_ttf -lSDL3
else
SDL3_TTF_AVAILABLE := $(shell command -v pkg-config >/dev/null 2>&1 && pkg-config --exists sdl3-ttf && echo yes)
SDL3_TTF_CFLAGS := $(shell command -v pkg-config >/dev/null 2>&1 && pkg-config --cflags sdl3-ttf)
SDL3_TTF_LIBS := $(shell command -v pkg-config >/dev/null 2>&1 && pkg-config --libs sdl3-ttf)
endif
