/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The Enhanced page's parts as a new settings file shows them: each part's name, its row word
 * for the fresh value and its sentence. The screen-only target (test_player_screens.c) does not
 * link the player model, so it lays the page out from this table; test_player_state.c links the
 * model and checks every row against the shipped part table, so a changed sentence fails there
 * instead of leaving the screen test drawing stale text. */
#ifndef NK_TEST_PLAYER_ENHANCED_FIXTURE_H
#define NK_TEST_PLAYER_ENHANCED_FIXTURE_H

#include "player_state.h"
#include "../../src/ui/nk_ui_text.h"

typedef struct {
    const char *name;
    const char *value;
    const char *sentence;
} EnhancedPartFixture;

/* One row per part, in PLAYER_PART_* order; the size is pinned so a new part cannot be left out. */
static const EnhancedPartFixture k_enhanced_parts[] = {
    {"Texture filtering", "16x",
     "Keeps slanted surfaces sharp. Save pictures keep the filtering."},
    {"Crisp system text", "On",
     "Draws the on-screen keyboard at your screen's resolution."},
    {"Speed readout", "Off", "The game's speed and frame rate in a corner, over its HUD."},
    {"Game badge", "On", "Names the mode for a few seconds when a game starts."},
    {"Widescreen", "Off", "Shows more 3D space; the HUD keeps its shape. Some objects pop in. "
                            "Smooth motion disables it."},
    {"Smooth motion", "Off", "On doubles steady 30 FPS. Match display smooths 30 or 60 FPS up to 360 Hz. Adds up to 31 ms of delay."},
    {"Clean pitched sound", "Off",
     "Sounds played at a changed pitch come out cleaner. The game reads the changed sound too."},
    {"Finer patches", "Off",
     "Rounder curved surfaces. Slower. Save pictures show it too."},
    {"Wider culling", "Off", "Draws what the game would leave out at the edges of a wide picture. Ace "
                             "only, with Widescreen, in games with a build for it. Changes gameplay."},
    {"Sharper enlarging", "Off", "AMD FSR 1 sharpens what you see and record. Screenshots "
                                  "and save pictures don't change."},
    {"Stick dead zone", "Off", "Makes small pushes of the stick count in games that ignore them. Ace only. Changes gameplay."},
    {NK_UI_STR(ADAPTER_LOADING_SPEED), NK_UI_STR(ADAPTER_LOADING_AUTOMATIC), NK_UI_STR(ADAPTER_LOADING_DESCRIPTION)},
    {"Full 32-bit color", "Off", "Shows 16-bit games in full color, without dither. Uses more memory."},
    {"Supersampling", "Off", "Smooths jagged edges. 2x takes 4 times the GPU work, 4x 16 times."},
    {"Smooth far textures", "Off", "Slightly less shimmer on far textures. Uses CPU; may stutter "
                                    "on new textures."},
    {"Texture pack", "Off",
     "Draws the texture pack chosen on a game's page. Save pictures show it too."},
    {"Late pad sampling", "Off",
     "Reads your buttons later in each frame. Ace only, with 60 FPS logic. Changes the game's timing and gameplay."},
    {"Soft shadows", "Off", "Ace only, in games whose package names their shadows. Softens shadow "
                            "edges. Save pictures show it too."},
    {"Unclipped sound", "Off", "Softens loud sound that the PSP clips. Changes only what you hear; sound "
                               "plays 1.6 ms later."},
    {"Texture scaling", "Off",
     "Redraws textures with xBRZ. Uses GPU memory. Save pictures show it too."},
    {"Smart 2D filter", "Off",
     "Sharp HUD art above 1x, but soft text turns blocky. Save pictures show it too."},
    {"32-bit depth", "Off",
     "Far surfaces flicker less, but decals can speckle. Uses more GPU memory. Save pictures show "
     "it too."},
    {"Picture shape", "Adaptive", "Sets how wide the extra view gets. Adaptive follows your window."},
    {"Low latency", "Off", NK_UI_STR(ADAPTER_LATENCY_DESCRIPTION)},
    {"HDR output", "Off", NK_UI_STR(ADAPTER_HDR_DESCRIPTION)},
    {NK_UI_STR(ADAPTER_FAST_FORWARD_SPEED), "3x", NK_UI_STR(ADAPTER_FAST_FORWARD_DESCRIPTION)},
    {"Smooth lines", "Off",
     "Ace only. Above 1x, slanted lines are drawn without steps. Save pictures show it too."},
    {"Sharp game text", "Off",
     "Sharper text when the render scale is above 1x. Some soft shapes may get double edges."},
    {"Sharper movies", "Off",
     "Uses Anime4K or FSR 1 to make movies sharper."},
    {"Movie captions", "Off", "Shows captions from captions.txt in your data folder."},
    {"Brightness", "100%", NK_UI_STR(ADAPTER_BRIGHTNESS_DESCRIPTION)},
    {"Contrast", "100%", NK_UI_STR(ADAPTER_CONTRAST_DESCRIPTION)},
    {"Saturation", "100%", NK_UI_STR(ADAPTER_SATURATION_DESCRIPTION)},
    {"Gamma", "1.0", NK_UI_STR(ADAPTER_GAMMA_DESCRIPTION)},
    {"Glow", "Off", NK_UI_STR(ADAPTER_GLOW_DESCRIPTION)},
};
typedef char player_enhanced_fixture_matches_parts[
    sizeof(k_enhanced_parts) / sizeof(k_enhanced_parts[0]) == PLAYER_PART_COUNT ? 1 : -1];

#endif
