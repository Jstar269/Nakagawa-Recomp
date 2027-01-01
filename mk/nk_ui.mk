# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors
# One owned inventory for the nk_ui build inputs.

# The level the UI units are compiled at in the player, in its UI test builds and in the UI
# selftests that compare the committed draw-list goldens (#4027). Everything else keeps
# RUNTIME_OPT, whose -O0 default stays what a direct-Make title build, the generated C and the
# rest of the player are measured and debugged at; a title's runtime, which holds the pause
# pages and Ace Mode's UI, takes its level from RUNTIME_OPT as before (-O2 in a package build).
# -ffp-contract=off keeps the level from changing a result: an optimising compiler may
# otherwise fuse a multiply and an add into one rounding on a host whose baseline has that
# instruction (arm64), so the waves and the layout would no longer match the x86-64 goldens.
# CMakeLists.txt sets the same options (NK_UI_COMPILE_OPTIONS;
# tools/test_build_system_parity.py).
NK_UI_OPT ?= -O2 -ffp-contract=off
NK_UI_CORE_SRCS := \
	src/ui/nk_ui.c \
	src/ui/nk_ui_clay.c \
	src/ui/nk_ui_theme.c \
	src/ui/nk_ui_draw.c \
	src/ui/nk_ui_text.c \
	src/ui/nk_ui_widgets.c \
	src/ui/nk_ui_waves.c \
	src/ui/nk_ui_dump.c \
	src/ui/nk_ui_focus.c \
	src/ui/nk_ui_input.c \
	src/ui/nk_ui_prompts.c \
	src/ui/nk_ui_image.c \
	src/ui/nk_ui_assets.c

NK_UI_EDGE_SRCS := \
	src/ui/nk_ui_sdl_input.c \
	src/ui/nk_ui_ttf.c

NK_UI_BACKEND_SRCS := \
	src/ui/backend/nk_ui_sdlr.c \
	src/ui/backend/nk_ui_vk.c

# The title-flow screens: the title page, the one-card flow pages,
# About, the setup wizard, the game-found card, Settings, Controls and the developer log, with
# the frame and form code they share (scr_flow.c, scr_form.c), and the on-screen keyboard
# the nickname editor uses (ui_keyboard.c); the hidden moment, Love All and the launcher
# themes (launcher_secret.c, scr_love_all.c, love_all_credits.c, launcher_themes.c).
NK_UI_PLAYER_TITLE_SRCS := \
	src/player/ui/scr_title.c \
	src/player/ui/scr_flow.c \
	src/player/ui/scr_form.c \
	src/player/ui/scr_build.c \
	src/player/ui/scr_remove.c \
	src/player/ui/scr_stop.c \
	src/player/ui/scr_rebuild.c \
	src/player/ui/scr_prereq.c \
	src/player/ui/scr_error.c \
	src/player/ui/scr_about.c \
	src/player/ui/scr_news.c \
	src/player/ui/scr_welcome.c \
	src/player/ui/scr_wizard.c \
	src/player/ui/scr_disc.c \
	src/player/ui/scr_settings.c \
	src/player/ui/scr_controller.c \
	src/player/ui/scr_devlog.c \
	src/player/ui/ui_keyboard.c \
	src/player/ui/launcher_secret.c \
	src/player/ui/launcher_themes.c \
	src/player/ui/scr_love_all.c \
	src/player/ui/love_all_credits.c

NK_UI_PLAYER_C5_SRCS := \
	src/player/ui/player_ui_nk.c \
	src/player/ui/player_ui_access.c \
	src/player/ui/ui_router.c \
	src/player/ui/scr_library.c \
	$(NK_UI_PLAYER_TITLE_SRCS)

# The next UI's SDL host pieces: disc art on a worker thread, launcher sounds, the
# launcher music with its Ogg Vorbis decoder (stb_vorbis, built only here), and a
# highlighted game's SND0.AT3 clip (its decoder is PLAYER_ATRAC_OBJS, mk/pipeline.mk).
NK_UI_PLAYER_HOST_SRCS := \
	src/rt/psmf_producer.c \
	src/player/ui/player_ui_icon.c \
	src/player/ui/player_ui_art.c \
	src/player/ui/player_ui_sound.c \
	src/player/ui/player_ui_music.c \
	src/player/ui/player_ui_snd0.c \
	src/player/ui/player_ui_vorbis.c

# The overlay pages built so far (C9c, and the developer pages of #314).
# They are SDL-free; overlay_host.c is the runtime's SDL side and builds only into it.
NK_UI_OVERLAY_C9C_SRCS := \
	src/rt/overlay/nk_overlay.c \
	src/rt/overlay/overlay_pause.c \
	src/rt/overlay/overlay_quick.c \
	src/rt/overlay/overlay_dialogs.c \
	src/rt/overlay/overlay_controls.c \
	src/rt/overlay/overlay_dev.c

NK_UI_OVERLAY_HOST_SRCS := src/rt/overlay/overlay_host.c

# The controls page reads the input profile's keys and their names (#1159), so the
# overlay's own tests link the input profile and what it needs; the runtime already does.
NK_UI_OVERLAY_CORE_SRCS = src/core/nk_shared_helpers.c src/core/nk_input_profile.c src/core/nk_json.c $(PLAYER_PLATFORM_SRC)

NK_UI_NATIVE_CORE_SRCS := $(NK_UI_CORE_SRCS) $(NK_UI_EDGE_SRCS) $(NK_UI_BACKEND_SRCS)
