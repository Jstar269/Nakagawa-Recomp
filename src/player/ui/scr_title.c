/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Title detail: the hero art and package status on the left; the name, status
   chips, actions and compatibility card on the right; the prompt bar below.
   Layout follows the design system (docs/PLAYER_UI_DESIGN.md). */

#include "player_ui_nk.h"
#include "nk_steam_shortcuts.h"
#include "nk_launch.h"
#include "nk_ui_text.h"
#include "nk_ui_widgets.h"
#include "scr_shared.h"
#ifdef NK_PLAYER_UI_REGRESSION_TEST
#include "nk_ui_draw.h"
#endif

#include <math.h>
#include <stdio.h>
#include <string.h>

#define TITLE_ID(offset) NK_UI_ID(NK_UI_ID_SCREEN_TITLE, (offset))
#define TITLE_ID_TOP TITLE_ID(0x000010u)
#define TITLE_ID_PROMPTS TITLE_ID(0x0005F0u)
#define TITLE_ID_BODY TITLE_ID(0x000020u)
#define TITLE_ID_STATUS_CARD TITLE_ID(0x000009u)
#define TITLE_ID_STATUS_HEAD TITLE_ID(0x000024u)
#define TITLE_ID_STATUS_EYEBROW TITLE_ID(0x000025u)
#define TITLE_ID_STATUS_PILL TITLE_ID(0x000026u)
#define TITLE_ID_STATUS_DETAIL TITLE_ID(0x00000Au)
#define TITLE_ID_INBOX_NOTICE TITLE_ID(0x0000D1u)
#define TITLE_ID_INBOX_REPLACE TITLE_ID(0x0000D2u)
#define TITLE_ID_INBOX_PLAYS TITLE_ID(0x0000D4u)
#define TITLE_ID_INBOX_REASON TITLE_ID(0x0000D5u)
#define TITLE_ID_INBOX_FOLDER TITLE_ID(0x0000D6u)
#define TITLE_ID_INBOX_WORKING TITLE_ID(0x0000D7u)
#define TITLE_ID_NOTE TITLE_ID(0x00000Bu)
#define TITLE_ID_NOTE_TEXT TITLE_ID(0x00000Cu)
#define TITLE_ID_NAME TITLE_ID(0x000003u)
#define TITLE_ID_DISC TITLE_ID(0x000004u)
#define TITLE_ID_DOCUMENT TITLE_ID(0x0000DCu)
#define TITLE_ID_CHIPS TITLE_ID(0x000027u)
#define TITLE_ID_CHIP_STATUS TITLE_ID(0x000028u)
#define TITLE_ID_OLDER_SAVE TITLE_ID(0x0000D8u)
#define TITLE_ID_OLDER_SAVE_PILL TITLE_ID(0x0000D9u)
#define TITLE_ID_OLDER_SAVE_DETAIL TITLE_ID(0x0000DAu)
#define TITLE_ID_CHIP_BADGE TITLE_ID(0x000029u)
#define TITLE_ID_ACTIONS TITLE_ID(0x00002Au)
#define TITLE_ID_BUILD_PREFLIGHT TITLE_ID(0x000030u)
#define TITLE_ID_BUILD_FOLDER TITLE_ID(0x000031u)
#define TITLE_ID_INPUT_ACTIONS TITLE_ID(0x000032u)
#define TITLE_ID_INPUT_GUIDE TITLE_ID(0x000100u)
#define TITLE_ID_STALL_CODE TITLE_ID(0x000034u)
#define TITLE_ID_STALL_NOTICE TITLE_ID(0x000035u)
#define TITLE_ID_STALL_EYEBROW TITLE_ID(0x000036u)
#define TITLE_ID_STALL_TEXT TITLE_ID(0x000037u)
#define TITLE_ID_STALL_ACTIONS TITLE_ID(0x000038u)
#define TITLE_ID_RENDER_NOTICE TITLE_ID(0x000070u)
#define TITLE_ID_RENDER_HEAD TITLE_ID(0x000071u)
#define TITLE_ID_RENDER_EYEBROW TITLE_ID(0x000072u)
#define TITLE_ID_RENDER_PILL TITLE_ID(0x000073u)
#define TITLE_ID_RENDER_TEXT TITLE_ID(0x000074u)
#define TITLE_ID_LOCAL_PLAY TITLE_ID(0x000075u) /* Local play: this game hosts the room */
#define TITLE_ID_WONT_BOOT_BUILD TITLE_ID(0x000076u)
#define TITLE_ID_PLAYERS TITLE_ID(0x000077u) /* how many people play this game online */
#define TITLE_ID_PLAY_ONLINE TITLE_ID(0x0000B7u) /* Play online with the line under it */
#define TITLE_ID_PLAY_ONLINE_TEXT TITLE_ID(0x0000A9u)
#define TITLE_ID_FONT_NOTE TITLE_ID(0x000078u)
#define TITLE_ID_FONT_EYEBROW TITLE_ID(0x000079u)
#define TITLE_ID_FONT_TEXT TITLE_ID(0x00007Au)
#define TITLE_ID_FONT_ACTIONS TITLE_ID(0x00007Bu)
#define TITLE_ID_OFFER_CARD TITLE_ID(0x00007Cu)
#define TITLE_ID_OFFER_HEADING TITLE_ID(0x00007Du)
#define TITLE_ID_OFFER_TEXT TITLE_ID(0x00007Eu)
#define TITLE_ID_OFFER_ACTIONS TITLE_ID(0x00007Fu)
#define TITLE_ID_START_CARD TITLE_ID(0x000039u)
#define TITLE_ID_START_NAME TITLE_ID(0x00003Au)
#define TITLE_ID_START_TEXT TITLE_ID(0x00003Bu)
#define TITLE_ID_START_BAR TITLE_ID(0x00003Cu)
#define TITLE_ID_MOVE_PROGRESS TITLE_ID(0x000090u)
#define TITLE_ID_MOVE_CANCEL TITLE_ID(0x000091u)
#define TITLE_ID_ACHIEVEMENTS TITLE_ID(0x000080u)
#define TITLE_ID_ACHIEVEMENTS_HEAD TITLE_ID(0x000081u)
#define TITLE_ID_ACHIEVEMENTS_STATUS TITLE_ID(0x000082u)
#define TITLE_ID_ACHIEVEMENTS_PROGRESS TITLE_ID(0x000083u)
#define TITLE_ID_ACHIEVEMENTS_COUNT TITLE_ID(0x000084u)
#define TITLE_ID_ACHIEVEMENTS_POINTS TITLE_ID(0x000085u)
#define TITLE_ID_ACHIEVEMENTS_BAR TITLE_ID(0x000086u)
#define TITLE_ID_ACHIEVEMENTS_NOTICE TITLE_ID(0x000087u)
#define TITLE_ID_ACHIEVEMENTS_NOTICE_SLOT TITLE_ID(0x000088u)
#define TITLE_ID_ACHIEVEMENTS_NOTICE_ICON TITLE_ID(0x000089u) /* the slot's art: slot + 1 */
#define TITLE_ID_ACHIEVEMENTS_NOTICE_TEXT TITLE_ID(0x00008Au)
#define TITLE_ID_ACHIEVEMENTS_NOTICE_EYEBROW TITLE_ID(0x00008Bu)
#define TITLE_ID_ACHIEVEMENTS_NOTICE_REASON TITLE_ID(0x00008Cu)
#define TITLE_ID_ACHIEVEMENTS_LIST TITLE_ID(0x00008Du)
#define TITLE_ID_ACHIEVEMENTS_SPACER TITLE_ID(0x00008Eu)
#define TITLE_ID_ACHIEVEMENTS_MORE TITLE_ID(0x0000D0u)
/* One achievement row's parts, TITLE_ID_ACH_ROW_PARTS to a row: + 0 the row, + 1 its icon
   slot, + 2 the slot's picture or glyph, + 3 its text column, + 4 its title, + 5 its
   description, + 6 its points pill, + 7 the pill's text. */
#define TITLE_ID_ACH_ROW TITLE_ID(0x001000u)
#define TITLE_ID_ACH_ROW_SPAN 0x1000u
#define TITLE_ID_ACH_ROW_PARTS 16u
#define TITLE_ACH_ROWS_MAX (TITLE_ID_ACH_ROW_SPAN / TITLE_ID_ACH_ROW_PARTS)
#define TITLE_ID_COMPAT_CATEGORY TITLE_ID(0x00002Du)
#define TITLE_ID_COMPAT_UNKNOWN TITLE_ID(0x00002Bu) /* no test results: one line by PLAY */
#define TITLE_ID_NO_VULKAN TITLE_ID(0x0000DBu)      /* the device has no Vulkan 1.1: one line by PLAY */
#define TITLE_ID_REMOVE_ROW TITLE_ID(0x00002Fu)
#define TITLE_ID_ENH_CARD TITLE_ID(0x000060u)
#define TITLE_ID_ENH_HEAD TITLE_ID(0x000061u)
#define TITLE_ID_ENH_EYEBROW TITLE_ID(0x000062u)
#define TITLE_ID_ENH_TAG TITLE_ID(0x000063u)
#define TITLE_ID_ENH_TEXT TITLE_ID(0x000065u)
#define TITLE_ID_ENH_PROBLEM TITLE_ID(0x000066u)
#define TITLE_ID_ENH_SESSION TITLE_ID(0x000067u)
#define TITLE_ID_PACKAGE_NOTICE TITLE_ID(0x000064u)
#define TITLE_ID_ACE_ROW TITLE_ID(0x000068u)
#define TITLE_ID_ACE_TEXT TITLE_ID(0x000069u)
#define TITLE_ID_ACE_LAST TITLE_ID(0x00006Au)
#define TITLE_ID_RECORD_CARD TITLE_ID(0x0000E0u)
#define TITLE_ID_RECORD_HEAD TITLE_ID(0x0000E1u)
#define TITLE_ID_RECORD_EYEBROW TITLE_ID(0x0000E2u)
#define TITLE_ID_RECORD_TAG TITLE_ID(0x0000E3u)
#define TITLE_ID_RECORD_TEXT TITLE_ID(0x0000E4u)
#define TITLE_ID_RECORD_LAST TITLE_ID(0x0000E5u)
#define TITLE_ID_RECORD_PATH TITLE_ID(0x0000E6u)
#define TITLE_ID_RECORD_PRIVATE TITLE_ID(0x0000E7u)
#define TITLE_ID_RECORD_SPACE TITLE_ID(0x0000E8u)

/* docs/COMPATIBILITY.md category -> player tier, for a title with no player
   record of its own (#1297). The same table is in the "Status words" section
   of docs/COMPATIBILITY.md; test_player_screens.c pins both. A category
   describes the project's test route, so each maps to the most a player can
   count on: a title that only boots to a named boundary is not promised more
   than its title screen. Experimental and Untested have no tier. */
static const struct {
    const char *category;
    PlayerUiTier tier;
} s_tier_by_category[] = {
    {"Works", PLAYER_UI_TIER_PERFECT},
    {"Partially works", PLAYER_UI_TIER_IN_GAME},
    {"Boots to a named boundary", PLAYER_UI_TIER_TITLE_SCREEN},
    {"Not started", PLAYER_UI_TIER_WONT_BOOT},
    {"Not supported", PLAYER_UI_TIER_WONT_BOOT},
    {"Experimental", PLAYER_UI_TIER_NONE},
    {"Untested", PLAYER_UI_TIER_NONE}
};

PlayerUiTier player_ui_tier_for_category(const char *category) {
    if (category == NULL) return PLAYER_UI_TIER_NONE;
    for (size_t i = 0u; i < sizeof(s_tier_by_category) / sizeof(s_tier_by_category[0]);
         ++i) {
        if (strcmp(category, s_tier_by_category[i].category) == 0) {
            return s_tier_by_category[i].tier;
        }
    }
    return PLAYER_UI_TIER_NONE;
}

const char *player_ui_tier_word(PlayerUiTier tier) {
    switch (tier) {
        case PLAYER_UI_TIER_PERFECT: return NK_UI_STR(TITLE_TIER_PERFECT);
        case PLAYER_UI_TIER_PLAYABLE: return NK_UI_STR(TITLE_TIER_PLAYABLE);
        case PLAYER_UI_TIER_IN_GAME: return NK_UI_STR(TITLE_TIER_IN_GAME);
        case PLAYER_UI_TIER_MENU: return NK_UI_STR(TITLE_TIER_MENU);
        case PLAYER_UI_TIER_TITLE_SCREEN: return NK_UI_STR(TITLE_TIER_TITLE_SCREEN);
        case PLAYER_UI_TIER_WONT_BOOT: return NK_UI_STR(TITLE_TIER_WONT_BOOT);
        case PLAYER_UI_TIER_NONE:
        default: return NULL;
    }
}

void player_ui_package_action(PlayerUiTitle *title, bool can_build, NkRuntimePackageStatus status,
                              bool import_ready, bool blocked) {
    title->primary_action = PLAYER_UI_PRIMARY_NONE;
    if (!can_build && nk_android_disc_needs_picker(title->library_status_detail)) {
        title->input_note = "";
        title->primary_action_label = NK_UI_STR(WIZARD_CHOOSE_DISC);
        title->primary_action_enabled = true;
        return;
    }
    if (status == NK_RUNTIME_PACKAGE_MISSING && import_ready) {
        title->input_note = "";
        title->primary_action_label = NK_UI_STR(ADAPTER_TITLE_ACTION_IMPORT_AND_PLAY);
        title->primary_action = PLAYER_UI_PRIMARY_PLAY;
    } else if (!can_build) {
        title->primary_action_label = "";
        /* Keep any diagnostic on the package card. Without one the card
           already shows the transfer instructions as its default sentence. */
        if (title->library_status_detail && title->library_status_detail[0]) {
            title->input_note = NK_UI_STR(SHARED_PACKAGE_TO_PHONE);
        }
    } else {
        title->primary_action_label = status == NK_RUNTIME_PACKAGE_MISSING
            ? NK_UI_STR(ADAPTER_TITLE_ACTION_BUILD_PACKAGE)
            : NK_UI_STR(ADAPTER_TITLE_ACTION_REBUILD_PACKAGE);
        if (status == NK_RUNTIME_PACKAGE_INCOMPATIBLE) {
            title->primary_action = PLAYER_UI_PRIMARY_REBUILD;
        } else if (!blocked) {
            title->primary_action = PLAYER_UI_PRIMARY_BUILD;
        }
    }
    title->primary_action_enabled = title->primary_action != PLAYER_UI_PRIMARY_NONE;
}

/* The package card's sentence for each package state (#1297). */
static const char *package_state_text(const PlayerUiTitleModel *model) {
    switch (model->title->package_state) {
        case PLAYER_UI_PACKAGE_READY: return NK_UI_STR(TITLE_PACKAGE_READY);
        case PLAYER_UI_PACKAGE_CHECKING: return NK_UI_STR(TITLE_PACKAGE_CHECKING);
        case PLAYER_UI_PACKAGE_BUILDING: return NK_UI_STR(TITLE_PACKAGE_BUILDING);
        case PLAYER_UI_PACKAGE_CHECK_FAILED: return NK_UI_STR(TITLE_PACKAGE_CHECK_FAILED);
        case PLAYER_UI_PACKAGE_STARTING:
            return NK_UI_STR(TITLE_PACKAGE_STARTING);
        case PLAYER_UI_PACKAGE_RUNNING:
            return model->build_unavailable ? NK_UI_STR(TITLE_PACKAGE_RUNNING_DEVICE)
                                            : NK_UI_STR(TITLE_PACKAGE_RUNNING);
        case PLAYER_UI_PACKAGE_STOPPING:
            return NK_UI_STR(TITLE_PACKAGE_STOPPING);
        case PLAYER_UI_PACKAGE_MISSING:
        default:
            return model->title->primary_action == PLAYER_UI_PRIMARY_PLAY || !model->build_unavailable
                ? NK_UI_STR(TITLE_PACKAGE_NOT_READY) : NK_UI_STR(SHARED_PACKAGE_TO_PHONE);
    }
}

NkInboxCopy player_ui_inbox_answer(NkAndroidInboxComparison compared, NkInboxCopy copy) {
    if (copy != NK_INBOX_READY) return copy;
    return compared == NK_ANDROID_INBOX_NONE ? NK_INBOX_UNAVAILABLE : NK_INBOX_INSTALLED_INCOMPLETE;
}

/* Replace the generic transfer advice with the inbox diagnosis. Only
   player_ui_package_action decides whether the live check permits import. */
void player_ui_title_inbox(PlayerUiTitle *title, NkInboxCopy copy) {
    if (nk_android_disc_needs_picker(title->library_status_detail)) return;
    title->input_note = "";
    switch (copy) {
    case NK_INBOX_PENDING: title->library_status_detail = NK_UI_STR(TITLE_PACKAGE_CHECKING); break;
    case NK_INBOX_EMPTY: title->library_status_detail = NK_UI_STR(TITLE_INBOX_EMPTY); break;
    case NK_INBOX_NESTED: title->library_status_detail = NK_UI_STR(TITLE_INBOX_NESTED); break;
    case NK_INBOX_MISSING_IDENTITY: title->library_status_detail = NK_UI_STR(TITLE_INBOX_IDENTITY); break;
    case NK_INBOX_MISSING_MANIFEST: title->library_status_detail = NK_UI_STR(TITLE_INBOX_MANIFEST); break;
    case NK_INBOX_UNAVAILABLE: title->library_status_detail = NK_UI_STR(TITLE_INBOX_UNAVAILABLE); break;
    case NK_INBOX_READY: title->library_status_detail = NK_UI_STR(TITLE_INBOX_READY); break;
    case NK_INBOX_INSTALLED_INCOMPLETE:
        title->library_status_detail = NK_UI_STR(TITLE_INBOX_INCOMPLETE);
        break;
    case NK_INBOX_OTHER_MODE:
        title->library_status_detail = NK_UI_STR(TITLE_INBOX_OTHER_MODE);
        break;
    }
}

/* ---- RetroAchievements card (#1316) ---------------------------------------------------- */

/* The glyphs an achievement's slot shows when it has no badge picture, drawn from the UI's own
   shapes in a 48 x 48 box: a filled trophy for an unlocked one, a padlock outline for a locked
   one, and an exclamation in a ring for the card's notice. An outline is a filled shape with
   the slot's own fill drawn inside it, so `ground` is the slot's fill. The arrays are static
   (nk_ui_shapes keeps a pointer until the frame is drawn) and coloured each frame from the
   theme. */
static NkUiShape g_trophy[] = {
    {NK_UI_SHAPE_CIRCLE, 0u, 0.0f, 0u, {12.5f, 17.0f, 5.5f}},
    {NK_UI_SHAPE_CIRCLE, 0u, 0.0f, 0u, {12.5f, 17.0f, 3.0f}},
    {NK_UI_SHAPE_CIRCLE, 0u, 0.0f, 0u, {35.5f, 17.0f, 5.5f}},
    {NK_UI_SHAPE_CIRCLE, 0u, 0.0f, 0u, {35.5f, 17.0f, 3.0f}},
    {NK_UI_SHAPE_RECT, 0u, 1.5f, 0u, {13.0f, 8.0f, 22.0f, 4.0f}},
    {NK_UI_SHAPE_POLY, 0u, 0.0f, 4u, {14.5f, 11.0f, 33.5f, 11.0f, 32.0f, 24.0f, 16.0f, 24.0f}},
    {NK_UI_SHAPE_CIRCLE, 0u, 0.0f, 0u, {24.0f, 23.5f, 8.0f}},
    {NK_UI_SHAPE_RECT, 0u, 0.0f, 0u, {22.0f, 30.0f, 4.0f, 6.0f}},
    {NK_UI_SHAPE_RECT, 0u, 1.5f, 0u, {16.5f, 35.5f, 15.0f, 4.0f}},
    {NK_UI_SHAPE_RECT, 0u, 1.5f, 0u, {14.0f, 39.0f, 20.0f, 3.5f}},
};
static const bool g_trophy_ground[] = {false, true, false, true, false,
                                       false, false, false, false, false};
static NkUiShape g_padlock[] = {
    {NK_UI_SHAPE_CIRCLE, 0u, 0.0f, 0u, {24.0f, 19.0f, 9.0f}},
    {NK_UI_SHAPE_CIRCLE, 0u, 0.0f, 0u, {24.0f, 19.0f, 6.5f}},
    {NK_UI_SHAPE_RECT, 0u, 0.0f, 0u, {14.0f, 19.0f, 20.0f, 6.0f}},
    {NK_UI_SHAPE_RECT, 0u, 0.0f, 0u, {15.0f, 19.0f, 2.5f, 6.0f}},
    {NK_UI_SHAPE_RECT, 0u, 0.0f, 0u, {30.5f, 19.0f, 2.5f, 6.0f}},
    {NK_UI_SHAPE_RECT, 0u, 3.0f, 0u, {11.5f, 24.0f, 25.0f, 18.0f}},
    {NK_UI_SHAPE_RECT, 0u, 1.5f, 0u, {14.0f, 26.5f, 20.0f, 13.0f}},
    {NK_UI_SHAPE_CIRCLE, 0u, 0.0f, 0u, {24.0f, 31.5f, 2.4f}},
    {NK_UI_SHAPE_RECT, 0u, 0.8f, 0u, {23.0f, 32.5f, 2.0f, 4.5f}},
};
static const bool g_padlock_ground[] = {false, true, true, false, false,
                                        false, true, false, false};
static NkUiShape g_notice_mark[] = {
    {NK_UI_SHAPE_CIRCLE, 0u, 0.0f, 0u, {24.0f, 24.0f, 15.0f}},
    {NK_UI_SHAPE_CIRCLE, 0u, 0.0f, 0u, {24.0f, 24.0f, 12.5f}},
    {NK_UI_SHAPE_RECT, 0u, 1.4f, 0u, {22.6f, 15.0f, 2.8f, 11.5f}},
    {NK_UI_SHAPE_CIRCLE, 0u, 0.0f, 0u, {24.0f, 31.5f, 1.9f}},
};
static const bool g_notice_ground[] = {false, true, false, false};

static void title_glyph_colour(NkUiShape *shapes, const bool *ground, size_t count,
                               uint32_t ink, uint32_t fill) {
    for (size_t i = 0; i < count; i++) shapes[i].rgba = ground[i] ? fill : ink;
}

/* The icon slot: `side` px square, framed in the accent for an unlocked achievement and in the
   hairline for a locked one, holding the badge picture when there is one, else `glyph`. */
static void title_achievement_slot(NkUi *ui, NkUiId id, float side, bool accent_frame,
                                   uint32_t fill, const NkUiImage *badge,
                                   const NkUiShape *glyph, size_t glyph_count) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout layout = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(side), sizing_fixed(side),
                                    0.0f);
    NkUiStyle style;
    memset(&style, 0, sizeof(style));
    layout.align_x = NK_UI_ALIGN_CENTER;
    layout.align_y = NK_UI_ALIGN_CENTER;
    style.fill_rgba = fill;
    style.border_rgba = accent_frame ? theme->accent_dark : theme->line_strong;
    style.border_width = accent_frame ? 2.0f : NK_UI_BORDER_HAIRLINE;
    style.corner_radius = NK_UI_RADIUS_CONTROL;
    if (!nk_ui_begin_container(ui, id, &layout, &style)) return;
    if (badge != NULL) {
        NkUiImageArt art;
        memset(&art, 0, sizeof(art));
        art.contain = badge;
        art.contain_scale = 1.0f;
        (void)nk_ui_image_art(ui, id + 1u, sizing_fixed(side - 8.0f),
                              sizing_fixed(side - 8.0f), &art);
    } else {
        NkUiShapeArt art;
        memset(&art, 0, sizeof(art));
        art.view_w = 48.0f;
        art.view_h = 48.0f;
        art.shapes = glyph;
        art.count = glyph_count;
        (void)nk_ui_shapes(ui, id + 1u, sizing_fixed(side - 6.0f), sizing_fixed(side - 6.0f),
                           &art);
    }
    nk_ui_end_container(ui);
}

/* The icon side: 48 px at 100 % text, growing with the text so it stays as tall as a row's
   two lines. */
static float title_achievement_icon(const NkUi *ui) {
    const float scale = nk_ui_text_scale(ui);
    return (float)(int)(48.0f * (scale > 1.0f ? scale : 1.0f) + 0.5f);
}

/* One achievement: its icon slot, its title in the strong style (two lines at most), its
   description under it in muted text (one line), and its points in a pill at the right:
   the number alone, since the card's progress line above says "N of M points" once.
   Unlocking brightens the title and points and adds the accent to the frame. */
static void title_achievement_row(NkUi *ui, size_t index, const PlayerUiAchievementRow *row,
                                  float inner) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    const NkUiId id = TITLE_ID_ACH_ROW + (NkUiId)(index * TITLE_ID_ACH_ROW_PARTS);
    const float side = title_achievement_icon(ui);
    const bool unlocked = row->unlocked;
    char points[16];
    NkUiTextStyle pill_text = nk_ui_type(NK_UI_TYPE_LABEL_S, unlocked ? theme->paper
                                                                       : theme->muted);
    (void)snprintf(points, sizeof(points), NK_UI_STR(TITLE_ACHIEVEMENT_ROW_POINTS_FORMAT), (unsigned)row->points);
    const char *pill_label = nk_ui_frame_text(ui, points);
    const float pill_w = nk_ui_text_width(ui, pill_label, &pill_text) + 2.0f * 10.0f + 2.0f;
    const float text_w = inner - side - pill_w - 2.0f * NK_UI_SPACE_3 - 2.0f * NK_UI_SPACE_2;
    NkUiLayout layout = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                    NK_UI_SPACE_3);
    NkUiStyle style;
    memset(&style, 0, sizeof(style));
    layout.align_y = NK_UI_ALIGN_CENTER;
    layout.padding_left = NK_UI_SPACE_2;
    layout.padding_right = NK_UI_SPACE_2;
    layout.padding_top = NK_UI_SPACE_2;
    layout.padding_bottom = NK_UI_SPACE_2;
    style.fill_rgba = unlocked ? theme->surface_high : 0u;
    style.corner_radius = NK_UI_RADIUS_CONTROL;
    if (!nk_ui_begin_container(ui, id, &layout, &style)) return;
    {
        const uint32_t fill = unlocked ? theme->surface_raised : theme->surface;
        if (unlocked) {
            title_glyph_colour(g_trophy, g_trophy_ground, sizeof(g_trophy) / sizeof(g_trophy[0]),
                               theme->accent_dark, theme->surface_raised);
        } else {
            title_glyph_colour(g_padlock, g_padlock_ground,
                               sizeof(g_padlock) / sizeof(g_padlock[0]), theme->dim,
                               theme->surface);
        }
        title_achievement_slot(ui, id + 1u, side, unlocked, fill, row->badge,
                               unlocked ? g_trophy : g_padlock,
                               unlocked ? sizeof(g_trophy) / sizeof(g_trophy[0])
                                        : sizeof(g_padlock) / sizeof(g_padlock[0]));
    }
    {
        NkUiLayout column = layout_make(NK_UI_LAYOUT_COLUMN,
                                        sizing_fixed(text_w > 40.0f ? text_w : 40.0f),
                                        sizing_fit(), 2.0f);
        if (nk_ui_begin_container(ui, id + 3u, &column, NULL)) {
            NkUiTextStyle title = nk_ui_type(NK_UI_TYPE_TILE_TITLE,
                                             unlocked ? theme->paper : theme->muted);
            NkUiTextStyle words = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
            nk_ui_text(ui, id + 4u,
                       nk_ui_text_clamp(ui, safe_text(row->title, NK_UI_STR(TITLE_ACHIEVEMENT_UNTITLED)),
                                        &title, text_w, 2), &title);
            if (row->description != NULL && row->description[0] != '\0') {
                nk_ui_text(ui, id + 5u,
                           nk_ui_text_clamp(ui, row->description, &words, text_w, 1), &words);
            }
            nk_ui_end_container(ui);
        }
    }
    {
        NkUiLayout pill = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(),
                                      sizing_fixed(nk_ui_line_box(ui, NK_UI_CHIP_HEIGHT,
                                                                  &pill_text)), 0.0f);
        NkUiStyle chip;
        memset(&chip, 0, sizeof(chip));
        pill.align_y = NK_UI_ALIGN_CENTER;
        pill.padding_left = 10.0f;
        pill.padding_right = 10.0f;
        chip.fill_rgba = theme->surface_high;
        chip.border_rgba = unlocked ? theme->accent_dark : theme->line_strong;
        chip.border_width = NK_UI_BORDER_HAIRLINE;
        chip.corner_radius = NK_UI_RADIUS_PILL;
        if (nk_ui_begin_container(ui, id + 6u, &pill, &chip)) {
            nk_ui_text(ui, id + 7u, pill_label, &pill_text);
            nk_ui_end_container(ui);
        }
    }
    nk_ui_end_container(ui);
}

/* The card's notice (cheats on, the 60 FPS game logic): the toast's shape without points, an
   icon slot, an eyebrow, and the reason in the dim style. */
static void title_achievements_notice(NkUi *ui, const char *reason, float inner) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    const float side = title_achievement_icon(ui);
    const float text_w = inner - side - NK_UI_SPACE_3 - 2.0f * NK_UI_SPACE_3;
    NkUiLayout layout = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                    NK_UI_SPACE_3);
    NkUiStyle style;
    memset(&style, 0, sizeof(style));
    layout.align_y = NK_UI_ALIGN_CENTER;
    layout.padding_left = NK_UI_SPACE_3;
    layout.padding_right = NK_UI_SPACE_3;
    layout.padding_top = NK_UI_SPACE_3;
    layout.padding_bottom = NK_UI_SPACE_3;
    style.fill_rgba = theme->surface_high;
    style.border_rgba = theme->warning;
    style.border_width = NK_UI_BORDER_HAIRLINE;
    style.corner_radius = NK_UI_RADIUS_CONTROL;
    if (!nk_ui_begin_container(ui, TITLE_ID_ACHIEVEMENTS_NOTICE, &layout, &style)) return;
    title_glyph_colour(g_notice_mark, g_notice_ground,
                       sizeof(g_notice_mark) / sizeof(g_notice_mark[0]), theme->warning,
                       theme->surface_raised);
    title_achievement_slot(ui, TITLE_ID_ACHIEVEMENTS_NOTICE_SLOT, side, false,
                           theme->surface_raised, NULL, g_notice_mark,
                           sizeof(g_notice_mark) / sizeof(g_notice_mark[0]));
    {
        NkUiLayout column = layout_make(NK_UI_LAYOUT_COLUMN,
                                        sizing_fixed(text_w > 40.0f ? text_w : 40.0f),
                                        sizing_fit(), 2.0f);
        if (nk_ui_begin_container(ui, TITLE_ID_ACHIEVEMENTS_NOTICE_TEXT, &column, NULL)) {
            NkUiTextStyle words = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
            nk_ui_text_role(ui, TITLE_ID_ACHIEVEMENTS_NOTICE_EYEBROW,
                            nk_ui_caps(ui, NK_UI_STR(TITLE_ACHIEVEMENT_NONE)), NK_UI_TYPE_EYEBROW,
                            theme->warning);
            nk_ui_text(ui, TITLE_ID_ACHIEVEMENTS_NOTICE_REASON, reason, &words);
            nk_ui_end_container(ui);
        }
    }
    nk_ui_end_container(ui);
}

/* The RetroAchievements card: "RetroAchievements · Casual" once (Casual Mode, which
   RetroAchievements formerly called Softcore), the set's progress (how
   many are unlocked, the points earned of the total, and a bar), the notice when nothing is
   earned now, the status line while no set is listed, then every achievement the player
   keeps, unlocked first. The rows are one focus stop: Up and Down read through them (#5916). */
static void title_achievements_card(NkUi *ui, const PlayerUiTitleModel *model, float inner) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    if (!nk_ui_card_begin(ui, TITLE_ID_ACHIEVEMENTS, sizing_grow(), sizing_fit(),
                          NK_UI_SPACE_3)) {
        return;
    }
    nk_ui_eyebrow(ui, TITLE_ID_ACHIEVEMENTS_HEAD, NK_UI_STR(TITLE_ACHIEVEMENTS_HEADING));
    if (model->achievement_count > 0u) {
        char count[64];
        char points[64];
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                     NK_UI_SPACE_3);
        const size_t total = model->achievement_total > model->achievement_count
                                 ? model->achievement_total : model->achievement_count;
        row.align_y = NK_UI_ALIGN_END;
        (void)snprintf(count, sizeof(count), NK_UI_STR(TITLE_ACHIEVEMENT_UNLOCKED_FORMAT),
                       (unsigned)model->achievements_unlocked, total);
        (void)snprintf(points, sizeof(points), NK_UI_STR(TITLE_ACHIEVEMENT_POINTS_FORMAT),
                       (unsigned)model->achievements_points_unlocked,
                       (unsigned)model->achievements_points_total);
        if (nk_ui_begin_container(ui, TITLE_ID_ACHIEVEMENTS_PROGRESS, &row, NULL)) {
            /* Each one line at its own width, so the points end where the bar ends. */
            NkUiLayout spacer = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fixed(1.0f),
                                            0.0f);
            NkUiTextStyle count_style = nk_ui_type(NK_UI_TYPE_TILE_TITLE, theme->paper);
            NkUiTextStyle points_style = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
            count_style.wrap = false;
            points_style.wrap = false;
            nk_ui_text(ui, TITLE_ID_ACHIEVEMENTS_COUNT, nk_ui_frame_text(ui, count), &count_style);
            if (nk_ui_begin_container(ui, TITLE_ID_ACHIEVEMENTS_SPACER, &spacer, NULL))
                nk_ui_end_container(ui);
            nk_ui_text(ui, TITLE_ID_ACHIEVEMENTS_POINTS, nk_ui_frame_text(ui, points),
                       &points_style);
            nk_ui_end_container(ui);
        }
        nk_ui_progress_bar(ui, TITLE_ID_ACHIEVEMENTS_BAR, inner,
                           total ? (float)model->achievements_unlocked / (float)total : 0.0f,
                           0.0);
    }
    if (model->achievements_notice != NULL && model->achievements_notice[0] != '\0') {
        title_achievements_notice(ui, model->achievements_notice, inner);
    }
    /* The status line says how the set is loaded; once it is, the progress above says it. */
    if (model->achievement_count == 0u && model->achievements_status != NULL &&
        model->achievements_status[0] != '\0') {
        nk_ui_text_role(ui, TITLE_ID_ACHIEVEMENTS_STATUS, model->achievements_status,
                        NK_UI_TYPE_BODY_S, theme->muted);
    }
    if (model->achievement_count > 0u && model->achievement_rows != NULL) {
        NkUiLayout list = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                      NK_UI_SPACE_1);
        if (nk_ui_begin_container(ui, TITLE_ID_ACHIEVEMENTS_LIST, &list, NULL)) {
            for (size_t i = 0; i < model->achievement_count && i < TITLE_ACH_ROWS_MAX; i++)
                title_achievement_row(ui, i, &model->achievement_rows[i], inner);
            nk_ui_register_button(ui, TITLE_ID_ACHIEVEMENTS_LIST, NK_UI_BUTTON_READS);
            /* The rows' words are their own, so the list says what it is (#5749). */
            nk_ui_access_set(ui, TITLE_ID_ACHIEVEMENTS_LIST, NK_UI_STR(SETTINGS_ACHIEVEMENTS));
            nk_ui_focus_ring(ui, TITLE_ID_ACHIEVEMENTS_LIST, NK_UI_RADIUS_CONTROL);
            nk_ui_end_container(ui);
        }
    }
    if (model->achievements_more[0]) {
        nk_ui_text_role(ui, TITLE_ID_ACHIEVEMENTS_MORE, model->achievements_more,
                        NK_UI_TYPE_FOOTNOTE, theme->muted);
    }
    nk_ui_end_container(ui);
}

#ifdef NK_PLAYER_UI_REGRESSION_TEST
static bool title_find_cmd(const NkUiDrawList *list, NkUiId id, int kind, int out[4]) {
    for (uint32_t i = 0; list != NULL && i < list->ncmd; i++) {
        if (list->cmd[i].element_id == id && (kind < 0 || list->cmd[i].kind == kind)) {
            memcpy(out, list->cmd[i].bounds, sizeof(int) * 4u);
            return true;
        }
    }
    return false;
}

/* Whether part `id` is drawn and partly hidden by a scissor (the page scrolled it half out). */
static bool title_part_hidden(const NkUiDrawList *list, NkUiId id, int kind) {
    for (uint32_t i = 0; list != NULL && i < list->ncmd; i++) {
        const NkUiDrawCmd *c = &list->cmd[i];
        if (c->element_id == id && c->kind == kind &&
            (c->clip[0] > c->bounds[0] || c->clip[1] > c->bounds[1] ||
             c->clip[2] < c->bounds[2] || c->clip[3] < c->bounds[3])) {
            return true;
        }
    }
    return false;
}

/* What row part `id` drew: 2 for a picture, 1 for anything else (the drawn glyph), 0 nothing. */
static int title_drawn_art(const NkUiDrawList *list, NkUiId id) {
    int art = 0;
    for (uint32_t i = 0; list != NULL && i < list->ncmd; i++) {
        if (list->cmd[i].element_id != id || list->cmd[i].kind == NK_UI_DRAW_SCISSOR_START ||
            list->cmd[i].kind == NK_UI_DRAW_SCISSOR_END) {
            continue;
        }
        if (list->cmd[i].custom_kind == NK_UI_CUSTOM_IMAGE) return 2;
        art = 1;
    }
    return art;
}

void player_ui_title_report_achievement_rows(const NkUiDrawList *list, size_t count,
                                             const PlayerUiAchievementRow *rows) {
    /* For each row the frame drew: whether it has its icon slot and what the slot shows (a
       badge picture or the drawn glyph), its state, the colour its title is drawn in, and
       whether any part runs past the card's inner edge or into the part beside or under it.
       Printed when the summary changes. */
    static char reported[8192];
    char now[sizeof(reported)];
    size_t used = 0u;
    int card[4];
    if (list == NULL || rows == NULL || !title_find_cmd(list, TITLE_ID_ACHIEVEMENTS,
                                                        NK_UI_DRAW_RECTANGLE, card)) {
        return;
    }
    now[0] = '\0';
    for (size_t i = 0; i < count && i < TITLE_ACH_ROWS_MAX; i++) {
        const NkUiId id = TITLE_ID_ACH_ROW + (NkUiId)(i * TITLE_ID_ACH_ROW_PARTS);
        int slot[4], title[4], words[4], pill[4], text[4];
        const bool has_slot = title_find_cmd(list, id + 1u, NK_UI_DRAW_RECTANGLE, slot);
        const bool has_title = title_find_cmd(list, id + 4u, NK_UI_DRAW_TEXT, title);
        const bool has_pill = title_find_cmd(list, id + 6u, NK_UI_DRAW_RECTANGLE, pill);
        const bool has_words = title_find_cmd(list, id + 5u, NK_UI_DRAW_TEXT, words);
        const bool has_text = title_find_cmd(list, id + 7u, NK_UI_DRAW_TEXT, text);
        int clipped = 0;
        /* Scrolled out of view, or part way: not reported. The page lists every row, so a
           row the page scrolls past is reported whole in another frame. */
        if (!has_slot || title_part_hidden(list, id + 1u, NK_UI_DRAW_RECTANGLE) ||
            title_part_hidden(list, id + 4u, NK_UI_DRAW_TEXT) ||
            title_part_hidden(list, id + 5u, NK_UI_DRAW_TEXT)) {
            continue;
        }
        if (!has_slot || !has_title || !has_pill || !has_text) clipped = 1;
        if (has_slot && has_title && (slot[2] > title[0] || slot[0] < card[0])) clipped = 1;
        if (has_title && has_pill && title[2] > pill[0]) clipped = 1;
        if (has_pill && (pill[2] > card[2] || text[2] > pill[2] || text[0] < pill[0])) clipped = 1;
        if (has_words && (words[2] > pill[0] || words[1] < title[3])) clipped = 1;
        const int art = title_drawn_art(list, id + 2u);
        /* The title's colour, and whether it was shortened (an ellipsis in any of its lines). */
        int ink = 0, cut = 0;
        uint32_t title_rgba = 0u;
        for (uint32_t k = 0; k < list->ncmd; k++) {
            const NkUiDrawCmd *c = &list->cmd[k];
            if (c->element_id != id + 4u || c->kind != NK_UI_DRAW_TEXT) continue;
            const NkUiTextRun *run = (const NkUiTextRun *)c->custom;
            if (!ink) title_rgba = c->rgba_pm;
            ink = 1;
            for (size_t b = 0; run != NULL && b + 3u <= run->length; b++) {
                if (memcmp(run->text + b, "\xE2\x80\xA6", 3u) == 0) cut = 1;
            }
        }
        used += (size_t)snprintf(now + used, sizeof(now) - used,
                                 "%zu:%s:slot=%d:icon=%s:ink=%08x:cut=%d:clipped=%d;", i,
                                 rows[i].unlocked ? "unlocked" : "locked", has_slot ? 1 : 0,
                                 art == 2 ? "badge" : art == 1 ? "drawn" : "none",
                                 ink ? (unsigned)title_rgba : 0u, cut, clipped);
        if (used >= sizeof(now)) break;
    }
    if (strcmp(now, reported) != 0) {
        snprintf(reported, sizeof(reported), "%s", now);
        printf("[PLAYER_UI_TEST] next_ui_title_achievement_rows %s\n", now);
    }
}

void player_ui_title_report_scroll(const NkUi *ui, const NkUiDrawList *list) {
    static char reported[96];
    char now[sizeof(reported)];
    int name[4];
    NkUiScrollState body = {0.0f, 0.0f, 0.0f};
    if (!nk_ui_scroll_state(ui, TITLE_ID_BODY, &body)) return;
    snprintf(now, sizeof(now), "offset=%d max=%d title=%d focus=%u", (int)body.offset,
             (int)body.max_offset,
             title_find_cmd(list, TITLE_ID_NAME, NK_UI_DRAW_TEXT, name) &&
                 !title_part_hidden(list, TITLE_ID_NAME, NK_UI_DRAW_TEXT),
             (unsigned)nk_ui_focused(ui));
    if (strcmp(now, reported) != 0) {
        snprintf(reported, sizeof(reported), "%s", now);
        printf("[PLAYER_UI_TEST] next_ui_title_scroll %s\n", now);
    }
}
#endif

/* Whether anything is known about the game: words, known issues or a tier (#4320). */
static bool title_compatibility_known(const PlayerUiTitle *title) {
    return (title->compatibility_expect != NULL && title->compatibility_expect[0] != '\0') ||
           (title->compatibility_known_issues != NULL &&
            title->compatibility_known_issues[0] != '\0') ||
           player_ui_tier_word(title->compatibility_tier) != NULL;
}

bool player_ui_title_offer_seen(const NkUi *ui, const NkUiDrawList *list, bool window_seen) {
    bool drawn = false;
    NkUiRect card;
    if (!window_seen || ui == NULL || list == NULL ||
        !nk_ui_scroll_settled(ui) || !nk_ui_element_rect(ui, TITLE_ID_OFFER_CARD, &card) ||
        nk_ui_floating_over(ui, card)) {
        return false;
    }
    for (uint32_t i = 0; i < list->ncmd; i++) {
        const NkUiDrawCmd *c = &list->cmd[i];
        if (c->element_id != TITLE_ID_OFFER_CARD || c->kind != NK_UI_DRAW_RECTANGLE) continue;
        if (c->bounds[2] <= c->bounds[0] || c->bounds[3] <= c->bounds[1] ||
            c->clip[0] > c->bounds[0] || c->clip[1] > c->bounds[1] ||
            c->clip[2] < c->bounds[2] || c->clip[3] < c->bounds[3]) {
            return false;
        }
        drawn = true;
    }
    return drawn;
}

/* What Up from the controls of a row that wraps goes to: `up` for the line being drawn, `last`
   the last control so far that can take focus. The first line's is the control above the row,
   and a wrapped line's is the end of the line before it. */
typedef struct {
    NkUiId up;
    NkUiId last;
    uint32_t line;
} TitleRowUp;

/* `up` for the control nk_ui_flow_item just made room for. */
static NkUiId title_row_up(TitleRowUp *row, const NkUiFlowRow *flow) {
    if (flow->rows != row->line) {
        row->up = row->last;
        row->line = flow->rows;
    }
    return row->up;
}

/* How wide the play mode's button can get, in any mode: what decides its row. */
static float title_mode_widest(NkUi *ui, const PlayerUiTitle *title, uint32_t flags) {
    const char *authentic = title->with_cheats ? NK_UI_STR(ADAPTER_TITLE_MODE_LIBRARY_CHEATS)
                                               : NK_UI_STR(ADAPTER_TITLE_MODE_LIBRARY_AUTHENTIC);
    return fmaxf(nk_ui_button_width(ui, authentic, flags),
                 nk_ui_button_width(ui, NK_UI_STR(ADAPTER_TITLE_MODE_LIBRARY_ENHANCED), flags));
}

/* The play mode's button always names the mode in effect. Where the longest of its labels does
   not fit beside the buttons before it, it starts a row of its own, whichever mode is on, so a
   press that changes the mode leaves it under the pointer. A label wider than a row leaves out
   that the mode is the library's default, then the words "Play mode". With cheats or mods on,
   Authentic goes by no width under that name (#6091): the shortest label is "Play mode" then. */
static bool title_mode_button(NkUi *ui, NkUiFlowRow *flow, const PlayerUiTitle *title,
                              uint32_t size, NkUiId up) {
    const char *label = safe_text(title->ace_label, NK_UI_STR(TITLE_PLAY_MODE));
    const bool altered = title->play_badge == NULL && (title->with_cheats || title->with_mods);
    const char *mode = altered ? NK_UI_STR(TITLE_PLAY_MODE)
                               : safe_text(title->play_badge, NK_UI_STR(ADAPTER_MODE_AUTHENTIC));
    char named[96];
    uint32_t flags = size | NK_UI_BUTTON_NOT_DEFAULT |
        (title->ace_in_effect ? NK_UI_BUTTON_PRIMARY : 0u) |
        (title->ace_enabled ? 0u : NK_UI_BUTTON_DISABLED);
    if (nk_ui_button_width(ui, label, flags) > flow->width) {
        (void)snprintf(named, sizeof(named), NK_UI_STR(FORM_NAME_VALUE_FORMAT),
                       NK_UI_STR(TITLE_PLAY_MODE), mode);
        label = !altered ? named : title->with_cheats ? NK_UI_STR(ADAPTER_TITLE_MODE_CHEATS) : mode;
        if (nk_ui_button_width(ui, label, flags) > flow->width) label = mode;
    }
    {
        const float drawn = nk_ui_button_width(ui, label, flags);
        const float widest = fmaxf(drawn, title_mode_widest(ui, title, flags));
        nk_ui_flow_item(ui, flow, widest);
        flow->used -= widest - drawn; /* the next button follows the label drawn */
    }
    return nk_ui_button_between(ui, PLAYER_UI_ID_TITLE_ACE, label, flags, up, 0u);
}

/* Page Up and Page Down (the pad's triggers) scroll the page a view less one line, as on the
   cards. The focused control stays focused. */
static void title_page_scroll(NkUi *ui) {
    const NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY, 0u);
    const float line = nk_ui_line_height(ui, &text);
    NkUiScrollState state;
    NkUiNavDir page;
    const bool known = nk_ui_scroll_state(ui, TITLE_ID_BODY, &state);
    while (nk_ui_take_event(ui, NK_UI_EV_PAGE, &page)) {
        if (!known) continue;
        state.offset += (page == NK_UI_DIR_RIGHT ? 1.0f : -1.0f) *
                        (state.viewport > 2.0f * line ? state.viewport - line : line);
        nk_ui_scroll_to(ui, TITLE_ID_BODY, state.offset);
    }
}

/* Add succeeded but its check could not start. Only the installed build can play. */
void player_ui_title_added_file(PlayerUiTitleModel *model, PlayerUiTitle *title, NkInboxCopy copy) {
    if (copy != NK_INBOX_UNAVAILABLE || title->package_state != PLAYER_UI_PACKAGE_READY ||
        title->primary_action != PLAYER_UI_PRIMARY_PLAY) return;
    title->primary_action_label = NK_UI_STR(TITLE_PLAY_INSTALLED);
    model->android_inbox_state = NK_UI_STR(TITLE_INBOX_UNKNOWN);
    model->android_inbox_reason = NK_UI_STR(TITLE_INBOX_UNKNOWN_READ);
}

/* While Play or Build is off, remember where focus went. A move from that
   fallback is the user's choice, including on the frame Play returns. */
/* While the page opens, the focus is still the library's and a waiting press is this page's. */
static void title_focus(NkUi *ui, NkUiId id) {
    const NkUiId from = nk_ui_focused(ui);
    if (from >= 0x2000u && from < 0x3000u) nk_ui_focus_on_page(ui, id);
    else nk_ui_focus(ui, id);
}

/* `checking`: the launcher checks the game's build, and the first button says so. It has the focus
   already, and a press on it counts once Play or Build is there: true on that frame. Moving the
   focus or leaving the page takes the press back. */
static bool title_primary_focus(NkUi *ui, const PlayerUiTitleModel *model, bool hidden, bool checking) {
    PlayerUiTitleFocus *focus = model->primary_focus;
    if (!focus) return false;
    const PlayerUiTitle *title = model->title;
    const bool enabled = title->primary_action_enabled && !hidden;
    const NkUiId id = nk_ui_focused(ui);
    bool pressed = false;
    if (checking || (enabled && (title->primary_action == PLAYER_UI_PRIMARY_PLAY ||
                                 title->primary_action == PLAYER_UI_PRIMARY_BUILD))) {
        if (focus->pending && (!focus->fallback || id == focus->fallback)) {
            title_focus(ui, PLAYER_UI_ID_TITLE_PRIMARY);
        }
        focus->pending = false;
        if (nk_ui_focus_moved(ui)) focus->pressed = false;   /* also when it came back */
        if (checking && nk_ui_take_activation(ui, PLAYER_UI_ID_TITLE_PRIMARY)) focus->pressed = true;
        focus->pressed = focus->pressed && nk_ui_focused(ui) == PLAYER_UI_ID_TITLE_PRIMARY;
        pressed = focus->pressed && !checking;
    } else if (id == PLAYER_UI_ID_TITLE_PRIMARY || id == PLAYER_UI_ID_TITLE_PLAY_ONLINE) {
        *focus = (PlayerUiTitleFocus){.pending = true};
    } else if (focus->pending && !focus->fallback && !enabled) {
        /* Ignore the library's focus while entering the page. */
        if (id >= 0x2000u && id < 0x3000u) focus->fallback = id;
    } else if (id != focus->fallback) {
        focus->pending = false;
    }
    if (!checking) focus->pressed = false;
    return pressed;
}

/* What a package that waits on this device, or a missing disc image, asks of the page. The first page and
   Details follow the same answers. */
typedef struct {
    bool pick_disc, waiting, replace, installed, offer_old, hide_primary, checking;
} TitleInbox;

static TitleInbox title_inbox(const PlayerUiTitleModel *model) {
    const PlayerUiTitle *title = model->title;
    TitleInbox in = {0};
    in.pick_disc = model->host == NK_HOST_ANDROID && title->primary_action == PLAYER_UI_PRIMARY_NONE &&
                   nk_android_disc_needs_picker(title->library_status_detail);
    in.waiting = model->android_inbox_checking || model->android_file_working;
    in.replace = !in.pick_disc && !in.waiting && model->android_inbox_replace;
    in.installed = title->package_state == PLAYER_UI_PACKAGE_READY &&
                   title->primary_action == PLAYER_UI_PRIMARY_PLAY;
    in.offer_old = in.installed && title->primary_action_enabled && model->android_inbox_plays;
    /* Import and play also uses PLAY, even before a package is installed. */
    in.hide_primary = in.replace || (in.waiting && title->primary_action == PLAYER_UI_PRIMARY_PLAY);
    in.checking = title->package_state == PLAYER_UI_PACKAGE_CHECKING && !in.waiting && !in.pick_disc &&
                  !title->primary_action_enabled;
    return in;
}

/* All surfaces for a game share the resolved title and the launcher's
   existing actions. Keep the checks and recovery tools on the details sheet. */
#define GAME_ID(n) TITLE_ID(0x500u + (n))

static PlayerUiAction game_page(const PlayerUiTitleModel *m, PlayerUiGamePage page) {
    PlayerUiAction go = action(PLAYER_UI_ACTION_GAME_PAGE, m->title_index, PLAYER_UI_PRIMARY_NONE);
    go.choice_index = page;
    return go;
}

static PlayerUiAction game_setting(const PlayerUiTitleModel *m, PlayerUiSettingsOp op) {
    return action(PLAYER_UI_ACTION_SETTINGS, m->title_index, (PlayerUiPrimaryAction)op);
}

static const char *game_region(const char *id) {
    if (!id || strlen(id) != 9 || strspn(id+4, "0123456789") != 5) return NULL;
    if (strncmp(id, "UC", 2) && strncmp(id, "UL", 2) && strncmp(id, "NP", 2)) return NULL;
    switch (id[2]) {
        case 'U': return NK_UI_STR(GAME_AMERICA);
        case 'E': return NK_UI_STR(GAME_EUROPE);
        case 'J': return NK_UI_STR(GAME_JAPAN);
        case 'K': return NK_UI_STR(GAME_KOREA);
        case 'A': return NK_UI_STR(GAME_ASIA);
        default: return NULL;
    }
}

static void game_facts(const PlayerUiTitleModel *m, char *facts, size_t cap) {
    const char *id = m->title->disc_id;
    const char *region = game_region(id);
    char version[64];
    const char *copy = id;
    if (m->disc_number) {
        snprintf(version, sizeof(version), NK_UI_STR(GAME_DISC), m->disc_number == 1 ? "1" : "2");
        copy = version;
    } else if (m->disc_version && *m->disc_version) {
        snprintf(version, sizeof(version), NK_UI_STR(GAME_DISC), m->disc_version);
        copy = version;
    }
    snprintf(facts, cap, "%s%s%s", region ? region : "", region && copy ? " \xC2\xB7 " : "",
             copy ? copy : "");
    if (m->played_ms) {
        char played[80];
        unsigned long long minutes = m->played_ms / 60000;
        if (minutes >= 60)
            snprintf(played, sizeof(played), NK_UI_STR(GAME_PLAYED), minutes / 60, minutes % 60);
        else
            snprintf(played, sizeof(played), NK_UI_STR(GAME_MINUTES), minutes);
        size_t used = strlen(facts);
        snprintf(facts + used, cap - used, "%s%s", used ? " \xC2\xB7 " : "", played);
    }
}

static void game_text(NkUi *ui, NkUiId id, const char *s, float room, int size, uint32_t color) {
    if (!s || !*s) return;
    NkUiTextStyle text = scr_type(NK_UI_FONT_BODY, size, color);
    nk_ui_text(ui, id, nk_ui_text_break(ui, s, &text, room), &text);
}

static void game_picture(NkUi *ui, NkUiId id, const NkUiImage *image, float w, float h) {
    if (image)
        nk_ui_image_art(ui, id, sizing_fixed(w), sizing_fixed(h), &(NkUiImageArt){NULL,image,1});
}

static void game_players(NkUi *ui, const PlayerUiTitleModel *model) {
    if (!model->online_players) return;
    char line[NK_MAX_TITLE_LEN + 64u];
    snprintf(line, sizeof(line), NK_UI_STR(TITLE_PLAYERS_FORMAT), model->online_players,
             safe_text(model->title->title, NK_UI_STR(TITLE_UNTITLED_GAME)));
    nk_ui_text_role(ui, TITLE_ID_PLAYERS, line, NK_UI_TYPE_BODY_S, nk_ui_theme(ui)->paper);
}

static const char *game_status(NkUi *ui, const PlayerUiTitleModel *m, char *buffer, size_t cap) {
    const PlayerUiTitle *game = m->title;
    if (m->startup_stop) return NK_UI_STR(TITLE_STARTUP_STOP);
    if (m->stalled_game_notice_visible)
        return m->stalled_game_dark_picture ? NK_UI_STR(TITLE_BLACK_SCREEN_STOP_DETAIL)
                                           : NK_UI_STR(TITLE_NO_NEW_FRAMES_STOP_DETAIL);
    if (m->vulkan_missing) return NK_UI_STR(ERROR_NO_VULKAN);
    if (m->android_file_working) return m->android_file_working;
    const TitleInbox in = title_inbox(m);
    if (in.waiting && in.installed) return NK_UI_STR(TITLE_PACKAGE_CHECKING);
    if (in.pick_disc) return game->library_status_detail;
    if (in.replace) return m->android_inbox_state;
    if (m->android_inbox_reason && *m->android_inbox_reason) return m->android_inbox_reason;
    if (game->saves_move_active) return NK_UI_STR(TITLE_SAVES_MOVE_HEADING);
    if (game->build_preflight_message && *game->build_preflight_message)
        return game->build_preflight_message;
    if (m->inbox_folder || game->queue_add_offered || game->queue_remove_offered ||
        game->rebuild_offered || (game->package_state == PLAYER_UI_PACKAGE_READY &&
        game->library_status_detail && *game->library_status_detail))
        return safe_text(game->library_status_detail, package_state_text(m));
    if (m->render_notice_text && *m->render_notice_text) return m->render_notice_text;
    if (game->setting_up && game->setup_percent >= 0) {
        snprintf(buffer, cap, NK_UI_STR(LIBRARY_SETTING_UP), game->setup_percent);
        return buffer;
    }
    if (game->primary_action == PLAYER_UI_PRIMARY_BUILD && game->primary_action_enabled) {
        if (m->recorded_no_start) return NK_UI_STR(TITLE_WONT_BOOT_BUILD);
        return NK_UI_STR(GAME_SETUP);
    }
    if (game->package_notice && *game->package_notice) return game->package_notice;
    if (m->device_result && game->package_state == PLAYER_UI_PACKAGE_READY) return NULL;
    if (game->primary_action == PLAYER_UI_PRIMARY_PLAY && game->last_played &&
        game->package_state == PLAYER_UI_PACKAGE_READY &&
        scr_last_played(ui, game->last_played, buffer, cap)) {
        return buffer;
    }
    if (game->package_state == PLAYER_UI_PACKAGE_READY) return package_state_text(m);
    return safe_text(game->library_status, game->library_status_detail);
}


/* Over a picture a long title takes two lines of about the same length, or breaks after its
   colon, before it gets smaller. */
static void game_title(NkUi *ui, const char *name, const NkUiPageSize *p, float width) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiTextStyle text = scr_type(NK_UI_FONT_DISPLAY_BOLD, p->game_name, theme->paper);
    if (nk_ui_text_width(ui, name, &text) > width - 1 && !p->short_page) {
        const char *colon = strstr(name, ": ");
        char two[256];
        bool split = colon && snprintf(two, sizeof(two), "%.*s\n%s", (int)(colon + 1 - name), name,
                                       colon + 2) < (int)sizeof(two);
        for (int size = p->game_name; size >= 28; size -= 2) {
            text = scr_type(NK_UI_FONT_DISPLAY_BOLD, size, theme->paper);
            if (split && nk_ui_text_wrap(ui, two, &text, width - 1, NULL) == 2) {
                scr_name(ui, GAME_ID(11), two, width, size, size, theme->paper, false);
                return;
            }
            if (nk_ui_text_wrap(ui, name, &text, width - 1, NULL) == 2) {
                float even = width;
                while (even > width / 2 && nk_ui_text_wrap(ui, name, &text, even - 9, NULL) == 2)
                    even -= 8;
                (void)nk_ui_text_wrap(ui, name, &text, even, &name);
                scr_name(ui, GAME_ID(11), name, width, size, size, theme->paper, false);
                return;
            }
        }
    }
    scr_name(ui, GAME_ID(11), name, width, p->game_name, 24, theme->paper, false);
}

static void game_result(NkUi *ui, const PlayerUiTitleModel *m, const char *none, float room,
                        const NkUiPageSize *p) {
    uint32_t color = nk_ui_theme(ui)->muted;
    game_text(ui, GAME_ID(18), m->device_result ? m->device_result : none, room, p->caption, color);
    game_text(ui, GAME_ID(19), m->earlier_run, room, p->caption, color);
}

static PlayerUiAction game_intro(NkUi *ui, const PlayerUiTitleModel *m,
                                  const NkUiPageSize *p, float room, float name_room) {
    const PlayerUiTitle *game = m->title;
    const NkUiTheme *theme = nk_ui_theme(ui);
    PlayerUiAction result = {0};
    bool mobile = p->portrait;
    bool play = game->primary_action == PLAYER_UI_PRIMARY_PLAY &&
                game->package_state != PLAYER_UI_PACKAGE_MISSING;
    bool build = game->primary_action == PLAYER_UI_PRIMARY_BUILD ||
                 (!game->primary_action_enabled && game->primary_action_label &&
                  strcmp(game->primary_action_label, NK_UI_STR(ADAPTER_TITLE_ACTION_BUILD_PACKAGE)) == 0);
    bool stall = m->stalled_game_notice_visible;
    /* #6276: with a different build waiting, neither button reuses Play's id, so a pending press
       cannot launch the old build. */
    const TitleInbox in = title_inbox(m);
    const bool pressed = title_primary_focus(ui, m, in.hide_primary, in.checking);
    const bool replace = in.replace && !stall;
    bool pick = m->android_file_offered && !game->primary_action_enabled && !m->android_file_working &&
                !in.pick_disc && !in.checking;
    const char *verb = replace ? NK_UI_STR(TITLE_INBOX_REPLACE_BUTTON) : stall ? (m->startup_stop ? NK_UI_STR(OVERLAY_MENU_QUIT) : NK_UI_STR(TITLE_STOP_GAME)) :
                       pick ? NK_UI_STR(TITLE_CHOOSE_ANDROID_FILE) : in.pick_disc || in.checking
                           ? safe_text(game->primary_action_label, NK_UI_STR(TITLE_UNAVAILABLE)) :
                       play ? NK_UI_STR(WIZARD_PLAY) : build ? NK_UI_STR(LIBRARY_SET_UP) :
                       safe_text(game->primary_action_label, NK_UI_STR(TITLE_UNAVAILABLE));
    NkUiLayout intro = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(room), sizing_fit(), p->short_page ? 8 : 12);
    if (!nk_ui_begin_container(ui, GAME_ID(10), &intro, NULL)) return result;
    char facts[160], status[128];
    game_facts(m, facts, sizeof(facts));
    const char *name = safe_text(game->title, NK_UI_STR(LIBRARY_UNTITLED_GAME));
    if (name_room < room) game_title(ui, name, p, name_room);
    else scr_name(ui, GAME_ID(11), name, room, p->game_name, mobile ? 18 : 24, theme->paper, false);
    game_text(ui, GAME_ID(12), facts, room, p->caption+1, theme->muted);
    if (m->builder && *m->builder) {
        char line[128];
        snprintf(line, sizeof(line), NK_UI_STR(GAME_BUILT), m->builder);
        game_text(ui, GAME_ID(70), line, room, p->caption, theme->muted);
    }
    game_text(ui, GAME_ID(13), m->copy_label, room, p->caption, theme->muted);
    if (game->older_save_detail && *game->older_save_detail)
        game_text(ui, TITLE_ID_STATUS_PILL, game->library_status, room, p->caption, theme->muted);
    game_text(ui, GAME_ID(14), game_status(ui, m, status, sizeof(status)), room, p->body, theme->paper);

    /* Play stays whole on a low screen: the test result follows the buttons there, and nothing is
       said when there is none. */
    bool low = m->logical_height / nk_ui_text_scale(ui) <= 600;
    if (!low) game_result(ui, m, stall ? NULL : NK_UI_STR(TITLE_NO_TEST), room, p);
    if (game->setting_up && game->setup_percent >= 0)
        nk_ui_progress_bar(ui, GAME_ID(16), room, game->setup_percent / 100.f, 0);
    if (m->startup_stop) {
        nk_ui_eyebrow(ui, TITLE_ID_STALL_EYEBROW, NK_UI_STR(ERROR_DETAILS));
        game_text(ui, GAME_ID(17), m->startup_stop, room, p->caption, theme->muted);
    }
    if (game->older_save_detail && *game->older_save_detail) {
        nk_ui_eyebrow(ui, TITLE_ID_OLDER_SAVE, NK_UI_STR(ADAPTER_LIBRARY_OLDER_SAVE));
        game_text(ui, TITLE_ID_OLDER_SAVE_DETAIL, game->older_save_detail, room, p->body, theme->paper);
    }
    if (m->inbox_folder_shown && m->inbox_folder && *m->inbox_folder) {
        NkUiTextStyle path = nk_ui_type(NK_UI_TYPE_DATA, theme->muted);
        path.wrap = true;
        nk_ui_text(ui, TITLE_ID_INBOX_FOLDER, nk_ui_text_break_path(ui, m->inbox_folder, &path, room), &path);
    }
    game_players(ui, m);
    if (scr_import_line(ui, m->import_line, room))
        result = action(PLAYER_UI_ACTION_CANCEL_IMPORT, m->title_index, PLAYER_UI_PRIMARY_NONE);

    NkUiTextStyle label = scr_type(NK_UI_FONT_BODY_SEMIBOLD, p->body, theme->paper);
    float option = p->options_width;
    float primary = fmaxf(p->game_play_width, nk_ui_text_width(ui, verb, &label) + 54);
    if (!mobile && primary + option + 12 > room) {
        option = ceilf(nk_ui_text_width(ui, NK_UI_STR(GAME_OPTIONS), &label)) + 54;
        primary = fmaxf(ceilf(nk_ui_text_width(ui, verb, &label)) + 54, room - option - 12);
    }
    bool stack = primary + option + 12 > room;
    if (stack) primary = option = room;
    else if (mobile) primary = room - option - 12;
    NkUiLayout buttons = layout_make(stack ? NK_UI_LAYOUT_COLUMN : NK_UI_LAYOUT_ROW,
                                      sizing_fixed(room), sizing_fit(), 12);
    buttons.padding_top = mobile || p->short_page ? 5 : 14;
    if (nk_ui_begin_container(ui, GAME_ID(15), &buttons, NULL)) {
        bool enabled = pick ? !m->android_file_busy : game->primary_action_enabled;
        /* The pad's north button and P perform the normal action only.
           Stop and the file picker require their own explicit press. */
        bool shortcut = nk_ui_take_event(ui, NK_UI_EV_DETAILS, NULL);
        if (replace) {
            if (scr_command(ui, PLAYER_UI_ID_TITLE_INBOX_REPLACE, p, SCR_DEVICE, verb, primary,
                            NK_UI_BUTTON_PRIMARY | NK_UI_BUTTON_FINAL, false))
                result = action(PLAYER_UI_ACTION_REPLACE_ANDROID_PACKAGE, m->title_index, PLAYER_UI_PRIMARY_NONE);
            if (nk_ui_appeared(ui, PLAYER_UI_ID_TITLE_INBOX_REPLACE))
                title_focus(ui, PLAYER_UI_ID_TITLE_INBOX_REPLACE);
        } else if (in.hide_primary && !stall && !pick) {
            /* Play returns once this visit's check is done. */
        } else if (stall) {
            if (scr_command(ui, PLAYER_UI_ID_TITLE_STALL_STOP_GAME, p, SCR_NONE, verb, primary,
                            NK_UI_BUTTON_DANGER | NK_UI_BUTTON_FINAL | NK_UI_BUTTON_NOT_DEFAULT, false))
                result = action(PLAYER_UI_ACTION_STALL_STOP_GAME, m->title_index, PLAYER_UI_PRIMARY_NONE);
        } else if (scr_command(ui, pick ? PLAYER_UI_ID_TITLE_ANDROID_FILE : PLAYER_UI_ID_TITLE_PRIMARY,
                        p, pick ? SCR_DEVICE :
                        play ? SCR_PLAY : build ? SCR_BOX : SCR_NONE, verb, primary,
                        !enabled ? (in.checking ? NK_UI_BUTTON_BUSY : NK_UI_BUTTON_DISABLED) : pick || game->primary_action == PLAYER_UI_PRIMARY_STOP_GAME
                            ? NK_UI_BUTTON_NOT_DEFAULT : NK_UI_BUTTON_PRIMARY, false) ||
                   (shortcut && enabled && !pick && (play || build)) || (pressed && !pick))
            result = action(pick ? PLAYER_UI_ACTION_CHOOSE_ANDROID_FILE :
                            in.pick_disc ? PLAYER_UI_ACTION_ADD_DISC : PLAYER_UI_ACTION_PRIMARY,
                            m->title_index, game->primary_action);
        if (scr_command(ui, PLAYER_UI_ID_GAME_OPTIONS, p, SCR_MORE, NK_UI_STR(GAME_OPTIONS),
                        option, pick ? NK_UI_BUTTON_NOT_DEFAULT : 0, false) || nk_ui_take_event(ui, NK_UI_EV_OPTIONS, NULL))
            result = game_page(m, PLAYER_UI_GAME_OPTIONS);
        nk_ui_end_container(ui);
    }
    if (low) game_result(ui, m, NULL, room, p);
    if (replace && in.offer_old) {
        if (scr_command(ui, PLAYER_UI_ID_TITLE_PLAY_INSTALLED, p, SCR_PLAY, NK_UI_STR(TITLE_PLAY_INSTALLED),
                        0, NK_UI_BUTTON_NOT_DEFAULT, true))
            result = action(PLAYER_UI_ACTION_PRIMARY, m->title_index, PLAYER_UI_PRIMARY_PLAY);
    }
    if (!in.pick_disc && !in.waiting && m->android_inbox_state) {
        const char *notes[] = {
            replace ? (in.offer_old ? NK_UI_STR(TITLE_PLAY_INSTALLED_NOTE) : NULL) : m->android_inbox_state,
            replace ? m->android_inbox_replace : m->android_inbox_plays,
            replace ? m->android_inbox_reason : NULL,
        };
        for (size_t i = 0; i < sizeof(notes) / sizeof(notes[0]); ++i)
            game_text(ui, GAME_ID(71 + i), notes[i], room, p->caption, theme->muted);
    }
    if (m->disc_number) {
        char label[64];
        snprintf(label, sizeof(label), NK_UI_STR(GAME_DISC), m->disc_number == 1 ? "2" : "1");
        if (scr_command(ui, PLAYER_UI_ID_GAME_DISC, p, SCR_NEXT, label, 0, NK_UI_BUTTON_NOT_DEFAULT, true))
            result = action(PLAYER_UI_ACTION_OPEN_TITLE, m->other_disc, PLAYER_UI_PRIMARY_NONE);
    }
    if (m->earlier_run &&
        scr_command(ui, PLAYER_UI_ID_TITLE_REPORT, p, SCR_NEXT, NK_UI_STR(TITLE_REPORT_PROBLEM),
                    0, NK_UI_BUTTON_NOT_DEFAULT, true))
        result = game_setting(m, PLAYER_UI_SETTINGS_OPEN_PROBLEM_REPORT);
    /* An installed copy still needs a way to receive a newer export. */
    if (!pick && !in.pick_disc && m->android_file_offered && !m->android_file_working &&
        scr_command(ui, PLAYER_UI_ID_TITLE_ANDROID_FILE, p, SCR_DEVICE, NK_UI_STR(TITLE_CHOOSE_ANDROID_FILE),
                    0, m->android_file_busy ? NK_UI_BUTTON_DISABLED : NK_UI_BUTTON_NOT_DEFAULT, true))
        result = action(PLAYER_UI_ACTION_CHOOSE_ANDROID_FILE, m->title_index, PLAYER_UI_PRIMARY_NONE);
    bool queue = game->queue_add_offered || m->play_offer;
    if (stall && !m->startup_stop) {
        if (scr_command(ui, PLAYER_UI_ID_TITLE_STALL_KEEP_WAITING, p, SCR_NONE,
                        NK_UI_STR(TITLE_KEEP_WAITING), 0, 0, true))
            result = action(PLAYER_UI_ACTION_STALL_KEEP_WAITING, m->title_index, PLAYER_UI_PRIMARY_NONE);
    } else if (game->saves_move_active || (game->build_preflight_message && *game->build_preflight_message)
               || (game->older_save_detail && *game->older_save_detail) || m->offer_ace ||
               (m->render_notice_text && *m->render_notice_text)) {
        const char *more = m->offer_ace ? NK_UI_STR(TITLE_TRY_ACE) : NK_UI_STR(GAME_MORE);
        if (scr_command(ui, PLAYER_UI_ID_GAME_DETAILS, p, SCR_NEXT, more, 0, 0, true))
            result = game_page(m, PLAYER_UI_GAME_DETAILS);
    } else if (queue || game->queue_remove_offered) {
        const char *label = queue ? NK_UI_STR(TITLE_QUEUE_ADD) : NK_UI_STR(TITLE_QUEUE_REMOVE);
        if (scr_command(ui, PLAYER_UI_ID_TITLE_QUEUE, p, SCR_LIST, label, 0, 0, true))
            result = action(PLAYER_UI_ACTION_QUEUE, m->title_index,
                            (PlayerUiPrimaryAction)(queue ? PLAYER_UI_QUEUE_ADD : PLAYER_UI_QUEUE_REMOVE));
    } else if (game->ace_shown && !game->setting_up && game->primary_action != PLAYER_UI_PRIMARY_STOP_GAME) {
        const char *mode = game->play_badge ? game->play_badge :
                           game->with_cheats || game->with_mods ? NULL : NK_UI_STR(GAME_AUTHENTIC);
        char line[96];
        snprintf(line, sizeof(line), NK_UI_STR(GAME_MODE), mode ? mode : "");
        const char *choice = mode ? line : safe_text(game->ace_label, NK_UI_STR(TITLE_PLAY_MODE));
        if (scr_command(ui, PLAYER_UI_ID_TITLE_ACE, p, SCR_FILTER, choice, 0,
                        game->ace_enabled ? NK_UI_BUTTON_NOT_DEFAULT : NK_UI_BUTTON_DISABLED, true))
            result = action(PLAYER_UI_ACTION_CYCLE_PLAY_MODE, m->title_index, PLAYER_UI_PRIMARY_NONE);
    }
    nk_ui_end_container(ui);
    return result;
}

typedef struct {
    NkUiId id;
    const char *label, *value;
    const NkUiImage *image;
    PlayerUiAction go;
} GameLink;

static float game_links_height(const NkUiPageSize *p, bool bare) {
    return bare ? fmaxf(74, .8f * p->shortcuts) : p->shortcuts;
}

/* bare: straight on the page, without a ground, a rule or an arrow of their own. */
static PlayerUiAction game_links(NkUi *ui, const PlayerUiTitleModel *m, const NkUiPageSize *p,
                                  float width, bool bare) {
    const PlayerUiTitle *game = m->title;
    const NkUiTheme *theme = nk_ui_theme(ui);
    GameLink links[3];
    int count = 0;
    char progress[80];
    if (game->save_folder_enabled && !game->is_demo)
        links[count++] = (GameLink){PLAYER_UI_ID_TITLE_SAVES, NK_UI_STR(TITLE_SAVES),
            NK_UI_STR(GAME_FILES), NULL, action(PLAYER_UI_ACTION_OPEN_SAVES, m->title_index, PLAYER_UI_PRIMARY_NONE)};
    if (m->achievement_total && m->achievements_status) {
        snprintf(progress, sizeof(progress), NK_UI_STR(GAME_PROGRESS),
                 m->achievements_unlocked, m->achievement_total);
        links[count++] = (GameLink){PLAYER_UI_ID_GAME_ACHIEVEMENTS, NK_UI_STR(SETTINGS_ACHIEVEMENTS),
            progress, NULL, game_page(m, PLAYER_UI_GAME_ACHIEVEMENTS)};
    }
    if (count < 2) {
        const char *input = nk_ui_touch_input(ui) ? NK_UI_STR(GAME_TOUCH) :
                            nk_ui_prompt_style(ui) == NK_UI_PROMPT_KEYCAPS ? NK_UI_STR(GAME_INPUT) :
                            NK_UI_STR(CONTROLLER_CONTROLLER);
        links[count++] = (GameLink){PLAYER_UI_ID_GAME_CONTROLS, NK_UI_STR(SETTINGS_CONTROLS), input,
            NULL, game_setting(m, PLAYER_UI_SETTINGS_OPEN_CONTROLLER)};
    }
    if (game->picture || game->icon || game->cover)
        links[count++] = (GameLink){PLAYER_UI_ID_GAME_PICTURES, NK_UI_STR(GAME_VIEW_GALLERY),
            NULL, game->icon ? game->icon : game->picture,
            game_page(m, PLAYER_UI_GAME_PICTURES)};
    else
        links[count++] = (GameLink){PLAYER_UI_ID_GAME_COPY, NK_UI_STR(GAME_ABOUT),
            game->disc_id, NULL, game_page(m, PLAYER_UI_GAME_COPY)};

    PlayerUiAction result = {0};
    bool column = p->portrait;
    NkUiLayout strip = layout_make(column ? NK_UI_LAYOUT_COLUMN : NK_UI_LAYOUT_ROW, sizing_grow(),
                                 column ? sizing_fit() : sizing_fixed(game_links_height(p, bare)), 0);
    strip.padding_left = strip.padding_right = p->inset;
    if (bare) strip.padding_bottom = p->gap;
    else if (!column) strip.padding_top = strip.padding_bottom = p->shortcuts * .12f;
    NkUiStyle bg = {.fill_rgba = bare ? 0 : theme->surface};
    if (!bare) scr_rule(ui, GAME_ID(20), false, theme->line);
    if (!nk_ui_begin_container(ui, GAME_ID(21), &strip, &bg)) return result;
    float room = ((bare ? .66f * width - p->inset : width - 2*p->inset) -
                  (column || bare ? 0 : count-1)) / (column ? 1 : count);
    for (int i = 0; i < count; ++i) {
        const GameLink *link = &links[i];
        if (i && !bare) scr_rule(ui, GAME_ID(22+i), !column, theme->line);
        NkUiLayout cell = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(floorf(room)),
                                       column ? sizing_fit() : sizing_grow(), p->gap);
        cell.align_y = NK_UI_ALIGN_CENTER;
        if (column) {
            cell.height.min = 84;
            cell.padding_top = cell.padding_bottom = 12;
        } else if (i) cell.padding_left = p->gap;
        NkUiId id = link->id;
        nk_ui_register_button(ui, id, id == PLAYER_UI_ID_TITLE_SAVES ? 0 : NK_UI_BUTTON_NOT_DEFAULT);
        NkUiStyle style = {.fill_rgba = nk_ui_hovered(ui,id) ? theme->surface_high : 0};
        if (!nk_ui_begin_container(ui, id, &cell, &style)) continue;
        if (nk_ui_button_focused(ui, id)) nk_ui_focus_ring(ui, id, NK_UI_PAGE_RADIUS);
        bool thumb = room / nk_ui_text_scale(ui) > (bare ? 200 : 295);
        float text_room = room - cell.padding_left - (bare ? 0 : 20 + p->gap);
        if (thumb) {
            float picture = bare ? 64 : 80;
            if (link->image) {
                game_picture(ui, nk_ui_child_id(id, 1), link->image, picture, picture / NK_UI_TILE_ASPECT);
                text_room -= picture + p->gap;
            } else {
                ScrSymbol glyph = id == PLAYER_UI_ID_TITLE_SAVES ? SCR_SAVE :
                                  id == PLAYER_UI_ID_GAME_CONTROLS ? SCR_PAD :
                                  id == PLAYER_UI_ID_GAME_ACHIEVEMENTS ? SCR_CUP : SCR_INFO;
                scr_symbol(ui, nk_ui_child_id(id, 1), glyph, 30, theme->accent_dark);
                text_room -= 30 + p->gap;
            }
        }
        NkUiLayout words = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(text_room), sizing_fit(), 4);
        if (nk_ui_begin_container(ui, nk_ui_child_id(id, 2), &words, NULL)) {
            NkUiTextStyle label = scr_type(NK_UI_FONT_BODY, p->caption+1, theme->muted);
            NkUiTextStyle value = scr_type(NK_UI_FONT_BODY_SEMIBOLD, p->body+2, theme->paper);
            bool compact = !link->value || ((id == PLAYER_UI_ID_TITLE_SAVES || id == PLAYER_UI_ID_GAME_CONTROLS) &&
                           nk_ui_text_width(ui, link->value, &value) > text_room);
            if (compact) {
                scr_name(ui, nk_ui_child_id(id, 3), link->label, text_room, p->body+2, p->caption,
                         theme->paper, false);
            } else {
                nk_ui_text(ui, nk_ui_child_id(id, 3), nk_ui_text_clamp(ui, link->label, &label, text_room, 1), &label);
                nk_ui_text(ui, nk_ui_child_id(id, 4), nk_ui_text_clamp(ui, link->value, &value, text_room, 1), &value);
            }
            if (id == PLAYER_UI_ID_GAME_ACHIEVEMENTS)
                nk_ui_progress_bar(ui, nk_ui_child_id(id,6), fminf(text_room, 154),
                                   (float)m->achievements_unlocked / m->achievement_total, 0);
            nk_ui_end_container(ui);
        }
        if (!bare) scr_symbol(ui, nk_ui_child_id(id,5), SCR_NEXT, 20, theme->muted);
        nk_ui_access_set(ui,id,link->label);
        if (link->value) nk_ui_access_add(ui,id,link->value);
        if (nk_ui_take_activation(ui,id)) result = link->go;
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
    return result;
}

/* What the pad's buttons do here, in the bar the library and Settings have. A phone and a keyboard
   have none, as there. */
static bool game_prompts_shown(NkUi *ui, const NkUiPageSize *p) {
    return !p->portrait && !nk_ui_touch_input(ui) && nk_ui_prompt_style(ui) != NK_UI_PROMPT_KEYCAPS;
}

static void game_prompts(NkUi *ui, const NkUiPageSize *p, bool home) {
    static const NkUiPromptItem items[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(LIBRARY_MOVE)},
        {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(LIBRARY_SELECT)},
        {NK_UI_PROMPT_ACT_OPTIONS, NK_UI_STR(GAME_OPTIONS)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(TITLE_BACK)}
    };
    static const NkUiPromptItem sheet[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(LIBRARY_MOVE)},
        {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(LIBRARY_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(TITLE_BACK)}
    };
    if (!game_prompts_shown(ui, p)) return;
    if (home) nk_ui_prompt_bar(ui, TITLE_ID_PROMPTS, "", items, sizeof(items) / sizeof(items[0]));
    else nk_ui_prompt_bar(ui, TITLE_ID_PROMPTS, "", sheet, sizeof(sheet) / sizeof(sheet[0]));
}

static PlayerUiAction game_home(NkUi *ui, const PlayerUiTitleModel *m, const NkUiPageSize *p) {
    const PlayerUiTitle *game = m->title;
    float w = m->logical_width;
    float h = m->logical_height - (game_prompts_shown(ui, p) ? NK_UI_PROMPT_BAR_HEIGHT : 0);
    const NkUiImage *image = m->moving_icon ? m->moving_icon : game->icon;
    const NkUiImage *scene = nk_ui_high_contrast(ui) ? NULL : game->picture;
    NkUiTheme saved = *nk_ui_theme(ui);
    NkUiTheme theme = scene ? nk_ui_game_theme(scene) : saved;
    nk_ui_set_theme(ui, &theme);
    bool phone = p->portrait;
    float room = w - 2*p->inset;
    bool zoom = nk_ui_text_scale(ui) > 1.5f;
    bool tight = h <= 600;
    /* Give the warning and both choices the full width on a short screen. */
    bool warning = !phone && tight && p->large && m->stalled_game_notice_visible;
    if (warning) scene = NULL;
    /* The text and the buttons stand at the bottom left, so Play keeps its place from game to game. */
    bool low = !phone && !warning;
    float left = phone || warning ? room : w * (zoom ? .62f : .52f);
    NkUiScrollState at = {0};
    (void)nk_ui_scroll_state(ui, GAME_ID(3), &at);
    /* Large type, and a text that scrolls, keep the links on a ground of their own. */
    bool bare = low && !p->large && at.max_offset < 1 && !nk_ui_high_contrast(ui);
    float foot = phone ? 0 : game_links_height(p, bare);
    float lead = p->portrait ? roundf(w * 470 / 412) : 0;   /* the phone's picture */
    nk_ui_page_background(ui, GAME_ID(1), (NkUiRect){0,0,w,m->logical_height}, theme.surface, NULL, false);
    if (phone) {
        /* It moves with the page, under the bar. */
        nk_ui_page_scene(ui, GAME_ID(4), (NkUiRect){0, p->bar, w, h - p->bar},
                         (NkUiRect){0, p->bar - at.offset, w, lead}, theme.surface, scene,
                         NK_UI_SCENE_BELOW);
    } else {
        /* The corner's shade carries a few lines. A longer text gets the whole side. */
        NkUiRect words, page = {0, 0, w, bare ? h : h - foot};
        bool tall = zoom || (nk_ui_element_rect(ui, GAME_ID(10), &words) && words.y < .4f * h);
        nk_ui_page_scene(ui, GAME_ID(4), page, page, theme.surface, scene,
                         tall ? NK_UI_SCENE_TALL : NK_UI_SCENE_CORNER);
    }
    PlayerUiAction result = {0};
    NkUiLayout page = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_grow(), 0);
    if (nk_ui_begin_container(ui, GAME_ID(2), &page, NULL)) {
        result.kind = scr_mast(ui, TITLE_ID_TOP, p, w, PLAYER_UI_ROUTE_TITLE, false,
                               theme.ink == 0xffffffff, m->performance ? -1 : m->music);
        if (result.kind == PLAYER_UI_ACTION_SETTINGS)
            result = game_setting(m, PLAYER_UI_SETTINGS_TOGGLE_GAME_MUSIC);
        if (result.kind == PLAYER_UI_ACTION_LIBRARY_MENU)
            result = game_page(m, PLAYER_UI_GAME_MENU);
        if (result.kind == PLAYER_UI_ACTION_OPEN_LIBRARY) result.kind = PLAYER_UI_ACTION_BACK;
        NkUiLayout body = layout_make(phone ? NK_UI_LAYOUT_COLUMN : NK_UI_LAYOUT_ROW,
                                      sizing_grow(), sizing_grow(), phone ? 18 : 0);
        if (!phone) {
            body.padding_left = body.padding_right = p->inset;
            if (warning) body.padding_top = NK_UI_SPACE_2;
            body.align_y = NK_UI_ALIGN_START;
        }
        body.scroll = body.scroll_bar = true;
        if (nk_ui_begin_container(ui, GAME_ID(3), &body, NULL)) {
            bool message = m->stalled_game_notice_visible || m->startup_stop ||
                           (m->earlier_run && p->large) ||
                           (game->older_save_detail && *game->older_save_detail);
            float icon = image && !message && !tight && !zoom ? 144 : 0;
            if (phone && scene)
                nk_ui_spacer(ui, GAME_ID(9), sizing_fixed(1),
                             sizing_fixed(lead - 168 - body.gap - (icon ? icon / NK_UI_TILE_ASPECT + 12 : 0)));
            NkUiLayout column = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(phone ? w : left),
                                            low ? sizing_grow() : sizing_fit(), 12);
            if (phone) column.padding_left = column.padding_right = p->inset;
            column.padding_bottom = phone ? 0 : p->gap;
            if (nk_ui_begin_container(ui, GAME_ID(5), &column, NULL)) {
                if (low) nk_ui_spacer(ui, GAME_ID(9), sizing_fixed(1), sizing_grow());
                if (icon && (phone || scene))
                    game_picture(ui, GAME_ID(6), image, icon, icon / NK_UI_TILE_ASPECT);
                PlayerUiAction intro = game_intro(ui, m, p, left, scene && !phone && !zoom ? .42f * w : left);
                if (intro.kind) result = intro;
                nk_ui_end_container(ui);
            }
            if (!phone && !warning && (!scene || (!icon && image))) {
                float art = fminf(.26f*w, NK_UI_TILE_MAX_ART*p->base);
                NkUiLayout cover = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_grow(), 0);
                cover.align_x = cover.align_y = NK_UI_ALIGN_CENTER;
                if (nk_ui_begin_container(ui, GAME_ID(7), &cover, NULL)) {
                    if (image) game_picture(ui, GAME_ID(8), image, art, art/NK_UI_TILE_ASPECT);
                    else if (game->art_kind != NK_UI_ART_NONE)
                        nk_ui_hero(ui, GAME_ID(8), game->art_kind, game->disc_id,
                                   NULL, NULL, art, NULL, NULL);
                    nk_ui_end_container(ui);
                }
            }
            if (phone) {
                PlayerUiAction link = game_links(ui, m, p, w, false);
                if (link.kind) result = link;
            }
            nk_ui_end_container(ui);
        }
        if (!phone) {
            PlayerUiAction link = game_links(ui, m, p, w, bare);
            if (link.kind) result = link;
        }
        game_prompts(ui, p, true);
        nk_ui_end_container(ui);
    }
    nk_ui_set_theme(ui, &saved);
    return result;
}

static PlayerUiAction game_options(NkUi *ui, const PlayerUiTitleModel *m, const NkUiPageSize *p,
                                    float room) {
    PlayerUiAction result = {0};
    const PlayerUiTitle *game = m->title;
    if (scr_row(ui, PLAYER_UI_ID_GAME_DETAILS, p, NK_UI_STR(GAME_MORE),
                game->library_status_detail, NULL, room, SCR_LINK, 0, SCR_INFO))
        result = game_page(m, PLAYER_UI_GAME_DETAILS);
    if (m->previous_size[0]) {
        if (m->go_back && scr_row(ui, PLAYER_UI_ID_GAME_GO_BACK, p, NK_UI_STR(GAME_GO_BACK),
                                  NK_UI_STR(GAME_PREVIOUS), NULL, room, SCR_LINK, 0, SCR_CLOCK))
            result = action(PLAYER_UI_ACTION_REBUILD, m->title_index, (PlayerUiPrimaryAction)PLAYER_UI_GO_BACK);
        if (scr_row(ui, PLAYER_UI_ID_GAME_PREVIOUS, p,
                    m->remove_previous ? NK_UI_STR(GAME_REMOVE_PREVIOUS) : NK_UI_STR(GAME_PREVIOUS),
                    NULL, m->previous_size, room, SCR_VALUE,
                    m->remove_previous ? NK_UI_BUTTON_DANGER | NK_UI_BUTTON_NOT_DEFAULT | NK_UI_BUTTON_FINAL
                                       : NK_UI_BUTTON_DISABLED, m->remove_previous ? SCR_BIN : SCR_CLOCK))
            result = action(PLAYER_UI_ACTION_REBUILD, m->title_index,
                            (PlayerUiPrimaryAction)PLAYER_UI_REMOVE_PREVIOUS);
    } else if (m->host == NK_HOST_ANDROID && !game->is_demo) {
        game_text(ui, GAME_ID(71), NK_UI_STR(GAME_NO_PREVIOUS), room, p->caption, nk_ui_theme(ui)->muted);
    }
    if (m->play_online) {
        const char *hint = m->play_online_offline ? NK_UI_STR(SHARED_OFFLINE_REASON)
                         : m->play_online_builds ? NK_UI_STR(TITLE_PLAY_ONLINE_BUILD_DETAIL)
                         : NK_UI_STR(TITLE_PLAY_ONLINE_DETAIL);
        if (scr_row(ui, PLAYER_UI_ID_TITLE_PLAY_ONLINE, p, NK_UI_STR(TITLE_PLAY_ONLINE),
                    hint, NULL, room, SCR_LINK, m->play_online_offline ? NK_UI_BUTTON_DISABLED : 0, SCR_GLOBE))
            result = action(PLAYER_UI_ACTION_PLAY_ONLINE, m->title_index, PLAYER_UI_PRIMARY_NONE);
    }
    if (game->save_folder_enabled &&
        scr_row(ui, PLAYER_UI_ID_TITLE_SAVES, p, NK_UI_STR(TITLE_SAVES), NULL, NULL, room, SCR_LINK, 0, SCR_SAVE))
        result = action(PLAYER_UI_ACTION_OPEN_SAVES, m->title_index, PLAYER_UI_PRIMARY_NONE);
    if (scr_row(ui, PLAYER_UI_ID_GAME_CONTROLS, p, NK_UI_STR(SETTINGS_CONTROLS), NULL, NULL, room, SCR_LINK, 0, SCR_PAD))
        result = game_setting(m, PLAYER_UI_SETTINGS_OPEN_CONTROLLER);
    if (game->options_enabled &&
        scr_row(ui, PLAYER_UI_ID_TITLE_PLAY_OPTIONS, p, NK_UI_STR(SETTINGS_ENHANCED), NULL,
                NULL, room, SCR_LINK, 0, SCR_FILTER))
        result = action(PLAYER_UI_ACTION_OPEN_PLAY_OPTIONS, m->title_index, PLAYER_UI_PRIMARY_NONE);
    const char *update = NK_UI_STR(GAME_UPDATE_SETTING);
    bool cheats = !(m->missing_features & (NK_RUNTIME_CHEATS | NK_RUNTIME_CHOICES));
    if (m->cheats_shown && scr_row(ui, PLAYER_UI_ID_TITLE_CHEATS, p,
            cheats ? safe_text(m->cheats_label, NK_UI_STR(TITLE_CHEATS)) : NK_UI_STR(TITLE_CHEATS),
            cheats ? NULL : update, NULL, room, SCR_LINK, cheats ? 0 : NK_UI_BUTTON_DISABLED, SCR_KEY))
        result = action(PLAYER_UI_ACTION_OPEN_CHEATS, m->title_index, PLAYER_UI_PRIMARY_NONE);
    /* Library settings stay editable for the other games. */
    if (m->missing_features & NK_RUNTIME_LANGUAGE)
        scr_row(ui, GAME_ID(72), p, NK_UI_STR(GAME_LANGUAGE), update, NULL, room, SCR_VALUE,
                NK_UI_BUTTON_DISABLED, SCR_GLOBE);
    if (m->missing_features & NK_RUNTIME_SECOND_STICK)
        scr_row(ui, GAME_ID(73), p, NK_UI_STR(CONTROLLER_SECOND_STICK_TITLE), update, NULL, room,
                SCR_VALUE, NK_UI_BUTTON_DISABLED, SCR_PAD);
    if (m->missing_features & NK_RUNTIME_CROSS_PLAY)
        scr_row(ui, GAME_ID(74), p, NK_UI_STR(SETTINGS_CROSS_PLAY), update, NULL, room, SCR_VALUE,
                NK_UI_BUTTON_DISABLED, SCR_GLOBE);
    if (m->record_shown && (m->missing_features & NK_RUNTIME_RECORD))
        scr_row(ui, PLAYER_UI_ID_TITLE_RECORD, p, NK_UI_STR(TITLE_RECORD_HEADING), update, NULL,
                room, SCR_VALUE, NK_UI_BUTTON_DISABLED, SCR_RECORD);
    if ((m->achievements_status || m->achievements_notice) &&
        scr_row(ui, PLAYER_UI_ID_GAME_ACHIEVEMENTS, p, NK_UI_STR(SETTINGS_ACHIEVEMENTS),
                NULL, NULL, room, SCR_LINK, 0, SCR_CUP))
        result = game_page(m, PLAYER_UI_GAME_ACHIEVEMENTS);
    if ((game->picture || game->icon || game->cover) &&
        scr_row(ui, PLAYER_UI_ID_GAME_PICTURES, p, NK_UI_STR(GAME_VIEW_GALLERY),
                NULL, NULL, room, SCR_LINK, 0, SCR_PICTURE))
        result = game_page(m, PLAYER_UI_GAME_PICTURES);
    if (game->can_add_to_steam && scr_row(ui, PLAYER_UI_ID_TITLE_STEAM, p,
            NK_UI_STR(TITLE_ADD_TO_STEAM), NULL, NULL, room, SCR_LINK, 0, SCR_ADD))
        result = action(PLAYER_UI_ACTION_ADD_TO_STEAM, m->title_index, PLAYER_UI_PRIMARY_NONE);
    if (game->can_build_for_android && scr_row(ui, PLAYER_UI_ID_TITLE_ANDROID, p,
            NK_UI_STR(TITLE_DEVICES), NULL, NULL, room, SCR_LINK, 0, SCR_DEVICE))
        result = game_page(m, PLAYER_UI_GAME_DEVICES);
    if (scr_row(ui, PLAYER_UI_ID_GAME_COPY, p, NK_UI_STR(GAME_ABOUT), NULL, game->disc_id, room, SCR_LINK, 0, SCR_INFO))
        result = game_page(m, PLAYER_UI_GAME_COPY);
    if (game->can_remove && scr_row(ui, PLAYER_UI_ID_TITLE_REMOVE, p, NK_UI_STR(TITLE_REMOVE),
            NULL, NULL, room, SCR_LINK, NK_UI_BUTTON_DANGER, SCR_BIN))
        result = action(PLAYER_UI_ACTION_REMOVE_TITLE, m->title_index, PLAYER_UI_PRIMARY_NONE);
    return result;
}

/* Continue hands the same title to the existing Android export dialog. It
   still checks the app and tools and asks before starting any work. */
static PlayerUiAction game_devices(NkUi *ui, const PlayerUiTitleModel *m,
                                   const NkUiPageSize *p, float room) {
    PlayerUiAction result = {0};
    uint32_t ink = nk_ui_theme(ui)->paper;
    if (!m->title->can_build_for_android) {
        game_text(ui, GAME_ID(61), NK_UI_STR(DEVICE_UNAVAILABLE), room, p->body, ink);
        return result;
    }
    PlayerUiAction build = action(PLAYER_UI_ACTION_BUILD_FOR_ANDROID, m->title_index,
                                  PLAYER_UI_PRIMARY_NONE);
    if (m->page == PLAYER_UI_GAME_DEVICES) {
        game_text(ui, GAME_ID(62), NK_UI_STR(DEVICE_LIST), room, p->body, ink);
        nk_ui_spacer(ui, GAME_ID(63), sizing_fixed(1), sizing_fixed(p->gap));
        if (scr_row(ui, PLAYER_UI_ID_DEVICE_ANDROID, p, NK_UI_STR(DEVICE_ANDROID),
                    NK_UI_STR(DEVICE_REQUIREMENT), NK_UI_STR(ADAPTER_EXPERIMENTAL), room, SCR_LINK, 0, SCR_DEVICE))
            result = m->skip_android_note ? build : game_page(m, PLAYER_UI_GAME_ANDROID_NOTE);
        if (m->skip_android_note &&
            scr_row(ui, PLAYER_UI_ID_DEVICE_SHOW, p, NK_UI_STR(DEVICE_SHOW), NULL, NULL, room, SCR_LINK, 0, SCR_NONE))
            result = game_page(m, PLAYER_UI_GAME_ANDROID_NOTE);
    } else {
        game_text(ui, GAME_ID(64), NK_UI_STR(DEVICE_NOTE), room, p->body, ink);
        nk_ui_spacer(ui, GAME_ID(65), sizing_fixed(1), sizing_fixed(p->gap));
        game_text(ui, GAME_ID(66), NK_UI_STR(DEVICE_OWN), room, p->body, ink);
        if (scr_row(ui, PLAYER_UI_ID_DEVICE_REMEMBER, p, NK_UI_STR(DEVICE_SKIP), NULL,
                    NULL, room, m->remember_android ? SCR_ON : SCR_OFF, 0, SCR_NONE))
            result.kind = PLAYER_UI_ACTION_ANDROID_NOTE_TOGGLE;
        nk_ui_spacer(ui, GAME_ID(67), sizing_fixed(1), sizing_fixed(p->gap));
        if (scr_command(ui, PLAYER_UI_ID_DEVICE_CONTINUE, p, SCR_NEXT, NK_UI_STR(WIZARD_CONTINUE),
                        room, NK_UI_BUTTON_PRIMARY, false)) result = build;
    }
    return result;
}

/* The frame of every page of a game but its first one: Back, the page's name and the mark over a
   panel, with the game's picture behind it. sheet_end ends it. */
static bool sheet_begin(NkUi *ui, const PlayerUiTitleModel *m, const NkUiPageSize *p, const char *name,
                        float width, float pad, PlayerUiAction *result) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    bool devices = m->page == PLAYER_UI_GAME_DEVICES || m->page == PLAYER_UI_GAME_ANDROID_NOTE;
    bool gallery = m->page == PLAYER_UI_GAME_PICTURES;
    nk_ui_page_background(ui, GAME_ID(30), (NkUiRect){0,0,m->logical_width,m->logical_height},
                          devices && !m->performance && !nk_ui_high_contrast(ui) ? NK_UI_DEVICE_BACKDROP : theme->surface,
                          gallery || devices ? NULL : m->title->picture, false);
    NkUiLayout sheet = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(width), sizing_grow(), 0);
    NkUiStyle fill = {.fill_rgba = theme->surface};
    NkUiLayout root = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_grow(), 0);
    if (!nk_ui_begin_container(ui, GAME_ID(37), &root, NULL)) return false;
    if (!nk_ui_begin_container(ui, GAME_ID(31), &sheet, &fill)) {
        nk_ui_end_container(ui);
        return false;
    }
    NkUiLayout head = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fixed(p->bar), 10);
    head.padding_left = head.padding_right = p->portrait ? pad : pad/2;
    head.align_y = NK_UI_ALIGN_CENTER;
    if (nk_ui_begin_container(ui, GAME_ID(32), &head, NULL)) {
        /* On More details Play or Build has the first focus. */
        if (scr_command(ui, PLAYER_UI_ID_TITLE_BACK, p, SCR_BACK, NULL, p->target,
                        m->page == PLAYER_UI_GAME_DETAILS ? NK_UI_BUTTON_NOT_DEFAULT : 0u, true))
            *result = action(PLAYER_UI_ACTION_BACK, m->title_index, PLAYER_UI_PRIMARY_NONE);
        nk_ui_access_set(ui, PLAYER_UI_ID_TITLE_BACK, NK_UI_STR(TITLE_BACK));
        scr_name(ui, GAME_ID(33), name, width - 2*head.padding_left - p->target - 64, 24, 14, theme->paper, false);
        nk_ui_spacer(ui, GAME_ID(34), sizing_grow(), sizing_fixed(1));
        scr_brand(ui, GAME_ID(35), p, false, false);
        nk_ui_end_container(ui);
    }
    scr_rule(ui, GAME_ID(36), false, theme->line);
    if (nk_ui_take_event(ui, NK_UI_EV_MENU, NULL))
        *result = action(PLAYER_UI_ACTION_OPEN_SETTINGS, 0u, PLAYER_UI_PRIMARY_NONE);
    return true;
}

static void sheet_end(NkUi *ui, const NkUiPageSize *p) {
    nk_ui_end_container(ui);
    game_prompts(ui, p, false);
    nk_ui_end_container(ui);
}

static PlayerUiAction game_sheet(NkUi *ui, const PlayerUiTitleModel *m, const NkUiPageSize *p) {
    PlayerUiAction result = {0};
    const PlayerUiTitle *game = m->title;
    const NkUiTheme *theme = nk_ui_theme(ui);
    bool gallery = m->page == PLAYER_UI_GAME_PICTURES;
    float width = gallery ? m->logical_width : p->panel;
    float pad = p->portrait ? p->inset : 32, room = width - 2*pad;
    const char *name = gallery ? NK_UI_STR(GAME_VIEW_GALLERY) :
        m->page == PLAYER_UI_GAME_MENU ? NK_UI_STR(LIBRARY_PAGE_MENU) :
        m->page == PLAYER_UI_GAME_DEVICES ? NK_UI_STR(TITLE_DEVICES) :
        m->page == PLAYER_UI_GAME_ANDROID_NOTE ? NK_UI_STR(DEVICE_ANDROID) :
        m->page == PLAYER_UI_GAME_ACHIEVEMENTS ? NK_UI_STR(SETTINGS_ACHIEVEMENTS) :
        m->page == PLAYER_UI_GAME_COPY ? NK_UI_STR(GAME_ABOUT) : NK_UI_STR(GAME_OPTIONS);
    bool devices = m->page == PLAYER_UI_GAME_DEVICES || m->page == PLAYER_UI_GAME_ANDROID_NOTE;
    if (!sheet_begin(ui, m, p, name, width, pad, &result)) return result;
    NkUiLayout body = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_grow(), 0);
    if (m->page == PLAYER_UI_GAME_COPY) body.gap = p->gap;
    body.padding_left = body.padding_right = pad;
    body.padding_top = body.padding_bottom = 18;
    body.scroll = body.scroll_bar = true;
    if (nk_ui_begin_container(ui, GAME_ID(40 + m->page), &body, NULL)) {
        scr_name(ui, GAME_ID(50), safe_text(game->title, NK_UI_STR(LIBRARY_UNTITLED_GAME)),
                 room, p->body+2, 14, theme->paper, false);
        if (!body.gap) nk_ui_spacer(ui, GAME_ID(51), sizing_fixed(1), sizing_fixed(16));
        if (m->page == PLAYER_UI_GAME_MENU) {
            PlayerUiActionKind link = scr_menu_links(ui, p, room);
            if (link) result.kind = link;
        } else if (m->page == PLAYER_UI_GAME_OPTIONS) {
            PlayerUiAction go = game_options(ui, m, p, room);
            if (go.kind) result = go;
        } else if (devices) {
            PlayerUiAction go = game_devices(ui, m, p, room);
            if (go.kind) result = go;
        } else if (m->page == PLAYER_UI_GAME_ACHIEVEMENTS) {
            title_achievements_card(ui, m, room - 2*NK_UI_SPACE_5);
        } else if (gallery) {
            const NkUiImage *images[3];
            size_t count = 0;
            if (game->picture) images[count++] = game->picture;
            if (game->icon) images[count++] = game->icon;
            if (game->cover) images[count++] = game->cover;
            if (count) {
                size_t i = m->picture_index % count;
                float height = m->logical_height * .58f;
                if (images[i]->width)
                    height = fminf(height, room * images[i]->height / images[i]->width);
                game_picture(ui, GAME_ID(52), images[i], room, height);
                if (count > 1) {
                    char label[64];
                    snprintf(label, sizeof(label), NK_UI_STR(GAME_IMAGE), i+1, count);
                    if (scr_row(ui, PLAYER_UI_ID_GAME_NEXT, p, NK_UI_STR(LIBRARY_NEXT), NULL,
                                label, room, SCR_LINK, 0, SCR_NONE)) result.kind = PLAYER_UI_ACTION_GAME_PICTURE;
                }
            }
        } else {
            char facts[160];
            game_facts(m, facts, sizeof(facts));
            game_text(ui, GAME_ID(53), facts, room, p->body, theme->paper);
            if (m->disc_version && *m->disc_version)
                game_text(ui, GAME_ID(54), game->disc_id, room, p->body, theme->muted);
            game_text(ui, GAME_ID(58), game->disc_check_note, room, p->body, theme->muted);
            game_text(ui, GAME_ID(55), m->copy_label, room, p->body, theme->muted);
            game_text(ui, GAME_ID(56), game->badge, room, p->body, theme->muted);
            game_text(ui, GAME_ID(57), game->library_status_detail, room, p->body, theme->muted);
            nk_ui_spacer(ui, GAME_ID(70), sizing_fixed(1), sizing_fixed(p->gap));
            const char *unknown = NK_UI_STR(WIZARD_DISC_ID_UNKNOWN);
            if (!m->built_with || !*m->built_with)
                snprintf(facts, sizeof(facts), NK_UI_STR(ADAPTER_FLOW_PACKAGE_BUILD), unknown);
            else if (m->built_with[0] != 'v')
                snprintf(facts, sizeof(facts), NK_UI_STR(ABOUT_SOURCE_COMMIT_FORMAT), m->built_with);
            else
                snprintf(facts, sizeof(facts), NK_UI_STR(GAME_BUILT), m->built_with);
            game_text(ui, GAME_ID(71), facts, room, p->body, theme->paper);
            snprintf(facts, sizeof(facts), NK_UI_STR(GAME_SAVE_SIZE), safe_text(m->save_size, unknown));
            game_text(ui, GAME_ID(72), facts, room, p->body, theme->paper);
            snprintf(facts, sizeof(facts), NK_UI_STR(GAME_IMAGE_SIZE), safe_text(m->image_size, unknown));
            game_text(ui, GAME_ID(73), facts, room, p->body, theme->paper);
            NkUiTextStyle path = scr_type(NK_UI_FONT_BODY, p->caption, theme->muted);
            if (m->image_path && *m->image_path)
                nk_ui_text(ui, GAME_ID(74), nk_ui_text_break_path(ui, m->image_path, &path, room), &path);
            nk_ui_spacer(ui, GAME_ID(75), sizing_fixed(1), sizing_fixed(p->gap));
            if (m->sha256) {
                game_text(ui, GAME_ID(76), NK_UI_STR(GAME_SHA256), room, p->body, theme->paper);
                nk_ui_text(ui, GAME_ID(77), nk_ui_text_break_path(ui, m->sha256, &path, room), &path);
            }
            if (m->hashing)
                snprintf(facts, sizeof(facts), NK_UI_STR(SETTINGS_LEVEL_PERCENT_FORMAT), m->hash_percent);
            const char *label = m->hashing ? NK_UI_STR(GAME_HASH_CANCEL) :
                                m->sha256 ? NK_UI_STR(DEVLOG_COPY) : NK_UI_STR(GAME_HASH);
            game_text(ui, GAME_ID(78), m->copy_note, room, p->caption, theme->paper);
            if (m->image_path && *m->image_path &&
                scr_row(ui, PLAYER_UI_ID_GAME_HASH, p, label, NULL, m->hashing ? facts : NULL,
                        room, SCR_VALUE, m->measuring ? NK_UI_BUTTON_DISABLED : 0, SCR_NONE))
                result.kind = m->hashing ? PLAYER_UI_ACTION_GAME_CANCEL_HASH :
                              m->sha256 ? PLAYER_UI_ACTION_GAME_COPY_HASH : PLAYER_UI_ACTION_GAME_HASH;
            if (m->played_ms && !m->time_locked &&
                scr_row(ui, PLAYER_UI_ID_GAME_RESET_TIME, p,
                        m->confirm_time ? NK_UI_STR(GAME_CONFIRM_TIME) : NK_UI_STR(GAME_RESET_TIME),
                        NULL, NULL, room, SCR_VALUE, NK_UI_BUTTON_DANGER | NK_UI_BUTTON_NOT_DEFAULT |
                        (m->confirm_time ? NK_UI_BUTTON_FINAL : 0), SCR_NONE))
                result.kind = PLAYER_UI_ACTION_GAME_RESET_TIME;
        }
        nk_ui_end_container(ui);
    }
    sheet_end(ui, p);
    return result;
}

PlayerUiAction player_ui_screen_title(NkUi *ui,
                                      const PlayerUiTitleModel *model) {
    const NkUiTheme *theme;
    const PlayerUiTitle *title;
    bool compat_known;
    NkUiLayout layout;
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    if (ui == NULL || model == NULL || model->title == NULL) return result;
    const NkUiPageSize p = nk_ui_page(model->logical_width, model->logical_height, nk_ui_text_scale(ui));
    if (model->page != PLAYER_UI_GAME_DETAILS)
        return model->page == PLAYER_UI_GAME_HOME ? game_home(ui, model, &p) : game_sheet(ui, model, &p);
    theme = nk_ui_theme(ui);
    title = model->title;
    const TitleInbox in = title_inbox(model);
    const bool pick_disc = in.pick_disc, waiting = in.waiting, replace = in.replace, installed = in.installed;
    const bool offer_old = in.offer_old, hide_primary = in.hide_primary, checking = in.checking;
    const bool pressed = title_primary_focus(ui, model, hide_primary, checking);
    compat_known = title_compatibility_known(title);
    const float height = model->logical_height > 80.0f ? model->logical_height : 800.0f;
    const float pad = p.portrait ? p.inset : 32.0f;
    const float room = p.panel - 2.0f * pad;
    if (!sheet_begin(ui, model, &p, NK_UI_STR(GAME_MORE), p.panel, pad, &result)) return result;

    layout = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_grow(), 14.0f);
    layout.padding_left = layout.padding_right = pad;
    layout.padding_top = layout.padding_bottom = 18.0f;
    layout.scroll = layout.scroll_bar = true;
    title_page_scroll(ui);
    if (nk_ui_begin_container(ui, TITLE_ID_BODY, &layout, NULL)) {
        {
            NkUiLayout row;
            /* What Up from the next card down the column goes to: the last control drawn so far
               that can take focus. By position the tab strip can be nearer on a scrolled page. */
            NkUiId above = title->save_folder_enabled ? PLAYER_UI_ID_TITLE_SAVES
                                                      : PLAYER_UI_ID_TITLE_BACK;
            /* #6276: put both builds before long titles, paths and notices. Neither
               button reuses Play's id, so a pending press cannot launch the old build. */
            if (replace) {
                nk_ui_text_role(ui, TITLE_ID_INBOX_NOTICE, model->android_inbox_state,
                                NK_UI_TYPE_BODY_S, theme->paper);
                if (nk_ui_button_between(ui, PLAYER_UI_ID_TITLE_INBOX_REPLACE,
                                         NK_UI_STR(TITLE_INBOX_REPLACE_BUTTON),
                                         NK_UI_BUTTON_PRIMARY | NK_UI_BUTTON_FINAL,
                                         0u, offer_old ? PLAYER_UI_ID_TITLE_PLAY_INSTALLED : 0u))
                    result = action(PLAYER_UI_ACTION_REPLACE_ANDROID_PACKAGE, model->title_index,
                                    PLAYER_UI_PRIMARY_NONE);
                if (nk_ui_appeared(ui, PLAYER_UI_ID_TITLE_INBOX_REPLACE)) {
                    nk_ui_scroll_to(ui, TITLE_ID_BODY, 0.0f);
                    title_focus(ui, PLAYER_UI_ID_TITLE_INBOX_REPLACE);
                }
                nk_ui_focus_shows(ui, PLAYER_UI_ID_TITLE_INBOX_REPLACE, TITLE_ID_INBOX_NOTICE);
                if (offer_old && nk_ui_button_between(ui, PLAYER_UI_ID_TITLE_PLAY_INSTALLED,
                                                      NK_UI_STR(TITLE_PLAY_INSTALLED),
                                                      NK_UI_BUTTON_NOT_DEFAULT,
                                                      PLAYER_UI_ID_TITLE_INBOX_REPLACE, 0u))
                    result = action(PLAYER_UI_ACTION_PRIMARY, model->title_index, PLAYER_UI_PRIMARY_PLAY);
            }
            {
                /* The one place that shows the whole name, so it takes the lines it needs. */
                const NkUiTextStyle name = nk_ui_type(NK_UI_TYPE_TITLE_XL, theme->paper);
                nk_ui_text(ui, TITLE_ID_NAME,
                           nk_ui_text_break(ui, safe_text(title->title,
                                                          NK_UI_STR(TITLE_UNTITLED_GAME)),
                                            &name, room),
                           &name);
            }
            if (title->disc_id != NULL && title->disc_id[0] != '\0') {
                nk_ui_text_role(ui, TITLE_ID_DISC, title->disc_id, NK_UI_TYPE_DATA,
                                theme->muted);
            }
            if (model->document_name && model->document_name[0]) {
                NkUiTextStyle file = nk_ui_type(NK_UI_TYPE_DATA, theme->muted);
                nk_ui_text(ui, TITLE_ID_DOCUMENT, nk_ui_text_break(ui, model->document_name, &file,
                           room), &file);
            }
            row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_2);
            if (nk_ui_begin_container(ui, TITLE_ID_CHIPS, &row, NULL)) {
                if (title->library_status != NULL && title->library_status[0] != '\0') {
                    nk_ui_status_pill(ui, TITLE_ID_CHIP_STATUS, title->status_marker,
                                      title->library_status, title->status_rgba);
                }
                nk_ui_tag(ui, TITLE_ID_CHIP_BADGE,
                          safe_text(title->badge, title->art_kind != NK_UI_ART_NONE
                                                      ? NK_UI_STR(TITLE_SHOWCASE_BADGE) : NK_UI_STR(TITLE_YOUR_DISC)));
                nk_ui_end_container(ui);
            }
            /* An older Nakagawa's save waits: its heading and its sentence in a block of their
               own, beside what the page says of the game's build (#5919). */
            if (title->older_save_detail != NULL && title->older_save_detail[0] != '\0') {
                NkUiLayout save = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                              NK_UI_SPACE_2);
                if (nk_ui_begin_container(ui, TITLE_ID_OLDER_SAVE, &save, NULL)) {
                    nk_ui_status_pill(ui, TITLE_ID_OLDER_SAVE_PILL, "\xE2\x96\xB2",
                                      NK_UI_STR(ADAPTER_LIBRARY_OLDER_SAVE), theme->warning);
                    nk_ui_text_role(ui, TITLE_ID_OLDER_SAVE_DETAIL, title->older_save_detail,
                                    NK_UI_TYPE_BODY_S, theme->paper);
                    nk_ui_end_container(ui);
                }
            }
            /* Disc verification: what the badge's Verified retail, Unlisted
               copy or Unknown dump means for this image. */
            if (title->disc_check_note != NULL && title->disc_check_note[0] != '\0') {
                nk_ui_text_role(ui, PLAYER_UI_ID_DISC_VERIFY_TITLE_NOTE, title->disc_check_note,
                                NK_UI_TYPE_BODY_S, theme->muted);
            }
            if (model->stalled_game_notice_visible &&
                nk_ui_card_begin(ui, TITLE_ID_STALL_NOTICE, sizing_grow(), sizing_fit(),
                                 NK_UI_SPACE_2)) {
                if (model->startup_stop) {
                    nk_ui_text_role(ui, TITLE_ID_STALL_TEXT, NK_UI_STR(TITLE_STARTUP_STOP),
                                    NK_UI_TYPE_HEADING, theme->paper);
                    nk_ui_eyebrow(ui, TITLE_ID_STALL_EYEBROW, NK_UI_STR(ERROR_DETAILS));
                    NkUiTextStyle code = nk_ui_type(NK_UI_TYPE_DATA, theme->paper);
                    code.wrap = true;
                    float inner = room - 2.0f * NK_UI_SPACE_5;
                    nk_ui_text(ui, TITLE_ID_STALL_CODE,
                               nk_ui_text_break(ui, model->startup_stop, &code, inner), &code);
                } else {
                    nk_ui_eyebrow(ui, TITLE_ID_STALL_EYEBROW,
                                  model->stalled_game_dark_picture ? NK_UI_STR(TITLE_BLACK_SCREEN)
                                                                   : NK_UI_STR(TITLE_NO_NEW_FRAMES));
                    nk_ui_text_role(ui, TITLE_ID_STALL_TEXT,
                                    model->stalled_game_dark_picture
                                        ? NK_UI_STR(TITLE_BLACK_SCREEN_STOP_DETAIL)
                                        : NK_UI_STR(TITLE_NO_NEW_FRAMES_STOP_DETAIL),
                                    NK_UI_TYPE_BODY_S, theme->paper);
                }
                row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
                row.align_y = NK_UI_ALIGN_CENTER;
                if (nk_ui_begin_container(ui, TITLE_ID_STALL_ACTIONS, &row, NULL)) {
                    if (!model->startup_stop &&
                        nk_ui_button(ui, PLAYER_UI_ID_TITLE_STALL_KEEP_WAITING,
                                     NK_UI_STR(TITLE_KEEP_WAITING), NK_UI_BUTTON_LARGE)) {
                        result = action(PLAYER_UI_ACTION_STALL_KEEP_WAITING,
                                        model->title_index, PLAYER_UI_PRIMARY_NONE);
                    }
                    if (nk_ui_button(ui, PLAYER_UI_ID_TITLE_STALL_STOP_GAME,
                                     model->startup_stop ? NK_UI_STR(OVERLAY_MENU_QUIT)
                                                         : NK_UI_STR(TITLE_STOP_GAME),
                                     NK_UI_BUTTON_LARGE | NK_UI_BUTTON_DANGER | NK_UI_BUTTON_FINAL)) {
                        result = action(PLAYER_UI_ACTION_STALL_STOP_GAME,
                                        model->title_index, PLAYER_UI_PRIMARY_NONE);
                    }
                    nk_ui_end_container(ui);
                }
                nk_ui_end_container(ui);
            }
            /* The render notice (#2151): the slower path the game draws with, as a fact in
               the brand blue, never a warning colour; Hide keeps it hidden for the session.
               Never the default focus, which stays on PLAY or STOP GAME. */
            if (model->render_notice_heading != NULL && model->render_notice_heading[0] != '\0' &&
                model->render_notice_text != NULL &&
                nk_ui_card_begin(ui, TITLE_ID_RENDER_NOTICE, sizing_grow(), sizing_fit(),
                                 NK_UI_SPACE_2)) {
                row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_3);
                row.align_y = NK_UI_ALIGN_CENTER;
                if (nk_ui_begin_container(ui, TITLE_ID_RENDER_HEAD, &row, NULL)) {
                    nk_ui_eyebrow(ui, TITLE_ID_RENDER_EYEBROW, NK_UI_STR(TITLE_PICTURE_HEADING));
                    nk_ui_status_pill(ui, TITLE_ID_RENDER_PILL, "\xE2\x97\x8F",
                                      model->render_notice_heading, theme->accent_dark);
                    nk_ui_end_container(ui);
                }
                nk_ui_text_role(ui, TITLE_ID_RENDER_TEXT, model->render_notice_text,
                                NK_UI_TYPE_BODY_S, theme->paper);
                if (nk_ui_button(ui, PLAYER_UI_ID_TITLE_RENDER_NOTICE_HIDE, NK_UI_STR(TITLE_HIDE),
                                 NK_UI_BUTTON_SMALL | NK_UI_BUTTON_NOT_DEFAULT)) {
                    result = action(PLAYER_UI_ACTION_HIDE_RENDER_NOTICE, model->title_index,
                                    PLAYER_UI_PRIMARY_NONE);
                }
                /* The fonts' note can be on the page too, with a Hide of its own: a screen reader
                   says which one this is. */
                nk_ui_access_add(ui, PLAYER_UI_ID_TITLE_RENDER_NOTICE_HIDE,
                                 NK_UI_STR(TITLE_PICTURE_HEADING));
                nk_ui_end_container(ui);
            }
            /* One card in the font note's place, with PLAY still the default. */
            if (model->offer_ace &&
                nk_ui_card_begin(ui, TITLE_ID_OFFER_CARD, sizing_grow(), sizing_fit(),
                                 NK_UI_SPACE_2)) {
                nk_ui_eyebrow(ui, TITLE_ID_OFFER_HEADING, title->enhancement_released
                    ? NK_UI_STR(TITLE_TRY_ACE) : NK_UI_STR(TITLE_TRY_ACE_EXPERIMENTAL));
                nk_ui_text_role(ui, TITLE_ID_OFFER_TEXT,
                                model->host == NK_HOST_ANDROID ? NK_UI_STR(TITLE_ACE_OFFER_ANDROID)
                                                               : NK_UI_STR(TITLE_ACE_OFFER),
                                NK_UI_TYPE_BODY_S, theme->paper);
                NkUiFlowRow buttons;
                const uint32_t flags = NK_UI_BUTTON_NOT_DEFAULT;
                const char *accept = NK_UI_STR(TITLE_TURN_ON_ACE);
                const char *later = NK_UI_STR(TITLE_ACE_NOT_NOW);
                row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
                if (nk_ui_flow_begin(ui, &buttons, TITLE_ID_OFFER_ACTIONS, &row,
                                     room -
                                         2.0f * NK_UI_SPACE_5)) {
                    nk_ui_flow_item(ui, &buttons, nk_ui_button_width(ui, accept, flags));
                    if (nk_ui_button(ui, PLAYER_UI_ID_TITLE_TURN_ON_ACE, accept, flags)) {
                        result = action(PLAYER_UI_ACTION_TURN_ON_ACE, model->title_index,
                                        PLAYER_UI_PRIMARY_NONE);
                    }
                    /* Focus on either button shows the card's heading and text with it, so a
                       page scrolled past the card does not leave them out of view (#4521). */
                    nk_ui_focus_shows(ui, PLAYER_UI_ID_TITLE_TURN_ON_ACE, TITLE_ID_OFFER_CARD);
                    nk_ui_flow_item(ui, &buttons, nk_ui_button_width(ui, later, flags));
                    if (nk_ui_button(ui, PLAYER_UI_ID_TITLE_ACE_NOT_NOW, later, flags)) {
                        result = action(PLAYER_UI_ACTION_ACE_NOT_NOW, model->title_index,
                                        PLAYER_UI_PRIMARY_NONE);
                    }
                    nk_ui_focus_shows(ui, PLAYER_UI_ID_TITLE_ACE_NOT_NOW, TITLE_ID_OFFER_CARD);
                    nk_ui_flow_end(ui, &buttons);
                }
                nk_ui_end_container(ui);
            }
            /* Local play (#4085): while this game hosts the room, the page says so and names the
               address the others join, in the brand blue; it is a fact, not a control. What keeps
               the others out has the warning colour, as on the Online play page, and so has the
               sentence that this device can't host at its address any more (#5662). */
            if (model->local_play_line != NULL && model->local_play_line[0] != '\0') {
                nk_ui_text_role(ui, TITLE_ID_LOCAL_PLAY, model->local_play_line, NK_UI_TYPE_BODY_S,
                                model->local_play_warning || model->local_play_line_blocked
                                    ? theme->warning : theme->accent_dark);
            }
            game_players(ui, model);
            /* Rated as not starting (#5355): building stays possible, so the page says right
               above the build button that the game may not start up yet. Not while that button
               is disabled: the game cannot be built then (#5511). */
            if (model->recorded_no_start && title->primary_action_enabled &&
                title->package_state == PLAYER_UI_PACKAGE_MISSING && !model->build_unavailable) {
                nk_ui_text_role(ui, TITLE_ID_WONT_BOOT_BUILD, NK_UI_STR(TITLE_WONT_BOOT_BUILD),
                                NK_UI_TYPE_BODY_S, theme->warning);
            }
            if (model->play_offer)
                nk_ui_text_role(ui, TITLE_ID(0x0000E9u), NK_UI_STR(TITLE_PLAY_OFFER),
                                NK_UI_TYPE_BODY_S, theme->paper);
            /* The focus ring may spill into the column gap. */
            row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
            row.align_y = NK_UI_ALIGN_CENTER;
            row.padding_top = NK_UI_SPACE_2;
            row.padding_bottom = NK_UI_SPACE_2;
            {
                /* A larger text size can wrap the row onto a second one. */
                NkUiFlowRow flow;
                if (nk_ui_flow_begin(ui, &flow, TITLE_ID_ACTIONS, &row,
                                     room)) {
                    /* While the no-new-frames card is up, its STOP GAME is the only
                       one on the page. */
                    bool stop_in_stall_card = model->stalled_game_notice_visible &&
                        title->primary_action == PLAYER_UI_PRIMARY_STOP_GAME;
                    const char *primary = safe_text(title->primary_action_label, NK_UI_STR(TITLE_UNAVAILABLE));
                    uint32_t primary_flags = NK_UI_BUTTON_LARGE |
                        (title->primary_action_enabled ? NK_UI_BUTTON_PRIMARY
                         : checking ? NK_UI_BUTTON_BUSY : NK_UI_BUTTON_DISABLED);
                    uint32_t save_flags = NK_UI_BUTTON_LARGE |
                        (title->save_folder_enabled ? 0u : NK_UI_BUTTON_DISABLED);
                    /* An empty label means there is no action on this host. */
                    const bool has_primary = !stop_in_stall_card && !hide_primary &&
                        (title->primary_action_label == NULL || title->primary_action_label[0]);
                    const bool has_mode = title->ace_shown && model->mode_by_play;
                    /* Play mode on a row of its own under the first button: a wide button's
                       middle is far from its neighbours', so by position Up and Down would pass
                       it by. They are named instead. */
                    const bool mode_under = has_primary && has_mode &&
                        nk_ui_button_width(ui, primary, primary_flags) + row.gap +
                                title_mode_widest(ui, title, NK_UI_BUTTON_LARGE) > flow.width;
                    uint32_t mode_row = 0u;
                    if (has_primary) {
                        nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, primary, primary_flags));
                        if (nk_ui_button_between(ui, PLAYER_UI_ID_TITLE_PRIMARY, primary,
                                                 primary_flags,
                                                 model->offer_ace ? PLAYER_UI_ID_TITLE_TURN_ON_ACE : 0u,
                                                 mode_under ? PLAYER_UI_ID_TITLE_ACE : 0u) || pressed) {
                            result = action(pick_disc ? PLAYER_UI_ACTION_ADD_DISC : PLAYER_UI_ACTION_PRIMARY,
                                            model->title_index, title->primary_action);
                        }
                        if (title->primary_action_enabled) above = PLAYER_UI_ID_TITLE_PRIMARY;
                    }
                    if (has_mode) {
                        if (title_mode_button(ui, &flow, title, NK_UI_BUTTON_LARGE,
                                              mode_under ? PLAYER_UI_ID_TITLE_PRIMARY : 0u)) {
                            result = action(PLAYER_UI_ACTION_CYCLE_PLAY_MODE, model->title_index,
                                            PLAYER_UI_PRIMARY_NONE);
                        }
                        mode_row = flow.rows;
                    }
                    if (title->rebuild_offered || model->play_offer) {
                        const char *label = title->rebuild_offered ? NK_UI_STR(TITLE_REBUILD)
                            : NK_UI_STR(ADAPTER_TITLE_ACTION_REBUILD_PACKAGE);
                        nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, label, NK_UI_BUTTON_LARGE));
                        if (nk_ui_button(ui, PLAYER_UI_ID_TITLE_REBUILD, label,
                                         NK_UI_BUTTON_LARGE | NK_UI_BUTTON_NOT_DEFAULT)) {
                            result = title->rebuild_offered
                                ? action(PLAYER_UI_ACTION_REBUILD, model->title_index,
                                         (PlayerUiPrimaryAction)PLAYER_UI_REBUILD_TITLE)
                                : action(PLAYER_UI_ACTION_PRIMARY, model->title_index, PLAYER_UI_PRIMARY_BUILD);
                        }
                    }
                    /* The build queue: Add to queue beside BUILD PACKAGE, or
                       Remove from queue while it waits (the package card says
                       its place). */
                    bool add = title->queue_add_offered || model->play_offer;
                    if (add || title->queue_remove_offered) {
                        const char *queue = add ? NK_UI_STR(TITLE_QUEUE_ADD) : NK_UI_STR(TITLE_QUEUE_REMOVE);
                        nk_ui_flow_item(ui, &flow,
                                        nk_ui_button_width(ui, queue, NK_UI_BUTTON_LARGE));
                        if (nk_ui_button(ui, PLAYER_UI_ID_TITLE_QUEUE, queue,
                                         NK_UI_BUTTON_LARGE | NK_UI_BUTTON_NOT_DEFAULT)) {
                            result = action(PLAYER_UI_ACTION_QUEUE, model->title_index,
                                            (PlayerUiPrimaryAction)(add
                                                ? PLAYER_UI_QUEUE_ADD
                                                : PLAYER_UI_QUEUE_REMOVE));
                        }
                    }
                    /* An exported file (#4212): the way in, for the first build and for a newer
                       one (#5524). While one is being added the line under the row says so
                       instead; on another game's page the button waits, since only one file is
                       added at a time (#5085). */
                    if (!pick_disc && !player_ui_host_is_pc(model->host) && model->android_file_offered &&
                        model->android_file_working == NULL) {
                        const char *choose = NK_UI_STR(TITLE_CHOOSE_ANDROID_FILE);
                        const uint32_t choose_flags = NK_UI_BUTTON_LARGE | NK_UI_BUTTON_NOT_DEFAULT |
                            (model->android_file_busy ? NK_UI_BUTTON_DISABLED : 0u);
                        nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, choose, choose_flags));
                        if (nk_ui_button(ui, PLAYER_UI_ID_TITLE_ANDROID_FILE, choose, choose_flags)) {
                            result = action(PLAYER_UI_ACTION_CHOOSE_ANDROID_FILE, model->title_index,
                                            PLAYER_UI_PRIMARY_NONE);
                        }
                    }
                    /* Saves (#1883): back up, restore, add a save, open the folder. */
                    nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(TITLE_SAVES), save_flags));
                    const uint32_t saves_row = flow.rows;
                    if (nk_ui_button_between(ui, PLAYER_UI_ID_TITLE_SAVES, NK_UI_STR(TITLE_SAVES),
                                             save_flags,
                                             mode_under && flow.rows == mode_row + 1u
                                                 ? PLAYER_UI_ID_TITLE_ACE : 0u, 0u)) {
                        result = action(PLAYER_UI_ACTION_OPEN_SAVES, model->title_index,
                                        PLAYER_UI_PRIMARY_NONE);
                    }
                    /* Cheats (#2639): the game's cheats, each on or off. The words count the
                       ones a launch applies. */
                    if (model->cheats_shown) {
                        const char *cheats = safe_text(model->cheats_label, NK_UI_STR(TITLE_CHEATS));
                        nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, cheats, NK_UI_BUTTON_LARGE));
                        if (nk_ui_button(ui, PLAYER_UI_ID_TITLE_CHEATS, cheats,
                                         NK_UI_BUTTON_LARGE | NK_UI_BUTTON_NOT_DEFAULT |
                                         ((model->missing_features & (NK_RUNTIME_CHEATS | NK_RUNTIME_CHOICES))
                                             ? NK_UI_BUTTON_DISABLED : 0))) {
                            result = action(PLAYER_UI_ACTION_OPEN_CHEATS, model->title_index,
                                            PLAYER_UI_PRIMARY_NONE);
                        }
                    }
                    /* Up from the next card visits the last line of actions. */
                    if (flow.rows > 1u) {
                        if (saves_row == flow.rows && title->save_folder_enabled) above = PLAYER_UI_ID_TITLE_SAVES;
                        else if (model->cheats_shown &&
                                 !(model->missing_features & (NK_RUNTIME_CHEATS | NK_RUNTIME_CHOICES)))
                            above = PLAYER_UI_ID_TITLE_CHEATS;
                    }
                    nk_ui_flow_end(ui, &flow);
                }
            }
            /* Android has no Vulkan 1.1 (#4872): said before a start that can't work. PLAY stays,
               and a start that fails names it too. */
            if (model->vulkan_missing) {
                nk_ui_text_role(ui, TITLE_ID_NO_VULKAN, NK_UI_STR(ERROR_NO_VULKAN),
                                NK_UI_TYPE_BODY_S, theme->warning);
            }
            /* Play online (#5842) under PLAY's row, whose first button is the default: Down reaches
               it, and focus on it shows its line too. */
            if (model->play_online && !waiting && !replace) {
                NkUiLayout online = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                                NK_UI_SPACE_2);
                if (nk_ui_begin_container(ui, TITLE_ID_PLAY_ONLINE, &online, NULL)) {
                    if (nk_ui_button(ui, PLAYER_UI_ID_TITLE_PLAY_ONLINE,
                                     NK_UI_STR(TITLE_PLAY_ONLINE),
                                     NK_UI_BUTTON_LARGE |
                                         (model->play_online_offline ? NK_UI_BUTTON_DISABLED : 0u))) {
                        result = action(PLAYER_UI_ACTION_PLAY_ONLINE, model->title_index,
                                        PLAYER_UI_PRIMARY_NONE);
                    }
                    nk_ui_focus_shows(ui, PLAYER_UI_ID_TITLE_PLAY_ONLINE, TITLE_ID_PLAY_ONLINE);
                    if (!model->play_online_offline) above = PLAYER_UI_ID_TITLE_PLAY_ONLINE;
                    nk_ui_text_role(ui, TITLE_ID_PLAY_ONLINE_TEXT,
                                    model->play_online_offline ? NK_UI_STR(SHARED_OFFLINE_REASON)
                                    : model->play_online_builds
                                        ? NK_UI_STR(TITLE_PLAY_ONLINE_BUILD_DETAIL)
                                        : NK_UI_STR(TITLE_PLAY_ONLINE_DETAIL),
                                    NK_UI_TYPE_BODY_S, theme->muted);
                    nk_ui_end_container(ui);
                }
            }
            /* Nothing is known about this game (#4320): no What to expect card, and one plain
               line under PLAY says so, unless the game is running. */
            if (model->device_result) {
                nk_ui_text_role(ui, TITLE_ID_COMPAT_UNKNOWN, model->device_result,
                                NK_UI_TYPE_BODY_S, theme->muted);
            } else if (!compat_known && title->package_state != PLAYER_UI_PACKAGE_RUNNING &&
                title->package_state != PLAYER_UI_PACKAGE_STOPPING) {
                nk_ui_text_role(ui, TITLE_ID_COMPAT_UNKNOWN, NK_UI_STR(TITLE_COMPATIBILITY_NO_RESULTS),
                                NK_UI_TYPE_BODY_S, theme->muted);
            }
            if (scr_import_line(ui, model->import_line,
                                room)) {
                result = action(PLAYER_UI_ACTION_CANCEL_IMPORT, model->title_index, PLAYER_UI_PRIMARY_NONE);
            }
            if (model->import_line && *model->import_line) above = PLAYER_UI_ID_IMPORT_CANCEL;
            if (!player_ui_host_is_pc(model->host)) {
                /* The page asks for the exported file, not for this folder, so only Developer
                   mode shows its path (#5509). */
                if (!pick_disc && model->inbox_folder && model->inbox_folder[0] && model->inbox_folder_shown) {
                    NkUiTextStyle path = nk_ui_type(NK_UI_TYPE_DATA, theme->muted);
                    path.wrap = true;
                    nk_ui_text(ui, TITLE_ID_INBOX_FOLDER,
                               nk_ui_text_break_path(ui, model->inbox_folder, &path, room), &path);
                }
                if (model->android_file_working != NULL) {
                    nk_ui_text_role(ui, TITLE_ID_INBOX_WORKING, model->android_file_working,
                                    NK_UI_TYPE_BODY_S, theme->paper);
                }
            }
            /* Keep the longer explanation below the actions. */
            if (!pick_disc && !waiting && model->android_inbox_state != NULL) {
                const struct { NkUiId id; const char *text; uint32_t rgba; } lines[] = {
                    {TITLE_ID_INBOX_NOTICE, replace ? NULL : model->android_inbox_state, theme->paper},
                    {TITLE_ID_INBOX_PLAYS, replace
                        ? (offer_old ? NK_UI_STR(TITLE_PLAY_INSTALLED_NOTE) : NULL)
                        : model->android_inbox_plays, theme->muted},
                    {TITLE_ID_INBOX_REASON, model->android_inbox_reason, theme->muted},
                    {TITLE_ID_INBOX_REPLACE, model->android_inbox_replace, theme->paper},
                };
                for (size_t i = 0u; i < sizeof(lines) / sizeof(lines[0]); ++i) {
                    if (lines[i].text != NULL) {
                        nk_ui_text_role(ui, lines[i].id, lines[i].text, NK_UI_TYPE_BODY_S,
                                        lines[i].rgba);
                    }
                }
            }
            scr_input_note(ui, model->input_note, room);
            if (scr_input_guide_present(&model->input_guide)) {
                /* The build waits for decrypted copies from the user's disc
                   (#308): which files, where they go, and a check that runs
                   again without adding the disc again. */
                float main_width = room;
                scr_input_guide_box(ui, TITLE_ID_INPUT_GUIDE, &model->input_guide, main_width,
                                height >= 680.0f ? PLAYER_UI_INPUT_FILES : 2u);
                row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
                row.align_y = NK_UI_ALIGN_CENTER;
                if (nk_ui_begin_container(ui, TITLE_ID_INPUT_ACTIONS, &row, NULL)) {
                    if (nk_ui_button(ui, PLAYER_UI_ID_TITLE_CHECK_AGAIN, NK_UI_STR(TITLE_CHECK_AGAIN), 0u)) {
                        result = action(PLAYER_UI_ACTION_CHECK_INPUT_AGAIN,
                                        model->title_index, PLAYER_UI_PRIMARY_NONE);
                    }
                    /* Opens the system file manager, so lost focus never lands here (#6243). */
                    if (model->input_guide.folder != NULL &&
                        model->input_guide.folder[0] != '\0' &&
                        nk_ui_button(ui, PLAYER_UI_ID_TITLE_OPEN_INPUT_FOLDER, NK_UI_STR(TITLE_OPEN_FOLDER),
                                     NK_UI_BUTTON_NOT_DEFAULT)) {
                        result = action(PLAYER_UI_ACTION_OPEN_BUILD_INPUT_FOLDER,
                                        model->title_index, PLAYER_UI_PRIMARY_NONE);
                    }
                    /* Not while the files are copied: that line has their Cancel. */
                    if (model->input_guide.choose_files && model->import_line == NULL &&
                        nk_ui_button(ui, PLAYER_UI_ID_TITLE_CHOOSE_INPUT,
                                     NK_UI_STR(FLOW_INPUT_CHOOSE_FILES), 0u)) {
                        result = action(PLAYER_UI_ACTION_CHOOSE_INPUT_FILES,
                                        model->title_index, PLAYER_UI_PRIMARY_NONE);
                    }
                    nk_ui_end_container(ui);
                }
                above = PLAYER_UI_ID_TITLE_CHECK_AGAIN;
            } else if (title->build_preflight_message != NULL &&
                       title->build_preflight_message[0] != '\0') {
                nk_ui_text_role(ui, TITLE_ID_BUILD_PREFLIGHT,
                                title->build_preflight_message,
                                NK_UI_TYPE_BODY_S, theme->error);
                /* BUILD PACKAGE is off here, so what Up reaches is Saves, which is not in this
                   button's column: it is named, or on a scrolled page Up takes the tab strip.
                   An Android app's folder opens nowhere (#4871). */
                if (model->host != NK_HOST_ANDROID && title->build_preflight_folder != NULL &&
                    title->build_preflight_folder[0] != '\0') {
                    /* Opens the system file manager, so lost focus never lands here (#6243). */
                    if (nk_ui_button_between(ui, TITLE_ID_BUILD_FOLDER, NK_UI_STR(TITLE_OPEN_FOLDER),
                                             NK_UI_BUTTON_NOT_DEFAULT,
                                             PLAYER_UI_ID_TITLE_SAVES, 0u)) {
                        result = action(PLAYER_UI_ACTION_OPEN_BUILD_INPUT_FOLDER,
                                        model->title_index, PLAYER_UI_PRIMARY_NONE);
                    }
                    above = TITLE_ID_BUILD_FOLDER;
                }
            }
            /* The first start of a new package took 7 to 9 s before its window
               opened (v0.0.1 walkthrough); a chip and one line in the package
               card are easy to miss in that wait, so a card says what is
               happening, with a moving bar. */
            if (!model->startup_stop && title->package_state == PLAYER_UI_PACKAGE_STARTING &&
                nk_ui_card_begin(ui, TITLE_ID_START_CARD, sizing_grow(), sizing_fit(),
                                 NK_UI_SPACE_3)) {
                float bar = room -
                            2.0f * NK_UI_SPACE_5;
                char line[320];
                NkUiTextStyle name = nk_ui_type(NK_UI_TYPE_HEADING, theme->paper);
                if (title->saves_move_active) {
                    /* The first start after the update moves the old save folders to the
                       shared Memory Stick first (#2744): how far it is, and Cancel. */
                    float fraction = title->saves_move_total
                        ? (float)title->saves_move_done / (float)title->saves_move_total : -1.0f;
                    nk_ui_text(ui, TITLE_ID_START_NAME,
                               nk_ui_text_clamp(ui, NK_UI_STR(TITLE_SAVES_MOVE_HEADING), &name,
                                                bar, 1), &name);
                    if (title->saves_move_total) {
                        (void)snprintf(line, sizeof(line),
                                       NK_UI_STR(TITLE_SAVES_MOVE_PROGRESS_FORMAT),
                                       title->saves_move_done, title->saves_move_total);
                        nk_ui_text_role(ui, TITLE_ID_MOVE_PROGRESS, nk_ui_frame_text(ui, line),
                                        NK_UI_TYPE_BODY_S, theme->paper);
                    }
                    nk_ui_text_role(ui, TITLE_ID_START_TEXT,
                                    title->saves_move_cancelling
                                        ? NK_UI_STR(TITLE_SAVES_MOVE_CANCELLING)
                                        : NK_UI_STR(TITLE_SAVES_MOVE_DETAIL),
                                    NK_UI_TYPE_BODY_S, theme->muted);
                    nk_ui_progress_bar(ui, TITLE_ID_START_BAR, bar > 40.0f ? bar : 40.0f,
                                       fraction, model->now_s);
                    if (!title->saves_move_cancelling) {
                        if (nk_ui_button(ui, TITLE_ID_MOVE_CANCEL, NK_UI_STR(TITLE_SAVES_MOVE_CANCEL),
                                         0u)) {
                            result = action(PLAYER_UI_ACTION_CANCEL_SAVES_MOVE, model->title_index,
                                            PLAYER_UI_PRIMARY_NONE);
                        }
                        above = TITLE_ID_MOVE_CANCEL;
                    }
                } else {
                    (void)snprintf(line, sizeof(line), NK_UI_STR(TITLE_STARTING_FORMAT),
                                   safe_text(title->title, NK_UI_STR(TITLE_GAME_FALLBACK)));
                    nk_ui_text(ui, TITLE_ID_START_NAME,
                               nk_ui_text_clamp(ui, line, &name, bar, 1), &name);
                    nk_ui_text_role(ui, TITLE_ID_START_TEXT,
                                    NK_UI_STR(TITLE_STARTING_DETAIL),
                                    NK_UI_TYPE_BODY_S, theme->muted);
                    nk_ui_progress_bar(ui, TITLE_ID_START_BAR, bar > 40.0f ? bar : 40.0f,
                                       -1.0f, model->now_s);
                }
                nk_ui_end_container(ui);
            }
            /* The font note (owner request 2026-11-19): Authentic is the game as released, and
               stand-in or replacement fonts are not, so the page says so in one sentence, with
               the way to the PSP's own fonts and Hide. A fact in the page's own colours, never a
               warning: nothing stops the game from starting, and it is never the default focus,
               which stays on PLAY. */
            if (!model->offer_ace && model->font_note_text != NULL && model->font_note_text[0] != '\0' &&
                nk_ui_card_begin(ui, TITLE_ID_FONT_NOTE, sizing_grow(), sizing_fit(),
                                 NK_UI_SPACE_2)) {
                nk_ui_eyebrow(ui, TITLE_ID_FONT_EYEBROW, NK_UI_STR(TITLE_FONTS_HEADING));
                nk_ui_text_role(ui, TITLE_ID_FONT_TEXT, model->font_note_text, NK_UI_TYPE_BODY_S,
                                theme->paper);
                row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
                row.align_y = NK_UI_ALIGN_CENTER;
                {
                    /* Full-size secondary buttons (NK_UI_CONTROL_HEIGHT, 44 px), as the
                       ENHANCEMENTS card's: the small control is kept for the library's heading row
                       and the on-screen keyboard (docs/PLAYER_UI_DESIGN.md, Accessibility). */
                    NkUiFlowRow flow;
                    const uint32_t flags = NK_UI_BUTTON_NOT_DEFAULT;
                    /* Only a PC can find a PSP connected by USB: on Android the search lists
                       drive roots the app cannot read, so there the note offers Choose font
                       files on Settings > PSP fonts instead (#4034). */
                    const bool pc = player_ui_host_is_pc(model->host);
                    const char *get_label =
                        pc ? NK_UI_STR(TITLE_GET_PSP_FONTS) : NK_UI_STR(TITLE_CHOOSE_FONTS);
                    if (nk_ui_flow_begin(ui, &flow, TITLE_ID_FONT_ACTIONS, &row,
                                         room -
                                             2.0f * NK_UI_SPACE_5)) {
                        nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, get_label, flags));
                        const NkUiId get = pc ? PLAYER_UI_ID_TITLE_FONT_NOTE_GET
                                              : PLAYER_UI_ID_TITLE_FONT_NOTE_CHOOSE;
                        if (nk_ui_button_between(ui, get, get_label, flags, above, 0u)) {
                            result = action(pc ? PLAYER_UI_ACTION_FONT_NOTE_GET_FONTS
                                               : PLAYER_UI_ACTION_FONT_NOTE_CHOOSE_FONTS,
                                            model->title_index, PLAYER_UI_PRIMARY_NONE);
                        }
                        nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(TITLE_HIDE), flags));
                        if (nk_ui_button_between(ui, PLAYER_UI_ID_TITLE_FONT_NOTE_HIDE, NK_UI_STR(TITLE_HIDE),
                                                 flags, flow.rows == 1u ? above : get, 0u)) {
                            result = action(PLAYER_UI_ACTION_HIDE_FONT_NOTE, model->title_index,
                                            PLAYER_UI_PRIMARY_NONE);
                        }
                        nk_ui_access_add(ui, PLAYER_UI_ID_TITLE_FONT_NOTE_HIDE,
                                         NK_UI_STR(TITLE_FONTS_HEADING));
                        nk_ui_flow_end(ui, &flow);
                        /* Nothing sits to the right of Hide, so by position Right went wherever
                           the widths of the buttons around it put it (#5122). Right from Hide
                           reaches Back, the action row's last button, which every game's page
                           has; the two buttons reach each other where the row wraps. */
                        nk_ui_focus_beside(ui, get, 0u, PLAYER_UI_ID_TITLE_FONT_NOTE_HIDE);
                        nk_ui_focus_beside(ui, PLAYER_UI_ID_TITLE_FONT_NOTE_HIDE, get,
                                           PLAYER_UI_ID_TITLE_BACK);
                        above = get;
                    }
                }
                nk_ui_end_container(ui);
            }
            /* Keep the diagnostic category in developer mode. Free-form
               play reports are historical records, not instructions to players. */
            if (title->compatibility_category && *title->compatibility_category) {
                char line[256];
                snprintf(line, sizeof(line), NK_UI_STR(TITLE_COMPATIBILITY_DEVELOPER_FORMAT),
                         title->compatibility_category);
                nk_ui_text_role(ui, TITLE_ID_COMPAT_CATEGORY, nk_ui_frame_text(ui, line),
                                NK_UI_TYPE_FOOTNOTE, theme->dim);
            }
            if (model->achievements_status != NULL || model->achievements_notice != NULL) {
                title_achievements_card(ui, model,
                                        room -
                                            2.0f * NK_UI_SPACE_5);
                /* The list is one focus stop: Up from what stands under it goes back into it. */
                if (model->achievement_count > 0u && model->achievement_rows != NULL)
                    above = TITLE_ID_ACHIEVEMENTS_LIST;
            }
            /* Enhancements, apart from what to expect of the game as released:
               the play mode for every game (Authentic, Enhanced or Ace; src/rt/ace.h),
               and Ace's 60 FPS game logic made for this game
               (docs/ENHANCEMENT_CONTRACT.md section 9). Authentic is the original game. */
            if ((title->enhancement_shown || title->ace_shown) &&
                nk_ui_card_begin(ui, TITLE_ID_ENH_CARD, sizing_grow(), sizing_fit(),
                                 NK_UI_SPACE_3)) {
                NkUiLayout head = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                              NK_UI_SPACE_3);
                head.align_y = NK_UI_ALIGN_CENTER;
                if (nk_ui_begin_container(ui, TITLE_ID_ENH_HEAD, &head, NULL)) {
                    nk_ui_eyebrow(ui, TITLE_ID_ENH_EYEBROW, NK_UI_STR(TITLE_ENHANCEMENTS_HEADING));
                    if (title->enhancement_shown) {
                        nk_ui_tag(ui, TITLE_ID_ENH_TAG,
                                  title->enhancement_released ? NK_UI_STR(TITLE_ENHANCEMENT_OPTIONAL) : NK_UI_STR(TITLE_ENHANCEMENT_EXPERIMENTAL));
                    }
                    nk_ui_end_container(ui);
                }
                /* Play mode sits with PLAY on games with Ace. Enhanced options
                   and Ace's own 60 FPS switch stay in this card. */
                {
                    float inner = room -
                                  2.0f * NK_UI_SPACE_5;
                    NkUiFlowRow buttons;
                    char label[48];
                    (void)snprintf(label, sizeof(label), NK_UI_STR(TITLE_ENHANCEMENT_60HZ_FORMAT),
                                   title->enhancement_on ? NK_UI_STR(TITLE_ON) : NK_UI_STR(TITLE_OFF));
                    row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
                    TitleRowUp up = {above, above, 1u};
                    if (nk_ui_flow_begin(ui, &buttons, TITLE_ID_ACE_ROW, &row, inner)) {
                        if (title->ace_shown && !model->mode_by_play) {
                            if (title_mode_button(ui, &buttons, title, 0u, above)) {
                                result = action(PLAYER_UI_ACTION_CYCLE_PLAY_MODE, model->title_index,
                                                PLAYER_UI_PRIMARY_NONE);
                            }
                            if (title->ace_enabled) up.last = PLAYER_UI_ID_TITLE_ACE;
                        }
                        if (title->options_shown) {
                            const char *options = NK_UI_STR(TITLE_ENHANCED_OPTIONS);
                            /* With no FPS switch following, Down belongs to the
                               recording card even when Remove is closer in x. */
                            NkUiId below = 0;
                            if (!title->enhancement_shown && model->record_shown && model->record_enabled)
                                below = model->build_unavailable ? PLAYER_UI_ID_TITLE_RECORD
                                                                 : PLAYER_UI_ID_TITLE_LEARN;
                            nk_ui_flow_item(ui, &buttons, nk_ui_button_width(ui, options, 0u));
                            if (nk_ui_button_between(ui, PLAYER_UI_ID_TITLE_PLAY_OPTIONS, options,
                                                     NK_UI_BUTTON_NOT_DEFAULT |
                                                         (title->options_enabled ? 0u
                                                                                 : NK_UI_BUTTON_DISABLED),
                                                     title_row_up(&up, &buttons), below)) {
                                result = action(PLAYER_UI_ACTION_OPEN_PLAY_OPTIONS,
                                                model->title_index, PLAYER_UI_PRIMARY_NONE);
                            }
                            if (title->options_enabled) up.last = PLAYER_UI_ID_TITLE_PLAY_OPTIONS;
                        }
                        if (title->enhancement_shown) {
                            /* Keep the old button's wrap when the track is narrower. Down
                               still finds the next line, and Up returns to Enhanced options
                               even when Play mode is closer to the wrapped switch. */
                            float old_width = nk_ui_button_width(ui, label, 0u);
                            float width_needed = nk_ui_toggle_width(ui, label);
                            nk_ui_flow_item(ui, &buttons, width_needed > old_width ? width_needed : old_width);
                            if (nk_ui_toggle_between(ui, PLAYER_UI_ID_TITLE_60FPS, label,
                                                     title->enhancement_on, NK_UI_BUTTON_NOT_DEFAULT |
                                                     (title->enhancement_enabled ? 0u : NK_UI_BUTTON_DISABLED),
                                                     title_row_up(&up, &buttons), 0u)) {
                                result = action(PLAYER_UI_ACTION_TOGGLE_60FPS, model->title_index,
                                                PLAYER_UI_PRIMARY_NONE);
                            }
                            if (title->enhancement_enabled) up.last = PLAYER_UI_ID_TITLE_60FPS;
                        }
                        nk_ui_flow_end(ui, &buttons);
                        /* The 60 FPS switch (word and track) is not as wide as the button it
                           replaced (#4530), so where the row wraps it can start the next line at
                           a window a few pixels from where the button did. Right from the control
                           before it reaches it and Left comes back, on one line or wrapped. */
                        if (title->enhancement_shown &&
                            (title->options_shown || (title->ace_shown && !model->mode_by_play))) {
                            NkUiId before = title->options_shown ? PLAYER_UI_ID_TITLE_PLAY_OPTIONS
                                                                 : PLAYER_UI_ID_TITLE_ACE;
                            nk_ui_focus_beside(ui, before, 0u, PLAYER_UI_ID_TITLE_60FPS);
                            nk_ui_focus_beside(ui, PLAYER_UI_ID_TITLE_60FPS, before, 0u);
                        }
                        above = up.last;
                    }
                    /* What the play mode turns on, then what it did last time, each its own
                       paragraph and each whole: the last session shows nowhere else, the parts
                       list grows with each new part, and the body scrolls (#2245), so the card
                       grows instead of cutting either sentence short. */
                    if (title->ace_shown && title->ace_line != NULL && title->ace_line[0] != '\0') {
                        nk_ui_text_role(ui, TITLE_ID_ACE_TEXT, title->ace_line, NK_UI_TYPE_BODY_S,
                                        theme->paper);
                        if (title->ace_last_session != NULL &&
                            title->ace_last_session[0] != '\0') {
                            nk_ui_text_role(ui, TITLE_ID_ACE_LAST, title->ace_last_session,
                                            NK_UI_TYPE_BODY_S, theme->muted);
                        }
                    }
                }
                if (title->enhancement_shown) {
                    nk_ui_text_role(ui, TITLE_ID_ENH_TEXT,
                                    model->host == NK_HOST_ANDROID
                                        ? NK_UI_STR(TITLE_ENHANCEMENT_60HZ_ANDROID)
                                        : NK_UI_STR(TITLE_ENHANCEMENT_60HZ_DETAIL),
                                    NK_UI_TYPE_BODY_S, theme->paper);
                    if (title->enhancement_problem != NULL &&
                        title->enhancement_problem[0] != '\0') {
                        char line[256];
                        (void)snprintf(line, sizeof(line),
                                       NK_UI_STR(TITLE_ENHANCEMENT_ENABLE_NOTE_FORMAT),
                                       title->enhancement_problem);
                        nk_ui_text_role(ui, TITLE_ID_ENH_PROBLEM, nk_ui_frame_text(ui, line),
                                        NK_UI_TYPE_BODY_S, theme->error);
                    }
                    if (title->enhancement_session) {
                        nk_ui_text_role(ui, TITLE_ID_ENH_SESSION,
                                        NK_UI_STR(TITLE_ENHANCEMENT_SESSION_NOTE),
                                        NK_UI_TYPE_CAPTION, theme->muted);
                    }
                }
                /* A file the player added for this game that does nothing (#4965): the game
                   still starts, so it is a warning, not an error. */
                if (title->package_notice != NULL && title->package_notice[0] != '\0') {
                    nk_ui_text_role(ui, TITLE_ID_PACKAGE_NOTICE, title->package_notice,
                                    NK_UI_TYPE_BODY_S, theme->warning);
                }
                nk_ui_end_container(ui);
            }
            /* Session recording (#4969), by Report a problem, which it is for. Off by default, and
               one start turns it off again. */
            if (model->record_shown &&
                nk_ui_card_begin(ui, TITLE_ID_RECORD_CARD, sizing_grow(), sizing_fit(), NK_UI_SPACE_3)) {
                const float inner = room - 2.0f * NK_UI_SPACE_5;
                NkUiLayout head = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                              NK_UI_SPACE_3);
                char label[64];
                head.align_y = NK_UI_ALIGN_CENTER;
                if (nk_ui_begin_container(ui, TITLE_ID_RECORD_HEAD, &head, NULL)) {
                    nk_ui_eyebrow(ui, TITLE_ID_RECORD_EYEBROW, NK_UI_STR(TITLE_RECORD_HEADING));
                    nk_ui_tag(ui, TITLE_ID_RECORD_TAG, NK_UI_STR(TITLE_ENHANCEMENT_EXPERIMENTAL));
                    nk_ui_end_container(ui);
                }
                if (!model->build_unavailable) {
                    if (nk_ui_toggle_between(ui, PLAYER_UI_ID_TITLE_LEARN, NK_UI_STR(TITLE_LEARN),
                                             model->learning, NK_UI_BUTTON_NOT_DEFAULT |
                                             (model->record_enabled ? 0u : NK_UI_BUTTON_DISABLED),
                                             above, PLAYER_UI_ID_TITLE_RECORD))
                        result = action(PLAYER_UI_ACTION_TOGGLE_LEARN, model->title_index, PLAYER_UI_PRIMARY_NONE);
                    if (model->record_enabled) above = PLAYER_UI_ID_TITLE_LEARN;
                    nk_ui_focus_shows(ui, PLAYER_UI_ID_TITLE_LEARN, TITLE_ID_RECORD_CARD);
                    nk_ui_text_role(ui, TITLE_ID(0x0000EAu), NK_UI_STR(TITLE_LEARN_DETAIL),
                                    NK_UI_TYPE_BODY_S, theme->paper);
                }
                (void)snprintf(label, sizeof(label), NK_UI_STR(TITLE_RECORD_SWITCH_FORMAT),
                               model->record_next ? NK_UI_STR(TITLE_ON) : NK_UI_STR(TITLE_OFF));
                if (nk_ui_toggle_between(ui, PLAYER_UI_ID_TITLE_RECORD, label, model->record_next,
                                         NK_UI_BUTTON_NOT_DEFAULT |
                                             (model->record_enabled ? 0u : NK_UI_BUTTON_DISABLED),
                                         above, title->disc_id && title->disc_id[0]
                                                    ? PLAYER_UI_ID_TITLE_REPORT : 0u)) {
                    result = action(PLAYER_UI_ACTION_TOGGLE_RECORD_NEXT, model->title_index,
                                    PLAYER_UI_PRIMARY_NONE);
                }
                if (model->record_enabled) above = PLAYER_UI_ID_TITLE_RECORD;
                /* Focus on the switch shows what it does and what the last session left. */
                nk_ui_focus_shows(ui, PLAYER_UI_ID_TITLE_RECORD, TITLE_ID_RECORD_CARD);
                nk_ui_text_role(ui, TITLE_ID_RECORD_TEXT,
                                model->missing_features & NK_RUNTIME_RECORD ? NK_UI_STR(GAME_UPDATE_SETTING) :
                                model->record_next ? NK_UI_STR(TITLE_RECORD_ON_DETAIL)
                                                   : NK_UI_STR(TITLE_RECORD_OFF_DETAIL),
                                NK_UI_TYPE_BODY_S, theme->paper);
                if (model->record_space != NULL) {
                    char space[96];
                    (void)snprintf(space, sizeof(space), NK_UI_STR(TITLE_RECORD_SPACE_FORMAT),
                                   model->record_space);
                    nk_ui_text_role(ui, TITLE_ID_RECORD_SPACE, space, NK_UI_TYPE_BODY_S, theme->paper);
                }
                if (model->record_line != NULL) {
                    nk_ui_text_role(ui, TITLE_ID_RECORD_LAST, model->record_line, NK_UI_TYPE_BODY_S,
                                    theme->paper);
                }
                if (model->record_path != NULL) {
                    NkUiTextStyle path = nk_ui_type(NK_UI_TYPE_DATA, theme->muted);
                    path.wrap = true;
                    nk_ui_text(ui, TITLE_ID_RECORD_PATH,
                               nk_ui_text_break_path(ui, model->record_path, &path, inner), &path);
                    nk_ui_text_role(ui, TITLE_ID_RECORD_PRIVATE, NK_UI_STR(TITLE_RECORD_PRIVATE),
                                    NK_UI_TYPE_BODY_S, theme->muted);
                }
                nk_ui_end_container(ui);
            }
            if (nk_ui_card_begin(ui, TITLE_ID_STATUS_CARD, sizing_grow(), sizing_fit(),
                                 NK_UI_SPACE_3)) {
                NkUiLayout head = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                              NK_UI_SPACE_3);
                head.align_y = NK_UI_ALIGN_CENTER;
                if (nk_ui_begin_container(ui, TITLE_ID_STATUS_HEAD, &head, NULL)) {
                    nk_ui_eyebrow(ui, TITLE_ID_STATUS_EYEBROW, NK_UI_STR(TITLE_PACKAGE_HEADING));
                    if (title->package_state == PLAYER_UI_PACKAGE_STARTING ||
                        title->package_state == PLAYER_UI_PACKAGE_RUNNING ||
                        title->package_state == PLAYER_UI_PACKAGE_STOPPING) {
                        /* The header badge says Starting, Running or Ending once; the
                           package card describes the package. */
                        nk_ui_status_pill(ui, TITLE_ID_STATUS_PILL, "\xE2\x97\x8F", NK_UI_STR(TITLE_READY),
                                          theme->ready);
                    } else if (title->library_status != NULL && title->library_status[0] != '\0' &&
                               (title->package_state != PLAYER_UI_PACKAGE_READY ||
                                strcmp(title->library_status, NK_UI_STR(ADAPTER_LIBRARY_READY)) != 0)) {
                        /* An older build can still play. Keep its warning here too. */
                        nk_ui_status_pill(ui, TITLE_ID_STATUS_PILL, title->status_marker,
                                          title->library_status, title->status_rgba);
                    }
                    nk_ui_end_container(ui);
                }
                {
                    /* A starting or running game says so; otherwise the host's
                       reason, or the package state's own sentence. */
                    bool live = title->package_state == PLAYER_UI_PACKAGE_STARTING ||
                                title->package_state == PLAYER_UI_PACKAGE_RUNNING ||
                                title->package_state == PLAYER_UI_PACKAGE_STOPPING;
                    const char *state_text = waiting && installed
                        ? NK_UI_STR(TITLE_PACKAGE_CHECKING) : package_state_text(model);
                    nk_ui_text_role(ui, TITLE_ID_STATUS_DETAIL,
                                    live ? state_text
                                         : safe_text(title->library_status_detail, state_text),
                                    NK_UI_TYPE_BODY_S, theme->muted);
                }
                /* Instructions for supplying a package or decrypted files are
                   only relevant while the package is not ready. */
                if (title->input_note != NULL && title->input_note[0] != '\0' &&
                    (title->package_state == PLAYER_UI_PACKAGE_MISSING ||
                     title->package_state == PLAYER_UI_PACKAGE_CHECKING ||
                     title->package_state == PLAYER_UI_PACKAGE_CHECK_FAILED)) {
                    NkUiLayout note = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(),
                                                  sizing_fit(), 0.0f);
                    NkUiStyle note_style;
                    memset(&note_style, 0, sizeof(note_style));
                    note_style.fill_rgba = theme->surface;
                    note_style.border_rgba = theme->line_strong;
                    note_style.border_width = NK_UI_BORDER_HAIRLINE;
                    note_style.corner_radius = NK_UI_RADIUS_CONTROL;
                    note.padding_top = note.padding_bottom = 10.0f;
                    note.padding_left = note.padding_right = 14.0f;
                    if (nk_ui_begin_container(ui, TITLE_ID_NOTE, &note, &note_style)) {
                        nk_ui_text_role(ui, TITLE_ID_NOTE_TEXT, title->input_note,
                                        NK_UI_TYPE_CAPTION, theme->info);
                        nk_ui_end_container(ui);
                    }
                }
                nk_ui_end_container(ui);
            }
            /* Add to Steam (#2152), which opens its own dialog; Report a
               problem, a link the user's browser opens; and Remove from library
               (#1304), apart from the play actions: it deletes what Nakagawa
               built, so it asks first. A larger text size wraps the row. Add to Steam
               is offered only on a host where it can work (#4002): never on Android,
               where its dialog could only say it is unavailable. */
            bool can_report = title->disc_id != NULL && title->disc_id[0] != '\0';
            bool offer_steam = title->can_add_to_steam && nk_steam_host_supported(model->host);
            if (can_report || title->can_remove || offer_steam) {
                NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                             NK_UI_SPACE_3);
                NkUiFlowRow flow;
                TitleRowUp up = {above, above, 1u};
                if (nk_ui_flow_begin(ui, &flow, TITLE_ID_REMOVE_ROW, &row,
                                     room)) {
                    if (offer_steam) {
                        nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(TITLE_ADD_TO_STEAM), 0u));
                        if (nk_ui_button_between(ui, PLAYER_UI_ID_TITLE_STEAM, NK_UI_STR(TITLE_ADD_TO_STEAM),
                                                 0u, title_row_up(&up, &flow), 0u)) {
                            result = action(PLAYER_UI_ACTION_ADD_TO_STEAM, model->title_index,
                                            PLAYER_UI_PRIMARY_NONE);
                        }
                        up.last = PLAYER_UI_ID_TITLE_STEAM;
                    }
                    if (can_report) {
                        /* Opens the user's browser at once, so lost focus never lands here (#6243). */
                        const uint32_t report_flags = NK_UI_BUTTON_NOT_DEFAULT;
                        nk_ui_flow_item(ui, &flow,
                                        nk_ui_button_width(ui, NK_UI_STR(TITLE_REPORT_PROBLEM),
                                                           report_flags));
                        if (nk_ui_button_between(ui, PLAYER_UI_ID_TITLE_REPORT,
                                                 NK_UI_STR(TITLE_REPORT_PROBLEM), report_flags,
                                                 title_row_up(&up, &flow), 0u)) {
                            result = action(PLAYER_UI_ACTION_REPORT_PROBLEM,
                                            model->title_index, PLAYER_UI_PRIMARY_NONE);
                        }
                        up.last = PLAYER_UI_ID_TITLE_REPORT;
                    }
                    if (title->can_remove) {
                        nk_ui_flow_item(ui, &flow,
                                        nk_ui_button_width(ui, NK_UI_STR(TITLE_REMOVE),
                                                           NK_UI_BUTTON_DANGER));
                        if (nk_ui_button_between(ui, PLAYER_UI_ID_TITLE_REMOVE, NK_UI_STR(TITLE_REMOVE),
                                                 NK_UI_BUTTON_DANGER,
                                                 title_row_up(&up, &flow), 0u)) {
                            result = action(PLAYER_UI_ACTION_REMOVE_TITLE, model->title_index,
                                            PLAYER_UI_PRIMARY_NONE);
                        }
                    }
                    nk_ui_flow_end(ui, &flow);
                }
            }
        }
        nk_ui_end_container(ui);
    }
    sheet_end(ui, &p);
    return result;
}
