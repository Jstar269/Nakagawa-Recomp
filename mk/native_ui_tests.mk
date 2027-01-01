# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2025-2026 the psp-recomp authors
# Copyright (C) 2026 the Nakagawa Recomp authors
# Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
# Modified by Nakagawa Recomp contributors since 2026-07-19.
# See NOTICE.md for upstream lineage and modification provenance.

# Split out of the root Makefile (#1531), text unchanged: the nk_ui and player UI test binaries and the parser fuzz target.
# The root Makefile includes it at a fixed point among its mk/ files; make reads them in that order, so moving the include can change what `:=` assignments and rule prerequisites see.

# $(1) object directory, $(2) compile flags. Objects compile in source order, one recipe line
# each, and the first failure stops the recipe, as it stopped each per-binary compile before.
# Separate lines rather than `cc ... && cc ... && true`: cmd.exe has no `true`, so under the
# cmd.exe fallback the chain compiled every object and then failed (#368).
define NC_COMPILE_OBJECTS
@"$(PYTHON)" -c "import os, sys; os.makedirs(sys.argv[1], exist_ok=True)" $(1)
$(foreach s,$(NC_SOURCES),$(CC) $(2) -c $(s) -o $(1)/$(notdir $(s:.c=.o))$(NEWLINE))
endef

native-core-objects-core:
	$(call NC_COMPILE_OBJECTS,$(NC_OBJ_DIR)/core,$(NC_CFLAGS_CORE))

native-core-objects-player:
	$(call NC_COMPILE_OBJECTS,$(NC_OBJ_DIR)/player,$(NC_CFLAGS_PLAYER))

# Test-binary recipes, shared by the standalone *-test-bin targets and native-core-tests.
define PLAYER_STATE_TEST_BIN_CMD
$(CC) -std=c99 -Wall -Wextra -DNK_TITLE_MANIFEST_TEST_SEAMS -DNK_SAVES_TEST_SEAMS -DNK_PLAYER_STATE_TEST_SEAMS -DPYTHON_VERSION_PROBE_TIMEOUT_MS=120000 -Isrc/core -Isrc/core/generated -Isrc/rt -Isrc/player -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
	$(if $(NK_SESSION_RUNTIME),-DNK_SESSION_RUNTIME=\"$(abspath $(NK_SESSION_RUNTIME))\") \
	$(PLAYER_CORE_SOURCES) $(PLAYER_PLAT_SOURCES) src/player/input_settings.c src/player/player_state.c src/player/discord_presence.c src/player/cover_art.c src/player/iso_reader.c src/player/player_collection.c src/player/package_builder.c src/player/setup_staging.c \
	src/core/nk_adhoc_lan_host.c src/player/cheat_db.c tests/native/native_test_isolation.c tests/native/test_player_state.c $(PLAYER_EXTRA_LIBS) -o $(BUILD_ROOT)/test_player_state$(EXE_EXT)
endef

define INPUT_SETTINGS_TEST_BIN_CMD
$(CC) $(NC_CFLAGS_PLAYER) -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(NC_OBJS_PLAYER) src/player/input_settings.c \
	tests/native/native_test_isolation.c tests/native/test_input_settings.c $(PLAYER_PLATFORM_LIBS) -o $(BUILD_ROOT)/test_input_settings$(EXE_EXT)
endef

# The platform file is compiled here with its stop seam (NK_PLATFORM_STOP_TEST_SEAM,
# nk_platform.h), which names a child the host does not end, in place of the shared object.
define PACKAGE_BUILDER_TEST_BIN_CMD
$(CC) $(NC_CFLAGS_PLAYER) -DNK_PLAYER_UI_REGRESSION_TEST -DNK_PLATFORM_STOP_TEST_SEAM -DPYTHON_VERSION_PROBE_TIMEOUT_MS=3000 -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(filter-out $(NC_OBJ_DIR)/player/$(notdir $(PLAYER_PLATFORM_SRC:.c=.o)),$(NC_OBJS_PLAYER)) $(PLAYER_PLATFORM_SRC) src/player/package_builder.c \
	tests/native/native_test_isolation.c tests/native/test_package_builder.c $(PLAYER_EXTRA_LIBS) $(PACKAGE_BUILDER_WRAP_KILL) -o $(BUILD_ROOT)/test_package_builder$(EXE_EXT)
endef

# Check for updates: answers from a fake transport and the recorded Releases API fixture,
# never the internet (AGENTS.md section 5). Runs from the repository root for the fixture.
# It signs with TEST-ONLY keys of its own (NK_SIG_TEST_SIGNER compiles in the TEST-ONLY
# SLH-DSA signer; nk_sig.c alone is built at -O2, which keeps its signing to seconds)
# and, when the build embeds the update-signing keys, checks that the embedded keys
# read back.
# Discord status (#2259): the protocol on a fake transport, and on Windows a fake pipe
# server of its own (a test-only pipe name). It never opens Discord's own pipes.
define DISCORD_PRESENCE_TEST_BIN_CMD
$(CC) $(NC_CFLAGS_PLAYER) -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(NC_OBJS_PLAYER) src/player/discord_presence.c \
	tests/native/native_test_isolation.c tests/native/test_discord_presence.c $(PLAYER_PLATFORM_LIBS) -o $(BUILD_ROOT)/test_discord_presence$(EXE_EXT)
endef

define UPDATE_CHECK_TEST_BIN_CMD
$(CC) $(NC_CFLAGS_CORE) -O2 -DNK_SIG_TEST_SIGNER -Ithird_party/monocypher -c src/core/nk_sig.c -o $(BUILD_ROOT)/nk_sig_test_signer.o
	$(CC) $(NC_CFLAGS_PLAYER) -DNK_SIG_TEST_SIGNER -Ithird_party/monocypher $(NK_UPDATE_KEY_DEFS) -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(NC_OBJS_PLAYER) src/player/package_builder.c src/player/update_check.c $(BUILD_ROOT)/nk_sig_test_signer.o $(filter-out src/core/nk_sig.c,$(UPDATE_SIG_SRCS)) \
	tests/native/native_test_isolation.c tests/native/test_update_check.c $(PLAYER_EXTRA_LIBS) -o $(BUILD_ROOT)/test_update_check$(EXE_EXT)
endef

# The route tests of the opt-in online features run a server of their own on 127.0.0.1 (#4757);
# Windows needs Winsock for it, Linux nothing more.
LOOPBACK_TEST_LIBS := $(if $(filter windows,$(NK_TARGET_OS)),-lws2_32,)

# The cover art route test decodes the cover it installed with the library page's own PNG
# decoder (src/ui/nk_ui_image.c, #4776).
define COVER_ART_TEST_BIN_CMD
$(CC) $(NC_CFLAGS_PLAYER) -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(NC_OBJS_PLAYER) src/player/package_builder.c src/player/cover_art.c src/player/steam_art.c -Isrc/ui src/ui/nk_ui_image.c \
	tests/native/native_test_isolation.c tests/native/test_cover_art.c $(PLAYER_EXTRA_LIBS) $(LOOPBACK_TEST_LIBS) -o $(BUILD_ROOT)/test_cover_art$(EXE_EXT)
endef

define NEWS_TEST_BIN_CMD
$(CC) $(NC_CFLAGS_PLAYER) -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(NC_OBJS_PLAYER) src/player/package_builder.c src/player/news.c \
	tests/native/native_test_isolation.c tests/native/test_news.c $(PLAYER_EXTRA_LIBS) $(LOOPBACK_TEST_LIBS) -o $(BUILD_ROOT)/test_news$(EXE_EXT)
endef

.PHONY: news-selftest
news-selftest: native-core-objects-player
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(call NEWS_TEST_BIN_CMD)
	$(BUILD_ROOT_RUN)/test_news$(EXE_EXT)

# The Online play server list (src/player/adhoc_servers.c, #1139): fetched only with Online play
# on, and checked as untrusted input. The transport is an in-process fake; nothing goes online.
# The console ID cases (New console ID) write a synthetic registry file in a temporary root.
define ADHOC_SERVERS_TEST_BIN_CMD
$(CC) $(NC_CFLAGS_PLAYER) -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(NC_OBJS_PLAYER) src/player/package_builder.c src/player/adhoc_servers.c \
	tests/native/native_test_isolation.c tests/native/test_adhoc_servers.c $(PLAYER_EXTRA_LIBS) $(LOOPBACK_TEST_LIBS) -o $(BUILD_ROOT)/test_adhoc_servers$(EXE_EXT)
endef

.PHONY: adhoc-servers-selftest
adhoc-servers-selftest: native-core-objects-player
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(call ADHOC_SERVERS_TEST_BIN_CMD)
	$(BUILD_ROOT_RUN)/test_adhoc_servers$(EXE_EXT)

player-state-test-bin:
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(call PLAYER_STATE_TEST_BIN_CMD)

# osk-overlay-paint-selftest - the in-window on-screen keyboard drawn over a synthetic frame
# (src/rt/osk_overlay_paint.c): the highlight, a dimmed key, the text field, and an unchanged
# frame while closed. SDL3 software renderer, no window. Writes the frame as a BMP into build/
# for the visual check. Needs SDL3, so it runs with the player UI tests.
osk-overlay-paint-selftest:
	$(CC) -std=c11 -O2 -Wall -Wextra -Isrc/rt $(SDL3_INC_FLAGS) \
		-o $(BUILD_DIR)/osk_overlay_paint_selftest$(EXE_EXT) \
		tests/native/osk_overlay_paint_selftest.c src/rt/osk_overlay.c src/rt/osk_overlay_paint.c $(LDFLAGS) $(LIBS)
	$(BUILD_DIR)/osk_overlay_paint_selftest$(EXE_EXT) $(BUILD_DIR)/osk_overlay_paint_selftest.bmp

# SDL3_TTF_AVAILABLE, SDL3_TTF_CFLAGS and SDL3_TTF_LIBS come from mk/build_common.mk.
.PHONY: ui-font-selftest
ifeq ($(SDL3_TTF_AVAILABLE),yes)
ui-font-selftest:
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(CC) -std=c11 -Wall -Wextra -Werror -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(SDL3_TTF_CFLAGS) tests/native/test_ui_font_assets.c \
		-o $(BUILD_ROOT)/test_ui_font_assets$(EXE_EXT) $(SDL3_TTF_LIBS)
	$(BUILD_ROOT_RUN)/test_ui_font_assets$(EXE_EXT) \
		$(UI_FONTS)/noto-sans-jp/NotoSansJP-Regular.ttf \
		$(UI_FONTS)/chakra-petch/ChakraPetch-SemiBold.ttf
else
ui-font-selftest:
	@echo "SKIP: UI font native selftest requires the SDL3_ttf development package (sdl3-ttf on Linux or the MSYS2 SDL3_ttf import library on Windows)."
endif

# Player UI tests link SDL3 (software renderer, no window), so they run where the
# player itself builds rather than in the SDL-free native-core-tests set. The
# optional UI font selftest reports a named skip when SDL3_ttf is unavailable.
player-ui-tests: osk-overlay-paint-selftest ui-font-selftest nk-ui-player-screens-selftest nk-ui-overlay-screens-selftest nk-ui-overlay-host-selftest launcher-secret-selftest player-art-selftest
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(CC) -std=c99 -Wall -Wextra $(PLAYER_INCLUDES) $(LDFLAGS) tests/native/test_ui_clip.c -lSDL3 \
		-o $(BUILD_ROOT)/test_ui_clip$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_ui_clip$(EXE_EXT)
	$(CC) -std=c99 -O2 -Wall -Wextra -Werror -DPLAYER_UI_MUSIC_TEST_SEAMS -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(PLAYER_INCLUDES) $(LDFLAGS) \
		tests/native/test_player_ui_music.c src/player/ui/player_ui_music.c src/player/ui/player_ui_vorbis.c -lSDL3 -lm \
		-o $(BUILD_ROOT)/test_player_ui_music$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_player_ui_music$(EXE_EXT) $(PLAYER_ASSETS)/music/launcher/ChillLofi.ogg
	$(CC) -std=c99 -O2 -Wall -Wextra -Werror -DPLAYER_UI_SND0_TEST_SEAMS -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(PLAYER_INCLUDES) $(LDFLAGS) \
		tests/native/test_player_ui_snd0.c src/player/ui/player_ui_snd0.c src/player/ui/player_ui_music.c \
		src/player/ui/player_ui_vorbis.c $(PLAYER_ATRAC_OBJS) -lSDL3 -lm \
		-o $(BUILD_ROOT)/test_player_ui_snd0$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_player_ui_snd0$(EXE_EXT)

player-art-selftest: $(PLAYER_ATRAC_OBJS) $(PLAYER_H264_LIB)
	$(CC) -std=c99 -Wall -Wextra -Werror -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(PLAYER_INCLUDES) $(LDFLAGS) tests/native/test_player_ui_art.c \
		$(NK_UI_PLAYER_HOST_SRCS) $(PLAYER_ATRAC_OBJS) $(PLAYER_H264_LIB) src/ui/nk_ui_image.c src/ui/nk_ui_assets.c -lSDL3 -lm \
		-o $(BUILD_ROOT)/test_player_ui_art$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_player_ui_art$(EXE_EXT)

.PHONY: nk-ui-player-screens-capture
ifeq ($(SDL3_TTF_AVAILABLE),yes)
ifeq ($(strip $(NK_UI_CAPTURE_DIR)),)
nk-ui-player-screens-capture:
	$(error set NK_UI_CAPTURE_DIR to a directory for synthetic screen captures)
else
nk-ui-player-screens-capture: export SDL_VIDEODRIVER := dummy
nk-ui-player-screens-capture: export SDL_RENDER_DRIVER := software
nk-ui-player-screens-capture:
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(CC) -std=c99 $(NK_UI_OPT) -Wall -Wextra -Wpedantic -Werror -DNK_UI_WITH_SDL -DNK_UI_WITH_SDL_TTF -DNK_UI_SCREEN_CAPTURE \
		-Isrc/core -Isrc/player -Isrc/ui -Isrc/player/ui -Ithird_party/clay $(SDL3_TTF_CFLAGS) \
		-DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		$(NK_UI_CORE_SRCS) src/ui/nk_ui_ttf.c src/ui/backend/nk_ui_sdlr.c \
		$(filter-out src/player/ui/player_ui_nk.c,$(NK_UI_PLAYER_C5_SRCS)) \
		tests/native/test_player_screens.c $(SDL3_TTF_LIBS) -lm \
		-o $(BUILD_ROOT)/test_player_screens_capture$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_player_screens_capture$(EXE_EXT) --capture-dir="$(NK_UI_CAPTURE_DIR)"
endif
else
nk-ui-player-screens-capture:
	@echo "SKIP: offscreen screen captures require the SDL3_ttf development package"
endif

input-settings-test-bin: native-core-objects-player
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(call INPUT_SETTINGS_TEST_BIN_CMD)

package-builder-test-bin: native-core-objects-player
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(call PACKAGE_BUILDER_TEST_BIN_CMD)

.PHONY: clay-layout-selftest
clay-layout-selftest:
	@$(call nk_mkdir,$(BUILD_DIR))
	$(CC) -std=c99 -Wall -Wextra -Ithird_party/clay -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		-o $(BUILD_DIR)/clay_layout_selftest$(EXE_EXT) tests/native/test_clay_layout.c
	$(BUILD_DIR)/clay_layout_selftest$(EXE_EXT)

# nk_ed25519_verify (src/core/nk_sig.c) on the vendored Monocypher Ed25519 check,
# against the RFC 8032 section 7.1 vectors, nk_minisign_verify against real minisign
# output made with a TEST-ONLY key, nk_slhdsa_sha2_128s_verify against NIST's ACVP
# SLH-DSA vectors, and nk_minisign2_verify on minisign 2 signatures of a TEST-ONLY key.
# The player's update check links all of them. NK_SIG_TEST_SIGNER compiles in the
# TEST-ONLY SLH-DSA signer the vectors are regenerated with (never in the player); -O2
# keeps its signing to seconds.
ED25519_VERIFY_SELFTEST_SRCS := src/core/nk_sig.c third_party/monocypher/monocypher.c \
	third_party/monocypher/monocypher-ed25519.c tests/native/test_nk_sig.c
define ED25519_VERIFY_SELFTEST_CMD
	$(CC) -std=c99 -Wall -Wextra -O2 -DNK_SIG_TEST_SIGNER -Isrc/core -Ithird_party/monocypher $(ED25519_VERIFY_SELFTEST_SRCS) \
		-o $(BUILD_ROOT)/test_nk_sig$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_nk_sig$(EXE_EXT)
endef

.PHONY: ed25519-verify-selftest
ed25519-verify-selftest:
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(call ED25519_VERIFY_SELFTEST_CMD)

# The ad hoc relay's wire format (src/core/nk_adhoc_relay.c, #1139): every lobby and relay packet
# byte by byte, PPSSPP's login checks, partial and refused input, and the port offset. No socket
# and no network.
RELAY_CODEC_SELFTEST_SRCS := src/core/nk_adhoc_relay.c tests/native/test_nk_adhoc_relay.c
define RELAY_CODEC_SELFTEST_CMD
	$(CC) -std=c99 -Wall -Wextra -Wpedantic -Werror -Isrc/core $(RELAY_CODEC_SELFTEST_SRCS) \
		-o $(BUILD_ROOT)/test_nk_adhoc_relay$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_nk_adhoc_relay$(EXE_EXT)
endef

# The ad hoc transport seam and its in-process medium (src/core/nk_adhoc_net.c, #1139 phase 2): a
# console alone and simulated consoles in one process, under the lobby rules of PPSSPP's ad hoc
# server, which the medium's lobby is translated from. No socket and no network.
ADHOC_NET_SELFTEST_SRCS := src/core/nk_adhoc_net.c src/core/nk_adhoc_relay.c tests/native/test_nk_adhoc_net.c
define ADHOC_NET_SELFTEST_CMD
	$(CC) -std=c99 -Wall -Wextra -Wpedantic -Werror -Isrc/core $(ADHOC_NET_SELFTEST_SRCS) \
		-o $(BUILD_ROOT)/test_nk_adhoc_net$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_nk_adhoc_net$(EXE_EXT)
endef

# The ad hoc TCP relay client (src/core/nk_adhoc_relay_client.c, #1139): non-blocking framed
# TCP client against an in-process 127.0.0.1 loopback relay server (no internet).
RELAY_CLIENT_SELFTEST_SRCS := src/core/nk_shared_helpers.c src/core/nk_adhoc_relay_client.c src/core/nk_adhoc_net.c src/core/nk_adhoc_relay.c tests/native/test_nk_adhoc_relay_client.c
RELAY_CLIENT_SELFTEST_LIBS := $(if $(filter windows,$(NK_TARGET_OS)),-lws2_32,$(if $(filter android,$(NK_TARGET_OS)),,-pthread))
DISC_EXPAND_THREAD_LIBS := $(if $(filter windows,$(NK_TARGET_OS)),,$(if $(filter android,$(NK_TARGET_OS)),,-pthread))
define RELAY_CLIENT_SELFTEST_CMD
	$(CC) -std=c99 -Wall -Wextra -Wpedantic -Werror -Isrc/core $(RELAY_CLIENT_SELFTEST_SRCS) \
		$(RELAY_CLIENT_SELFTEST_LIBS) -o $(BUILD_ROOT)/test_nk_adhoc_relay_client$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_nk_adhoc_relay_client$(EXE_EXT)
endef

# Local play's LAN host (src/core/nk_adhoc_lan_host.c, #4085): the lobby and data relay served on
# 127.0.0.1 with system-picked ports, against the real relay client and hostile raw sockets.
LAN_HOST_SELFTEST_SRCS := src/core/nk_shared_helpers.c src/core/nk_adhoc_lan_host.c src/core/nk_adhoc_relay_client.c src/core/nk_adhoc_net.c src/core/nk_adhoc_relay.c tests/native/test_nk_adhoc_lan_host.c
define LAN_HOST_SELFTEST_CMD
	$(CC) -std=c99 -Wall -Wextra -Wpedantic -Werror -DNK_LAN_HOST_TEST_HOOKS -Isrc/core $(LAN_HOST_SELFTEST_SRCS) \
		$(RELAY_CLIENT_SELFTEST_LIBS) -o $(BUILD_ROOT)/test_nk_adhoc_lan_host$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_nk_adhoc_lan_host$(EXE_EXT)
endef

.PHONY: adhoc-net-selftest
adhoc-net-selftest:
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(call ADHOC_NET_SELFTEST_CMD)

.PHONY: relay-codec-selftest
relay-codec-selftest:
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(call RELAY_CODEC_SELFTEST_CMD)

.PHONY: relay-client-selftest
relay-client-selftest:
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(call RELAY_CLIENT_SELFTEST_CMD)

.PHONY: lan-host-selftest
lan-host-selftest:
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(call LAN_HOST_SELFTEST_CMD)
# The console nickname rule (#2197, src/core/nk_nickname.h) that the player's Nickname setting
# and the runtime's SR_NICKNAME share: the default, the 32-byte cap and the refused values.
define NK_NICKNAME_SELFTEST_CMD
	$(CC) -std=c99 -Wall -Wextra -Wpedantic -Werror -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" -Isrc/core tests/native/test_nk_nickname.c \
		-o $(BUILD_ROOT)/test_nk_nickname$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_nk_nickname$(EXE_EXT)
endef

.PHONY: nk-nickname-selftest
nk-nickname-selftest:
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(call NK_NICKNAME_SELFTEST_CMD)

# Cheat files (#2639, src/core/nk_cheats.h): the CWCheat reader, the checks that refuse a cheat
# by name before it can run, and the applier, on a synthetic guest with a stretch of translated
# code. The runtime's side, at the VBLANK seam, is in hle-thread-selftest.
define NK_CHEATS_SELFTEST_CMD
	$(CC) -std=c99 -Wall -Wextra -Wpedantic -Werror -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" -Isrc/core src/core/nk_cheats.c src/core/nk_shared_helpers.c \
		tests/native/test_nk_cheats.c -o $(BUILD_ROOT)/test_nk_cheats$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_nk_cheats$(EXE_EXT)
endef

.PHONY: nk-cheats-selftest
nk-cheats-selftest:
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(call NK_CHEATS_SELFTEST_CMD)

# The RetroAchievements bridge (src/core/nk_achievements.c, #1316) on the vendored rcheevos
# rc_client, against an in-process fake server: login, game load, a softcore unlock on synthetic
# guest memory, the PSP memory map's bounds and the retroachievements.org-only request gate.
# No network: its route test runs a server of its own on 127.0.0.1 (LOOPBACK_TEST_LIBS). Its
# runtime needs libm (fmod). Strict c99 as the core: rcheevos calls
# strdup, strcasecmp and strncasecmp, which glibc declares only outside strict ISO mode, so Linux
# gets _DEFAULT_SOURCE and <strings.h> as CMakeLists.txt gives the player (MinGW declares them).
# An implicit declaration is an error here on every compiler: one that only warns (GCC 13) would
# take strdup to return int and cut its pointer on 64-bit hosts.
# The guest-memory channel exists only on Windows: elsewhere its cases print NOT_RUN and the test
# exits 77, which this recipe reports as SKIP, never as a pass (#4973).
ifeq ($(OS),Windows_NT)
ACHIEVEMENTS_SELFTEST_LIBC_FLAGS :=
else
ACHIEVEMENTS_SELFTEST_LIBC_FLAGS := -D_DEFAULT_SOURCE -include strings.h
endif
ACHIEVEMENTS_SELFTEST_SRCS := src/core/nk_achievements.c $(wildcard third_party/rcheevos/src/*.c) \
	$(wildcard third_party/rcheevos/src/rapi/*.c) $(wildcard third_party/rcheevos/src/rcheevos/*.c) \
	third_party/rcheevos/src/rhash/md5.c tests/native/test_nk_achievements.c
define ACHIEVEMENTS_SELFTEST_CMD
	$(CC) $(NC_CFLAGS_CORE) -Werror=implicit-function-declaration $(ACHIEVEMENTS_SELFTEST_LIBC_FLAGS) \
		-Isrc/core -Ithird_party/rcheevos/include -Ithird_party/rcheevos/src \
		-DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(ACHIEVEMENTS_SELFTEST_SRCS) $(NC_OBJS_CORE) \
		-lm $(PLAYER_PLATFORM_LIBS) $(LOOPBACK_TEST_LIBS) -o $(BUILD_ROOT)/test_nk_achievements$(EXE_EXT)
	rc=0; $(BUILD_ROOT_RUN)/test_nk_achievements$(EXE_EXT) || rc=$$?; \
	if [ $$rc -eq 77 ]; then echo "SKIP achievements-selftest guest-memory channel cases (exit 77: NOT_RUN on this host; each is named above; every other case passed)"; \
	elif [ $$rc -ne 0 ]; then echo "FAIL achievements-selftest (exit $$rc)"; exit $$rc; fi
endef

.PHONY: achievements-selftest
achievements-selftest: native-core-objects-core
	$(NK_REQUIRE_POSIX_SHELL)
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(call ACHIEVEMENTS_SELFTEST_CMD)

ifeq ($(NK_TARGET_OS)-$(HOST_KIND),posix-Linux)
NK_UI_WRAP_EXP := -DNK_TEST_WRAP_EXP -Wl,--wrap=exp
endif

.PHONY: nk-ui-core-selftest
nk-ui-core-selftest:
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(CC) -std=c99 $(NK_UI_OPT) -Wall -Wextra -Wpedantic -Werror -Isrc/ui -Ithird_party/clay \
		-DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		$(NK_UI_NATIVE_CORE_SRCS) tests/native/test_nk_ui_core.c $(NK_UI_WRAP_EXP) -lm \
		-o $(BUILD_ROOT)/test_nk_ui_core$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_nk_ui_core$(EXE_EXT)

.PHONY: nk-ui-player-screens-selftest
nk-ui-player-screens-selftest:
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(CC) -std=c99 $(NK_UI_OPT) -Wall -Wextra -Wpedantic -Werror \
		-Isrc/core -Isrc/player -Isrc/ui -Isrc/player/ui -Ithird_party/clay \
		-DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		$(NK_UI_CORE_SRCS) $(filter-out src/player/ui/player_ui_nk.c,$(NK_UI_PLAYER_C5_SRCS)) \
		tests/native/test_player_screens.c -lm -o $(BUILD_ROOT)/test_player_screens$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_player_screens$(EXE_EXT)

# Generate a temporary pseudo catalog and run the same launcher models through
# the screen and widget layout. English snapshots use the separate target above.
NK_UI_PSEUDO_LAYOUT_COMPILE = $(CC) -std=c99 $(NK_UI_OPT) -Wall -Wextra -Wpedantic -Werror \
	-I"$(BUILD_ROOT)" -Isrc/core -Isrc/player -Isrc/ui -Isrc/player/ui -Ithird_party/clay \
	-DNK_UI_PSEUDO_LAYOUT_TEST -include nk_ui_pseudo_text.h -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
	$(NK_UI_CORE_SRCS) $(filter-out src/player/ui/player_ui_nk.c,$(NK_UI_PLAYER_C5_SRCS)) \
	tests/native/test_player_screens.c -lm
.PHONY: nk-ui-player-pseudo-selftest
nk-ui-player-pseudo-selftest:
	"$(PYTHON)" tests/native/test_player_ui.py --write-pseudo-catalog "$(BUILD_ROOT)/nk_ui_pseudo_text.h"
	$(NK_UI_PSEUDO_LAYOUT_COMPILE) -o "$(BUILD_ROOT)/test_player_english$(EXE_EXT)"
	$(NK_UI_PSEUDO_LAYOUT_COMPILE) -DNK_UI_TRANSLATION_HEADER=\"nk_ui_pseudo_text.h\" \
		-o "$(BUILD_ROOT)/test_player_pseudo$(EXE_EXT)"
	"$(PYTHON)" tests/native/test_player_ui.py --check-pseudo-layout \
		"$(BUILD_ROOT)/test_player_english$(EXE_EXT)" "$(BUILD_ROOT)/test_player_pseudo$(EXE_EXT)" "$(BUILD_ROOT)"

# launcher-secret-selftest - the launcher's hidden moment and themes, SDL-free: the classic cheat
# code's detector, the greeting by the hour, the moment with and without motion and sound, the
# rippled mark, the confetti, the jingle, the theme rules and the derived colours' contrast, and
# the Love All table generated from CREDITS.md.
.PHONY: launcher-secret-selftest
launcher-secret-selftest:
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(CC) -std=c99 $(NK_UI_OPT) -Wall -Wextra -Wpedantic -Werror \
		-Isrc/core -Isrc/player -Isrc/ui -Isrc/player/ui -Ithird_party/clay \
		-DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		$(NK_UI_CORE_SRCS) src/player/ui/launcher_secret.c src/player/ui/launcher_themes.c \
		src/player/ui/love_all_credits.c \
		tests/native/test_launcher_secret.c -lm -o $(BUILD_ROOT)/test_launcher_secret$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_launcher_secret$(EXE_EXT)

# nk-ui-overlay-screens-selftest - the in-game overlay's pages (#1159, C9c) on the SDL-free core:
# page flow, focus, actions, fit at every capture size, and tests/fixtures/nk_ui/overlay.golden.
.PHONY: nk-ui-overlay-screens-selftest
nk-ui-overlay-screens-selftest:
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(CC) -std=c99 $(NK_UI_OPT) -Wall -Wextra -Wpedantic -Werror -Isrc/ui -Isrc/rt/overlay -Isrc/core -Ithird_party/clay \
		-DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		$(NK_UI_CORE_SRCS) $(NK_UI_OVERLAY_C9C_SRCS) $(NK_UI_OVERLAY_CORE_SRCS) \
		tests/native/test_overlay_screens.c $(PLAYER_PLATFORM_LIBS) -lm \
		-o $(BUILD_ROOT)/test_overlay_screens$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_overlay_screens$(EXE_EXT)

# nk-ui-overlay-screens-capture - every overlay page, as the launcher's captures do for its
# screens: drawn by the SDL_Renderer backend with the bundled fonts and saved as BMPs for review.
.PHONY: nk-ui-overlay-screens-capture
ifeq ($(SDL3_TTF_AVAILABLE),yes)
ifeq ($(strip $(NK_UI_CAPTURE_DIR)),)
nk-ui-overlay-screens-capture:
	$(error set NK_UI_CAPTURE_DIR to a directory for overlay captures)
else
nk-ui-overlay-screens-capture: export SDL_VIDEODRIVER := dummy
nk-ui-overlay-screens-capture: export SDL_RENDER_DRIVER := software
nk-ui-overlay-screens-capture:
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(CC) -std=c99 $(NK_UI_OPT) -Wall -Wextra -Wpedantic -Werror -DNK_UI_WITH_SDL -DNK_UI_WITH_SDL_TTF -DNK_UI_SCREEN_CAPTURE \
		-Isrc/ui -Isrc/rt/overlay -Isrc/core -Ithird_party/clay $(SDL3_TTF_CFLAGS) \
		-DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		$(NK_UI_CORE_SRCS) src/ui/nk_ui_ttf.c src/ui/backend/nk_ui_sdlr.c \
		$(NK_UI_OVERLAY_C9C_SRCS) $(NK_UI_OVERLAY_CORE_SRCS) \
		tests/native/test_overlay_screens.c $(SDL3_TTF_LIBS) $(PLAYER_PLATFORM_LIBS) -lm \
		-o $(BUILD_ROOT)/test_overlay_screens_capture$(EXE_EXT)
	rc=0; $(BUILD_ROOT_RUN)/test_overlay_screens_capture$(EXE_EXT) --capture-dir="$(NK_UI_CAPTURE_DIR)" || rc=$$?; \
	if [ $$rc -eq 77 ]; then echo "SKIP nk-ui-overlay-screens-capture (exit 77: no captures made; the reason is printed above)"; \
	elif [ $$rc -ne 0 ]; then echo "FAIL nk-ui-overlay-screens-capture (exit $$rc)"; exit $$rc; fi
endif
else
nk-ui-overlay-screens-capture:
	@echo "SKIP: offscreen overlay captures require the SDL3_ttf development package"
endif

# nk-ui-overlay-host-selftest - the overlay's runtime host (#1159, C9c) on its production path:
# SDL3_ttf and the bundled UI fonts, real SDL key events, the pages drawn by the SDL_Renderer
# backend over a base surface, a resize onto a new renderer. Like nk-ui-sdlr-selftest it builds
# the SKIP variant without the SDL3 or SDL3_ttf headers and skips when the library cannot load.
# The host is runtime code and always needs SDL3, so the SKIP variant builds the test alone.
# The test lives in its own folder: SDL's base path is one of the host's font fallbacks, and
# `make player` stages the fonts in $(BUILD_ROOT), so its font fixtures need a folder without them.
.PHONY: nk-ui-overlay-host-selftest
nk-ui-overlay-host-selftest:
	$(NK_REQUIRE_POSIX_SHELL)
	@$(call nk_mkdir,$(BUILD_ROOT)/overlay-host)
	@sdl_defs=""; sdl_libs=""; host_srcs=""; \
	if printf '%s\n' '#include <SDL3/SDL.h>' '#include <SDL3_ttf/SDL_ttf.h>' '#include <SDL3_ttf/SDL_textengine.h>' | $(CC) -E -x c $(SDL3_INC_FLAGS) - >/dev/null 2>&1; then \
		sdl_defs="-DNK_UI_WITH_SDL -DNK_UI_WITH_SDL3 -DNK_UI_WITH_SDL_TTF"; sdl_libs="$(LDFLAGS) -lSDL3"; \
		host_srcs="$(NK_UI_CORE_SRCS) $(NK_UI_EDGE_SRCS) src/ui/backend/nk_ui_sdlr.c $(NK_UI_OVERLAY_C9C_SRCS) $(NK_UI_OVERLAY_HOST_SRCS) $(NK_UI_OVERLAY_CORE_SRCS)"; \
	else \
		echo "nk-ui-overlay-host-selftest: SDL3 or SDL3_ttf headers not found; building the SKIP variant"; \
	fi; \
	$(CC) -std=c99 $(NK_UI_OPT) -Wall -Wextra -Wpedantic -Werror -Isrc/ui -Isrc/rt/overlay -Isrc/core -Ithird_party/clay \
		-DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		$(SDL3_INC_FLAGS) $$sdl_defs $$host_srcs tests/native/test_overlay_host.c \
		$$sdl_libs $(PLAYER_PLATFORM_LIBS) -lm -o $(BUILD_ROOT)/overlay-host/test_overlay_host$(EXE_EXT) || exit 1; \
	rc=0; $(BUILD_ROOT_RUN)/overlay-host/test_overlay_host$(EXE_EXT) . || rc=$$?; \
	if [ $$rc -eq 77 ]; then echo "SKIP nk-ui-overlay-host-selftest (exit 77; the reason is printed above)"; \
	elif [ $$rc -ne 0 ]; then echo "FAIL nk-ui-overlay-host-selftest (exit $$rc)"; exit $$rc; fi

# nk-ui-sdlr-selftest - the nk_ui SDL_Renderer backend and SDL3_ttf text engine (lane C3b) drawing a
# synthetic screen into a software-rendered surface at 1x, 1.25x and 2x, with Japanese shaping and
# kerning checks. SDL3_ttf is loaded at run time, so only its headers are needed to build. A host
# without the SDL3 or SDL3_ttf headers builds the SKIP variant, and a host that cannot load the
# library skips at run time. Both exit 77; this recipe then prints "SKIP nk-ui-sdlr-selftest" and
# succeeds, so a skip is visible in the log but does not fail native-core-tests. SDL_LoadFunction is
# renamed for this binary alone: the test hands nk_ui_ttf.c SDL3_ttf calls that it can make fail.
.PHONY: nk-ui-sdlr-selftest
nk-ui-sdlr-selftest:
	$(NK_REQUIRE_POSIX_SHELL)
	@$(call nk_mkdir,$(BUILD_ROOT))
	@sdl_defs=""; sdl_libs=""; \
	if printf '%s\n' '#include <SDL3/SDL.h>' '#include <SDL3_ttf/SDL_ttf.h>' '#include <SDL3_ttf/SDL_textengine.h>' | $(CC) -E -x c $(SDL3_INC_FLAGS) - >/dev/null 2>&1; then \
		sdl_defs="-DNK_UI_WITH_SDL -DNK_UI_WITH_SDL_TTF"; sdl_libs="$(LDFLAGS) -lSDL3"; \
	else \
		echo "nk-ui-sdlr-selftest: SDL3 or SDL3_ttf headers not found; building the SKIP variant"; \
	fi; \
	$(CC) -std=c99 $(NK_UI_OPT) -Wall -Wextra -Wpedantic -Werror -Isrc/ui -Ithird_party/clay $(SDL3_INC_FLAGS) $$sdl_defs \
		-DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" -DSDL_LoadFunction=nk_test_load_function \
		$(NK_UI_CORE_SRCS) src/ui/nk_ui_ttf.c src/ui/backend/nk_ui_sdlr.c tests/native/test_nk_ui_sdlr.c \
		$$sdl_libs -lm -o $(BUILD_ROOT)/test_nk_ui_sdlr$(EXE_EXT) || exit 1; \
	rc=0; $(BUILD_ROOT_RUN)/test_nk_ui_sdlr$(EXE_EXT) || rc=$$?; \
	if [ $$rc -eq 77 ]; then echo "SKIP nk-ui-sdlr-selftest (exit 77; the reason is printed above)"; \
	elif [ $$rc -ne 0 ]; then echo "FAIL nk-ui-sdlr-selftest (exit $$rc)"; exit $$rc; fi

# nk-ui-vk-selftest - the nk_ui Vulkan backend (lane C3c): draw lists rendered on a headless Vulkan
# device into an offscreen image and read back, checking scissors, text, images, waves and
# premultiplied blending pixel by pixel, with the Khronos validation layer on when it is installed.
# The backend and the test open the Vulkan loader at run time, so only the headers are needed to
# build. A host without the Vulkan headers builds the SKIP variant, and a host without a loader or
# a Vulkan 1.1 device skips at run time. Both exit 77; this recipe then prints
# "SKIP nk-ui-vk-selftest" and succeeds, so a skip is visible in the log but does not fail
# native-core-tests. NK_UI_VK_REQUIRE=1 makes a skip fail, for a job that provides a device.
NK_UI_VK_REQUIRE ?=
NK_UI_VK_SELFTEST_LIBS := $(if $(filter Windows_NT,$(OS)),,-ldl)
.PHONY: nk-ui-vk-selftest
nk-ui-vk-selftest:
	$(NK_REQUIRE_POSIX_SHELL)
	@$(call nk_mkdir,$(BUILD_ROOT))
	@vk_defs=""; \
	if printf '%s\n' '#include <vulkan/vulkan.h>' | $(CC) -E -x c $(VULKAN_INC_FLAGS) - >/dev/null 2>&1; then \
		vk_defs="-DNK_UI_WITH_VULKAN"; \
	else \
		echo "nk-ui-vk-selftest: Vulkan headers not found; building the SKIP variant"; \
	fi; \
	$(CC) -std=c99 $(NK_UI_OPT) -Wall -Wextra -Wpedantic -Werror -Isrc/ui -Ithird_party/clay $(VULKAN_INC_FLAGS) $$vk_defs \
		-DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		$(NK_UI_CORE_SRCS) src/ui/backend/nk_ui_vk.c tests/native/test_nk_ui_vk.c \
		-lm $(NK_UI_VK_SELFTEST_LIBS) -o $(BUILD_ROOT)/test_nk_ui_vk$(EXE_EXT) || exit 1; \
	rc=0; $(BUILD_ROOT_RUN)/test_nk_ui_vk$(EXE_EXT) || rc=$$?; \
	if [ $$rc -eq 77 ] && [ "$(NK_UI_VK_REQUIRE)" = 1 ]; then \
		echo "FAIL nk-ui-vk-selftest (exit 77, but NK_UI_VK_REQUIRE=1 requires a Vulkan device)"; exit 1; \
	elif [ $$rc -eq 77 ]; then echo "SKIP nk-ui-vk-selftest (exit 77; the reason is printed above)"; \
	elif [ $$rc -ne 0 ]; then echo "FAIL nk-ui-vk-selftest (exit $$rc)"; exit $$rc; fi

# ace-smooth-selftest - Ace Mode's in-between frames (src/rt/gpu_sdl3vk/ace_smooth.c) on a headless
# Vulkan device: a moving shape lands halfway, a HUD over motion keeps every pixel, a cut holds the
# old frame and the held frame is the new one, byte for byte. With the HUD mask and depth
# (ace_hud.c): the scene beside a HUD and at a camouflaged band's edge is right, and an empty
# mask changes no byte. Linked from the pass, ace_hud.c and the C
# library alone (invariant S1). No Vulkan headers, loader or device: SKIP (exit 77), visible in
# the log; NK_UI_VK_REQUIRE=1 makes a skip fail.
native-core-tests: ace-smooth-selftest
.PHONY: ace-smooth-selftest
ace-smooth-selftest: shader-verify
	$(NK_REQUIRE_POSIX_SHELL)
	@$(call nk_mkdir,$(BUILD_ROOT))
	@if ! printf '%s\n' '#include <vulkan/vulkan.h>' | $(CC) -E -x c $(VULKAN_INC_FLAGS) - >/dev/null 2>&1; then \
		echo "SKIP ace-smooth-selftest (the Vulkan headers were not found)"; \
		if [ "$(NK_UI_VK_REQUIRE)" = 1 ]; then exit 1; fi; exit 0; \
	fi; \
	$(CC) -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/rt -Isrc/rt/gpu_sdl3vk $(VULKAN_INC_FLAGS) \
		src/rt/gpu_sdl3vk/ace_smooth.c src/rt/gpu_sdl3vk/ace_hud.c src/rt/gpu_sdl3vk/ace_smooth_selftest.c \
		$(NK_UI_VK_SELFTEST_LIBS) -lm -o $(BUILD_ROOT)/ace_smooth_selftest$(EXE_EXT) || exit 1; \
	rc=0; $(BUILD_ROOT_RUN)/ace_smooth_selftest$(EXE_EXT) $(BUILD_ROOT) || rc=$$?; \
	if [ $$rc -eq 77 ] && [ "$(NK_UI_VK_REQUIRE)" = 1 ]; then \
		echo "FAIL ace-smooth-selftest (skipped, but NK_UI_VK_REQUIRE=1 requires a Vulkan device)"; exit 1; \
	elif [ $$rc -eq 77 ]; then echo "SKIP ace-smooth-selftest (exit 77)"; \
	elif [ $$rc -ne 0 ]; then echo "FAIL ace-smooth-selftest (exit $$rc)"; exit $$rc; fi

# fsr1-selftest - the presentation upscaler (src/rt/gpu_sdl3vk/fsr1_pass.c, AMD FSR 1 EASU + RCAS)
# on a headless Vulkan device: EASU alone at 2x keeps a vertical and a slanted step edge sharper
# than the presenter's bilinear blit by a measured margin; RCAS raises a soft edge's contrast over
# EASU alone by a measured factor, more at the sharpest setting, and overshoots the edge's range by
# 10 levels at most; a size past the device's image limit fails once and is not retried; a flat
# colour from a BGRA source stays exact at 480x272 to 1355x768; the source image is never written.
# --easu-spv and --rcas-spv load a mutant shader in place of the built-in one. Linked from the
# pass, the C library and libm alone. No Vulkan headers, loader or device: SKIP (exit 77), visible
# in the log; NK_UI_VK_REQUIRE=1 makes a skip fail.
native-core-tests: fsr1-selftest
.PHONY: fsr1-selftest
fsr1-selftest: shader-verify
	$(NK_REQUIRE_POSIX_SHELL)
	@$(call nk_mkdir,$(BUILD_ROOT))
	@if ! printf '%s\n' '#include <vulkan/vulkan.h>' | $(CC) -E -x c $(VULKAN_INC_FLAGS) - >/dev/null 2>&1; then \
		echo "SKIP fsr1-selftest (the Vulkan headers were not found)"; \
		if [ "$(NK_UI_VK_REQUIRE)" = 1 ]; then exit 1; fi; exit 0; \
	fi; \
	$(CC) -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/rt -Isrc/rt/gpu_sdl3vk $(VULKAN_INC_FLAGS) \
		src/rt/gpu_sdl3vk/fsr1_pass.c src/rt/gpu_sdl3vk/fsr1_pass_selftest.c \
		$(NK_UI_VK_SELFTEST_LIBS) -lm -o $(BUILD_ROOT)/fsr1_selftest$(EXE_EXT) || exit 1; \
	rc=0; $(BUILD_ROOT_RUN)/fsr1_selftest$(EXE_EXT) || rc=$$?; \
	if [ $$rc -eq 77 ] && [ "$(NK_UI_VK_REQUIRE)" = 1 ]; then \
		echo "FAIL fsr1-selftest (skipped, but NK_UI_VK_REQUIRE=1 requires a Vulkan device)"; exit 1; \
	elif [ $$rc -eq 77 ]; then echo "SKIP fsr1-selftest (exit 77)"; \
	elif [ $$rc -ne 0 ]; then echo "FAIL fsr1-selftest (exit $$rc)"; exit $$rc; fi

# anime4k-selftest - the movie upscaler (src/rt/gpu_sdl3vk/anime4k_pass.c, Anime4K CNN x2 M from
# third_party/anime4k) on a headless Vulkan device, beside FSR 1: one stage at 2x lands closer to a
# supersampled line-art truth than FSR 1 at 2x by a measured margin; a flat colour stays within 2
# through two stages; the source image is never written; the stage rule and SR_MOVIE_UPSCALE values
# hold; a size past the device's image limit is refused without building images and the last good
# size is kept; a size whose images cannot be made is built once, not tried again. Linked from the two passes, the C library and libm alone. No Vulkan headers, loader or
# device: SKIP (exit 77), visible in the log; NK_UI_VK_REQUIRE=1 makes a skip fail.
native-core-tests: anime4k-selftest
.PHONY: anime4k-selftest
anime4k-selftest: shader-verify
	$(NK_REQUIRE_POSIX_SHELL)
	@$(call nk_mkdir,$(BUILD_ROOT))
	@if ! printf '%s\n' '#include <vulkan/vulkan.h>' | $(CC) -E -x c $(VULKAN_INC_FLAGS) - >/dev/null 2>&1; then \
		echo "SKIP anime4k-selftest (the Vulkan headers were not found)"; \
		if [ "$(NK_UI_VK_REQUIRE)" = 1 ]; then exit 1; fi; exit 0; \
	fi; \
	$(CC) -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/rt -Isrc/rt/gpu_sdl3vk $(VULKAN_INC_FLAGS) \
		src/rt/gpu_sdl3vk/fsr1_pass.c src/rt/gpu_sdl3vk/anime4k_pass.c src/rt/gpu_sdl3vk/anime4k_pass_selftest.c \
		$(NK_UI_VK_SELFTEST_LIBS) -lm -o $(BUILD_ROOT)/anime4k_selftest$(EXE_EXT) || exit 1; \
	rc=0; $(BUILD_ROOT_RUN)/anime4k_selftest$(EXE_EXT) || rc=$$?; \
	if [ $$rc -eq 77 ] && [ "$(NK_UI_VK_REQUIRE)" = 1 ]; then \
		echo "FAIL anime4k-selftest (skipped, but NK_UI_VK_REQUIRE=1 requires a Vulkan device)"; exit 1; \
	elif [ $$rc -eq 77 ]; then echo "SKIP anime4k-selftest (exit 77)"; \
	elif [ $$rc -ne 0 ]; then echo "FAIL anime4k-selftest (exit $$rc)"; exit $$rc; fi

# ace-ui-selftest - Ace Mode's in-game UI (src/rt/gpu_sdl3vk/ace_ui.c): the readout, the launch
# notice and the crisp keyboard laid out at the overlay's sizes and two ultrawide windows (inside
# the 16 px safe area, apart from each other), then drawn on a headless Vulkan device over a
# cleared image, which keeps every pixel outside them; the image is written for review. It is
# linked twice. First with ACE_UI_SELFTEST_S1 from the UI pass, the keyboard and dialog models and nk_ui alone
# (invariant S1: a reference from the UI pass to the runtime fails this link). Then, for the
# binary that runs, with src/rt/ace.c as well, whose key table gives the launch notice's longest
# list: every part on, laid out at every window and display scale and drawn once. With SDL3_ttf
# the pictures and that layout use the launcher's fonts: a font that does not load from the folder
# fails, and an SDL3_ttf library that cannot be loaded at run time is a SKIP (exit 77). No Vulkan
# headers, loader or device: SKIP (exit 77), visible in the log; NK_UI_VK_REQUIRE=1 makes a skip fail.
ACE_UI_SELFTEST_BUILD = $(CC) -std=c99 $(NK_UI_OPT) -Wall -Wextra -Wpedantic -Werror -Isrc/ui -Isrc/rt -Isrc/rt/gpu_sdl3vk -Ithird_party/clay \
	$(VULKAN_INC_FLAGS) $(SDL3_INC_FLAGS) -DNK_UI_WITH_VULKAN $$ttf_defs \
	$(NK_UI_CORE_SRCS) src/ui/backend/nk_ui_vk.c $$ttf_srcs src/rt/osk_overlay.c \
	src/rt/msgdialog_overlay.c src/rt/dialog_ui.c \
	src/rt/gpu_sdl3vk/ace_ui.c src/rt/gpu_sdl3vk/ace_ui_selftest.c
native-core-tests: ace-ui-selftest
.PHONY: ace-ui-selftest
ace-ui-selftest:
	$(NK_REQUIRE_POSIX_SHELL)
	@$(call nk_mkdir,$(BUILD_ROOT))
	@if ! printf '%s\n' '#include <vulkan/vulkan.h>' | $(CC) -E -x c $(VULKAN_INC_FLAGS) - >/dev/null 2>&1; then \
		echo "SKIP ace-ui-selftest (the Vulkan headers were not found)"; \
		if [ "$(NK_UI_VK_REQUIRE)" = 1 ]; then exit 1; fi; exit 0; \
	fi; \
	ttf_defs=""; ttf_srcs=""; ttf_libs=""; \
	if printf '%s\n' '#include <SDL3/SDL.h>' '#include <SDL3_ttf/SDL_ttf.h>' '#include <SDL3_ttf/SDL_textengine.h>' | $(CC) -E -x c $(SDL3_INC_FLAGS) - >/dev/null 2>&1; then \
		ttf_defs="-DNK_UI_WITH_SDL -DNK_UI_WITH_SDL_TTF"; ttf_srcs="src/ui/nk_ui_ttf.c"; ttf_libs="$(LDFLAGS) -lSDL3"; \
	fi; \
	$(ACE_UI_SELFTEST_BUILD) -DACE_UI_SELFTEST_S1 \
		$$ttf_libs -lm $(NK_UI_VK_SELFTEST_LIBS) -o $(BUILD_ROOT)/ace_ui_selftest_s1$(EXE_EXT) || exit 1; \
	$(ACE_UI_SELFTEST_BUILD) src/rt/ace.c \
		$$ttf_libs -lm $(NK_UI_VK_SELFTEST_LIBS) -o $(BUILD_ROOT)/ace_ui_selftest$(EXE_EXT) || exit 1; \
	rc=0; $(BUILD_ROOT_RUN)/ace_ui_selftest$(EXE_EXT) $(BUILD_ROOT) --fonts . || rc=$$?; \
	if [ $$rc -eq 77 ] && [ "$(NK_UI_VK_REQUIRE)" = 1 ]; then \
		echo "FAIL ace-ui-selftest (a leg skipped, but NK_UI_VK_REQUIRE=1 requires a Vulkan device and, with SDL3_ttf, its library)"; exit 1; \
	elif [ $$rc -eq 77 ]; then echo "SKIP ace-ui-selftest GPU or font leg (exit 77; the reason is printed above; the layout cells passed)"; \
	elif [ $$rc -ne 0 ]; then echo "FAIL ace-ui-selftest (exit $$rc)"; exit $$rc; fi

.PHONY: nk-ui-focus-selftest
# The focus, input and glyph checks are SDL-free. The SDL_Event translation leg is built from
# the same sources: with SDL3 (as found by build discovery) it translates real SDL events;
# without, it compiles without SDL and exits 77, which this recipe reports as SKIP, or as a failure
# under NK_REQUIRE_SDL3=1 (mk/selftests.mk).
NK_UI_FOCUS_SDL_READY := $(and $(filter-out none,$(SDL3_PROVIDER)),$(if $(strip $(SDL3_ERROR)),,yes))
NK_UI_FOCUS_SDL_CFLAGS := $(if $(NK_UI_FOCUS_SDL_READY),-DNK_UI_WITH_SDL3 $(SDL3_INC_FLAGS),)
NK_UI_FOCUS_SDL_LIBS := $(if $(NK_UI_FOCUS_SDL_READY),$(SDL3_LDFLAGS) -lSDL3,)
nk-ui-focus-selftest:
	$(NK_REQUIRE_POSIX_SHELL)
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(CC) -std=c99 $(NK_UI_OPT) -Wall -Wextra -Wpedantic -Werror -Isrc/ui -Ithird_party/clay \
		-DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		$(NK_UI_CORE_SRCS) src/ui/nk_ui_sdl_input.c tests/native/test_nk_ui_focus.c -lm \
		-o $(BUILD_ROOT)/test_nk_ui_focus$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_nk_ui_focus$(EXE_EXT)
	$(CC) -std=c99 $(NK_UI_OPT) -Wall -Wextra -Wpedantic -Werror -Isrc/ui -Ithird_party/clay $(NK_UI_FOCUS_SDL_CFLAGS) \
		-DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		$(NK_UI_CORE_SRCS) src/ui/nk_ui_sdl_input.c tests/native/test_nk_ui_focus.c -lm \
		$(NK_UI_FOCUS_SDL_LIBS) -o $(BUILD_ROOT)/test_nk_ui_focus_sdl$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_nk_ui_focus_sdl$(EXE_EXT) --sdl-input; rc=$$?; \
		if [ "$$rc" = 77 ] && [ "$(NK_REQUIRE_SDL3)" = 1 ]; then \
			echo "FAIL nk-ui-focus-selftest SDL translation leg (SDL3 not found by build discovery, but NK_REQUIRE_SDL3=1 requires it)"; exit 1; \
		elif [ "$$rc" = 77 ]; then echo "SKIP nk-ui-focus-selftest SDL translation leg (exit 77): SDL3 not found by build discovery"; \
		elif [ "$$rc" != 0 ]; then exit "$$rc"; fi

.PHONY: shared-helpers-selftest
shared-helpers-selftest:
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(CC) $(NC_CFLAGS_CORE) -Werror -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		src/core/nk_shared_helpers.c tests/native/test_shared_helpers.c $(SHARED_HELPERS_WRAP_MALLOC) \
		-o $(BUILD_ROOT)/test_shared_helpers$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_shared_helpers$(EXE_EXT)

# The real recorder, for the player's recorded session and its replay (check_recording_replay, #4969).
native-core-tests: private NK_SESSION_RUNTIME = $(BUILD_DIR)/nkstate_selftest.exe
native-core-tests: cpu-lle-selftest domain-mode-selftest nkstate-selftest native-core-objects-core native-core-objects-player $(LIBCHDR_LIB) clay-layout-selftest nk-ui-core-selftest nk-ui-player-screens-selftest nk-ui-overlay-screens-selftest nk-ui-overlay-host-selftest nk-ui-sdlr-selftest nk-ui-vk-selftest nk-ui-focus-selftest shared-helpers-selftest
	$(NK_REQUIRE_POSIX_SHELL)
	@$(if $(NATIVE_CORE_NO_SDL3),echo "native-core-tests (Linux no-SDL3 subset): SKIP psmf-media-focused-selftest (SDL3 not found by build discovery)")
	$(CC) -std=c99 -Wall -Wextra -Isrc/rt -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" -DPGF_COUNT_RANGE_STEPS \
		src/rt/pgf_public.c tests/native/test_pgf_public.c -o $(BUILD_ROOT)/test_pgf_public$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_pgf_public$(EXE_EXT)
	$(CC) $(NC_CFLAGS_CORE) -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" -DNK_LIBRARY_TEST_SEAMS \
		$(filter-out $(NC_OBJ_DIR)/core/nk_library.o,$(NC_OBJS_CORE)) src/core/nk_library.c \
		tests/native/native_test_isolation.c tests/native/test_core_catalog.c $(PLAYER_PLATFORM_LIBS) -o $(BUILD_ROOT)/test_core_catalog$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_core_catalog$(EXE_EXT)
	$(CC) $(NC_CFLAGS_CORE) -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(NC_OBJS_CORE) \
		tests/native/native_test_isolation.c tests/native/test_parsers_hostile.c $(PLAYER_PLATFORM_LIBS) -o $(BUILD_ROOT)/test_parsers_hostile$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_parsers_hostile$(EXE_EXT)
	$(CC) $(NC_CFLAGS_CORE) -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(NC_OBJS_CORE) \
		tests/native/test_manifest_parser.c $(PLAYER_PLATFORM_LIBS) -o $(BUILD_ROOT)/test_manifest_parser$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_manifest_parser$(EXE_EXT) --check
	$(CC) $(NC_CFLAGS_CORE) -DNK_LAUNCH_TEST_SEAMS -c src/core/nk_launch.c -o $(BUILD_ROOT)/nk_launch_test_seams.o
	$(CC) $(NC_CFLAGS_CORE) -DNK_LAUNCH_TEST_SEAMS -DNK_PLATFORM_STOP_TEST_SEAM -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(filter-out $(NC_OBJ_DIR)/core/nk_launch.o $(NC_OBJ_DIR)/core/$(notdir $(PLAYER_PLATFORM_SRC:.c=.o)),$(NC_OBJS_CORE)) $(BUILD_ROOT)/nk_launch_test_seams.o $(PLAYER_PLATFORM_SRC) \
		tests/native/native_test_isolation.c tests/native/test_launch_resolution.c $(PLAYER_PLATFORM_LIBS) -o $(BUILD_ROOT)/test_launch_resolution$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_launch_resolution$(EXE_EXT); rc=$$?; \
	if [ $$rc -eq 77 ]; then echo "SKIP test_launch_resolution (exit 77: a leg NOT_RUN on this host; each is named above)"; \
	elif [ $$rc -ne 0 ]; then echo "FAIL test_launch_resolution (exit $$rc)"; exit $$rc; fi
	$(call NK_NICKNAME_SELFTEST_CMD)
	$(call NK_CHEATS_SELFTEST_CMD)
	$(call PLAYER_STATE_TEST_BIN_CMD)
	$(BUILD_ROOT_RUN)/test_player_state$(EXE_EXT); rc=$$?; \
	if [ $$rc -eq 77 ]; then echo "SKIP test_player_state (exit 77: a case NOT_RUN on this host; the reason is printed above)"; \
	elif [ $$rc -ne 0 ]; then echo "FAIL test_player_state (exit $$rc)"; exit $$rc; fi
	$(call INPUT_SETTINGS_TEST_BIN_CMD)
	$(BUILD_ROOT_RUN)/test_input_settings$(EXE_EXT)
	$(call PACKAGE_BUILDER_TEST_BIN_CMD)
	$(BUILD_ROOT_RUN)/test_package_builder$(EXE_EXT); rc=$$?; \
	if [ $$rc -eq 77 ]; then echo "SKIP test_package_builder (see named checks above)"; \
	elif [ $$rc -ne 0 ]; then exit $$rc; fi
	$(call UPDATE_CHECK_TEST_BIN_CMD)
	$(BUILD_ROOT_RUN)/test_update_check$(EXE_EXT); rc=$$?; \
		if [ "$$rc" = 77 ]; then echo "SKIP test_update_check link-safety case (exit 77; the reason is printed above)"; \
		elif [ "$$rc" != 0 ]; then exit "$$rc"; fi
	$(call NEWS_TEST_BIN_CMD)
	$(BUILD_ROOT_RUN)/test_news$(EXE_EXT)
	$(call COVER_ART_TEST_BIN_CMD)
	$(BUILD_ROOT_RUN)/test_cover_art$(EXE_EXT)
	$(call ADHOC_SERVERS_TEST_BIN_CMD)
	$(BUILD_ROOT_RUN)/test_adhoc_servers$(EXE_EXT)
	$(CC) $(NC_CFLAGS_PLAYER) -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(NC_OBJS_PLAYER) src/player/package_builder.c src/player/cheat_db.c \
		tests/native/native_test_isolation.c tests/native/test_cheat_db.c $(PLAYER_EXTRA_LIBS) $(LOOPBACK_TEST_LIBS) -o $(BUILD_ROOT)/test_cheat_db$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_cheat_db$(EXE_EXT)
	$(call DISCORD_PRESENCE_TEST_BIN_CMD)
	$(BUILD_ROOT_RUN)/test_discord_presence$(EXE_EXT)
	$(CC) $(NC_CFLAGS_PLAYER) -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(NC_OBJS_PLAYER) \
		src/player/setup_staging.c src/rt/archive_vfs.c \
		tests/native/native_test_isolation.c tests/native/test_xb_parser.c $(PLAYER_PLATFORM_LIBS) -o $(BUILD_ROOT)/test_xb_parser$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_xb_parser$(EXE_EXT)
	$(CC) $(NC_CFLAGS_CORE) -Werror $(LIBCHDR_INC) -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(NC_OBJS_CORE) $(PLAYER_CHD_SRCS) \
		tests/native/native_test_isolation.c tests/native/test_disc_expand.c $(LIBCHDR_LIB) $(PLAYER_PLATFORM_LIBS) $(DISC_EXPAND_THREAD_LIBS) $(DISC_EXPAND_WRAP_MALLOC) -o $(BUILD_ROOT)/test_disc_expand$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_disc_expand$(EXE_EXT); rc=$$?; \
	if [ $$rc -eq 77 ]; then echo "SKIP test_disc_expand link case (exit 77; the reason is printed above)"; \
	elif [ $$rc -ne 0 ]; then echo "FAIL test_disc_expand (exit $$rc)"; exit $$rc; fi
	$(CC) $(NC_CFLAGS_CORE) -Werror -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(NC_OBJS_CORE) 		tests/native/native_test_isolation.c tests/native/test_disc_verify.c $(PLAYER_PLATFORM_LIBS) -o $(BUILD_ROOT)/test_disc_verify$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_disc_verify$(EXE_EXT)
	$(CC) $(NC_CFLAGS_CORE) -Wpedantic -Werror -DNK_SAVES_TEST_SEAMS -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(filter-out $(NC_OBJ_DIR)/core/nk_zip.o,$(NC_OBJS_CORE)) src/core/nk_zip.c \
		tests/native/native_test_isolation.c tests/native/test_nk_zip.c $(PLAYER_PLATFORM_LIBS) $(NK_ZIP_WRAP_FREAD) -o $(BUILD_ROOT)/test_nk_zip$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_nk_zip$(EXE_EXT)
	$(CC) $(NC_CFLAGS_CORE) -Wpedantic -Werror -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(NC_OBJS_CORE) \
		tests/native/native_test_isolation.c tests/native/test_steam_shortcuts.c $(PLAYER_PLATFORM_LIBS) -o $(BUILD_ROOT)/test_steam_shortcuts$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_steam_shortcuts$(EXE_EXT)
	$(CC) -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" tests/native/test_safe_math.c \
		-o $(BUILD_ROOT)/test_safe_math$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_safe_math$(EXE_EXT)
	$(CC) -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Itests/native -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		tests/native/pcm_wav_dump.c tests/native/test_pcm_wav_dump.c -o $(BUILD_ROOT)/test_pcm_wav_dump$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_pcm_wav_dump$(EXE_EXT)
	$(CC) $(NC_CFLAGS_CORE) -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(NC_OBJS_CORE) \
		src/rt/prx_loader.c src/rt/archive_vfs.c src/rt/pgd.c \
		tests/native/test_fuzz_parsers.c $(PLAYER_PLATFORM_LIBS) -o $(BUILD_ROOT)/test_fuzz_parsers$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_fuzz_parsers$(EXE_EXT) --iters 100
	$(call PSMF_PRODUCER_SELFTEST_CMD,100)
	$(CC) $(NC_CFLAGS_CORE) -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(NC_OBJS_CORE) \
		tests/native/test_input_profile.c $(PLAYER_PLATFORM_LIBS) -o $(BUILD_ROOT)/test_input_profile$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_input_profile$(EXE_EXT)
	$(call ED25519_VERIFY_SELFTEST_CMD)
	$(call RELAY_CODEC_SELFTEST_CMD)
	$(call ADHOC_NET_SELFTEST_CMD)
	$(call RELAY_CLIENT_SELFTEST_CMD)
	$(call LAN_HOST_SELFTEST_CMD)
	$(call ACHIEVEMENTS_SELFTEST_CMD)
	$(CC) $(NC_CFLAGS_CORE) -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(NC_OBJS_CORE) \
		tests/native/native_test_isolation.c tests/native/test_portable_mode.c $(PLAYER_PLATFORM_LIBS) -o $(BUILD_ROOT)/test_portable_mode$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_portable_mode$(EXE_EXT); rc=$$?; \
		if [ "$$rc" = 77 ]; then echo "SKIP test_portable_mode too-long case (exit 77; the reason is printed above)"; \
		elif [ "$$rc" != 0 ]; then exit "$$rc"; fi
	$(CC) $(NC_CFLAGS_CORE) -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(NC_OBJS_CORE) \
		tests/native/native_test_isolation.c tests/native/test_data_migrate.c $(PLAYER_PLATFORM_LIBS) -o $(BUILD_ROOT)/test_data_migrate$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_data_migrate$(EXE_EXT)
ifeq ($(OS),Windows_NT)
	$(CC) -std=c99 -Wall -Wextra tests/native/argv_echo_helper.c -lshell32 -o $(BUILD_ROOT)/argv_echo_helper$(EXE_EXT)
	$(CC) $(NC_CFLAGS_CORE) -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(NC_OBJS_CORE) \
		tests/native/test_win32_process.c $(PLAYER_PLATFORM_LIBS) -o $(BUILD_ROOT)/test_win32_process$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_win32_process$(EXE_EXT)
else
	$(CC) $(NC_CFLAGS_CORE) -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(NC_OBJS_CORE) \
		tests/native/test_posix_process.c $(PLAYER_PLATFORM_LIBS) -o $(BUILD_ROOT)/test_posix_process$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_posix_process$(EXE_EXT)
endif

FUZZ_ITERS ?= 5000
ifeq ($(OS),Windows_NT)
FUZZ_SAN_FLAGS :=
else
FUZZ_SAN_FLAGS := -fsanitize=address,undefined -fno-sanitize-recover=all
endif
DISC_EXPAND_UBSAN_FLAGS := -fsanitize=undefined -fno-sanitize-recover=all

fuzz-parsers:
	@$(call nk_mkdir,$(BUILD_ROOT))
	$(CC) -std=c99 -Wall -Wextra $(FUZZ_SAN_FLAGS) -Isrc/core -Isrc/core/generated -Isrc/rt -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" \
		$(PLAYER_CORE_SOURCES) $(PLAYER_PLAT_SOURCES) src/rt/prx_loader.c src/rt/archive_vfs.c src/rt/pgd.c \
		tests/native/test_fuzz_parsers.c $(PLAYER_PLATFORM_LIBS) -o $(BUILD_ROOT)/test_fuzz_parsers$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_fuzz_parsers$(EXE_EXT) --iters $(FUZZ_ITERS)
	$(MAKE) --no-print-directory psmf-producer-selftest \
		PSMF_FUZZ_ITERS=$(FUZZ_ITERS) FUZZ_SAN_FLAGS="$(FUZZ_SAN_FLAGS)"
	$(MAKE) --no-print-directory psmf-media-selftest \
		MEDIA_FUZZ_ITERS=$(FUZZ_ITERS) FUZZ_SAN_FLAGS="$(FUZZ_SAN_FLAGS)"
ifneq ($(strip $(FUZZ_SAN_FLAGS)),)
# test_disc_expand under UBSan: libchdr's sources are compiled with their own flags plus
# DISC_EXPAND_UBSAN_FLAGS, so undefined behaviour inside the vendored decoders stops the run
# (the crafted CHD FLAC frames reach dr_flac's sample reconstruction). UBSan only: the test's
# failing-allocator cases wrap malloc, which AddressSanitizer's allocator does not go through.
	$(MAKE) --no-print-directory native-core-objects-core
	@$(call nk_mkdir,$(BUILD_ROOT)/disc-expand-ubsan)
	$(foreach s,$(LIBCHDR_SRCS),$(CC) $(LIBCHDR_CFLAGS) $(DISC_EXPAND_UBSAN_FLAGS) -c $(s) -o $(BUILD_ROOT)/disc-expand-ubsan/$(notdir $(s:.c=.o))$(NEWLINE))
	$(CC) $(NC_CFLAGS_CORE) -Werror $(DISC_EXPAND_UBSAN_FLAGS) $(LIBCHDR_INC) -DSR_SELFTEST_BUILD_ROOT=\"$(BUILD_ROOT)\" $(NC_OBJS_CORE) $(PLAYER_CHD_SRCS) \
		tests/native/native_test_isolation.c tests/native/test_disc_expand.c $(BUILD_ROOT)/disc-expand-ubsan/*.o $(PLAYER_PLATFORM_LIBS) $(DISC_EXPAND_THREAD_LIBS) $(DISC_EXPAND_WRAP_MALLOC) \
		-o $(BUILD_ROOT)/test_disc_expand_ubsan$(EXE_EXT)
	$(BUILD_ROOT_RUN)/test_disc_expand_ubsan$(EXE_EXT)
endif
