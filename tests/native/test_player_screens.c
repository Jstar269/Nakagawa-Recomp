/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#include "player_ui_nk.h"
#include "player_state.h"
#include "nk_ui_text.h"
#include "nk_ui_theme.h"
#include "nk_ui_waves.h"
#include "nk_ui_widgets.h"
#include "scr_shared.h"
#include "player_enhanced_fixture.h"
#include "nk_ui_image.h"
#include "launcher_secret.h"
#include "launcher_themes.h"

#include <ctype.h>
#include <math.h>
#ifdef NK_UI_PSEUDO_LAYOUT_TEST
#include <stdarg.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(NK_UI_SCREEN_CAPTURE)
#include <SDL3/SDL.h>
#include "backend/nk_ui_sdlr.h"
#endif

#define DUMP_CAP 1048576u
#define CASE_DUMP_CAP 131072u
/* Settings > Enhanced's own ids (scr_settings.c): a part's value as a pointer target, a
   category tab and a tab's scrolling list. Its rows have the shared PLAYER_UI_ID_* ids. */
#define ENHANCED_TEST_CHOICE_ID(part, choice) \
    NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x000600u + (uint32_t)(part) * 0x20u + \
             (uint32_t)(choice) * 4u)
#define ENHANCED_TEST_TAB_ID(tab) \
    NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x000500u + (uint32_t)(tab) * 4u)
#define ENHANCED_TEST_LIST_ID(tab) \
    NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x000550u + (uint32_t)(tab))
/* The box around the pinned rows, the tabs and the list, beside the detail panel. */
#define ENHANCED_TEST_LEFT_ID NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x000542u)
/* The picker's scrolling list and its scroll bar (scr_settings.c SET_ID_ONLINE_PLAY_*). */
#define ONLINE_PLAY_TEST_LIST NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x001000u + 0x7E1u)
#define ONLINE_PLAY_TEST_TRACK NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x001000u + 0x7E2u)
/* The own server's row, its note the last line inside it (scr_settings.c). */
#define ONLINE_PLAY_TEST_OWN_CAPTION PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_SERVER
/* The panel round the list (SET_ID_ONLINE_PLAY_BOX). */
#define ONLINE_PLAY_TEST_PANEL NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x001000u + 0x7E3u)

static int failures;
static const uint8_t k_test_glyph_pixel = 0xFFu;

typedef char player_screens_enhanced_rows_fit[
    PLAYER_PART_COUNT <= PLAYER_UI_ENHANCED_ROWS ? 1 : -1];
typedef struct {
    int part;
    PlayerUiEnhancedGroup group;
} EnhancedLayoutFixture;
#define ENHANCED_LAYOUT_FIXTURE_ENTRY(part, group) {part, group},
static const EnhancedLayoutFixture k_enhanced_layout_fixture[] = {
    PLAYER_UI_ENHANCED_LAYOUT(ENHANCED_LAYOUT_FIXTURE_ENTRY)
};
#undef ENHANCED_LAYOUT_FIXTURE_ENTRY
typedef char player_screens_enhanced_layout_complete[
    sizeof(k_enhanced_layout_fixture) / sizeof(k_enhanced_layout_fixture[0]) == PLAYER_PART_COUNT
        ? 1 : -1];

/* The longest render notice (#2151): player_render_effects_text with every effect named;
   test_player_state.c checks the player writes exactly this. */
static const char k_render_effects_all[] =
    "Some of this game's drawing is done in software because the GPU renderer cannot draw "
    "it: stencil effects, colour-test effects, logic operations, partial colour writes, "
    "pictures drawn in main memory, wide frame buffers, mipmapped textures, lines and "
    "points. The game may run slower.";

/* Each part's words, as player_state.c's k_enhanced_parts gives them. */
static const char *const k_enhanced_af_labels[] = {"16x", "8x", "4x", "2x", "Off"};
static const char *const k_enhanced_switch_labels[] = {"On", "Off"};
static const char *const k_enhanced_upscale_labels[] = {"FSR 1", "Off"};
static const char *const k_enhanced_tess_labels[] = {"2x", "3x", "4x", "Off"};
/* Each part's words by part id. A part added to player_state.h has none (count 0) until it
   is listed here: the screen builder then gives its row no words, never another part's, and
   fails the check that names it. */
typedef struct {
    const char *const *labels;
    int count;
} EnhancedWords;
static const char *const k_enhanced_ssaa_labels[] = {"2x", "4x", "4x anyway", "Off"};
static const char *const k_enhanced_texscale_labels[] = {"2x", "3x", "4x", "5x", "6x", "Off"};
enum { AUTO_LOAD_CHOICE, ACE_WAITS_CHOICE, LOAD_OFF_CHOICE };
static const char *const k_enhanced_load_labels[] = {
    NK_UI_STR(ADAPTER_LOADING_AUTOMATIC), NK_UI_STR(ADAPTER_LOADING_SHORT_WAITS),
    NK_UI_STR(SETTINGS_OFF)
};
#define ENHANCED_WORDS(words) {(words), (int)(sizeof(words) / sizeof((words)[0]))}
static const EnhancedWords k_enhanced_words[PLAYER_PART_COUNT] = {
    [PLAYER_PART_FILTERING] = ENHANCED_WORDS(k_enhanced_af_labels),
    [PLAYER_PART_TEXT] = ENHANCED_WORDS(k_enhanced_switch_labels),
    [PLAYER_PART_READOUT] = ENHANCED_WORDS(k_enhanced_switch_labels),
    [PLAYER_PART_NOTICE] = ENHANCED_WORDS(k_enhanced_switch_labels),
    [PLAYER_PART_WIDE] = ENHANCED_WORDS(k_enhanced_switch_labels),
    [PLAYER_PART_SMOOTH] = ENHANCED_WORDS(k_enhanced_switch_labels),
    [PLAYER_PART_SAS] = ENHANCED_WORDS(k_enhanced_switch_labels),
    [PLAYER_PART_TESS] = ENHANCED_WORDS(k_enhanced_tess_labels),
    [PLAYER_PART_CULL] = ENHANCED_WORDS(k_enhanced_switch_labels),
    [PLAYER_PART_UPSCALE] = ENHANCED_WORDS(k_enhanced_upscale_labels),
    [PLAYER_PART_STICK] = ENHANCED_WORDS(k_enhanced_switch_labels),
    [PLAYER_PART_LOAD] = ENHANCED_WORDS(k_enhanced_load_labels),
    [PLAYER_PART_TWIN] = ENHANCED_WORDS(k_enhanced_switch_labels),
    [PLAYER_PART_SSAA] = ENHANCED_WORDS(k_enhanced_ssaa_labels),
    [PLAYER_PART_MIPS] = ENHANCED_WORDS(k_enhanced_switch_labels),
    [PLAYER_PART_TEXPACK] = ENHANCED_WORDS(k_enhanced_switch_labels),
    [PLAYER_PART_PAD] = ENHANCED_WORDS(k_enhanced_switch_labels),
    [PLAYER_PART_SHADOW] = ENHANCED_WORDS(k_enhanced_switch_labels),
    [PLAYER_PART_PEAK] = ENHANCED_WORDS(k_enhanced_switch_labels),
    [PLAYER_PART_TEXSCALE] = ENHANCED_WORDS(k_enhanced_texscale_labels),
    [PLAYER_PART_SMART2D] = ENHANCED_WORDS(k_enhanced_switch_labels),
    [PLAYER_PART_DEPTH] = ENHANCED_WORDS(k_enhanced_switch_labels)};
#undef ENHANCED_WORDS
/* The most words any part has, for the stays-put test's steps. */
enum { ENHANCED_MAX_WORDS = 6 };
static const char *const k_enhanced_library_modes[] = {
    NK_UI_STR(ADAPTER_MODE_AUTHENTIC), NK_UI_STR(ADAPTER_MODE_ENHANCED)
};
static const char k_enhanced_smooth_at_60[] = NK_UI_STR(ADAPTER_SMOOTH_AT_60);
/* What the Settings > Enhanced case shows instead of the fixture: a part's value (NULL
   keeps the fixture's) and the play mode's position in the stepper (-1 keeps the case's). */
static const char *g_enhanced_value[PLAYER_PART_COUNT];
static int g_enhanced_mode_index = -1;
/* A game's page: its name and how many play modes its row steps (NULL and 0 keep the case's
   "Test Game" and four; three is a game with no package of its own). */
static const char *g_enhanced_title_name;
static int g_enhanced_mode_count;
static int g_enhanced_tab;
static int g_enhanced_tab_chosen = -1; /* the tab the page last handed back */
static NkUiId g_enhanced_focus_id;
/* A graphics preset's note for Settings > Enhanced (NULL: Medium, with no note set). */
static const char *g_enhanced_preset_note;
/* A part's sentence instead of the fixture's (NULL keeps it): Supersampling's warning. */
static const char *g_enhanced_sentence[PLAYER_PART_COUNT];
/* A part's name instead of the fixture's, and what a game's Texture pack folder row shows
   instead of "None" (NULL keeps them): the detail panel's stress cases. */
static const char *g_enhanced_name[PLAYER_PART_COUNT];
static const char *g_enhanced_texpack_value;
/* A part's words instead of the fixture's (NULL keeps them): a row with more values than the
   page has value boxes for. */
static const char *const *g_enhanced_labels[PLAYER_PART_COUNT];
static int g_enhanced_label_count[PLAYER_PART_COUNT];

#define CHECK(condition, message) do { \
    if (!(condition)) { \
        fprintf(stderr, "FAIL: %s (%s:%d)\n", message, __FILE__, __LINE__); \
        ++failures; \
    } \
} while (0)

/* Every frame these tests draw is checked for an id two elements share (the id
   scheme in nk_ui.h): Clay reports each as DUPLICATE_ID, laying the second out
   empty, and the run fails naming it. */
static void fail_on_duplicate_id(void *user, const NkUiLayoutError *error) {
    (void)user;
    if (strcmp(error->kind, "DUPLICATE_ID") != 0) return;
    fprintf(stderr, "FAIL: two elements share an id in one frame: %.*s\n",
            (int)(error->text_length > 300u ? 300u : error->text_length), error->text);
    ++failures;
}

/* The frame a test ended last, and whether it succeeded. A failed frame (a container
   left open, a full text arena) still leaves part of its draw list, and a dump cut at
   its buffer's end loses its tail: "X is absent" checks on either would pass because
   the text was dropped, so dump_frame fails the run on both. */
static const NkUi *g_ended_ui;
static bool g_ended_ok;

static const NkUiDrawList *end_frame(NkUi *ui) {
    const NkUiDrawList *draw = nk_ui_end(ui);
    g_ended_ui = ui;
    g_ended_ok = draw != NULL;
    return draw;
}

static size_t dump_frame_at(const NkUi *ui, char *dump, size_t cap, int line) {
    size_t used = nk_ui_dump(ui, dump, cap);
    if (ui != g_ended_ui || !g_ended_ok) {
        fprintf(stderr, "FAIL: the frame dumped here failed (%s:%d)\n", __FILE__, line);
        ++failures;
    }
    if (used >= cap) {
        fprintf(stderr, "FAIL: the dump is cut at %zu bytes (%s:%d)\n", cap, __FILE__, line);
        ++failures;
    }
    return used;
}
#define dump_frame(ui, dump, cap) dump_frame_at((ui), (dump), (cap), __LINE__)

static NkUi *screen_ui_create(NkUiConfig *config) {
    if (config->report_error == NULL) config->report_error = fail_on_duplicate_id;
    return nk_ui_create(config);
}

static bool screen_test_raster(void *user, int font, int px, uint32_t glyph,
                               NkUiGlyphBitmap *out) {
    (void)user;
    (void)font;
    (void)glyph;
    if (out == NULL || px <= 0) return false;
    memset(out, 0, sizeof(*out));
    out->pixels = &k_test_glyph_pixel;
    out->width = 1;
    out->height = 1;
    out->pitch = 1;
    out->bearing_y = 1;
    out->advance_x = (float)px * 0.5f;
    return true;
}

static NkUiTextBackend screen_test_text_backend(void) {
    NkUiTextBackend backend = nk_ui_text_fixed();
    backend.raster = screen_test_raster;
    return backend;
}

typedef struct {
    NkUiTextBackend inner;
    size_t measure_calls;
} ScreenCountingTextBackend;

static NkUiTextSize screen_counting_measure(void *user, int font, int px,
                                            const char *s, size_t n) {
    ScreenCountingTextBackend *ctx = (ScreenCountingTextBackend *)user;
    ctx->measure_calls++;
    return ctx->inner.measure(ctx->inner.user, font, px, s, n);
}

static void set_test_viewport(NkUi *ui, int width, int height) {
    NkUiViewport viewport = {width, height, 1.0f, 100, 100, 0.0f, 0.0f};
    nk_ui_set_viewport(ui, &viewport);
}

/* The goldens are stills drawn at a clock that never moves, where a
   transition would stay at its first frame: their contexts cut motion, as
   Reduce motion does. test_nk_ui_core covers the motion itself. */
static void set_still_prefs(NkUi *ui, NkUiPromptStyle style) {
    NkUiPrefs prefs;
    memset(&prefs, 0, sizeof(prefs));
    prefs.prompt_style = style;
    prefs.reduce_motion = true;
    nk_ui_set_prefs(ui, &prefs);
}

static const PlayerUiTitle k_titles[] = {
    {"Synthetic Showcase Scene", "TEST00007", "Ready", "",
     "Showcase profile-zero acceptance remains open.", "", NULL, "",
     "", "", "PLAY", "●", 0x2DD4BFFFu, PLAYER_UI_PRIMARY_PLAY, true, true,
     NK_UI_ART_SHOWCASE_SCENE, NULL, NULL, NULL, PLAYER_UI_PACKAGE_READY,
     PLAYER_UI_TIER_PLAYABLE, false, false, false, false, false, false, false, "",
     false, NULL, false, false, NULL, NULL, NULL, false, false, NULL, false, false, false, false,
     NULL, NULL, false, false, 0ul, 0ul, false},
    {"Synthetic Showcase Breakout", "TEST00008", "Needs setup", "",
     "Showcase profile-zero acceptance remains open.", "", NULL, "",
     "", "", "BUILD PACKAGE", "▲", 0xDBB024FFu, PLAYER_UI_PRIMARY_BUILD, true, true,
     NK_UI_ART_SHOWCASE_BREAKOUT, NULL, NULL, NULL, PLAYER_UI_PACKAGE_MISSING,
     PLAYER_UI_TIER_PLAYABLE, false, false, false, false, false, false, false, "",
     false, NULL, false, false, NULL, NULL, NULL, false, false, NULL, false, false, false, false,
     NULL, NULL, false, false, 0ul, 0ul, false},
    {"Synthetic Experimental Fixture", "TEST00006", "Experimental", "",
     "Source-owned compatibility fixture.", "", NULL, "", "", "",
     "RETRY PACKAGE CHECK", "◆", 0xC29AF4FFu,
     PLAYER_UI_PRIMARY_RETRY_PACKAGE_CHECK, true, true,
     0u, NULL, NULL, NULL, PLAYER_UI_PACKAGE_MISSING,
     PLAYER_UI_TIER_NONE, true, false, false, false, false, false, false, "",
     false, NULL, false, false, NULL, NULL, NULL, false, false, NULL, false, false, false, false,
     NULL, NULL, false, false, 0ul, 0ul, false},
    {"Synthetic Untested Fixture", "TEST00005", "Untested", "",
     "No compatibility record exists.", "", NULL, "", "", "",
     "BUILD PACKAGE", "?", 0x9AA4B2FFu, PLAYER_UI_PRIMARY_BUILD, true, true,
     0u, NULL, NULL, NULL, PLAYER_UI_PACKAGE_MISSING,
     PLAYER_UI_TIER_NONE, true, false, false, false, false, false, false, "",
     false, NULL, false, false, NULL, NULL, NULL, false, false, NULL, false, false, false, false,
     NULL, NULL, false, false, 0ul, 0ul, false},
    {"Synthetic Phase Five", "TEST00004", "Needs setup", "",
     "Player launch stops at the package boundary.", "", NULL, "",
     "", "", "BUILD PACKAGE", "▲", 0xDBB024FFu, PLAYER_UI_PRIMARY_BUILD, true, true,
     0u, NULL, NULL, NULL, PLAYER_UI_PACKAGE_MISSING,
     PLAYER_UI_TIER_WONT_BOOT, true, false, false, false, false, false, false, "",
     false, NULL, false, false, NULL, NULL, NULL, false, false, NULL, false, false, false, false,
     NULL, NULL, false, false, 0ul, 0ul, false},
    {"Synthetic Title Two", "TEST00002", "Needs setup", "",
     "Source-owned runtime fixture.", "", NULL, "", "", "",
     "BUILD PACKAGE", "▲", 0xDBB024FFu, PLAYER_UI_PRIMARY_BUILD, true, true,
     0u, NULL, NULL, NULL, PLAYER_UI_PACKAGE_MISSING,
     PLAYER_UI_TIER_PERFECT, true, false, false, false, false, false, false, "",
     false, NULL, false, false, NULL, NULL, NULL, false, false, NULL, false, false, false, false,
     NULL, NULL, false, false, 0ul, 0ul, false},
    {"Synthetic Profile", "TEST00001", "Ready", "",
     "Source-owned runtime fixture.", "", NULL, "", "", "",
     "PLAY", "●", 0x2DD4BFFFu, PLAYER_UI_PRIMARY_PLAY, true, true,
     0u, NULL, NULL, NULL, PLAYER_UI_PACKAGE_READY,
     PLAYER_UI_TIER_PERFECT, true, false, false, false, false, false, false, "",
     false, NULL, false, false, NULL, NULL, NULL, false, false, NULL, false, false, false, false,
     NULL, NULL, false, false, 0ul, 0ul, false}
};

/* A library with the demos that come with Nakagawa among the user's games, in
   the order the player keeps them: demos at 0 and 2, games at 1 and 3. */
static const PlayerUiTitle k_demo_titles[] = {
    {"Synthetic Breakout Demo", "TEST00008", "Ready", "",
     "Plays a synthetic game with sound.", "", NULL, "", "", "",
     "PLAY", "●", 0x2DD4BFFFu, PLAYER_UI_PRIMARY_PLAY, true, true,
     NK_UI_ART_SHOWCASE_BREAKOUT, "Showcase demo", NULL, NULL, PLAYER_UI_PACKAGE_READY,
     PLAYER_UI_TIER_PLAYABLE, false, true, false, false, false, false, false, "",
     false, NULL, false, false, NULL, NULL, NULL, false, false, NULL, false, false, false, false,
     NULL, NULL, false, false, 0ul, 0ul, false},
    {"Synthetic Title Two", "TEST00002", "Needs setup", "",
     "Source-owned runtime fixture.", "", NULL, "", "", "",
     "BUILD PACKAGE", "▲", 0xDBB024FFu, PLAYER_UI_PRIMARY_BUILD, true, true,
     0u, NULL, NULL, NULL, PLAYER_UI_PACKAGE_MISSING,
     PLAYER_UI_TIER_PERFECT, true, false, false, false, false, false, false, "",
     false, NULL, false, false, NULL, NULL, NULL, false, false, NULL, false, false, false, false,
     NULL, NULL, false, false, 0ul, 0ul, false},
    {"Synthetic Scene Demo", "TEST00007", "Ready", "",
     "Shows a synthetic cube with sound.", "", NULL, "", "", "",
     "PLAY", "●", 0x2DD4BFFFu, PLAYER_UI_PRIMARY_PLAY, true, true,
     NK_UI_ART_SHOWCASE_SCENE, "Showcase demo", NULL, NULL, PLAYER_UI_PACKAGE_READY,
     PLAYER_UI_TIER_PLAYABLE, false, true, false, false, false, false, false, "",
     false, NULL, false, false, NULL, NULL, NULL, false, false, NULL, false, false, false, false,
     NULL, NULL, false, false, 0ul, 0ul, false},
    {"Synthetic Profile", "TEST00001", "Ready", "",
     "Source-owned runtime fixture.", "", NULL, "", "", "",
     "PLAY", "●", 0x2DD4BFFFu, PLAYER_UI_PRIMARY_PLAY, true, true,
     0u, NULL, NULL, NULL, PLAYER_UI_PACKAGE_READY,
     PLAYER_UI_TIER_PERFECT, true, false, false, false, false, false, false, "",
     false, NULL, false, false, NULL, NULL, NULL, false, false, NULL, false, false, false, false,
     NULL, NULL, false, false, 0ul, 0ul, false}
};

/* The demos alone: a first start with nothing added yet. */
static const PlayerUiTitle k_demo_only_titles[] = {
    {"Synthetic Breakout Demo", "TEST00008", "Ready", "",
     "Plays a synthetic game with sound.", "", NULL, "", "", "",
     "PLAY", "●", 0x2DD4BFFFu, PLAYER_UI_PRIMARY_PLAY, true, true,
     NK_UI_ART_SHOWCASE_BREAKOUT, "Showcase demo", NULL, NULL, PLAYER_UI_PACKAGE_READY,
     PLAYER_UI_TIER_PLAYABLE, false, true, false, false, false, false, false, "",
     false, NULL, false, false, NULL, NULL, NULL, false, false, NULL, false, false, false, false,
     NULL, NULL, false, false, 0ul, 0ul, false},
    {"Synthetic Scene Demo", "TEST00007", "Ready", "",
     "Shows a synthetic cube with sound.", "", NULL, "", "", "",
     "PLAY", "●", 0x2DD4BFFFu, PLAYER_UI_PRIMARY_PLAY, true, true,
     NK_UI_ART_SHOWCASE_SCENE, "Showcase demo", NULL, NULL, PLAYER_UI_PACKAGE_READY,
     PLAYER_UI_TIER_PLAYABLE, false, true, false, false, false, false, false, "",
     false, NULL, false, false, NULL, NULL, NULL, false, false, NULL, false, false, false, false,
     NULL, NULL, false, false, 0ul, 0ul, false}
};

/* What-to-expect cards: a player tier with plain words, with known issues, the
   developer view's category, and the screen's own fallback with no tier. */
static const struct {
    PlayerUiTier tier;
    const char *expect;
    const char *known_issues;
    const char *category;
} k_compatibility_cases[] = {
    {PLAYER_UI_TIER_PERFECT, "Plays a full synthetic match.", "", NULL},
    {PLAYER_UI_TIER_PLAYABLE, "Plays a full synthetic match.",
     "Known issues: low frame rate, sound drops out, and movies show black.", NULL},
    {PLAYER_UI_TIER_TITLE_SCREEN, "Plays a full synthetic match.", "",
     "Boots to a named boundary"},
    {PLAYER_UI_TIER_IN_GAME, "Plays a synthetic stage.", "", NULL},
    {PLAYER_UI_TIER_MENU, "Reaches the synthetic menu.", "", NULL},
    {PLAYER_UI_TIER_WONT_BOOT, "Does not start yet.", "", NULL},
    {PLAYER_UI_TIER_NONE, NULL, NULL, NULL}
};

/* Synthetic flow states: a build, the build tool download, an error. */
static const PlayerUiPrereqItem k_prereqs[] = {
    {"synthetic-compiler", "1.0", "example.invalid", "MIT", 52428800ull},
    {"synthetic-runtime", "2.1", "example.invalid", "BSD-3-Clause", 1048576ull},
    {"synthetic-headers", "0.9", "example.invalid", "NOASSERTION", 4096ull}
};

typedef enum { FLOW_NONE = 0, FLOW_BUILD, FLOW_BUILT, FLOW_BUILD_PARTS, FLOW_CONSENT,
               FLOW_PROGRESS, FLOW_CANCEL_BUILD, FLOW_CANCEL_DOWNLOAD,
               FLOW_ERROR, FLOW_ERROR_LONG, FLOW_ERROR_REASON_591,
               FLOW_ERROR_REASON_2047, FLOW_WIZ_WELCOME, FLOW_WIZ_CHOOSE,
               FLOW_WIZ_BAD_DISC, FLOW_WIZ_CHOSEN,
               FLOW_WIZ_COPYING, FLOW_WIZ_VERIFY, FLOW_WIZ_EXPERIMENTAL, FLOW_WIZ_FONTS,
               FLOW_WIZ_READY, FLOW_WIZ_STAGED, FLOW_WIZ_OPTIONS, FLOW_WIZ_OPTIONS_ON, FLOW_WIZ_BLOCKED,
               FLOW_WIZ_COPY_FAILED, FLOW_WIZ_GUIDED, FLOW_ERROR_STOP, FLOW_ERROR_CRASH,
               FLOW_DISC_CHECKING, FLOW_DISC_SUPPORTED,
               FLOW_DISC_UNTESTED, FLOW_DISC_FONTS, FLOW_DISC_IMPORTED, FLOW_DISC_BLOCKED, FLOW_DISC_UNSUPPORTED,
               FLOW_DISC_GUIDED, FLOW_SETTINGS, FLOW_SETTINGS_ONLINE, FLOW_SETTINGS_ONLINE_ON,
               FLOW_SETTINGS_ONLINE_PLAY, FLOW_SETTINGS_ONLINE_PLAY_CARD,
               FLOW_SETTINGS_ONLINE_PLAY_SERVERS,
               /* RetroAchievements (#1316): its consent card and its sign-in form. */
               FLOW_SETTINGS_ACHIEVEMENTS_CARD, FLOW_SETTINGS_ACHIEVEMENTS_SIGN_IN,
               FLOW_SETTINGS_ONLINE_DISCORD_ON, FLOW_SETTINGS_ONLINE_NO_DISCORD,
               FLOW_SETTINGS_NOTICES,
               FLOW_SETTINGS_REMOVE, FLOW_SETTINGS_BUILD_CACHE, FLOW_SETTINGS_FONTS,
               /* PSP fonts on Android (#4031). */
               FLOW_SETTINGS_FONTS_DEVICE,
               FLOW_SETTINGS_UPDATES, FLOW_SETTINGS_UPDATE_FAILED,
               FLOW_SETTINGS_UPDATE_NO_KEY, FLOW_SETTINGS_UPDATE_REFUSED,
               FLOW_SETTINGS_ACCESSIBILITY, FLOW_SETTINGS_ACE, FLOW_SETTINGS_ACE_OFF,
               FLOW_SETTINGS_ACE_TITLE,
               FLOW_SETTINGS_REPORT, FLOW_SETTINGS_REPORT_NO_PYTHON, FLOW_SETTINGS_REFRESH,
               FLOW_SETTINGS_PRESET,
               FLOW_CONTROLLER,
               FLOW_CONTROLLER_GAME, FLOW_CONTROLLER_KEYS,
               FLOW_CALIBRATE_REST, FLOW_CALIBRATE_EXTREMES, FLOW_CALIBRATE_RESULT,
               FLOW_DEVLOG, FLOW_DEVLOG_EMPTY,
               /* Whole pages for the window-fit sweep only. */
               FLOW_PAGE_LIBRARY, FLOW_PAGE_LIBRARY_FIND, FLOW_PAGE_TITLE, FLOW_PAGE_ABOUT,
               FLOW_PAGE_REMOVE,
               FLOW_PAGE_STOP, FLOW_PAGE_TITLE_ACE, FLOW_PAGE_TITLE_ENHANCED,
               FLOW_PAGE_TITLE_AUTHENTIC, FLOW_PAGE_TITLE_RENDER,
               FLOW_PAGE_TITLE_RENDER_EFFECTS, FLOW_PAGE_TITLE_FONT_NOTE,
               FLOW_PAGE_SAVES, FLOW_PAGE_SAVES_RESTORE, FLOW_PAGE_SAVES_REPLACE,
               FLOW_PAGE_TITLE_STEAM, FLOW_PAGE_STEAM, FLOW_PAGE_STEAM_ACCOUNTS,
               FLOW_PAGE_STEAM_BLOCKED, FLOW_PAGE_TITLE_TALL,
               /* Build for Android (#3956): the title page's button, the dialog before an
                  APK is chosen, building, the result card, a failure and the NDK screen. */
               FLOW_PAGE_TITLE_ANDROID, FLOW_PAGE_ANDROID, FLOW_PAGE_ANDROID_BUILDING,
               FLOW_PAGE_ANDROID_READY, FLOW_PAGE_ANDROID_FAILED, FLOW_PAGE_ANDROID_NDK,
               FLOW_PAGE_QUEUE, FLOW_PAGE_QUEUE_PAUSED, FLOW_PAGE_QUEUE_HELD,
               FLOW_PAGE_QUEUE_TOOLS_CANCELLED,
               FLOW_PAGE_CHEATS, FLOW_PAGE_CHEATS_OFF, FLOW_PAGE_CHEATS_NONE,
               FLOW_PAGE_TITLE_LONGEST_AUTHENTIC, FLOW_PAGE_TITLE_LONGEST_ENHANCED,
               FLOW_PAGE_TITLE_LONGEST_ACE,
               FLOW_CONSENT_FULL,
               /* The offer to download installed build tools again that were found
                  incomplete (#4477). */
               FLOW_CONSENT_REPAIR, FLOW_NICKNAME_FIRST, FLOW_NICKNAME_FULL,
               FLOW_NICKNAME_REFUSED,
               /* RetroAchievements' password editor with a password typed (#1316). */
               FLOW_RA_PASSWORD,
               /* Mouse aiming (#1791): its settings off and at their defaults, on with the
                  widest value every row can show, and the keyboard keys with aiming on. */
                FLOW_CONTROLLER_AIM, FLOW_CONTROLLER_AIM_ON, FLOW_CONTROLLER_KEYS_AIM_ON,
#ifdef NK_UI_PSEUDO_LAYOUT_TEST
               FLOW_PAGE_LOVE_ALL,
#endif
               FLOW_COUNT,
               /* Not a screen: the build card with a container left open, so its frame
                  fails (nk_ui_end returns NULL) after drawing most of the card. Kept past
                  FLOW_COUNT so no sweep draws it. */
               FLOW_FAILED_FRAME,
               /* A game's page listing the largest set the player keeps (256 rows, #1316),
                  checked by its own test rather than by every sweep. */
               FLOW_PAGE_TITLE_ACH_256,
               FLOW_PAGE_TITLE_INBOX } FlowCase;

/* Which notice state FLOW_PAGE_TITLE_INBOX draws (0: the steps; 1 to 7: the others). */
static int g_inbox_case = 0;
#define INBOX_CASES 8

static NkHostKind g_notices_host = NK_HOST_WINDOWS;
/* The window size the game-found and Settings cases lay out for. */
static float g_flow_width = 1280.0f;
static float g_flow_height = 800.0f;
/* The text size flow_case_layout lays a case out at (NkUiViewport.text_size_pct). */
static int g_flow_text_size_pct = 100;
/* Settings > Build tools and cache while its three sizes are being measured. */
static bool g_storage_measuring;
#ifdef NK_UI_PSEUDO_LAYOUT_TEST
/* Count formatting events from the second frame, after layout and focus settle. */
static bool g_pseudo_report_frame;
static bool g_pseudo_report_text;
#endif
/* A player's own server for the Online play page and card (#1139), or NULL for socom.cc. */
static const char *g_online_play_host = NULL;
/* The picker's PPSSPP list is its shipped copy (the download unavailable). */
static bool g_online_play_list_shipped = false;
/* What the card's server reads as, where a case names its own (the player's model reads it
   with nk_adhoc_relay_parse_server, unit-tested in test_nk_adhoc_relay.c). */
static const char *g_online_play_card_host = NULL;
/* RetroAchievements' sign-in form (#1316): empty instead of filled in. */
static bool g_ra_form_empty = false;
/* The Online play card's page shows Local play's card (#4085), with this line, or none. */
static const char *g_local_play_card_line = NULL;
static void test_achievements_card_and_sign_in(void);
static unsigned g_online_play_card_ports[2] = {0u, 0u};
/* The server editor with a refused Done, and why (FLOW_NICKNAME_REFUSED). */
static const char *g_server_refused_reason = NULL;
/* The notice on Settings > Build tools and cache, or NULL for the shared-library one. */
static const char *g_build_cache_notice = NULL;
/* The notice New console ID leaves on the Online play page (#1139), or NULL for none. */
static const char *g_online_play_note = NULL;
/* The server picker with Online play off (#1139): no list, and its line saying so. */
static bool g_online_play_picker_off = false;

/* The check rows player_state.c gives a disc, in its words (#1302). */
static const PlayerUiCheckRow k_disc_rows_ready[] = {
    {"Ready", "Game program", "Found the game's program.", 0x2DD4BFFFu},
    {"Ready", "Game modules", "Found the game's other program files.", 0x2DD4BFFFu},
    {"Not built yet", "Game build",
     "Not built yet. After you add the game, build it from the Library.", 0xDBB024FFu},
    {"Checked later", "Game data", "Nakagawa checks the game's files again after you build it.",
     0xDBB024FFu},
    {"Ready", "Fonts", "PSP system fonts found.", 0x2DD4BFFFu},
    {"Ready", "Sound", "Sound plays through your default audio device. With no device, the "
     "game runs silently.", 0x2DD4BFFFu}
};

static const PlayerUiCheckRow k_disc_rows_fonts[] = {
    {"Ready", "Game program", "Found the game's program.", 0x2DD4BFFFu},
    {"Ready", "Game modules", "Found the game's other program files.", 0x2DD4BFFFu},
    {"Not built yet", "Game build",
     "Not built yet. After you add the game, build it from the Library.", 0xDBB024FFu},
    {"Checked later", "Game data", "Nakagawa checks the game's files again after you build it.",
     0xDBB024FFu},
    {"Some missing", "Fonts", "Some PSP system fonts were not found, so some text may look "
     "different. You can import your own fonts in Settings, PSP fonts.", 0xDBB024FFu},
    {"Ready", "Sound", "Sound plays through your default audio device. With no device, the "
     "game runs silently.", 0x2DD4BFFFu}
};

/* #308: the files an encrypted disc still needs, as player_ui_nk.c passes them:
   two still needed and one copy to replace, with a long folder. */
static const char k_guide_folder[] =
    "D:/Synthetic Players/Long User Name/Nakagawa Recomp/data/runtime/titles/TEST00007/decrypted";

static PlayerUiInputGuide guide_fixture(void) {
    PlayerUiInputGuide guide;
    memset(&guide, 0, sizeof(guide));
    guide.files[0] = (PlayerUiInputFile){"EBOOT.elf", "PSP_GAME/SYSDIR/EBOOT.BIN", false};
    guide.files[1] = (PlayerUiInputFile){"lib00.prx", "PSP_GAME/USRDIR/module/lib00.prx", false};
    guide.files[2] = (PlayerUiInputFile){"lib01.prx", "PSP_GAME/USRDIR/module/lib01.prx", true};
    guide.file_count = 3u;
    guide.summary = "0 of 3 encrypted files ready";
    guide.folder = k_guide_folder;
    return guide;
}

static PlayerUiAction draw_disc_case(NkUi *ui, FlowCase which) {
    PlayerUiDiscModel disc;
    const PlayerUiCheckRow *rows = k_disc_rows_ready;
    size_t count = sizeof(k_disc_rows_ready) / sizeof(k_disc_rows_ready[0]);
    memset(&disc, 0, sizeof(disc));
    disc.title_name = "Synthetic Showcase Scene";
    disc.disc_id = "TEST00007";
    disc.iso_path = "C:/synthetic/Showcase/TEST00007.iso";
    disc.logical_width = g_flow_width;
    disc.logical_height = g_flow_height;
    switch (which) {
        case FLOW_DISC_CHECKING: disc.kind = PLAYER_UI_DISC_CHECKING; count = 0u; break;
        case FLOW_DISC_SUPPORTED:
            disc.kind = PLAYER_UI_DISC_SUPPORTED;
            disc.disc_id = "TEST00001";
            break;
        case FLOW_DISC_UNTESTED: disc.kind = PLAYER_UI_DISC_UNTESTED; break;
        case FLOW_DISC_FONTS:
        case FLOW_DISC_IMPORTED:
            if (which == FLOW_DISC_IMPORTED) {
                disc.copied = true;
                disc.build_unavailable = true;
                memcpy(disc.copy_size, "1.77 GB", sizeof("1.77 GB"));
            }
            disc.kind = PLAYER_UI_DISC_SUPPORTED;
            disc.disc_id = "TEST00001";
            rows = k_disc_rows_fonts;
            count = sizeof(k_disc_rows_fonts) / sizeof(k_disc_rows_fonts[0]);
            disc.fonts_hint = true; /* #4031: the fonts row is not Ready */
            break;
        case FLOW_DISC_BLOCKED:
            disc.kind = PLAYER_UI_DISC_BLOCKED;
            disc.fonts_hint = true; /* its fonts row is not Ready either, but nothing is added */
            disc.reason = "Nakagawa couldn't decrypt the game's program: it uses an encryption "
                          "Nakagawa doesn't cover yet. You can put a decrypted EBOOT.elf from your own copy in "
                          "D:/Synthetic Players/Long User Name/Nakagawa Recomp/data/runtime/"
                          "titles/TEST00007/decrypted. Then open the disc again.";
            /* The checks after the program's: what the player shows for one. */
            count = 4u;
            rows = k_disc_rows_fonts + 2u;
            break;
        case FLOW_DISC_GUIDED:
            /* #308: the same encrypted disc, with the files it needs listed. */
            disc.kind = PLAYER_UI_DISC_BLOCKED;
            disc.reason = "Nakagawa couldn't decrypt the game's program. "
                          "Put a decrypted EBOOT.elf from your own copy in the folder. "
                          "Then open the disc again.";
            disc.input_guide = guide_fixture();
            count = 4u;
            rows = k_disc_rows_fonts + 2u;
            break;
        case FLOW_DISC_UNSUPPORTED:
        default:
            disc.kind = PLAYER_UI_DISC_UNSUPPORTED;
            disc.disc_id = "ULES99999";
            disc.title_name = NULL;
            disc.profile_details = "Synthetic profile refusal: shown as data.";
            count = 0u;
            break;
    }
    for (size_t i = 0u; i < count && i < PLAYER_UI_DISC_CHECKS; ++i) disc.checks[i] = rows[i];
    disc.check_count = count;
    return player_ui_screen_disc(ui, &disc);
}

static const char *const k_font_lines[18];
static bool g_fonts_missing;
static const char k_no_fonts_summary[] =
    "None of the 18 PSP fonts is your PSP's original yet, so games show a stand-in that looks different.";

static const char *font_line(size_t i) {
    if (g_fonts_missing && i == 0u)
        return "Japanese: missing. Import a font from your PSP or install the project font.";
    if (g_fonts_missing && i == 17u)
        return "Korean: missing. Import a font from your PSP or install the project font.";
    return k_font_lines[i];
}

static const char *const k_settings_tools[] = {
    "synthetic-compiler 14.2 \xC2\xB7 GPL-3.0-or-later",
    "synthetic-headers 0.9 \xC2\xB7 licence not yet reviewed"
};

static PlayerUiAction draw_settings_case(NkUi *ui, FlowCase which) {
    PlayerUiSettingsModel settings;
    /* The game page's "Library (...)" values: player_ui_screen_settings reads them at the
       end of this function, so they live as long as `settings` does. */
    char followed[PLAYER_PART_COUNT][48];
    char library_mode[48]; /* same buffer size as the adapter */
    const char *title_modes[] = {
        library_mode, NK_UI_STR(ADAPTER_MODE_AUTHENTIC),
        NK_UI_STR(ADAPTER_MODE_ENHANCED), NK_UI_STR(ADAPTER_MODE_ACE)
    };
    memset(&settings, 0, sizeof(settings));
    settings.page = which == FLOW_SETTINGS_ONLINE || which == FLOW_SETTINGS_ONLINE_ON ||
                    which == FLOW_SETTINGS_ONLINE_DISCORD_ON ||
                    which == FLOW_SETTINGS_ONLINE_NO_DISCORD
        ? PLAYER_UI_SETTINGS_PAGE_ONLINE
        : which == FLOW_SETTINGS_ONLINE_PLAY ? PLAYER_UI_SETTINGS_PAGE_ONLINE_PLAY
        : which == FLOW_SETTINGS_ONLINE_PLAY_CARD ? PLAYER_UI_SETTINGS_PAGE_ONLINE_PLAY_CARD
        : which == FLOW_SETTINGS_ONLINE_PLAY_SERVERS ? PLAYER_UI_SETTINGS_PAGE_ONLINE_PLAY_SERVERS
        : which == FLOW_SETTINGS_ACHIEVEMENTS_CARD ? PLAYER_UI_SETTINGS_PAGE_ACHIEVEMENTS_CARD
        : which == FLOW_SETTINGS_ACHIEVEMENTS_SIGN_IN
            ? PLAYER_UI_SETTINGS_PAGE_ACHIEVEMENTS_SIGN_IN
        : which == FLOW_SETTINGS_NOTICES ? PLAYER_UI_SETTINGS_PAGE_NOTICES
        : which == FLOW_SETTINGS_REMOVE ? PLAYER_UI_SETTINGS_PAGE_REMOVE_TOOLS
        : which == FLOW_SETTINGS_BUILD_CACHE ? PLAYER_UI_SETTINGS_PAGE_BUILD_CACHE
        : which == FLOW_SETTINGS_FONTS || which == FLOW_SETTINGS_FONTS_DEVICE
            ? PLAYER_UI_SETTINGS_PAGE_FONTS
        : which == FLOW_SETTINGS_ACCESSIBILITY ? PLAYER_UI_SETTINGS_PAGE_ACCESSIBILITY
        : which == FLOW_SETTINGS_ACE || which == FLOW_SETTINGS_ACE_OFF ||
                which == FLOW_SETTINGS_ACE_TITLE
            ? PLAYER_UI_SETTINGS_PAGE_ACE
        : which == FLOW_SETTINGS_REPORT || which == FLOW_SETTINGS_REPORT_NO_PYTHON
            ? PLAYER_UI_SETTINGS_PAGE_PROBLEM_REPORT
        : which == FLOW_SETTINGS_UPDATES || which == FLOW_SETTINGS_UPDATE_FAILED ||
          which == FLOW_SETTINGS_UPDATE_NO_KEY || which == FLOW_SETTINGS_UPDATE_REFUSED
            ? PLAYER_UI_SETTINGS_PAGE_UPDATES
        : PLAYER_UI_SETTINGS_PAGE_MAIN;
    settings.resolution = "2x (960x544)";
    /* Settings > Enhanced (#2055): the library's default Enhanced (Authentic for its off
       case) with the fresh parts; the title case is one game's page, following it. */
    {
        bool title = which == FLOW_SETTINGS_ACE_TITLE;
        settings.enhanced_library_on = which != FLOW_SETTINGS_ACE_OFF;
        settings.enhanced_on = settings.enhanced_library_on;
        settings.enhanced_title =
            !title ? NULL : g_enhanced_title_name != NULL ? g_enhanced_title_name : "Test Game";
        int library_mode_index = settings.enhanced_library_on ? 1 : 0;
        if (title) {
            snprintf(library_mode, sizeof(library_mode), NK_UI_STR(ADAPTER_MODE_LIBRARY_VALUE),
                     k_enhanced_library_modes[library_mode_index]);
        }
        int selected_mode = g_enhanced_mode_index >= 0 ? g_enhanced_mode_index
                          : title ? PLAYER_PLAY_LIBRARY : library_mode_index;
        settings.enhanced_modes = title ? title_modes : k_enhanced_library_modes;
        settings.enhanced_mode_count =
            !title ? 2 : g_enhanced_mode_count > 0 ? g_enhanced_mode_count : 4;
        settings.enhanced_mode = settings.enhanced_modes[selected_mode];
        settings.enhanced_mode_index =
            selected_mode < settings.enhanced_mode_count ? selected_mode : -1;
        settings.enhanced_mode_sentence =
            title ? NK_UI_STR(ADAPTER_MODE_ENHANCED_DESCRIPTION)
                  : NK_UI_STR(ADAPTER_MODE_LIBRARY_DESCRIPTION);
        settings.enhanced_row_count = PLAYER_PART_COUNT;
        settings.enhanced_tab = g_enhanced_tab;
        settings.enhanced_tab_chosen = &g_enhanced_tab_chosen;
        settings.texpack_row = title;
        settings.texpack_chosen = false;
        settings.texpack_value =
            g_enhanced_texpack_value != NULL ? g_enhanced_texpack_value : "None";
        settings.texpack_sentence = "Choose the folder of a texture pack you made or downloaded.";
        for (int i = 0; i < PLAYER_PART_COUNT; i++) {
            const int part = k_enhanced_layout_fixture[i].part;
            const char *value = g_enhanced_value[part] != NULL ? g_enhanced_value[part]
                                                               : k_enhanced_parts[part].value;
            if (title) {
                snprintf(followed[i], sizeof(followed[i]), NK_UI_STR(ADAPTER_MODE_LIBRARY_VALUE),
                         k_enhanced_parts[part].value);
            }
            settings.enhanced_rows[i].part = part;
            settings.enhanced_rows[i].group = k_enhanced_layout_fixture[i].group;
            settings.enhanced_rows[i].selected_index = 0;
            settings.enhanced_rows[i].name =
                g_enhanced_name[part] != NULL ? g_enhanced_name[part] : k_enhanced_parts[part].name;
            settings.enhanced_rows[i].value =
                title && g_enhanced_value[part] == NULL ? followed[i] : value;
            settings.enhanced_rows[i].sentence = g_enhanced_sentence[part] != NULL
                ? g_enhanced_sentence[part] : k_enhanced_parts[part].sentence;
            /* Smooth motion off for a game's 60 FPS game logic runs Off, whatever it reads. */
            settings.enhanced_rows[i].on = strcmp(value, "Off") != 0 &&
                                           strcmp(value, k_enhanced_smooth_at_60) != 0;
            settings.enhanced_rows[i].stored_on = settings.enhanced_rows[i].on;
            settings.enhanced_rows[i].inherited = title && g_enhanced_value[part] == NULL;
            settings.enhanced_rows[i].disabled = !settings.enhanced_on;
            settings.enhanced_rows[i].disabled_reason =
                !settings.enhanced_on ? "Play mode is Authentic." : NULL;
            settings.enhanced_rows[i].tag =
                part == PLAYER_PART_CULL || part == PLAYER_PART_STICK ||
                part == PLAYER_PART_PAD ||
                part == PLAYER_PART_SHADOW ? "Ace only" : NULL;
            CHECK(k_enhanced_words[part].count > 0,
                  "every Settings > Enhanced part has its words in this test");
            settings.enhanced_rows[i].labels = k_enhanced_words[part].labels;
            settings.enhanced_rows[i].label_count = k_enhanced_words[part].count;
            settings.enhanced_rows[i].library_value = title ? followed[i] : NULL;
            if (part == PLAYER_PART_LOAD && title &&
                settings.enhanced_mode_index != PLAYER_PLAY_ACE) {
                settings.enhanced_rows[i].unavailable_label = ACE_WAITS_CHOICE + 1;
                if (strcmp(value, k_enhanced_load_labels[ACE_WAITS_CHOICE]) == 0) {
                    settings.enhanced_rows[i].on = false;
                    settings.enhanced_rows[i].sentence = NK_UI_STR(ADAPTER_LOADING_ACE_REQUIRED);
                }
            }
            /* As player_ui_nk.c marks a row: the value among the part's words, after the
               library's choice on a game's page; a row following the library marks that
               choice, and Smooth motion off for a game's 60 FPS game logic marks Off. */
            if (!settings.enhanced_rows[i].inherited) {
                const char *marked = strcmp(value, k_enhanced_smooth_at_60) == 0 ? "Off" : value;
                for (int choice = 0; choice < k_enhanced_words[part].count; ++choice) {
                    if (strcmp(marked, k_enhanced_words[part].labels[choice]) == 0) {
                        settings.enhanced_rows[i].selected_index = choice + (title ? 1 : 0);
                        break;
                    }
                }
            }
            if (g_enhanced_labels[part] != NULL) {
                settings.enhanced_rows[i].labels = g_enhanced_labels[part];
                settings.enhanced_rows[i].label_count = g_enhanced_label_count[part];
            }
            /* An Ace-only part needs both the selected mode and an available package. */
            if (settings.enhanced_rows[i].tag != NULL && title &&
                settings.enhanced_mode_index != PLAYER_PLAY_ACE) {
                settings.enhanced_rows[i].disabled = true;
                settings.enhanced_rows[i].disabled_reason = settings.enhanced_mode_count == 4
                    ? NK_UI_STR(ADAPTER_PART_ACE_REQUIRED) : NK_UI_STR(ADAPTER_ACE_PACKAGE_REQUIRED);
            }
        }
    }
    settings.pacing = "PSP timing";
    settings.pacing_sentence = "PSP timing matches original frame rate. No extra cap "
                               "shows every frame.";
    settings.scaling = "Sharp";
    settings.preset = "Medium";
    if (g_enhanced_preset_note != NULL) {
        settings.preset = "Ultra";
        settings.preset_notice = g_enhanced_preset_note;
    }
    if (which == FLOW_SETTINGS_PRESET) {
        /* Ultra chosen (#2150, #2280): the notice line names the Enhanced parts it sets. The note
           is player_app_graphics_preset_note's for Ultra, the longest a preset writes. */
        settings.preset = "Ultra";
        settings.preset_notice =
            "Ultra is used in Enhanced and Ace, with crisp text, FSR 1 and full 32-bit colour "
            "on. Authentic uses your settings.";
    }
    settings.vsync = true;
    /* The refresh-rate advisory case runs on a 144 Hz display; the rest on 60 Hz. */
    settings.display_refresh_hz = which == FLOW_SETTINGS_REFRESH ? 144.0 : 60.0;
    settings.volume = 80;
    /* Launcher music (#2207): off, the default, at its default level. */
    settings.launcher_music_value = "Off";
    settings.music_volume = 80;
    /* The game page's SND0.AT3 clip: on, the default. */
    settings.game_music = true;
    settings.controller_line = "keyboard and mouse";
    settings.saves_folder = "C:/synthetic/Nakagawa/saves";
    /* Off, the default; its own case has the stored setting On (#2007). */
    settings.online_mode = which == FLOW_SETTINGS_ONLINE_ON;
    /* Discord status (#2259): a build that can show it on the plain page; the stored online
       mode case is a build that cannot, where the row is hidden; and a build that cannot with
       Discord status stored On, where the row stays so it can be turned off. The page of a
       build that cannot, with both settings Off, shows only Developer mode and Nickname. */
    settings.discord_available = which == FLOW_SETTINGS_ONLINE;
    settings.discord_presence = which == FLOW_SETTINGS_ONLINE_DISCORD_ON;
    settings.download_cover_art = false;
    settings.cheats = false;
    settings.shared_cache_size = g_storage_measuring ? NK_UI_STR(SETTINGS_MEASURING) : "42.5 MB";
    settings.tools_size = g_storage_measuring ? NK_UI_STR(SETTINGS_MEASURING) : "12.3 GB";
    settings.cover_art_cache_size = g_storage_measuring ? NK_UI_STR(SETTINGS_MEASURING) : "1.4 MB";
    settings.developer_mode = true;
    settings.online_play = which == FLOW_SETTINGS_ONLINE_PLAY_SERVERS && !g_online_play_picker_off;
    settings.online_play_row_value = "Off";
    settings.online_play_server = "socom.cc";
    settings.online_play_server_label = "Socom Adhoc Server (France)";
    settings.online_play_status = "Online play is off. Nothing connects.";
    settings.online_play_console_id = "a4:c1:b2:c3:d4:e5";
    settings.online_play_console_id_shown = true;
    settings.online_play_port_offset = "10000";
    settings.online_play_card_server = "relay-usa.arenaanywhere.site";
    settings.online_play_card_host = "relay-usa.arenaanywhere.site";
    settings.online_play_card_lobby_port = 27312u;
    settings.online_play_card_data_port = 27313u;
    if (which == FLOW_SETTINGS_ACHIEVEMENTS_SIGN_IN) {
        /* The form as Done leaves it: a username, a password of nine characters (the model
           has its length only), or empty (g_ra_form_empty), and no sign-in on its way. */
        settings.achievements_enabled = true;
        settings.achievements_available = true;
        settings.achievements_username = g_ra_form_empty ? "" : "player_one";
        settings.achievements_password_chars = g_ra_form_empty ? 0u : 9u;
        settings.achievements_status = "Sign in to connect.";
    }
    if (g_online_play_host != NULL) {
        settings.online_play_server = g_online_play_host;
        settings.online_play_server_label = NULL; /* no list names it, as the player's model */
        settings.online_play_card_server = g_online_play_host;
        settings.online_play_card_host = g_online_play_card_host;
        settings.online_play_card_lobby_port = g_online_play_card_ports[0];
        settings.online_play_card_data_port = g_online_play_card_ports[1];
    }
    if (g_online_play_note != NULL) settings.online_play_console_note = g_online_play_note;
    if (g_local_play_card_line != NULL) {
        settings.local_play_card = true;
        settings.local_play_card_line = g_local_play_card_line;
        settings.local_play_card_ready = g_local_play_card_line[0] != '\0';
    }
    {
        /* The picker: the five shipped servers, the longest shipped name and host among them,
           then two from a (synthetic) downloaded list, one with a name too long for one line
           beside its host at a larger text size. */
        static const PlayerUiOnlineServer servers[] = {
            {"Socom Adhoc Server (France)", "socom.cc", "", false},
            {"ArenaAnywhere (Europe)", "relay.arenaanywhere.site", "", false},
            {"ArenaAnywhere (US)", "relay-usa.arenaanywhere.site", "", false},
            {"ArenaAnywhere (South Africa)", "relay-sa.arenaanywhere.site", "", false},
            {"ArenaAnywhere (Singapore)", "relay-asia.arenaanywhere.site", "", false},
            {"Example relay", "relay.example.invalid", "Testland", true},
            {"An example relay whose name is far too long for one button",
             "relay-long.example.invalid", "", true}
        };
        settings.online_play_servers = servers;
        settings.online_play_server_count = sizeof(servers) / sizeof(servers[0]);
        settings.online_play_list_status =
            g_online_play_list_shipped ? "Live list unavailable: the list server did not answer."
                                       : "Downloaded now from the list's host.";
        settings.online_play_list_live = !g_online_play_list_shipped;
    }
    settings.share_system_libraries = true;
    settings.build_speed = "Background";
    settings.build_speed_sentence = "Up to two parts at a time at low priority, so a game you play "
                                    "meanwhile stays smooth. Builds take longer.";
    /* Accessibility: a size picked, high contrast following Windows (off), and
       Reduce motion turned on. */
    settings.interface_size = "125%";
    settings.text_size = "Larger";
    settings.high_contrast_choice = "Automatic";
    settings.reduce_motion_choice = "On";
    settings.reduce_motion = true;
    settings.system_name = "Windows";
    settings.system_scale_pct = 150;
    if (which == FLOW_SETTINGS_BUILD_CACHE) {
        settings.notice = g_build_cache_notice != NULL
            ? g_build_cache_notice
            : "Shared library cache cleared. The next build compiles its libraries again.";
    }
    settings.current_version = "0.0.4";
    if (which == FLOW_SETTINGS_UPDATES || which == FLOW_SETTINGS_UPDATE_NO_KEY ||
        which == FLOW_SETTINGS_UPDATE_REFUSED) {
        /* A newer pre-release with its Windows ZIP, as the check found it. */
        settings.update_step = PLAYER_UI_UPDATE_AVAILABLE;
        settings.update_version = "0.1.0";
        settings.update_prerelease = true;
        settings.update_published = "2026-11-04";
        settings.update_notes = "Second preview. Faster builds and fewer black screens.";
        settings.update_page_url =
            "https://github.com/Jstar269/nakagawa-recomp/releases/tag/v0.1.0";
        settings.update_has_zip = true;
        settings.update_can_download = true;
        settings.update_zip_name = "nakagawa-recomp-0.1.0-windows-x64.zip";
        settings.update_zip_bytes = 284758051ull;
    }
    if (which == FLOW_SETTINGS_REPORT) {
        /* The listing the preview found, before the click that writes the ZIP. */
        settings.report_step = PLAYER_UI_REPORT_PREVIEWED;
        settings.report_lines[settings.report_line_count++] = "about.txt  (1 KB)";
        settings.report_lines[settings.report_line_count++] = "logs/developer-log.txt  (4 KB)";
        settings.report_lines[settings.report_line_count++] = "nk_doctor.txt  (2 KB)";
    }
    if (which == FLOW_SETTINGS_REPORT_NO_PYTHON) {
        settings.report_step = PLAYER_UI_REPORT_NO_PYTHON;
        settings.report_command = "python tools/nk_cli.py report --title TEST00001";
    }
    if (which == FLOW_SETTINGS_UPDATE_NO_KEY) {
        /* A build without an update-signing key: the release page only. */
        settings.update_can_download = false;
        settings.update_unverifiable = true;
    }
    if (which == FLOW_SETTINGS_UPDATE_REFUSED) {
        /* The download stopped at the signature; nothing was fetched after it. */
        settings.update_step = PLAYER_UI_UPDATE_FAILED;
        settings.update_failed_step = PLAYER_UI_UPDATE_DOWNLOADING;
        settings.update_error_title = "Signature didn't match";
        settings.update_error_message =
            "The release's signature doesn't match its checksum file, so Nakagawa did not "
            "download the update. Nothing was installed. Try again later, or download it from "
            "the release page.";
    }
    if (which == FLOW_SETTINGS_UPDATE_FAILED) {
        settings.update_step = PLAYER_UI_UPDATE_FAILED;
        settings.update_failed_step = PLAYER_UI_UPDATE_CHECKING;
        settings.update_error_title = "Couldn't reach GitHub";
        settings.update_error_message =
            "Nakagawa couldn't reach GitHub. Check your internet connection and try again "
            "later. Nothing was changed.";
    }
    if (which == FLOW_SETTINGS_FONTS || which == FLOW_SETTINGS_FONTS_DEVICE) {
        if (which == FLOW_SETTINGS_FONTS_DEVICE) settings.host = NK_HOST_ANDROID;
        for (size_t i = 0u; i < sizeof(k_font_lines) / sizeof(k_font_lines[0]); ++i) {
            settings.font_lines[settings.font_line_count++] = font_line(i);
        }
        settings.font_message = g_fonts_missing ? NULL : "Imported 3 fonts from C:/synthetic/psp-fonts.";
        settings.font_message_kind = PLAYER_UI_NOTE_DONE;
        settings.font_summary = g_fonts_missing ? k_no_fonts_summary
            : "3 of the 18 PSP fonts are your PSP's originals; the rest show a stand-in that looks different.";
    }
    settings.tools[0] = k_settings_tools[0];
    settings.tools[1] = k_settings_tools[1];
    settings.tool_count = 2u;
    settings.tools_incomplete = which == FLOW_SETTINGS_NOTICES;
    if (settings.tools_incomplete) settings.host = g_notices_host;
    settings.logical_width = g_flow_width;
    settings.logical_height = g_flow_height;
    return player_ui_screen_settings(ui, &settings);
}

/* input_settings.c's names and its default bindings, in its own words: the
   longest it writes, so the rows are laid out as tight as they get. */
static const char *const k_pad_names[PLAYER_UI_CONTROLLER_BUTTONS] = {
    "Select", "Start", "D-Pad Up", "D-Pad Right", "D-Pad Down", "D-Pad Left",
    "L Trigger (L1)", "R Trigger (R1)", "Triangle", "Circle", "Cross", "Square", "Home", "Hold"
};
static const char *const k_pad_bindings[PLAYER_UI_CONTROLLER_BUTTONS] = {
    "Back (Select)", "Start", "D-Pad Up", "D-Pad Right", "D-Pad Down",
    "D-Pad Left", "LB (L1) / LT (L2)", "RB (R1) / RT (R2)",
    "Y (Triangle)", "B (Circle)", "A (Cross)", "X (Square)", "Guide (Home)", "None (Unbound)"
};
/* When set, Select's controller binding in the controller cases. */
static const char *k_pad_bindings_override;
/* input_settings.c's words for the profile's default keyboard keys (#1299), with Cross and
   Square on the mouse's left and back buttons (#1791). */
static const char *const k_key_bindings[PLAYER_UI_CONTROLLER_BUTTONS] = {
    "Shift", "Enter", "Up Arrow", "Right Arrow", "Down Arrow", "Left Arrow",
    "Q", "W", "S", "Z", "Left Click", "Mouse 4", "None", "None"
};
/* The glyphs player_ui_nk.c gives the defaults (#1299): the controller's in the set of
   an Xbox-style pad, the keys as keycaps; Home and Hold are unbound. */
#define GLYPH(action, label) {true, NK_UI_PROMPT_ACT_##action, label}
#define NO_GLYPH {false, NK_UI_PROMPT_ACT_CONFIRM, NULL}
static const PlayerUiBindingGlyph k_pad_glyphs[PLAYER_UI_CONTROLLER_BUTTONS] = {
    GLYPH(TAB_PREV, "VIEW"), GLYPH(MENU, NULL), GLYPH(MOVE, NULL), GLYPH(MOVE, NULL),
    GLYPH(MOVE, NULL), GLYPH(MOVE, NULL), GLYPH(TAB_PREV, NULL), GLYPH(TAB_NEXT, NULL),
    GLYPH(DETAILS, NULL), GLYPH(BACK, NULL), GLYPH(CONFIRM, NULL), GLYPH(OPTIONS, NULL),
    NO_GLYPH, NO_GLYPH
};
static const PlayerUiBindingGlyph k_key_glyphs[PLAYER_UI_CONTROLLER_BUTTONS] = {
    GLYPH(CONFIRM, "SHIFT"), GLYPH(CONFIRM, "ENTER"), GLYPH(MOVE, NULL), GLYPH(MOVE, NULL),
    GLYPH(MOVE, NULL), GLYPH(MOVE, NULL), GLYPH(CONFIRM, "Q"), GLYPH(CONFIRM, "W"),
    GLYPH(CONFIRM, "S"), GLYPH(CONFIRM, "Z"), GLYPH(CONFIRM, "L CLICK"), GLYPH(CONFIRM, "MOUSE 4"),
    NO_GLYPH, NO_GLYPH
};
/* The stick's four default keys (#1299), up, down, left and right. */
static const char *const k_stick_key_names[PLAYER_UI_CONTROLLER_STICK_KEYS] = {
    "Stick Up", "Stick Down", "Stick Left", "Stick Right"
};
static const char *const k_stick_key_bindings[PLAYER_UI_CONTROLLER_STICK_KEYS] = {
    "I", "K", "J", "L"
};
static const PlayerUiBindingGlyph k_stick_key_glyphs[PLAYER_UI_CONTROLLER_STICK_KEYS] = {
    GLYPH(CONFIRM, "I"), GLYPH(CONFIRM, "K"), GLYPH(CONFIRM, "J"), GLYPH(CONFIRM, "L")
};
#undef GLYPH
#undef NO_GLYPH

/* The Android touch pad button on the Controls page (#4239): -1 not offered (a desktop host),
   0 offered and Off, 1 offered and On. */
static int g_flow_touch_pad = -1;

static PlayerUiAction draw_controller_case(NkUi *ui, FlowCase which) {
    PlayerUiControllerModel pad;
    /* The keyboard keys: a game's own with Start waiting, or the global ones with aiming on. */
    bool keys = which == FLOW_CONTROLLER_KEYS || which == FLOW_CONTROLLER_KEYS_AIM_ON;
    bool aim_page = which == FLOW_CONTROLLER_AIM || which == FLOW_CONTROLLER_AIM_ON;
    memset(&pad, 0, sizeof(pad));
    pad.page = which == FLOW_CALIBRATE_REST ? PLAYER_UI_CONTROLLER_PAGE_CALIBRATE_REST
        : which == FLOW_CALIBRATE_EXTREMES ? PLAYER_UI_CONTROLLER_PAGE_CALIBRATE_EXTREMES
        : which == FLOW_CALIBRATE_RESULT ? PLAYER_UI_CONTROLLER_PAGE_CALIBRATE_RESULT
        : aim_page ? PLAYER_UI_CONTROLLER_PAGE_AIM
        : PLAYER_UI_CONTROLLER_PAGE_MAPPING;
    for (size_t i = 0u; i < PLAYER_UI_CONTROLLER_BUTTONS; ++i) {
        pad.names[i] = k_pad_names[i];
        pad.bindings[i] = keys ? k_key_bindings[i] : k_pad_bindings[i];
        pad.glyphs[i] = keys ? k_key_glyphs[i] : k_pad_glyphs[i];
    }
    for (size_t i = 0u; i < PLAYER_UI_CONTROLLER_STICK_KEYS; ++i) {
        pad.names[PLAYER_UI_CONTROLLER_STICK_KEY + i] = k_stick_key_names[i];
        if (keys) {
            pad.bindings[PLAYER_UI_CONTROLLER_STICK_KEY + i] = k_stick_key_bindings[i];
            pad.glyphs[PLAYER_UI_CONTROLLER_STICK_KEY + i] = k_stick_key_glyphs[i];
        }
    }
    pad.noted = -1;
    pad.glyph_style = keys ? NK_UI_PROMPT_KEYCAPS : NK_UI_PROMPT_LETTERS_A_SOUTH;
    if (k_pad_bindings_override != NULL && !keys) {
        pad.bindings[0] = k_pad_bindings_override;
    }
    pad.capturing = -1;
    pad.scope = "global mapping";
    pad.deadzone = "Dead zone 24%";
    pad.trigger = "Triggers at 49%";
    /* Mouse aiming (#1791) as a new profile has it: off, at the default speed. */
    pad.aim = "Mouse aim: Off";
    pad.aim_speed = "Speed 100%";
    pad.aim_smoothing = "Smoothing 0%";
    pad.live[0] = "Stick  -32768,  32767";
    pad.live[1] = "PSP      0, 255  moving";
    pad.live[2] = "Triggers L 32767  R 0";
    pad.live[3] = "Pressed south, east, left_shoulder";
    pad.live_count = 4u;
    if (which == FLOW_CONTROLLER_GAME) {
        /* One game's own mapping, a control waiting for a press, and a conflict. */
        pad.scope = "TEST00005 only";
        pad.scope_title = true;
        pad.offer_scope = true;
        pad.capturing = 10;
        pad.conflicted[8] = true;
        pad.conflicted[11] = true;
        pad.status = "Conflict: Y (Triangle) bound to both Triangle and Square";
        pad.status_error = true;
    } else if (which == FLOW_CONTROLLER_KEYS) {
        /* The keyboard keys of a game's own mapping, with Start waiting for a key. */
        pad.keyboard = true;
        pad.scope = "TEST00005 only";
        pad.scope_title = true;
        pad.offer_scope = true;
        pad.capturing = 1;
        pad.status = "Press the key for Start. 5 s left; Esc stops.";
    } else if (which == FLOW_CONTROLLER_KEYS_AIM_ON) {
        pad.keyboard = true;
        pad.aim = "Mouse aim: On";
        pad.aim_on = true;
        pad.status = "Choose a control, then press its key. Changes save as you make them.";
    } else if (which == FLOW_CONTROLLER_AIM_ON) {
        /* A game's own mapping with every row at its widest: the top speed and smoothing
           (NK_AIM_SENSITIVITY_MAX, NK_AIM_SMOOTHING_MAX) and both directions inverted. */
        pad.keyboard = true;
        pad.scope = "TEST00005 only";
        pad.scope_title = true;
        pad.aim = "Mouse aim: On";
        pad.aim_on = true;
        pad.aim_speed = "Speed 1000%";
        pad.aim_smoothing = "Smoothing 95%";
        pad.aim_invert_x = true;
        pad.aim_invert_y = true;
    } else if (which == FLOW_CONTROLLER_AIM) {
        pad.keyboard = true;
    } else if (which == FLOW_CALIBRATE_REST) {
        pad.calibration_fraction = 0.4f;
        pad.live_count = 2u;
    } else if (which == FLOW_CALIBRATE_RESULT) {
        pad.live_count = 3u;
    }
    int touch_pad = g_flow_touch_pad;
#ifdef NK_UI_PSEUDO_LAYOUT_TEST
    /* Both Android button labels, Off with its hint in the widest row (with mouse aim). */
    if (which == FLOW_CONTROLLER_GAME) touch_pad = 1;
    if (which == FLOW_CONTROLLER_KEYS) touch_pad = 0;
#endif
    pad.offer_touch_pad = touch_pad >= 0;
    pad.touch_pad_on = touch_pad == 1;
    pad.logical_width = g_flow_width;
    pad.logical_height = g_flow_height;
    return player_ui_screen_controller(ui, &pad);
}

/* How many lines the FLOW_DEVLOG case holds (the log's own cap by default). */
static size_t g_devlog_line_count = PLAYER_UI_DEVELOPER_LOG_LINES;

static PlayerUiAction draw_developer_log_case(NkUi *ui, FlowCase which) {
    static char lines[PLAYER_UI_DEVELOPER_LOG_LINES][160];
    PlayerUiDeveloperLogModel log;
    memset(&log, 0, sizeof(log));
    if (which == FLOW_DEVLOG) {
        /* A full log: the newest lines are the ones shown. */
        for (size_t i = 0u; i < PLAYER_UI_DEVELOPER_LOG_LINES; ++i) {
            (void)snprintf(lines[i], sizeof(lines[i]),
                           "[%03zu] [runtime] synthetic line %zu from %%USERPROFILE%%\\fixture "
                           "that is long enough to be cut at the edge of the box",
                           i, i);
            log.lines[i] = lines[i];
        }
        log.line_count = g_devlog_line_count;
        log.notice = "Copied 256 lines.";
    }
    log.logical_width = g_flow_width;
    log.logical_height = g_flow_height;
    return player_ui_screen_developer_log(ui, &log);
}

static const char *const k_font_lines[18] = {
    "Japanese: synthetic fallback", "Latin 1: synthetic fallback",
    "Latin 2: synthetic fallback", "Latin 3: synthetic fallback",
    "Latin 4: synthetic fallback", "Latin 5: synthetic fallback",
    "Latin 6: synthetic fallback", "Latin 7: synthetic fallback",
    "Latin 8: synthetic fallback", "Latin 9: synthetic fallback",
    "Latin 10: synthetic fallback", "Latin 11: synthetic fallback",
    "Latin 12: synthetic fallback", "Latin 13: synthetic fallback",
    "Latin 14: synthetic fallback", "Latin 15: synthetic fallback",
    "Latin 16: synthetic fallback", "Korean: synthetic fallback"
};

/* The setup wizard's steps on synthetic state. */
static PlayerUiAction draw_wizard_case(NkUi *ui, FlowCase which) {
    PlayerUiWizardModel wizard;
    memset(&wizard, 0, sizeof(wizard));
    wizard.logical_width = g_flow_width;
    wizard.logical_height = g_flow_height;
    wizard.disc_id = "TEST00007";
    wizard.title_name = "Synthetic Showcase Scene";
    switch (which) {
        case FLOW_WIZ_CHOOSE:
            wizard.step = 2;
            break;
        case FLOW_WIZ_BAD_DISC:
            wizard.step = 2;
            wizard.status_message = "This file isn't a PSP disc image.";
            break;
        case FLOW_WIZ_CHOSEN:
            wizard.step = 2;
            wizard.has_iso = true;
            wizard.iso_selected = true;
            wizard.iso_path = "C:/synthetic/discs/synthetic-showcase.iso";
            wizard.iso_detail = "Size: 12.00 MB \xC2\xB7 Disc ID: TEST00007";
            wizard.status_message = "Disc identified: Synthetic Showcase Scene.";
            break;
        case FLOW_WIZ_COPYING:
            wizard.step = 3;
            wizard.supported = true;
            wizard.extracting = true;
            wizard.files_extracted = 41;
            wizard.total_files = 96;
            wizard.extraction_percent = 42;
            wizard.current_file = "PSP_GAME/USRDIR/synthetic.bin";
            break;
        case FLOW_WIZ_VERIFY:
        case FLOW_WIZ_EXPERIMENTAL:
            wizard.step = 3;
            wizard.supported = which == FLOW_WIZ_VERIFY;
            wizard.experimental = which == FLOW_WIZ_EXPERIMENTAL;
            wizard.extraction_complete = which == FLOW_WIZ_VERIFY;
            /* As player_ui_nk fills them: plain names and status words. */
            wizard.checks[0] = (PlayerUiCheckRow){"Ready", "Disc",
                                                  "The disc ID matches a catalog entry.",
                                                  0x2DD4BFFFu};
            wizard.checks[1] = (PlayerUiCheckRow){"Ready", "Game program",
                                                  "96 files staged locally.", 0x2DD4BFFFu};
            wizard.checks[2] = (PlayerUiCheckRow){"Not built yet", "Game build",
                                                  "Build the package from the library.",
                                                  0xDBB024FFu};
            wizard.check_count = 3u;
            break;
        case FLOW_WIZ_FONTS:
            wizard.step = 4;
            wizard.resolution_line = "Internal resolution: 2x (960x544)";
            wizard.controller_line = "Controller: keyboard and mouse";
            for (size_t i = 0u; i < sizeof(k_font_lines) / sizeof(k_font_lines[0]); ++i) {
                wizard.font_lines[wizard.font_line_count++] = font_line(i);
            }
            wizard.font_summary = k_no_fonts_summary;
            break;
        case FLOW_WIZ_READY:
        case FLOW_WIZ_STAGED:
            wizard.step = 5;
            wizard.runtime_ready = which == FLOW_WIZ_READY;
            wizard.summary_line = "Resolution 2x (960x544) \xC2\xB7 Windowed \xC2\xB7 "
                                  "Sound 80% \xC2\xB7 Package ready";
            break;
        case FLOW_WIZ_OPTIONS:
        case FLOW_WIZ_OPTIONS_ON:
            wizard.step = 1;
            wizard.online_mode = which == FLOW_WIZ_OPTIONS_ON;
            break;
        case FLOW_WIZ_BLOCKED:
            /* #1280: an experimental disc this version cannot use. */
            wizard.step = 3;
            wizard.experimental = true;
            wizard.blocked_reason = "EBOOT.BIN is encrypted and built-in decryption stopped. "
                                    "Then open the disc again.";
            wizard.checks[0] = (PlayerUiCheckRow){"Not built yet", "Game build",
                                                  "Not built yet.", 0xDBB024FFu};
            wizard.check_count = 1u;
            break;
        case FLOW_WIZ_GUIDED:
            /* #308: the blocked disc again, with the files it needs listed;
               laid out at the window the fit checks ask for. */
            wizard.step = 3;
            wizard.experimental = true;
            wizard.blocked_reason = "EBOOT.BIN is encrypted, and built-in decryption stopped. "
                                    "Then open the disc again.";
            wizard.checks[0] = (PlayerUiCheckRow){"Not built yet", "Game build",
                                                  "Not built yet.", 0xDBB024FFu};
            wizard.check_count = 1u;
            wizard.input_guide = guide_fixture();
            wizard.logical_width = g_flow_width;
            wizard.logical_height = g_flow_height;
            break;
        case FLOW_WIZ_COPY_FAILED:
            /* #1278: the copy failed; the card says why. */
            wizard.step = 3;
            wizard.extraction_failed = true;
            wizard.extraction_error = "Synthetic reason: the title manifest asks for a folder "
                                      "that is not on this disc image.";
            break;
        case FLOW_WIZ_WELCOME:
        default:
            wizard.step = 0;
            break;
    }
    return player_ui_screen_wizard(ui, &wizard);
}
/* The build tool consent with as many items as a clean PC downloads. */
static PlayerUiPrereqItem g_full_prereqs[35];

/* Whole pages at the sweep's window size: the Library with a page of cards,
   a title page, About, and the remove dialog. */
static PlayerUiAction draw_page_case(NkUi *ui, FlowCase which) {
    PlayerUiAction none = {PLAYER_UI_ACTION_NONE, PLAYER_UI_PRIMARY_NONE, 0u, -1};
#ifdef NK_UI_PSEUDO_LAYOUT_TEST
    if (which == FLOW_PAGE_LOVE_ALL) {
        PlayerUiLoveAllModel credits = {g_flow_width, g_flow_height, false, 0.0f};
        return player_ui_screen_love_all(ui, &credits);
    }
#endif
    if (which == FLOW_PAGE_LIBRARY || which == FLOW_PAGE_LIBRARY_FIND) {
        PlayerUiLibraryModel library;
        memset(&library, 0, sizeof(library));
        /* As the launcher works it out, at the case's text size. */
        library.page_size = player_ui_library_page_size_at(
            g_flow_width, g_flow_height, (float)g_flow_text_size_pct / 100.0f,
            which == FLOW_PAGE_LIBRARY_FIND, 0u, &library.columns);
        library.logical_width = g_flow_width;
        library.logical_height = g_flow_height;
        library.titles = k_titles;
        library.title_count = sizeof(k_titles) / sizeof(k_titles[0]);
        library.page_label = "Page 1 of 2";
        /* The fullest heading: the update notice, the longest sort and the pager. */
        library.update_notice = "Version 0.1.0 is out";
        library.sort_label = "Recently played";
        if (which == FLOW_PAGE_LIBRARY_FIND) {
            /* The find box open on a long query, with every game a match, and the
               shared keyboard under its field as the launcher draws it (#2206). */
            static char query[64];
            static UiKeyboard keyboard;
            (void)snprintf(query, sizeof(query), "%s", "Synthetic Showcase Scene and more");
            ui_keyboard_init(&keyboard, query, sizeof(query) - 1u, player_ui_find_accepts, NULL);
            library.find_open = true;
            library.find_query = query;
            library.find_keyboard = &keyboard;
            library.game_total = library.title_count;
        }
        return player_ui_screen_library(ui, &library);
    }
    if (which == FLOW_PAGE_TITLE) {
        static PlayerUiTitle fixture;
        PlayerUiTitleModel title;
        fixture = k_titles[0];
        fixture.compatibility_tier = k_compatibility_cases[1].tier;
        fixture.compatibility_expect = k_compatibility_cases[1].expect;
        fixture.compatibility_known_issues = k_compatibility_cases[1].known_issues;
        memset(&title, 0, sizeof(title));
        title.title = &fixture;
        title.title_index = 0u;
        title.logical_width = g_flow_width;
        title.logical_height = g_flow_height;
        return player_ui_screen_title(ui, &title);
    }
    if (which == FLOW_PAGE_TITLE_ACE) {
        /* The ENHANCEMENTS card at its fullest: Ace with its line and last session, Enhanced
           options, and Ace's 60 FPS switch beside them. */
        static PlayerUiTitle fixture;
        PlayerUiTitleModel title;
        fixture = k_titles[6];
        fixture.ace_shown = true;
        fixture.ace_label = "Play mode: Ace";
        fixture.ace_in_effect = true;
        fixture.ace_enabled = true;
        fixture.ace_line =
            "Ace for this game: 60 FPS game logic, 16x texture filtering, crisp system text.";
        fixture.options_shown = true;
        fixture.options_enabled = true;
        fixture.ace_last_session = "Last session: 16x filtering; the game ran at 30 Hz.";
        fixture.enhancement_shown = true;
        fixture.enhancement_enabled = true;
        memset(&title, 0, sizeof(title));
        title.title = &fixture;
        title.title_index = 6u;
        title.logical_width = g_flow_width;
        title.logical_height = g_flow_height;
        return player_ui_screen_title(ui, &title);
    }
    if (which == FLOW_PAGE_TITLE_ENHANCED || which == FLOW_PAGE_TITLE_AUTHENTIC ||
        which == FLOW_PAGE_TITLE_RENDER || which == FLOW_PAGE_TITLE_RENDER_EFFECTS ||
        which == FLOW_PAGE_TITLE_FONT_NOTE || which == FLOW_PAGE_TITLE_INBOX) {
        /* #2245: a game's page as the player fills it for the user's own disc on Enhanced (or
           Authentic): every Enhanced part on, the longest last-session line the runtime's
           report gives, the disc check, the compatibility notes with the developer view, and
           Rebuild beside PLAY. On main the page did not scroll at the design text size, so
           this page pushed the prompt bar off the window. The render case adds #2151's notice
           with the longest of its sentences (player_render_notice_text); the effects case
           the longest sentence player_render_effects_text writes, every effect named. The
           font note case is the Authentic page with the font note (player_app_font_note). */
        static PlayerUiTitle fixture;
        PlayerUiTitleModel title;
        bool enhanced = which != FLOW_PAGE_TITLE_AUTHENTIC && which != FLOW_PAGE_TITLE_FONT_NOTE;
        fixture = k_titles[6];
        fixture.library_status_detail = "Built by an older Nakagawa. It still plays; rebuild "
                                        "it to use this version's fixes.";
        fixture.rebuild_offered = true;
        fixture.compatibility_tier = k_compatibility_cases[1].tier;
        fixture.compatibility_expect = k_compatibility_cases[1].expect;
        fixture.compatibility_known_issues = k_compatibility_cases[1].known_issues;
        fixture.compatibility_category = "Playable";
        fixture.disc_check_note = "Disc check: its disc ID is a retail disc's, but its "
                                  "contents match no dump of it in the disc list. A damaged "
                                  "dump does that as well as a changed copy; dump the disc "
                                  "again and check it to tell which.";
        fixture.ace_shown = true;
        fixture.ace_label = enhanced ? "Play mode: Enhanced" : "Play mode: Authentic";
        fixture.ace_in_effect = enhanced;
        fixture.ace_enabled = true;
        fixture.ace_line = enhanced
            ? "Enhanced for this game: 16x texture filtering, crisp system text, speed "
              "readout, game badge, widescreen, smooth motion, clean pitched sound, sharper "
              "enlarging."
            : "Authentic: plays exactly as released, with nothing added.";
        fixture.ace_last_session = enhanced ? "Last session: 16x filtering, crisp keyboard; "
                                              "the game ran at 30 Hz."
                                            : "";
        fixture.options_shown = true;
        fixture.options_enabled = true;
        memset(&title, 0, sizeof(title));
        title.title = &fixture;
        title.title_index = 6u;
        title.logical_width = g_flow_width;
        title.logical_height = g_flow_height;
        if (which == FLOW_PAGE_TITLE_RENDER) {
            title.render_notice_heading = "Drawn in software";
            title.render_notice_text =
                "Vulkan did not start on this PC, so this game is drawn in software and shown "
                "in a basic Windows window. The Internal resolution setting has no effect, and "
                "the game may run slower. Updating the graphics driver may help.";
        } else if (which == FLOW_PAGE_TITLE_RENDER_EFFECTS) {
            title.render_notice_heading = "Partly drawn in software";
            title.render_notice_text = k_render_effects_all;
        } else if (which == FLOW_PAGE_TITLE_INBOX) {
            fixture = k_titles[6];
            fixture.primary_action = PLAYER_UI_PRIMARY_PLAY;
            fixture.primary_action_enabled = true;
            fixture.package_state = PLAYER_UI_PACKAGE_READY;
            /* Every state the notice has (player_android_inbox_notice), g_inbox_case. */
            static const struct { const char *state, *reason; bool steps; } cases[] = {
                {NK_UI_STR(TITLE_INBOX_DIFFERENT), NULL, true},
                {NK_UI_STR(TITLE_INBOX_BLOCKED), NK_UI_STR(TITLE_INBOX_BLOCKED_RECORD), false},
                {NK_UI_STR(TITLE_INBOX_DIFFERENT), NK_UI_STR(TITLE_INBOX_BLOCKED_SHARED), false},
                {NK_UI_STR(TITLE_INBOX_ARRIVING), NULL, false},
                {NK_UI_STR(TITLE_INBOX_UNUSABLE), NULL, false},
                {NK_UI_STR(TITLE_INBOX_UNKNOWN), NK_UI_STR(TITLE_INBOX_UNKNOWN_READ), false},
                {NK_UI_STR(TITLE_INBOX_UNKNOWN), NK_UI_STR(TITLE_INBOX_UNKNOWN_AFTER), false},
                {NK_UI_STR(TITLE_INBOX_UNKNOWN), NK_UI_STR(TITLE_INBOX_UNKNOWN_INSTALLED), false},
            };
            title.android_inbox_state = cases[g_inbox_case].state;
            title.android_inbox_plays = NK_UI_STR(TITLE_INBOX_PLAYS);
            title.android_inbox_reason = cases[g_inbox_case].reason;
            title.android_inbox_before = cases[g_inbox_case].steps ? NK_UI_STR(TITLE_INBOX_BEFORE) : NULL;
            title.android_inbox_steps = cases[g_inbox_case].steps ? NK_UI_STR(TITLE_INBOX_STEPS) : NULL;
        } else if (which == FLOW_PAGE_TITLE_FONT_NOTE) {
            title.font_note_text = PLAYER_FONT_NOTE_TEXT;
        }
        return player_ui_screen_title(ui, &title);
    }
    if (which == FLOW_PAGE_TITLE_LONGEST_AUTHENTIC || which == FLOW_PAGE_TITLE_LONGEST_ENHANCED ||
        which == FLOW_PAGE_TITLE_LONGEST_ACE) {
        /* The ENHANCEMENTS card's longest text in each play mode: every Enhanced part on (in
           player_ui_nk.c's words), Ace's 60 FPS game logic with smooth motion held off, the
           longest last-session line the runtime's report gives, and an older build with its
           chip and Rebuild beside PLAY. */
        static PlayerUiTitle fixture;
        PlayerUiTitleModel title;
        bool ace = which == FLOW_PAGE_TITLE_LONGEST_ACE;
        bool authentic = which == FLOW_PAGE_TITLE_LONGEST_AUTHENTIC;
        fixture = k_titles[6];
        fixture.library_status = "Older build";
        fixture.status_marker = "\xE2\x96\xB2";
        fixture.status_rgba = 0xDBB024FFu;
        fixture.library_status_detail = "Built by an older Nakagawa. It still plays; rebuild "
                                        "it to use this version's fixes.";
        fixture.rebuild_offered = true;
        fixture.ace_shown = true;
        fixture.ace_label = ace ? "Play mode: Ace"
                          : authentic ? "Play mode: Authentic" : "Play mode: Enhanced";
        fixture.ace_in_effect = !authentic;
        fixture.ace_enabled = true;
        fixture.ace_line = authentic
            ? "Authentic: plays exactly as released, with nothing added."
            : ace ? "Ace for this game: 60 FPS game logic, 16x texture filtering, crisp system "
                    "text, speed readout, game badge, widescreen, clean pitched sound, 2x finer "
                    "patches, wider culling, sharper enlarging. Smooth motion is off while it "
                    "runs at 60 FPS: this build smooths only 30 FPS games."
                  : "Enhanced for this game: 16x texture filtering, crisp system text, speed "
                    "readout, game badge, widescreen, smooth motion, clean pitched sound, 2x "
                    "finer patches, wider culling, sharper enlarging.";
        fixture.ace_last_session = "Last session: 16x filtering, crisp keyboard; the game ran "
                                   "at 30 Hz.";
        fixture.options_shown = true;
        fixture.options_enabled = true;
        fixture.enhancement_shown = ace;
        fixture.enhancement_enabled = ace;
        fixture.enhancement_on = ace;
        memset(&title, 0, sizeof(title));
        title.title = &fixture;
        title.title_index = 6u;
        title.logical_width = g_flow_width;
        title.logical_height = g_flow_height;
        return player_ui_screen_title(ui, &title);
    }
    if (which == FLOW_PAGE_ABOUT) {
        static char line[64];
        PlayerUiAboutModel about;
        player_ui_version_line(NK_PLAYER_VERSION, 1792713600LL, line, sizeof(line));
        memset(&about, 0, sizeof(about));
        about.version_line = line;
        about.build_commit = "0123abc";
        about.logical_width = g_flow_width;
        about.logical_height = g_flow_height;
        return player_ui_screen_about(ui, &about);
    }
    if (which == FLOW_PAGE_REMOVE) {
        static const PlayerUiRemoveItem items[] = {
            {"Built package", 3u * 1024u * 1024u}, {"Build cache", 512u * 1024u},
            {"Disc files Nakagawa copied", 40u * 1024u * 1024u}
        };
        PlayerUiRemoveModel remove;
        memset(&remove, 0, sizeof(remove));
        remove.title = "Synthetic Untested Fixture";
        remove.disc_id = "TEST00009";
        remove.has_saves = true;
        remove.saves_bytes = 2u * 1024u * 1024u;
        remove.has_disc_copy = true;
        remove.disc_copy_bytes = 700u * 1024u * 1024u;
        remove.items = items;
        remove.item_count = sizeof(items) / sizeof(items[0]);
        remove.logical_width = g_flow_width;
        remove.logical_height = g_flow_height;
        return player_ui_screen_remove(ui, &remove);
    }
    if (which == FLOW_PAGE_SAVES || which == FLOW_PAGE_SAVES_RESTORE ||
        which == FLOW_PAGE_SAVES_REPLACE) {
        /* #1883: a full page of backups, with Newer and Older, a status line
           and, in the other two cases, the question asked first. */
        static const PlayerUiSavesRow rows[PLAYER_UI_SAVES_ROW_CAP] = {
            {"2026-11-04 14:05:01", "Backed up, 120 KB"},
            {"2026-11-04 13:58:44 (2)", "Before a restore, 118 KB"},
            {"2026-11-03 21:30:00", "Before adding a save, 96 KB"},
            {"2026-11-01 09:12:10", "Before a removal, 1.2 MB"}
        };
        PlayerUiSavesModel saves;
        memset(&saves, 0, sizeof(saves));
        saves.title = "Synthetic Untested Fixture";
        saves.title_index = 0u;
        saves.has_saves = true;
        saves.saves_bytes = 2u * 1024u * 1024u;
        saves.rows = rows;
        saves.row_count = PLAYER_UI_SAVES_ROW_CAP;
        saves.first_row = 4u;
        saves.total = 12u;
        saves.status = "Restored the backup from 2026-11-04 14:05:01. Your saves from before are "
                       "the newest backup, and their folder is kept beside the save folder.";
        saves.status_kind = PLAYER_UI_NOTE_DONE;
        saves.ask = which == FLOW_PAGE_SAVES_RESTORE ? PLAYER_UI_SAVES_ASK_RESTORE
                  : which == FLOW_PAGE_SAVES_REPLACE ? PLAYER_UI_SAVES_ASK_REPLACE
                                                     : PLAYER_UI_SAVES_ASK_NONE;
        saves.ask_row = 1u;
        saves.ask_name = "ULUS99999DATA00";
        saves.logical_width = g_flow_width;
        saves.logical_height = g_flow_height;
        return player_ui_screen_saves(ui, &saves);
    }
    if (which == FLOW_PAGE_CHEATS || which == FLOW_PAGE_CHEATS_OFF ||
        which == FLOW_PAGE_CHEATS_NONE) {
        /* #2639: a full page of made-up cheats in every state a row has, with Previous and
           Next, the note of what a launch applies and a refused change; the same list with
           the Cheats setting off; and a game with no cheat file. */
        static const PlayerUiCheatsRow rows[PLAYER_UI_CHEATS_ROW_CAP] = {
            {"Synthetic counter stays full", "On", NULL, true, true},
            {"Synthetic timer stops", "Off", NULL, false, true},
            {"Synthetic patch", "Cannot run",
             "Line 14 of the file is code type 0xA (PPSSPP's vibration and shader codes), which is "
             "not supported.", false, false},
            {"Synthetic table fill", "On, cannot run",
             "Line 22 of the file would bring what the file's cheats do in one frame past the limit "
             "(16384 writes, 1048576 bytes, 16384 codes); turn another cheat off to use this one.",
             true, false}
        };
        PlayerUiCheatsModel cheats;
        memset(&cheats, 0, sizeof(cheats));
        cheats.title = "Synthetic Untested Fixture";
        cheats.title_index = 0u;
        cheats.switch_on = which != FLOW_PAGE_CHEATS_OFF;
        if (which == FLOW_PAGE_CHEATS_NONE) {
            cheats.lead = "No cheats for this game yet. Put your own CWCheat file at cheats/TEST00001.ini "
                          "in the user data folder, or get a cheat database in Settings > Online and "
                          "developer options.";
            cheats.note = "Cheats are on, and no cheat is turned on for this game.";
        } else {
            cheats.lead = "From your file cheats/TEST00001.ini. A change applies the next time the game "
                          "starts.";
            cheats.rows = rows;
            cheats.row_count = PLAYER_UI_CHEATS_ROW_CAP;
            cheats.first_row = 4u;
            cheats.total = 12u;
            if (which == FLOW_PAGE_CHEATS) {
                cheats.note = "Cheats on for this game: 1, and 1 more that cannot run. The game shows a "
                              "marker while they apply.";
                cheats.note_kind = PLAYER_UI_NOTE_WARNING;
                cheats.status = "This cheat cannot run: line 14 is code type 0xA (PPSSPP's vibration "
                                "and shader codes), which is not supported.";
                cheats.status_kind = PLAYER_UI_NOTE_WARNING;
            } else {
                cheats.note = "Cheats are off. Nothing here applies until you turn Cheats on.";
            }
        }
        cheats.logical_width = g_flow_width;
        cheats.logical_height = g_flow_height;
        return player_ui_screen_cheats(ui, &cheats);
    }
    if (which == FLOW_PAGE_TITLE_STEAM) {
        /* #2152: a disc's title page with all three of Add to Steam, Report a problem
           and Remove from library, and known issues under what to expect. */
        static PlayerUiTitle fixture;
        PlayerUiTitleModel title;
        fixture = k_titles[3];
        fixture.can_remove = true;
        fixture.can_add_to_steam = true;
        fixture.compatibility_tier = k_compatibility_cases[1].tier;
        fixture.compatibility_expect = k_compatibility_cases[1].expect;
        fixture.compatibility_known_issues = k_compatibility_cases[1].known_issues;
        memset(&title, 0, sizeof(title));
        title.title = &fixture;
        title.title_index = 3u;
        title.logical_width = g_flow_width;
        title.logical_height = g_flow_height;
        return player_ui_screen_title(ui, &title);
    }
    if (which == FLOW_PAGE_TITLE_ACH_256) {
        /* #1316: the largest set the player lists, 256 rows, every one with a badge picture
           (one synthetic 4 x 4 image), long two-line titles and long descriptions, half of
           them unlocked; the last row's title is short and unique. */
        static PlayerUiTitle fixture;
        static PlayerUiAchievementRow rows[PLAYER_ACHIEVEMENTS_LIST_MAX];
        static char titles[PLAYER_ACHIEVEMENTS_LIST_MAX][PLAYER_ACHIEVEMENT_TITLE_MAX];
        static uint8_t pixels[4u * 4u * 4u];
        static NkUiImage badge;
        PlayerUiTitleModel title;
        for (size_t i = 0u; i < sizeof(pixels); ++i) pixels[i] = (uint8_t)(i % 4u == 3u ? 255u : 96u);
        badge.width = 4u;
        badge.height = 4u;
        badge.rgba_pm = pixels;
        badge.serial = 0x2560001u;
        for (size_t i = 0u; i < PLAYER_ACHIEVEMENTS_LIST_MAX; ++i) {
            if (i + 1u == PLAYER_ACHIEVEMENTS_LIST_MAX) {
                (void)snprintf(titles[i], sizeof(titles[i]), "%s", "The last of 256");
            } else {
                (void)snprintf(titles[i], sizeof(titles[i]),
                               "Achievement %zu of 256 with a long synthetic title that runs "
                               "past one line and is cut to two",
                               i + 1u);
            }
            rows[i].title = titles[i];
            rows[i].description = "A long synthetic description that says what to do in the "
                                  "game, longer than one line of the row, so it is cut to one.";
            rows[i].points = (uint32_t)(1u + i % 50u);
            rows[i].unlocked = i < PLAYER_ACHIEVEMENTS_LIST_MAX / 2u;
            rows[i].badge = &badge;
        }
        fixture = k_titles[3];
        memset(&title, 0, sizeof(title));
        title.title = &fixture;
        title.title_index = 3u;
        title.logical_width = g_flow_width;
        title.logical_height = g_flow_height;
        title.achievements_status = "256 achievements available.";
        title.achievement_rows = rows;
        title.achievement_count = PLAYER_ACHIEVEMENTS_LIST_MAX;
        title.achievement_total = PLAYER_ACHIEVEMENTS_LIST_MAX;
        title.achievements_unlocked = PLAYER_ACHIEVEMENTS_LIST_MAX / 2u;
        title.achievements_points_unlocked = 3200u;
        title.achievements_points_total = 6400u;
        return player_ui_screen_title(ui, &title);
    }
    if (which == FLOW_PAGE_TITLE_TALL) {
        /* The title page at its tallest: the game starting (its progress card),
           the disc check's note, what to expect with known issues, the
           ENHANCEMENTS card at its fullest and the Add to Steam, Report and
           Remove row, with #2151's render notice above it all. It is taller
           than the room between the bars of a 1280 x 720 window at 100% text,
           so its body scrolls. */
        static PlayerUiTitle fixture;
        PlayerUiTitleModel title;
        fixture = k_titles[6];
        fixture.package_state = PLAYER_UI_PACKAGE_STARTING;
        fixture.disc_check_note = "Verified retail: this image matches a known good dump "
                                  "of the disc, byte for byte.";
        fixture.compatibility_tier = k_compatibility_cases[1].tier;
        fixture.compatibility_expect = k_compatibility_cases[1].expect;
        fixture.compatibility_known_issues = k_compatibility_cases[1].known_issues;
        fixture.ace_shown = true;
        fixture.ace_label = "Play mode: Ace";
        fixture.ace_in_effect = true;
        fixture.ace_enabled = true;
        fixture.ace_line =
            "Ace for this game: 60 FPS game logic, 16x texture filtering, crisp system text.";
        fixture.options_shown = true;
        fixture.options_enabled = true;
        fixture.ace_last_session = "Last session: 16x filtering; the game ran at 30 Hz.";
        fixture.enhancement_shown = true;
        fixture.enhancement_enabled = true;
        fixture.can_remove = true;
        fixture.can_add_to_steam = true;
        memset(&title, 0, sizeof(title));
        title.title = &fixture;
        title.title_index = 6u;
        title.logical_width = g_flow_width;
        title.logical_height = g_flow_height;
        title.render_notice_heading = "Drawn in software";
        title.render_notice_text =
            "Vulkan did not start on this PC, so this game is drawn in software and shown "
            "in a basic Windows window. The Internal resolution setting has no effect, and "
            "the game may run slower. Updating the graphics driver may help.";
        return player_ui_screen_title(ui, &title);
    }
    if (which == FLOW_PAGE_STEAM || which == FLOW_PAGE_STEAM_ACCOUNTS ||
        which == FLOW_PAGE_STEAM_BLOCKED) {
        /* #2152: one account with the longest result (an update, with its backup, in a
           portable copy); four accounts with long names and Steam running; and no
           Steam at all. */
        static const char *const one[] = {"Synthetic Player One"};
        static const char *const four[] = {
            "Synthetic Player With A Rather Long Steam Name", "Account 20003",
            "Second Synthetic Player", "Synthetic Fourth"};
        PlayerUiSteamModel steam;
        memset(&steam, 0, sizeof(steam));
        steam.title = "Synthetic Untested Fixture";
        steam.title_index = 3u;
        steam.command = "nakagawa_player.exe --launch-title=TEST00005 "
                        "\"--user-data-root=%USERPROFILE%\\Games\\Nakagawa data\"";
        if (which == FLOW_PAGE_STEAM) {
            steam.accounts = one;
            steam.account_count = 1u;
            steam.portable = true;
            steam.status = "Updated Synthetic Untested Fixture in Steam: its shortcut now starts "
                           "this Nakagawa folder. Its play time and collections stay. Start "
                           "Steam to use it; no restart is needed. Steam's list from before is "
                           "saved as %USERPROFILE%\\Steam\\userdata\\20002\\config\\"
                           "shortcuts.vdf.nakagawa-backup-20261108-090000.";
            steam.status_kind = PLAYER_UI_NOTE_DONE;
        } else if (which == FLOW_PAGE_STEAM_ACCOUNTS) {
            steam.accounts = four;
            steam.account_count = 4u;
            steam.chosen = 2u;
            steam.status = "Steam is running, so nothing was changed: Steam rewrites its list "
                           "of games when it exits. Exit Steam (Steam menu, Exit), then choose "
                           "Add to Steam again. Nakagawa never closes Steam. No restart is "
                           "needed after that: Steam reads the shortcut when it starts.";
            steam.status_kind = PLAYER_UI_NOTE_WARNING;
        } else {
            steam.blocked = "Steam wasn't found for this user, so nothing was "
                            "added. Install Steam and sign in once, then try again.";
        }
        steam.logical_width = g_flow_width;
        steam.logical_height = g_flow_height;
        return player_ui_screen_steam(ui, &steam);
    }
    if (which == FLOW_PAGE_TITLE_ANDROID) {
        /* #3956: a disc's title page with Add to Steam, Build for Android, Report a problem
           and Remove from library in one row. */
        static PlayerUiTitle fixture;
        PlayerUiTitleModel title;
        fixture = k_titles[3];
        fixture.can_remove = true;
        fixture.can_add_to_steam = true;
        fixture.can_build_for_android = true;
        memset(&title, 0, sizeof(title));
        title.title = &fixture;
        title.title_index = 3u;
        title.logical_width = g_flow_width;
        title.logical_height = g_flow_height;
        return player_ui_screen_title(ui, &title);
    }
    if (which == FLOW_PAGE_ANDROID || which == FLOW_PAGE_ANDROID_BUILDING ||
        which == FLOW_PAGE_ANDROID_READY || which == FLOW_PAGE_ANDROID_FAILED ||
        which == FLOW_PAGE_ANDROID_NDK) {
        /* #3956: no APK yet; building with a long APK name; the result card with a long
           folder; a refusal with its log; and the NDK screen. */
        PlayerUiAndroidModel android;
        memset(&android, 0, sizeof(android));
        android.title = "Synthetic Untested Fixture";
        android.title_index = 3u;
        if (which != FLOW_PAGE_ANDROID) {
            android.apk_name = "nakagawa-android-arm64-synthetic-build-with-a-long-name.apk";
        }
        if (which == FLOW_PAGE_ANDROID_BUILDING) {
            android.stage = PLAYER_UI_ANDROID_BUILDING;
            android.progress = "Compiling the game for arm64";
            android.parts_done = 12u;
            android.parts_total = 48u;
        } else if (which == FLOW_PAGE_ANDROID_READY) {
            android.stage = PLAYER_UI_ANDROID_READY;
            android.folder = "D:\\Games\\Nakagawa portable copy\\Nakagawa data\\exports"
                             "\\android\\TEST00005";
        } else if (which == FLOW_PAGE_ANDROID_FAILED) {
            android.stage = PLAYER_UI_ANDROID_FAILED;
            android.problem = "the APK has no libSDL3.so for arm64-v8a, so the game can't be "
                              "linked for it. Choose the Nakagawa APK from the release page.";
            android.log_path = "D:\\Games\\Nakagawa portable copy\\Nakagawa data\\logs"
                               "\\build_TEST00005_android.log";
        } else if (which == FLOW_PAGE_ANDROID_NDK) {
            android.stage = PLAYER_UI_ANDROID_NDK_MISSING;
        }
        android.logical_width = g_flow_width;
        android.logical_height = g_flow_height;
        return player_ui_screen_android(ui, &android);
    }
    if (which == FLOW_PAGE_QUEUE || which == FLOW_PAGE_QUEUE_PAUSED ||
        which == FLOW_PAGE_QUEUE_HELD || which == FLOW_PAGE_QUEUE_TOOLS_CANCELLED) {
        /* The build queue: the one building, a full page of games that wait,
           the page line and its buttons, and Pause, or Resume when paused (a
           build that could not start, or the person's Pause while one builds). */
        static const PlayerUiQueueRow rows[PLAYER_UI_QUEUE_ROW_CAP] = {
            {"Synthetic Showcase Scene with a Long Name That Has to Be Cut Short",
             "Building 40%", 0u, true, false, false},
            {"Synthetic Showcase Breakout", "Next", 1u, false, false, true},
            {"Synthetic Experimental Fixture", "Waiting", 2u, false, true, true},
            {"Synthetic Untested Fixture", "Waiting", 3u, false, true, true}
        };
        PlayerUiQueueRow page[PLAYER_UI_QUEUE_ROW_CAP];
        PlayerUiQueueModel queue;
        memcpy(page, rows, sizeof(page));
        /* As the launcher labels it: a paused queue's next game reads Paused. */
        if (which != FLOW_PAGE_QUEUE) page[1].status = "Paused";
        memset(&queue, 0, sizeof(queue));
        queue.rows = page;
        queue.row_count = PLAYER_UI_QUEUE_ROW_CAP;
        queue.first_row = 0u;
        queue.total = 9u;
        queue.paused = which == FLOW_PAGE_QUEUE_PAUSED;
        queue.held = which == FLOW_PAGE_QUEUE_HELD;
        queue.building = true;
        if (which == FLOW_PAGE_QUEUE_TOOLS_CANCELLED) {
            /* The first game still waits, with no build running. */
            queue.rows = page + 1;
            queue.row_count = queue.total = 2u;
            page[2].can_move_down = false;
            queue.building = false;
            queue.paused = true;
            queue.tools_cancelled = true;
        }
        queue.logical_width = g_flow_width;
        queue.logical_height = g_flow_height;
        return player_ui_screen_queue(ui, &queue);
    }
    if (which == FLOW_PAGE_STOP) {
        PlayerUiStopModel stop;
        memset(&stop, 0, sizeof(stop));
        stop.title = "Synthetic Showcase Scene";
        stop.title_index = 0u;
        stop.logical_width = g_flow_width;
        stop.logical_height = g_flow_height;
        return player_ui_screen_stop(ui, &stop);
    }
    if (which == FLOW_CONSENT_FULL) {
        PlayerUiPrereqModel pre;
        unsigned long long total = 0u;
        for (size_t i = 0u; i < sizeof(g_full_prereqs) / sizeof(g_full_prereqs[0]); ++i) {
            g_full_prereqs[i] = k_prereqs[i % 3u];
            g_full_prereqs[i].name = "synthetic-ucrt-x86_64-toolchain-component-with-a-long-name";
            total += g_full_prereqs[i].bytes;
        }
        memset(&pre, 0, sizeof(pre));
        pre.items = g_full_prereqs;
        pre.item_count = sizeof(g_full_prereqs) / sizeof(g_full_prereqs[0]);
        pre.total_bytes = total;
        pre.logical_width = g_flow_width;
        pre.logical_height = g_flow_height;
        return player_ui_screen_prereq(ui, &pre);
    }
    if (which == FLOW_CONSENT_REPAIR) {
        PlayerUiPrereqModel pre;
        memset(&pre, 0, sizeof(pre));
        pre.repair = true;
        pre.items = k_prereqs;
        pre.item_count = sizeof(k_prereqs) / sizeof(k_prereqs[0]);
        pre.total_bytes = 53481472ull;
        pre.logical_width = g_flow_width;
        pre.logical_height = g_flow_height;
        return player_ui_screen_prereq(ui, &pre);
    }
    return none;
}

/* The two words of a long build failure reason that no box wraps on its own: a path of folders
   and a run of letters with no break in it. The reason is exactly `bytes` long: a lead, both
   words, plain sentences, and END-OF-REASON last (#4662). */
#define ERROR_REASON_PATH \
    "C:/synthetic/work/games/generated/synthetic_recomp_unit_0001/nested_folder_name/" \
    "synthetic_module_recomp_0007.c:1204:17:"
#define ERROR_REASON_RUN \
    "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz" \
    "abcdefghijklmnopqrstuvwxyz"
#define ERROR_REASON_END "END-OF-REASON"

static const char *error_long_reason(size_t bytes) {
    static char reasons[2][2100];
    static const char lead[] = "compile error at " ERROR_REASON_PATH " " ERROR_REASON_RUN " ";
    static const char filler[] = "note: see the build log for the rest of this diagnostic. ";
    char *out = bytes == 591u ? reasons[0] : reasons[1];
    size_t used = sizeof(lead) - 1u;
    size_t tail = sizeof(ERROR_REASON_END) - 1u;
    if (bytes != 591u && bytes != 2047u) return "";
    if (out[0] != '\0') return out;
    memcpy(out, lead, used);
    for (size_t at = 0u; used + tail < bytes; ++used, ++at) {
        out[used] = filler[at % (sizeof(filler) - 1u)];
    }
    if (out[used - 1u] != ' ') out[used - 1u] = ' ';
    memcpy(out + used, ERROR_REASON_END, tail);
    out[used + tail] = '\0';
    return out;
}

static FlowCase g_flow_case;

static PlayerUiAction draw_flow_case(NkUi *ui, FlowCase which) {
    PlayerUiAction none = {PLAYER_UI_ACTION_NONE, PLAYER_UI_PRIMARY_NONE, 0u, -1};
    if (which == FLOW_FAILED_FRAME) {
        NkUiLayout open;
        memset(&open, 0, sizeof(open));
        (void)draw_flow_case(ui, FLOW_BUILD);
        /* Left open on purpose: nk_ui_end closes it and fails the frame. */
        (void)nk_ui_begin_container(ui, NK_UI_ID(NK_UI_ID_SCREEN_FLOW, 0xFFFFFFu), &open, NULL);
        return none;
    }
    if (which == FLOW_NICKNAME_FIRST || which == FLOW_NICKNAME_FULL ||
        which == FLOW_NICKNAME_REFUSED) {
        /* #2197: the nickname editor and its on-screen keyboard: the first-launch
           prompt with nothing typed, Settings' editor with all 32 bytes used (the
           widest text), and an empty Done refused (the note makes it the tallest). */
        static char typed[NK_NICKNAME_MAX_BYTES + 1u];
        static UiKeyboard keyboard;
        PlayerUiNicknameModel nickname;
        (void)snprintf(typed, sizeof(typed), "%s",
                       which == FLOW_NICKNAME_FULL ? "WWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWW" : "");
        ui_keyboard_init(&keyboard, typed, NK_NICKNAME_MAX_BYTES, player_ui_nickname_accepts,
                         NULL);
        memset(&nickname, 0, sizeof(nickname));
        nickname.first_launch = which == FLOW_NICKNAME_FIRST;
        nickname.keyboard = &keyboard;
        nickname.current = "Player";
        nickname.refused = which == FLOW_NICKNAME_REFUSED;
        if (nickname.refused && g_server_refused_reason != NULL) {
            nickname.server_mode = true;
            nickname.refused_reason = g_server_refused_reason;
        }
        nickname.logical_width = g_flow_width;
        nickname.logical_height = g_flow_height;
        return player_ui_screen_nickname(ui, &nickname);
    }
    if (which == FLOW_RA_PASSWORD) {
        /* #1316: RetroAchievements' password editor with a password typed. */
        static char typed[PLAYER_UI_RA_PASSWORD_MAX + 1u];
        static UiKeyboard keyboard;
        PlayerUiNicknameModel editor;
        (void)snprintf(typed, sizeof(typed), "%s", "hunter2 s\xc3\xa9" "cret");
        ui_keyboard_init(&keyboard, typed, PLAYER_UI_RA_PASSWORD_MAX,
                         player_ui_ra_password_accepts, NULL);
        memset(&editor, 0, sizeof(editor));
        editor.ra_password_mode = true;
        editor.keyboard = &keyboard;
        editor.logical_width = g_flow_width;
        editor.logical_height = g_flow_height;
        return player_ui_screen_nickname(ui, &editor);
    }
    if (which == FLOW_ERROR_STOP || which == FLOW_ERROR_CRASH) {
        /* #1282: a game that stopped early, with Restart game and Copy details,
           and Report this game: a known cause leads with its issue (the stop),
           an unknown one with the report (the crash). */
        PlayerUiErrorModel error;
        memset(&error, 0, sizeof(error));
        error.badge = which == FLOW_ERROR_STOP ? "Game stopped" : "Game closed";
        error.title = which == FLOW_ERROR_STOP ? "Game stopped early"
                                               : "Game closed unexpectedly";
        error.message = "The game needed ad hoc wireless play that this version can't run yet.";
        error.details = "Stopped at a synthetic boundary (not supported yet).";
        error.recovery_label = "Back to library";
        error.retry_label = "Restart game";
        error.copy_available = true;
        error.report_available = true;
        error.known_issue = which == FLOW_ERROR_STOP ? 308u : 0u;
        error.logical_width = g_flow_width;
        error.logical_height = g_flow_height;
        return player_ui_screen_error(ui, &error);
    }
    if (which == FLOW_CONTROLLER_AIM || which == FLOW_CONTROLLER_AIM_ON ||
        which == FLOW_CONTROLLER_KEYS_AIM_ON) {
        return draw_controller_case(ui, which);
    }
    if (which >= FLOW_PAGE_LIBRARY) return draw_page_case(ui, which);
    if (which >= FLOW_DEVLOG) return draw_developer_log_case(ui, which);
    if (which >= FLOW_CONTROLLER) return draw_controller_case(ui, which);
    if (which >= FLOW_SETTINGS) return draw_settings_case(ui, which);
    if (which >= FLOW_DISC_CHECKING) return draw_disc_case(ui, which);
    if (which >= FLOW_WIZ_WELCOME) return draw_wizard_case(ui, which);
    if (which == FLOW_BUILD || which == FLOW_BUILT || which == FLOW_BUILD_PARTS ||
        which == FLOW_CANCEL_BUILD) {
        PlayerUiBuildModel build;
        memset(&build, 0, sizeof(build));
        build.title_line = "Synthetic Showcase Scene (TEST00007)";
        build.stage = which == FLOW_BUILT ? 4 : 2;
        build.built = which == FLOW_BUILT;
        build.asking_cancel = which == FLOW_CANCEL_BUILD;
        build.fraction = which == FLOW_BUILD_PARTS ? 0.25f : -1.0f;
        build.message = which == FLOW_BUILD_PARTS
            ? "Compiling part 4 of 12"
            : "Compiling the translated game for this PC.";
        build.notice = which == FLOW_BUILD_PARTS
            ? "Building uses most of your PC's power for a few minutes, so other apps "
              "may feel slower until it finishes."
            : NULL;
        build.speed_line = which == FLOW_BUILD_PARTS
            ? "Build speed: Balanced. 6 parts at a time, as many as the free memory allows "
              "(14.2 GB free)."
            : NULL;
        build.queue_line = which == FLOW_BUILD_PARTS
            ? "Then 12 more games from the build queue." : NULL;
        build.elapsed_ms = 83400u;
        build.lines[0] = "[compile] 1204 of 3311 functions";
        build.lines[1] = "[compile] chunk 12 of 31";
        build.lines[2] = "[compile] chunk 13 of 31";
        build.line_count = 3u;
        build.logical_width = g_flow_width;
        build.logical_height = g_flow_height;
        return player_ui_screen_build(ui, &build);
    }
    if (which == FLOW_CONSENT || which == FLOW_PROGRESS || which == FLOW_CANCEL_DOWNLOAD) {
        PlayerUiPrereqModel pre;
        memset(&pre, 0, sizeof(pre));
        pre.in_progress = which != FLOW_CONSENT;
        pre.asking_cancel = which == FLOW_CANCEL_DOWNLOAD;
        pre.items = k_prereqs;
        pre.item_count = sizeof(k_prereqs) / sizeof(k_prereqs[0]);
        pre.total_bytes = 53481472ull;
        pre.current_item = "synthetic-compiler";
        pre.item_received_bytes = 20971520ull;
        pre.item_total_bytes = 52428800ull;
        pre.total_received_bytes = 20971520ull;
        pre.logical_width = g_flow_width;
        pre.logical_height = g_flow_height;
        return player_ui_screen_prereq(ui, &pre);
    }
    if (which == FLOW_ERROR) {
        PlayerUiErrorModel error;
        memset(&error, 0, sizeof(error));
        error.badge = "PACKAGE_BUILD_FAILED";
        error.title = "The package could not be built";
        error.failed_stage = "Compile";
        error.message = "The compiler stopped before the package was written.";
        error.details = "Synthetic details: a source-owned fixture error, shown as data.";
        error.log_path = "C:/synthetic/logs/build.log";
        error.recovery_label = "BACK TO LIBRARY";
        error.logical_width = g_flow_width;
        error.logical_height = g_flow_height;
        return player_ui_screen_error(ui, &error);
    }
    if (which == FLOW_ERROR_LONG) {
        /* A message of about 600 characters, more than four lines on the card
           (#2071 moved this case here from the old renderer's tests). */
        static const char long_message[] =
            "Build setup could not continue because a required file was missing. "
            "Check the message, follow the suggested recovery steps, and try again. "
            "If the application files are incomplete, reinstall the app and keep "
            "its folder together. Return to the library after correcting the issue. "
            "This final sentence confirms the full message remains visible beyond "
            "the old four-line limit. Keep every recovery step on this card so the "
            "player can read the complete instruction before leaving this screen.";
        PlayerUiErrorModel error;
        memset(&error, 0, sizeof(error));
        error.badge = "Problem";
        error.title = "Synthetic Long Error";
        error.message = long_message;
        error.recovery_label = "Back to library";
        error.logical_width = g_flow_width;
        error.logical_height = g_flow_height;
        return player_ui_screen_error(ui, &error);
    }
    if (which == FLOW_ERROR_REASON_591 || which == FLOW_ERROR_REASON_2047) {
        /* #4662: a build failure whose reason is a compiler diagnostic, with a path and a run
           of letters no wider box can hold on one line. Synthetic text, no game data. */
        PlayerUiErrorModel error;
        memset(&error, 0, sizeof(error));
        error.badge = "PACKAGE_BUILD_FAILED";
        error.title = "The package could not be built";
        error.message = "The compiler stopped before the package was written.";
        error.details = error_long_reason(which == FLOW_ERROR_REASON_591 ? 591u : 2047u);
        error.log_path = "synthetic/logs/build.log";
        error.recovery_label = "Back to library";
        error.retry_label = "Try again";
        error.copy_available = true;
        error.logical_width = g_flow_width;
        error.logical_height = g_flow_height;
        return player_ui_screen_error(ui, &error);
    }
    return none;
}

static bool append_text(char *out, size_t cap, size_t *used,
                        const char *text, size_t length) {
    if (out == NULL || used == NULL || text == NULL ||
        length > cap || *used > cap - length) {
        return false;
    }
    memcpy(out + *used, text, length);
    *used += length;
    return true;
}

static const PlayerUiAboutModel *g_about_case;

static bool append_case(char *out, size_t cap, size_t *used,
                        const char *name, NkUi *ui,
                        const PlayerUiLibraryModel *library,
                        const PlayerUiTitleModel *title) {
    const NkUiDrawList *draw;
    size_t dumped;
    static char dump[CASE_DUMP_CAP];
    int written = snprintf(dump, sizeof(dump), "--- %s ---\n", name);
    if (written < 0 || (size_t)written >= sizeof(dump) ||
        !append_text(out, cap, used, dump, (size_t)written)) {
        return false;
    }
    nk_ui_begin(ui, 0.0);
    if (g_flow_case != FLOW_NONE) {
        (void)draw_flow_case(ui, g_flow_case);
    } else if (library != NULL) {
        (void)player_ui_screen_library(ui, library);
    } else if (title != NULL) {
        (void)player_ui_screen_title(ui, title);
    } else {
        (void)player_ui_screen_about(ui, g_about_case);
    }
    draw = end_frame(ui);
    if (draw == NULL) return false;
    dumped = nk_ui_dump(ui, dump, sizeof(dump));
    /* A cut dump reports the length it needed, past the buffer's end. */
    if (dumped >= sizeof(dump)) return false;
    while (dumped > 0u &&
           (dump[dumped - 1u] == '\n' || dump[dumped - 1u] == '\r')) {
        --dumped;
    }
    if (!append_text(out, cap, used, dump, dumped) ||
        !append_text(out, cap, used, "\n", 1u)) {
        return false;
    }
    return true;
}

/* Return the x extent of the dump row for element id, or false if it is absent. */
static bool dump_row_x_extent(const char *dump, NkUiId id, int *out_x0, int *out_x1) {
    char prefix[16];
    const char *row = dump;
    (void)snprintf(prefix, sizeof(prefix), "%08X RECT ", (unsigned)id);
    while (row != NULL && *row != '\0') {
        if (strncmp(row, prefix, strlen(prefix)) == 0) {
            int x0 = 0, y0 = 0, x1 = 0;
            if (sscanf(row + strlen(prefix), "%d %d %d", &x0, &y0, &x1) == 3) {
                *out_x0 = x0;
                *out_x1 = x1;
                return true;
            }
        }
        row = strchr(row, '\n');
        if (row != NULL) ++row;
    }
    return false;
}

/* While the compile stage counts its parts, the build card's bar is filled to the
   compiled share instead of sweeping. */
static void test_build_bar_shows_compiled_parts(void) {
    static char out[CASE_DUMP_CAP];
    size_t used = 0u;
    NkUiConfig config;
    NkUi *ui;
    NkUiTextBackend text = screen_test_text_backend();
    int track_x0 = 0, track_x1 = 0, fill_x0 = 0, fill_x1 = 0;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create the build-card UI");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);
    g_flow_case = FLOW_BUILD_PARTS;
    CHECK(append_case(out, sizeof(out), &used, "flow-build-parts", ui, NULL, NULL),
          "draw the build card with a part count");
    g_flow_case = FLOW_NONE;
    nk_ui_destroy(ui);
    CHECK(dump_row_x_extent(out, 0x60000040u, &track_x0, &track_x1),
          "the build card draws its progress track");
    CHECK(dump_row_x_extent(out, nk_ui_child_id(0x60000040u, 2u), &fill_x0, &fill_x1),
          "the build card fills its progress track");
    CHECK(fill_x0 == track_x0, "the compiled share starts at the track's left edge");
    {
        int expected = (track_x1 - track_x0) / 4;
        int width = fill_x1 - fill_x0;
        CHECK(width >= expected - 1 && width <= expected + 1,
              "a quarter of the parts fills a quarter of the track");
    }
    CHECK(strstr(out, "\"Compiling part 4 of 12\"") != NULL,
          "the build card names the part being compiled");
    {
        /* The note sits under the bar in the same muted colour as the elapsed time:
           body text, not a warning. */
        const char *notice = strstr(out, "60000044 TEXT ");
        const char *elapsed = strstr(out, "60000043 TEXT ");
        CHECK(notice != NULL && strstr(notice, "other apps may feel slower") != NULL,
              "the build card notes that other apps may feel slower");
        CHECK(elapsed != NULL, "the build card draws its elapsed time");
        if (notice != NULL && elapsed != NULL) {
            int notice_y = 0, bar_y = 0, x0 = 0, x1 = 0;
            char notice_rgba[9] = "", elapsed_rgba[9] = "";
            CHECK(sscanf(notice + 14, "%*d %d %*d %*d %8s", &notice_y, notice_rgba) == 2 &&
                  sscanf(elapsed + 14, "%*d %*d %*d %*d %8s", elapsed_rgba) == 1,
                  "read the note's and the elapsed time's rows");
            CHECK(strcmp(notice_rgba, elapsed_rgba) == 0,
                  "the note is drawn in the muted colour");
            {
                char prefix[16];
                const char *row;
                (void)snprintf(prefix, sizeof(prefix), "%08X RECT ", 0x60000040u);
                row = strstr(out, prefix);
                CHECK(row != NULL && sscanf(row + strlen(prefix), "%d %d %d", &x0, &bar_y, &x1) == 3,
                      "read the progress track's row");
            }
            CHECK(notice_y > bar_y, "the note sits under the progress bar");
        }
    }
    {
        /* Settings > Build speed: the card names the speed, the job count and what bound
           it, in the muted colour, between the bar and the note. */
        const char *speed = strstr(out, "60000045 TEXT ");
        const char *notice = strstr(out, "60000044 TEXT ");
        const char *elapsed = strstr(out, "60000043 TEXT ");
        CHECK(speed != NULL && strstr(speed, "Build speed: Balanced. 6 parts at a time") != NULL,
              "the build card names the build speed and its job count");
        if (speed != NULL && notice != NULL && elapsed != NULL) {
            int speed_y = 0, notice_y = 0;
            char speed_rgba[9] = "", elapsed_rgba[9] = "";
            CHECK(sscanf(speed + 14, "%*d %d %*d %*d %8s", &speed_y, speed_rgba) == 2 &&
                  sscanf(notice + 14, "%*d %d", &notice_y) == 1 &&
                  sscanf(elapsed + 14, "%*d %*d %*d %*d %8s", elapsed_rgba) == 1,
                  "read the speed line's, the note's and the elapsed time's rows");
            CHECK(strcmp(speed_rgba, elapsed_rgba) == 0, "the speed line is muted");
            CHECK(speed_y < notice_y, "the speed line comes before the note");
        }
    }
    /* Cleared whole: the plain card's dump is shorter, and the absence checks below must
       not read the tail of the one above. */
    memset(out, 0, sizeof(out));
    used = 0u;
    {
        NkUi *plain = screen_ui_create(&config);
        CHECK(plain != NULL, "create the plain build-card UI");
        if (plain != NULL) {
            set_test_viewport(plain, 1280, 800);
            g_flow_case = FLOW_BUILD;
            CHECK(append_case(out, sizeof(out), &used, "flow-build-running", plain, NULL, NULL) &&
                      used < sizeof(out),
                  "draw the build card without a part count");
            g_flow_case = FLOW_NONE;
            nk_ui_destroy(plain);
            CHECK(strstr(out, "60000044 TEXT ") == NULL,
                  "a build without a note draws none");
            CHECK(strstr(out, "60000045 TEXT ") == NULL,
                  "a build without a speed line draws none");
        }
    }
}

static bool build_library_golden(char *out, size_t cap, size_t *used) {
    NkUiConfig config;
    NkUi *ui;
    PlayerUiLibraryModel model;
    NkUiTextBackend text = screen_test_text_backend();
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    if (ui == NULL) return false;
    set_test_viewport(ui, 1280, 800);
    set_still_prefs(ui, NK_UI_PROMPT_NEUTRAL);
    memset(&model, 0, sizeof(model));
    model.page_size = player_ui_library_page_size(1280.0f, 800.0f, &model.columns);
    model.logical_width = 1280.0f;
    model.logical_height = 800.0f;
    CHECK(model.columns == 4u && model.page_size == 8u,
          "a 1280x800 window shows two rows of four cards");
    if (!append_case(out, cap, used, "library-empty", ui, &model, NULL)) {
        nk_ui_destroy(ui);
        return false;
    }
    model.titles = &k_titles[0];
    model.title_count = 1u;
    if (!append_case(out, cap, used, "library-one", ui, &model, NULL)) {
        nk_ui_destroy(ui);
        return false;
    }
    model.titles = k_titles;
    model.title_count = sizeof(k_titles) / sizeof(k_titles[0]);
    model.page_label = "Page 1 of 2";
    if (!append_case(out, cap, used, "library-many-statuses", ui, &model, NULL) ||
        !append_case(out, cap, used, "library-many-statuses-layout", ui,
                     &model, NULL)) {
        nk_ui_destroy(ui);
        return false;
    }
    nk_ui_focus(ui, PLAYER_UI_ID_LIBRARY_ITEM(0u));
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_library(ui, &model);
    if (end_frame(ui) == NULL) {
        nk_ui_destroy(ui);
        return false;
    }
    {
        NkUiEvent move;
        memset(&move, 0, sizeof(move));
        move.type = NK_UI_EV_NAV;
        move.dir = NK_UI_DIR_RIGHT;
        nk_ui_push_event(ui, &move);
    }
    if (!append_case(out, cap, used, "library-focus-moved", ui, &model, NULL)) {
        nk_ui_destroy(ui);
        return false;
    }
    CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_LIBRARY_ITEM(1u),
          "right navigation moves focus to the adjacent title card");
    {
        /* Each later press moves on from where focus is now: right, right
           again, then left back. */
        static const NkUiNavDir dirs[3] = {NK_UI_DIR_RIGHT, NK_UI_DIR_LEFT, NK_UI_DIR_LEFT};
        static const size_t expect[3] = {2u, 1u, 0u};
        for (size_t step = 0u; step < 3u; ++step) {
            NkUiEvent move;
            memset(&move, 0, sizeof(move));
            move.type = NK_UI_EV_NAV;
            move.dir = dirs[step];
            nk_ui_push_event(ui, &move);
            nk_ui_begin(ui, 0.0);
            (void)player_ui_screen_library(ui, &model);
            (void)end_frame(ui);
            CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_LIBRARY_ITEM(expect[step]),
                  "repeated navigation keeps moving from the current card");
        }
        nk_ui_focus(ui, PLAYER_UI_ID_LIBRARY_ITEM(1u));
    }
    /* The prompt bar in each input mode: keyboard and mouse, then a pad. */
    set_still_prefs(ui, NK_UI_PROMPT_KEYCAPS);
    if (!append_case(out, cap, used, "library-prompts-keyboard", ui, &model, NULL)) {
        nk_ui_destroy(ui);
        return false;
    }
    set_still_prefs(ui, NK_UI_PROMPT_LETTERS_A_SOUTH);
    if (!append_case(out, cap, used, "library-prompts-controller", ui, &model, NULL)) {
        nk_ui_destroy(ui);
        return false;
    }
    set_still_prefs(ui, NK_UI_PROMPT_NEUTRAL);
    /* The demos that come with Nakagawa sit under TEST THIS PC: under the
       first-start card while there are no games, under the grid once there are. */
    nk_ui_focus(ui, 0u);
    model.titles = k_demo_only_titles;
    model.title_count = sizeof(k_demo_only_titles) / sizeof(k_demo_only_titles[0]);
    model.page_label = NULL;
    model.page_size = player_ui_library_page_size_with_demos(1280.0f, 800.0f, 2u,
                                                             &model.columns);
    if (!append_case(out, cap, used, "library-demos-no-games", ui, &model, NULL)) {
        nk_ui_destroy(ui);
        return false;
    }
    model.titles = k_demo_titles;
    model.title_count = sizeof(k_demo_titles) / sizeof(k_demo_titles[0]);
    nk_ui_focus(ui, PLAYER_UI_ID_LIBRARY_ITEM(1u));
    if (!append_case(out, cap, used, "library-demos-with-games", ui, &model, NULL)) {
        nk_ui_destroy(ui);
        return false;
    }
    /* The build queue's line: its count and Queue, which opens it. */
    nk_ui_focus(ui, 0u);
    model.titles = k_titles;
    model.title_count = sizeof(k_titles) / sizeof(k_titles[0]);
    model.page_size = player_ui_library_page_size(1280.0f, 800.0f, &model.columns);
    model.page_label = "Page 1 of 2";
    model.rebuild_notice = "Building 1 of 3";
    model.rebuild_notice_offers_queue = true;
    if (!append_case(out, cap, used, "library-build-queue", ui, &model, NULL)) {
        nk_ui_destroy(ui);
        return false;
    }
    nk_ui_destroy(ui);
    return true;
}

/* Run one Library frame and return its dump (the draw list as text). */
static const char *library_frame_dump(NkUi *ui, const PlayerUiLibraryModel *model,
                                      PlayerUiAction *action_out) {
    static char dump[CASE_DUMP_CAP];
    PlayerUiAction action;
    nk_ui_begin(ui, 0.0);
    action = player_ui_screen_library(ui, model);
    if (action_out != NULL) *action_out = action;
    (void)end_frame(ui);
    /* A failed or cut frame fails the run here: its "no X" checks would pass on it. */
    if (dump_frame(ui, dump, sizeof(dump)) >= sizeof(dump) || !g_ended_ok) return "";
    return dump;
}

/* A wide window centres the library in a column of at most 1600 px: at
   1920 x 1080 the six columns run from x 160 to 1760; at 1280 nothing moves. */
static void test_library_centres_in_a_wide_window(void) {
    NkUiConfig config;
    NkUi *ui;
    PlayerUiLibraryModel model;
    NkUiTextBackend text = screen_test_text_backend();
    NkUiViewport viewport = {1920, 1080, 1.0f, 0, 100, 1280.0f, 720.0f};
    const char *dump;
    int x0 = 0;
    int x1 = 0;
    int last_x0 = 0;
    int last_x1 = 0;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create a context for the wide library");
    if (ui == NULL) return;
    nk_ui_set_viewport(ui, &viewport);
    memset(&model, 0, sizeof(model));
    model.titles = k_titles;
    model.title_count = sizeof(k_titles) / sizeof(k_titles[0]);
    model.page_size = player_ui_library_page_size(1920.0f, 1080.0f, &model.columns);
    model.logical_width = 1920.0f;
    model.logical_height = 1080.0f;
    dump = library_frame_dump(ui, &model, NULL);
    CHECK(model.columns == 6u, "a 1920 px window still shows six columns");
    CHECK(dump_row_x_extent(dump, PLAYER_UI_ID_LIBRARY_ITEM(0u), &x0, &x1) &&
              dump_row_x_extent(dump, PLAYER_UI_ID_LIBRARY_ITEM(5u), &last_x0, &last_x1) &&
              x0 == 160 && last_x1 == 1760,
          "the grid is centred in a 1600 px column");
    nk_ui_destroy(ui);
}

/* The library's SORT button names the sort and asks for the next one; there
   is none without games or without a sort. */
static void test_library_sort_button(void) {
    NkUiConfig config;
    NkUi *ui;
    PlayerUiLibraryModel model;
    PlayerUiAction action;
    NkUiTextBackend text = screen_test_text_backend();
    const char *dump;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create a context for the sort button");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);
    memset(&model, 0, sizeof(model));
    model.titles = k_titles;
    model.title_count = sizeof(k_titles) / sizeof(k_titles[0]);
    model.page_size = player_ui_library_page_size(1280.0f, 800.0f, &model.columns);
    model.logical_width = 1280.0f;
    model.logical_height = 800.0f;
    dump = library_frame_dump(ui, &model, NULL);
    CHECK(strstr(dump, "SORT:") == NULL, "no sort, no SORT button");
    model.sort_label = "Recently played";
    dump = library_frame_dump(ui, &model, NULL);
    CHECK(strstr(dump, "\"SORT: RECENTLY PLAYED\"") != NULL,
          "the SORT button names the sort");
    nk_ui_focus(ui, PLAYER_UI_ID_LIBRARY_SORT);
    {
        NkUiEvent activate;
        memset(&activate, 0, sizeof(activate));
        activate.type = NK_UI_EV_ACTIVATE;
        activate.down = true;
        nk_ui_push_event(ui, &activate);
    }
    (void)library_frame_dump(ui, &model, &action);
    CHECK(action.kind == PLAYER_UI_ACTION_CYCLE_SORT, "SORT asks for the next sort");
    model.titles = NULL;
    model.title_count = 0u;
    dump = library_frame_dump(ui, &model, NULL);
    CHECK(strstr(dump, "SORT:") == NULL, "an empty library has no SORT button");
    nk_ui_destroy(ui);
}

/* An action from activating `id` on a library frame of `model`. */
static PlayerUiAction library_activate(NkUi *ui, const PlayerUiLibraryModel *model, NkUiId id) {
    PlayerUiAction action;
    NkUiEvent activate;
    (void)library_frame_dump(ui, model, NULL);
    nk_ui_focus(ui, id);
    memset(&activate, 0, sizeof(activate));
    activate.type = NK_UI_EV_ACTIVATE;
    activate.down = true;
    nk_ui_push_event(ui, &activate);
    (void)library_frame_dump(ui, model, &action);
    return action;
}

/* The library's find box: FIND opens it; the box shows what is typed (or
   what to type), "3 of 7 titles", DONE and the on-screen keyboard, whose keys
   type, delete and finish; no match says so; the prompts offer Clear. */
static void test_library_find_box(void) {
    NkUiConfig config;
    NkUi *ui;
    PlayerUiLibraryModel model;
    PlayerUiAction action;
    NkUiTextBackend text = screen_test_text_backend();
    static const size_t matches[] = {0u, 2u, 4u};
    const char *dump;
    char typed[64] = "";
    UiKeyboard keyboard;
    ui_keyboard_init(&keyboard, typed, sizeof(typed) - 1u, player_ui_find_accepts, NULL);
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create a context for the find box");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);
    memset(&model, 0, sizeof(model));
    model.titles = k_titles;
    model.title_count = sizeof(k_titles) / sizeof(k_titles[0]);
    model.page_size = player_ui_library_page_size(1280.0f, 800.0f, &model.columns);
    model.logical_width = 1280.0f;
    model.logical_height = 800.0f;
    dump = library_frame_dump(ui, &model, NULL);
    CHECK(strstr(dump, "\"FIND\"") != NULL && strstr(dump, "Type a name") == NULL,
          "the library offers FIND, with the box closed");
    action = library_activate(ui, &model, PLAYER_UI_ID_LIBRARY_FIND);
    CHECK(action.kind == PLAYER_UI_ACTION_FIND_OPEN, "FIND opens the box");

    model.find_open = true;
    model.find_query = typed;
    model.find_keyboard = &keyboard;
    model.game_total = model.title_count;
    model.grid = matches;
    model.grid_count = 3u;
    model.page_size = player_ui_library_page_size_finding(1280.0f, 800.0f, &model.columns);
    dump = library_frame_dump(ui, &model, NULL);
    CHECK(strstr(dump, "Type a name or disc ID") != NULL &&
              strstr(dump, "\"3 of 7 titles\"") != NULL && strstr(dump, "\"DONE\"") != NULL &&
              strstr(dump, "\"q\"") != NULL && strstr(dump, "\"DELETE\"") != NULL &&
              strstr(dump, "\"CLEAR\"") != NULL && strstr(dump, "\"FIND\"") == NULL &&
              strstr(dump, "Add a disc image") == NULL,
          "the open box shows what to type, the count, DONE, the keyboard and Clear, and no "
          "add card");
    (void)snprintf(typed, sizeof(typed), "syn");
    dump = library_frame_dump(ui, &model, NULL);
    CHECK(strstr(dump, "\"syn|\"") != NULL, "the box shows what is typed");
    action = library_activate(ui, &model, PLAYER_UI_ID_LIBRARY_FIND_KEY_BASE + UI_KEYBOARD_KEY_DEFAULT);
    CHECK(action.kind == PLAYER_UI_ACTION_FIND_KEY && action.title_index == PLAYER_UI_FIND_EDITED &&
              strcmp(typed, "synq") == 0,
          "an on-screen key types its character into the box");
    action = library_activate(ui, &model, PLAYER_UI_ID_LIBRARY_FIND_KEY_BASE + UI_KEYBOARD_KEY_SPACE);
    CHECK(action.kind == PLAYER_UI_ACTION_FIND_KEY && action.title_index == PLAYER_UI_FIND_EDITED &&
              strcmp(typed, "synq ") == 0,
          "SPACE types a space");
    action = library_activate(ui, &model, PLAYER_UI_ID_LIBRARY_FIND_KEY_BASE + UI_KEYBOARD_KEY_DELETE);
    CHECK(action.kind == PLAYER_UI_ACTION_FIND_KEY && action.title_index == PLAYER_UI_FIND_EDITED &&
              strcmp(typed, "synq") == 0,
          "DELETE deletes the last character");
    action = library_activate(ui, &model, PLAYER_UI_ID_LIBRARY_FIND_DONE);
    CHECK(action.kind == PLAYER_UI_ACTION_FIND_KEY && action.title_index == PLAYER_UI_FIND_DONE,
          "DONE finishes");
    action = library_activate(ui, &model, PLAYER_UI_ID_LIBRARY_FIND_CANCEL);
    CHECK(action.kind == PLAYER_UI_ACTION_FIND_KEY && action.title_index == PLAYER_UI_FIND_CANCEL,
          "CANCEL closes the box");
    model.grid_count = 0u;
    (void)snprintf(typed, sizeof(typed), "zzz");
    dump = library_frame_dump(ui, &model, NULL);
    CHECK(strstr(dump, "No games match \\\"zzz\\\".") != NULL &&
              strstr(dump, "\"0 of 7 titles\"") != NULL &&
              strstr(dump, "Add your first game") == NULL,
          "no match says so, and is not the empty library");
    nk_ui_destroy(ui);
}

/* The action of a library frame of `model` that gets one press of `type` (a pad
   shortcut, not a focused control's activation). */
static PlayerUiAction library_shortcut(NkUi *ui, const PlayerUiLibraryModel *model,
                                       NkUiEventType type, NkUiNavDir dir) {
    PlayerUiAction action;
    NkUiEvent press;
    (void)library_frame_dump(ui, model, NULL);
    memset(&press, 0, sizeof(press));
    press.type = type;
    press.dir = dir;
    press.down = true;
    nk_ui_push_event(ui, &press);
    (void)library_frame_dump(ui, model, &action);
    return action;
}

/* #2206: the find box's keys are the player's shared on-screen keyboard (ui_keyboard.h),
   the nickname editor's: letters in the case Shift picks, the symbol row, SHIFT, SPACE and
   DELETE, and the pad's shortcuts, which the keyboard answers although the library's top
   bar is drawn first: L / R is Shift, not the next tab, and Start is Done, not Settings.
   With the box closed both still go to the top bar. Failing-before: the box drew its own
   grid of upper-case letters with no Shift, and L / R and Start left the library. */
static void test_library_find_box_is_the_shared_keyboard(void) {
    NkUiConfig config;
    NkUi *ui;
    PlayerUiLibraryModel model;
    PlayerUiAction action;
    NkUiTextBackend text = screen_test_text_backend();
    static const size_t matches[] = {0u, 2u, 4u};
    const char *dump;
    char typed[64] = "";
    UiKeyboard keyboard;
    ui_keyboard_init(&keyboard, typed, sizeof(typed) - 1u, player_ui_find_accepts, NULL);
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create a context for the find box's keyboard");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);
    memset(&model, 0, sizeof(model));
    model.titles = k_titles;
    model.title_count = sizeof(k_titles) / sizeof(k_titles[0]);
    model.page_size = player_ui_library_page_size(1280.0f, 800.0f, &model.columns);
    model.logical_width = 1280.0f;
    model.logical_height = 800.0f;
    action = library_shortcut(ui, &model, NK_UI_EV_TAB, NK_UI_DIR_RIGHT);
    CHECK(action.kind == PLAYER_UI_ACTION_OPEN_ABOUT,
          "with the box closed, R is the top bar's next tab");
    action = library_shortcut(ui, &model, NK_UI_EV_MENU, NK_UI_DIR_NONE);
    CHECK(action.kind == PLAYER_UI_ACTION_OPEN_SETTINGS,
          "with the box closed, Start opens Settings");

    model.find_open = true;
    model.find_query = typed;
    model.find_keyboard = &keyboard;
    model.game_total = model.title_count;
    model.grid = matches;
    model.grid_count = 3u;
    model.page_size = player_ui_library_page_size_finding(1280.0f, 800.0f, &model.columns);
    dump = library_frame_dump(ui, &model, NULL);
    CHECK(strstr(dump, "\"q\"") != NULL && strstr(dump, "\"Q\"") == NULL,
          "the find box's letters show the case they type, lower case first");
    CHECK(strstr(dump, "\"!\"") != NULL && strstr(dump, "\"SHIFT\"") != NULL &&
              strstr(dump, "\"SPACE\"") != NULL && strstr(dump, "\"DELETE\"") != NULL &&
              strstr(dump, "\"DONE\"") != NULL,
          "the find box has the shared keyboard's symbol row, Shift, Space, Delete and Done");
    action = library_shortcut(ui, &model, NK_UI_EV_TAB, NK_UI_DIR_RIGHT);
    CHECK(action.kind == PLAYER_UI_ACTION_FIND_KEY && action.title_index == PLAYER_UI_FIND_EDITED &&
              keyboard.shifted,
          "with the box open, R is the keyboard's Shift, not the top bar's next tab");
    dump = library_frame_dump(ui, &model, NULL);
    CHECK(strstr(dump, "\"Q\"") != NULL && strstr(dump, "\"q\"") == NULL,
          "Shift turns the find box's letters to upper case");
    action = library_shortcut(ui, &model, NK_UI_EV_MENU, NK_UI_DIR_NONE);
    CHECK(action.kind == PLAYER_UI_ACTION_FIND_KEY && action.title_index == PLAYER_UI_FIND_DONE,
          "with the box open, Start is the keyboard's Done, not Settings");
    nk_ui_destroy(ui);
}

static void push_nav(NkUi *ui, NkUiNavDir dir) {
    NkUiEvent move;
    memset(&move, 0, sizeof(move));
    move.type = NK_UI_EV_NAV;
    move.dir = dir;
    nk_ui_push_event(ui, &move);
}

static bool focused_on_demo(const NkUi *ui, const PlayerUiTitle *titles, size_t count) {
    for (size_t i = 0u; i < count; ++i) {
        if (titles[i].is_demo && nk_ui_focused(ui) == PLAYER_UI_ID_LIBRARY_ITEM(i)) {
            return true;
        }
    }
    return false;
}

/* TEST THIS PC: the demos that come with Nakagawa are listed apart from the
   user's games, on the first-start screen and under the grid, and a controller
   reaches them. */
static void test_library_demos(void) {
    NkUiConfig config;
    NkUi *ui;
    PlayerUiLibraryModel model;
    PlayerUiAction action;
    NkUiTextBackend text = screen_test_text_backend();
    const char *dump;
    size_t columns = 0u;
    const size_t demo_count = sizeof(k_demo_titles) / sizeof(k_demo_titles[0]);

    CHECK(player_ui_library_demo_count(k_demo_titles, demo_count) == 2u &&
              player_ui_library_demo_count(k_titles, sizeof(k_titles) / sizeof(k_titles[0])) ==
                  0u &&
              player_ui_library_demo_count(NULL, 3u) == 0u,
          "the Library counts the demos that come with Nakagawa");
    {
        PlayerUiLibraryModel grid;
        static const size_t sorted[] = {3u, 1u};
        memset(&grid, 0, sizeof(grid));
        grid.titles = k_demo_titles;
        grid.title_count = demo_count;
        CHECK(player_ui_library_grid_count(&grid) == 2u &&
                  player_ui_library_grid_position(&grid, 1u) == 0u &&
                  player_ui_library_grid_position(&grid, 3u) == 1u &&
                  player_ui_library_grid_position(&grid, 0u) == demo_count &&
                  player_ui_library_grid_position(&grid, 2u) == demo_count &&
                  player_ui_library_grid_position(&grid, 9u) == demo_count &&
                  player_ui_library_grid_title(&grid, 1u) == 3u &&
                  player_ui_library_grid_title(&grid, 2u) == demo_count,
              "without an order, a game's grid position skips the demos, and a demo has none");
        grid.grid = sorted;
        grid.grid_count = 2u;
        CHECK(player_ui_library_grid_count(&grid) == 2u &&
                  player_ui_library_grid_title(&grid, 0u) == 3u &&
                  player_ui_library_grid_title(&grid, 1u) == 1u &&
                  player_ui_library_grid_position(&grid, 3u) == 0u &&
                  player_ui_library_grid_position(&grid, 1u) == 1u &&
                  player_ui_library_grid_position(&grid, 0u) == demo_count,
              "the grid follows the model's sort order");
    }
    CHECK(player_ui_library_page_size_with_demos(1280.0f, 800.0f, 0u, &columns) == 8u &&
              columns == 4u,
          "without demos a 1280x800 window keeps two rows of four cards");
    CHECK(player_ui_library_page_size_with_demos(1280.0f, 800.0f, 2u, &columns) == 8u &&
              columns == 4u,
          "a 1280x800 window keeps two rows of four cards above TEST THIS PC");
    CHECK(player_ui_library_page_size_with_demos(1280.0f, 720.0f, 0u, &columns) == 8u &&
              player_ui_library_page_size_with_demos(1280.0f, 720.0f, 2u, &columns) == 4u &&
              columns == 4u,
          "at 1280x720, TEST THIS PC takes the room of the second grid row");
    CHECK(player_ui_library_page_size_with_demos(1920.0f, 1080.0f, 2u, &columns) == 18u &&
              columns == 6u,
          "a 1920x1080 window keeps three rows of six cards above TEST THIS PC");
    CHECK(player_ui_library_page_size_with_demos(960.0f, 540.0f, 2u, &columns) == 3u &&
              columns == 3u,
          "the 960x540 minimum keeps one row of three cards above TEST THIS PC");

    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create a UI for the TEST THIS PC section");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);
    memset(&model, 0, sizeof(model));
    model.logical_width = 1280.0f;
    model.logical_height = 800.0f;

    /* A first start with only the demos: the setup wizard is still offered and
       is still the default focus, and the demos are listed under it. */
    model.titles = k_demo_only_titles;
    model.title_count = sizeof(k_demo_only_titles) / sizeof(k_demo_only_titles[0]);
    model.page_size = player_ui_library_page_size_with_demos(1280.0f, 800.0f, 2u,
                                                             &model.columns);
    (void)library_frame_dump(ui, &model, NULL);
    dump = library_frame_dump(ui, &model, NULL);
    CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_LIBRARY_EMPTY_WIZARD,
          "with only demos, START SETUP WIZARD is the default focus");
    CHECK(strstr(dump, "\"Add your first game\"") != NULL &&
              strstr(dump, "\"No games yet\"") != NULL,
          "with only demos, the Library still says there are no games yet");
    CHECK(strstr(dump, "\"TEST THIS PC\"") != NULL &&
              strstr(dump, "\"Synthetic Breakout Demo\"") != NULL &&
              strstr(dump, "\"Synthetic Scene Demo\"") != NULL,
          "the first-start screen lists the demos under TEST THIS PC");
    CHECK(strstr(dump, "Play a demo that comes with Nakagawa") != NULL,
          "TEST THIS PC says what the demos are for");
    CHECK(strstr(dump, "SHOWCASE DEMO") == NULL && strstr(dump, "showcase demo") == NULL,
          "the count line no longer counts showcase demos as titles");
    CHECK(strstr(dump, "newer Nakagawa") == NULL,
          "a library this player reads shows no library notice");
    /* A library.json a newer Nakagawa saved is kept, and the Library says why it
       lists no games instead of looking like a first start. */
    model.library_notice = "Your library was saved by a newer Nakagawa (format 2; this one "
                           "reads 1). It is kept as it is: update Nakagawa to see your games.";
    (void)library_frame_dump(ui, &model, NULL);
    dump = library_frame_dump(ui, &model, NULL);
    CHECK(strstr(dump, "saved by a newer Nakagawa") != NULL &&
              strstr(dump, "\"TEST THIS PC\"") != NULL,
          "the Library names a library a newer Nakagawa saved, above the demos");
    model.library_notice = NULL;
    (void)library_frame_dump(ui, &model, NULL);
    push_nav(ui, NK_UI_DIR_DOWN);
    (void)library_frame_dump(ui, &model, NULL);
    CHECK(focused_on_demo(ui, model.titles, model.title_count),
          "Down from the setup wizard reaches a demo");
    {
        NkUiId first_demo = nk_ui_focused(ui);
        NkUiEvent activate;
        memset(&activate, 0, sizeof(activate));
        activate.type = NK_UI_EV_ACTIVATE;
        activate.down = true;
        nk_ui_push_event(ui, &activate);
        (void)library_frame_dump(ui, &model, &action);
        CHECK(action.kind == PLAYER_UI_ACTION_OPEN_TITLE &&
                  PLAYER_UI_ID_LIBRARY_ITEM(action.title_index) == first_demo,
              "a demo opens its own title page, where it plays as today");
    }
    push_nav(ui, NK_UI_DIR_UP);
    (void)library_frame_dump(ui, &model, NULL);
    CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_LIBRARY_EMPTY_WIZARD ||
              nk_ui_focused(ui) == PLAYER_UI_ID_LIBRARY_EMPTY_ADD,
          "Up from a demo returns to the first-start card");

    /* With games: the grid holds only the games and the add card, and the
       demos follow under TEST THIS PC. */
    nk_ui_focus(ui, 0u);
    model.titles = k_demo_titles;
    model.title_count = demo_count;
    model.page_size = player_ui_library_page_size_with_demos(1280.0f, 800.0f, 2u,
                                                             &model.columns);
    (void)library_frame_dump(ui, &model, NULL);
    dump = library_frame_dump(ui, &model, NULL);
    CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_LIBRARY_ITEM(1u),
          "the first game, not a demo, is the default focus");
    CHECK(strstr(dump, "\"2 titles\"") != NULL,
          "the count names the user's games only");
    CHECK(strstr(dump, "\"Add your first game\"") == NULL &&
              strstr(dump, "\"TEST THIS PC\"") != NULL,
          "with games, the demos sit under the grid");
    push_nav(ui, NK_UI_DIR_RIGHT);
    (void)library_frame_dump(ui, &model, NULL);
    CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_LIBRARY_ITEM(3u),
          "Right from the first game moves to the next game, past the demo between them");
    push_nav(ui, NK_UI_DIR_DOWN);
    (void)library_frame_dump(ui, &model, NULL);
    CHECK(focused_on_demo(ui, model.titles, model.title_count),
          "Down from the grid reaches a demo");
    push_nav(ui, NK_UI_DIR_UP);
    (void)library_frame_dump(ui, &model, NULL);
    CHECK(!focused_on_demo(ui, model.titles, model.title_count) &&
              nk_ui_focused(ui) != 0u,
          "Up from a demo returns to the grid");
    {
        /* The demos are drawn below every card of the grid. */
        const NkUiDrawList *draw;
        const NkUiDrawCmd *add = NULL;
        const NkUiDrawCmd *demo = NULL;
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_library(ui, &model);
        draw = end_frame(ui);
        for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
            const NkUiDrawCmd *cmd = &draw->cmd[i];
            if (cmd->kind != NK_UI_DRAW_RECTANGLE) continue;
            if (add == NULL && cmd->element_id == PLAYER_UI_ID_LIBRARY_ADD) add = cmd;
            if (demo == NULL && cmd->element_id == PLAYER_UI_ID_LIBRARY_ITEM(0u)) demo = cmd;
        }
        CHECK(add != NULL && demo != NULL, "the add card and a demo are both drawn");
        if (add != NULL && demo != NULL) {
            CHECK(demo->bounds[1] > add->bounds[3],
                  "TEST THIS PC sits below the grid of games");
            CHECK(demo->bounds[3] <= 800 - (int)NK_UI_PROMPT_BAR_HEIGHT,
                  "TEST THIS PC stays above the prompt bar at 1280x800");
        }
    }
    {
        /* At the 960x540 minimum the first-start card leaves out its icon, so it
           and TEST THIS PC both fit above the prompt bar. */
        static const struct { int h; bool icon; } sizes[] = {{540, false}, {720, true}};
        for (size_t s = 0u; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
            const NkUiDrawList *draw = NULL;
            int demo_bottom = -1;
            int card_bottom = -1;
            bool icon = false;
            set_test_viewport(ui, sizes[s].h == 540 ? 960 : 1280, sizes[s].h);
            nk_ui_focus(ui, 0u);
            model.titles = k_demo_only_titles;
            model.title_count = sizeof(k_demo_only_titles) / sizeof(k_demo_only_titles[0]);
            model.logical_width = sizes[s].h == 540 ? 960.0f : 1280.0f;
            model.logical_height = (float)sizes[s].h;
            model.page_size = player_ui_library_page_size_with_demos(
                model.logical_width, model.logical_height, 2u, &model.columns);
            for (int frame = 0; frame < 2; ++frame) {
                nk_ui_begin(ui, 0.0);
                (void)player_ui_screen_library(ui, &model);
                draw = end_frame(ui);
            }
            for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
                const NkUiDrawCmd *cmd = &draw->cmd[i];
                if (cmd->element_id == 0x10000060u) icon = true;
                if (cmd->element_id == 0x10000005u && cmd->bounds[3] > card_bottom) {
                    card_bottom = cmd->bounds[3];
                }
                if ((cmd->element_id == PLAYER_UI_ID_LIBRARY_ITEM(0u) ||
                     cmd->element_id == PLAYER_UI_ID_LIBRARY_ITEM(1u)) &&
                    cmd->bounds[3] > demo_bottom) {
                    demo_bottom = cmd->bounds[3];
                }
            }
            CHECK(icon == sizes[s].icon,
                  "the first-start card keeps its icon only when there is room for it");
            CHECK(card_bottom > 0 && demo_bottom > card_bottom &&
                      demo_bottom <= sizes[s].h - (int)NK_UI_PROMPT_BAR_HEIGHT,
                  "the first-start card and TEST THIS PC fit above the prompt bar");
        }
    }
    nk_ui_destroy(ui);
}

static bool build_title_golden(char *out, size_t cap, size_t *used) {
    NkUiConfig config;
    NkUi *ui;
    PlayerUiTitle fixture = k_titles[0];
    PlayerUiTitleModel model;
    NkUiTextBackend text = screen_test_text_backend();
    memset(&model, 0, sizeof(model));
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    if (ui == NULL) return false;
    set_test_viewport(ui, 1280, 800);
    set_still_prefs(ui, NK_UI_PROMPT_NEUTRAL);
    model.title = &fixture;
    model.title_index = 0u;
    for (size_t i = 0u;
         i < sizeof(k_compatibility_cases) / sizeof(k_compatibility_cases[0]);
         ++i) {
        char name[96];
        fixture.compatibility_tier = k_compatibility_cases[i].tier;
        fixture.compatibility_expect = k_compatibility_cases[i].expect;
        fixture.compatibility_known_issues = k_compatibility_cases[i].known_issues;
        fixture.compatibility_category = k_compatibility_cases[i].category;
        snprintf(name, sizeof(name), "title-compatibility-%zu", i);
        if (!append_case(out, cap, used, name, ui, NULL, &model)) {
            nk_ui_destroy(ui);
            return false;
        }
    }
    fixture = k_titles[0];
    model.font_note_text = PLAYER_FONT_NOTE_TEXT;
    if (!append_case(out, cap, used, "title-ready-with-fonts", ui, NULL, &model)) {
        nk_ui_destroy(ui);
        return false;
    }
    model.font_note_text = NULL;
    {
        /* The package card while a game starts and while it runs (#1297, #1298). */
        static const struct { PlayerUiPackageState state; const char *name; } live[] = {
            {PLAYER_UI_PACKAGE_STARTING, "title-game-starting"},
            {PLAYER_UI_PACKAGE_RUNNING, "title-game-running"}
        };
        for (size_t i = 0u; i < sizeof(live) / sizeof(live[0]); ++i) {
            PlayerUiTitle running = k_titles[0];
            PlayerUiTitleModel running_model = model;
            running.package_state = live[i].state;
            running.primary_action_label = "STOP GAME";
            running.primary_action = PLAYER_UI_PRIMARY_STOP_GAME;
            running_model.title = &running;
            if (!append_case(out, cap, used, live[i].name, ui, NULL, &running_model)) {
                nk_ui_destroy(ui);
                return false;
            }
        }
    }
    nk_ui_focus(ui, PLAYER_UI_ID_TITLE_SAVES);
    if (!append_case(out, cap, used, "title-save-folder-focused", ui,
                     NULL, &model)) {
        nk_ui_destroy(ui);
        return false;
    }
    CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_TITLE_SAVES,
          "the Saves action can keep focus");
    {
        static const struct { FlowCase which; const char *name; } flows[] = {
            {FLOW_BUILD, "flow-build-running"}, {FLOW_BUILT, "flow-build-written"},
            {FLOW_CONSENT, "flow-prereq-consent"}, {FLOW_PROGRESS, "flow-prereq-progress"},
            {FLOW_ERROR, "flow-error"},
            {FLOW_WIZ_WELCOME, "wizard-welcome"}, {FLOW_WIZ_CHOOSE, "wizard-choose"},
            {FLOW_WIZ_CHOSEN, "wizard-chosen"}, {FLOW_WIZ_COPYING, "wizard-copying"},
            {FLOW_WIZ_VERIFY, "wizard-verify"},
            {FLOW_WIZ_EXPERIMENTAL, "wizard-experimental"},
            {FLOW_WIZ_FONTS, "wizard-fonts"}, {FLOW_WIZ_READY, "wizard-ready"},
            {FLOW_WIZ_STAGED, "wizard-staged"}, {FLOW_WIZ_OPTIONS, "wizard-options"},
            {FLOW_PAGE_QUEUE, "flow-build-queue"},
            {FLOW_PAGE_QUEUE_PAUSED, "flow-build-queue-paused"},
            {FLOW_PAGE_QUEUE_HELD, "flow-build-queue-held"}
        };
        for (size_t i = 0u; i < sizeof(flows) / sizeof(flows[0]); ++i) {
            g_flow_case = flows[i].which;
            if (!append_case(out, cap, used, flows[i].name, ui, NULL, &model)) {
                g_flow_case = FLOW_NONE;
                nk_ui_destroy(ui);
                return false;
            }
        }
        g_flow_case = FLOW_NONE;
    }
    {
        /* The build queue on a game's page: Add to queue beside BUILD PACKAGE,
           then Remove from queue and its place while it waits. */
        PlayerUiTitle queued = k_titles[1];
        PlayerUiTitleModel queued_model = model;
        queued.queue_add_offered = true;
        queued_model.title = &queued;
        nk_ui_focus(ui, PLAYER_UI_ID_TITLE_PRIMARY);
        if (!append_case(out, cap, used, "title-queue-add", ui, NULL, &queued_model)) {
            nk_ui_destroy(ui);
            return false;
        }
        queued.queue_add_offered = false;
        queued.queue_remove_offered = true;
        queued.library_status = "Queued 2 of 3";
        queued.library_status_detail = "Place in the build queue: 2 of 3. Waiting in the "
                                       "build queue. It builds when its turn comes.";
        queued.status_marker = "\xE2\x97\x86";
        queued.status_rgba = nk_ui_theme_n1()->info;
        if (!append_case(out, cap, used, "title-queue-waiting", ui, NULL, &queued_model)) {
            nk_ui_destroy(ui);
            return false;
        }
    }
    {
        /* The About page, with a fixed build date (SOURCE_DATE_EPOCH-style). */
        char line[64];
        PlayerUiAboutModel about;
        player_ui_version_line(NK_PLAYER_VERSION, 1792713600LL, line, sizeof(line));
        memset(&about, 0, sizeof(about));
        about.version_line = line;
        about.build_commit = "0123abc";
        about.logical_width = 1280.0f;
        about.logical_height = 800.0f;
        g_about_case = &about;
        nk_ui_focus(ui, PLAYER_UI_ID_ABOUT_NOTICES);
        if (!append_case(out, cap, used, "about", ui, NULL, NULL)) {
            nk_ui_destroy(ui);
            return false;
        }
        CHECK(strstr(out, "\"v" NK_PLAYER_VERSION " (10-23-2026)\"") != NULL,
              "the About page draws the version line exactly");
        g_about_case = NULL;
    }
    nk_ui_destroy(ui);
    return true;
}

/* The version line: one version, the build date as MM-DD-YYYY in UTC from the
   build epoch (SOURCE_DATE_EPOCH or the commit time), "dev build" without one. */
static void test_version_line(void) {
    char out[64];
    player_ui_version_line(NK_PLAYER_VERSION, 1792713600LL, out, sizeof(out));
    CHECK(strcmp(out, "v" NK_PLAYER_VERSION " (10-23-2026)") == 0, "the owner's example line");
    player_ui_version_line(NK_PLAYER_VERSION, 1792713600LL + 86399LL, out, sizeof(out));
    CHECK(strcmp(out, "v" NK_PLAYER_VERSION " (10-23-2026)") == 0, "the last second of the day is the same date");
    player_ui_version_line(NK_PLAYER_VERSION, 1792713600LL + 86400LL, out, sizeof(out));
    CHECK(strcmp(out, "v" NK_PLAYER_VERSION " (10-24-2026)") == 0, "midnight UTC starts the next date");
    player_ui_version_line(NK_PLAYER_VERSION, 951782400LL, out, sizeof(out));
    CHECK(strcmp(out, "v" NK_PLAYER_VERSION " (02-29-2000)") == 0, "a leap day");
    player_ui_version_line(NK_PLAYER_VERSION, 0LL, out, sizeof(out));
    CHECK(strcmp(out, "v" NK_PLAYER_VERSION " (01-01-1970)") == 0, "the epoch itself");
    player_ui_version_line(NK_PLAYER_VERSION, -1LL, out, sizeof(out));
    CHECK(strcmp(out, "v" NK_PLAYER_VERSION " (dev build)") == 0, "no build epoch says dev build");
    CHECK(!player_ui_build_date(1792713600LL, out, 8u), "a short buffer is refused");
}

static bool write_golden(const char *path, const char *contents, size_t size) {
    FILE *file = fopen(path, "wb");
    bool ok;
    if (file == NULL) return false;
    ok = fwrite(contents, 1u, size, file) == size;
    if (fclose(file) != 0) ok = false;
    return ok;
}

static bool read_golden(const char *path, char *out, size_t cap,
                        size_t *out_size) {
    FILE *file = fopen(path, "rb");
    size_t size;
    if (file == NULL) return false;
    size = fread(out, 1u, cap, file);
    if (ferror(file) || !feof(file)) {
        fclose(file);
        return false;
    }
    if (fclose(file) != 0) return false;
    *out_size = size;
    return true;
}

static void compare_golden(const char *path, const char *actual,
                           size_t actual_size) {
    static char expected[DUMP_CAP];
    size_t expected_size = 0u;
    if (!read_golden(path, expected, sizeof(expected), &expected_size)) {
        fprintf(stderr, "FAIL: could not read screen golden %s\n", path);
        ++failures;
        return;
    }
    if (expected_size != actual_size ||
        memcmp(expected, actual, expected_size < actual_size
            ? expected_size : actual_size) != 0) {
        size_t mismatch = 0u;
        size_t limit = expected_size < actual_size ? expected_size : actual_size;
        while (mismatch < limit && expected[mismatch] == actual[mismatch]) {
            ++mismatch;
        }
        fprintf(stderr, "FAIL: %s dump changed at byte %zu (expected=%zu actual=%zu)\n",
                path, mismatch, expected_size, actual_size);
        ++failures;
    }
}

static void test_router(void) {
    NkUiRouter *router = nk_ui_router_create();
    NkUiEvent back;
    CHECK(router != NULL, "router allocates");
    if (router == NULL) return;
    CHECK(nk_ui_router_current(router) == PLAYER_UI_ROUTE_LIBRARY,
          "router starts at Library");
    CHECK(nk_ui_router_depth(router) == 1u, "router has one root screen");
    nk_ui_router_set_focus(router, PLAYER_UI_ID_LIBRARY_ITEM(3u));
    CHECK(nk_ui_router_push(router, PLAYER_UI_ROUTE_TITLE),
          "router pushes Title detail");
    CHECK(nk_ui_router_current(router) == PLAYER_UI_ROUTE_TITLE,
          "pushed screen is current");
    CHECK(nk_ui_router_depth(router) == 2u, "push keeps the Library underneath");
    nk_ui_router_set_focus(router, PLAYER_UI_ID_TITLE_SAVES);
    memset(&back, 0, sizeof(back));
    back.type = NK_UI_EV_BACK;
    CHECK(nk_ui_router_handle_event(router, &back),
          "Back event is consumed by the router");
    CHECK(nk_ui_router_current(router) == PLAYER_UI_ROUTE_LIBRARY,
          "Back pops to Library");
    CHECK(nk_ui_router_take_focus_restore(router) ==
          PLAYER_UI_ID_LIBRARY_ITEM(3u), "pop restores the saved Library focus");
    CHECK(nk_ui_router_take_focus_restore(router) == 0u,
          "focus restore is consumed once");
    CHECK(nk_ui_router_replace(router, PLAYER_UI_ROUTE_TITLE),
          "router replaces the root screen");
    CHECK(nk_ui_router_depth(router) == 1u &&
          nk_ui_router_current(router) == PLAYER_UI_ROUTE_TITLE,
          "replace discards the old stack");
    CHECK(nk_ui_router_handle_event(router, &back),
          "root Back is consumed without changing route");
    CHECK(nk_ui_router_current(router) == PLAYER_UI_ROUTE_TITLE,
          "Back at root leaves the route in place");
    /* #1281: About is a route the router accepts, opened over the screen it
       was chosen from; Back returns there with the ABOUT tab focused. */
    nk_ui_router_set_focus(router, PLAYER_UI_ID_TAB_ABOUT);
    CHECK(nk_ui_router_push(router, PLAYER_UI_ROUTE_ABOUT),
          "router pushes About");
    CHECK(nk_ui_router_current(router) == PLAYER_UI_ROUTE_ABOUT &&
          nk_ui_router_depth(router) == 2u, "About sits over the screen it came from");
    CHECK(nk_ui_router_handle_event(router, &back) &&
          nk_ui_router_current(router) == PLAYER_UI_ROUTE_TITLE,
          "Back from About returns to that screen");
    CHECK(nk_ui_router_take_focus_restore(router) == PLAYER_UI_ID_TAB_ABOUT,
          "Back from About restores the ABOUT tab focus");
    CHECK(nk_ui_router_replace(router, PLAYER_UI_ROUTE_ABOUT) &&
          nk_ui_router_current(router) == PLAYER_UI_ROUTE_ABOUT,
          "router replaces the root screen with About");
    CHECK(!nk_ui_router_replace(router, (PlayerUiRoute)0) &&
          !nk_ui_router_push(router, (PlayerUiRoute)0) &&
          !nk_ui_router_replace(router, (PlayerUiRoute)(PLAYER_UI_ROUTE_REMOVE + 1)) &&
          !nk_ui_router_push(router, (PlayerUiRoute)(PLAYER_UI_ROUTE_REMOVE + 1)) &&
          !nk_ui_router_push(router, (PlayerUiRoute)(PLAYER_UI_ROUTE_ANDROID + 1)),
          "router refuses routes it does not draw");
    CHECK(nk_ui_router_current(router) == PLAYER_UI_ROUTE_ABOUT &&
          nk_ui_router_depth(router) == 1u, "a refused route leaves the stack alone");
    nk_ui_router_destroy(router);
}

static PlayerUiAction activate_library_button(NkUiId id,
                                               const PlayerUiLibraryModel *model) {
    NkUiConfig config;
    NkUiEvent activate;
    NkUi *ui;
    PlayerUiAction result = {PLAYER_UI_ACTION_NONE,
                             PLAYER_UI_PRIMARY_NONE, 0u, -1};
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    ui = screen_ui_create(&config);
    if (ui == NULL) return result;
    set_test_viewport(ui, 1280, 800);
    nk_ui_focus(ui, id);
    memset(&activate, 0, sizeof(activate));
    activate.type = NK_UI_EV_ACTIVATE;
    activate.down = true;
    nk_ui_push_event(ui, &activate);
    nk_ui_begin(ui, 0.0);
    result = player_ui_screen_library(ui, model);
    (void)end_frame(ui);
    nk_ui_destroy(ui);
    return result;
}

static PlayerUiAction activate_title_button(NkUiId id,
                                             const PlayerUiTitleModel *model) {
    NkUiConfig config;
    NkUiEvent activate;
    NkUi *ui;
    PlayerUiAction result = {PLAYER_UI_ACTION_NONE,
                             PLAYER_UI_PRIMARY_NONE, 0u, -1};
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    ui = screen_ui_create(&config);
    if (ui == NULL) return result;
    set_test_viewport(ui, 1280, 800);
    nk_ui_focus(ui, id);
    memset(&activate, 0, sizeof(activate));
    activate.type = NK_UI_EV_ACTIVATE;
    activate.down = true;
    nk_ui_push_event(ui, &activate);
    nk_ui_begin(ui, 0.0);
    result = player_ui_screen_title(ui, model);
    (void)end_frame(ui);
    nk_ui_destroy(ui);
    return result;
}

static PlayerUiAction activate_flow_button(NkUiId id, FlowCase which) {
    NkUiConfig config;
    NkUiEvent activate;
    NkUi *ui;
    PlayerUiAction result = {PLAYER_UI_ACTION_NONE,
                             PLAYER_UI_PRIMARY_NONE, 0u, -1};
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    ui = screen_ui_create(&config);
    if (ui == NULL) return result;
    set_test_viewport(ui, 1280, 800);
    nk_ui_focus(ui, id);
    memset(&activate, 0, sizeof(activate));
    activate.type = NK_UI_EV_ACTIVATE;
    activate.down = true;
    nk_ui_push_event(ui, &activate);
    nk_ui_begin(ui, 0.0);
    result = draw_flow_case(ui, which);
    (void)end_frame(ui);
    nk_ui_destroy(ui);
    return result;
}

static bool wizard_op_is(PlayerUiAction action, PlayerUiWizardOp op) {
    return action.kind == PLAYER_UI_ACTION_WIZARD && (PlayerUiWizardOp)action.primary == op;
}

/* Every wizard control returns the op main.c runs with the existing handlers. */
static void test_wizard_actions(void) {
    static const struct { FlowCase which; NkUiId id; PlayerUiWizardOp op; const char *what; }
        cases[] = {
        {FLOW_WIZ_WELCOME, PLAYER_UI_ID_WIZARD_PRIMARY, PLAYER_UI_WIZARD_NEXT,
         "Get started moves to the next step"},
        {FLOW_WIZ_WELCOME, PLAYER_UI_ID_WIZARD_CANCEL, PLAYER_UI_WIZARD_CANCEL,
         "Skip to library leaves the wizard"},
        {FLOW_WIZ_CHOOSE, PLAYER_UI_ID_WIZARD_PRIMARY, PLAYER_UI_WIZARD_CHOOSE_ISO,
         "Choose a disc image opens the file picker"},
        {FLOW_WIZ_CHOOSE, PLAYER_UI_ID_WIZARD_BACK, PLAYER_UI_WIZARD_BACK,
         "Back on Select game goes back"},
        {FLOW_WIZ_CHOSEN, PLAYER_UI_ID_WIZARD_PRIMARY, PLAYER_UI_WIZARD_NEXT,
         "Verify this disc moves on"},
        {FLOW_WIZ_CHOSEN, PLAYER_UI_ID_WIZARD_SECOND, PLAYER_UI_WIZARD_CHOOSE_DIFFERENT,
         "a chosen disc can be swapped"},
        {FLOW_WIZ_COPYING, PLAYER_UI_ID_WIZARD_CANCEL, PLAYER_UI_WIZARD_CANCEL,
         "Cancel copying cancels the staging"},
        {FLOW_WIZ_VERIFY, PLAYER_UI_ID_WIZARD_PRIMARY, PLAYER_UI_WIZARD_NEXT,
         "Continue after staging moves on"},
        {FLOW_WIZ_EXPERIMENTAL, PLAYER_UI_ID_WIZARD_PRIMARY, PLAYER_UI_WIZARD_ADD_EXPERIMENTAL,
         "an experimental disc is added to the library"},
        {FLOW_WIZ_BLOCKED, PLAYER_UI_ID_WIZARD_PRIMARY, PLAYER_UI_WIZARD_CHOOSE_DIFFERENT,
         "a disc this version cannot use is not offered to the library (#1280)"},
        {FLOW_WIZ_FONTS, PLAYER_UI_ID_WIZARD_PRIMARY, PLAYER_UI_WIZARD_ACCEPT_FONTS,
         "Accept and continue confirms the fonts step"},
        {FLOW_WIZ_FONTS, PLAYER_UI_ID_WIZARD_SECOND, PLAYER_UI_WIZARD_CYCLE_RESOLUTION,
         "Change resolution cycles the scale"},
        {FLOW_WIZ_FONTS, PLAYER_UI_ID_WIZARD_PSP_FONTS, PLAYER_UI_WIZARD_PSP_FONTS,
         "Get fonts from my PSP imports a connected PSP's copied fonts"},
        {FLOW_WIZ_FONTS, PLAYER_UI_ID_WIZARD_IMPORT_FONTS, PLAYER_UI_WIZARD_IMPORT_FONTS,
         "Import fonts folder opens the folder picker"},
        {FLOW_WIZ_FONTS, PLAYER_UI_ID_WIZARD_REMOVE_FONTS, PLAYER_UI_WIZARD_REMOVE_FONTS,
         "Remove imported fonts removes them"},
        {FLOW_WIZ_READY, PLAYER_UI_ID_WIZARD_PRIMARY, PLAYER_UI_WIZARD_FINISH,
         "Play now finishes the wizard"},
        {FLOW_WIZ_STAGED, PLAYER_UI_ID_WIZARD_SECOND, PLAYER_UI_WIZARD_GO_TO_LIBRARY,
         "Go to library saves and leaves"},
        {FLOW_WIZ_OPTIONS, PLAYER_UI_ID_WIZARD_PRIMARY, PLAYER_UI_WIZARD_NEXT,
         "Continue leaves the options step as they are"},
        {FLOW_WIZ_OPTIONS, PLAYER_UI_ID_WIZARD_SECOND, PLAYER_UI_WIZARD_SKIP_OPTIONS,
         "Skip turns both options off"},
        {FLOW_WIZ_OPTIONS, PLAYER_UI_ID_WIZARD_DEVELOPER, PLAYER_UI_WIZARD_TOGGLE_DEVELOPER,
         "the developer switch toggles developer mode"}
    };
    for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        CHECK(wizard_op_is(activate_flow_button(cases[i].id, cases[i].which), cases[i].op),
              cases[i].what);
    }
}

/* Glyphs as wide as the UI's mono face (about 0.62 em), so line breaks land
   where they do on screen. */
static NkUiTextSize screen_test_wide_measure(void *user, int font, int px, const char *text,
                                             size_t length) {
    NkUiTextSize measured = {0.0f, 0.0f, 0.0f};
    size_t codepoints = 0u;
    (void)user;
    (void)font;
    if (text == NULL || px <= 0) return measured;
    for (size_t i = 0u; i < length; ++i) {
        if (((unsigned char)text[i] & 0xC0u) != 0x80u) ++codepoints;
    }
    measured.width = (float)codepoints * (float)px * 0.62f;
    measured.height = (float)px;
    measured.baseline = (float)px * 0.8f;
    return measured;
}

/* The error card keeps a CLI_NOT_FOUND-sized details text whole in the
   960 x 540 minimum window: the fix it ends with must not be cut off. It was,
   at six lines of a 700 px card. */
/* The text a flow case lays out, for checks on what the card says. */
static bool dump_flow_case(FlowCase which, char *dump, size_t cap) {
    const NkUiDrawList *draw = NULL;
    NkUiConfig config;
    NkUiTextBackend text = screen_test_text_backend();
    NkUi *ui;
    size_t used = 0u;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    if (ui == NULL) return false;
    set_test_viewport(ui, 1280, 800);
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)draw_flow_case(ui, which);
        draw = end_frame(ui);
    }
    used = nk_ui_dump(ui, dump, cap);
    nk_ui_destroy(ui);
    /* A failed frame or a cut dump is missing text the caller's checks look for. */
    return draw != NULL && used > 0u && used < cap;
}

/* #1282, #1280, #1278: the cards' actions and words. */
static void test_plain_cards(void) {
    static char dump[CASE_DUMP_CAP];
    CHECK(activate_flow_button(PLAYER_UI_ID_ERROR_RETRY, FLOW_ERROR_STOP).kind ==
              PLAYER_UI_ACTION_ERROR_RETRY,
          "Restart game on a stopped game's card asks for the relaunch");
    CHECK(activate_flow_button(PLAYER_UI_ID_ERROR_COPY, FLOW_ERROR_STOP).kind ==
              PLAYER_UI_ACTION_ERROR_COPY,
          "Copy details asks for the report on the clipboard");
    CHECK(activate_flow_button(PLAYER_UI_ID_ERROR_RECOVER, FLOW_ERROR_STOP).kind ==
              PLAYER_UI_ACTION_ERROR_RECOVER,
          "Back to library still leaves the card");
    CHECK(activate_flow_button(PLAYER_UI_ID_ERROR_RETRY, FLOW_ERROR).kind ==
              PLAYER_UI_ACTION_NONE,
          "a card without a retry action draws no retry button");
    CHECK(dump_flow_case(FLOW_ERROR_STOP, dump, sizeof(dump)), "lay out the stopped game's card");
    /* Buttons are drawn in capitals. */
    CHECK(strstr(dump, "\"RESTART GAME\"") != NULL && strstr(dump, "\"COPY DETAILS\"") != NULL,
          "the stopped game's card offers Restart game and Copy details");
    CHECK(strstr(dump, "CONTINUE") == NULL && strstr(dump, "ontinue") == NULL,
          "the stopped game's card never offers to continue");
    /* Report this game: a known cause says so and links its issue, and the
       report steps back to a small button; an unknown one leads with it. */
    CHECK(strstr(dump, "This is a known issue (#308).") != NULL &&
              strstr(dump, "\"VIEW ISSUE #308 ON GITHUB\"") != NULL &&
              strstr(dump, "\"REPORT THIS GAME\"") != NULL &&
              strstr(dump, "\"SEE EXISTING REPORTS\"") != NULL,
          "a known stop names its issue next to Report this game and the existing reports");
    CHECK(activate_flow_button(PLAYER_UI_ID_ERROR_ISSUE, FLOW_ERROR_STOP).kind ==
              PLAYER_UI_ACTION_ERROR_KNOWN_ISSUE,
          "See issue asks for the known issue's page");
    CHECK(activate_flow_button(PLAYER_UI_ID_ERROR_REPORT, FLOW_ERROR_STOP).kind ==
              PLAYER_UI_ACTION_ERROR_REPORT,
          "Report this game asks for the report link");
    CHECK(activate_flow_button(PLAYER_UI_ID_ERROR_REPORTS, FLOW_ERROR_STOP).kind ==
              PLAYER_UI_ACTION_ERROR_SEE_REPORTS,
          "See existing reports asks for the disc's reports");
    CHECK(activate_flow_button(PLAYER_UI_ID_ERROR_ISSUE, FLOW_ERROR_CRASH).kind ==
              PLAYER_UI_ACTION_NONE &&
              activate_flow_button(PLAYER_UI_ID_ERROR_REPORT, FLOW_ERROR_CRASH).kind ==
              PLAYER_UI_ACTION_ERROR_REPORT,
          "a crash with no known cause offers the report and no issue");
    CHECK(dump_flow_case(FLOW_ERROR_CRASH, dump, sizeof(dump)) &&
              strstr(dump, "known issue") == NULL &&
              strstr(dump, "\"REPORT THIS GAME\"") != NULL,
          "a crash card does not call itself a known issue");
    CHECK(activate_flow_button(PLAYER_UI_ID_ERROR_REPORT, FLOW_ERROR).kind ==
              PLAYER_UI_ACTION_NONE &&
              activate_flow_button(PLAYER_UI_ID_ERROR_REPORTS, FLOW_ERROR).kind ==
              PLAYER_UI_ACTION_NONE,
          "a card that is not about a game stopping offers no report");
    CHECK(dump_flow_case(FLOW_ERROR, dump, sizeof(dump)) &&
              strstr(dump, "REPORT THIS GAME") == NULL,
          "a build error card draws no Report this game");
    CHECK(dump_flow_case(FLOW_WIZ_BLOCKED, dump, sizeof(dump)) &&
              strstr(dump, "ADD TO LIBRARY") == NULL &&
              strstr(dump, "EBOOT.BIN is encrypted") != NULL &&
              strstr(dump, "can't be played") != NULL,
          "a disc this version cannot use says why, with no Add to library");
    CHECK(dump_flow_case(FLOW_WIZ_BAD_DISC, dump, sizeof(dump)) &&
              strstr(dump, "This file isn't a PSP disc image.") != NULL &&
              strstr(dump, "\"CHOOSE A DISC IMAGE\"") != NULL,
          "a rejected file keeps its plain reason and next step visible in the wizard");
    CHECK(dump_flow_case(FLOW_WIZ_COPY_FAILED, dump, sizeof(dump)) &&
              strstr(dump, "Synthetic reason") != NULL &&
              strstr(dump, "Nakagawa recognises this disc") == NULL,
          "a failed copy shows its reason in place of the catalog note");
    /* The fonts step says how to get the PSP's own fonts, in plain words, with its button. */
    CHECK(dump_flow_case(FLOW_WIZ_FONTS, dump, sizeof(dump)) &&
              strstr(dump, "None of the 18 PSP fonts is your PSP's original yet") != NULL &&
              strstr(dump, "connect it by USB") != NULL &&
              strstr(dump, "\"GET FONTS FROM MY PSP\"") != NULL &&
              strstr(dump, "\"CHOOSE FONT FILES\"") != NULL,
          "the fonts step explains how to get the PSP's original fonts");
}

static bool disc_op_is(PlayerUiAction action, PlayerUiDiscOp op) {
    return action.kind == PLAYER_UI_ACTION_DISC && (PlayerUiDiscOp)action.primary == op;
}

static bool settings_op_is(PlayerUiAction action, PlayerUiSettingsOp op) {
    return action.kind == PLAYER_UI_ACTION_SETTINGS && (PlayerUiSettingsOp)action.primary == op;
}

/* The launcher's viewport for a window of width x height pixels at 100%: its
   screens keep at least the 1280 x 720 design layout (player_ui_nk.c). */
static NkUiViewport launcher_viewport(int width, int height, float display_scale) {
    NkUiViewport viewport = {width, height, display_scale, 0, 100, 1280.0f, 720.0f};
    return viewport;
}

/* Lays a flow case out in a launcher window of width x height pixels with
   glyphs as wide as the mono face, and says whether every box and text run is
   inside the window and no text is painted over. */
/* Lays a flow case out in a launcher window of width x height pixels, twice
   (the focus graph uses the frame before's rects). The caller destroys *out_ui. */
static const NkUiDrawList *flow_case_layout(FlowCase which, int width, int height,
                                            NkUi **out_ui) {
    NkUiConfig config;
    NkUiTextBackend text = screen_test_text_backend();
    NkUiViewport viewport = launcher_viewport(width, height, 1.0f);
    NkUiScale scale = nk_ui_scale_for_viewport(&viewport);
    const NkUiDrawList *draw = NULL;
    NkUi *ui;
    viewport.text_size_pct = g_flow_text_size_pct;
    text.measure = screen_test_wide_measure;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    *out_ui = ui;
    if (ui == NULL) return NULL;
    nk_ui_set_viewport(ui, &viewport);
    g_flow_width = scale.logical_w;
    g_flow_height = scale.logical_h;
    for (int frame = 0; frame < 2; ++frame) {
#ifdef NK_UI_PSEUDO_LAYOUT_TEST
        g_pseudo_report_text = g_pseudo_report_frame && frame == 1;
#endif
        nk_ui_begin(ui, 0.0);
        (void)draw_flow_case(ui, which);
        draw = end_frame(ui);
        if (frame == 0 && (which == FLOW_SETTINGS_ACE || which == FLOW_SETTINGS_ACE_OFF ||
                           which == FLOW_SETTINGS_ACE_TITLE) && g_enhanced_focus_id != 0u) {
            nk_ui_focus(ui, g_enhanced_focus_id);
        }
    }
#ifdef NK_UI_PSEUDO_LAYOUT_TEST
    g_pseudo_report_text = false;
#endif
    g_flow_width = 1280.0f;
    g_flow_height = 800.0f;
    return draw;
}

/* These rows keep their original side-by-side layout at the design text size.
   Only Settings > Enhanced opts into stacking there. */
static bool flow_row_sentence_is_beside_button(FlowCase which, NkUiId button_id,
                                               const char *sentence_prefix) {
    int saved_text_size_pct = g_flow_text_size_pct;
    NkUi *ui = NULL;
    const NkUiDrawList *draw;
    const NkUiDrawCmd *button = NULL;
    const NkUiDrawCmd *sentence = NULL;
    size_t prefix_length = strlen(sentence_prefix);
    bool beside = false;
    g_flow_text_size_pct = 100;
    draw = flow_case_layout(which, 1280, 800, &ui);
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &draw->cmd[i];
        /* A button that is on is filled; one that is off has only its border. */
        if (cmd->element_id == button_id &&
            (cmd->kind == NK_UI_DRAW_RECTANGLE || cmd->kind == NK_UI_DRAW_BORDER)) {
            button = cmd;
        }
        if (cmd->kind == NK_UI_DRAW_TEXT && cmd->custom != NULL) {
            const NkUiTextRun *run = (const NkUiTextRun *)cmd->custom;
            for (size_t at = 0u; run->text != NULL && at + prefix_length <= run->length; ++at) {
                if (memcmp(run->text + at, sentence_prefix, prefix_length) == 0) {
                    sentence = cmd;
                    break;
                }
            }
        }
    }
    if (button != NULL && sentence != NULL) beside = sentence->bounds[0] >= button->bounds[2];
    if (ui != NULL) nk_ui_destroy(ui);
    g_flow_text_size_pct = saved_text_size_pct;
    return beside;
}

static bool flow_case_has_scroll(FlowCase which, int width, int height) {
    NkUi *ui = NULL;
    NkUiScrollState state;
    const NkUiDrawList *draw = flow_case_layout(which, width, height, &ui);
    bool scrolls = draw != NULL && ui != NULL &&
                   nk_ui_scroll_state(ui, FLOW_ID_CARD, &state) && state.max_offset > 0.0f;
    if (ui != NULL) nk_ui_destroy(ui);
    return scrolls;
}

static bool dump_flow_case_sized(FlowCase which, int width, int height, char *dump, size_t cap) {
    NkUi *ui = NULL;
    const NkUiDrawList *draw = flow_case_layout(which, width, height, &ui);
    size_t used = draw != NULL && ui != NULL ? nk_ui_dump(ui, dump, cap) : 0u;
    if (ui != NULL) nk_ui_destroy(ui);
    return used > 0u && used < cap;
}

/* Whether a command shows anything: not a scissor, and its clip (its bounds
   inside every scissor around it) is not empty. */
static bool command_shows(const NkUiDrawCmd *cmd) {
    return cmd->kind != NK_UI_DRAW_SCISSOR_START && cmd->kind != NK_UI_DRAW_SCISSOR_END &&
           cmd->clip[2] > cmd->clip[0] && cmd->clip[3] > cmd->clip[1];
}

/* Names a command that broke the fit: its element, kind, clip and any text. */
static void report_misfit(const char *what, const NkUiDrawCmd *cmd) {
    const NkUiTextRun *run = cmd->kind == NK_UI_DRAW_TEXT ? (const NkUiTextRun *)cmd->custom
                                                          : NULL;
    fprintf(stderr, "  %s: %08X kind %d clip %d %d %d %d \"%.*s\"\n", what,
            (unsigned)cmd->element_id, cmd->kind, cmd->clip[0], cmd->clip[1], cmd->clip[2],
            cmd->clip[3], run != NULL ? (int)(run->length > 60u ? 60u : run->length) : 0,
            run != NULL && run->text != NULL ? run->text : "");
}

static bool flow_case_fits(FlowCase which, int width, int height, char *dump, size_t cap) {
    NkUi *ui = NULL;
    const NkUiDrawList *draw = flow_case_layout(which, width, height, &ui);
    bool inside = draw != NULL;
    for (uint32_t i = 0u; inside && i < draw->ncmd; ++i) {
        const int *shown = draw->cmd[i].clip;
        if (!command_shows(&draw->cmd[i])) continue;
        /* Every box and run is on screen: a page that runs off the bottom
           pushes the prompt bar (or its own buttons) out of the window. What a
           scroll container clips away is not on screen. */
        if (shown[0] < 0 || shown[1] < 0 || shown[2] > width || shown[3] > height) {
            inside = false;
            report_misfit("off the window", &draw->cmd[i]);
        }
        if (draw->cmd[i].kind != NK_UI_DRAW_TEXT) continue;
        /* A squeezed layout draws text, or a box's fill, over earlier text. */
        for (uint32_t j = i + 1u; j < draw->ncmd; ++j) {
            const NkUiDrawCmd *other = &draw->cmd[j];
            const int *over = other->clip;
            if ((other->kind == NK_UI_DRAW_TEXT || other->kind == NK_UI_DRAW_RECTANGLE) &&
                command_shows(other) && shown[0] < over[2] && over[0] < shown[2] &&
                shown[1] < over[3] && over[1] < shown[3]) {
                if (inside) {
                    report_misfit("text", &draw->cmd[i]);
                    report_misfit("painted over by", other);
                }
                inside = false;
            }
        }
    }
    if (dump != NULL && ui != NULL && nk_ui_dump(ui, dump, cap) >= cap) {
        inside = false;   /* a cut dump hides what the caller looks for */
    }
    nk_ui_destroy(ui);
    return inside;
}

#ifdef NK_UI_PSEUDO_LAYOUT_TEST
typedef struct {
    unsigned frames;
    unsigned runs;
    unsigned accented;
    unsigned scroll_clips;
    unsigned clamps;
    unsigned findings;
} PseudoLayoutResult;

static PseudoLayoutResult g_pseudo_result;
static int g_pseudo_case;
static int g_pseudo_width;
static int g_pseudo_height;

static void pseudo_report_run(const char *kind, const NkUiDrawCmd *cmd,
                              const NkUiTextRun *run, int lost_pixels) {
    fprintf(stderr, "PSEUDO %s case=%d window=%dx%d text=%d%% id=%08X "
                    "lost=%d bounds=[%d,%d,%d,%d] clip=[%d,%d,%d,%d] run=\"%.*s\"\n",
            kind, g_pseudo_case, g_pseudo_width, g_pseudo_height,
            g_flow_text_size_pct, (unsigned)cmd->element_id, lost_pixels,
            cmd->bounds[0], cmd->bounds[1], cmd->bounds[2], cmd->bounds[3],
            cmd->clip[0], cmd->clip[1], cmd->clip[2], cmd->clip[3],
            (int)(run->length > 120u ? 120u : run->length), run->text);
}

/* These probes are linked only by the pseudo-layout build. A deliberate
   ellipsis and a buffer that loses bytes before layout are separate events. */
void nk_ui_pseudo_clamped(const char *source, size_t retained_bytes) {
    if (!g_pseudo_report_text) return;
    ++g_pseudo_result.clamps;
    fprintf(stderr, "PSEUDO CLAMP case=%d window=%dx%d text=%d%% kept=%zu source=\"%.120s\"\n",
            g_pseudo_case, g_pseudo_width, g_pseudo_height,
            g_flow_text_size_pct, retained_bytes, source);
}

void nk_ui_pseudo_buffer_truncated(const char *source) {
    if (!g_pseudo_report_text) return;
    ++g_pseudo_result.findings;
    fprintf(stderr, "PSEUDO BUFFER_TRUNCATED case=%d window=%dx%d text=%d%% "
                    "id=widget-caps lost=0 source=\"%.120s\"\n",
            g_pseudo_case, g_pseudo_width, g_pseudo_height,
            g_flow_text_size_pct, source);
}

/* Preserve snprintf semantics and check its output before layout loses the
   original length. The generated test header keeps the compiler format check. */
int nk_ui_pseudo_snprintf(const char *file, int line, char *dest, size_t cap,
                          const char *format, ...) {
    va_list args;
    va_start(args, format);
    int written = vsnprintf(dest, cap, format, args);
    va_end(args);
    if (g_pseudo_report_text && cap != 0u && written >= 0 && (size_t)written >= cap) {
        ++g_pseudo_result.findings;
        fprintf(stderr, "PSEUDO BUFFER_TRUNCATED case=%d window=%dx%d text=%d%% "
                        "id=%s:%d lost=%zu output=\"%.120s\"\n",
                g_pseudo_case, g_pseudo_width, g_pseudo_height, g_flow_text_size_pct,
                file, line, (size_t)written - (cap - 1u), dest);
    }
    return written;
}

static bool pseudo_has_accent(const NkUiTextRun *run) {
    /* The generated catalog substitutes Latin-1 letters. Count them as
       rendered UTF-8 rather than counting the bytes of an unrelated symbol. */
    for (size_t i = 1; i < run->length; ++i) {
        unsigned char byte = (unsigned char)run->text[i];
        if ((unsigned char)run->text[i - 1u] == 0xC3u &&
            byte >= 0x80u && byte <= 0xBFu && byte != 0x97u && byte != 0xB7u) return true;
    }
    return false;
}

static int pseudo_worst_edge(int left, int top, int right, int bottom) {
    int worst = left > right ? left : right;
    int vertical = top > bottom ? top : bottom;
    return worst > vertical ? worst : vertical;
}

static void pseudo_check_draw(const NkUi *ui, const NkUiDrawList *draw) {
    /* Track scissors belonging to an actual vertical scroller. A clipped
       first or last line can scroll into view. Report geometry outside that
       scroller's edge and horizontal clipping as layout findings. */
    const NkUiDrawCmd *scrolls[NK_UI_DRAW_CLIP_DEPTH];
    size_t depth = 0u;
    ++g_pseudo_result.frames;
    for (uint32_t i = 0u; i < draw->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &draw->cmd[i];
        if (cmd->kind == NK_UI_DRAW_SCISSOR_START) {
            NkUiScrollState state;
            scrolls[depth++] = nk_ui_scroll_state(ui, cmd->element_id, &state) &&
                                state.max_offset > 0.0f ? cmd : NULL;
        } else if (cmd->kind == NK_UI_DRAW_SCISSOR_END) {
            --depth;
        }
        if (cmd->kind != NK_UI_DRAW_TEXT || cmd->custom == NULL) continue;
        const NkUiTextRun *run = (const NkUiTextRun *)cmd->custom;
        if (run->length == 0u) continue;
        ++g_pseudo_result.runs;
        if (pseudo_has_accent(run)) ++g_pseudo_result.accented;

        const int *bounds = cmd->bounds;
        const int *clip = cmd->clip;
        const bool top_cut = clip[1] > bounds[1] + 1;
        const bool bottom_cut = clip[3] < bounds[3] - 1;
        bool scroll_top = !top_cut;
        bool scroll_bottom = !bottom_cut;
        for (size_t j = 0u; j < depth; ++j) {
            const NkUiDrawCmd *scroll = scrolls[j];
            if (scroll == NULL) continue;
            if (clip[1] <= scroll->clip[1] + 1) scroll_top = true;
            if (clip[3] >= scroll->clip[3] - 1) scroll_bottom = true;
        }
        int crop = pseudo_worst_edge(clip[0] - bounds[0], scroll_top ? 0 : clip[1] - bounds[1],
                                     bounds[2] - clip[2], scroll_bottom ? 0 : bounds[3] - clip[3]);
        if (crop > 1) {
            pseudo_report_run("CLIPPED", cmd, run, crop);
            ++g_pseudo_result.findings;
        } else if (top_cut || bottom_cut) {
            ++g_pseudo_result.scroll_clips;
        }

        int off_window = pseudo_worst_edge(-clip[0], -clip[1], clip[2] - g_pseudo_width,
                                           clip[3] - g_pseudo_height);
        if (command_shows(cmd) && off_window > 1) {
            pseudo_report_run("OFF_WINDOW", cmd, run, off_window);
            ++g_pseudo_result.findings;
        }

        /* Clay keeps a line's declared rectangle even when the measured
           run is wider, including centred keycaps drawn by the widgets. */
        NkUiTextSize size = screen_test_wide_measure(NULL, run->font, run->size_px,
                                                     run->text, run->length);
        if (run->letter_spacing > 0.0f && run->size_px > 0) {
            const float glyphs = size.width / ((float)run->size_px * 0.62f);
            size.width += run->letter_spacing * (glyphs - 1.0f);
        }
        const float excess = size.width - (float)(bounds[2] - bounds[0]);
        if (excess > 2.0f) {
            pseudo_report_run("RUN_OVERFLOW", cmd, run, (int)ceilf(excess));
            ++g_pseudo_result.findings;
        }
    }
}

static bool pseudo_checker_detects_clipping(void) {
    static const char translated[] = "P\303\240\303\240ck\303\240ge";
    NkUiDrawBuffer buffer = {0};
    char small[4];
    bool ok = nk_ui_draw_add_scissor(&buffer, true, (NkUiPixelRect){0, 0, 35, 40}, 1u) &&
              nk_ui_draw_add_text(&buffer, (NkUiPixelRect){2, 10, 85, 28}, translated,
                                  sizeof(translated) - 1u, 0, 16, 0xFFFFFFFFu, 2u) &&
              nk_ui_draw_add_scissor(&buffer, false, (NkUiPixelRect){0, 0, 35, 40}, 1u) &&
              nk_ui_draw_list_valid(&buffer.list);
    fprintf(stderr, "PSEUDO SELF_CHECK expecting CLIPPED and BUFFER_TRUNCATED diagnostics\n");
    if (ok) pseudo_check_draw(NULL, &buffer.list);
    g_pseudo_report_text = true;
    int written = nk_ui_pseudo_snprintf(__FILE__, __LINE__, small, sizeof(small), "%s", translated);
    g_pseudo_report_text = false;
    ok = ok && g_pseudo_result.findings == 2u && g_pseudo_result.accented == 1u &&
         written == (int)sizeof(translated) - 1 && small[sizeof(small) - 1u] == '\0';
    nk_ui_draw_buffer_destroy(&buffer);
    memset(&g_pseudo_result, 0, sizeof(g_pseudo_result));
    return ok;
}

static void pseudo_check_flow(FlowCase which, int report_case) {
    NkUi *ui = NULL;
    g_pseudo_case = report_case;
    const NkUiDrawList *draw = flow_case_layout(which, g_pseudo_width, g_pseudo_height, &ui);
    if (draw != NULL && nk_ui_draw_list_valid(draw)) {
        pseudo_check_draw(ui, draw);
    } else {
        fprintf(stderr, "PSEUDO FRAME_FAILED case=%d window=%dx%d text=%d%% "
                        "id=00000000 lost=0\n",
                report_case, g_pseudo_width, g_pseudo_height, g_flow_text_size_pct);
        ++g_pseudo_result.findings;
    }
    nk_ui_destroy(ui);
}

static int pseudo_layout_report(bool pseudo) {
    static const struct { int width; int height; } windows[] = {
        {960, 540}, {1280, 720}, {1366, 705}, {853, 480}
    };
    static const int text_sizes[] = {100, 125, 150};
    g_pseudo_width = 96;
    g_pseudo_height = 60;
    if (!pseudo_checker_detects_clipping()) {
        fprintf(stderr, "PSEUDO SELF_CHECK_FAILED\n");
        return 2;
    }
    g_pseudo_report_frame = true;
    for (size_t t = 0u; t < sizeof(text_sizes) / sizeof(text_sizes[0]); ++t) {
        g_flow_text_size_pct = text_sizes[t];
        for (size_t w = 0u; w < sizeof(windows) / sizeof(windows[0]); ++w) {
            g_pseudo_width = windows[w].width;
            g_pseudo_height = windows[w].height;
            for (int which = FLOW_BUILD; which < FLOW_COUNT; ++which) {
                pseudo_check_flow((FlowCase)which, which);
            }
            /* The ordinary flows cover both library modes and a title following the
               library. Give each explicit title choice its own diagnostics, including
               a saved Ace when its package is unavailable. */
            g_enhanced_focus_id = PLAYER_UI_ID_SETTINGS_ACE_MODE;
            int report_case = FLOW_COUNT;
            for (int mode = PLAYER_PLAY_AUTHENTIC; mode <= PLAYER_PLAY_ACE; ++mode) {
                g_enhanced_mode_index = mode;
                pseudo_check_flow(FLOW_SETTINGS_ACE_TITLE, report_case++);
            }
            g_enhanced_mode_index = PLAYER_PLAY_ACE;
            g_enhanced_mode_count = 3;
            pseudo_check_flow(FLOW_SETTINGS_ACE_TITLE, report_case);
            pseudo_check_flow(FLOW_PAGE_TITLE_INBOX, report_case + 1);
            /* Build tools and cache with its sizes still being measured (#4313). */
            g_storage_measuring = true;
            pseudo_check_flow(FLOW_SETTINGS_BUILD_CACHE, report_case + 2);
            g_storage_measuring = false;
            g_enhanced_focus_id = 0u;
            g_enhanced_mode_index = -1;
            g_enhanced_mode_count = 0;
        }
    }
    printf("PSEUDO SUMMARY locale=%s frames=%u text_runs=%u accented_runs=%u "
           "scroll_clips=%u clamps=%u findings=%u\n", pseudo ? "pseudo" : "english",
           g_pseudo_result.frames, g_pseudo_result.runs, g_pseudo_result.accented,
           g_pseudo_result.scroll_clips, g_pseudo_result.clamps, g_pseudo_result.findings);
#ifndef NK_UI_PSEUDO_CATALOG_COUNT
    if (pseudo) {
        fprintf(stderr, "PSEUDO CATALOG_MISSING\n");
        return 2;
    }
#else
    if (!pseudo || NK_UI_PSEUDO_CATALOG_COUNT == 0 || g_pseudo_result.accented == 0u) {
        fprintf(stderr, "PSEUDO CATALOG_UNUSED\n");
        return 2;
    }
#endif
    if (failures != 0) return 2;
    return g_pseudo_result.findings != 0u ? 1 : 0;
}
#endif /* NK_UI_PSEUDO_LAYOUT_TEST */

/* A dump the flow helpers hand to "X is absent" checks is a whole frame: a frame that
   failed, or a dump cut at the buffer's end, is no dump, since the text it dropped would
   pass every such check. */
static void test_flow_dumps_fail_closed(void) {
    static char dump[CASE_DUMP_CAP];
    char small[64];
    CHECK(dump_flow_case(FLOW_BUILD, dump, sizeof(dump)),
          "the build card dumps whole");
    CHECK(!dump_flow_case(FLOW_FAILED_FRAME, dump, sizeof(dump)),
          "a frame that failed gives no dump");
    CHECK(!dump_flow_case_sized(FLOW_FAILED_FRAME, 1280, 800, dump, sizeof(dump)),
          "a frame that failed gives no sized dump");
    CHECK(!dump_flow_case(FLOW_BUILD, small, sizeof(small)),
          "a dump cut at the buffer's end is no dump");
    CHECK(!dump_flow_case_sized(FLOW_BUILD, 1280, 800, small, sizeof(small)),
          "a sized dump cut at the buffer's end is no dump");
    CHECK(!flow_case_fits(FLOW_BUILD, 1280, 800, small, sizeof(small)),
          "a fit whose dump was cut does not pass");
}

/* Whether `sentence` is in a dump, read across the lines a wrapped text is dumped as: a space
   in `sentence` may stand for the end of one dumped line's text and the start of the next's. */
static bool dump_says(const char *dump, const char *sentence) {
    for (const char *start = dump; dump != NULL && *start != '\0'; ++start) {
        const char *at = start;
        const char *want = sentence;
        while (*want != '\0' && *at != '\0') {
            if (*want == ' ' && at[0] == '"' && at[1] == '\n') {
                const char *next = strchr(at + 2, '"');
                const char *eol = strchr(at + 2, '\n');
                if (next == NULL || (eol != NULL && eol < next)) break;
                at = next + 1;
                ++want;
            } else if (*want == *at) {
                ++want;
                ++at;
            } else {
                break;
            }
        }
        if (*want == '\0') return true;
    }
    return false;
}

/* The text runs of `id` in `draw`, joined in the order the person reads them: only the
   line breaks the wrappers inserted are left out. Spaces are kept exactly as drawn, so a
   space lost at a line break shows here as a missing character. Returns 0 when the runs
   do not fit or there are none. */
static size_t draw_text_joined(const NkUiDrawList *draw, NkUiId id, char *out, size_t cap) {
    size_t used = 0u;
    if (cap == 0u) return 0u;
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &draw->cmd[i];
        const NkUiTextRun *run = (const NkUiTextRun *)cmd->custom;
        if (cmd->kind != NK_UI_DRAW_TEXT || cmd->element_id != id || run == NULL) continue;
        for (size_t c = 0u; c < run->length; ++c) {
            if (run->text[c] == '\n') continue;
            if (used + 1u >= cap) return 0u;
            out[used++] = run->text[c];
        }
    }
    out[used] = '\0';
    return used;
}

/* Whether the draw runs of `id`, joined with only the inserted line breaks left out,
   are exactly `wanted`: every character and every space, no missing and no extra text. */
static bool draw_text_is(const NkUiDrawList *draw, NkUiId id, const char *wanted) {
    static char joined[CASE_DUMP_CAP];
    const size_t used = draw_text_joined(draw, id, joined, sizeof(joined));
    return used > 0u && strcmp(joined, wanted) == 0;
}

/* Whether the draw runs of `id`, joined exactly as drawn, hold `needle`: no space is
   stripped. A path inside a wrapped prose sentence is found this way. */
static bool draw_text_holds(const NkUiDrawList *draw, NkUiId id, const char *needle) {
    static char joined[CASE_DUMP_CAP];
    return draw_text_joined(draw, id, joined, sizeof(joined)) > 0u && needle[0] != '\0' &&
           strstr(joined, needle) != NULL;
}

/* Whether a text run containing `needle` shows in this draw list: drawn, and
   not clipped away by a scroll container. */
static bool draw_shows(const NkUiDrawList *draw, const char *needle) {
    size_t needle_length = strlen(needle);
    bool shows = false;
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd && !shows; ++i) {
        const NkUiTextRun *run = (const NkUiTextRun *)draw->cmd[i].custom;
        if (draw->cmd[i].kind != NK_UI_DRAW_TEXT || run == NULL || !command_shows(&draw->cmd[i])) {
            continue;
        }
        for (size_t at = 0u; at + needle_length <= run->length && !shows; ++at) {
            shows = memcmp(run->text + at, needle, needle_length) == 0;
        }
    }
    return shows;
}

/* Whether a text run containing `needle` shows in the window: drawn, and not
   clipped away by a scroll container. */
static bool flow_case_shows(FlowCase which, int width, int height, const char *needle) {
    NkUi *ui = NULL;
    bool shows = draw_shows(flow_case_layout(which, width, height, &ui), needle);
    nk_ui_destroy(ui);
    return shows;
}

/* Whether `which` draws exactly `wanted` in element `id`, from its runs joined with
   only the inserted line breaks left out, at width x height in the current text size. */
static bool flow_case_text_is(FlowCase which, int width, int height, NkUiId id,
                              const char *wanted) {
    NkUi *ui = NULL;
    const NkUiDrawList *draw = flow_case_layout(which, width, height, &ui);
    bool says = draw_text_is(draw, id, wanted);
    if (ui != NULL) nk_ui_destroy(ui);
    return says;
}

/* Whether `which`, in element `id`'s runs joined as drawn, holds `needle`. */
static bool flow_case_text_holds(FlowCase which, int width, int height, NkUiId id,
                                 const char *needle) {
    NkUi *ui = NULL;
    const NkUiDrawList *draw = flow_case_layout(which, width, height, &ui);
    bool says = draw_text_holds(draw, id, needle);
    if (ui != NULL) nk_ui_destroy(ui);
    return says;
}

/* Whether `needle` is a whole text run in `draw`: on screen, unclipped, inside the window. */
static bool draw_shows_whole(const NkUiDrawList *draw, const char *needle, int width, int height) {
    const size_t needle_length = strlen(needle);
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &draw->cmd[i];
        const NkUiTextRun *run = (const NkUiTextRun *)cmd->custom;
        if (cmd->kind != NK_UI_DRAW_TEXT || run == NULL || run->length != needle_length ||
            memcmp(run->text, needle, needle_length) != 0) {
            continue;
        }
        if (command_shows(cmd) && cmd->clip[0] == cmd->bounds[0] && cmd->clip[1] == cmd->bounds[1] &&
            cmd->clip[2] == cmd->bounds[2] && cmd->clip[3] == cmd->bounds[3] && cmd->bounds[0] >= 0 &&
            cmd->bounds[1] >= 0 && cmd->bounds[2] <= width && cmd->bounds[3] <= height) {
            return true;
        }
    }
    return false;
}

/* Whether `needle` is a whole run on screen in `which`, as first laid out. */
static bool flow_case_shows_whole(FlowCase which, int width, int height, const char *needle) {
    NkUi *ui = NULL;
    const bool whole = draw_shows_whole(flow_case_layout(which, width, height, &ui), needle, width, height);
    if (ui != NULL) nk_ui_destroy(ui);
    return whole;
}

/* `which` laid out, then scrolled with wheel notches over the middle of the window until its
   card has reached its end: whether `needle` is then a whole run on screen. */
static bool flow_case_scrolled_shows_whole(FlowCase which, int width, int height, const char *needle) {
    NkUi *ui = NULL;
    const NkUiDrawList *draw = flow_case_layout(which, width, height, &ui);
    double clock_s = 0.0;
    bool whole;
    for (int notch = 0; ui != NULL && notch < 16; ++notch) {
        NkUiEvent wheel;
        memset(&wheel, 0, sizeof(wheel));
        wheel.type = NK_UI_EV_WHEEL;
        wheel.x = g_flow_width * 0.5f;
        wheel.y = g_flow_height * 0.5f;
        wheel.dir = NK_UI_DIR_DOWN;
        wheel.down = true;
        nk_ui_push_event(ui, &wheel);
        for (int frame = 0; frame < 4; ++frame) {
            clock_s += 1.0 / 60.0;
            nk_ui_begin(ui, clock_s);
            (void)draw_flow_case(ui, which);
            draw = end_frame(ui);
        }
    }
    whole = draw_shows_whole(draw, needle, width, height);
    if (ui != NULL) nk_ui_destroy(ui);
    return whole;
}

/* The developer log's box at 1280 x 800 is 479 px, about 30 of its 16 px
   lines; a page is the box less one line. At the newest, 226 to 255 show;
   Page Up shows 197 to 226, and Page Down returns to the newest. */
static bool devlog_pages(void) {
    NkUi *ui = NULL;
    const NkUiDrawList *draw = flow_case_layout(FLOW_DEVLOG, 1280, 800, &ui);
    NkUiEvent page;
    bool ok = draw_shows(draw, "[255] [runtime]") && draw_shows(draw, "[230] [runtime]") &&
              !draw_shows(draw, "[220] [runtime]");
    memset(&page, 0, sizeof(page));
    page.type = NK_UI_EV_PAGE;
    page.down = true;
    page.dir = NK_UI_DIR_LEFT;
    nk_ui_push_event(ui, &page);
    nk_ui_begin(ui, 0.0);
    (void)draw_flow_case(ui, FLOW_DEVLOG);
    draw = end_frame(ui);
    ok = ok && draw_shows(draw, "[200] [runtime]") && draw_shows(draw, "[225] [runtime]") &&
         !draw_shows(draw, "[240] [runtime]") && !draw_shows(draw, "[190] [runtime]");
    page.dir = NK_UI_DIR_RIGHT;
    nk_ui_push_event(ui, &page);
    nk_ui_begin(ui, 0.0);
    (void)draw_flow_case(ui, FLOW_DEVLOG);
    draw = end_frame(ui);
    ok = ok && draw_shows(draw, "[255] [runtime]");
    nk_ui_destroy(ui);
    return ok;
}

/* #4663: the log keeps following new lines after the window is resized or the text
   size changes, which move the box's height and the line height under an offset the
   player never touched. A log scrolled up by the player stays where it was put. */
static void devlog_set_window(NkUi *ui, int width, int height, int text_size_pct) {
    NkUiViewport viewport = launcher_viewport(width, height, 1.0f);
    NkUiScale scale;
    viewport.text_size_pct = text_size_pct;
    scale = nk_ui_scale_for_viewport(&viewport);
    nk_ui_set_viewport(ui, &viewport);
    g_flow_width = scale.logical_w;
    g_flow_height = scale.logical_h;
}

static const NkUiDrawList *devlog_frames(NkUi *ui, int frames) {
    const NkUiDrawList *draw = NULL;
    for (int frame = 0; frame < frames; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)draw_flow_case(ui, FLOW_DEVLOG);
        draw = end_frame(ui);
    }
    return draw;
}

static bool devlog_follows_resize_and_text_size(void) {
    static const struct { int width, height, pct; } steps[] = {
        {1280, 540, 100}, {1280, 800, 100}, {1280, 800, 150}, {960, 540, 125}, {1280, 800, 100}
    };
    NkUi *ui = NULL;
    const NkUiDrawList *draw;
    size_t count = 120u;
    bool ok = true;
    g_devlog_line_count = count;
    draw = flow_case_layout(FLOW_DEVLOG, 1280, 800, &ui);
    ok = draw_shows(draw, "[119] [runtime]");
    for (size_t i = 0u; ok && i < sizeof(steps) / sizeof(steps[0]); ++i) {
        char newest[32];
        devlog_set_window(ui, steps[i].width, steps[i].height, steps[i].pct);
        draw = devlog_frames(ui, 3);
        (void)snprintf(newest, sizeof(newest), "[%03zu] [runtime]", count - 1u);
        ok = draw_shows(draw, newest);
        count += 5u;
        g_devlog_line_count = count;
        draw = devlog_frames(ui, 3);
        (void)snprintf(newest, sizeof(newest), "[%03zu] [runtime]", count - 1u);
        ok = ok && draw_shows(draw, newest);
    }
    /* Scrolled up by the player, a resize and new lines leave the log where it was. */
    if (ok) {
        NkUiEvent page;
        memset(&page, 0, sizeof(page));
        page.type = NK_UI_EV_PAGE;
        page.down = true;
        page.dir = NK_UI_DIR_LEFT;
        nk_ui_push_event(ui, &page);
        draw = devlog_frames(ui, 2);
        devlog_set_window(ui, 1280, 540, 100);
        count += 5u;
        g_devlog_line_count = count;
        draw = devlog_frames(ui, 3);
        ok = !draw_shows(draw, "[149] [runtime]");
    }
    g_devlog_line_count = PLAYER_UI_DEVELOPER_LOG_LINES;
    g_flow_width = 1280.0f;
    g_flow_height = 800.0f;
    nk_ui_destroy(ui);
    return ok;
}

/* #1302: the card a disc gets when it is added. Every check row has a name and
   a sentence; the card never reads "Not supported" beside Add to library; a disc
   this version cannot use is not offered to the library. */
static void test_disc_cards(void) {
    static char dump[CASE_DUMP_CAP];
    static const struct { FlowCase which; NkUiId id; PlayerUiDiscOp op; const char *what; }
        cases[] = {
        {FLOW_DISC_SUPPORTED, PLAYER_UI_ID_DISC_PRIMARY, PLAYER_UI_DISC_ADD,
         "a supported disc is added to the library"},
        {FLOW_DISC_SUPPORTED, PLAYER_UI_ID_DISC_SECOND, PLAYER_UI_DISC_BACK,
         "Back leaves a supported disc's card"},
        {FLOW_DISC_UNTESTED, PLAYER_UI_ID_DISC_PRIMARY, PLAYER_UI_DISC_ADD,
         "an untested disc can be added and tried"},
        {FLOW_DISC_FONTS, PLAYER_UI_ID_DISC_PRIMARY, PLAYER_UI_DISC_ADD,
         "a disc is still added when PSP fonts are missing"},
        {FLOW_DISC_BLOCKED, PLAYER_UI_ID_DISC_PRIMARY, PLAYER_UI_DISC_CHOOSE_ANOTHER,
         "a disc this version cannot use offers another disc"},
        {FLOW_DISC_BLOCKED, PLAYER_UI_ID_DISC_SECOND, PLAYER_UI_DISC_BACK,
         "Back leaves a blocked disc's card"},
        {FLOW_DISC_UNSUPPORTED, PLAYER_UI_ID_DISC_PRIMARY, PLAYER_UI_DISC_BACK,
         "Back to library leaves a disc that is not on the list"},
        {FLOW_DISC_UNSUPPORTED, PLAYER_UI_ID_DISC_SECOND, PLAYER_UI_DISC_CHOOSE_ANOTHER,
         "a disc that is not on the list offers another disc"},
        {FLOW_DISC_CHECKING, PLAYER_UI_ID_DISC_PRIMARY, PLAYER_UI_DISC_BACK,
         "Cancel stops checking a disc"}
    };
    static const FlowCase offered[] = {FLOW_DISC_SUPPORTED, FLOW_DISC_UNTESTED, FLOW_DISC_FONTS};
    for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        CHECK(disc_op_is(activate_flow_button(cases[i].id, cases[i].which), cases[i].op),
              cases[i].what);
    }
    for (size_t i = 0u; i < sizeof(offered) / sizeof(offered[0]); ++i) {
        const PlayerUiCheckRow *rows = offered[i] == FLOW_DISC_FONTS ? k_disc_rows_fonts
                                                                     : k_disc_rows_ready;
        CHECK(dump_flow_case(offered[i], dump, sizeof(dump)), "lay out a disc's card");
        CHECK(strstr(dump, "\"ADD TO LIBRARY\"") != NULL, "the card offers Add to library");
        CHECK(strstr(dump, "\"Synthetic Showcase Scene\"") != NULL, "the card names the game");
        CHECK(strstr(dump, "ot supported") == NULL && strstr(dump, "OT SUPPORTED") == NULL,
              "a disc that can be added never reads Not supported");
        CHECK(strstr(dump, " .\"") == NULL, "no sentence ends with an empty name");
        for (size_t row = 0u; row < sizeof(k_disc_rows_ready) / sizeof(k_disc_rows_ready[0]);
             ++row) {
            char quoted[192];
            snprintf(quoted, sizeof(quoted), "\"%s\"", rows[row].name);
            CHECK(strstr(dump, quoted) != NULL, "every check row is named");
            /* A long sentence wraps, so its start is what the dump has whole. */
            snprintf(quoted, sizeof(quoted), "\"%.24s", rows[row].message);
            CHECK(strstr(dump, quoted) != NULL, "every check row has its sentence");
        }
    }
    CHECK(dump_flow_case(FLOW_DISC_FONTS, dump, sizeof(dump)) &&
              strstr(dump, "\"SOME MISSING\"") != NULL &&
              strstr(dump, "import your own fonts") != NULL && strstr(dump, "jpn0") == NULL,
          "missing PSP fonts are a plain warning, with no font file names");
    CHECK(dump_flow_case(FLOW_DISC_UNTESTED, dump, sizeof(dump)) &&
              strstr(dump, "Not tested with this game yet") != NULL,
          "an untested disc says so in plain words");
    /* #4031: adding a game points to Settings, PSP fonts while a font is not the user's own;
       a disc that is not added, or one whose fonts are all the user's own, does not. */
    CHECK(dump_flow_case(FLOW_DISC_FONTS, dump, sizeof(dump)) &&
              strstr(dump, "Optional: add your PSP's own fonts") != NULL,
          "a disc card with fonts missing points to Settings, PSP fonts");
    CHECK(dump_flow_case(FLOW_DISC_SUPPORTED, dump, sizeof(dump)) &&
              strstr(dump, "Optional: add your PSP's own fonts") == NULL,
          "a disc card with every font the user's own has no fonts pointer");
    CHECK(dump_flow_case(FLOW_DISC_BLOCKED, dump, sizeof(dump)) &&
              strstr(dump, "Optional: add your PSP's own fonts") == NULL,
          "a disc that can't be added has no fonts pointer");
    CHECK(dump_flow_case(FLOW_DISC_BLOCKED, dump, sizeof(dump)) &&
              strstr(dump, "ADD TO LIBRARY") == NULL &&
              strstr(dump, "couldn't decrypt the game's program") != NULL &&
              strstr(dump, "can't be played") != NULL,
          "a disc this version cannot use says why, with no Add to library");
    CHECK(dump_flow_case(FLOW_DISC_UNSUPPORTED, dump, sizeof(dump)) &&
              strstr(dump, "\"PSP game\"") != NULL && strstr(dump, "ADD TO LIBRARY") == NULL &&
              strstr(dump, "Synthetic profile refusal") != NULL,
          "a disc with no name and a refused profile still reads in words");
    {
        static const FlowCase fit[] = {FLOW_DISC_SUPPORTED, FLOW_DISC_FONTS, FLOW_DISC_BLOCKED,
                                       FLOW_DISC_UNSUPPORTED, FLOW_DISC_CHECKING};
        for (size_t i = 0u; i < sizeof(fit) / sizeof(fit[0]); ++i) {
            CHECK(flow_case_fits(fit[i], 960, 540, dump, sizeof(dump)),
                  "the game-found card fits the 960 x 540 minimum window");
        }
        CHECK(flow_case_fits(FLOW_DISC_FONTS, 960, 540, dump, sizeof(dump)) &&
                  strstr(dump, "\"ADD TO LIBRARY\"") != NULL && strstr(dump, "\"Sound\"") != NULL,
              "every row and Add to library are on screen at 960 x 540");
        CHECK(flow_case_fits(FLOW_DISC_IMPORTED, 960, 540, dump, sizeof(dump)) &&
                  dump_says(dump, "ADD TO LIBRARY") && dump_says(dump, "delete the original file.") &&
                  dump_says(dump, "Nakagawa keeps its own copy (1.77 GB). Nothing is uploaded."),
              "a copied disc with missing fonts shows the full note and Add at 960 x 540");
        CHECK(flow_case_fits(FLOW_DISC_BLOCKED, 960, 540, dump, sizeof(dump)) &&
                  strstr(dump, "open the disc again.\"") != NULL,
              "a blocked disc's reason, with its folder, is whole at 960 x 540");
        CHECK(flow_case_fits(FLOW_DISC_BLOCKED, 1280, 720, dump, sizeof(dump)) &&
                  strstr(dump, "open the disc again.\"") != NULL &&
                  strstr(dump, "\"Fonts\"") != NULL,
              "a blocked disc shows its reason and checks at 1280 x 720");
    }
}

/* #308: an encrypted disc whose decrypted files the user can supply gets the
   files it needs, the folder, Check again and Open folder, on the game-found
   card, the wizard's Verify step and the title page. Check again reads the same
   disc again: nothing is imported again, and nothing asks for a key. */
static void test_input_guides(void) {
    static char dump[CASE_DUMP_CAP];
    static const FlowCase guided[] = {FLOW_DISC_GUIDED, FLOW_WIZ_GUIDED};
    CHECK(disc_op_is(activate_flow_button(PLAYER_UI_ID_DISC_PRIMARY, FLOW_DISC_GUIDED),
                     PLAYER_UI_DISC_CHECK_AGAIN),
          "the guided card's first action checks the same disc again");
    CHECK(disc_op_is(activate_flow_button(PLAYER_UI_ID_DISC_OPEN_FOLDER, FLOW_DISC_GUIDED),
                     PLAYER_UI_DISC_OPEN_FOLDER),
          "Open folder opens the folder the files go in");
    CHECK(disc_op_is(activate_flow_button(PLAYER_UI_ID_DISC_SECOND, FLOW_DISC_GUIDED),
                     PLAYER_UI_DISC_BACK),
          "Back still leaves the guided card");
    CHECK(activate_flow_button(PLAYER_UI_ID_DISC_OPEN_FOLDER, FLOW_DISC_BLOCKED).kind ==
              PLAYER_UI_ACTION_NONE,
          "a blocked disc with no files to supply has no Open folder");
    CHECK(wizard_op_is(activate_flow_button(PLAYER_UI_ID_WIZARD_PRIMARY, FLOW_WIZ_GUIDED),
                       PLAYER_UI_WIZARD_CHECK_AGAIN),
          "the guided Verify step's first action checks the same disc again");
    CHECK(wizard_op_is(activate_flow_button(PLAYER_UI_ID_WIZARD_OPEN_FOLDER, FLOW_WIZ_GUIDED),
                       PLAYER_UI_WIZARD_OPEN_INPUT_FOLDER),
          "the Verify step opens the folder the files go in");
    CHECK(wizard_op_is(activate_flow_button(PLAYER_UI_ID_WIZARD_SECOND, FLOW_WIZ_GUIDED),
                       PLAYER_UI_WIZARD_CHOOSE_DIFFERENT),
          "another disc can still be chosen from the guided Verify step");
    CHECK(wizard_op_is(activate_flow_button(PLAYER_UI_ID_WIZARD_CANCEL, FLOW_WIZ_GUIDED),
                       PLAYER_UI_WIZARD_CANCEL),
          "Cancel still leaves the wizard");
    for (size_t i = 0u; i < sizeof(guided) / sizeof(guided[0]); ++i) {
        CHECK(dump_flow_case(guided[i], dump, sizeof(dump)), "lay out a guided card");
        CHECK(strstr(dump, "\"EBOOT.elf\"") != NULL && strstr(dump, "\"lib00.prx\"") != NULL &&
                  strstr(dump, "copy of PSP_GAME/SYSDIR/EBOOT.BIN") != NULL,
              "each file is named with the disc file it is a copy of");
        CHECK(strstr(dump, "\"REPLACE\"") != NULL && strstr(dump, "\"NEEDED\"") != NULL &&
                  strstr(dump, "isn't a working program") != NULL,
              "a copy that can't be used is marked Replace and says why");
        CHECK(strstr(dump, "0 of 3 encrypted files ready") != NULL,
              "the card counts the files");
        CHECK(strstr(dump, "TEST00007/decrypted") != NULL, "the card names the folder");
        CHECK(strstr(dump, "\"CHECK AGAIN\"") != NULL && strstr(dump, "\"OPEN FOLDER\"") != NULL,
              "the card offers Check again and Open folder");
        CHECK(strstr(dump, "couldn't decrypt") != NULL, "the card says Nakagawa couldn't decrypt");
        CHECK(strstr(dump, "ADD TO LIBRARY") == NULL && strstr(dump, "open the disc again") == NULL,
              "the card neither adds the disc nor sends the player to import it again");
        CHECK(strstr(dump, "key file") == NULL && strstr(dump, "Key file") == NULL &&
                  strstr(dump, "keyfile") == NULL && strstr(dump, " keys") == NULL,
              "the card never asks for a key");
        CHECK(flow_case_fits(guided[i], 960, 540, dump, sizeof(dump)) &&
                  strstr(dump, "\"CHECK AGAIN\"") != NULL,
              "the guided card fits the 960 x 540 minimum window with Check again on it");
        CHECK(flow_case_fits(guided[i], 1280, 720, dump, sizeof(dump)) &&
                  strstr(dump, "\"CHECK AGAIN\"") != NULL,
              "the guided card fits 1280 x 720");
        CHECK(flow_case_fits(guided[i], 1280, 800, dump, sizeof(dump)) &&
                  strstr(dump, "\"lib01.prx\"") != NULL,
              "every listed file is on screen at 1280 x 800");
    }
    {
        /* The title page: the build waits for the same files. */
        PlayerUiTitle title = k_titles[1];
        PlayerUiTitleModel model;
        NkUiConfig config;
        NkUiTextBackend text = screen_test_text_backend();
        NkUi *ui;
        title.primary_action_label = "BUILD PACKAGE";
        title.primary_action_enabled = false;
        title.build_preflight_message = "The game's program is encrypted, and Nakagawa "
                                        "couldn't decrypt it.";
        title.build_preflight_folder = k_guide_folder;
        memset(&model, 0, sizeof(model));
        model.title = &title;
        model.title_index = 1u;
        model.logical_width = 1280.0f;
        model.logical_height = 800.0f;
        model.input_guide = guide_fixture();
        CHECK(activate_title_button(PLAYER_UI_ID_TITLE_CHECK_AGAIN, &model).kind ==
                  PLAYER_UI_ACTION_CHECK_INPUT_AGAIN,
              "the title page's Check again runs the build check again");
        CHECK(activate_title_button(PLAYER_UI_ID_TITLE_CHECK_AGAIN, &model).title_index == 1u,
              "Check again is for this title");
        CHECK(activate_title_button(PLAYER_UI_ID_TITLE_OPEN_INPUT_FOLDER, &model).kind ==
                  PLAYER_UI_ACTION_OPEN_BUILD_INPUT_FOLDER,
              "the title page's Open folder opens the input folder");
        memset(&config, 0, sizeof(config));
        config.host = NK_UI_HOST_LAUNCHER;
        config.text = &text;
        ui = screen_ui_create(&config);
        CHECK(ui != NULL, "create the title page");
        if (ui != NULL) {
            set_test_viewport(ui, 1280, 800);
            for (int frame = 0; frame < 2; ++frame) {
                nk_ui_begin(ui, 0.0);
                (void)player_ui_screen_title(ui, &model);
                (void)end_frame(ui);
            }
            (void)dump_frame(ui, dump, sizeof(dump));
            CHECK(strstr(dump, "\"EBOOT.elf\"") != NULL && strstr(dump, "\"CHECK AGAIN\"") != NULL &&
                      strstr(dump, "TEST00007/decrypted") != NULL,
                  "the title page lists the files, the folder and Check again");
            model.input_guide.file_count = 0u;
            nk_ui_begin(ui, 0.0);
            (void)player_ui_screen_title(ui, &model);
            (void)end_frame(ui);
            (void)dump_frame(ui, dump, sizeof(dump));
            CHECK(strstr(dump, "CHECK AGAIN") == NULL && strstr(dump, "\"OPEN FOLDER\"") != NULL &&
                      strstr(dump, "couldn't decrypt it.") != NULL,
                  "with no files listed the page keeps its refusal and Open folder");
            nk_ui_destroy(ui);
        }
    }
}

/* #1302: Settings in the next UI. Every control returns the op main.c runs with
   the existing handlers, and each page fits the minimum window. */
/* The waves a launcher frame at now_s queues under these display settings, and
   whether the frame asks to be woken for the next wave step. */
static bool display_waves_at(const PlayerUiDisplay *display, double now_s,
                             NkUiWavesCommand *out, bool *out_wakes) {
    NkUiConfig config;
    NkUiTextBackend text = screen_test_text_backend();
    NkUiViewport viewport = launcher_viewport(1280, 720, 1.0f);
    const NkUiDrawList *draw;
    bool found = false;
    NkUi *ui;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    if (ui == NULL) return false;
    player_ui_apply_display(ui, &viewport, display, NK_UI_PROMPT_KEYCAPS);
    nk_ui_set_viewport(ui, &viewport);
    nk_ui_begin(ui, now_s);
    (void)nk_ui_waves_element(ui, 1u, (NkUiRect){0.0f, 0.0f, 1280.0f, 720.0f}, 0u);
    draw = end_frame(ui);
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
        if (draw->cmd[i].kind == NK_UI_DRAW_CUSTOM &&
            draw->cmd[i].custom_kind == NK_UI_CUSTOM_WAVES && draw->cmd[i].custom != NULL) {
            memcpy(out, draw->cmd[i].custom, sizeof(*out));
            found = true;
        }
    }
    *out_wakes = nk_ui_next_wake(ui, NULL);
    nk_ui_destroy(ui);
    return found;
}

/* Settings > Reduce motion reaches the design system: the waves hold one frame
   and the launcher is not woken for them. Before player_ui_apply_display the
   launcher handed over only the prompt style, and the waves kept moving. */
static void test_display_settings_reach_the_design_system(void) {
    PlayerUiDisplay display;
    NkUiWavesCommand early;
    NkUiWavesCommand late;
    bool wakes_early = true;
    bool wakes_late = true;
    memset(&display, 0, sizeof(display));
    display.reduce_motion = true;
    CHECK(display_waves_at(&display, 1.0, &early, &wakes_early) &&
              display_waves_at(&display, 9.5, &late, &wakes_late),
          "reduce motion: the launcher frame queues the waves");
    CHECK(memcmp(early.phase, late.phase, sizeof(early.phase)) == 0 &&
              memcmp(early.width_phase, late.width_phase, sizeof(early.width_phase)) == 0,
          "reduce motion: the waves hold the same frame as time passes");
    CHECK(!wakes_early && !wakes_late, "reduce motion: no wake is scheduled for the waves");
    display.reduce_motion = false;
    CHECK(display_waves_at(&display, 1.0, &early, &wakes_early) &&
              display_waves_at(&display, 9.5, &late, &wakes_late),
          "motion on: the launcher frame queues the waves");
    CHECK(memcmp(early.phase, late.phase, sizeof(early.phase)) != 0,
          "motion on: the waves move as time passes");
    CHECK(wakes_early && wakes_late, "motion on: the next wave step is scheduled");
}

/* Whether a launcher frame with one focused button draws the high-contrast
   ring's black keyline, under these display settings. */
static bool display_draws_black_keyline(const PlayerUiDisplay *display) {
    NkUiConfig config;
    NkUiTextBackend text = screen_test_text_backend();
    NkUiViewport viewport = launcher_viewport(1280, 720, 1.0f);
    const NkUiDrawList *draw = NULL;
    bool black = false;
    NkUi *ui;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    if (ui == NULL) return false;
    player_ui_apply_display(ui, &viewport, display, NK_UI_PROMPT_KEYCAPS);
    nk_ui_set_viewport(ui, &viewport);
    nk_ui_focus(ui, 7u);
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)nk_ui_button(ui, 7u, "Play", NK_UI_BUTTON_PRIMARY);
        draw = end_frame(ui);
    }
    for (uint32_t i = 0u; draw != NULL && i < draw->nv; ++i) {
        if (draw->v[i].rgba_pm == 0x000000FFu) black = true;
    }
    nk_ui_destroy(ui);
    return black;
}

/* Settings > Accessibility's high-contrast focus and interface size reach the
   design system as well: the ring gains its black keyline, and the viewport
   takes the size as its UI scale (Automatic follows the display). */
static void test_accessibility_settings_reach_the_design_system(void) {
    PlayerUiDisplay display;
    NkUiViewport viewport = launcher_viewport(1920, 1080, 1.0f);
    NkUiConfig config;
    NkUi *ui;
    memset(&display, 0, sizeof(display));
    CHECK(!display_draws_black_keyline(&display), "the standard ring has no black keyline");
    display.high_contrast_focus = true;
    CHECK(display_draws_black_keyline(&display),
          "high-contrast focus draws the ring between black keylines");
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create a launcher context for the interface size");
    if (ui == NULL) return;
    display.interface_size_pct = 150;
    player_ui_apply_display(ui, &viewport, &display, NK_UI_PROMPT_KEYCAPS);
    CHECK(viewport.ui_scale_pct == 150 && viewport.text_size_pct == 100 &&
              nk_ui_scale_for_viewport(&viewport).density == 1.5f,
          "a 150% interface size draws a 1920 x 1080 window's layout at 1.5");
    display.interface_size_pct = 0;
    viewport.display_scale = 1.25f;
    player_ui_apply_display(ui, &viewport, &display, NK_UI_PROMPT_KEYCAPS);
    CHECK(viewport.ui_scale_pct == 0 && nk_ui_scale_for_viewport(&viewport).density == 1.25f,
          "an Automatic interface size follows the display's scale");
    display.text_size_pct = 150;
    player_ui_apply_display(ui, &viewport, &display, NK_UI_PROMPT_KEYCAPS);
    CHECK(viewport.text_size_pct == 150 && nk_ui_text_scale_for_viewport(&viewport) == 1.5f &&
              nk_ui_scale_for_viewport(&viewport).density == 1.25f,
          "Text size Larger reaches the viewport as type at 1.5, leaving the density alone");
    display.text_size_pct = 175;
    player_ui_apply_display(ui, &viewport, &display, NK_UI_PROMPT_KEYCAPS);
    CHECK(viewport.text_size_pct == 100, "a text size the launcher does not offer is 100%");
    nk_ui_destroy(ui);
}

static bool run_ends_in_ellipsis(const NkUiTextRun *run);
static bool flow_case_text_whole_by_id(FlowCase which, int width, int height, NkUiId scroller,
                                       const char *const *ends, size_t end_count, const NkUiId *ids);
static bool flow_case_text_whole(FlowCase which, int width, int height, NkUiId scroller,
                                 const char *const *ends, size_t end_count) {
    return flow_case_text_whole_by_id(which, width, height, scroller, ends, end_count, NULL);
}
static bool flow_case_lines_drawn_whole(FlowCase which, int width, int height, NkUiId scroller,
                                        const char *const *lines, size_t count);
static bool online_play_card_reads(int width, int height, int text_pct, bool must_scroll);

/* The tabs of Settings > Enhanced as a person reads them: each tab's name on the strip and its
   parts from the top. Written out here, not taken from the page's own table
   (PLAYER_UI_ENHANCED_LAYOUT), so that what is on screen is compared with something else. */
static const struct {
    const char *tab;
    int count;
    int parts[11];
} k_enhanced_shown[PLAYER_UI_ENHANCED_GROUP_COUNT] = {
    {"PICTURE", 11,
     {PLAYER_PART_FILTERING, PLAYER_PART_WIDE, PLAYER_PART_UPSCALE, PLAYER_PART_TEXPACK,
      PLAYER_PART_TWIN, PLAYER_PART_SSAA, PLAYER_PART_MIPS, PLAYER_PART_TEXSCALE,
      PLAYER_PART_SMART2D, PLAYER_PART_DEPTH, PLAYER_PART_TEXT}},
    {"MOTION", 1, {PLAYER_PART_SMOOTH}},
    {"SOUND", 2, {PLAYER_PART_SAS, PLAYER_PART_PEAK}},
    {"CONTROLS", 1, {PLAYER_PART_STICK}},
    {"ON-SCREEN", 2, {PLAYER_PART_READOUT, PLAYER_PART_NOTICE}},
    {"ADVANCED", 5,
     {PLAYER_PART_TESS, PLAYER_PART_CULL, PLAYER_PART_LOAD, PLAYER_PART_PAD,
      PLAYER_PART_SHADOW}}};

/* The tab a part is on, by that table; -1 for a part on none. */
static int enhanced_tab_of(int part) {
    for (int tab = 0; tab < PLAYER_UI_ENHANCED_GROUP_COUNT; ++tab) {
        for (int row = 0; row < k_enhanced_shown[tab].count; ++row) {
            if (k_enhanced_shown[tab].parts[row] == part) return tab;
        }
    }
    return -1;
}

/* A part that acts only in Ace says so first in its sentence; test_player_state checks the
   shipped table's ace_only against the same words. */
static bool enhanced_part_is_ace_only(int part) {
    return strncmp(k_enhanced_parts[part].sentence, "Ace only", 8) == 0;
}

/* Whether the active tab's rows scroll inside their list in a window of this size. */
static bool enhanced_list_scrolls(FlowCase which, int width, int height) {
    NkUi *ui = NULL;
    NkUiScrollState state;
    const NkUiDrawList *draw = flow_case_layout(which, width, height, &ui);
    bool scrolls = draw != NULL && ui != NULL &&
                   nk_ui_scroll_state(ui, ENHANCED_TEST_LIST_ID(g_enhanced_tab), &state) &&
                   state.max_offset > 0.0f;
    if (ui != NULL) nk_ui_destroy(ui);
    return scrolls;
}

/* Settings > Enhanced in a 1280 x 1600 window, where every row of a tab is on screen: the
   page is laid out, then `id` is focused, one event is sent, and the action the page
   returns for it is the result. dir is read for NK_UI_EV_NAV. */
/* Focuses `id` on Settings > Enhanced, then sends a step (`dir`) and a tab move (`tab_dir`)
   in one frame, as a press of Left or Right and a shoulder arriving together (audit
   2026-11-17, F-2e253594). */
static PlayerUiAction enhanced_send_step_and_tab(FlowCase which, NkUiId id, NkUiNavDir dir,
                                                 NkUiNavDir tab_dir) {
    NkUiConfig config;
    NkUiTextBackend text = screen_test_text_backend();
    NkUiViewport viewport = launcher_viewport(1280, 1600, 1.0f);
    NkUiScale scale = nk_ui_scale_for_viewport(&viewport);
    NkUiEvent event;
    NkUi *ui;
    PlayerUiAction result = {PLAYER_UI_ACTION_NONE, PLAYER_UI_PRIMARY_NONE, 0u, -1};
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    if (ui == NULL) return result;
    nk_ui_set_viewport(ui, &viewport);
    g_flow_width = scale.logical_w;
    g_flow_height = scale.logical_h;
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)draw_flow_case(ui, which);
        (void)nk_ui_end(ui);
        if (frame == 0) nk_ui_focus(ui, id);
    }
    memset(&event, 0, sizeof(event));
    event.type = NK_UI_EV_NAV;
    event.dir = dir;
    event.down = true;
    nk_ui_push_event(ui, &event);
    memset(&event, 0, sizeof(event));
    event.type = NK_UI_EV_TAB;
    event.dir = tab_dir;
    event.down = true;
    nk_ui_push_event(ui, &event);
    nk_ui_begin(ui, 0.0);
    result = draw_flow_case(ui, which);
    (void)nk_ui_end(ui);
    g_flow_width = 1280.0f;
    g_flow_height = 800.0f;
    nk_ui_destroy(ui);
    return result;
}

static PlayerUiAction enhanced_send(FlowCase which, NkUiId id, NkUiEventType type,
                                    NkUiNavDir dir) {
    NkUiConfig config;
    NkUiTextBackend text = screen_test_text_backend();
    NkUiViewport viewport = launcher_viewport(1280, 1600, 1.0f);
    NkUiScale scale = nk_ui_scale_for_viewport(&viewport);
    NkUiEvent event;
    NkUi *ui;
    PlayerUiAction result = {PLAYER_UI_ACTION_NONE, PLAYER_UI_PRIMARY_NONE, 0u, -1};
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    if (ui == NULL) return result;
    nk_ui_set_viewport(ui, &viewport);
    g_flow_width = scale.logical_w;
    g_flow_height = scale.logical_h;
    nk_ui_begin(ui, 0.0);
    (void)draw_flow_case(ui, which);
    (void)nk_ui_end(ui);
    nk_ui_focus(ui, id);
    if (type == NK_UI_EV_NAV) {
        /* The frame after the request is the first with `id` focused in the focus graph,
           which is what decides whether Left and Right are the focused control's. An
           activation is sent at once, as a pointer's press and release on a value are: a
           value hands focus to its row as soon as it is drawn with it. */
        nk_ui_begin(ui, 0.0);
        (void)draw_flow_case(ui, which);
        (void)nk_ui_end(ui);
    }
    memset(&event, 0, sizeof(event));
    event.type = type;
    event.dir = dir;
    event.down = true;
    nk_ui_push_event(ui, &event);
    nk_ui_begin(ui, 0.0);
    result = draw_flow_case(ui, which);
    (void)nk_ui_end(ui);
    g_flow_width = 1280.0f;
    g_flow_height = 800.0f;
    nk_ui_destroy(ui);
    return result;
}

/* The lines of text an element of the page drew, top to bottom, while the card was read from
   its top to its end. */
typedef struct {
    struct { int y; char text[200]; } line[24];
    int count;
} EnhancedLines;

/* Adds the lines element `id` drew in this draw list; `scrolled` is how far, in window
   pixels, the card had scrolled, so a line seen at two scroll positions is counted once. */
static void enhanced_lines_add(EnhancedLines *lines, const NkUiDrawList *draw, NkUiId id,
                               int scrolled) {
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
        const NkUiTextRun *run = draw->cmd[i].kind == NK_UI_DRAW_TEXT
                                     ? (const NkUiTextRun *)draw->cmd[i].custom : NULL;
        size_t length;
        int y;
        int at = 0;
        bool seen = false;
        if (run == NULL || run->text == NULL || draw->cmd[i].element_id != id) continue;
        y = draw->cmd[i].bounds[1] + scrolled;
        for (int k = 0; k < lines->count && !seen; ++k) {
            seen = abs(lines->line[k].y - y) <= 3;
        }
        if (seen || lines->count >= (int)(sizeof(lines->line) / sizeof(lines->line[0]))) continue;
        while (at < lines->count && lines->line[at].y < y) ++at;
        memmove(&lines->line[at + 1], &lines->line[at],
                (size_t)(lines->count - at) * sizeof(lines->line[0]));
        length = run->length;
        while (length > 0u && run->text[length - 1u] == ' ') --length;
        if (length >= sizeof(lines->line[at].text)) length = sizeof(lines->line[at].text) - 1u;
        memcpy(lines->line[at].text, run->text, length);
        lines->line[at].text[length] = '\0';
        lines->line[at].y = y;
        ++lines->count;
    }
}

/* Those lines joined by one space each: the text as written. */
static void enhanced_lines_join(const EnhancedLines *lines, char *out, size_t cap) {
    size_t used = 0u;
    out[0] = '\0';
    for (int k = 0; k < lines->count; ++k) {
        int wrote = snprintf(out + used, cap - used, "%s%s", k > 0 ? " " : "",
                             lines->line[k].text);
        if (wrote < 0 || (size_t)wrote >= cap - used) break;
        used += (size_t)wrote;
    }
}

/* Whether the panel beside the list reads exactly this for the control g_enhanced_focus_id
   names, in a window of width x height at the current text size: the name, the value, the
   whole sentence and the whole note (NULL: none drawn), word for word, with the "Focused
   option" line when `focused`, and no text run of the page cut to an ellipsis. Where the
   page is taller than the window (a larger text size) the card is read to its end, 120 px at
   a time, as the player scrolls it, and so is the panel's own column where its text is
   taller than the panel. */
static bool enhanced_panel_reads(FlowCase which, int width, int height, const char *name,
                                 const char *value, const char *sentence, const char *note,
                                 bool focused) {
    static const struct { uint32_t offset; const char *what; } parts[] = {
        {0x001701u, "first line"}, {0x001702u, "name"}, {0x001703u, "value"},
        {0x001706u, "sentence"}, {0x001707u, "note"}};
    static EnhancedLines lines[5];
    static char got[1024];
    const char *want[5];
    NkUi *ui = NULL;
    const NkUiDrawList *draw = flow_case_layout(which, width, height, &ui);
    NkUiViewport viewport = launcher_viewport(width, height, 1.0f);
    NkUiScale scale;
    NkUiScrollState state;
    bool reads = draw != NULL && ui != NULL;
    float offset = 0.0f;
    viewport.text_size_pct = g_flow_text_size_pct;
    scale = nk_ui_scale_for_viewport(&viewport);
    memset(lines, 0, sizeof(lines));
    want[0] = focused ? "FOCUSED OPTION" : "";
    want[1] = name;
    want[2] = value;
    want[3] = sentence;
    want[4] = note != NULL ? note : "";
    while (reads && draw != NULL) {
        /* At each place of the card, the panel's own column is read to its end the same way
           (it scrolls inside the panel where its text is taller than the list box). */
        float column = 0.0f;
        for (;;) {
            for (size_t p = 0u; p < sizeof(parts) / sizeof(parts[0]); ++p) {
                enhanced_lines_add(&lines[p], draw,
                                   NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, parts[p].offset),
                                   (int)((offset + column) * scale.density + 0.5f));
            }
            for (uint32_t i = 0u; i < draw->ncmd; ++i) {
                const NkUiTextRun *run = draw->cmd[i].kind == NK_UI_DRAW_TEXT
                                             ? (const NkUiTextRun *)draw->cmd[i].custom
                                             : NULL;
                if (run != NULL && run->text != NULL && run_ends_in_ellipsis(run)) {
                    fprintf(stderr, "  cut short at %d x %d, %d%% text: %08X \"%.*s\"\n",
                            width, height, g_flow_text_size_pct,
                            (unsigned)draw->cmd[i].element_id,
                            (int)(run->length > 70u ? 70u : run->length), run->text);
                    reads = false;
                }
            }
            if (!nk_ui_scroll_state(ui, PLAYER_UI_ID_ENHANCED_DETAIL_BODY, &state) ||
                column >= state.max_offset) {
                break;
            }
            column += 120.0f;
            if (column > state.max_offset) column = state.max_offset;
            nk_ui_scroll_to(ui, PLAYER_UI_ID_ENHANCED_DETAIL_BODY, column);
            g_flow_width = scale.logical_w;
            g_flow_height = scale.logical_h;
            for (int frame = 0; frame < 2; ++frame) {
                nk_ui_begin(ui, 0.0);
                (void)draw_flow_case(ui, which);
                draw = nk_ui_end(ui);
            }
            g_flow_width = 1280.0f;
            g_flow_height = 800.0f;
        }
        if (column > 0.0f) nk_ui_scroll_to(ui, PLAYER_UI_ID_ENHANCED_DETAIL_BODY, 0.0f);
        if (!nk_ui_scroll_state(ui, FLOW_ID_CARD, &state) || offset >= state.max_offset) break;
        offset += 120.0f;
        if (offset > state.max_offset) offset = state.max_offset;
        nk_ui_scroll_to(ui, FLOW_ID_CARD, offset);
        g_flow_width = scale.logical_w;
        g_flow_height = scale.logical_h;
        for (int frame = 0; frame < 2; ++frame) {
            nk_ui_begin(ui, 0.0);
            (void)draw_flow_case(ui, which);
            draw = nk_ui_end(ui);
        }
        g_flow_width = 1280.0f;
        g_flow_height = 800.0f;
    }
    for (size_t p = 0u; reads && p < sizeof(parts) / sizeof(parts[0]); ++p) {
        enhanced_lines_join(&lines[p], got, sizeof(got));
        if (strcmp(got, want[p]) != 0) {
            fprintf(stderr, "  the panel's %s at %d x %d, %d%% text: \"%s\", not \"%s\"\n",
                    parts[p].what, width, height, g_flow_text_size_pct, got, want[p]);
            reads = false;
        }
    }
    if (ui != NULL) nk_ui_destroy(ui);
    return reads;
}

/* What one row of Settings > Enhanced shows, in a 1280 x 1600 window where every row of the
   active tab is on screen: whether the row with id `row` draws `name` as its name and marks
   `value`, and that value alone. A part's row (part >= 0) marks one of its value boxes, the
   raised or accent-filled one, and every other box of the row is flat; a pinned row
   (part < 0) shows its value as "< value >". The value is read from the row that owns it,
   not found somewhere on the page. */
static bool enhanced_row_shows(FlowCase which, NkUiId row, int part, const char *name,
                               const char *value) {
    const NkUiTheme *theme = nk_ui_theme_n1();
    NkUi *ui = NULL;
    const NkUiDrawList *draw = flow_case_layout(which, 1280, 1600, &ui);
    const bool toggle = part >= 0 && which != FLOW_SETTINGS_ACE_TITLE &&
                        k_enhanced_words[part].labels == k_enhanced_switch_labels;
    if (toggle) value = strcmp(value, "On") == 0 ? "ON" : "OFF";
    char got_name[96] = "";
    char got_value[96] = "";
    int marked = 0;
    bool shows;
    for (int box = -2; draw != NULL && box < (part >= 0 ? 8 : 0); ++box) {
        /* -2: the row's name; -1: its "< value >" box; 0 and up: a value box of the part. */
        const NkUiId text_id = box == -2 ? nk_ui_child_id(row, 2u)
                               : box == -1 ? (toggle ? row : nk_ui_child_id(row, 8u))
                               : nk_ui_child_id(ENHANCED_TEST_CHOICE_ID(part, box), 1u);
        const NkUiTextRun *text = NULL;
        bool raised = box < 0;
        char *out = box == -2 ? got_name : got_value;
        size_t length;
        for (uint32_t i = 0u; i < draw->ncmd; ++i) {
            const NkUiDrawCmd *cmd = &draw->cmd[i];
            if (box >= 0 && cmd->kind == NK_UI_DRAW_RECTANGLE &&
                cmd->element_id == ENHANCED_TEST_CHOICE_ID(part, box)) {
                raised = cmd->rgba_pm != theme->surface;
            } else if (cmd->kind == NK_UI_DRAW_TEXT && cmd->element_id == text_id) {
                text = (const NkUiTextRun *)cmd->custom;
            }
        }
        if (text == NULL || text->text == NULL || !raised) continue;
        if (box != -2) ++marked;
        length = text->length;
        while (length > 0u && text->text[length - 1u] == ' ') --length;
        if (length >= sizeof(got_name)) length = sizeof(got_name) - 1u;
        memcpy(out, text->text, length);
        out[length] = '\0';
    }
    shows = marked == 1 && strcmp(got_name, name) == 0 && strcmp(got_value, value) == 0;
    if (!shows) {
        fprintf(stderr, "  the row %08X reads \"%s\" and marks %d value(s), the last \"%s\": "
                "not \"%s\" and \"%s\" alone\n", (unsigned)row, got_name, marked, got_value,
                name, value);
    }
    if (ui != NULL) nk_ui_destroy(ui);
    return shows;
}

static void test_settings_pages(void) {
    static char dump[CASE_DUMP_CAP];
    static const struct { FlowCase which; NkUiId id; PlayerUiSettingsOp op; const char *what; }
        cases[] = {
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_RESOLUTION, PLAYER_UI_SETTINGS_CYCLE_RESOLUTION,
         "the resolution button cycles the scale"},
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_VSYNC, PLAYER_UI_SETTINGS_TOGGLE_VSYNC,
         "the VSync button toggles VSync"},
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_FULLSCREEN, PLAYER_UI_SETTINGS_TOGGLE_FULLSCREEN,
         "the fullscreen button toggles game fullscreen"},
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_SCALING, PLAYER_UI_SETTINGS_CYCLE_SCALING,
         "the scaling button cycles the scaling"},
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_VOLUME_DOWN, PLAYER_UI_SETTINGS_VOLUME_DOWN,
         "minus lowers the volume"},
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_VOLUME_UP, PLAYER_UI_SETTINGS_VOLUME_UP,
         "plus raises the volume"},
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_UI_SOUNDS, PLAYER_UI_SETTINGS_TOGGLE_UI_SOUNDS,
         "the menu sounds button toggles them"},
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_LAUNCHER_MUSIC,
         PLAYER_UI_SETTINGS_TOGGLE_LAUNCHER_MUSIC, "the launcher music button toggles it"},
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_MUSIC_VOLUME_DOWN,
         PLAYER_UI_SETTINGS_MUSIC_VOLUME_DOWN, "minus lowers the music volume"},
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_MUSIC_VOLUME_UP, PLAYER_UI_SETTINGS_MUSIC_VOLUME_UP,
         "plus raises the music volume"},
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_GAME_MUSIC, PLAYER_UI_SETTINGS_TOGGLE_GAME_MUSIC,
         "the game page music button toggles the page's clip"},
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_ACCESSIBILITY,
         PLAYER_UI_SETTINGS_OPEN_ACCESSIBILITY, "Accessibility opens its page"},
        {FLOW_SETTINGS_ACCESSIBILITY, PLAYER_UI_ID_SETTINGS_INTERFACE_SIZE,
         PLAYER_UI_SETTINGS_CYCLE_INTERFACE_SIZE, "the interface size button steps the size"},
        {FLOW_SETTINGS_ACCESSIBILITY, PLAYER_UI_ID_SETTINGS_TEXT_SIZE,
         PLAYER_UI_SETTINGS_CYCLE_TEXT_SIZE, "the text size button steps the text size"},
        {FLOW_SETTINGS_ACCESSIBILITY, PLAYER_UI_ID_SETTINGS_HIGH_CONTRAST,
         PLAYER_UI_SETTINGS_CYCLE_HIGH_CONTRAST, "the high contrast button steps its choice"},
        {FLOW_SETTINGS_ACCESSIBILITY, PLAYER_UI_ID_SETTINGS_REDUCE_MOTION,
         PLAYER_UI_SETTINGS_CYCLE_REDUCE_MOTION, "the reduce motion button steps its choice"},
        {FLOW_SETTINGS_ACCESSIBILITY, PLAYER_UI_ID_SETTINGS_BACK, PLAYER_UI_SETTINGS_BACK,
         "Back leaves Accessibility"},
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_ACE_OPEN, PLAYER_UI_SETTINGS_OPEN_ACE,
         "the one Play mode row opens Settings > Enhanced"},
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_SAVE_BACKUPS_DOWN,
         PLAYER_UI_SETTINGS_SAVE_BACKUPS_DOWN, "minus lowers the automatic save backup count"},
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_SAVE_BACKUPS_UP,
         PLAYER_UI_SETTINGS_SAVE_BACKUPS_UP, "plus raises the automatic save backup count"},
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_OPEN_DATA_FOLDER,
         PLAYER_UI_SETTINGS_OPEN_DATA_FOLDER, "Open data folder shows the data folder"},
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_OPEN_LOGS, PLAYER_UI_SETTINGS_OPEN_LOGS,
         "Open logs shows the logs folder"},
        {FLOW_SETTINGS_ACE, PLAYER_UI_ID_SETTINGS_ACE_MODE, PLAYER_UI_SETTINGS_CYCLE_PLAY_MODE,
         "the page's play mode row steps it"},
        {FLOW_SETTINGS_ACE, PLAYER_UI_ID_SETTINGS_PRESET, PLAYER_UI_SETTINGS_CYCLE_PRESET,
         "the graphics preset row, on Settings > Enhanced now, steps the preset"},
        {FLOW_SETTINGS_ACE, PLAYER_UI_ID_SETTINGS_BACK, PLAYER_UI_SETTINGS_BACK,
         "Done leaves Enhanced"},
        {FLOW_SETTINGS_ACE_OFF, PLAYER_UI_ID_SETTINGS_ACE_MODE, PLAYER_UI_SETTINGS_CYCLE_PLAY_MODE,
         "with the library Authentic its play mode row still steps it"},
        {FLOW_SETTINGS_ACE_OFF, PLAYER_UI_ID_SETTINGS_PRESET, PLAYER_UI_SETTINGS_CYCLE_PRESET,
         "with the library Authentic the graphics preset row still steps the preset"},
        {FLOW_SETTINGS_ACE_TITLE, PLAYER_UI_ID_SETTINGS_ACE_MODE,
         PLAYER_UI_SETTINGS_CYCLE_PLAY_MODE, "a game's Enhanced page steps its play mode"},
        {FLOW_SETTINGS_ACE_TITLE, PLAYER_UI_ID_SETTINGS_TEXPACK_CHOOSE,
         PLAYER_UI_SETTINGS_CHOOSE_TEXPACK, "Texture pack folder opens its picker"},
        {FLOW_SETTINGS_ACE_TITLE, PLAYER_UI_ID_SETTINGS_BACK, PLAYER_UI_SETTINGS_BACK,
         "Done leaves a game's Enhanced page"},
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_LAUNCHER_FULLSCREEN,
         PLAYER_UI_SETTINGS_TOGGLE_LAUNCHER_FULLSCREEN, "the launcher fullscreen button toggles it"},
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_CONTROLLER, PLAYER_UI_SETTINGS_OPEN_CONTROLLER,
         "Controller settings opens the controller screen"},
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_DONE, PLAYER_UI_SETTINGS_DONE,
         "Done saves and closes Settings"},
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_UPDATES, PLAYER_UI_SETTINGS_CHECK_UPDATES,
         "Check for updates opens Updates and asks GitHub"},
        {FLOW_SETTINGS_UPDATES, PLAYER_UI_ID_UPDATE_DOWNLOAD, PLAYER_UI_SETTINGS_DOWNLOAD_UPDATE,
         "Download fetches the newer version only when pressed"},
        {FLOW_SETTINGS_UPDATES, PLAYER_UI_ID_UPDATE_PAGE, PLAYER_UI_SETTINGS_OPEN_RELEASE_PAGE,
         "Open release page opens it"},
        {FLOW_SETTINGS_UPDATES, PLAYER_UI_ID_UPDATE_AT_START,
         PLAYER_UI_SETTINGS_TOGGLE_UPDATE_AT_START, "the check-at-start switch toggles it"},
        {FLOW_SETTINGS_UPDATES, PLAYER_UI_ID_SETTINGS_BACK, PLAYER_UI_SETTINGS_BACK,
         "Back leaves Updates"},
        {FLOW_SETTINGS_UPDATE_FAILED, PLAYER_UI_ID_UPDATE_CHECK, PLAYER_UI_SETTINGS_CHECK_UPDATES,
         "Check again asks GitHub again, only when pressed"},
        {FLOW_SETTINGS_UPDATE_NO_KEY, PLAYER_UI_ID_UPDATE_PAGE,
         PLAYER_UI_SETTINGS_OPEN_RELEASE_PAGE,
         "without a signing key, Open release page is what Updates offers"},
        {FLOW_SETTINGS_UPDATE_REFUSED, PLAYER_UI_ID_UPDATE_PAGE,
         PLAYER_UI_SETTINGS_OPEN_RELEASE_PAGE,
         "a refused download still offers its release page"},
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_PROBLEM_REPORT,
         PLAYER_UI_SETTINGS_OPEN_PROBLEM_REPORT, "Problem report opens its page"},
        {FLOW_SETTINGS_REPORT, PLAYER_UI_ID_REPORT_CREATE, PLAYER_UI_SETTINGS_CREATE_REPORT,
         "Create the report writes the ZIP, only when pressed"},
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_ONLINE, PLAYER_UI_SETTINGS_OPEN_ONLINE,
         "Online and developer opens its page"},
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_NOTICES, PLAYER_UI_SETTINGS_OPEN_NOTICES,
         "Third-party notices opens its page"},
        {FLOW_SETTINGS, PLAYER_UI_ID_SETTINGS_BUILD_CACHE, PLAYER_UI_SETTINGS_OPEN_BUILD_CACHE,
         "Build tools and cache opens its page"},
        {FLOW_SETTINGS_BUILD_CACHE, PLAYER_UI_ID_SETTINGS_SHARE_LIBRARIES,
         PLAYER_UI_SETTINGS_TOGGLE_SHARE_LIBRARIES, "the share switch toggles library sharing"},
        {FLOW_SETTINGS_BUILD_CACHE, PLAYER_UI_ID_SETTINGS_BUILD_SPEED,
         PLAYER_UI_SETTINGS_CYCLE_BUILD_SPEED,
         "the build speed button steps Background, Balanced, Fastest"},
        {FLOW_SETTINGS_BUILD_CACHE, PLAYER_UI_ID_SETTINGS_CLEAR_LIBRARIES,
         PLAYER_UI_SETTINGS_CLEAR_SHARED_LIBRARIES, "Clear shared library cache clears it"},
        {FLOW_SETTINGS_BUILD_CACHE, PLAYER_UI_ID_SETTINGS_REMOVE_TOOLS,
         PLAYER_UI_SETTINGS_OPEN_REMOVE_TOOLS, "Remove build tools asks first"},
        {FLOW_SETTINGS_BUILD_CACHE, PLAYER_UI_ID_SETTINGS_BACK, PLAYER_UI_SETTINGS_BACK,
         "Back returns to Settings from build tools and cache"},
        {FLOW_SETTINGS_ONLINE, PLAYER_UI_ID_SETTINGS_DEVELOPER,
         PLAYER_UI_SETTINGS_TOGGLE_DEVELOPER, "the developer switch toggles developer mode"},
        {FLOW_SETTINGS_ONLINE, PLAYER_UI_ID_SETTINGS_DEVELOPER_LOG,
         PLAYER_UI_SETTINGS_OPEN_DEVELOPER_LOG, "developer mode offers the developer log"},
        {FLOW_SETTINGS_ONLINE, PLAYER_UI_ID_SETTINGS_BACK, PLAYER_UI_SETTINGS_BACK,
         "Back returns to Settings"},
        {FLOW_SETTINGS_ONLINE, PLAYER_UI_ID_SETTINGS_DISCORD, PLAYER_UI_SETTINGS_TOGGLE_DISCORD,
         "the Discord status switch toggles it"},
        {FLOW_SETTINGS_ONLINE, PLAYER_UI_ID_SETTINGS_ONLINE_PLAY,
         PLAYER_UI_SETTINGS_OPEN_ONLINE_PLAY, "Online play opens its page"},
        {FLOW_SETTINGS_ONLINE, PLAYER_UI_ID_SETTINGS_LOCAL_PLAY_TOGGLE,
         PLAYER_UI_SETTINGS_TOGGLE_LOCAL_PLAY, "the Local play switch asks for its card"},
        {FLOW_SETTINGS_ONLINE_PLAY, PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_TOGGLE,
         PLAYER_UI_SETTINGS_TOGGLE_ONLINE_PLAY, "the Online play switch asks for its card"},
        {FLOW_SETTINGS_ONLINE_PLAY, PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_PRESET,
         PLAYER_UI_SETTINGS_OPEN_ONLINE_PLAY_SERVERS, "Server opens the picker"},
        {FLOW_SETTINGS_ONLINE_PLAY, PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_PORT,
         PLAYER_UI_SETTINGS_EDIT_ONLINE_PLAY_PORT, "Port offset opens its editor"},
        {FLOW_SETTINGS_ONLINE_PLAY, PLAYER_UI_ID_SETTINGS_CONSOLE_ID,
         PLAYER_UI_SETTINGS_NEW_CONSOLE_ID, "New console ID asks for a new one"},
        {FLOW_SETTINGS_ONLINE_PLAY, PLAYER_UI_ID_SETTINGS_BACK, PLAYER_UI_SETTINGS_BACK,
         "Back returns to Online and developer"},
        {FLOW_SETTINGS_ONLINE_PLAY_CARD, PLAYER_UI_ID_ONLINE_PLAY_TURN_ON,
         PLAYER_UI_SETTINGS_ONLINE_PLAY_TURN_ON, "the card's TURN ON turns it on"},
        {FLOW_SETTINGS_ONLINE_PLAY_CARD, PLAYER_UI_ID_ONLINE_PLAY_NOT_NOW,
         PLAYER_UI_SETTINGS_ONLINE_PLAY_NOT_NOW, "the card's NOT NOW changes nothing"},
        {FLOW_SETTINGS_ONLINE_PLAY_CARD, PLAYER_UI_ID_ONLINE_PLAY_CHANGE_SERVER,
         PLAYER_UI_SETTINGS_ONLINE_PLAY_CHANGE_SERVER, "the card's CHANGE SERVER opens the picker"},
        {FLOW_SETTINGS_ACHIEVEMENTS_CARD, PLAYER_UI_ID_ACHIEVEMENTS_AGREE,
         PLAYER_UI_SETTINGS_ACHIEVEMENTS_AGREE,
         "RetroAchievements' card's AGREE AND TURN ON turns it on"},
        {FLOW_SETTINGS_ACHIEVEMENTS_CARD, PLAYER_UI_ID_ACHIEVEMENTS_NOT_NOW,
         PLAYER_UI_SETTINGS_ACHIEVEMENTS_NOT_NOW, "RetroAchievements' card's NOT NOW changes nothing"},
        {FLOW_SETTINGS_ACHIEVEMENTS_SIGN_IN, PLAYER_UI_ID_ACHIEVEMENTS_USERNAME,
         PLAYER_UI_SETTINGS_EDIT_ACHIEVEMENTS_USERNAME, "the sign-in form's Username opens its editor"},
        {FLOW_SETTINGS_ACHIEVEMENTS_SIGN_IN, PLAYER_UI_ID_ACHIEVEMENTS_PASSWORD,
         PLAYER_UI_SETTINGS_EDIT_ACHIEVEMENTS_PASSWORD, "the sign-in form's Password opens its editor"},
        {FLOW_SETTINGS_ACHIEVEMENTS_SIGN_IN, PLAYER_UI_ID_ACHIEVEMENTS_SIGN_IN,
         PLAYER_UI_SETTINGS_ACHIEVEMENTS_SUBMIT, "the filled sign-in form's SIGN IN signs in"},
        {FLOW_SETTINGS_ACHIEVEMENTS_SIGN_IN, PLAYER_UI_ID_ACHIEVEMENTS_SIGN_IN_CANCEL,
         PLAYER_UI_SETTINGS_ACHIEVEMENTS_SIGN_IN_CANCEL, "the sign-in form's CANCEL leaves it"},
        {FLOW_SETTINGS_ONLINE_PLAY_SERVERS, PLAYER_UI_ID_ONLINE_PLAY_SERVER_BASE + 2u,
         PLAYER_UI_SETTINGS_PICK_ONLINE_PLAY_SERVER, "a picker row picks its server"},
        {FLOW_SETTINGS_ONLINE_PLAY_SERVERS, PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_SERVER,
         PLAYER_UI_SETTINGS_EDIT_ONLINE_PLAY_SERVER, "Other server opens the editor"},
        {FLOW_SETTINGS_ONLINE_PLAY_SERVERS, PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_PORT,
         PLAYER_UI_SETTINGS_EDIT_ONLINE_PLAY_PORT, "the picker's Port offset opens its editor"},
        {FLOW_SETTINGS_ONLINE_PLAY_SERVERS, PLAYER_UI_ID_ONLINE_PLAY_REFRESH,
         PLAYER_UI_SETTINGS_REFRESH_ONLINE_PLAY_SERVERS, "Refresh list downloads it again"},
        {FLOW_SETTINGS_ONLINE_PLAY_SERVERS, PLAYER_UI_ID_SETTINGS_BACK, PLAYER_UI_SETTINGS_BACK,
         "Back leaves the picker"},
        {FLOW_SETTINGS_ONLINE, PLAYER_UI_ID_SETTINGS_COVER_ART, PLAYER_UI_SETTINGS_TOGGLE_COVER_ART,
         "the Download cover art switch toggles it"},
        {FLOW_SETTINGS_ONLINE, PLAYER_UI_ID_SETTINGS_CHEATS, PLAYER_UI_SETTINGS_TOGGLE_CHEATS,
         "the Cheats switch toggles it"},
        {FLOW_SETTINGS_BUILD_CACHE, PLAYER_UI_ID_SETTINGS_REFRESH_COVER_ART,
         PLAYER_UI_SETTINGS_REFRESH_COVER_ART, "Refresh cover art clears the cover cache"},
        {FLOW_SETTINGS_NOTICES, PLAYER_UI_ID_SETTINGS_LICENSE_TEXTS,
         PLAYER_UI_SETTINGS_OPEN_LICENSE_TEXTS, "Open licence texts opens the folder"},
        {FLOW_SETTINGS_NOTICES, PLAYER_UI_ID_SETTINGS_BACK, PLAYER_UI_SETTINGS_BACK,
         "Back leaves the notices"},
        {FLOW_SETTINGS_REMOVE, PLAYER_UI_ID_SETTINGS_CONFIRM_REMOVE,
         PLAYER_UI_SETTINGS_REMOVE_TOOLS, "Remove tools removes them"},
        {FLOW_SETTINGS_REMOVE, PLAYER_UI_ID_SETTINGS_BACK, PLAYER_UI_SETTINGS_KEEP_TOOLS,
         "Keep them leaves the tools alone and returns to build tools and cache"}
    };
    static const FlowCase pages[] = {FLOW_SETTINGS, FLOW_SETTINGS_ONLINE, FLOW_SETTINGS_NOTICES,
                                     FLOW_SETTINGS_REMOVE, FLOW_SETTINGS_BUILD_CACHE,
                                     FLOW_SETTINGS_UPDATES, FLOW_SETTINGS_UPDATE_FAILED,
                                     FLOW_SETTINGS_UPDATE_NO_KEY, FLOW_SETTINGS_UPDATE_REFUSED,
                                     FLOW_SETTINGS_ACCESSIBILITY, FLOW_SETTINGS_ACE,
                                     FLOW_SETTINGS_ACE_OFF, FLOW_SETTINGS_ACE_TITLE,
                                     FLOW_SETTINGS_REPORT, FLOW_SETTINGS_REPORT_NO_PYTHON};
    for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        CHECK(settings_op_is(activate_flow_button(cases[i].id, cases[i].which), cases[i].op),
              cases[i].what);
    }
    CHECK(activate_flow_button(PLAYER_UI_ID_TAB_LIBRARY, FLOW_SETTINGS).kind ==
              PLAYER_UI_ACTION_OPEN_LIBRARY,
          "the LIBRARY tab on Settings opens the library");
    CHECK(activate_flow_button(PLAYER_UI_ID_TAB_SETTINGS, FLOW_SETTINGS).kind ==
              PLAYER_UI_ACTION_OPEN_SETTINGS,
          "the SETTINGS tab on Settings closes it, as Start and Done do");
    CHECK(flow_case_fits(FLOW_SETTINGS_REFRESH, 960, 540, dump, sizeof(dump)) &&
              strstr(dump, "Your display runs at 144 Hz") != NULL &&
              strstr(dump, "set it to a multiple of 60, such as 120 or 240 Hz") != NULL &&
              strstr(dump, "\"DONE\"") != NULL,
          "Settings on a 144 Hz display shows the refresh-rate advisory and still fits");
    CHECK(dump_flow_case(FLOW_SETTINGS, dump, sizeof(dump)) &&
              strstr(dump, "Your display runs at") == NULL,
          "Settings on a 60 Hz display shows no refresh-rate advisory");
    CHECK(flow_case_fits(FLOW_SETTINGS_PRESET, 960, 540, dump, sizeof(dump)),
          "Settings with a graphics preset's note fits 960 x 540");
    /* The preset's row is on Settings > Enhanced, and its note is there with it (review of
       #2644, D4): the main page keeps its own line even when the model carries a note. */
    CHECK(strstr(dump, "is used in Enhanced and Ace") == NULL &&
              strstr(dump, "Changes are saved as you make them") != NULL,
          "the main Settings page shows its own line, not the note of a row it does not have");
    CHECK(strstr(dump, "\"GRAPHICS PRESET: ULTRA\"") == NULL && strstr(dump, "\"ULTRA\"") == NULL,
          "the main Settings page has no Graphics preset row");
    CHECK(dump_flow_case(FLOW_SETTINGS_ACE, dump, sizeof(dump)) &&
              strstr(dump, "Graphics preset") != NULL && strstr(dump, "Medium") != NULL,
          "Settings > Enhanced pins the global Graphics preset above its tabs");
    /* With the Graphics preset row focused (the page opens there) the panel shows the row's
       value and the preset's whole note; with another row focused the note is not drawn. */
    g_enhanced_preset_note =
        "Ultra is used in Enhanced and Ace, with crisp text, FSR 1 and full 32-bit colour "
        "on. Authentic uses your settings.";
    g_enhanced_focus_id = PLAYER_UI_ID_SETTINGS_PRESET;
    {
        static const struct { int w; int h; int text; } views[] = {
            {1280, 720, 100}, {960, 540, 100}, {1280, 720, 125}, {1280, 720, 150},
            {960, 540, 150}};
        int saved_text = g_flow_text_size_pct;
        for (size_t v = 0u; v < sizeof(views) / sizeof(views[0]); ++v) {
            char message[160];
            g_flow_text_size_pct = views[v].text;
            (void)snprintf(message, sizeof(message),
                           "the focused Graphics preset row shows its whole note at %d x %d, "
                           "%d%% text", views[v].w, views[v].h, views[v].text);
            CHECK(enhanced_panel_reads(FLOW_SETTINGS_ACE, views[v].w, views[v].h,
                                       "Graphics preset", "Ultra",
                                       "Applies to every game in Enhanced and Ace, not in "
                                       "Authentic. A game's own part choices come first.",
                                       g_enhanced_preset_note, true),
                  message);
        }
        g_flow_text_size_pct = saved_text;
    }
    {
        /* A GPU may refuse both preset parts. Both complete paragraphs must remain readable
         * in the existing scrolling detail panel, including the smallest/largest-text view. */
        char refused[512];
        int n = snprintf(refused, sizeof(refused), NK_UI_STR(SETTINGS_PRESET_FSR1_ALLOCATION_REFUSED),
                         "Ultra");
        CHECK(n > 0 && (size_t)n < sizeof(refused), "preset refusal prefix fits");
        if (n > 0 && (size_t)n < sizeof(refused)) {
            int tail = snprintf(refused + n, sizeof(refused) - (size_t)n, "\n\n%s",
                                NK_UI_STR(SETTINGS_PRESET_TWIN_FORMAT_REFUSED));
            CHECK(tail > 0 && (size_t)tail < sizeof(refused) - (size_t)n, "both preset refusals fit");
            g_enhanced_preset_note = refused;
            /* enhanced_panel_reads joins rendered lines with spaces. Keep the actual model's
             * paragraph break, but compare every rendered word in that helper's form. */
            char rendered[512];
            memcpy(rendered, refused, (size_t)n);
            int joined = snprintf(rendered + n, sizeof(rendered) - (size_t)n, " %s",
                                  NK_UI_STR(SETTINGS_PRESET_TWIN_FORMAT_REFUSED));
            CHECK(joined > 0 && (size_t)joined < sizeof(rendered) - (size_t)n,
                  "whole rendered refusal text fits");
            const int saved_text = g_flow_text_size_pct;
            g_flow_text_size_pct = 150;
            CHECK(enhanced_panel_reads(FLOW_SETTINGS_ACE, 960, 540,
                                       "Graphics preset", "Ultra",
                                       "Applies to every game in Enhanced and Ace, not in "
                                       "Authentic. A game's own part choices come first.",
                                       rendered, true),
                  "both device refusals can be read whole at 960x540 and 150% text");
            g_flow_text_size_pct = saved_text;
        }
    }
    g_enhanced_preset_note = NULL;
    g_enhanced_focus_id = PLAYER_UI_ID_SETTINGS_ACE_MODE;
    CHECK(enhanced_panel_reads(FLOW_SETTINGS_ACE, 1280, 720, "Play mode", "Enhanced",
                               "The default for every game; each game's page can choose its "
                               "own.", NULL, true) &&
              dump_flow_case_sized(FLOW_SETTINGS_ACE, 1280, 720, dump, sizeof(dump)) &&
              strstr(dump, "is used in Enhanced and Ace") == NULL,
          "with Play mode focused the panel is that row's, without the preset's note");
    g_enhanced_focus_id = 0u;
    g_enhanced_preset_note = NULL;
    CHECK(dump_flow_case(FLOW_SETTINGS, dump, sizeof(dump)) &&
              strstr(dump, "Changes are saved as you make them") != NULL &&
              strstr(dump, "is used in Enhanced and Ace") == NULL,
          "with Custom the notice line is the page's own");
    CHECK(activate_flow_button(PLAYER_UI_ID_TAB_ABOUT, FLOW_SETTINGS).kind ==
              PLAYER_UI_ACTION_OPEN_ABOUT,
          "the ABOUT tab on Settings opens About");
    CHECK(dump_flow_case(FLOW_SETTINGS, dump, sizeof(dump)) &&
              strstr(dump, "\"2X (960X544)\"") != NULL && strstr(dump, "\"80%\"") != NULL &&
              strstr(dump, "saved as you make them") != NULL,
          "Settings shows each value on the button that changes it");
    CHECK(flow_case_fits(FLOW_SETTINGS_ACCESSIBILITY, 960, 540, dump, sizeof(dump)) &&
              strstr(dump, "\"INTERFACE: 125%\"") != NULL &&
              strstr(dump, "\"TEXT SIZE: LARGER\"") != NULL &&
              strstr(dump, "size.\"") != NULL &&
              strstr(dump, "\"CONTRAST: AUTOMATIC\"") != NULL &&
              strstr(dump, "\"MOTION: ON\"") != NULL &&
              strstr(dump, "Windows: 150%.\"") != NULL &&
              strstr(dump, "Windows: off.\"") != NULL &&
              strstr(dump, "Animations in Windows: on.\"") != NULL &&
              strstr(dump, "\xE2\x80\xA6\"") == NULL,
          "Accessibility shows each choice and, uncut, what Automatic follows now");
    CHECK(flow_case_fits(FLOW_SETTINGS_REPORT, 960, 540, dump, sizeof(dump)) &&
              strstr(dump, "about.txt  (1 KB)") != NULL &&
              strstr(dump, "nk_doctor.txt  (2 KB)") != NULL &&
              strstr(dump, "\"CREATE THE REPORT\"") != NULL,
          "Problem report lists every file with its size");
    CHECK(flow_case_fits(FLOW_SETTINGS_REPORT_NO_PYTHON, 960, 540, dump, sizeof(dump)) &&
              strstr(dump, "python tools/nk_cli.py report --title TEST00001") != NULL &&
              strstr(dump, "\"CREATE THE REPORT\"") == NULL,
          "without Python the Problem report page gives the command and offers no Create");
    /* Settings > Enhanced (#2055): the graphics preset and the play mode above six category
       tabs, the active tab's parts one row each with all of a part's values, and one panel
       with the focused row's name, value and whole description. */
    g_enhanced_tab = PLAYER_UI_ENHANCED_GROUP_PICTURE;
    /* In the smallest window the whole page is on screen. Before the tabs the card scrolled
       as a whole there; now the card has nothing to scroll, so the panel and Back are in
       view, and the tab's rows scroll inside their list. */
    CHECK(flow_case_fits(FLOW_SETTINGS_ACE, 960, 540, dump, sizeof(dump)) &&
              !flow_case_has_scroll(FLOW_SETTINGS_ACE, 960, 540) &&
              enhanced_list_scrolls(FLOW_SETTINGS_ACE, 960, 540) &&
              flow_case_shows(FLOW_SETTINGS_ACE, 960, 540, "BACK"),
          "Settings > Enhanced fits the 960 x 540 window: its rows scroll inside their list");
    CHECK(dump_flow_case_sized(FLOW_SETTINGS_ACE, 1600, 1200, dump, sizeof(dump)) &&
              strstr(dump, "Graphics preset") != NULL && strstr(dump, "Medium") != NULL &&
              strstr(dump, "Play mode") != NULL && strstr(dump, "Enhanced") != NULL &&
              strstr(dump, "Texture filtering") != NULL && strstr(dump, "16x") != NULL &&
              strstr(dump, "FOCUSED OPTION") != NULL &&
              strstr(dump, "Ace Mode") == NULL && strstr(dump, "Boost") == NULL &&
              strstr(dump, "\xE2\x80\xA6\"") == NULL,
          "library Enhanced shows the pinned rows, the Picture rows and the panel, uncut");
    CHECK(strstr(dump, "Keeps slanted surfaces sharp.") == NULL &&
              strstr(dump, "The game's speed and frame rate") == NULL,
          "unfocused rows do not repeat their descriptions");
    /* Every tab, on the library's page, with the library Authentic and on a game's page: the
       strip names the six tabs, the tab lists its parts by name, and focusing a part's row
       puts that part's name, value and whole sentence in the panel, word for word, at every
       text size, with the reason under it where the row is dimmed. Nothing on the page ends
       in an ellipsis. (Before the tabs each row carried its own sentence, and this was one
       dump of the whole page.) */
    {
        static const FlowCase pages[] = {FLOW_SETTINGS_ACE, FLOW_SETTINGS_ACE_OFF,
                                         FLOW_SETTINGS_ACE_TITLE};
        static const int text_sizes[] = {100, 125, 150};
        int saved_text = g_flow_text_size_pct;
        for (size_t page = 0u; page < sizeof(pages) / sizeof(pages[0]); ++page) {
            bool title = pages[page] == FLOW_SETTINGS_ACE_TITLE;
            for (int tab = 0; tab < PLAYER_UI_ENHANCED_GROUP_COUNT; ++tab) {
                g_enhanced_tab = tab;
                g_enhanced_focus_id = 0u;
                CHECK(dump_flow_case_sized(pages[page], 1600, 1200, dump, sizeof(dump)) &&
                          strstr(dump, "\"PICTURE\"") != NULL &&
                          strstr(dump, "\"MOTION\"") != NULL &&
                          strstr(dump, "\"SOUND\"") != NULL &&
                          strstr(dump, "\"CONTROLS\"") != NULL &&
                          strstr(dump, "\"ON-SCREEN\"") != NULL &&
                          strstr(dump, "\"ADVANCED\"") != NULL &&
                          strstr(dump, "\xE2\x80\xA6\"") == NULL,
                      "every tab of Settings > Enhanced names the six tabs and cuts nothing");
                for (int row = 0; row < k_enhanced_shown[tab].count; ++row) {
                    int part = k_enhanced_shown[tab].parts[row];
                    char library[48];
                    char message[200];
                    const char *note = pages[page] == FLOW_SETTINGS_ACE_OFF
                        ? "Play mode is Authentic."
                        : title && enhanced_part_is_ace_only(part) ? "Available only in Ace."
                                                                     : NULL;
                    (void)snprintf(library, sizeof(library), "Library (%s)",
                                   k_enhanced_parts[part].value);
                    (void)snprintf(message, sizeof(message),
                                   "page %d lists %s on its %s tab", (int)page,
                                   k_enhanced_parts[part].name, k_enhanced_shown[tab].tab);
                    CHECK(strstr(dump, k_enhanced_parts[part].name) != NULL, message);
                    g_enhanced_focus_id = PLAYER_UI_ID_ENHANCED_PART(part);
                    for (size_t t = 0u; t < sizeof(text_sizes) / sizeof(text_sizes[0]); ++t) {
                        g_flow_text_size_pct = text_sizes[t];
                        (void)snprintf(message, sizeof(message),
                                       "page %d: focusing %s shows its value and whole "
                                       "description at %d%% text", (int)page,
                                       k_enhanced_parts[part].name, text_sizes[t]);
                        CHECK(enhanced_panel_reads(pages[page], 1280, 720,
                                                   k_enhanced_parts[part].name,
                                                   title ? library : k_enhanced_parts[part].value,
                                                   k_enhanced_parts[part].sentence, note, true) &&
                                  enhanced_panel_reads(pages[page], 960, 540,
                                                       k_enhanced_parts[part].name,
                                                       title ? library
                                                             : k_enhanced_parts[part].value,
                                                       k_enhanced_parts[part].sentence, note,
                                                       true),
                              message);
                    }
                    g_flow_text_size_pct = saved_text;
                    g_enhanced_focus_id = 0u;
                }
            }
        }
        g_enhanced_tab = PLAYER_UI_ENHANCED_GROUP_PICTURE;
    }
    /* Each part's row is one table row: it names its part, so a new part needs no new op. The
       first 13 parts' ids are 0x4543 to 0x454F; the 14th (Supersampling) is the second range's
       first, 0x4680, and every earlier part keeps its id. */
    CHECK(PLAYER_UI_ID_ENHANCED_PART(0) == 0x4543u && PLAYER_UI_ID_ENHANCED_PART(12) == 0x454Fu &&
              PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_TWIN) == 0x454Fu &&
              PLAYER_UI_ID_ENHANCED_PART(13) == 0x4680u &&
              PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_SSAA) == 0x4680u &&
              PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_MIPS) == 0x4681u &&
              PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_TEXPACK) == 0x4682u &&
              PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_PAD) == 0x4683u &&
              PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_SHADOW) == 0x4684u &&
              PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_PEAK) == 0x4685u &&
              PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_TEXSCALE) == 0x4686u &&
              PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_SMART2D) == 0x4687u &&
              PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_DEPTH) == 0x4688u &&
              PLAYER_PART_COUNT >= 22,
          "the part rows' ids: 13 in the first range, the rest in the second, in part order");
    /* Every part's row, on the tab that shows it: the select button steps the part, Left and
       Right set the value before and after the one marked, and a click on a value sets that
       value. On a game's page the first value is the library's (choice -1) and an Ace-only
       part is inert until the game's mode is Ace; with the library Authentic every part's row
       is inert, its values too. */
    for (int i = 0; i < PLAYER_PART_COUNT; ++i) {
        NkUiId row = PLAYER_UI_ID_ENHANCED_PART(i);
        int words = k_enhanced_words[i].count;
        int marked = 0;
        PlayerUiAction part;
        char message[220];
        CHECK(enhanced_tab_of(i) >= 0, "every part is on a tab");
        g_enhanced_tab = enhanced_tab_of(i);
        for (int word = 0; word < words; ++word) {
            if (strcmp(k_enhanced_words[i].labels[word], k_enhanced_parts[i].value) == 0) {
                marked = word;
            }
        }
        /* The row itself, on each page: its part's name, and that part's value marked and no
           other. With the library Authentic the row is dimmed and keeps its value; on a
           game's page it marks the library's, an Ace-only part's too while it is dimmed. */
        {
            char library[48];
            (void)snprintf(library, sizeof(library), "Library (%s)", k_enhanced_parts[i].value);
            (void)snprintf(message, sizeof(message),
                           "%s's row names it and marks %s, and that alone, on the library's "
                           "page", k_enhanced_parts[i].name, k_enhanced_parts[i].value);
            CHECK(enhanced_row_shows(FLOW_SETTINGS_ACE, row, i, k_enhanced_parts[i].name,
                                     k_enhanced_parts[i].value), message);
            (void)snprintf(message, sizeof(message),
                           "with the library Authentic %s's row keeps %s marked",
                           k_enhanced_parts[i].name, k_enhanced_parts[i].value);
            CHECK(enhanced_row_shows(FLOW_SETTINGS_ACE_OFF, row, i, k_enhanced_parts[i].name,
                                     k_enhanced_parts[i].value), message);
            (void)snprintf(message, sizeof(message),
                           "on a game's page %s's row marks %s, and that alone",
                           k_enhanced_parts[i].name, library);
            CHECK(enhanced_row_shows(FLOW_SETTINGS_ACE_TITLE, row, i, k_enhanced_parts[i].name,
                                     library), message);
        }
        part = activate_flow_button(row, FLOW_SETTINGS_ACE);
        CHECK(settings_op_is(part, PLAYER_UI_SETTINGS_CYCLE_ENHANCED_PART) &&
                  part.title_index == (size_t)i,
              "each part's row steps that part");
        part = enhanced_send(FLOW_SETTINGS_ACE, row, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
        CHECK(settings_op_is(part, PLAYER_UI_SETTINGS_SET_ENHANCED_PART) &&
                  part.title_index == (size_t)i && part.choice_index == (marked + 1) % words,
              "Right on a part's row sets the value after the marked one");
        part = enhanced_send(FLOW_SETTINGS_ACE, row, NK_UI_EV_NAV, NK_UI_DIR_LEFT);
        CHECK(settings_op_is(part, PLAYER_UI_SETTINGS_SET_ENHANCED_PART) &&
                  part.title_index == (size_t)i &&
                  part.choice_index == (marked + words - 1) % words,
              "Left on a part's row sets the value before the marked one");
        for (int word = 0; word < words; ++word) {
            if (k_enhanced_words[i].labels != k_enhanced_switch_labels) {
                part = enhanced_send(FLOW_SETTINGS_ACE, ENHANCED_TEST_CHOICE_ID(i, word),
                                     NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
                (void)snprintf(message, sizeof(message),
                               "a click on %s's %s sets that value (got op %d, part %d, value %d)",
                               k_enhanced_parts[i].name, k_enhanced_words[i].labels[word],
                               (int)part.primary, (int)part.title_index, part.choice_index);
                CHECK(settings_op_is(part, PLAYER_UI_SETTINGS_SET_ENHANCED_PART) &&
                          part.title_index == (size_t)i && part.choice_index == word,
                      message);
            }
            part = enhanced_send(FLOW_SETTINGS_ACE_TITLE, ENHANCED_TEST_CHOICE_ID(i, word + 1),
                                 NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
            if (enhanced_part_is_ace_only(i) || (i == PLAYER_PART_LOAD && word == ACE_WAITS_CHOICE)) {
                CHECK(part.kind == PLAYER_UI_ACTION_NONE,
                      "outside Ace a click on an Ace-only value changes nothing");
            } else {
                CHECK(settings_op_is(part, PLAYER_UI_SETTINGS_SET_ENHANCED_PART) &&
                          part.title_index == (size_t)i && part.choice_index == word,
                      "on a game's page a click on a value sets that value for the game");
            }
            CHECK(enhanced_send(FLOW_SETTINGS_ACE_OFF, ENHANCED_TEST_CHOICE_ID(i, word),
                                NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE).kind == PLAYER_UI_ACTION_NONE,
                  "with the library Authentic a click on a value changes nothing");
        }
        part = enhanced_send(FLOW_SETTINGS_ACE_TITLE, ENHANCED_TEST_CHOICE_ID(i, 0),
                             NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
        if (enhanced_part_is_ace_only(i)) {
            /* Before the tabs an Ace-only row could be set on a game's page in any mode; the
               tabs dim it until the game's mode is Ace. So outside Ace the row is inert (and
               marks the library's value, checked above), and in Ace, below, this part's row
               and each of its values set what the other parts' do. */
            CHECK(part.kind == PLAYER_UI_ACTION_NONE &&
                      activate_flow_button(row, FLOW_SETTINGS_ACE_TITLE).kind ==
                          PLAYER_UI_ACTION_NONE &&
                      enhanced_send(FLOW_SETTINGS_ACE_TITLE, row, NK_UI_EV_NAV,
                                    NK_UI_DIR_RIGHT).kind == PLAYER_UI_ACTION_NONE,
                  "on a game's page outside Ace an Ace-only part's row changes nothing");
        } else {
            CHECK(settings_op_is(part, PLAYER_UI_SETTINGS_SET_ENHANCED_PART) &&
                      part.title_index == (size_t)i && part.choice_index == -1,
                  "on a game's page the first value is the library's: it clears the game's own");
            part = activate_flow_button(row, FLOW_SETTINGS_ACE_TITLE);
            CHECK(settings_op_is(part, PLAYER_UI_SETTINGS_CYCLE_ENHANCED_PART) &&
                      part.title_index == (size_t)i,
                  "each part's row on a game's page steps that part");
            /* The row follows the library, so the value after the marked one is the part's
               first own value. */
            part = enhanced_send(FLOW_SETTINGS_ACE_TITLE, row, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
            CHECK(settings_op_is(part, PLAYER_UI_SETTINGS_SET_ENHANCED_PART) &&
                      part.title_index == (size_t)i && part.choice_index == 0,
                  "Right on a row that follows the library sets the part's first own value");
        }
        g_enhanced_mode_index = PLAYER_PLAY_ACE;
        part = activate_flow_button(row, FLOW_SETTINGS_ACE_TITLE);
        CHECK(settings_op_is(part, PLAYER_UI_SETTINGS_CYCLE_ENHANCED_PART) &&
                  part.title_index == (size_t)i,
              "in Ace every part's row on a game's page steps that part");
        part = enhanced_send(FLOW_SETTINGS_ACE_TITLE, ENHANCED_TEST_CHOICE_ID(i, 0),
                             NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
        CHECK(settings_op_is(part, PLAYER_UI_SETTINGS_SET_ENHANCED_PART) &&
                  part.title_index == (size_t)i && part.choice_index == -1,
              "in Ace the first value of every part on a game's page is the library's: it "
              "clears the game's own");
        for (int word = 0; word < words; ++word) {
            part = enhanced_send(FLOW_SETTINGS_ACE_TITLE, ENHANCED_TEST_CHOICE_ID(i, word + 1),
                                 NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
            (void)snprintf(message, sizeof(message),
                           "in Ace a click on %s's %s on a game's page sets that value for "
                           "the game (got op %d, part %d, value %d)",
                           k_enhanced_parts[i].name, k_enhanced_words[i].labels[word],
                           (int)part.primary, (int)part.title_index, part.choice_index);
            CHECK(settings_op_is(part, PLAYER_UI_SETTINGS_SET_ENHANCED_PART) &&
                      part.title_index == (size_t)i && part.choice_index == word,
                  message);
        }
        part = enhanced_send(FLOW_SETTINGS_ACE_TITLE, row, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
        CHECK(settings_op_is(part, PLAYER_UI_SETTINGS_SET_ENHANCED_PART) &&
                  part.title_index == (size_t)i && part.choice_index == 0,
              "in Ace, Right on a row that follows the library sets the part's first own value");
        g_enhanced_mode_index = -1;
        CHECK(activate_flow_button(row, FLOW_SETTINGS_ACE_OFF).kind == PLAYER_UI_ACTION_NONE &&
                  enhanced_send(FLOW_SETTINGS_ACE_OFF, row, NK_UI_EV_NAV, NK_UI_DIR_RIGHT).kind ==
                      PLAYER_UI_ACTION_NONE &&
                  enhanced_send(FLOW_SETTINGS_ACE_OFF, row, NK_UI_EV_NAV, NK_UI_DIR_LEFT).kind ==
                      PLAYER_UI_ACTION_NONE,
              "with the library Authentic a part row changes nothing");
    }
    g_enhanced_tab = PLAYER_UI_ENHANCED_GROUP_PICTURE;
    /* The pinned rows: Left and Right step the preset and set the play mode by its place in
       the page's list; Frame pacing, on Motion, switches by any of the three. */
    {
        PlayerUiAction step = enhanced_send(FLOW_SETTINGS_ACE, PLAYER_UI_ID_SETTINGS_PRESET,
                                            NK_UI_EV_NAV, NK_UI_DIR_LEFT);
        CHECK(settings_op_is(step, PLAYER_UI_SETTINGS_CYCLE_PRESET) && step.choice_index < 0,
              "Left on Graphics preset steps to the preset before");
        step = enhanced_send(FLOW_SETTINGS_ACE, PLAYER_UI_ID_SETTINGS_PRESET, NK_UI_EV_NAV,
                             NK_UI_DIR_RIGHT);
        CHECK(settings_op_is(step, PLAYER_UI_SETTINGS_CYCLE_PRESET) && step.choice_index > 0,
              "Right on Graphics preset steps to the next preset");
        step = enhanced_send(FLOW_SETTINGS_ACE, PLAYER_UI_ID_SETTINGS_ACE_MODE, NK_UI_EV_NAV,
                             NK_UI_DIR_LEFT);
        CHECK(settings_op_is(step, PLAYER_UI_SETTINGS_SET_PLAY_MODE) && step.choice_index == 0,
              "Left on the library's Play mode (Enhanced) sets Authentic, the mode before");
        step = enhanced_send(FLOW_SETTINGS_ACE_TITLE, PLAYER_UI_ID_SETTINGS_ACE_MODE,
                             NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
        CHECK(settings_op_is(step, PLAYER_UI_SETTINGS_SET_PLAY_MODE) && step.choice_index == 1,
              "Right on a game's Play mode (Library) sets Authentic, the mode after");
        g_enhanced_tab = PLAYER_UI_ENHANCED_GROUP_MOTION;
        CHECK(settings_op_is(activate_flow_button(PLAYER_UI_ID_SETTINGS_PACING,
                                                  FLOW_SETTINGS_ACE),
                             PLAYER_UI_SETTINGS_TOGGLE_PACING) &&
                  settings_op_is(enhanced_send(FLOW_SETTINGS_ACE, PLAYER_UI_ID_SETTINGS_PACING,
                                               NK_UI_EV_NAV, NK_UI_DIR_RIGHT),
                                 PLAYER_UI_SETTINGS_TOGGLE_PACING) &&
                  settings_op_is(enhanced_send(FLOW_SETTINGS_ACE_OFF,
                                               PLAYER_UI_ID_SETTINGS_PACING, NK_UI_EV_NAV,
                                               NK_UI_DIR_LEFT),
                                 PLAYER_UI_SETTINGS_TOGGLE_PACING),
              "Frame pacing, on the Motion tab, switches in every play mode");
        g_enhanced_focus_id = PLAYER_UI_ID_SETTINGS_PACING;
        CHECK(enhanced_panel_reads(FLOW_SETTINGS_ACE, 1280, 720, "Frame pacing", "PSP timing",
                                   "PSP timing matches original frame rate. No extra cap "
                                   "shows every frame.", NULL, true),
              "focusing Frame pacing shows its value and what it changes");
        g_enhanced_focus_id = 0u;
        g_enhanced_tab = PLAYER_UI_ENHANCED_GROUP_PICTURE;
    }
    g_enhanced_tab_chosen = -1;
    CHECK(activate_flow_button(ENHANCED_TEST_TAB_ID(PLAYER_UI_ENHANCED_GROUP_MOTION),
                               FLOW_SETTINGS_ACE).kind == PLAYER_UI_ACTION_NONE &&
              g_enhanced_tab_chosen == PLAYER_UI_ENHANCED_GROUP_MOTION,
          "a category tab is a focusable control that selects its tab");
    /* Audit 2026-11-17, F-2e253594: a step on Graphics preset and a shoulder in one frame are
       both kept; the tab choice no longer takes the frame's one action. */
    {
        PlayerUiAction both;
        g_enhanced_tab_chosen = -1;
        both = enhanced_send_step_and_tab(FLOW_SETTINGS_ACE, PLAYER_UI_ID_SETTINGS_PRESET,
                                          NK_UI_DIR_RIGHT, NK_UI_DIR_RIGHT);
        CHECK(settings_op_is(both, PLAYER_UI_SETTINGS_CYCLE_PRESET) && both.choice_index > 0,
              "Right on Graphics preset with a shoulder in the same frame still steps it");
        CHECK(g_enhanced_tab_chosen == PLAYER_UI_ENHANCED_GROUP_MOTION,
              "and the shoulder still moves to the next tab");
        g_enhanced_tab_chosen = -1;
    }
    /* The two rows by name, each read from the row that owns the value (review of #2644: a
       "16x" found anywhere on the page proved nothing about Texture filtering). */
    CHECK(enhanced_row_shows(FLOW_SETTINGS_ACE_OFF, PLAYER_UI_ID_SETTINGS_ACE_MODE, -1,
                             "Play mode", "Authentic") &&
              enhanced_row_shows(FLOW_SETTINGS_ACE_OFF,
                                 PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_FILTERING),
                                 PLAYER_PART_FILTERING, "Texture filtering", "16x"),
          "with the library Authentic the parts keep their values");
    CHECK(dump_flow_case_sized(FLOW_SETTINGS_ACE_TITLE, 1600, 1200, dump, sizeof(dump)) &&
              strstr(dump, "For Test Game alone.") != NULL &&
              strstr(dump, "Library (16x)") != NULL &&
              strstr(dump, "Library (Enhanced)") != NULL &&
              strstr(dump, "Texture pack folder") != NULL &&
              strstr(dump, "\xE2\x80\xA6\"") == NULL,
          "a title page makes inherited values visible as Library values");
    g_enhanced_tab = PLAYER_UI_ENHANCED_GROUP_ADVANCED;
    CHECK(dump_flow_case_sized(FLOW_SETTINGS_ACE_TITLE, 1600, 1200, dump, sizeof(dump)) &&
              strstr(dump, "ACE ONLY") != NULL,
          "Ace-only options carry a small condition tag");
    g_enhanced_tab = PLAYER_UI_ENHANCED_GROUP_PICTURE;
    /* #2007: Settings has one row, which opens the page; the default and what Enhanced is live
       on that page. */
    CHECK(dump_flow_case(FLOW_SETTINGS, dump, sizeof(dump)) &&
              strstr(dump, "Ace Mode") == NULL &&
              strstr(dump, "\"ENHANCED: OPTIONS\"") != NULL &&
              activate_flow_button(PLAYER_UI_ID_SETTINGS_ACE, FLOW_SETTINGS).kind ==
                  PLAYER_UI_ACTION_NONE,
          "Settings shows one Play mode row that opens Settings > Enhanced");
    CHECK(dump_flow_case(FLOW_SETTINGS_ACE, dump, sizeof(dump)) &&
              strstr(dump, "Enhanced adds modern touches") != NULL,
          "Settings > Enhanced says what Enhanced is");
    /* A game's own page: whose it is, and each part following the library until it has its
       own value. */
    CHECK(flow_case_fits(FLOW_SETTINGS_ACE_TITLE, 960, 540, dump, sizeof(dump)) &&
              !flow_case_has_scroll(FLOW_SETTINGS_ACE_TITLE, 960, 540) &&
              enhanced_list_scrolls(FLOW_SETTINGS_ACE_TITLE, 960, 540),
          "a game's Enhanced page fits 960 x 540: its rows scroll inside their list");
    g_enhanced_focus_id = PLAYER_UI_ID_SETTINGS_ACE_MODE;
    CHECK(dump_flow_case_sized(FLOW_SETTINGS_ACE_TITLE, 1600, 1000, dump, sizeof(dump)) &&
              strstr(dump, "For Test Game alone.") != NULL &&
              strstr(dump, "Library (Enhanced)") != NULL &&
              strstr(dump, "Library (16x)") != NULL &&
              strstr(dump, "\xE2\x80\xA6\"") == NULL &&
              enhanced_panel_reads(FLOW_SETTINGS_ACE_TITLE, 1280, 720, "Play mode",
                                   "Library (Enhanced)",
                                   "Enhanced adds the parts below. Ace needs a package made "
                                   "for this game.", NULL, true),
          "a game's Enhanced page says whose it is, what each part follows and why it has no Ace");
    g_enhanced_focus_id = 0u;
    /* #2007: "Online mode" has nothing to switch yet, so the options step and the Online and
       developer page offer no switch, News or Reports button. #4259: their one line tells the
       player to turn on online features in Settings, never that none are built. */
    CHECK(dump_flow_case(FLOW_SETTINGS_ONLINE, dump, sizeof(dump)) &&
              strstr(dump, "Turn on online features in Settings.") != NULL &&
              strstr(dump, "aren't built") == NULL &&
              strstr(dump, "ONLINE MODE") == NULL && strstr(dump, "NEWS:") == NULL &&
              strstr(dump, "REPORTS:") == NULL && strstr(dump, "\"DEVELOPER MODE: ") != NULL &&
              strstr(dump, "\"ONLINE PLAY: ") != NULL &&
              activate_flow_button(PLAYER_UI_ID_SETTINGS_ONLINE_MODE, FLOW_SETTINGS_ONLINE).kind ==
                  PLAYER_UI_ACTION_NONE,
          "Online and developer shows one plain line instead of an inert online switch");
    CHECK(flow_case_fits(FLOW_SETTINGS_ONLINE_PLAY, 960, 540, dump, sizeof(dump)) &&
              strstr(dump, "not encrypted") != NULL && strstr(dump, "SOCOM.CC") != NULL &&
              strstr(dump, "a4:c1:b2:c3:d4:e5") != NULL &&
              strstr(dump, "your device's hardware address") != NULL &&
              strstr(dump, "\"PORT OFFSET: 10000\"") != NULL &&
              strstr(dump, "\"NEW CONSOLE ID\"") != NULL &&
              player_ui_server_accepts(':', NULL) && !player_ui_server_accepts(' ', NULL) &&
              player_ui_port_accepts('7', NULL) && !player_ui_port_accepts('-', NULL),
          "the Online play page says it is not encrypted, shows the server, the random console "
          "ID, the port offset's rule and New console ID");
    /* #1139: the consent card names the exact server, every line of the owner's wording, and
       TURN ON, NOT NOW and CHANGE SERVER. */
    CHECK(flow_case_fits(FLOW_SETTINGS_ONLINE_PLAY_CARD, 960, 540, dump, sizeof(dump)) &&
              dump_says(dump, "Nakagawa connects to relay-usa.arenaanywhere.site on ports 27312 "
                                    "and 27313."),
          "the Online play card names the server");
    {
        /* The list scrolls in its own box (#4756), so what lies below the window's foot is
           drawn once the box is scrolled to it: read the box through to its end. */
        static const char *const told[] = {
            "the ID of the game you start, for example ULUS12345", "- Your Nickname: ",
            "The people who run the server can see your IP address.",
            "The connection is not encrypted."};
        CHECK(flow_case_text_whole(FLOW_SETTINGS_ONLINE_PLAY_CARD, 960, 540,
                                   PLAYER_UI_ID_ONLINE_PLAY_CONSENT_TEXT, told,
                                   sizeof(told) / sizeof(told[0])),
              "the Online play card says what is sent and who can see it");
    }
    CHECK(flow_case_fits(FLOW_SETTINGS_ONLINE_PLAY_CARD, 1280, 800, NULL, 0u) &&
              online_play_card_reads(1280, 800, 100, false),
          "the Online play card offers TURN ON, NOT NOW and CHANGE SERVER");
    {
        /* #4085: Local play's card names the address and the subnet that may join, what the
           others receive, and offers TURN ON, NOT NOW, HOST HERE and JOIN ANOTHER DEVICE at the
           smallest window, at both text sizes; with no usable address TURN ON is disabled. */
        const int saved_text = g_flow_text_size_pct;
        g_local_play_card_line =
            "This device hosts the room at 192.168.1.20. Devices on 192.168.1.0/24 can join, "
            "up to 16 players.";
        CHECK(flow_case_fits(FLOW_SETTINGS_ONLINE_PLAY_CARD, 960, 540, dump, sizeof(dump)) &&
                  dump_says(dump, "Devices on 192.168.1.0/24 can join") &&
                  strstr(dump, "\"TURN ON\"") != NULL && strstr(dump, "\"NOT NOW\"") != NULL &&
                  strstr(dump, "\"HOST HERE\"") != NULL &&
                  strstr(dump, "\"JOIN ANOTHER DEVICE\"") != NULL &&
                  strstr(dump, "CHANGE SERVER") == NULL,
              "the Local play card names the host's subnet and offers its four buttons at 960 x 540");
        /* At Larger text it scrolls, as Online play's card does; nothing runs off the window. */
        g_flow_text_size_pct = 150;
        CHECK(flow_case_fits(FLOW_SETTINGS_ONLINE_PLAY_CARD, 960, 540, NULL, 0u),
              "the Local play card fits 960 x 540 at 150% text");
        g_flow_text_size_pct = saved_text;
        CHECK(settings_op_is(activate_flow_button(PLAYER_UI_ID_LOCAL_PLAY_HOST_HERE,
                                                  FLOW_SETTINGS_ONLINE_PLAY_CARD),
                             PLAYER_UI_SETTINGS_LOCAL_PLAY_HOST_HERE) &&
                  settings_op_is(activate_flow_button(PLAYER_UI_ID_LOCAL_PLAY_JOIN,
                                                      FLOW_SETTINGS_ONLINE_PLAY_CARD),
                                 PLAYER_UI_SETTINGS_LOCAL_PLAY_JOIN) &&
                  settings_op_is(activate_flow_button(PLAYER_UI_ID_ONLINE_PLAY_TURN_ON,
                                                      FLOW_SETTINGS_ONLINE_PLAY_CARD),
                                 PLAYER_UI_SETTINGS_ONLINE_PLAY_TURN_ON),
              "the Local play card's HOST HERE, JOIN ANOTHER DEVICE and TURN ON ask for theirs");
        g_local_play_card_line = "";
        CHECK(!settings_op_is(activate_flow_button(PLAYER_UI_ID_ONLINE_PLAY_TURN_ON,
                                                   FLOW_SETTINGS_ONLINE_PLAY_CARD),
                              PLAYER_UI_SETTINGS_ONLINE_PLAY_TURN_ON),
              "with no usable address the Local play card's TURN ON does nothing");
        g_local_play_card_line = NULL;
    }
    test_achievements_card_and_sign_in();
    {
        /* The picker scrolls once it lists more than a few servers: each of these shows
           somewhere as it is scrolled through. */
        static const char *const picker[] = {"Example relay", "relay.example.invalid",
                                             "PPSSPP-derived, not PSP-measured",
                                             "REFRESH LIST"};
        CHECK(flow_case_fits(FLOW_SETTINGS_ONLINE_PLAY_SERVERS, 960, 540, NULL, 0u) &&
                  flow_case_text_whole(FLOW_SETTINGS_ONLINE_PLAY_SERVERS, 960, 540,
                                       ONLINE_PLAY_TEST_LIST, picker, 4u),
              "the picker lists the servers, says the relay-only reading is PPSSPP-derived, "
              "and offers Refresh with Online play on");
    }
    /* Discord status (#2259): off, with what it does, in a build that can show it; no row in
       a build that cannot; and a stored On there keeps its row so it can be turned off. */
    CHECK(flow_case_fits(FLOW_SETTINGS_ONLINE, 960, 540, dump, sizeof(dump)) &&
              strstr(dump, "\"DISCORD STATUS: OFF\"") != NULL &&
              strstr(dump, "through the Discord app on this") != NULL &&
              strstr(dump, "\"DOWNLOAD COVER ART: OFF\"") != NULL &&
              strstr(dump, "thumbnails.libretro.com") != NULL,
          "Online and developer offers Discord status and opt-in cover art, off by default");
    CHECK(dump_flow_case(FLOW_SETTINGS_ONLINE, dump, sizeof(dump)) &&
              strstr(dump, "\"LOCAL PLAY: OFF\"") != NULL &&
              dump_says(dump, "Off: nothing listens or connects."),
          "Online and developer offers Local play (#4085), off by default");
    {
        /* Focus reaches every active row in order, including Cheat database. */
        static const NkUiId expected_order[] = {
            PLAYER_UI_ID_SETTINGS_DEVELOPER,
            PLAYER_UI_ID_SETTINGS_DISCORD,
            PLAYER_UI_ID_SETTINGS_NICKNAME,
            PLAYER_UI_ID_SETTINGS_ONLINE_PLAY,
            PLAYER_UI_ID_SETTINGS_LOCAL_PLAY_TOGGLE,
            PLAYER_UI_ID_SETTINGS_COVER_ART,
            PLAYER_UI_ID_SETTINGS_CHEATS,
            PLAYER_UI_ID_SETTINGS_CHEAT_DB,
            PLAYER_UI_ID_SETTINGS_DEVELOPER_LOG
        };
        NkUi *ui = NULL;
        (void)flow_case_layout(FLOW_SETTINGS_ONLINE, 1280, 800, &ui);
        CHECK(ui != NULL && nk_ui_focused(ui) == expected_order[0],
              "Online and developer starts focus on Developer mode");
        for (size_t step = 1u;
             ui != NULL && step < sizeof(expected_order) / sizeof(expected_order[0]); ++step) {
            push_nav(ui, NK_UI_DIR_DOWN);
            nk_ui_begin(ui, 0.0);
            (void)draw_flow_case(ui, FLOW_SETTINGS_ONLINE);
            (void)nk_ui_end(ui);
            CHECK(nk_ui_focused(ui) == expected_order[step],
                  "Down reaches every enabled Online and developer control in order");
        }
        if (ui != NULL) {
            push_nav(ui, NK_UI_DIR_LEFT);
            nk_ui_begin(ui, 0.0);
            (void)draw_flow_case(ui, FLOW_SETTINGS_ONLINE);
            (void)nk_ui_end(ui);
            CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_SETTINGS_BACK,
                  "Left from Developer log reaches Back on Online and developer");
            nk_ui_destroy(ui);
        }
    }
    {
        /* Optional and standard rows fit together and keep distinct focusable controls. */
        NkUiConfig config;
        NkUiTextBackend text = screen_test_text_backend();
        PlayerUiSettingsModel six;
        const NkUiDrawList *draw = NULL;
        static const NkUiId full_order[] = {
            PLAYER_UI_ID_SETTINGS_ONLINE_MODE,
            PLAYER_UI_ID_SETTINGS_DEVELOPER,
            PLAYER_UI_ID_SETTINGS_DISCORD,
            PLAYER_UI_ID_SETTINGS_NICKNAME,
            PLAYER_UI_ID_SETTINGS_ONLINE_PLAY,
            PLAYER_UI_ID_SETTINGS_LOCAL_PLAY_TOGGLE,
            PLAYER_UI_ID_SETTINGS_COVER_ART,
            PLAYER_UI_ID_SETTINGS_CHEATS,
            PLAYER_UI_ID_SETTINGS_CHEAT_DB,
            PLAYER_UI_ID_SETTINGS_DEVELOPER_LOG
        };
        memset(&config, 0, sizeof(config));
        config.host = NK_UI_HOST_LAUNCHER;
        config.text = &text;
        NkUi *ui = screen_ui_create(&config);
        CHECK(ui != NULL, "create UI for the populated Online and developer layout");
        if (ui != NULL) {
            set_test_viewport(ui, 1280, 800);
            memset(&six, 0, sizeof(six));
            six.page = PLAYER_UI_SETTINGS_PAGE_ONLINE;
            six.online_mode = true;
            six.developer_mode = true;
            six.discord_available = true;
            six.discord_presence = true;
            six.nickname = "Player";
            six.online_play = true;
            six.online_play_row_value = "On (socom.cc)";
            six.download_cover_art = true;
            six.logical_width = 1280.0f;
            six.logical_height = 800.0f;
            for (int frame = 0; frame < 2; ++frame) {
                nk_ui_begin(ui, 0.0);
                (void)player_ui_screen_settings(ui, &six);
                draw = nk_ui_end(ui);
            }
            CHECK(draw != NULL && nk_ui_dump(ui, dump, sizeof(dump)) > 0u &&
                      strstr(dump, "\"ONLINE MODE: ON\"") != NULL &&
                      strstr(dump, "\"ONLINE PLAY: ON (SOCOM.CC)\"") != NULL &&
                      strstr(dump, "\"DOWNLOAD COVER ART: ON\"") != NULL &&
                      strstr(dump, "\"CHEAT DATABASE: OPEN\"") != NULL,
                  "the optional and standard Online and developer rows fit together");
            for (size_t step = 0u; step < sizeof(full_order) / sizeof(full_order[0]); ++step) {
                CHECK(nk_ui_focused(ui) == full_order[step],
                      "the populated Online and developer layout visits every control in order");
                if (step + 1u < sizeof(full_order) / sizeof(full_order[0])) {
                    push_nav(ui, NK_UI_DIR_DOWN);
                    nk_ui_begin(ui, 0.0);
                    (void)player_ui_screen_settings(ui, &six);
                    (void)nk_ui_end(ui);
                }
            }
            push_nav(ui, NK_UI_DIR_LEFT);
            nk_ui_begin(ui, 0.0);
            (void)player_ui_screen_settings(ui, &six);
            (void)nk_ui_end(ui);
            CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_SETTINGS_BACK,
                  "Left from Developer log reaches Back in the populated layout");
            nk_ui_destroy(ui);
        }
    }
    CHECK(dump_flow_case(FLOW_SETTINGS_ONLINE_ON, dump, sizeof(dump)) &&
              strstr(dump, "DISCORD STATUS") == NULL &&
              activate_flow_button(PLAYER_UI_ID_SETTINGS_DISCORD, FLOW_SETTINGS_ONLINE_ON).kind ==
                  PLAYER_UI_ACTION_NONE,
          "a build that can't show Discord status has no row for it");
    CHECK(flow_case_fits(FLOW_SETTINGS_ONLINE_DISCORD_ON, 960, 540, dump, sizeof(dump)) &&
              strstr(dump, "\"DISCORD STATUS: ON\"") != NULL &&
              strstr(dump, "this build can't show it") != NULL &&
              settings_op_is(activate_flow_button(PLAYER_UI_ID_SETTINGS_DISCORD,
                                                  FLOW_SETTINGS_ONLINE_DISCORD_ON),
                             PLAYER_UI_SETTINGS_TOGGLE_DISCORD),
          "a stored On keeps its Discord status row, so it can be turned off");
    /* A stored online_mode of On still shows its switch, so it can be turned off. */
    CHECK(flow_case_fits(FLOW_SETTINGS_ONLINE_ON, 960, 540, dump, sizeof(dump)) &&
              strstr(dump, "Online mode is on in your settings") != NULL &&
              settings_op_is(activate_flow_button(PLAYER_UI_ID_SETTINGS_ONLINE_MODE,
                                                  FLOW_SETTINGS_ONLINE_ON),
                             PLAYER_UI_SETTINGS_TOGGLE_ONLINE),
          "Online and developer offers the switch while the stored online mode is On");
    CHECK(flow_row_sentence_is_beside_button(FLOW_SETTINGS_ONLINE_ON,
                                             PLAYER_UI_ID_SETTINGS_ONLINE_MODE,
                                             "Online mode is on in your settings"),
          "Settings > Online keeps the stored Online mode sentence beside its button at design size");
    CHECK(flow_case_fits(FLOW_WIZ_OPTIONS_ON, 960, 540, dump, sizeof(dump)) &&
              strstr(dump, "Online mode is on in your settings") != NULL &&
              wizard_op_is(activate_flow_button(PLAYER_UI_ID_WIZARD_ONLINE, FLOW_WIZ_OPTIONS_ON),
                           PLAYER_UI_WIZARD_TOGGLE_ONLINE),
          "the options step offers the switch while the stored online mode is On");
    CHECK(flow_row_sentence_is_beside_button(FLOW_WIZ_OPTIONS_ON, PLAYER_UI_ID_WIZARD_ONLINE,
                                             "Online mode is on in your settings"),
          "wizard Options keeps the stored Online mode sentence beside its button at design size");
    CHECK(dump_flow_case(FLOW_WIZ_OPTIONS, dump, sizeof(dump)) &&
              strstr(dump, "Turn on online features in Settings.") != NULL &&
              strstr(dump, "aren't built") == NULL &&
              strstr(dump, "ONLINE MODE") == NULL &&
              activate_flow_button(PLAYER_UI_ID_WIZARD_ONLINE, FLOW_WIZ_OPTIONS).kind ==
                  PLAYER_UI_ACTION_NONE,
          "the options step shows one plain line instead of an inert online switch");
    CHECK(flow_case_fits(FLOW_PAGE_TITLE_ACE, 960, 540, dump, sizeof(dump)) &&
              strstr(dump, "\"PLAY MODE: ACE\"") != NULL &&
              strstr(dump, "\"ENHANCED OPTIONS\"") != NULL &&
              strstr(dump, "the game ran at 30 Hz.") != NULL &&
              strstr(dump, "\"60 FPS GAME LOGIC: OFF\"") != NULL &&
              strstr(dump, "Ace Mode") == NULL,
          "the title page's ENHANCEMENTS card shows the play mode, Enhanced options, the "
          "last session and Ace's 60 FPS switch");
    CHECK(activate_flow_button(PLAYER_UI_ID_TITLE_ACE, FLOW_PAGE_TITLE_ACE).kind ==
              PLAYER_UI_ACTION_CYCLE_PLAY_MODE,
          "the title page's play mode button steps library default, Authentic, Enhanced, Ace");
    CHECK(activate_flow_button(PLAYER_UI_ID_TITLE_PLAY_OPTIONS, FLOW_PAGE_TITLE_ACE).kind ==
              PLAYER_UI_ACTION_OPEN_PLAY_OPTIONS,
          "Enhanced options opens the game's own Enhanced page");
    /* #2151: the render notice names the slower path on the game's page, with Hide, and
       leaves the first focus on PLAY. */
    CHECK(flow_case_fits(FLOW_PAGE_TITLE_RENDER, 1280, 720, dump, sizeof(dump)) &&
              strstr(dump, "Vulkan did not start on this PC, so this game is drawn in "
                           "software") != NULL &&
              strstr(dump, "\"DRAWN IN SOFTWARE\"") != NULL && strstr(dump, "\"HIDE\"") != NULL,
          "the render notice shows its heading, its sentence and Hide on the game's page");
    CHECK(flow_case_fits(FLOW_PAGE_TITLE_RENDER_EFFECTS, 1280, 720, dump, sizeof(dump)) &&
              strstr(dump, "Some of this game's drawing is done in software") != NULL &&
              strstr(dump, "\"PARTLY DRAWN IN SOFTWARE\"") != NULL &&
              strstr(dump, "\"HIDE\"") != NULL,
          "the render notice names every effect the GPU renderer hands to software, with Hide");
    CHECK(flow_case_fits(FLOW_PAGE_TITLE_RENDER_EFFECTS, 960, 540, dump, sizeof(dump)),
          "the longest render notice fits the 960 x 540 minimum window");
    CHECK(activate_flow_button(PLAYER_UI_ID_TITLE_RENDER_NOTICE_HIDE,
                               FLOW_PAGE_TITLE_RENDER_EFFECTS).kind ==
              PLAYER_UI_ACTION_HIDE_RENDER_NOTICE,
          "the effects notice's Hide asks to hide it");
    CHECK(dump_flow_case(FLOW_PAGE_TITLE_ENHANCED, dump, sizeof(dump)) &&
              strstr(dump, "DRAWN IN SOFTWARE") == NULL && strstr(dump, "\"HIDE\"") == NULL,
          "without a fallback the game's page has no render notice");
    CHECK(activate_flow_button(PLAYER_UI_ID_TITLE_RENDER_NOTICE_HIDE, FLOW_PAGE_TITLE_RENDER)
                  .kind == PLAYER_UI_ACTION_HIDE_RENDER_NOTICE,
          "the render notice's Hide asks to hide it");
    {
        NkUi *ui = NULL;
        (void)flow_case_layout(FLOW_PAGE_TITLE_RENDER, 1280, 720, &ui);
        CHECK(ui != NULL && nk_ui_focused(ui) == PLAYER_UI_ID_TITLE_PRIMARY,
              "the render notice is never the first focus: PLAY is");
        if (ui != NULL) nk_ui_destroy(ui);
    }
    /* The font note (owner request 2026-11-19): in Authentic with a stand-in or replacement
       font in use, one sentence with Get fonts from my PSP and Hide. It never takes the first
       focus and never replaces PLAY, so it never stands between the user and the game. */
    CHECK(flow_case_fits(FLOW_PAGE_TITLE_FONT_NOTE, 1280, 720, dump, sizeof(dump)),
          "the font note's page fits a 1280 x 720 window");
    /* The dump holds each wrapped line on its own. */
    CHECK(strstr(dump, "Text uses stand-in fonts.") != NULL &&
              strstr(dump, "your PSP.") != NULL,
          "the font note shows its sentence on the game's page");
    CHECK(strstr(dump, "\"GET FONTS FROM MY PSP\"") != NULL && strstr(dump, "\"HIDE\"") != NULL,
          "the font note offers Get fonts from my PSP and Hide");
    CHECK(strstr(dump, "\"FONTS\"") != NULL, "the font note's eyebrow says Fonts");
    CHECK(flow_case_fits(FLOW_PAGE_TITLE_FONT_NOTE, 960, 540, dump, sizeof(dump)),
          "the font note fits the 960 x 540 minimum window");
    CHECK(activate_flow_button(PLAYER_UI_ID_TITLE_FONT_NOTE_GET, FLOW_PAGE_TITLE_FONT_NOTE)
                  .kind == PLAYER_UI_ACTION_FONT_NOTE_GET_FONTS,
          "the font note's Get fonts from my PSP asks for the PSP fonts step");
    {
        PlayerUiAction hide = activate_flow_button(PLAYER_UI_ID_TITLE_FONT_NOTE_HIDE,
                                                   FLOW_PAGE_TITLE_FONT_NOTE);
        CHECK(hide.kind == PLAYER_UI_ACTION_HIDE_FONT_NOTE && hide.title_index == 6u,
              "the font note's Hide asks to hide it for this game");
    }
    CHECK(activate_flow_button(PLAYER_UI_ID_TITLE_PRIMARY, FLOW_PAGE_TITLE_FONT_NOTE).kind ==
              PLAYER_UI_ACTION_PRIMARY,
          "PLAY still starts the game with the font note shown");
    {
        NkUi *ui = NULL;
        (void)flow_case_layout(FLOW_PAGE_TITLE_FONT_NOTE, 1280, 720, &ui);
        CHECK(ui != NULL && nk_ui_focused(ui) == PLAYER_UI_ID_TITLE_PRIMARY,
              "the font note is never the first focus: PLAY is");
        if (ui != NULL) nk_ui_destroy(ui);
    }
    CHECK(dump_flow_case(FLOW_PAGE_TITLE_AUTHENTIC, dump, sizeof(dump)) &&
              strstr(dump, "stand-in fonts") == NULL &&
              strstr(dump, "GET FONTS FROM MY PSP") == NULL,
          "without the font note text the game's page has no font note");
    CHECK(dump_flow_case(FLOW_SETTINGS_NOTICES, dump, sizeof(dump)) &&
              strstr(dump, "synthetic-compiler 14.2") != NULL &&
              strstr(dump, "build tools are incomplete") != NULL &&
              strstr(dump, "Start a build to review the download.") != NULL &&
              strstr(dump, "GNU GPL version 3.") != NULL &&
              strstr(dump, "also allows later versions;") != NULL,
          "the notices list the downloaded tools and the program's licence: GNU GPL version 3, "
          "with later versions allowed only for its own code");
    g_notices_host = NK_HOST_LINUX;
    CHECK(dump_flow_case(FLOW_SETTINGS_NOTICES, dump, sizeof(dump)) &&
              strstr(dump, "Use your system's Python, GCC and make.") != NULL &&
              strstr(dump, "review the download") == NULL,
          "a Windows data folder on Linux points to system tools");
    g_notices_host = NK_HOST_WINDOWS;
    /* #4477: installed tools found incomplete are offered again as a repair; the card says
       so and does not call the download one-time. */
    CHECK(dump_flow_case(FLOW_CONSENT_REPAIR, dump, sizeof(dump)) &&
              strstr(dump, "The installed build tools are incomplete, so they will be downloaded") &&
              strstr(dump, "Download the build tools again?") &&
              !strstr(dump, "ne-time") && !strstr(dump, "NE-TIME") &&
              dump_flow_case(FLOW_CONSENT, dump, sizeof(dump)) &&
              (strstr(dump, "ne-time") || strstr(dump, "NE-TIME")),
          "the repair card says the installed tools are incomplete and will be downloaded again");
    /* #4642: the notices page offers the bundled project documents (LICENSE, NOTICE.md,
       CREDITS.md) on Android and on desktop even with no downloaded tools, and opens each in
       the in-app text viewer; when tools exist, Open licence texts stays as before. */
    {
        static const struct {
            NkHostKind host;
            bool with_tools;
            const char *name;
        } hosts[] = {
            {NK_HOST_ANDROID, false, "Android with no tools"},
            {NK_HOST_WINDOWS, false, "desktop with no tools"},
            {NK_HOST_WINDOWS, true, "desktop with tools"}
        };
        static const struct {
            PlayerUiLicenseDoc doc;
            NkUiId button_id;
            PlayerUiSettingsOp expected_op;
            const char *button_label;
            const char *title_label;
            const char *sample_line;
        } docs[PLAYER_UI_LICENSE_DOC_COUNT] = {
            {PLAYER_UI_LICENSE_DOC_LICENSE, PLAYER_UI_ID_SETTINGS_DOC_LICENSE,
             PLAYER_UI_SETTINGS_OPEN_DOC_LICENSE, "\"LICENCE\"", "\"Licence\"",
             "GNU GENERAL PUBLIC LICENSE"},
            {PLAYER_UI_LICENSE_DOC_NOTICE, PLAYER_UI_ID_SETTINGS_DOC_NOTICE,
             PLAYER_UI_SETTINGS_OPEN_DOC_NOTICE, "\"NOTICES\"", "\"Notices\"",
             "Nakagawa Recomp third-party notices"},
            {PLAYER_UI_LICENSE_DOC_CREDITS, PLAYER_UI_ID_SETTINGS_DOC_CREDITS,
             PLAYER_UI_SETTINGS_OPEN_DOC_CREDITS, "\"CREDITS\"", "\"Credits\"",
             "Nakagawa Recomp credits"}
        };
        for (size_t h = 0u; h < sizeof(hosts) / sizeof(hosts[0]); ++h) {
            PlayerUiSettingsModel model;
            NkUiConfig config;
            NkUi *ui;
            memset(&model, 0, sizeof(model));
            model.page = PLAYER_UI_SETTINGS_PAGE_NOTICES;
            model.host = hosts[h].host;
            model.logical_width = 1280.0f;
            model.logical_height = 720.0f;
            if (hosts[h].with_tools) {
                model.tools[0] = "synthetic-compiler 14.2 · GPL-3.0-or-later";
                model.tool_count = 1u;
            }
            for (size_t d = 0u; d < (size_t)PLAYER_UI_LICENSE_DOC_COUNT; ++d) {
                model.bundled_license_docs[d] = true;
            }
            memset(&config, 0, sizeof(config));
            config.host = NK_UI_HOST_LAUNCHER;
            ui = screen_ui_create(&config);
            CHECK(ui != NULL, "notices bundled-docs ui created");
            if (ui != NULL) {
                set_test_viewport(ui, 1280, 720);
                nk_ui_begin(ui, 0.0);
                (void)player_ui_screen_settings(ui, &model);
                (void)end_frame(ui);
                (void)dump_frame(ui, dump, sizeof(dump));
                for (size_t d = 0u; d < (size_t)PLAYER_UI_LICENSE_DOC_COUNT; ++d) {
                    CHECK(strstr(dump, docs[d].button_label) != NULL,
                          "notices page lists each bundled project document");
                }
                if (hosts[h].with_tools) {
                    CHECK(strstr(dump, "\"OPEN LICENCE TEXTS\"") != NULL,
                          "notices page keeps Open licence texts when tools exist");
                } else {
                    CHECK(strstr(dump, "\"OPEN LICENCE TEXTS\"") == NULL,
                          "notices page hides Open licence texts when no tools are downloaded");
                }
                nk_ui_destroy(ui);
            }
            for (size_t d = 0u; d < (size_t)PLAYER_UI_LICENSE_DOC_COUNT; ++d) {
                NkUiEvent activate;
                PlayerUiAction act;
                ui = screen_ui_create(&config);
                CHECK(ui != NULL, "notices doc-activate ui created");
                if (ui == NULL) continue;
                set_test_viewport(ui, 1280, 720);
                nk_ui_focus(ui, docs[d].button_id);
                memset(&activate, 0, sizeof(activate));
                activate.type = NK_UI_EV_ACTIVATE;
                activate.down = true;
                nk_ui_push_event(ui, &activate);
                nk_ui_begin(ui, 0.0);
                act = player_ui_screen_settings(ui, &model);
                (void)end_frame(ui);
                CHECK(act.kind == PLAYER_UI_ACTION_SETTINGS &&
                          (PlayerUiSettingsOp)act.primary == docs[d].expected_op,
                      "activating a bundled document button requests opening it");
                nk_ui_destroy(ui);
            }
            if (hosts[h].with_tools) {
                NkUiEvent activate;
                PlayerUiAction act;
                ui = screen_ui_create(&config);
                if (ui != NULL) {
                    set_test_viewport(ui, 1280, 720);
                    nk_ui_focus(ui, PLAYER_UI_ID_SETTINGS_LICENSE_TEXTS);
                    memset(&activate, 0, sizeof(activate));
                    activate.type = NK_UI_EV_ACTIVATE;
                    activate.down = true;
                    nk_ui_push_event(ui, &activate);
                    nk_ui_begin(ui, 0.0);
                    act = player_ui_screen_settings(ui, &model);
                    (void)end_frame(ui);
                    CHECK(act.kind == PLAYER_UI_ACTION_SETTINGS &&
                              (PlayerUiSettingsOp)act.primary ==
                                  PLAYER_UI_SETTINGS_OPEN_LICENSE_TEXTS,
                          "Open licence texts still opens the tools notices folder when tools exist");
                    nk_ui_destroy(ui);
                }
            }
            (void)hosts[h].name;
        }
        /* In-app viewer renders each bundled document's title and lines, and Back leaves it. */
        for (size_t d = 0u; d < (size_t)PLAYER_UI_LICENSE_DOC_COUNT; ++d) {
            const char *lines[2];
            PlayerUiSettingsModel model;
            NkUiConfig config;
            NkUiEvent activate;
            NkUi *ui;
            PlayerUiAction act;
            lines[0] = docs[d].sample_line;
            lines[1] = "Second line of bundled document.";
            memset(&model, 0, sizeof(model));
            model.page = PLAYER_UI_SETTINGS_PAGE_LICENSE_DOC;
            model.host = NK_HOST_ANDROID;
            model.license_doc_kind = docs[d].doc;
            model.license_doc_lines = lines;
            model.license_doc_line_count = 2u;
            model.logical_width = 1280.0f;
            model.logical_height = 720.0f;
            memset(&config, 0, sizeof(config));
            config.host = NK_UI_HOST_LAUNCHER;
            ui = screen_ui_create(&config);
            CHECK(ui != NULL, "license doc viewer ui created");
            if (ui == NULL) continue;
            set_test_viewport(ui, 1280, 720);
            nk_ui_focus(ui, PLAYER_UI_ID_SETTINGS_BACK);
            memset(&activate, 0, sizeof(activate));
            activate.type = NK_UI_EV_ACTIVATE;
            activate.down = true;
            nk_ui_push_event(ui, &activate);
            nk_ui_begin(ui, 0.0);
            act = player_ui_screen_settings(ui, &model);
            (void)end_frame(ui);
            (void)dump_frame(ui, dump, sizeof(dump));
            CHECK(strstr(dump, docs[d].title_label) != NULL &&
                      strstr(dump, docs[d].sample_line) != NULL,
                  "in-app document viewer displays the document title and text");
            CHECK(act.kind == PLAYER_UI_ACTION_SETTINGS &&
                      (PlayerUiSettingsOp)act.primary == PLAYER_UI_SETTINGS_BACK,
                  "Back leaves the in-app document viewer");
            nk_ui_destroy(ui);
        }
        /* #4642: long licence lines wrap by measured width at Large (125%) and Larger (150%)
           text sizes on 1280x720 without ellipsis truncation, and continuation rows are
           reachable in the virtualized scroll range. */
        {
            static const int text_sizes[] = {125, 150};
            const char *long_lines[36];
            char filler[32][48];
            long_lines[0] =
                "Copyright (C) 2007 Free Software Foundation, Inc. <https://fsf.org/> Everyone "
                "is permitted to copy and distribute verbatim copies of this license document.";
            long_lines[1] =
                "https://www.gnu.org/licenses/gpl-3.0-very-long-unbroken-reference-segment/"
                "with/suffix/UNBROKEN_TAIL_TOKEN";
            for (size_t i = 0u; i < 32u; ++i) {
                int n = snprintf(filler[i], sizeof(filler[i]), "Filler licence line %02zu",
                                 i + 1u);
                CHECK(n > 0 && (size_t)n < sizeof(filler[i]), "filler licence line formatted");
                long_lines[2u + i] = filler[i];
            }
            long_lines[34] =
                "Final long line of the licence document that wraps across multiple visual rows "
                "and ends with FINAL_LINE_REACHABLE_SUFFIX";
            long_lines[35] = "END_OF_DOCUMENT_MARKER";
            for (size_t s = 0u; s < sizeof(text_sizes) / sizeof(text_sizes[0]); ++s) {
                NkUiConfig config;
                NkUiViewport viewport = {1280, 720, 1.0f, 100, text_sizes[s], 0.0f, 0.0f};
                PlayerUiSettingsModel model;
                NkUi *ui;
                bool saw_fsf = false;
                bool saw_tail = false;
                bool saw_unbroken = false;
                bool saw_final_tail = false;
                bool saw_end_marker = false;
                bool saw_ellipsis = false;
                memset(&config, 0, sizeof(config));
                config.host = NK_UI_HOST_LAUNCHER;
                ui = screen_ui_create(&config);
                CHECK(ui != NULL, "license doc wrap regression ui created");
                if (ui == NULL) continue;
                nk_ui_set_viewport(ui, &viewport);
                memset(&model, 0, sizeof(model));
                model.page = PLAYER_UI_SETTINGS_PAGE_LICENSE_DOC;
                model.host = NK_HOST_ANDROID;
                model.license_doc_kind = PLAYER_UI_LICENSE_DOC_LICENSE;
                model.license_doc_lines = long_lines;
                model.license_doc_line_count = sizeof(long_lines) / sizeof(long_lines[0]);
                model.logical_width = 1280.0f;
                model.logical_height = 720.0f;
                for (int page = 0; page < 20; ++page) {
                    NkUiScrollState scroll;
                    if (page > 0) {
                        NkUiEvent ev;
                        memset(&ev, 0, sizeof(ev));
                        ev.type = NK_UI_EV_PAGE;
                        ev.dir = NK_UI_DIR_RIGHT;
                        ev.down = true;
                        nk_ui_push_event(ui, &ev);
                    }
                    nk_ui_begin(ui, 0.0);
                    (void)player_ui_screen_settings(ui, &model);
                    (void)end_frame(ui);
                    (void)dump_frame(ui, dump, sizeof(dump));
                    if (strstr(dump, "<https://fsf.org/>") != NULL) saw_fsf = true;
                    if (strstr(dump, "license document.") != NULL) saw_tail = true;
                    if (strstr(dump, "UNBROKEN_TAIL_TOKEN") != NULL) saw_unbroken = true;
                    if (strstr(dump, "FINAL_LINE_REACHABLE_SUFFIX") != NULL) {
                        saw_final_tail = true;
                    }
                    if (strstr(dump, "END_OF_DOCUMENT_MARKER") != NULL) saw_end_marker = true;
                    if (strstr(dump, "\xE2\x80\xA6") != NULL) saw_ellipsis = true;
                    if (page > 0 &&
                        nk_ui_scroll_state(ui, NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x002001u),
                                           &scroll) &&
                        scroll.offset >= scroll.max_offset - 0.5f) {
                        break;
                    }
                }
                CHECK(!saw_ellipsis && saw_fsf && saw_tail && saw_unbroken && saw_final_tail &&
                          saw_end_marker,
                      "in-app document viewer wraps long lines at Large/Larger text sizes and "
                      "reaches every suffix by scrolling");
                nk_ui_destroy(ui);
            }
        }
        /* #4642: wrapped licence rows are cached for the active document, width and font
           metrics so stationary frames and paging never re-wrap the document from line 0,
           while text size or width changes rebuild the cache and closing frees it. */
        {
            const NkUiId doc_box_id = NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x002001u);
            ScreenCountingTextBackend counter;
            NkUiTextBackend backend;
            NkUiConfig config;
            NkUiViewport viewport = {1280, 720, 1.0f, 100, 100, 0.0f, 0.0f};
            PlayerUiSettingsModel model;
            NkUi *ui;
            const char *doc_lines[400];
            char doc_buf[400][160];
            size_t frame1_calls = 0u;
            size_t frame2_calls = 0u;
            size_t max_page_calls = 0u;
            size_t bottom_stationary_calls = 0u;
            bool reached_bottom = false;
            size_t scale_rebuild_calls = 0u;
            size_t scale_cached_calls = 0u;
            size_t width_rebuild_calls = 0u;
            size_t width_cached_calls = 0u;
            NkUiScrollState scroll_wide;
            NkUiScrollState scroll_narrow;
            for (size_t i = 0u; i < 399u; ++i) {
                int n = snprintf(doc_buf[i], sizeof(doc_buf[i]),
                                 "Licence line %03zu: Copyright (C) 2026 Nakagawa Recomp "
                                 "contributors, redistributed under the GNU General Public "
                                 "License version 3 or later.",
                                 i + 1u);
                CHECK(n > 0 && (size_t)n < sizeof(doc_buf[i]), "cached doc line formatted");
                doc_lines[i] = doc_buf[i];
            }
            {
                int n = snprintf(doc_buf[399], sizeof(doc_buf[399]),
                                 "Final wrapped line of the document ending with "
                                 "CACHED_TAIL_REACHABLE_MARKER");
                CHECK(n > 0 && (size_t)n < sizeof(doc_buf[399]), "cached doc tail formatted");
                doc_lines[399] = doc_buf[399];
            }
            memset(&counter, 0, sizeof(counter));
            counter.inner = nk_ui_text_fixed();
            backend = counter.inner;
            backend.user = &counter;
            backend.measure = screen_counting_measure;
            memset(&config, 0, sizeof(config));
            config.host = NK_UI_HOST_LAUNCHER;
            config.text = &backend;
            ui = screen_ui_create(&config);
            CHECK(ui != NULL, "license doc cache regression ui created");
            if (ui != NULL) {
                nk_ui_set_viewport(ui, &viewport);
                memset(&model, 0, sizeof(model));
                model.page = PLAYER_UI_SETTINGS_PAGE_LICENSE_DOC;
                model.host = NK_HOST_ANDROID;
                model.license_doc_kind = PLAYER_UI_LICENSE_DOC_CREDITS;
                model.license_doc_lines = doc_lines;
                model.license_doc_line_count = 400u;
                model.logical_width = 1280.0f;
                model.logical_height = 720.0f;

                counter.measure_calls = 0u;
                nk_ui_begin(ui, 0.0);
                (void)player_ui_screen_settings(ui, &model);
                frame1_calls = counter.measure_calls;
                (void)end_frame(ui);

                counter.measure_calls = 0u;
                nk_ui_begin(ui, 0.0);
                (void)player_ui_screen_settings(ui, &model);
                frame2_calls = counter.measure_calls;
                (void)end_frame(ui);

                for (int page = 0; page < 100; ++page) {
                    NkUiEvent ev;
                    NkUiScrollState scroll;
                    memset(&ev, 0, sizeof(ev));
                    ev.type = NK_UI_EV_PAGE;
                    ev.dir = NK_UI_DIR_RIGHT;
                    ev.down = true;
                    nk_ui_push_event(ui, &ev);
                    counter.measure_calls = 0u;
                    nk_ui_begin(ui, 0.0);
                    (void)player_ui_screen_settings(ui, &model);
                    if (counter.measure_calls > max_page_calls) {
                        max_page_calls = counter.measure_calls;
                    }
                    (void)end_frame(ui);
                    if (nk_ui_scroll_state(ui, doc_box_id, &scroll) &&
                        scroll.max_offset > 0.0f &&
                        scroll.offset >= scroll.max_offset - 0.5f) {
                        reached_bottom = true;
                        break;
                    }
                }

                counter.measure_calls = 0u;
                nk_ui_begin(ui, 0.0);
                (void)player_ui_screen_settings(ui, &model);
                bottom_stationary_calls = counter.measure_calls;
                (void)end_frame(ui);

                viewport.text_size_pct = 150;
                nk_ui_set_viewport(ui, &viewport);
                counter.measure_calls = 0u;
                nk_ui_begin(ui, 0.0);
                (void)player_ui_screen_settings(ui, &model);
                scale_rebuild_calls = counter.measure_calls;
                (void)end_frame(ui);

                counter.measure_calls = 0u;
                nk_ui_begin(ui, 0.0);
                (void)player_ui_screen_settings(ui, &model);
                scale_cached_calls = counter.measure_calls;
                (void)end_frame(ui);

                memset(&scroll_wide, 0, sizeof(scroll_wide));
                (void)nk_ui_scroll_state(ui, doc_box_id, &scroll_wide);

                viewport.pixel_w = 640;
                model.logical_width = 640.0f;
                nk_ui_set_viewport(ui, &viewport);
                counter.measure_calls = 0u;
                nk_ui_begin(ui, 0.0);
                (void)player_ui_screen_settings(ui, &model);
                width_rebuild_calls = counter.measure_calls;
                (void)end_frame(ui);

                counter.measure_calls = 0u;
                nk_ui_begin(ui, 0.0);
                (void)player_ui_screen_settings(ui, &model);
                width_cached_calls = counter.measure_calls;
                (void)end_frame(ui);

                memset(&scroll_narrow, 0, sizeof(scroll_narrow));
                (void)nk_ui_scroll_state(ui, doc_box_id, &scroll_narrow);

                CHECK(frame1_calls >= 400u && frame2_calls == 0u &&
                          reached_bottom && max_page_calls < frame1_calls / 4u &&
                          bottom_stationary_calls == 0u,
                      "in-app document viewer caches wrapped rows across stationary and paged "
                      "frames without re-measuring the document");
                CHECK(scale_rebuild_calls >= 400u && scale_cached_calls == 0u &&
                          width_rebuild_calls >= 400u && width_cached_calls == 0u &&
                          scroll_narrow.max_offset > scroll_wide.max_offset,
                      "in-app document viewer rebuilds wrapped row cache when text size or "
                      "available width changes");

                model.page = PLAYER_UI_SETTINGS_PAGE_NOTICES;
                nk_ui_begin(ui, 0.0);
                (void)player_ui_screen_settings(ui, &model);
                (void)end_frame(ui);
                CHECK(nk_ui_screen_cache(ui) == NULL,
                      "leaving the in-app document viewer frees its wrapped row cache");
                nk_ui_destroy(ui);
            }
        }
    }
    /* The About page's licence card: the program is GNU GPL version 3. The maintainer decided on
       2026-12-16 (#4754) that the detail (two included parts are version 3 only, Nakagawa's own
       code also allows later versions) lives in the linked notices and NOTICE.md, not on the
       card. The page fits the 1280 x 720 design size without scrolling. */
    {
        NkUi *ui = NULL;
        NkUiScrollState body;
        CHECK(flow_case_fits(FLOW_PAGE_ABOUT, 1280, 720, dump, sizeof(dump)) &&
                  strstr(dump, "\"GNU GPL version 3\"") != NULL &&
                  strstr(dump, "Free and open source.") != NULL &&
                  strstr(dump, "licences.") != NULL &&
                  strstr(dump, "GPL-3.0-or-later") == NULL,
              "the About licence card says GNU GPL version 3, free and open source, and that "
              "third-party parts keep their own licences");
        (void)flow_case_layout(FLOW_PAGE_ABOUT, 1280, 720, &ui);
        CHECK(ui != NULL && nk_ui_scroll_state(ui, NK_UI_ID(NK_UI_ID_SCREEN_ABOUT, 0x000020u),
                                               &body) &&
                  body.max_offset <= 0.0f,
              "the About page fits a 1280 x 720 window at 100% text without scrolling");
        if (ui != NULL) nk_ui_destroy(ui);
    }
    /* #4754: the licence and credits cards are as tall as their own words. Neither leaves
       more than its bottom padding (18 px, with a pixel of rounding) under its last line, so the
       credits card is never half empty beside the licence card, at the window sizes the
       launcher is laid out at and at every text size. */
    {
        static const struct { int w; int h; } sizes[] = {
            {1280, 720}, {960, 540}, {1366, 705}, {853, 480}
        };
        static const struct { NkUiId card; NkUiId last; const char *name; } cards[] = {
            {NK_UI_ID(NK_UI_ID_SCREEN_ABOUT, 0x000029u), PLAYER_UI_ID_ABOUT_NOTICES, "licence"},
            {NK_UI_ID(NK_UI_ID_SCREEN_ABOUT, 0x00002Au), 0x500003F0u, "credits"}
        };
        int saved = g_flow_text_size_pct;
        for (int pct = 90; pct <= 150; pct += (pct == 90 ? 10 : 25)) {
            g_flow_text_size_pct = pct;
            for (size_t z = 0u; z < sizeof(sizes) / sizeof(sizes[0]); ++z) {
                NkUiViewport viewport = launcher_viewport(sizes[z].w, sizes[z].h, 1.0f);
                float density = nk_ui_scale_for_viewport(&viewport).density;
                NkUi *ui = NULL;
                const NkUiDrawList *draw = flow_case_layout(FLOW_PAGE_ABOUT, sizes[z].w,
                                                            sizes[z].h, &ui);
                for (size_t c = 0u; c < sizeof(cards) / sizeof(cards[0]); ++c) {
                    int card_bottom = -1;
                    int last_bottom = -1;
                    for (uint32_t k = 0u; draw != NULL && k < draw->ncmd; ++k) {
                        const NkUiDrawCmd *cmd = &draw->cmd[k];
                        if (cmd->element_id == cards[c].card && cmd->bounds[3] > card_bottom) {
                            card_bottom = cmd->bounds[3];
                        }
                        if (cmd->element_id == cards[c].last && cmd->bounds[3] > last_bottom) {
                            last_bottom = cmd->bounds[3];
                        }
                    }
                    CHECK(card_bottom > 0 && last_bottom > 0 &&
                              (float)(card_bottom - last_bottom) <= 19.0f * density,
                          "each About card ends where its own words end");
                    if (card_bottom <= 0 || last_bottom <= 0 ||
                        (float)(card_bottom - last_bottom) > 19.0f * density) {
                        fprintf(stderr, "About %s card %dx%d at %d%%: card bottom %d, last line %d\n",
                                cards[c].name, sizes[z].w, sizes[z].h, pct, card_bottom,
                                last_bottom);
                    }
                }
                if (ui != NULL) nk_ui_destroy(ui);
            }
        }
        g_flow_text_size_pct = saved;
    }
    for (size_t i = 0u; i < sizeof(pages) / sizeof(pages[0]); ++i) {
        CHECK(flow_case_fits(pages[i], 960, 540, dump, sizeof(dump)),
              "each Settings page fits the 960 x 540 minimum window");
    }
    CHECK(flow_case_fits(FLOW_SETTINGS, 960, 540, dump, sizeof(dump)) &&
              strstr(dump, "\"DONE\"") != NULL &&
              strstr(dump, "\"BUILD TOOLS AND CACHE\"") != NULL,
          "Done and every Settings button are on screen at 960 x 540");
    CHECK(flow_case_fits(FLOW_SETTINGS_BUILD_CACHE, 960, 540, dump, sizeof(dump)) &&
              strstr(dump, "\"SHARE LIBRARIES: ON\"") != NULL &&
              strstr(dump, "\"REMOVE BUILD TOOLS\"") != NULL &&
              strstr(dump, "Cover art cache: 1.4 MB") != NULL &&
              strstr(dump, "\"REFRESH COVER ART\"") != NULL &&
              strstr(dump, "Shared library cache cleared.") != NULL,
          "build tools and cache shows the switch, tool removal, cover cache size, refresh, and clear notice");
    /* #4456 review: Remove build tools returns here, and its longest notice (a paused queue
       with a game waiting) reads whole, both its facts, in the smallest window, at the text
       sizes test_game_page_text_is_never_cut reads this page at (at 100% its rows' sentences
       are shortened by design). The text is player_app_remove_prerequisites'. Failing before:
       at 150% the notice's two lines ended at "may". */
    {
        static const int text_sizes[] = {125, 150};
        static const int heights[] = {540, 544};
        static const char *const ends[] = {"removed.", "them."};
        int saved_text = g_flow_text_size_pct;
        g_build_cache_notice =
            "Build tools removed. The queue's next build looks for tools again and may ask to "
            "download them.";
        for (size_t t = 0u; t < sizeof(text_sizes) / sizeof(text_sizes[0]); ++t) {
            g_flow_text_size_pct = text_sizes[t];
            for (size_t h = 0u; h < sizeof(heights) / sizeof(heights[0]); ++h) {
                char message[160];
                (void)snprintf(message, sizeof(message),
                               "the tool removal's queue notice reads whole at 960 x %d, %d%% text",
                               heights[h], text_sizes[t]);
                CHECK(flow_case_text_whole(FLOW_SETTINGS_BUILD_CACHE, 960, heights[h],
                                           FLOW_ID_CARD, ends, sizeof(ends) / sizeof(ends[0])),
                      message);
            }
        }
        g_build_cache_notice = NULL;
        g_flow_text_size_pct = saved_text;
    }
    CHECK(flow_case_fits(FLOW_SETTINGS_BUILD_CACHE, 960, 540, dump, sizeof(dump)) &&
              strstr(dump, "\"BUILD SPEED: BACKGROUND\"") != NULL,
          "build tools and cache shows the build speed at 960 x 540");
    {
        int saved = g_flow_text_size_pct;
        g_flow_text_size_pct = 150;
        static const char *const sizes[] = {
            "Shared library cache: 42.5 MB", "Downloaded tools: 12.3 GB", "Cover art cache: 1.4 MB"
        };
        CHECK(flow_case_fits(FLOW_SETTINGS_BUILD_CACHE, 960, 540, NULL, 0u) &&
                  flow_case_text_whole(FLOW_SETTINGS_BUILD_CACHE, 960, 540, FLOW_ID_CARD,
                                       sizes, sizeof(sizes) / sizeof(sizes[0])),
              "all three storage sizes fit at 960 x 540 with 150% text");
        g_flow_text_size_pct = saved;
    }
    {
        /* #4313: the word shown while the sizes are measured, at the smallest window. */
        int saved = g_flow_text_size_pct;
        char lines[3][96];
        const char *const formats[3] = {NK_UI_STR(SETTINGS_SHARED_CACHE_SIZE_FORMAT),
                                        NK_UI_STR(SETTINGS_TOOLS_SIZE_FORMAT),
                                        NK_UI_STR(SETTINGS_COVER_ART_CACHE_SIZE_FORMAT)};
        const char *const measuring[3] = {lines[0], lines[1], lines[2]};
        for (size_t i = 0u; i < 3u; ++i)
            (void)snprintf(lines[i], sizeof(lines[i]), formats[i], NK_UI_STR(SETTINGS_MEASURING));
        g_flow_text_size_pct = 150;
        g_storage_measuring = true;
        CHECK(flow_case_fits(FLOW_SETTINGS_BUILD_CACHE, 640, 480, NULL, 0u) &&
                  flow_case_lines_drawn_whole(FLOW_SETTINGS_BUILD_CACHE, 640, 480, FLOW_ID_CARD,
                                              measuring, 3u),
              "all three sizes read Measuring whole at 640 x 480 with 150% text");
        g_storage_measuring = false;
        g_flow_text_size_pct = saved;
    }
    CHECK(flow_row_sentence_is_beside_button(FLOW_SETTINGS_BUILD_CACHE,
                                             PLAYER_UI_ID_SETTINGS_BUILD_SPEED,
                                             "Up to two parts at a time"),
          "Settings > Build cache keeps the Build speed sentence beside its button");
    CHECK(flow_row_sentence_is_beside_button(FLOW_SETTINGS_BUILD_CACHE,
                                             PLAYER_UI_ID_SETTINGS_SHARE_LIBRARIES,
                                             "Builds keep each compiled library"),
          "Settings > Build cache keeps the Share libraries sentence beside its button at design size");
    CHECK(flow_case_fits(FLOW_SETTINGS, 960, 540, dump, sizeof(dump)) &&
              strstr(dump, "\"CHECK FOR UPDATES\"") != NULL,
          "Settings has CHECK FOR UPDATES at 960 x 540");
    CHECK(flow_case_fits(FLOW_SETTINGS_UPDATES, 960, 540, dump, sizeof(dump)) &&
              strstr(dump, "Version 0.1.0 is out.") != NULL &&
              strstr(dump, "0.1.0 (pre-release, 2026-11-04)") != NULL &&
              strstr(dump, "releases/tag/v0.1.0") != NULL &&
              strstr(dump, "Second preview.") != NULL &&
              strstr(dump, "271.6 MB") != NULL &&
              strstr(dump, "\"CHECK AT START: OFF\"") != NULL &&
              strstr(dump, "\"DOWNLOAD\"") != NULL,
          "Updates shows this and the newest version, the notes, the link and the size");
    CHECK(flow_case_fits(FLOW_SETTINGS_UPDATE_FAILED, 960, 540, dump, sizeof(dump)) &&
              strstr(dump, "Couldn't reach GitHub") != NULL &&
              strstr(dump, "\"CHECK AGAIN\"") != NULL && strstr(dump, "\"DOWNLOAD\"") == NULL,
          "offline, Updates says it couldn't reach GitHub and offers only Check again");
    CHECK(flow_case_fits(FLOW_SETTINGS_UPDATE_FAILED, 960, 540, dump, sizeof(dump)) &&
              strstr(dump, "\"OPEN RELEASE PAGE\"") == NULL,
          "a failed check has no release page to offer");
    CHECK(flow_case_fits(FLOW_SETTINGS_UPDATE_NO_KEY, 960, 540, dump, sizeof(dump)) &&
              strstr(dump, "can't check update signatures") != NULL &&
              strstr(dump, "\"OPEN RELEASE PAGE\"") != NULL && strstr(dump, "\"DOWNLOAD\"") == NULL,
          "a build without a signing key says so and offers only the release page");
    CHECK(flow_case_fits(FLOW_SETTINGS_UPDATE_REFUSED, 960, 540, dump, sizeof(dump)) &&
              strstr(dump, "Signature didn't match") != NULL &&
              strstr(dump, "\"OPEN RELEASE PAGE\"") != NULL &&
              strstr(dump, "\"CHECK AGAIN\"") != NULL && strstr(dump, "\"INSTALL\"") == NULL,
          "a download refused at its signature offers the release page and Check again");
}

/* Walkthrough blocker: Settings > PSP fonts imports and removes the user's
   PSP fonts and shows every slot's status, with the plain hint. */
static void test_psp_fonts_page(void) {
    static char dump[CASE_DUMP_CAP];
    CHECK(activate_flow_button(PLAYER_UI_ID_SETTINGS_FONTS, FLOW_SETTINGS).kind ==
              PLAYER_UI_ACTION_SETTINGS &&
              (PlayerUiSettingsOp)activate_flow_button(PLAYER_UI_ID_SETTINGS_FONTS,
                                                       FLOW_SETTINGS).primary ==
              PLAYER_UI_SETTINGS_OPEN_FONTS,
          "Settings opens PSP fonts");
    CHECK((PlayerUiSettingsOp)activate_flow_button(PLAYER_UI_ID_SETTINGS_PSP_FONTS,
                                                   FLOW_SETTINGS_FONTS).primary ==
              PLAYER_UI_SETTINGS_PSP_FONTS,
          "Get fonts from my PSP imports a connected PSP's fonts");
    CHECK((PlayerUiSettingsOp)activate_flow_button(PLAYER_UI_ID_SETTINGS_IMPORT_FONTS,
                                                   FLOW_SETTINGS_FONTS).primary ==
              PLAYER_UI_SETTINGS_IMPORT_FONTS,
          "Import fonts folder asks for the folder picker");
    CHECK((PlayerUiSettingsOp)activate_flow_button(PLAYER_UI_ID_SETTINGS_REMOVE_FONTS,
                                                   FLOW_SETTINGS_FONTS).primary ==
              PLAYER_UI_SETTINGS_REMOVE_FONTS,
          "Remove imported fonts removes them");
    CHECK(dump_flow_case(FLOW_SETTINGS_FONTS, dump, sizeof(dump)) &&
              strstr(dump, "Optional.") != NULL && strstr(dump, "flash0:/font") != NULL &&
              /* The dump holds one run per wrapped line, so each phrase is short
                 enough to stay on one line. */
              strstr(dump, "Copying the") != NULL &&
              strstr(dump, "fonts from your PSP") != NULL &&
              /* #2005: what a player without the PSP's fonts sees, before they decide.
                 The Latin stand-ins have the PSP's Cyrillic letters; only rare Japanese
                 and Korean characters are missing. */
              strstr(dump, "Cyrillic") == NULL && strstr(dump, "rarely used characters") != NULL &&
              strstr(dump, "Japanese and Korean fonts") != NULL &&
              strstr(dump, "narrower") != NULL &&
              strstr(dump, "Japanese: synthetic fallback") != NULL &&
              strstr(dump, "Korean: synthetic fallback") != NULL &&
              strstr(dump, "Latin 16: synthetic fallback") != NULL &&
              strstr(dump, "Imported 3 fonts") != NULL,
          "the page says the fonts are optional, how to copy them, and every slot's status");

    /* #4315: with no imports, the first and last slots carry nk_font's full instruction.
       Read the scrolling card to the end and reject an ellipsis on either row. */
    {
        static const struct { int w; int h; } sizes[] = {{1280, 720}, {960, 540}, {640, 480}};
        static const char *const words[] = {"Japanese:", "Import", "font.", "Korean:", "Import", "font."};
        const NkUiId set = NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x0010E0u);
        const NkUiId wiz = NK_UI_ID(NK_UI_ID_SCREEN_WIZARD, 0x001060u);
        const NkUiId settings[] = {set, set, set, set + 17u, set + 17u, set + 17u};
        const NkUiId wizard[] = {wiz, wiz, wiz, wiz + 17u, wiz + 17u, wiz + 17u};
        int saved = g_flow_text_size_pct;
        g_fonts_missing = true;
        for (int pct = 100; pct <= 150; pct += 25) {
            g_flow_text_size_pct = pct;
            for (size_t s = 0u; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
                CHECK(flow_case_text_whole_by_id(FLOW_SETTINGS_FONTS, sizes[s].w, sizes[s].h,
                                                 FLOW_ID_CARD, words, 6u, settings),
                      "Settings shows the Japanese and Korean font instructions whole");
                CHECK(flow_case_text_whole_by_id(FLOW_WIZ_FONTS, sizes[s].w, sizes[s].h,
                                                 FLOW_ID_CARD, words, 6u, wizard),
                      "the wizard shows the Japanese and Korean font instructions whole");
            }
        }
        g_fonts_missing = false;
        g_flow_text_size_pct = saved;
    }
}

static bool controller_op_is(PlayerUiAction action, PlayerUiControllerOp op, size_t control) {
    return action.kind == PLAYER_UI_ACTION_CONTROLLER &&
           (PlayerUiControllerOp)action.primary == op && action.title_index == control;
}

static bool developer_log_op_is(PlayerUiAction action, PlayerUiDeveloperLogOp op) {
    return action.kind == PLAYER_UI_ACTION_DEVELOPER_LOG &&
           (PlayerUiDeveloperLogOp)action.primary == op;
}

/* Controller settings and the developer log in the next UI. Every control
   returns the op main.c runs with the player's handlers, and each
   page fits the 960 x 540 minimum window with no text over other text. */
static void test_controller_and_developer_log_pages(void) {
    static char dump[CASE_DUMP_CAP];
    static const struct { FlowCase which; NkUiId id; PlayerUiControllerOp op; const char *what; }
        cases[] = {
        {FLOW_CONTROLLER, PLAYER_UI_ID_CONTROLLER_DEADZONE_DOWN,
         PLAYER_UI_CONTROLLER_DEADZONE_DOWN, "minus narrows the stick dead zone"},
        {FLOW_CONTROLLER, PLAYER_UI_ID_CONTROLLER_DEADZONE_UP, PLAYER_UI_CONTROLLER_DEADZONE_UP,
         "plus widens the stick dead zone"},
        {FLOW_CONTROLLER, PLAYER_UI_ID_CONTROLLER_TRIGGER_DOWN, PLAYER_UI_CONTROLLER_TRIGGER_DOWN,
         "minus lowers the trigger point"},
        {FLOW_CONTROLLER, PLAYER_UI_ID_CONTROLLER_TRIGGER_UP, PLAYER_UI_CONTROLLER_TRIGGER_UP,
         "plus raises the trigger point"},
        {FLOW_CONTROLLER, PLAYER_UI_ID_CONTROLLER_CALIBRATE, PLAYER_UI_CONTROLLER_CALIBRATE,
         "Calibrate stick starts the guided calibration"},
        {FLOW_CONTROLLER, PLAYER_UI_ID_CONTROLLER_STICK, PLAYER_UI_CONTROLLER_STICK,
         "the stick button switches which controller stick drives the PSP stick"},
        {FLOW_CONTROLLER, PLAYER_UI_ID_CONTROLLER_RESET, PLAYER_UI_CONTROLLER_RESET,
         "Reset to defaults resets the mapping"},
        {FLOW_CONTROLLER, PLAYER_UI_ID_CONTROLLER_BACK, PLAYER_UI_CONTROLLER_BACK,
         "Back returns to Settings"},
        {FLOW_CONTROLLER_GAME, PLAYER_UI_ID_CONTROLLER_SCOPE, PLAYER_UI_CONTROLLER_TOGGLE_SCOPE,
         "the mapping choice switches between the game's own and the global one (#520)"},
        {FLOW_CALIBRATE_REST, PLAYER_UI_ID_CONTROLLER_CALIBRATION_CANCEL,
         PLAYER_UI_CONTROLLER_CALIBRATION_CANCEL, "Cancel stops the calibration at rest"},
        {FLOW_CALIBRATE_EXTREMES, PLAYER_UI_ID_CONTROLLER_CALIBRATION_PRIMARY,
         PLAYER_UI_CONTROLLER_CALIBRATION_FINISH, "Finish ends the range sampling"},
        {FLOW_CALIBRATE_EXTREMES, PLAYER_UI_ID_CONTROLLER_CALIBRATION_CANCEL,
         PLAYER_UI_CONTROLLER_CALIBRATION_CANCEL, "Cancel stops the range sampling"},
        {FLOW_CALIBRATE_RESULT, PLAYER_UI_ID_CONTROLLER_CALIBRATION_PRIMARY,
         PLAYER_UI_CONTROLLER_CALIBRATION_ACCEPT, "Accept keeps the calibration"},
        {FLOW_CALIBRATE_RESULT, PLAYER_UI_ID_CONTROLLER_CALIBRATION_CANCEL,
         PLAYER_UI_CONTROLLER_CALIBRATION_CANCEL, "Cancel drops the calibration"}
    };
    static const FlowCase pages[] = {FLOW_CONTROLLER, FLOW_CONTROLLER_GAME, FLOW_CALIBRATE_REST,
                                     FLOW_CALIBRATE_EXTREMES, FLOW_CALIBRATE_RESULT, FLOW_DEVLOG,
                                     FLOW_DEVLOG_EMPTY};
    for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        CHECK(controller_op_is(activate_flow_button(cases[i].id, cases[i].which), cases[i].op, 0u),
              cases[i].what);
    }
    for (size_t control = 0u; control < PLAYER_UI_CONTROLLER_BUTTONS; ++control) {
        CHECK(controller_op_is(activate_flow_button(PLAYER_UI_ID_CONTROLLER_BUTTON(control),
                                                    FLOW_CONTROLLER),
                               PLAYER_UI_CONTROLLER_REBIND, control),
              "each PSP control's button rebinds that control");
    }
    CHECK(activate_flow_button(PLAYER_UI_ID_CONTROLLER_SCOPE, FLOW_CONTROLLER).kind ==
              PLAYER_UI_ACTION_NONE,
          "with no game selected there is no mapping choice");
    CHECK(activate_flow_button(PLAYER_UI_ID_CONTROLLER_CALIBRATION_PRIMARY,
                               FLOW_CALIBRATE_REST).kind == PLAYER_UI_ACTION_NONE,
          "the resting step only offers Cancel");
    CHECK(activate_flow_button(PLAYER_UI_ID_TAB_LIBRARY, FLOW_CONTROLLER).kind ==
              PLAYER_UI_ACTION_OPEN_LIBRARY,
          "the LIBRARY tab on the controller page opens the library");
    CHECK(activate_flow_button(PLAYER_UI_ID_TAB_SETTINGS, FLOW_CONTROLLER).kind ==
              PLAYER_UI_ACTION_OPEN_SETTINGS,
          "the SETTINGS tab on the controller page closes it, as Start does");
    CHECK(developer_log_op_is(activate_flow_button(PLAYER_UI_ID_DEVELOPER_LOG_COPY, FLOW_DEVLOG),
                              PLAYER_UI_DEVELOPER_LOG_COPY),
          "Copy puts the log on the clipboard");
    CHECK(developer_log_op_is(activate_flow_button(PLAYER_UI_ID_DEVELOPER_LOG_SAVE, FLOW_DEVLOG),
                              PLAYER_UI_DEVELOPER_LOG_SAVE),
          "Save writes the log to the logs folder");
    CHECK(developer_log_op_is(activate_flow_button(PLAYER_UI_ID_DEVELOPER_LOG_CLOSE,
                                                   FLOW_DEVLOG_EMPTY),
                              PLAYER_UI_DEVELOPER_LOG_CLOSE),
          "Close leaves the developer log");
    CHECK(developer_log_op_is(activate_flow_button(PLAYER_UI_ID_DEVELOPER_LOG_INSPECT, FLOW_DEVLOG),
                              PLAYER_UI_DEVELOPER_LOG_INSPECT) &&
              flow_case_shows(FLOW_DEVLOG, 1280, 800, "LAYOUT INSPECTOR: OFF"),
          "the layout inspector button says it is off and turns it on");
    CHECK(dump_flow_case(FLOW_CONTROLLER, dump, sizeof(dump)) &&
              strstr(dump, "\"BUTTONS \xC2\xB7 GLOBAL MAPPING\"") != NULL &&
              strstr(dump, "\"Cross\"") != NULL && strstr(dump, "\"A (CROSS)\"") != NULL &&
              strstr(dump, "\"Dead zone 24%\"") != NULL && strstr(dump, "\"LEFT STICK\"") != NULL &&
              strstr(dump, "SAVE PROFILE") == NULL,
          "the mapping names each control beside its binding, the stick it reads and the "
          "mapping it edits, with no Save step");
    CHECK(dump_flow_case(FLOW_CONTROLLER_GAME, dump, sizeof(dump)) &&
              strstr(dump, "TEST00005 ONLY") != NULL &&
              strstr(dump, "\"PRESS A BUTTON…\"") != NULL &&
              strstr(dump, "Conflict: Y (Triangle)") != NULL &&
              strstr(dump, "\"USE THE GLOBAL MAPPING\"") != NULL,
          "a game's own mapping is named, with the waiting control and the conflict");
    CHECK(dump_flow_case(FLOW_DEVLOG, dump, sizeof(dump)) &&
              strstr(dump, "\"Copied 256 lines.\"") != NULL,
          "the log shows the last notice");
    CHECK(flow_case_shows(FLOW_DEVLOG, 1280, 800, "[255] [runtime]") &&
              !flow_case_shows(FLOW_DEVLOG, 1280, 800, "[000] [runtime]"),
          "the log opens on its newest lines, the oldest scrolled out of view");
    CHECK(devlog_pages(), "Page Up and Page Down scroll the log a box at a time");
    CHECK(devlog_follows_resize_and_text_size(),
          "the developer log keeps following new lines after a resize or a text-size change (#4663)");
    CHECK(dump_flow_case(FLOW_DEVLOG_EMPTY, dump, sizeof(dump)) &&
              strstr(dump, "\"Nothing logged yet.\"") != NULL,
          "an empty log says so");
    for (size_t i = 0u; i < sizeof(pages) / sizeof(pages[0]); ++i) {
        CHECK(flow_case_fits(pages[i], 960, 540, dump, sizeof(dump)),
              "each controller and developer log page fits the 960 x 540 minimum window");
        CHECK(flow_case_fits(pages[i], 1280, 800, dump, sizeof(dump)),
              "each controller and developer log page fits 1280 x 800");
    }
    CHECK(flow_case_fits(FLOW_CONTROLLER_GAME, 960, 540, dump, sizeof(dump)) &&
              strstr(dump, "\"Hold\"") != NULL && strstr(dump, "\"LIVE INPUT\"") != NULL &&
              strstr(dump, "\"USE THE GLOBAL MAPPING\"") != NULL,
          "every control, the live input and the mapping choice are on screen at 960 x 540");
    CHECK(flow_case_fits(FLOW_DEVLOG, 960, 540, dump, sizeof(dump)) &&
              flow_case_shows(FLOW_DEVLOG, 960, 540, "[255] [runtime]") &&
              flow_case_shows(FLOW_DEVLOG, 960, 540, "CLOSE"),
          "the newest log line and Close are on screen at 960 x 540");
}

/* True when the dump has a draw command of `kind` for element `id`, with `text` when
   that is not NULL; the first such command's left and right edges go to x0 and x1. */
static bool dump_has_element(const char *dump, NkUiId id, const char *kind, const char *text,
                             int *x0, int *x1) {
    char prefix[32];
    char quoted[40];
    const char *row = dump;
    (void)snprintf(prefix, sizeof(prefix), "%08X %s ", (unsigned)id, kind);
    if (text != NULL) (void)snprintf(quoted, sizeof(quoted), "\"%s\"\n", text);
    while (row != NULL && *row != '\0') {
        const char *end = strchr(row, '\n');
        if (strncmp(row, prefix, strlen(prefix)) == 0 &&
            (text == NULL || (end != NULL && (size_t)(end - row) + 1u >= strlen(quoted) &&
                              strncmp(end + 1 - strlen(quoted), quoted, strlen(quoted)) == 0))) {
            int left = 0, top = 0, right = 0;
            if (sscanf(row + strlen(prefix), "%d %d %d", &left, &top, &right) != 3) return false;
            if (x0 != NULL) *x0 = left;
            if (x1 != NULL) *x1 = right;
            return true;
        }
        row = end != NULL ? end + 1 : NULL;
    }
    return false;
}

/* #1299: each binding's prompt glyph, in the set of the device shown, between the
   control's name and its binding: keycaps with the key's legend for the keyboard, the
   pad's own face letters, shoulders, D-pad and pills for the controller. */
static void test_controller_binding_glyphs(void) {
    static char dump[CASE_DUMP_CAP];
    static const FlowCase pages[] = {FLOW_CONTROLLER, FLOW_CONTROLLER_KEYS};
    static const char *const pad_text[PLAYER_UI_CONTROLLER_BUTTONS] = {
        "VIEW", NULL, NULL, NULL, NULL, NULL, "L", "R", "Y", "B", "A", "X", NULL, NULL
    };
    for (size_t p = 0u; p < sizeof(pages) / sizeof(pages[0]); ++p) {
        bool keys = pages[p] == FLOW_CONTROLLER_KEYS;
        const PlayerUiBindingGlyph *glyphs = keys ? k_key_glyphs : k_pad_glyphs;
        CHECK(dump_flow_case(pages[p], dump, sizeof(dump)), "the Controls page draws");
        for (size_t control = 0u; control < PLAYER_UI_CONTROLLER_BUTTONS; ++control) {
            NkUiId glyph = PLAYER_UI_ID_CONTROLLER_GLYPH(control);
            const char *text = keys ? glyphs[control].label : pad_text[control];
            int glyph_x1 = 0, words_x0 = 0;
            if (!glyphs[control].shown) {
                CHECK(!dump_has_element(dump, glyph, "RECT", NULL, NULL, NULL) &&
                          !dump_has_element(dump, glyph, "TEXT", NULL, NULL, NULL),
                      "an unbound control has no glyph");
                continue;
            }
            CHECK(dump_has_element(dump, glyph, "RECT", NULL, NULL, &glyph_x1),
                  "every binding has its glyph");
            if (text != NULL) {
                CHECK(dump_has_element(dump, glyph, "TEXT", text, NULL, NULL),
                      "the glyph prints the key's legend or the pad button's name");
            } else {
                CHECK(!dump_has_element(dump, glyph, "TEXT", NULL, NULL, NULL),
                      "the D-pad, arrow keys and menu button glyphs are drawn, not written");
            }
            CHECK(dump_has_element(dump, PLAYER_UI_ID_CONTROLLER_BUTTON(control), "TEXT", NULL,
                                   &words_x0, NULL) &&
                      glyph_x1 < words_x0,
                  "the glyph sits before the binding in words");
        }
    }
    CHECK(dump_flow_case(FLOW_CONTROLLER_KEYS, dump, sizeof(dump)) &&
              dump_has_element(dump, PLAYER_UI_ID_CONTROLLER_GLYPH(1u), "TEXT", "ENTER", NULL,
                               NULL) &&
              strstr(dump, "\"PRESS A KEY…\"") != NULL,
          "the control waiting for a key keeps the glyph of the key it has");
}

/* #1299: the keyboard keys on the Controls page. CONTROLLER and KEYBOARD choose
   whose bindings the rows show, each row's button rebinds that control's key,
   and the page names every PSP control with its key and fits the minimum window. */
static void test_controller_keyboard_page(void) {
    static char dump[CASE_DUMP_CAP];
    char quoted[96];
    CHECK(controller_op_is(activate_flow_button(PLAYER_UI_ID_CONTROLLER_SHOW_KEYBOARD,
                                                FLOW_CONTROLLER),
                           PLAYER_UI_CONTROLLER_SHOW_KEYBOARD, 0u),
          "KEYBOARD on the controller buttons shows the keyboard keys");
    CHECK(controller_op_is(activate_flow_button(PLAYER_UI_ID_CONTROLLER_SHOW_PAD,
                                                FLOW_CONTROLLER_KEYS),
                           PLAYER_UI_CONTROLLER_SHOW_CONTROLLER, 0u),
          "CONTROLLER on the keyboard keys shows the controller buttons");
    CHECK(controller_op_is(activate_flow_button(PLAYER_UI_ID_CONTROLLER_RESET, FLOW_CONTROLLER_KEYS),
                           PLAYER_UI_CONTROLLER_RESET, 0u),
          "Reset to defaults is offered for the keyboard keys");
    CHECK(activate_flow_button(PLAYER_UI_ID_CONTROLLER_STICK, FLOW_CONTROLLER_KEYS).kind ==
              PLAYER_UI_ACTION_NONE,
          "the keyboard keys have no controller stick choice");
    for (size_t control = 0u; control < PLAYER_UI_CONTROLLER_BUTTONS; ++control) {
        CHECK(controller_op_is(activate_flow_button(PLAYER_UI_ID_CONTROLLER_BUTTON(control),
                                                    FLOW_CONTROLLER_KEYS),
                               PLAYER_UI_CONTROLLER_REBIND, control),
              "each PSP control's key button rebinds that control's key");
    }
    for (size_t i = 0u; i < PLAYER_UI_CONTROLLER_STICK_KEYS; ++i) {
        size_t control = PLAYER_UI_CONTROLLER_STICK_KEY + i;
        CHECK(controller_op_is(activate_flow_button(PLAYER_UI_ID_CONTROLLER_BUTTON(control),
                                                    FLOW_CONTROLLER_KEYS),
                               PLAYER_UI_CONTROLLER_REBIND, control),
              "each of the stick's keys has a button that rebinds it (#1299)");
        CHECK(activate_flow_button(PLAYER_UI_ID_CONTROLLER_BUTTON(control), FLOW_CONTROLLER).kind ==
                  PLAYER_UI_ACTION_NONE,
              "the controller buttons have no stick key rows");
    }
    CHECK(activate_flow_button(PLAYER_UI_ID_CONTROLLER_CALIBRATE, FLOW_CONTROLLER_KEYS).kind ==
              PLAYER_UI_ACTION_NONE,
          "the keyboard keys offer no stick calibration");
    CHECK(dump_flow_case(FLOW_CONTROLLER_KEYS, dump, sizeof(dump)), "the keyboard keys draw");
    for (size_t control = 0u; control < PLAYER_UI_CONTROLLER_BUTTONS; ++control) {
        size_t n;
        (void)snprintf(quoted, sizeof(quoted), "\"%s\"", k_pad_names[control]);
        CHECK(strstr(dump, quoted) != NULL, "every PSP control is named beside its key");
        if (control == 1u) continue; /* Start waits for its key */
        n = (size_t)snprintf(quoted, sizeof(quoted), "\"%s\"", k_key_bindings[control]);
        for (size_t c = 0u; c < n && c < sizeof(quoted); ++c) {
            if (quoted[c] >= 'a' && quoted[c] <= 'z') quoted[c] = (char)(quoted[c] - 'a' + 'A');
        }
        CHECK(strstr(dump, quoted) != NULL, "every PSP control shows its keyboard key");
    }
    CHECK(strstr(dump, "\"PRESS A KEY…\"") != NULL &&
              strstr(dump, "\"KEYS \xC2\xB7 TEST00005 ONLY\"") != NULL,
          "the control waiting for a key says so, and the mapping being edited is named");
    CHECK(strstr(dump, "Esc or F1 pauses the game.") != NULL &&
              strstr(dump, "\"Dead zone 24%\"") == NULL &&
              strstr(dump, "\"ANALOG STICK\"") != NULL && strstr(dump, "\"Right\"") != NULL &&
              dump_has_element(dump, PLAYER_UI_ID_CONTROLLER_GLYPH(PLAYER_UI_CONTROLLER_STICK_KEY),
                               "TEXT", "I", NULL, NULL) &&
              strstr(dump, "has no keys") == NULL,
          "for the keyboard the stick card holds the stick's keys and names the keys "
          "Nakagawa keeps");
    CHECK(dump_flow_case(FLOW_CONTROLLER, dump, sizeof(dump)) &&
              strstr(dump, "\"KEYBOARD\"") != NULL && strstr(dump, "\"Esc or F1") == NULL,
          "the controller buttons offer the keyboard keys");
    CHECK(flow_case_fits(FLOW_CONTROLLER_KEYS, 960, 540, dump, sizeof(dump)) &&
              strstr(dump, "\"Hold\"") != NULL && strstr(dump, "\"RESET TO DEFAULTS\"") != NULL &&
              strstr(dump, "\"KEYBOARD\"") != NULL,
          "every key, the device choice and Reset to defaults are on screen at 960 x 540");
    CHECK(flow_case_fits(FLOW_CONTROLLER_KEYS, 1280, 800, dump, sizeof(dump)),
          "the keyboard keys fit 1280 x 800");
}

static bool hint_bar_whole(FlowCase which, int width, int height);

/* The control that has the focus after `count` moves from `from` on a flow case in a
   1280 x 800 launcher: two frames place the page, then each move takes a frame, as a
   keyboard's arrow keys and a controller's d-pad both arrive (NK_UI_EV_NAV). */
static NkUiId flow_focus_after_moves(FlowCase which, NkUiId from, const NkUiNavDir *moves,
                                     size_t count) {
    NkUiConfig config;
    NkUi *ui;
    NkUiId focused;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    ui = screen_ui_create(&config);
    if (ui == NULL) return 0u;
    set_test_viewport(ui, 1280, 800);
    nk_ui_focus(ui, from);
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)draw_flow_case(ui, which);
        (void)end_frame(ui);
    }
    for (size_t i = 0u; i < count; ++i) {
        push_nav(ui, moves[i]);
        nk_ui_begin(ui, 0.0);
        (void)draw_flow_case(ui, which);
        (void)end_frame(ui);
    }
    focused = nk_ui_focused(ui);
    nk_ui_destroy(ui);
    return focused;
}

/* #4239: the Android touch pad button. A desktop Controls page has none; on Android it names
   the state, sits next to the device choices, returns the op that flips the setting, and with
   the pad Off the page says how
   to turn it back on from a game, whole at 960 x 540 with 150 % text. */
static void test_controller_touch_pad(void) {
    static char dump[CASE_DUMP_CAP];
    static const NkUiNavDir right[] = {NK_UI_DIR_RIGHT};
    static const NkUiNavDir left[] = {NK_UI_DIR_LEFT};
    static const NkUiNavDir down[] = {NK_UI_DIR_DOWN};
    const NkUiId pad_id = PLAYER_UI_ID_CONTROLLER_TOUCH_PAD;
    int saved_text_size_pct = g_flow_text_size_pct;

    g_flow_touch_pad = -1;
    CHECK(activate_flow_button(pad_id, FLOW_CONTROLLER_GAME).kind == PLAYER_UI_ACTION_NONE &&
              !flow_case_shows(FLOW_CONTROLLER_GAME, 960, 540, "TOUCH PAD"),
          "a desktop Controls page offers the touch pad button");
    for (int on = 0; on <= 1; ++on) {
        g_flow_touch_pad = on;
        CHECK(controller_op_is(activate_flow_button(pad_id, FLOW_CONTROLLER_GAME),
                               PLAYER_UI_CONTROLLER_TOGGLE_TOUCH_PAD, 0u),
              "the touch pad button does not return the op that flips it");
        CHECK(flow_case_shows(FLOW_CONTROLLER_GAME, 960, 540,
                              on ? "TOUCH PAD: ON" : "TOUCH PAD: OFF") &&
                  !flow_case_shows(FLOW_CONTROLLER_GAME, 960, 540,
                                   on ? "TOUCH PAD: OFF" : "TOUCH PAD: ON"),
              "the touch pad button does not say On or Off as the model does");
        CHECK(flow_focus_after_moves(FLOW_CONTROLLER_GAME, PLAYER_UI_ID_CONTROLLER_SHOW_KEYBOARD,
                                     right, 1u) ==
                  pad_id &&
                  flow_focus_after_moves(FLOW_CONTROLLER_GAME, pad_id, left, 1u) ==
                      PLAYER_UI_ID_CONTROLLER_SHOW_KEYBOARD,
              "Left and Right do not move between Keyboard and the touch pad");
        CHECK(flow_focus_after_moves(FLOW_CONTROLLER_GAME, PLAYER_UI_ID_CONTROLLER_CALIBRATE, down,
                                     1u) == PLAYER_UI_ID_CONTROLLER_BACK,
              "Down from Calibrate no longer reaches Back with the touch pad button shown");
        CHECK(flow_case_shows(FLOW_CONTROLLER_GAME, 960, 540, "Quit to library, then Settings > Controls.") == !on,
              "the touch pad hint does not show exactly when the pad is Off");
    }
    g_flow_touch_pad = 0;
    g_flow_text_size_pct = 150;
    CHECK(flow_case_fits(FLOW_CONTROLLER_GAME, 960, 540, dump, sizeof(dump)) &&
              flow_case_fits(FLOW_CONTROLLER_KEYS, 960, 540, dump, sizeof(dump)) &&
              flow_case_shows(FLOW_CONTROLLER_GAME, 960, 540,
                              NK_UI_EN_CONTROLLER_TOUCH_PAD_OFF_HINT),
          "the touch pad Off page does not fit 960 x 540 at 150% text");

    /* The button takes no room from what the page has to say: a binding conflict names both
       controls, and a key capture says how to stop, whole beside or under the button. With
       the pad Off the hint is whole too, and in every launcher window and at every height
       just above where the page takes its tall layout, nothing runs off the window. */
    {
        static const struct { int w; int h; } windows[] = {
            {1280, 720}, {960, 540}, {1366, 705}, {853, 480}, {1920, 1080}
        };
        static const struct { int w; int from; int to; } bands[] = {
            {960, 540, 600}, {1280, 700, 860}
        };
        static const int text_sizes[] = {100, 125, 150};
        static const struct { FlowCase which; const char *status; } pages[] = {
            {FLOW_CONTROLLER_GAME, "Conflict: Y (Triangle) bound to both Triangle and Square"},
            {FLOW_CONTROLLER_KEYS, "Press the key for Start. 5 s left; Esc stops."}
        };
        char message[240];
        for (size_t t = 0u; t < sizeof(text_sizes) / sizeof(text_sizes[0]); ++t) {
            g_flow_text_size_pct = text_sizes[t];
            for (int on = 0; on <= 1; ++on) {
                g_flow_touch_pad = on;
                for (size_t p = 0u; p < sizeof(pages) / sizeof(pages[0]); ++p) {
                    for (size_t s = 0u; s < sizeof(windows) / sizeof(windows[0]); ++s) {
                        const int w = windows[s].w, h = windows[s].h;
                        (void)snprintf(message, sizeof(message),
                                       "touch pad %s: \"%s\" is not whole, or the page does not "
                                       "fit, at %d x %d with %d%% text",
                                       on ? "On" : "Off", pages[p].status, w, h, text_sizes[t]);
                        CHECK(flow_case_fits(pages[p].which, w, h, dump, sizeof(dump)) &&
                                  dump_says(dump, pages[p].status) &&
                                  (on ||dump_says(dump, NK_UI_EN_CONTROLLER_TOUCH_PAD_OFF_HINT)) &&
                                  hint_bar_whole(pages[p].which, w, h),
                              message);
                    }
                    for (size_t b = 0u; b < sizeof(bands) / sizeof(bands[0]); ++b) {
                        int misfit = 0;
                        for (int h = bands[b].from; h <= bands[b].to && misfit == 0; ++h) {
                            if (!flow_case_fits(pages[p].which, bands[b].w, h, NULL, 0u) ||
                                !hint_bar_whole(pages[p].which, bands[b].w, h)) {
                                misfit = h;
                            }
                        }
                        (void)snprintf(message, sizeof(message),
                                       "touch pad %s: the %s page runs off a %d x %d window at "
                                       "%d%% text",
                                       on ? "On" : "Off",
                                       pages[p].which == FLOW_CONTROLLER_KEYS ? "keyboard"
                                                                              : "controller",
                                       bands[b].w, misfit, text_sizes[t]);
                        CHECK(misfit == 0, message);
                    }
                }
            }
        }
    }
    g_flow_text_size_pct = saved_text_size_pct;
    g_flow_touch_pad = -1;
}

/* #1791: mouse aiming on the Controls page. With the keyboard keys shown, a button under
   the stick card says whether it is on and opens its settings, which replace the cards: the
   switch, the speed and the smoothing in steps, each direction's inversion, and Done.
   Every control returns the op main.c runs through input_settings, a move reaches every
   control, and each page shows every word whole in every launcher window at every text size. */
static void test_controller_mouse_aim(void) {
    static char dump[CASE_DUMP_CAP];
    static const struct { NkUiId id; PlayerUiControllerOp op; const char *what; } controls[] = {
        {PLAYER_UI_ID_CONTROLLER_AIM_TOGGLE, PLAYER_UI_CONTROLLER_AIM_TOGGLE,
         "the switch turns mouse aiming on or off"},
        {PLAYER_UI_ID_CONTROLLER_AIM_SPEED_DOWN, PLAYER_UI_CONTROLLER_AIM_SPEED_DOWN,
         "minus slows the aim"},
        {PLAYER_UI_ID_CONTROLLER_AIM_SPEED_UP, PLAYER_UI_CONTROLLER_AIM_SPEED_UP,
         "plus speeds the aim up"},
        {PLAYER_UI_ID_CONTROLLER_AIM_SMOOTHING_DOWN, PLAYER_UI_CONTROLLER_AIM_SMOOTHING_DOWN,
         "minus smooths the aim less"},
        {PLAYER_UI_ID_CONTROLLER_AIM_SMOOTHING_UP, PLAYER_UI_CONTROLLER_AIM_SMOOTHING_UP,
         "plus smooths the aim more"},
        {PLAYER_UI_ID_CONTROLLER_AIM_INVERT_X, PLAYER_UI_CONTROLLER_AIM_INVERT_X,
         "the left and right switch inverts that direction"},
        {PLAYER_UI_ID_CONTROLLER_AIM_INVERT_Y, PLAYER_UI_CONTROLLER_AIM_INVERT_Y,
         "the up and down switch inverts that direction"},
        {PLAYER_UI_ID_CONTROLLER_AIM_DONE, PLAYER_UI_CONTROLLER_AIM_DONE,
         "Done returns to the keyboard keys"}
    };
    static const FlowCase aim_pages[] = {FLOW_CONTROLLER_AIM, FLOW_CONTROLLER_AIM_ON};
    static const struct { int w; int h; } sizes[] = {
        {1280, 720}, {960, 540}, {1366, 705}, {853, 480}, {1920, 1080}
    };
    static const int text_sizes[] = {100, 125, 150};
    static const NkUiNavDir down[] = {NK_UI_DIR_DOWN, NK_UI_DIR_DOWN, NK_UI_DIR_DOWN,
                                      NK_UI_DIR_DOWN, NK_UI_DIR_DOWN};
    static const NkUiNavDir up[] = {NK_UI_DIR_UP, NK_UI_DIR_UP, NK_UI_DIR_UP, NK_UI_DIR_UP,
                                    NK_UI_DIR_UP};
    static const NkUiNavDir right[] = {NK_UI_DIR_RIGHT};
    static const NkUiNavDir left[] = {NK_UI_DIR_LEFT};
    int saved_text_size_pct = g_flow_text_size_pct;
    NkUiId at;

    /* The keyboard keys: the button names the state and opens the settings; the controller
       buttons, which the mouse does not belong to, have no such button. */
    CHECK(controller_op_is(activate_flow_button(PLAYER_UI_ID_CONTROLLER_AIM_OPEN,
                                                FLOW_CONTROLLER_KEYS),
                           PLAYER_UI_CONTROLLER_AIM_OPEN, 0u) &&
              controller_op_is(activate_flow_button(PLAYER_UI_ID_CONTROLLER_AIM_OPEN,
                                                    FLOW_CONTROLLER_KEYS_AIM_ON),
                               PLAYER_UI_CONTROLLER_AIM_OPEN, 0u),
          "the keyboard keys' mouse aim button opens the mouse aiming settings");
    CHECK(activate_flow_button(PLAYER_UI_ID_CONTROLLER_AIM_OPEN, FLOW_CONTROLLER).kind ==
                  PLAYER_UI_ACTION_NONE &&
              activate_flow_button(PLAYER_UI_ID_CONTROLLER_AIM_OPEN, FLOW_CONTROLLER_GAME).kind ==
                  PLAYER_UI_ACTION_NONE,
          "the controller buttons have no mouse aim button");
    CHECK(dump_flow_case(FLOW_CONTROLLER_KEYS, dump, sizeof(dump)) &&
              dump_has_element(dump, PLAYER_UI_ID_CONTROLLER_AIM_OPEN, "TEXT", "MOUSE AIM: OFF",
                               NULL, NULL) &&
              strstr(dump, "\"MOUSE AIM: ON\"") == NULL,
          "with aiming off the button says so");
    CHECK(dump_flow_case(FLOW_CONTROLLER_KEYS_AIM_ON, dump, sizeof(dump)) &&
              dump_has_element(dump, PLAYER_UI_ID_CONTROLLER_AIM_OPEN, "TEXT", "MOUSE AIM: ON",
                               NULL, NULL) &&
              strstr(dump, "\"MOUSE AIM: OFF\"") == NULL &&
              strstr(dump, "\"KEYS \xC2\xB7 GLOBAL MAPPING\"") != NULL,
          "with aiming on the button says so");
    CHECK(dump_flow_case(FLOW_CONTROLLER, dump, sizeof(dump)) &&
              strstr(dump, "MOUSE AIM") == NULL,
          "the controller buttons do not mention mouse aiming");

    /* The settings: every control's op, from either state. */
    for (size_t p = 0u; p < sizeof(aim_pages) / sizeof(aim_pages[0]); ++p) {
        for (size_t i = 0u; i < sizeof(controls) / sizeof(controls[0]); ++i) {
            CHECK(controller_op_is(activate_flow_button(controls[i].id, aim_pages[p]),
                                   controls[i].op, 0u),
                  controls[i].what);
        }
        /* The cards are not under the settings: none of their controls answers. */
        CHECK(activate_flow_button(PLAYER_UI_ID_CONTROLLER_BUTTON(0u), aim_pages[p]).kind ==
                      PLAYER_UI_ACTION_NONE &&
                  activate_flow_button(PLAYER_UI_ID_CONTROLLER_AIM_OPEN, aim_pages[p]).kind ==
                      PLAYER_UI_ACTION_NONE &&
                  activate_flow_button(PLAYER_UI_ID_CONTROLLER_RESET, aim_pages[p]).kind ==
                      PLAYER_UI_ACTION_NONE &&
                  activate_flow_button(PLAYER_UI_ID_CONTROLLER_SHOW_PAD, aim_pages[p]).kind ==
                      PLAYER_UI_ACTION_NONE,
              "the mouse aiming settings replace the cards and their controls");
        CHECK(activate_flow_button(PLAYER_UI_ID_TAB_LIBRARY, aim_pages[p]).kind ==
                  PLAYER_UI_ACTION_OPEN_LIBRARY,
              "the LIBRARY tab on the mouse aiming settings opens the library");
    }
    CHECK(dump_flow_case(FLOW_CONTROLLER_AIM, dump, sizeof(dump)) &&
              strstr(dump, "MOUSE AIMING \xC2\xB7 GLOBAL MAPPING") != NULL &&
              strstr(dump, "\"Aim with the mouse\"") != NULL &&
              strstr(dump, "\"Mouse aim\"") != NULL && strstr(dump, "\"Speed 100%\"") != NULL &&
              strstr(dump, "\"Smoothing 0%\"") != NULL &&
              strstr(dump, "\"Invert left and right\"") != NULL &&
              strstr(dump, "\"Invert up and down\"") != NULL &&
              dump_has_element(dump, PLAYER_UI_ID_CONTROLLER_AIM_TOGGLE, "TEXT", "OFF", NULL,
                               NULL) &&
              dump_has_element(dump, PLAYER_UI_ID_CONTROLLER_AIM_INVERT_X, "TEXT", "OFF", NULL,
                               NULL) &&
              dump_has_element(dump, PLAYER_UI_ID_CONTROLLER_AIM_INVERT_Y, "TEXT", "OFF", NULL,
                               NULL) &&
              dump_has_element(dump, PLAYER_UI_ID_CONTROLLER_AIM_DONE, "TEXT", "DONE", NULL,
                               NULL) &&
              strstr(dump, "starts.\"") != NULL && strstr(dump, "\"ON\"") == NULL &&
              strstr(dump, "\"BACK TO THE KEYS\"") != NULL,
          "the settings name the mapping and show each setting off, at its default");
    CHECK(dump_flow_case(FLOW_CONTROLLER_AIM_ON, dump, sizeof(dump)) &&
              strstr(dump, "MOUSE AIMING \xC2\xB7 TEST00005 ONLY") != NULL &&
              strstr(dump, "\"Speed 1000%\"") != NULL &&
              strstr(dump, "\"Smoothing 95%\"") != NULL &&
              dump_has_element(dump, PLAYER_UI_ID_CONTROLLER_AIM_TOGGLE, "TEXT", "ON", NULL,
                               NULL) &&
              dump_has_element(dump, PLAYER_UI_ID_CONTROLLER_AIM_INVERT_X, "TEXT", "ON", NULL,
                               NULL) &&
              dump_has_element(dump, PLAYER_UI_ID_CONTROLLER_AIM_INVERT_Y, "TEXT", "ON", NULL,
                               NULL) &&
              strstr(dump, "\"OFF\"") == NULL,
          "a game's own mapping is named, with each setting on and at its largest value");

    /* Moves, as the arrow keys and the d-pad make them. The settings: Down from the switch
       goes row by row to Done and Up comes back; Left and Right stay in a stepper's row. */
    at = flow_focus_after_moves(FLOW_CONTROLLER_AIM, PLAYER_UI_ID_CONTROLLER_AIM_TOGGLE, down, 1u);
    CHECK(at == PLAYER_UI_ID_CONTROLLER_AIM_SPEED_DOWN || at == PLAYER_UI_ID_CONTROLLER_AIM_SPEED_UP,
          "Down from the switch reaches the speed's steps");
    at = flow_focus_after_moves(FLOW_CONTROLLER_AIM, PLAYER_UI_ID_CONTROLLER_AIM_TOGGLE, down, 2u);
    CHECK(at == PLAYER_UI_ID_CONTROLLER_AIM_SMOOTHING_DOWN ||
              at == PLAYER_UI_ID_CONTROLLER_AIM_SMOOTHING_UP,
          "Down again reaches the smoothing's steps");
    CHECK(flow_focus_after_moves(FLOW_CONTROLLER_AIM, PLAYER_UI_ID_CONTROLLER_AIM_TOGGLE, down,
                                 3u) == PLAYER_UI_ID_CONTROLLER_AIM_INVERT_X &&
              flow_focus_after_moves(FLOW_CONTROLLER_AIM, PLAYER_UI_ID_CONTROLLER_AIM_TOGGLE, down,
                                     4u) == PLAYER_UI_ID_CONTROLLER_AIM_INVERT_Y &&
              flow_focus_after_moves(FLOW_CONTROLLER_AIM, PLAYER_UI_ID_CONTROLLER_AIM_TOGGLE, down,
                                     5u) == PLAYER_UI_ID_CONTROLLER_AIM_DONE,
          "Down goes on through both inversion switches to Done");
    at = flow_focus_after_moves(FLOW_CONTROLLER_AIM, PLAYER_UI_ID_CONTROLLER_AIM_DONE, up, 1u);
    CHECK(at == PLAYER_UI_ID_CONTROLLER_AIM_INVERT_Y, "Up from Done reaches the last switch");
    at = flow_focus_after_moves(FLOW_CONTROLLER_AIM, PLAYER_UI_ID_CONTROLLER_AIM_DONE, up, 5u);
    CHECK(at == PLAYER_UI_ID_CONTROLLER_AIM_TOGGLE, "Up five times from Done reaches the switch");
    CHECK(flow_focus_after_moves(FLOW_CONTROLLER_AIM, PLAYER_UI_ID_CONTROLLER_AIM_SPEED_DOWN,
                                 right, 1u) == PLAYER_UI_ID_CONTROLLER_AIM_SPEED_UP &&
              flow_focus_after_moves(FLOW_CONTROLLER_AIM, PLAYER_UI_ID_CONTROLLER_AIM_SPEED_UP,
                                     left, 1u) == PLAYER_UI_ID_CONTROLLER_AIM_SPEED_DOWN &&
              flow_focus_after_moves(FLOW_CONTROLLER_AIM,
                                     PLAYER_UI_ID_CONTROLLER_AIM_SMOOTHING_DOWN, right, 1u) ==
                  PLAYER_UI_ID_CONTROLLER_AIM_SMOOTHING_UP &&
              flow_focus_after_moves(FLOW_CONTROLLER_AIM, PLAYER_UI_ID_CONTROLLER_AIM_SMOOTHING_UP,
                                     left, 1u) == PLAYER_UI_ID_CONTROLLER_AIM_SMOOTHING_DOWN,
          "Left and Right move between a stepper's minus and plus");
    /* The keyboard keys: the button is under the stick card, beside Back. Down from the
       stick's last key reaches that pair, Left and Right move between the two, and Up from
       the button goes back to the stick's keys. */
    at = flow_focus_after_moves(FLOW_CONTROLLER_KEYS_AIM_ON,
                                PLAYER_UI_ID_CONTROLLER_BUTTON(PLAYER_UI_CONTROLLER_STICK_KEY + 3u),
                                down, 1u);
    CHECK(at == PLAYER_UI_ID_CONTROLLER_AIM_OPEN || at == PLAYER_UI_ID_CONTROLLER_BACK,
          "Down from the stick's Right key reaches the mouse aim button or Back beside it");
    CHECK(flow_focus_after_moves(FLOW_CONTROLLER_KEYS_AIM_ON, PLAYER_UI_ID_CONTROLLER_AIM_OPEN,
                                 right, 1u) == PLAYER_UI_ID_CONTROLLER_BACK &&
              flow_focus_after_moves(FLOW_CONTROLLER_KEYS_AIM_ON, PLAYER_UI_ID_CONTROLLER_BACK,
                                     left, 1u) == PLAYER_UI_ID_CONTROLLER_AIM_OPEN,
          "the mouse aim button is beside Back: Left and Right move between them");
    at = flow_focus_after_moves(FLOW_CONTROLLER_KEYS_AIM_ON, PLAYER_UI_ID_CONTROLLER_AIM_OPEN, up,
                                1u);
    CHECK(at >= PLAYER_UI_ID_CONTROLLER_BUTTON(PLAYER_UI_CONTROLLER_STICK_KEY) &&
              at < PLAYER_UI_ID_CONTROLLER_BUTTON(PLAYER_UI_CONTROLLER_STICK_KEY +
                                                  PLAYER_UI_CONTROLLER_STICK_KEYS),
          "Up from the mouse aim button reaches the stick's keys above it");

    /* Every launcher window at every text size, 150% included. Nothing is off the window or
       painted over, the prompt bar is whole, and every word of every row shows uncut. */
    for (size_t t = 0u; t < sizeof(text_sizes) / sizeof(text_sizes[0]); ++t) {
        g_flow_text_size_pct = text_sizes[t];
        for (size_t s = 0u; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
            int w = sizes[s].w;
            int h = sizes[s].h;
            char message[200];
            for (size_t p = 0u; p < sizeof(aim_pages) / sizeof(aim_pages[0]); ++p) {
                bool on = aim_pages[p] == FLOW_CONTROLLER_AIM_ON;
                const char *const words[] = {
                    /* "starts." ends the lead: its three lines are not cut short. */
                    "Aim with the mouse", "In a game, the mouse", "starts.", "Mouse aim",
                    on ? "Speed 1000%" : "Speed 100%", on ? "Smoothing 95%" : "Smoothing 0%",
                    "Invert left and right", "Invert up and down", "DONE",
                    on ? "TEST00005 ONLY" : "GLOBAL MAPPING"
                };
                (void)snprintf(message, sizeof(message),
                               "the mouse aiming settings (%s) fit a %d x %d window at %d%% text "
                               "with the prompt bar whole", on ? "on" : "off", w, h,
                               text_sizes[t]);
                CHECK(flow_case_fits(aim_pages[p], w, h, dump, sizeof(dump)) &&
                          hint_bar_whole(aim_pages[p], w, h),
                      message);
                for (size_t i = 0u; i < sizeof(words) / sizeof(words[0]); ++i) {
                    (void)snprintf(message, sizeof(message),
                                   "the mouse aiming settings (%s) show \"%s\" at %d x %d, %d%% "
                                   "text", on ? "on" : "off", words[i], w, h, text_sizes[t]);
                    CHECK(flow_case_shows(aim_pages[p], w, h, words[i]), message);
                }
            }
            (void)snprintf(message, sizeof(message),
                           "the keyboard keys fit a %d x %d window at %d%% text with the mouse "
                           "aim button and Back whole", w, h, text_sizes[t]);
            CHECK(flow_case_fits(FLOW_CONTROLLER_KEYS, w, h, dump, sizeof(dump)) &&
                      dump_has_element(dump, PLAYER_UI_ID_CONTROLLER_AIM_OPEN, "TEXT",
                                       "MOUSE AIM: OFF", NULL, NULL) &&
                      dump_has_element(dump, PLAYER_UI_ID_CONTROLLER_BACK, "TEXT", "BACK", NULL,
                                       NULL) &&
                      flow_case_fits(FLOW_CONTROLLER_KEYS_AIM_ON, w, h, dump, sizeof(dump)) &&
                      dump_has_element(dump, PLAYER_UI_ID_CONTROLLER_AIM_OPEN, "TEXT",
                                       "MOUSE AIM: ON", NULL, NULL) &&
                      hint_bar_whole(FLOW_CONTROLLER_KEYS, w, h) &&
                      hint_bar_whole(FLOW_CONTROLLER_KEYS_AIM_ON, w, h),
                  message);
        }
    }
    g_flow_text_size_pct = saved_text_size_pct;
}

/* Every screen fits the default 1280 x 720 window and the 960 x 540 minimum
   (logical px): no text outside the window and no text painted over. A page
   taller than the room between the bars scrolls there at any text size, so
   what its body clips away is not on screen and the bars stay in the window;
   test_tall_title_page_scrolls holds such a page's controls reachable. A
   wrapped paragraph used to be laid out one line tall when its page was
   overfull, and the next block painted over its later lines (launcher review
   B2). The same holds at every text size: at Large (125%) and Larger (150%)
   the type grows and the screens reflow around it. */
/* Lays FLOW_PAGE_TITLE_TALL out at 100% text in a width x height window, then
   moves focus to `focus` (0: leave it) and lays it out again. Sets
   *body_scrolls when the title body has content taller than its room, and says
   whether the prompt bar's labels are on screen and the focused control's
   label is drawn whole: below the top bar, above the prompt bar and not cut by
   the scroll container. */
static bool tall_title_shows(int width, int height, NkUiId focus, bool *body_scrolls) {
    NkUi *ui = NULL;
    NkUiScrollState state;
    const NkUiDrawList *draw;
    NkUiViewport viewport = launcher_viewport(width, height, 1.0f);
    NkUiScale scale = nk_ui_scale_for_viewport(&viewport);
    int saved_text_size_pct = g_flow_text_size_pct;
    /* The draw list is in window pixels: the bars' edges at the layout density. */
    int top_bar_bottom = (int)(NK_UI_TOP_BAR_HEIGHT * scale.density);
    int prompt_bar_top = height - (int)(NK_UI_PROMPT_BAR_HEIGHT * scale.density + 0.5f);
    bool whole = focus == 0u;
    g_flow_text_size_pct = 100;
    draw = flow_case_layout(FLOW_PAGE_TITLE_TALL, width, height, &ui);
    *body_scrolls = false;
    if (ui == NULL) {
        g_flow_text_size_pct = saved_text_size_pct;
        return false;
    }
    if (focus != 0u) {
        size_t labels = 0u;
        g_flow_width = scale.logical_w;
        g_flow_height = scale.logical_h;
        nk_ui_focus(ui, focus);
        for (int frame = 0; frame < 3; ++frame) {
            nk_ui_begin(ui, 0.0);
            (void)draw_flow_case(ui, FLOW_PAGE_TITLE_TALL);
            draw = end_frame(ui);
        }
        g_flow_width = 1280.0f;
        g_flow_height = 800.0f;
        for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
            const NkUiDrawCmd *cmd = &draw->cmd[i];
            if (cmd->element_id != focus || cmd->kind != NK_UI_DRAW_TEXT) continue;
            ++labels;
            whole = (labels == 1u || whole) && cmd->clip[0] == cmd->bounds[0] &&
                    cmd->clip[1] == cmd->bounds[1] && cmd->clip[2] == cmd->bounds[2] &&
                    cmd->clip[3] == cmd->bounds[3] && cmd->bounds[1] >= top_bar_bottom &&
                    cmd->bounds[3] <= prompt_bar_top;
        }
        whole = whole && labels > 0u && nk_ui_focused(ui) == focus;
    }
    *body_scrolls = nk_ui_scroll_state(ui, NK_UI_ID(NK_UI_ID_SCREEN_TITLE, 0x000020u), &state) &&
                    state.max_offset > 0.0f;
    whole = whole && draw_shows(draw, "MOVE") && draw_shows(draw, "BACK");
    nk_ui_destroy(ui);
    g_flow_text_size_pct = saved_text_size_pct;
    return whole;
}

/* The title page with the game starting, what to expect and the full
   ENHANCEMENTS card ran past the bottom of a 1280 x 720 window at 100% text:
   its body scrolled only at a larger text size, so the Enhancements controls
   could not be reached. Its body now scrolls at any text size, the prompt bar
   stays on screen, and each control focus moves to is brought into view. */
static void test_tall_title_page_scrolls(void) {
    static char dump[CASE_DUMP_CAP];
    static const NkUiId reach[] = {
        PLAYER_UI_ID_TITLE_ACE, PLAYER_UI_ID_TITLE_PLAY_OPTIONS, PLAYER_UI_ID_TITLE_60FPS,
        PLAYER_UI_ID_TITLE_REMOVE, PLAYER_UI_ID_TITLE_BACK
    };
    static const struct { int w; int h; } sizes[] = {{1280, 720}, {960, 540}, {1366, 705}};
    bool scrolls = false;
    for (size_t s = 0u; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
        CHECK(tall_title_shows(sizes[s].w, sizes[s].h, 0u, &scrolls) && scrolls,
              "the tallest title page scrolls in a short window at 100% text, under its bars");
        CHECK(flow_case_fits(FLOW_PAGE_TITLE_TALL, sizes[s].w, sizes[s].h, dump, sizeof(dump)),
              "the tallest title page draws nothing off the window and no text over text");
        for (size_t i = 0u; i < sizeof(reach) / sizeof(reach[0]); ++i) {
            char message[160];
            (void)snprintf(message, sizeof(message),
                           "title control %04X comes into view when focused at %d x %d",
                           (unsigned)reach[i], sizes[s].w, sizes[s].h);
            CHECK(tall_title_shows(sizes[s].w, sizes[s].h, reach[i], &scrolls) && scrolls,
                  message);
        }
    }
    /* A tall window has room for all of it: nothing to scroll. */
    CHECK(tall_title_shows(1920, 1200, 0u, &scrolls) && !scrolls,
          "the tallest title page fits a 1920 x 1200 window with nothing to scroll");
}

static bool title_end_shows_after_scroll(FlowCase which, int width, int height,
                                         const char *label, bool *scrolled);

/* Review of #2847 (round 7, finding 5): a game's page with the largest set the player lists,
   256 rows, each with a badge picture. The frame does not fail (the element, text and frame
   budgets hold), every badge is drawn from the one picture it was given, nothing is drawn off
   the window or over other text, and scrolling the page to its end shows the last row's
   title whole: at the default window and the minimum, at 100% and 150% text. */
static void test_title_page_lists_256_achievements(void) {
    static const struct { int w; int h; } sizes[] = {{1280, 720}, {960, 540}};
    static const int text_sizes[] = {100, 150};
    const int saved = g_flow_text_size_pct;
    for (size_t t = 0u; t < sizeof(text_sizes) / sizeof(text_sizes[0]); ++t) {
        g_flow_text_size_pct = text_sizes[t];
        for (size_t s = 0u; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
            NkUi *ui = NULL;
            const NkUiDrawList *draw =
                flow_case_layout(FLOW_PAGE_TITLE_ACH_256, sizes[s].w, sizes[s].h, &ui);
            size_t images = 0u;
            size_t other_images = 0u;
            bool first_title = false;
            bool first_pill = false;
            size_t point_words = 0u;
            for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
                const NkUiDrawCmd *cmd = &draw->cmd[i];
                if (cmd->kind == NK_UI_DRAW_CUSTOM && cmd->custom_kind == NK_UI_CUSTOM_IMAGE) {
                    const NkUiImage *image = (const NkUiImage *)cmd->custom;
                    if (image != NULL && image->serial == 0x2560001u) ++images;
                    else ++other_images;
                }
                if (cmd->kind == NK_UI_DRAW_TEXT && cmd->custom != NULL) {
                    const NkUiTextRun *run = (const NkUiTextRun *)cmd->custom;
                    static const char head[] = "Achievement 1 of 256";
                    first_title = first_title ||
                                  (run->text != NULL && run->length >= sizeof(head) - 1u &&
                                   memcmp(run->text, head, sizeof(head) - 1u) == 0);
                    /* The first row's pill is its number alone ("1"). */
                    first_pill = first_pill ||
                                 (run->text != NULL && run->length == 1u && run->text[0] == '1');
                    for (size_t c = 0u; run->text != NULL && c + 5u <= run->length; ++c) {
                        if (tolower((unsigned char)run->text[c]) == 'p' &&
                            tolower((unsigned char)run->text[c + 1u]) == 'o' &&
                            tolower((unsigned char)run->text[c + 2u]) == 'i' &&
                            tolower((unsigned char)run->text[c + 3u]) == 'n' &&
                            tolower((unsigned char)run->text[c + 4u]) == 't') {
                            ++point_words;
                            break;
                        }
                    }
                }
            }
            CHECK(draw != NULL && g_ended_ok,
                  "a page of 256 achievements lays out without a failed frame");
            CHECK(images > 0u && other_images == 0u,
                  "the 256-row page draws its rows' badge picture and no other");
            CHECK(first_title, "the 256-row page shows its first row's title");
            /* The card's progress line says "N of M points" once; each row's pill is the
               number alone, not the word again on every row. */
            CHECK(first_pill, "the first row's points pill is its number alone");
            CHECK(point_words == 1u,
                  "the word points shows once on the 256-row page (the progress line), not in "
                  "every row's pill");
            if (ui != NULL) nk_ui_destroy(ui);
            CHECK(flow_case_fits(FLOW_PAGE_TITLE_ACH_256, sizes[s].w, sizes[s].h, NULL, 0u),
                  "the 256-row page draws nothing off the window and no text over text");
            bool scrolled = false;
            CHECK(title_end_shows_after_scroll(FLOW_PAGE_TITLE_ACH_256, sizes[s].w, sizes[s].h,
                                               "The last of 256", &scrolled) &&
                      scrolled,
                  "scrolling the 256-row page to its end shows the last row's title whole");
        }
    }
    g_flow_text_size_pct = saved;
}

/* Where Settings > Enhanced drew each row of the active tab, in window pixels: the row's name
   (left, top) and its value box or boxes (left, right, top), -1 where a row drew none. Rows
   0 and 1 are Graphics preset and Play mode, then a row a part, then Frame pacing. */
enum { ENHANCED_PLACE_ROWS = 3 + PLAYER_PART_COUNT };
typedef struct {
    int name[ENHANCED_PLACE_ROWS][2];
    int box[ENHANCED_PLACE_ROWS][3];
} EnhancedRowPlaces;

static NkUiId enhanced_place_row_id(int row) {
    return row == 0 ? PLAYER_UI_ID_SETTINGS_PRESET
           : row == 1 ? PLAYER_UI_ID_SETTINGS_ACE_MODE
           : row == ENHANCED_PLACE_ROWS - 1 ? PLAYER_UI_ID_SETTINGS_PACING
           : PLAYER_UI_ID_ENHANCED_PART(row - 2);
}

static EnhancedRowPlaces enhanced_row_places(FlowCase which) {
    EnhancedRowPlaces places;
    NkUi *ui = NULL;
    /* As wide as the design window and tall enough that no row of a tab is scrolled away. */
    const NkUiDrawList *draw = flow_case_layout(which, 1280, 1600, &ui);
    memset(&places, -1, sizeof(places));
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &draw->cmd[i];
        for (int row = 0; row < ENHANCED_PLACE_ROWS; ++row) {
            NkUiId id = enhanced_place_row_id(row);
            bool value_box = cmd->element_id == nk_ui_child_id(id, 4u);
            if (cmd->kind == NK_UI_DRAW_TEXT && cmd->element_id == nk_ui_child_id(id, 2u)) {
                places.name[row][0] = cmd->bounds[0];
                places.name[row][1] = cmd->bounds[1];
            }
            for (int choice = 0; !value_box && row >= 2 && row < ENHANCED_PLACE_ROWS - 1 &&
                                 choice < ENHANCED_MAX_WORDS + 1; ++choice) {
                value_box = cmd->element_id == ENHANCED_TEST_CHOICE_ID(row - 2, choice);
            }
            if (!value_box ||
                (cmd->kind != NK_UI_DRAW_RECTANGLE && cmd->kind != NK_UI_DRAW_BORDER)) {
                continue;
            }
            if (places.box[row][0] < 0 || cmd->bounds[0] < places.box[row][0]) {
                places.box[row][0] = cmd->bounds[0];
            }
            if (cmd->bounds[2] > places.box[row][1]) places.box[row][1] = cmd->bounds[2];
            if (places.box[row][2] < 0 || cmd->bounds[1] < places.box[row][2]) {
                places.box[row][2] = cmd->bounds[1];
            }
        }
    }
    if (ui != NULL) nk_ui_destroy(ui);
    return places;
}

/* Review of #2644, D5: the controls of Settings > Enhanced keep the design system's target
   sizes. On every tab of the library's page and of a game's, at every text size, a row (the
   focus stop) is at least NK_UI_CONTROL_HEIGHT high and each of its value boxes at least
   NK_UI_CONTROL_HEIGHT_SMALL. Switches use a 26 px track inside the full row target.
   The window is the design width, where a layout unit is a pixel.
   A row draws its own box only while it has focus, so each row is measured focused. */
static void test_enhanced_target_sizes(void) {
    static const FlowCase pages[] = {FLOW_SETTINGS_ACE, FLOW_SETTINGS_ACE_TITLE};
    static const int text_sizes[] = {100, 125, 150};
    const int saved_tab = g_enhanced_tab;
    const NkUiId saved_focus = g_enhanced_focus_id;
    const int saved_text = g_flow_text_size_pct;
    memset(g_enhanced_value, 0, sizeof(g_enhanced_value));
    g_enhanced_mode_index = -1;
    for (size_t g = 0u; g < sizeof(pages) / sizeof(pages[0]); ++g) {
        for (size_t t = 0u; t < sizeof(text_sizes) / sizeof(text_sizes[0]); ++t) {
            for (int row = 0; row < ENHANCED_PLACE_ROWS; ++row) {
                const NkUiId id = enhanced_place_row_id(row);
                const char *name = row == 0 ? "Graphics preset" : row == 1 ? "Play mode"
                                   : row == ENHANCED_PLACE_ROWS - 1 ? "Frame pacing"
                                   : k_enhanced_parts[row - 2].name;
                NkUi *ui = NULL;
                const NkUiDrawList *draw;
                int row_height = -1;
                int box_height = -1;
                bool toggle = pages[g] == FLOW_SETTINGS_ACE && row >= 2 &&
                              row < ENHANCED_PLACE_ROWS - 1 &&
                              k_enhanced_words[row - 2].labels == k_enhanced_switch_labels;
                int min_box = toggle ? 26 : (int)NK_UI_CONTROL_HEIGHT_SMALL;
                char message[200];
                g_enhanced_tab = row < 2 ? 0
                                 : row == ENHANCED_PLACE_ROWS - 1 ? PLAYER_UI_ENHANCED_GROUP_MOTION
                                 : enhanced_tab_of(row - 2);
                g_enhanced_focus_id = id;
                g_flow_text_size_pct = text_sizes[t];
                draw = flow_case_layout(pages[g], 1280, 1600, &ui);
                for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
                    const NkUiDrawCmd *cmd = &draw->cmd[i];
                    int high = cmd->bounds[3] - cmd->bounds[1];
                    bool value_box = cmd->element_id == nk_ui_child_id(id, 4u);
                    if (cmd->kind != NK_UI_DRAW_RECTANGLE) continue;
                    if (cmd->element_id == id && (row_height < 0 || high < row_height)) {
                        row_height = high;
                    }
                    for (int choice = 0; !value_box && row >= 2 && row < ENHANCED_PLACE_ROWS - 1 &&
                                         choice < ENHANCED_MAX_WORDS + 1; ++choice) {
                        value_box = cmd->element_id == ENHANCED_TEST_CHOICE_ID(row - 2, choice);
                    }
                    if (value_box && (box_height < 0 || high < box_height)) box_height = high;
                }
                if (ui != NULL) nk_ui_destroy(ui);
                (void)snprintf(message, sizeof(message),
                               "page %d, %d%% text: the %s row is %d px high (at least %d) and "
                               "its smallest value box %d px (at least %d)",
                               (int)g, text_sizes[t], name, row_height,
                               (int)NK_UI_CONTROL_HEIGHT, box_height,
                               min_box);
                CHECK(row_height >= (int)NK_UI_CONTROL_HEIGHT && box_height >= min_box,
                      message);
            }
        }
    }
    g_enhanced_tab = saved_tab;
    g_enhanced_focus_id = saved_focus;
    g_flow_text_size_pct = saved_text;
}

/* Review of #2783: the font note's two buttons are full targets. At every text size each is at
   least NK_UI_CONTROL_HEIGHT (44 px) high: its box, which is also where the pointer hits it (a
   button's Clay element), measured from every command it draws. The window is the design
   width, where a layout unit is a pixel. */
static void test_font_note_target_sizes(void) {
    static const NkUiId buttons[] = {PLAYER_UI_ID_TITLE_FONT_NOTE_GET,
                                     PLAYER_UI_ID_TITLE_FONT_NOTE_HIDE};
    static const int text_sizes[] = {100, 125, 150};
    const int saved_text = g_flow_text_size_pct;
    for (size_t t = 0u; t < sizeof(text_sizes) / sizeof(text_sizes[0]); ++t) {
        NkUi *ui = NULL;
        const NkUiDrawList *draw;
        g_flow_text_size_pct = text_sizes[t];
        draw = flow_case_layout(FLOW_PAGE_TITLE_FONT_NOTE, 1280, 1600, &ui);
        for (size_t b = 0u; b < sizeof(buttons) / sizeof(buttons[0]); ++b) {
            int top = -1;
            int bottom = -1;
            char message[160];
            for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
                const NkUiDrawCmd *cmd = &draw->cmd[i];
                if (cmd->element_id != buttons[b]) continue;
                if (top < 0 || cmd->bounds[1] < top) top = cmd->bounds[1];
                if (bottom < 0 || cmd->bounds[3] > bottom) bottom = cmd->bounds[3];
            }
            (void)snprintf(message, sizeof(message),
                           "%d%% text: the font note's %s button is %d px high (at least %d)",
                           text_sizes[t], b == 0u ? "Get fonts from my PSP" : "Hide",
                           top < 0 ? -1 : bottom - top, (int)NK_UI_CONTROL_HEIGHT);
            CHECK(top >= 0 && bottom - top >= (int)NK_UI_CONTROL_HEIGHT, message);
        }
        if (ui != NULL) nk_ui_destroy(ui);
    }
    g_flow_text_size_pct = saved_text;
}

/* Draws `frames` more frames of a page in a window whose logical size `scale` gives, a
   quarter of a second apart on the caller's clock. */
static const NkUiDrawList *enhanced_more_frames(NkUi *ui, FlowCase which, const NkUiScale *scale,
                                                int frames, double *clock_s) {
    const NkUiDrawList *draw = NULL;
    g_flow_width = scale->logical_w;
    g_flow_height = scale->logical_h;
    for (int frame = 0; frame < frames; ++frame) {
        /* Time passes, so a fill that eases in (a focused tab's) is drawn. */
        *clock_s += 0.25;
        nk_ui_begin(ui, *clock_s);
        (void)draw_flow_case(ui, which);
        draw = nk_ui_end(ui);
    }
    g_flow_width = 1280.0f;
    g_flow_height = 800.0f;
    return draw;
}

/* Whether the focused control's own box (a row, a tab and Back each fill theirs while they
   have focus) is drawn whole: inside the window and cut by no scroll container. */
static bool enhanced_focus_box_is_whole(const NkUiDrawList *draw, NkUiId id, int width,
                                        int height, char *why, size_t cap) {
    int boxes = 0;
    (void)snprintf(why, cap, "no box drawn");
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &draw->cmd[i];
        if (cmd->kind != NK_UI_DRAW_RECTANGLE || cmd->element_id != id) continue;
        ++boxes;
        if (cmd->clip[0] != cmd->bounds[0] || cmd->clip[1] != cmd->bounds[1] ||
            cmd->clip[2] != cmd->bounds[2] || cmd->clip[3] != cmd->bounds[3] ||
            cmd->bounds[0] < 0 || cmd->bounds[1] < 0 || cmd->bounds[2] > width ||
            cmd->bounds[3] > height || cmd->bounds[3] <= cmd->bounds[1]) {
            (void)snprintf(why, cap, "box %d,%d to %d,%d, drawn %d,%d to %d,%d", cmd->bounds[0],
                           cmd->bounds[1], cmd->bounds[2], cmd->bounds[3], cmd->clip[0],
                           cmd->clip[1], cmd->clip[2], cmd->clip[3]);
            return false;
        }
    }
    return boxes > 0;
}

/* Audit 2026-11-17, F-af61f9a8: the room the page keeps for its lead is the lead's own lines.
   A game's title with an ellipsis of its own (common in Japanese titles) was taken for a cut
   at every line count, so the lead kept twelve lines and the list fell to two rows. */
static float enhanced_list_viewport(FlowCase which, int width, int height) {
    NkUi *ui = NULL;
    NkUiScrollState state;
    const NkUiDrawList *draw = flow_case_layout(which, width, height, &ui);
    float viewport = draw != NULL && ui != NULL &&
                             nk_ui_scroll_state(ui, ENHANCED_TEST_LIST_ID(g_enhanced_tab), &state)
                         ? state.viewport
                         : -1.0f;
    if (ui != NULL) nk_ui_destroy(ui);
    return viewport;
}

static void test_enhanced_title_with_an_ellipsis(void) {
    const int saved_tab = g_enhanced_tab;
    char message[200];
    float plain;
    float ellipsis;
    g_enhanced_tab = PLAYER_UI_ENHANCED_GROUP_PICTURE;
    g_enhanced_mode_index = -1;
    plain = enhanced_list_viewport(FLOW_SETTINGS_ACE_TITLE, 1280, 720);
    g_enhanced_title_name = "Test Game\xE2\x80\xA6 Two";
    ellipsis = enhanced_list_viewport(FLOW_SETTINGS_ACE_TITLE, 1280, 720);
    g_enhanced_title_name = NULL;
    (void)snprintf(message, sizeof(message),
                   "a game's title with an ellipsis of its own keeps the list's height "
                   "(%.0f px, against %.0f px for a plain title)", (double)ellipsis,
                   (double)plain);
    CHECK(plain > 0.0f && fabsf(ellipsis - plain) < 0.5f, message);
    g_enhanced_tab = saved_tab;
}

/* Audit 2026-11-17, F-a919f78f: a game saved as Ace whose package has gone shows Ace, which
   its three modes do not list. The arrows step from where Ace sits, after Enhanced, as the
   select button does: Right is Library, Left is Enhanced. Right stepped from Library. */
static void test_enhanced_stale_ace_steps_from_ace(void) {
    PlayerUiAction step;
    g_enhanced_mode_index = PLAYER_PLAY_ACE;
    g_enhanced_mode_count = 3;
    step = enhanced_send(FLOW_SETTINGS_ACE_TITLE, PLAYER_UI_ID_SETTINGS_ACE_MODE, NK_UI_EV_NAV,
                         NK_UI_DIR_RIGHT);
    CHECK(settings_op_is(step, PLAYER_UI_SETTINGS_SET_PLAY_MODE) && step.choice_index == 0,
          "Right on a saved Ace with no package sets Library, the mode after Ace");
    step = enhanced_send(FLOW_SETTINGS_ACE_TITLE, PLAYER_UI_ID_SETTINGS_ACE_MODE, NK_UI_EV_NAV,
                         NK_UI_DIR_LEFT);
    CHECK(settings_op_is(step, PLAYER_UI_SETTINGS_SET_PLAY_MODE) && step.choice_index == 2,
          "Left on a saved Ace with no package sets Enhanced, the mode before Ace");
    g_enhanced_mode_count = 0;
    g_enhanced_mode_index = -1;
}

static void test_enhanced_load_choices_without_ace(void) {
    const NkUiId row = PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_LOAD);
    const int saved_tab = g_enhanced_tab;
    g_enhanced_tab = PLAYER_UI_ENHANCED_GROUP_ADVANCED;
    g_enhanced_mode_index = PLAYER_PLAY_ENHANCED;
    g_enhanced_mode_count = 3;

    PlayerUiAction step = enhanced_send(FLOW_SETTINGS_ACE_TITLE, row, NK_UI_EV_NAV,
                                        NK_UI_DIR_RIGHT);
    CHECK(settings_op_is(step, PLAYER_UI_SETTINGS_SET_ENHANCED_PART) &&
              step.choice_index == AUTO_LOAD_CHOICE,
          "a title in Enhanced can choose Automatic without a package");

    g_enhanced_value[PLAYER_PART_LOAD] = k_enhanced_load_labels[AUTO_LOAD_CHOICE];
    step = enhanced_send(FLOW_SETTINGS_ACE_TITLE, row, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
    CHECK(settings_op_is(step, PLAYER_UI_SETTINGS_SET_ENHANCED_PART) &&
              step.choice_index == LOAD_OFF_CHOICE,
          "Right skips the Ace waits choice on a title in Enhanced");

    g_enhanced_value[PLAYER_PART_LOAD] = k_enhanced_load_labels[LOAD_OFF_CHOICE];
    step = enhanced_send(FLOW_SETTINGS_ACE_TITLE, row, NK_UI_EV_NAV, NK_UI_DIR_LEFT);
    CHECK(settings_op_is(step, PLAYER_UI_SETTINGS_SET_ENHANCED_PART) &&
              step.choice_index == AUTO_LOAD_CHOICE,
          "Left skips the Ace waits choice on a title in Enhanced");

    g_enhanced_value[PLAYER_PART_LOAD] = k_enhanced_load_labels[ACE_WAITS_CHOICE];
    g_enhanced_mode_index = PLAYER_PLAY_ACE;
    step = enhanced_send(FLOW_SETTINGS_ACE_TITLE, row, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
    CHECK(settings_op_is(step, PLAYER_UI_SETTINGS_SET_ENHANCED_PART) &&
              step.choice_index == LOAD_OFF_CHOICE,
          "a saved Ace waits choice remains editable after its package is unavailable");

    g_enhanced_value[PLAYER_PART_LOAD] = NULL;
    g_enhanced_mode_count = 0;
    g_enhanced_mode_index = -1;
    g_enhanced_tab = saved_tab;
}

/* Main's #2686 gave an activation to the control focused when it was pressed
   (test_activation_belongs_to_its_focus in test_nk_ui_core.c): an Enter just before a held
   Down repeats, both in one frame's queue, is not the next control's. On Settings > Enhanced
   the row that had the focus takes it, a pinned row and a part's row alike, and Down still
   moves on. A row that asked for its press only while focused dropped it: focus had moved, and
   the row under it is not the press's target either. */
static void test_enhanced_row_takes_the_press_made_on_it(void) {
    static const struct {
        NkUiId id;
        PlayerUiSettingsOp op;
        const char *what;
    } rows[] = {
        {PLAYER_UI_ID_SETTINGS_PRESET, PLAYER_UI_SETTINGS_CYCLE_PRESET,
         "Enter then Down in one frame on Graphics preset takes its next value"},
        {PLAYER_UI_ID_SETTINGS_ACE_MODE, PLAYER_UI_SETTINGS_CYCLE_PLAY_MODE,
         "Enter then Down in one frame on Play mode takes its next mode"},
        {PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_FILTERING),
         PLAYER_UI_SETTINGS_CYCLE_ENHANCED_PART,
         "Enter then Down in one frame on Texture filtering takes its next value"},
    };
    const int saved_tab = g_enhanced_tab;
    g_enhanced_mode_index = -1;
    g_enhanced_tab = PLAYER_UI_ENHANCED_GROUP_PICTURE;
    for (size_t i = 0u; i < sizeof(rows) / sizeof(rows[0]); ++i) {
        NkUiConfig config;
        NkUiTextBackend text = screen_test_text_backend();
        NkUiViewport viewport = launcher_viewport(1280, 1600, 1.0f);
        NkUiScale scale = nk_ui_scale_for_viewport(&viewport);
        NkUiEvent event;
        NkUi *ui;
        PlayerUiAction alone = {PLAYER_UI_ACTION_NONE, PLAYER_UI_PRIMARY_NONE, 0u, -1};
        PlayerUiAction result = alone;
        NkUiId focus_after = 0u;
        memset(&config, 0, sizeof(config));
        config.host = NK_UI_HOST_LAUNCHER;
        config.text = &text;
        ui = screen_ui_create(&config);
        CHECK(ui != NULL, "create the Settings > Enhanced press context");
        if (ui == NULL) continue;
        nk_ui_set_viewport(ui, &viewport);
        g_flow_width = scale.logical_w;
        g_flow_height = scale.logical_h;
        for (int frame = 0; frame < 2; ++frame) {
            nk_ui_begin(ui, 0.0);
            (void)draw_flow_case(ui, FLOW_SETTINGS_ACE);
            (void)nk_ui_end(ui);
            if (frame == 0) nk_ui_focus(ui, rows[i].id);
        }
        /* The press alone, with the row focused: what the row does with it. */
        memset(&event, 0, sizeof(event));
        event.type = NK_UI_EV_ACTIVATE;
        event.down = true;
        nk_ui_push_event(ui, &event);
        nk_ui_begin(ui, 0.0);
        alone = draw_flow_case(ui, FLOW_SETTINGS_ACE);
        (void)nk_ui_end(ui);
        CHECK(settings_op_is(alone, rows[i].op) && nk_ui_focused(ui) == rows[i].id,
              "Enter on the focused row is its own, and focus stays");
        /* The same press, then a held Down's repeat, before the next frame. */
        nk_ui_push_event(ui, &event);
        memset(&event, 0, sizeof(event));
        event.type = NK_UI_EV_NAV;
        event.dir = NK_UI_DIR_DOWN;
        event.down = true;
        event.repeat = true;
        nk_ui_push_event(ui, &event);
        nk_ui_begin(ui, 0.0);
        result = draw_flow_case(ui, FLOW_SETTINGS_ACE);
        (void)nk_ui_end(ui);
        focus_after = nk_ui_focused(ui);
        CHECK(settings_op_is(result, rows[i].op) && result.title_index == alone.title_index,
              rows[i].what);
        CHECK(focus_after != 0u && focus_after != rows[i].id,
              "and the Down after it still moves focus to the next stop");
        g_flow_width = 1280.0f;
        g_flow_height = 800.0f;
        nk_ui_destroy(ui);
    }
    g_enhanced_tab = saved_tab;
}

/* Audit 2026-11-17, F-48d858cb: Frame pacing is one value for every game. On a game's page,
   whose lead says "For <game> alone", its panel says so, as a part's says "This game". */
static void test_enhanced_pacing_says_all_games(void) {
    static char dump[CASE_DUMP_CAP];
    const int saved_tab = g_enhanced_tab;
    const NkUiId saved_focus = g_enhanced_focus_id;
    g_enhanced_mode_index = -1;
    g_enhanced_tab = PLAYER_UI_ENHANCED_GROUP_MOTION;
    g_enhanced_focus_id = PLAYER_UI_ID_SETTINGS_PACING;
    CHECK(dump_flow_case_sized(FLOW_SETTINGS_ACE_TITLE, 1280, 720, dump, sizeof(dump)) &&
              strstr(dump, "\"ALL GAMES\"") != NULL,
          "on a game's page the Frame pacing panel says it is for all games");
    CHECK(dump_flow_case_sized(FLOW_SETTINGS_ACE, 1280, 720, dump, sizeof(dump)) &&
              strstr(dump, "\"ALL GAMES\"") == NULL,
          "the library's page, every row of which is for all games, has no such tag");
    g_enhanced_tab = saved_tab;
    g_enhanced_focus_id = saved_focus;
}

/* Audit 2026-11-17, F-34e88423: the list keeps its padding around a row only as focus enters
   it. With a row focused (a click on a value focuses its row), the mouse wheel scrolls the
   list on, and it stays there: the page pulled it back to the focused row every frame. */
static void test_enhanced_wheel_scrolls_past_the_focused_row(void) {
    const int saved_tab = g_enhanced_tab;
    const NkUiId saved_focus = g_enhanced_focus_id;
    const NkUiId row = PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_FILTERING);
    NkUiViewport viewport = launcher_viewport(1280, 720, 1.0f);
    NkUiScale scale;
    NkUiScrollState state;
    NkUi *ui = NULL;
    const NkUiDrawList *draw;
    double clock_s = 0.0;
    float x = -1.0f;
    float y = -1.0f;
    float scrolled = -1.0f;
    float later = -1.0f;
    char message[200];
    g_enhanced_mode_index = -1;
    g_enhanced_tab = PLAYER_UI_ENHANCED_GROUP_PICTURE;
    g_enhanced_focus_id = row;
    viewport.text_size_pct = g_flow_text_size_pct;
    scale = nk_ui_scale_for_viewport(&viewport);
    draw = flow_case_layout(FLOW_SETTINGS_ACE, 1280, 720, &ui);
    if (ui != NULL) draw = enhanced_more_frames(ui, FLOW_SETTINGS_ACE, &scale, 4, &clock_s);
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &draw->cmd[i];
        if (cmd->kind != NK_UI_DRAW_RECTANGLE || cmd->element_id != row) continue;
        x = (float)(cmd->bounds[0] + cmd->bounds[2]) * 0.5f / scale.density;
        y = (float)(cmd->bounds[1] + cmd->bounds[3]) * 0.5f / scale.density;
        break;
    }
    CHECK(ui != NULL && nk_ui_focused(ui) == row && x > 0.0f &&
              nk_ui_scroll_state(ui, ENHANCED_TEST_LIST_ID(g_enhanced_tab), &state) &&
              state.max_offset > 0.0f && state.offset < 0.5f,
          "the Picture list at 1280 x 720 scrolls, at its top, with its first row focused");
    for (int notch = 0; ui != NULL && notch < 2; ++notch) {
        NkUiEvent wheel;
        memset(&wheel, 0, sizeof(wheel));
        wheel.type = NK_UI_EV_WHEEL;
        wheel.x = x;
        wheel.y = y;
        wheel.dir = NK_UI_DIR_DOWN;
        wheel.down = true;
        nk_ui_push_event(ui, &wheel);
        (void)enhanced_more_frames(ui, FLOW_SETTINGS_ACE, &scale, 1, &clock_s);
    }
    if (ui != NULL && nk_ui_scroll_state(ui, ENHANCED_TEST_LIST_ID(g_enhanced_tab), &state)) {
        scrolled = state.offset;
    }
    if (ui != NULL) (void)enhanced_more_frames(ui, FLOW_SETTINGS_ACE, &scale, 4, &clock_s);
    if (ui != NULL && nk_ui_scroll_state(ui, ENHANCED_TEST_LIST_ID(g_enhanced_tab), &state)) {
        later = state.offset;
    }
    (void)snprintf(message, sizeof(message),
                   "two wheel notches over the list scroll it on and it stays (offset %.1f, "
                   "then %.1f), its first row still focused", (double)scrolled, (double)later);
    CHECK(scrolled > 0.5f && fabsf(later - scrolled) < 0.5f && ui != NULL &&
              nk_ui_focused(ui) == row,
          message);
    if (ui != NULL) nk_ui_destroy(ui);
    g_enhanced_tab = saved_tab;
    g_enhanced_focus_id = saved_focus;
}

/* Settings > Enhanced's detail panel under stress (#2643, follow-up to #2644): a value that is
   one long word (a texture pack folder's name), a long value of many words, a long option
   name with a long compound word in it, and a description far taller than any panel. */
#define ENHANCED_PANEL_ONE_WORD                                                                  \
    "ULUS10000_Remastered_HD_Texture_Pack_v2.1_final_with_widescreen_HUD_and_supersampled_fonts"
#define ENHANCED_PANEL_LAST_WORDS "and this is the last line of the panel."
/* The thumb beside the panel's column while it scrolls (scr_settings.c). */
#define ENHANCED_TEST_DETAIL_THUMB_ID \
    nk_ui_child_id(NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x000B02u), 2u)
enum { ENHANCED_PANEL_CASES = 4 };
typedef struct {
    const char *name;
    FlowCase page;
    NkUiId focus;
    const char *whole; /* text the panel shows whole, spaces aside; NULL for none */
    bool scrolls;      /* taller than the panel in every window */
} EnhancedPanelCase;
static const EnhancedPanelCase k_enhanced_panel_cases[ENHANCED_PANEL_CASES] = {
    {"oneword", FLOW_SETTINGS_ACE_TITLE, PLAYER_UI_ID_SETTINGS_TEXPACK_CHOOSE,
     ENHANCED_PANEL_ONE_WORD " \xC2\xB7 2 textures", false},
    {"multiword", FLOW_SETTINGS_ACE, PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_FILTERING),
     "16x anisotropic filtering with trilinear mipmaps on every surface the game draws, near "
     "and far, at any angle", false},
    {"title", FLOW_SETTINGS_ACE, PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_FILTERING),
     "Texture filtering for surfaces seen at a steep angle "
     "(Texturfilterungsqualit\xC3\xA4tsstufenauswahlmen\xC3\xBC)", false},
    {"manylines", FLOW_SETTINGS_ACE, PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_FILTERING), NULL,
     true},
};
static const char k_enhanced_panel_long_sentence[] =
    "Sharper textures on surfaces seen at an angle, such as roads, floors and walls that run "
    "away from the camera. The game asks for one filter and this part draws with a better one "
    "in its place, so nothing the game decides changes, only how a texture looks at a "
    "distance. It costs a little graphics work on every frame, more at a higher resolution, "
    "and nothing at all while the game shows no 3D scene. Some games draw their menus with "
    "the same textures as their worlds, and those menus look a little softer or sharper too. "
    "A game that draws text into a texture keeps that text as it was. If a surface flickers "
    "where it did not before, choose a lower level or turn the part off for that game alone "
    "on its own page, and the library keeps its own choice for every other game. This sentence "
    "is long on purpose, to be taller than the panel in every window, " ENHANCED_PANEL_LAST_WORDS;

/* Sets the fixture for one stress case (or back to the plain fixture with which < 0). */
static void enhanced_panel_case_set(int which) {
    g_enhanced_texpack_value = which == 0 ? k_enhanced_panel_cases[0].whole : NULL;
    g_enhanced_value[PLAYER_PART_FILTERING] = which == 1 ? k_enhanced_panel_cases[1].whole : NULL;
    g_enhanced_name[PLAYER_PART_FILTERING] = which == 2 ? k_enhanced_panel_cases[2].whole : NULL;
    g_enhanced_sentence[PLAYER_PART_FILTERING] =
        which == 3 ? k_enhanced_panel_long_sentence : NULL;
    g_enhanced_tab = PLAYER_UI_ENHANCED_GROUP_PICTURE;
    g_enhanced_focus_id = which >= 0 ? k_enhanced_panel_cases[which].focus : 0u;
    g_enhanced_mode_index = -1;
}

/* A page of the case laid out in a launcher window at a UI scale and text size, focus on the
   case's row, a few frames on so that the row is in view. The caller destroys *out_ui. */
static const NkUiDrawList *enhanced_panel_layout(int which, int width, int height,
                                                 float display_scale, int text_size_pct,
                                                 NkUi **out_ui, NkUiScale *out_scale,
                                                 double *clock_s) {
    NkUiConfig config;
    NkUiTextBackend text = screen_test_text_backend();
    NkUiViewport viewport = launcher_viewport(width, height, display_scale);
    NkUi *ui;
    viewport.text_size_pct = text_size_pct;
    *out_scale = nk_ui_scale_for_viewport(&viewport);
    text.measure = screen_test_wide_measure;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    *out_ui = ui;
    if (ui == NULL) return NULL;
    nk_ui_set_viewport(ui, &viewport);
    g_flow_text_size_pct = text_size_pct;
    (void)enhanced_more_frames(ui, k_enhanced_panel_cases[which].page, out_scale, 1, clock_s);
    nk_ui_focus(ui, k_enhanced_panel_cases[which].focus);
    return enhanced_more_frames(ui, k_enhanced_panel_cases[which].page, out_scale, 4, clock_s);
}

static const NkUiDrawCmd *enhanced_box_command(const NkUiDrawList *draw, NkUiId id) {
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
        if (draw->cmd[i].kind == NK_UI_DRAW_RECTANGLE && draw->cmd[i].element_id == id) {
            return &draw->cmd[i];
        }
    }
    return NULL;
}

/* Whether every text run drawn on the panel lies in its content box, the panel inside its
   padding (NK_UI_SPACE_4): whole across, as nothing is cut there, and, of what its scroll
   container leaves showing, whole down. Appends the runs drawn whole to `seen` (spaces left
   out) in reading order: with the panel scrolled `offset` px (device), a run is taken only
   below what *read_to (device px down the panel's content) has taken. Says in `why` what
   failed. */
static bool enhanced_panel_runs_inside(const NkUiDrawList *draw, float density, float offset,
                                       float *read_to, char *seen, size_t seen_cap, char *why,
                                       size_t why_cap) {
    const NkUiDrawCmd *panel = enhanced_box_command(draw, PLAYER_UI_ID_ENHANCED_DETAIL);
    int inset;
    int box[4];
    size_t used = strlen(seen);
    int runs = 0;
    if (panel == NULL) {
        (void)snprintf(why, why_cap, "no panel drawn");
        return false;
    }
    inset = (int)floorf(NK_UI_SPACE_4 * density) - 1;
    box[0] = panel->bounds[0] + inset;
    box[1] = panel->bounds[1] + inset;
    box[2] = panel->bounds[2] - inset;
    box[3] = panel->bounds[3] - inset;
    for (uint32_t i = 0u; i < draw->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &draw->cmd[i];
        const NkUiTextRun *run = cmd->kind == NK_UI_DRAW_TEXT
                                     ? (const NkUiTextRun *)cmd->custom : NULL;
        int top = cmd->bounds[1] > cmd->clip[1] ? cmd->bounds[1] : cmd->clip[1];
        int bottom = cmd->bounds[3] < cmd->clip[3] ? cmd->bounds[3] : cmd->clip[3];
        if (run == NULL || run->text == NULL || run->length == 0u || bottom <= top) continue;
        /* A run on the panel: one that starts inside it, across and down. */
        if (cmd->bounds[0] < panel->bounds[0] || cmd->bounds[0] >= panel->bounds[2] ||
            bottom <= panel->bounds[1] || top >= panel->bounds[3]) {
            continue;
        }
        ++runs;
        if (cmd->bounds[0] < box[0] || cmd->bounds[2] > box[2] || top < box[1] ||
            bottom > box[3]) {
            (void)snprintf(why, why_cap,
                           "the run \"%.*s\" is drawn at %d,%d to %d,%d (shown %d to %d), the "
                           "panel's content box is %d,%d to %d,%d",
                           (int)(run->length > 60u ? 60u : run->length), run->text,
                           cmd->bounds[0], cmd->bounds[1], cmd->bounds[2], cmd->bounds[3], top,
                           bottom, box[0], box[1], box[2], box[3]);
            return false;
        }
        if (top == cmd->bounds[1] && bottom == cmd->bounds[3] &&
            (float)cmd->bounds[1] + offset >= *read_to - 1.0f) {
            *read_to = (float)cmd->bounds[3] + offset;
            for (size_t c = 0u; c < run->length && used + 1u < seen_cap; ++c) {
                if (run->text[c] != ' ' && run->text[c] != '\n') seen[used++] = run->text[c];
            }
            seen[used] = '\0';
        }
    }
    if (runs == 0) {
        (void)snprintf(why, why_cap, "no text drawn on the panel");
        return false;
    }
    return true;
}

/* `text` with its spaces left out, as enhanced_panel_runs_inside collects what it saw. */
static void enhanced_squeeze(const char *text, char *out, size_t cap) {
    size_t used = 0u;
    for (; text != NULL && *text != '\0' && used + 1u < cap; ++text) {
        if (*text != ' ') out[used++] = *text;
    }
    out[used] = '\0';
}

static void enhanced_push(NkUi *ui, NkUiEventType type, NkUiNavDir dir, float x, float y) {
    NkUiEvent event;
    memset(&event, 0, sizeof(event));
    event.type = type;
    event.dir = dir;
    event.x = x;
    event.y = y;
    event.down = true;
    nk_ui_push_event(ui, &event);
}

/* The panel's text stays inside it, whatever it says, and the panel stays beside the list:
   its words wrap, a word wider than the panel breaks across lines, and what is taller than
   the list box scrolls inside the panel, with a thumb, to its last line by Page Down (the
   pad's triggers) and the wheel. In windows of 1280 x 720, 960 x 540, 1366 x 705 and
   1920 x 1080 at 100% and 150% UI scale, at every text size. Failing before: the one-word
   value ran out of the panel's right side, and long text made the panel taller than the list
   box, pushing Back off the page. */
/* How many of the active tab's part rows Settings > Enhanced shows whole, by their names drawn
   in the list, and whether its card scrolls, in a window of this size. Rows are counted from
   the tab's first: a row shown after one that is not breaks the count (-1). */
static int enhanced_rows_shown(FlowCase which, int width, int height, bool *card_scrolls) {
    NkUi *ui = NULL;
    NkUiScrollState state;
    const NkUiDrawList *draw = flow_case_layout(which, width, height, &ui);
    int shown = 0;
    bool gap = false;
    *card_scrolls = true;
    if (draw != NULL && ui != NULL) {
        *card_scrolls = nk_ui_scroll_state(ui, FLOW_ID_CARD, &state) && state.max_offset > 0.0f;
        for (int i = 0; i < PLAYER_PART_COUNT; ++i) {
            const NkUiId name = nk_ui_child_id(
                PLAYER_UI_ID_ENHANCED_PART(k_enhanced_layout_fixture[i].part), 2u);
            bool whole = false;
            if ((int)k_enhanced_layout_fixture[i].group != g_enhanced_tab) continue;
            for (uint32_t c = 0u; c < draw->ncmd && !whole; ++c) {
                const NkUiDrawCmd *cmd = &draw->cmd[c];
                whole = cmd->kind == NK_UI_DRAW_TEXT && cmd->element_id == name &&
                        command_shows(cmd) && cmd->clip[1] <= cmd->bounds[1] &&
                        cmd->clip[3] >= cmd->bounds[3];
            }
            if (whole && gap) shown = -1;
            if (whole && shown >= 0) ++shown;
            if (!whole) gap = true;
        }
    }
    if (ui != NULL) nk_ui_destroy(ui);
    return shown;
}

/* Settings > Enhanced keeps its list to the room the card has between the bars (audit
   2026-11-17, F-5100c635): in the smallest window and the design one, at every text size, the
   card does not scroll and the Picture tab shows as many whole rows as that room holds. */
static void test_enhanced_page_fills_its_room(void) {
    static const struct { FlowCase which; int w; int h; int text; int rows; } views[] = {
        {FLOW_SETTINGS_ACE, 960, 540, 100, 3},        {FLOW_SETTINGS_ACE, 960, 540, 125, 3},
        {FLOW_SETTINGS_ACE, 960, 540, 150, 2},        {FLOW_SETTINGS_ACE, 1280, 720, 100, 3},
        {FLOW_SETTINGS_ACE, 1280, 720, 125, 3},       {FLOW_SETTINGS_ACE, 1280, 720, 150, 2},
        {FLOW_SETTINGS_ACE_TITLE, 960, 540, 100, 4},  {FLOW_SETTINGS_ACE_TITLE, 960, 540, 125, 3},
        {FLOW_SETTINGS_ACE_TITLE, 960, 540, 150, 2},  {FLOW_SETTINGS_ACE_TITLE, 1280, 720, 100, 4},
        {FLOW_SETTINGS_ACE_TITLE, 1280, 720, 125, 3}, {FLOW_SETTINGS_ACE_TITLE, 1280, 720, 150, 2}
    };
    const int saved_tab = g_enhanced_tab;
    const NkUiId saved_focus = g_enhanced_focus_id;
    const int saved_text = g_flow_text_size_pct;
    g_enhanced_tab = PLAYER_UI_ENHANCED_GROUP_PICTURE;
    g_enhanced_focus_id = 0u;
    for (size_t v = 0u; v < sizeof(views) / sizeof(views[0]); ++v) {
        bool card_scrolls = true;
        int rows;
        char message[200];
        g_flow_text_size_pct = views[v].text;
        rows = enhanced_rows_shown(views[v].which, views[v].w, views[v].h, &card_scrolls);
        (void)snprintf(message, sizeof(message),
                       "Settings > Enhanced (%s) at %d x %d, %d%% text: the card does not scroll "
                       "and the list shows %d whole rows (shows %d)",
                       views[v].which == FLOW_SETTINGS_ACE_TITLE ? "a game" : "library",
                       views[v].w, views[v].h, views[v].text, views[v].rows, rows);
        CHECK(!card_scrolls && rows == views[v].rows, message);
    }
    g_enhanced_tab = saved_tab;
    g_enhanced_focus_id = saved_focus;
    g_flow_text_size_pct = saved_text;
}

/* A part with more values than the page has value boxes for (eight a row, audit 2026-11-17,
   F-83b5399d) still has its row: it shows "< value >" and steps through every value, the
   ninth included, rather than leaving the page and the focus walk. */
static void test_enhanced_row_with_nine_values(void) {
    static const char *const nine[] = {"Step 1", "Step 2", "Step 3", "Step 4", "Step 5",
                                       "Step 6", "Step 7", "Step 8", "Step 9"};
    const int part = PLAYER_PART_TEXSCALE;
    const NkUiId row = PLAYER_UI_ID_ENHANCED_PART(part);
    const int saved_tab = g_enhanced_tab;
    const NkUiId saved_focus = g_enhanced_focus_id;
    char dump[CASE_DUMP_CAP];
    PlayerUiAction step;
    g_enhanced_tab = PLAYER_UI_ENHANCED_GROUP_PICTURE;
    g_enhanced_focus_id = 0u;
    g_enhanced_value[part] = "2x"; /* the fixture's first word: the row marks its first value */
    g_enhanced_labels[part] = nine;
    g_enhanced_label_count[part] = (int)(sizeof(nine) / sizeof(nine[0]));
    step = enhanced_send(FLOW_SETTINGS_ACE, row, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
    CHECK(settings_op_is(step, PLAYER_UI_SETTINGS_SET_ENHANCED_PART) &&
              step.title_index == (size_t)part && step.choice_index == 1,
          "a row with nine values is in the walk: Right on it chooses its second value");
    step = enhanced_send(FLOW_SETTINGS_ACE, row, NK_UI_EV_NAV, NK_UI_DIR_LEFT);
    CHECK(settings_op_is(step, PLAYER_UI_SETTINGS_SET_ENHANCED_PART) &&
              step.title_index == (size_t)part && step.choice_index == 8,
          "Left on a row with nine values goes round to its ninth");
    CHECK(dump_flow_case_sized(FLOW_SETTINGS_ACE, 1600, 1200, dump, sizeof(dump)) &&
              strstr(dump, "\"Step 1\"") != NULL && strstr(dump, "\"Step 2\"") == NULL,
          "a row with nine values shows its value as \"< value >\", not as nine boxes");
    g_enhanced_labels[part] = NULL;
    g_enhanced_label_count[part] = 0;
    g_enhanced_value[part] = NULL;
    g_enhanced_tab = saved_tab;
    g_enhanced_focus_id = saved_focus;
}

static void test_enhanced_panel_fits_its_content(void) {
    static const struct { int w; int h; float scale; } windows[] = {
        {1280, 720, 1.0f}, {960, 540, 1.0f}, {1366, 705, 1.0f}, {1920, 1080, 1.0f},
        {1920, 1080, 1.5f}
    };
    static const int text_sizes[] = {100, 125, 150};
    const int saved_tab = g_enhanced_tab;
    const NkUiId saved_focus = g_enhanced_focus_id;
    const int saved_text = g_flow_text_size_pct;
    for (int which = 0; which < ENHANCED_PANEL_CASES; ++which) {
        const EnhancedPanelCase *test = &k_enhanced_panel_cases[which];
        enhanced_panel_case_set(which);
        for (size_t w = 0u; w < sizeof(windows) / sizeof(windows[0]); ++w) {
            for (size_t t = 0u; t < sizeof(text_sizes) / sizeof(text_sizes[0]); ++t) {
                NkUi *ui = NULL;
                NkUiScale scale;
                NkUiScrollState state;
                double clock_s = 0.0;
                const NkUiDrawList *draw = enhanced_panel_layout(
                    which, windows[w].w, windows[w].h, windows[w].scale, text_sizes[t], &ui,
                    &scale, &clock_s);
                const NkUiDrawCmd *panel = enhanced_box_command(draw, PLAYER_UI_ID_ENHANCED_DETAIL);
                const NkUiDrawCmd *left = enhanced_box_command(draw, ENHANCED_TEST_LEFT_ID);
                char where[96];
                char message[600];
                char why[300] = "";
                char seen[2048] = "";
                char want[512];
                float read_to = 0.0f;
                bool scrolls;
                bool inside;
                (void)snprintf(where, sizeof(where), "%s, %dx%d at %.0f%% scale, %d%% text",
                               test->name, windows[w].w, windows[w].h,
                               (double)(windows[w].scale * 100.0f), text_sizes[t]);
                (void)snprintf(message, sizeof(message), "%s: the panel and the list box are drawn",
                               where);
                CHECK(ui != NULL && nk_ui_focused(ui) == test->focus && panel != NULL &&
                          left != NULL,
                      message);
                if (ui == NULL || panel == NULL || left == NULL) {
                    if (ui != NULL) nk_ui_destroy(ui);
                    continue;
                }
                (void)snprintf(message, sizeof(message),
                               "%s: the panel (%d to %d down) is no taller than the list box "
                               "beside it (%d to %d)",
                               where, panel->bounds[1], panel->bounds[3], left->bounds[1],
                               left->bounds[3]);
                CHECK(panel->bounds[1] >= left->bounds[1] - 1 &&
                          panel->bounds[3] <= left->bounds[3] + 1,
                      message);
                inside = enhanced_panel_runs_inside(draw, scale.density, 0.0f, &read_to, seen,
                                                    sizeof(seen), why, sizeof(why));
                (void)snprintf(message, sizeof(message), "%s: %s", where, why);
                CHECK(inside, message);
                scrolls = nk_ui_scroll_state(ui, PLAYER_UI_ID_ENHANCED_DETAIL_BODY, &state) &&
                          state.max_offset > 0.5f;
                if (test->scrolls) {
                    (void)snprintf(message, sizeof(message),
                                   "%s: text taller than the panel scrolls in it", where);
                    CHECK(scrolls, message);
                }
                if (scrolls) {
                    (void)snprintf(message, sizeof(message),
                                   "%s: the panel shows a thumb while it scrolls", where);
                    CHECK(enhanced_box_command(draw, ENHANCED_TEST_DETAIL_THUMB_ID) != NULL,
                          message);
                    /* Page Down to the end: each step a panel less a line, so it gets there. */
                    for (int step = 0; step < 40 && state.offset < state.max_offset - 0.5f;
                         ++step) {
                        enhanced_push(ui, NK_UI_EV_PAGE, NK_UI_DIR_RIGHT, 0.0f, 0.0f);
                        draw = enhanced_more_frames(ui, test->page, &scale, 1, &clock_s);
                        if (!nk_ui_scroll_state(ui, PLAYER_UI_ID_ENHANCED_DETAIL_BODY, &state)) {
                            break;
                        }
                        inside = enhanced_panel_runs_inside(
                            draw, scale.density, state.offset * scale.density, &read_to, seen,
                            sizeof(seen), why, sizeof(why));
                        (void)snprintf(message, sizeof(message), "%s, scrolled to %.0f: %s",
                                       where, (double)state.offset, why);
                        CHECK(inside, message);
                    }
                    (void)snprintf(message, sizeof(message),
                                   "%s: Page Down scrolls the panel to its end (%.1f of %.1f), "
                                   "the row keeping focus",
                                   where, (double)state.offset, (double)state.max_offset);
                    CHECK(state.max_offset > 0.5f &&
                              fabsf(state.offset - state.max_offset) < 0.5f &&
                              nk_ui_focused(ui) == test->focus,
                          message);
                }
                if (test->whole != NULL) {
                    enhanced_squeeze(test->whole, want, sizeof(want));
                    (void)snprintf(message, sizeof(message),
                                   "%s: the panel shows \"%s\" whole, on lines drawn whole", where,
                                   test->whole);
                    CHECK(strstr(seen, want) != NULL, message);
                }
                if (test->scrolls) {
                    enhanced_squeeze(ENHANCED_PANEL_LAST_WORDS, want, sizeof(want));
                    (void)snprintf(message, sizeof(message),
                                   "%s: scrolled to its end, the panel shows its last line whole",
                                   where);
                    CHECK(strstr(seen, want) != NULL, message);
                }
                nk_ui_destroy(ui);
            }
        }
    }
    {
        /* The wheel over the panel scrolls it, and a new option's text starts at its top. */
        NkUi *ui = NULL;
        NkUiScale scale;
        NkUiScrollState state;
        double clock_s = 0.0;
        const NkUiDrawList *draw;
        const NkUiDrawCmd *panel;
        float wheeled = -1.0f;
        float after_move = -1.0f;
        enhanced_panel_case_set(3);
        g_enhanced_sentence[PLAYER_PART_WIDE] = k_enhanced_panel_long_sentence;
        draw = enhanced_panel_layout(3, 1280, 720, 1.0f, 100, &ui, &scale, &clock_s);
        panel = enhanced_box_command(draw, PLAYER_UI_ID_ENHANCED_DETAIL);
        if (ui != NULL && panel != NULL) {
            float x = (float)(panel->bounds[0] + panel->bounds[2]) * 0.5f / scale.density;
            float y = (float)(panel->bounds[1] + panel->bounds[3]) * 0.5f / scale.density;
            enhanced_push(ui, NK_UI_EV_WHEEL, NK_UI_DIR_DOWN, x, y);
            (void)enhanced_more_frames(ui, FLOW_SETTINGS_ACE, &scale, 2, &clock_s);
            if (nk_ui_scroll_state(ui, PLAYER_UI_ID_ENHANCED_DETAIL_BODY, &state)) {
                wheeled = state.offset;
            }
            enhanced_push(ui, NK_UI_EV_NAV, NK_UI_DIR_DOWN, 0.0f, 0.0f);
            (void)enhanced_more_frames(ui, FLOW_SETTINGS_ACE, &scale, 2, &clock_s);
            if (nk_ui_scroll_state(ui, PLAYER_UI_ID_ENHANCED_DETAIL_BODY, &state)) {
                after_move = state.offset;
            }
        }
        CHECK(wheeled > 0.5f,
              "a wheel notch over the panel scrolls the long description in it");
        CHECK(after_move >= 0.0f && after_move < 0.5f && ui != NULL &&
                  nk_ui_focused(ui) != PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_FILTERING),
              "Down to the next option shows its text from the top");
        if (ui != NULL) nk_ui_destroy(ui);
    }
    g_enhanced_sentence[PLAYER_PART_WIDE] = NULL;
    enhanced_panel_case_set(-1);
    g_enhanced_tab = saved_tab;
    g_enhanced_focus_id = saved_focus;
    g_flow_text_size_pct = saved_text;
}

/* Review of #2644, N1: Up and Down alone walk Settings > Enhanced at every text size, in a
   1280 x 720 window and a 960 x 540 one. From the active tab, Down is the tab's first row,
   then each row under it, then Back; Up from Back is the last row and so on back to the tab,
   Play mode and Graphics preset. Every stop is drawn whole when focus reaches it, the rows
   the list had scrolled away included. At Larger text (150%) the list shows two or three rows, and
   Back, close under the first tab, scored nearer than the middle of a full-width row: Down
   from the tab went to Back past every row. */
static void test_enhanced_walk_at_every_text_size(void) {
    static const FlowCase pages[] = {FLOW_SETTINGS_ACE, FLOW_SETTINGS_ACE_TITLE};
    static const struct { int w; int h; int text; } windows[] = {
        {1280, 720, 100}, {1280, 720, 125}, {1280, 720, 150}, {960, 540, 150}};
    const int saved_tab = g_enhanced_tab;
    const NkUiId saved_focus = g_enhanced_focus_id;
    const int saved_text = g_flow_text_size_pct;
    memset(g_enhanced_value, 0, sizeof(g_enhanced_value));
    g_enhanced_mode_index = -1;
    g_enhanced_focus_id = 0u;
    for (size_t g = 0u; g < sizeof(pages) / sizeof(pages[0]); ++g) {
        for (size_t w = 0u; w < sizeof(windows) / sizeof(windows[0]); ++w) {
            for (int tab = 0; tab < PLAYER_UI_ENHANCED_GROUP_COUNT; ++tab) {
                /* The stops from the tab down to Back, then the two rows above the strip. */
                NkUiId stops[16];
                const char *names[16];
                int count = 0;
                NkUiViewport viewport = launcher_viewport(windows[w].w, windows[w].h, 1.0f);
                NkUiScale scale;
                NkUi *ui = NULL;
                const NkUiDrawList *draw;
                double clock_s = 0.0;
                bool walked = true;
                viewport.text_size_pct = windows[w].text;
                scale = nk_ui_scale_for_viewport(&viewport);
                stops[count] = ENHANCED_TEST_TAB_ID(tab);
                names[count++] = k_enhanced_shown[tab].tab;
                for (int row = 0; row < k_enhanced_shown[tab].count; ++row) {
                    stops[count] = PLAYER_UI_ID_ENHANCED_PART(k_enhanced_shown[tab].parts[row]);
                    names[count++] = k_enhanced_parts[k_enhanced_shown[tab].parts[row]].name;
                }
                if (tab == PLAYER_UI_ENHANCED_GROUP_MOTION) {
                    stops[count] = PLAYER_UI_ID_SETTINGS_PACING;
                    names[count++] = "Frame pacing";
                }
                if (tab == PLAYER_UI_ENHANCED_GROUP_PICTURE &&
                    pages[g] == FLOW_SETTINGS_ACE_TITLE) {
                    stops[count] = PLAYER_UI_ID_SETTINGS_TEXPACK_CHOOSE;
                    names[count++] = "Texture pack folder";
                }
                stops[count] = PLAYER_UI_ID_SETTINGS_BACK;
                names[count++] = "Back";
                g_enhanced_tab = tab;
                g_flow_text_size_pct = windows[w].text;
                draw = flow_case_layout(pages[g], windows[w].w, windows[w].h, &ui);
                if (draw == NULL || ui == NULL) {
                    CHECK(false, "Settings > Enhanced lays out for the walk");
                    if (ui != NULL) nk_ui_destroy(ui);
                    continue;
                }
                nk_ui_focus(ui, stops[0]);
                draw = enhanced_more_frames(ui, pages[g], &scale, 4, &clock_s);
                /* Down to Back, then Up to the tab, Play mode and Graphics preset. */
                for (int step = 0; walked && step < 2 * count + 1; ++step) {
                    const bool down = step < count - 1;
                    const int at = down ? step + 1 : 2 * (count - 1) - step - 1;
                    const NkUiId want = at >= 0 ? stops[at]
                                        : at == -1 ? PLAYER_UI_ID_SETTINGS_ACE_MODE
                                        : PLAYER_UI_ID_SETTINGS_PRESET;
                    const char *want_name = at >= 0 ? names[at]
                                            : at == -1 ? "Play mode" : "Graphics preset";
                    const NkUiId from = nk_ui_focused(ui);
                    NkUiEvent event;
                    NkUiId got;
                    char message[340];
                    char why[100];
                    memset(&event, 0, sizeof(event));
                    event.type = NK_UI_EV_NAV;
                    event.dir = down ? NK_UI_DIR_DOWN : NK_UI_DIR_UP;
                    event.down = true;
                    nk_ui_push_event(ui, &event);
                    draw = enhanced_more_frames(ui, pages[g], &scale, 6, &clock_s);
                    got = nk_ui_focused(ui);
                    (void)snprintf(message, sizeof(message),
                                   "page %d at %d x %d, %d%% text, %s: %s from %08X reaches %s "
                                   "(%08X), not %08X",
                                   (int)g, windows[w].w, windows[w].h, windows[w].text,
                                   k_enhanced_shown[tab].tab, down ? "Down" : "Up",
                                   (unsigned)from, want_name, (unsigned)want, (unsigned)got);
                    walked = got == want;
                    CHECK(walked, message);
                    if (!walked) break;
                    if (!enhanced_focus_box_is_whole(draw, want, windows[w].w, windows[w].h, why,
                                                     sizeof(why))) {
                        (void)snprintf(message, sizeof(message),
                                       "page %d at %d x %d, %d%% text, %s: %s is drawn whole "
                                       "when %s brings focus to it (%s)",
                                       (int)g, windows[w].w, windows[w].h, windows[w].text,
                                       k_enhanced_shown[tab].tab, want_name,
                                       down ? "Down" : "Up", why);
                        CHECK(false, message);
                    }
                }
                nk_ui_destroy(ui);
            }
        }
    }
    g_enhanced_tab = saved_tab;
    g_enhanced_focus_id = saved_focus;
    g_flow_text_size_pct = saved_text;
}

/* WCAG 2 relative luminance of an opaque 0xRRGGBBAA colour, and the contrast of two. */
static double enhanced_luminance(uint32_t rgba) {
    double sum = 0.0;
    static const double weight[3] = {0.2126, 0.7152, 0.0722};
    for (int k = 0; k < 3; ++k) {
        double v = (double)((rgba >> (24 - 8 * k)) & 0xFFu) / 255.0;
        sum += weight[k] * (v <= 0.03928 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4));
    }
    return sum;
}

static double enhanced_contrast(uint32_t a, uint32_t b) {
    double la = enhanced_luminance(a);
    double lb = enhanced_luminance(b);
    return la > lb ? (la + 0.05) / (lb + 0.05) : (lb + 0.05) / (la + 0.05);
}

/* Review of #2644: how Settings > Enhanced marks a row's value. The accent fill, with ink
   text, is for a value that is on or chosen (16x, On, FSR 1). A selected Off is neutral: the
   raised box with an edge of its own (selected_neutral_edge) and primary text, never the
   accent, so a tab whose options are off is not a column of accent boxes. On a game's page the
   library's value is the same raised box with muted text. A dimmed row's value is that box
   with a weaker edge (selected_neutral_edge_dimmed), so an inert row among live ones still
   reads as dimmed. An unselected value
   is a flat box with muted (dimmed: dim) text. Every part is checked at every one of its
   values, on the library's page and on a game's; and each text colour keeps WCAG AA (4.5:1)
   on its box. */
static void test_enhanced_selected_value_styles(void) {
    static const FlowCase pages[] = {FLOW_SETTINGS_ACE, FLOW_SETTINGS_ACE_TITLE};
    const NkUiTheme *theme = nk_ui_theme_n1();
    const int saved_tab = g_enhanced_tab;
    const NkUiId saved_focus = g_enhanced_focus_id;
    const int saved_mode = g_enhanced_mode_index;
    /* WCAG 2.1 SC 1.4.11: what identifies a state stands 3:1 from what is next to it. The
       edge of a value marked without the accent does, from the list's ground and from its
       own box; an unselected value's hairline does not, which is what tells them apart. */
    CHECK(enhanced_contrast(theme->selected_neutral_edge, theme->surface) >= 3.0 &&
              enhanced_contrast(theme->selected_neutral_edge, theme->surface_high) >= 3.0 &&
              enhanced_contrast(theme->line, theme->surface) < 3.0,
          "the edge of a neutral selected value stands 3:1 from the list and from its box");
    /* A dimmed row's mark is a step weaker than a live row's, and still 3:1 from the list's
       ground, which is what a dimmed row lies on. */
    CHECK(enhanced_contrast(theme->selected_neutral_edge_dimmed, theme->surface) >= 3.0 &&
              enhanced_contrast(theme->selected_neutral_edge_dimmed, theme->surface) + 0.5 <=
                  enhanced_contrast(theme->selected_neutral_edge, theme->surface),
          "a dimmed row's marked value has a weaker edge, still 3:1 from the list");
    CHECK(enhanced_contrast(theme->paper, theme->surface_high) >= 4.5 &&
              enhanced_contrast(theme->ink, theme->accent_dark) >= 4.5 &&
              enhanced_contrast(theme->muted, theme->surface_high) >= 4.5 &&
              enhanced_contrast(theme->muted, theme->surface) >= 4.5,
          "a value's text keeps 4.5:1 on its box: selected Off, selected on, the library's "
          "value, and an unselected value");
    g_enhanced_focus_id = 0u;
    g_enhanced_mode_index = -1;
    for (size_t g = 0u; g < sizeof(pages) / sizeof(pages[0]); ++g) {
        const bool title = pages[g] == FLOW_SETTINGS_ACE_TITLE;
        for (int part = 0; part < PLAYER_PART_COUNT; ++part) {
            /* -1: on a game's page, the part follows the library. */
            for (int value = title ? -1 : 0; value < k_enhanced_words[part].count; ++value) {
                const char *word = value >= 0 ? k_enhanced_words[part].labels[value] : NULL;
                const int marked = value < 0 ? 0 : value + (title ? 1 : 0);
                const int boxes = k_enhanced_words[part].count + (title ? 1 : 0);
                const bool dimmed_row = title && enhanced_part_is_ace_only(part);
                const bool off = word != NULL && strcmp(word, "Off") == 0;
                NkUi *ui = NULL;
                const NkUiDrawList *draw;
                bool right = true;
                char message[220];
                memset(g_enhanced_value, 0, sizeof(g_enhanced_value));
                g_enhanced_value[part] = word;
                g_enhanced_tab = enhanced_tab_of(part);
                draw = flow_case_layout(pages[g], 1280, 1600, &ui);
                if (!title && k_enhanced_words[part].labels == k_enhanced_switch_labels) {
                    NkUiId id = PLAYER_UI_ID_ENHANCED_PART(part);
                    bool found = false;
                    for (uint32_t i = 0; draw && i < draw->ncmd; ++i) {
                        const NkUiDrawCmd *cmd = &draw->cmd[i];
                        if (cmd->element_id == nk_ui_child_id(id, 4u) &&
                            cmd->kind == NK_UI_DRAW_RECTANGLE &&
                            cmd->rgba_pm == (off ? theme->line_strong : theme->accent_dark)) found = true;
                    }
                    CHECK(found, "each library On/Off part has a switch track in its stored state");
                    nk_ui_destroy(ui);
                    continue;
                }
                for (int box = 0; box < boxes; ++box) {
                    const bool dimmed = dimmed_row ||
                        (title && part == PLAYER_PART_LOAD && box == ACE_WAITS_CHOICE + 1);
                    const NkUiId id = ENHANCED_TEST_CHOICE_ID(part, box);
                    uint32_t fill = 0u;
                    uint32_t edge = 0u;
                    uint32_t text = 0u;
                    uint32_t want_fill;
                    uint32_t want_edge;
                    uint32_t want_text;
                    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
                        const NkUiDrawCmd *cmd = &draw->cmd[i];
                        if (cmd->element_id == id && cmd->kind == NK_UI_DRAW_RECTANGLE) {
                            fill = cmd->rgba_pm;
                        } else if (cmd->element_id == id && cmd->kind == NK_UI_DRAW_BORDER) {
                            edge = cmd->rgba_pm;
                        } else if (cmd->element_id == nk_ui_child_id(id, 1u) &&
                                   cmd->kind == NK_UI_DRAW_TEXT) {
                            text = cmd->rgba_pm;
                        }
                    }
                    if (box != marked) {
                        want_fill = theme->surface;
                        want_edge = theme->line;
                        want_text = dimmed ? theme->dim : theme->muted;
                    } else if (dimmed || value < 0) {
                        want_fill = theme->surface_high;
                        want_edge = dimmed ? theme->selected_neutral_edge_dimmed
                                           : theme->selected_neutral_edge;
                        want_text = theme->muted;
                    } else if (off) {
                        want_fill = theme->surface_high;
                        want_edge = theme->selected_neutral_edge;
                        want_text = theme->paper;
                    } else {
                        want_fill = theme->accent_dark;
                        want_edge = theme->accent_dark;
                        want_text = theme->ink;
                    }
                    if (fill != want_fill || edge != want_edge || text != want_text) {
                        fprintf(stderr,
                                "  page %d, %s at %s: box %d is fill %08X edge %08X text %08X, "
                                "not %08X %08X %08X\n", (int)g, k_enhanced_parts[part].name,
                                word != NULL ? word : "the library's value", box,
                                (unsigned)fill, (unsigned)edge, (unsigned)text,
                                (unsigned)want_fill, (unsigned)want_edge, (unsigned)want_text);
                        right = false;
                    }
                    /* The rule this test is for, said on its own. */
                    if (box == marked && (off || value < 0 || dimmed) &&
                        (fill == theme->accent_dark || fill == theme->accent_hover ||
                         fill == theme->accent_pressed)) {
                        fprintf(stderr, "  page %d: %s, %s, is filled with the accent\n", (int)g,
                                k_enhanced_parts[part].name,
                                off ? "selected Off" : "not a value of its own that is on");
                        right = false;
                    }
                }
                if (ui != NULL) nk_ui_destroy(ui);
                (void)snprintf(message, sizeof(message),
                               "page %d: %s at %s marks its value as the design says (accent "
                               "only for a value that is on; a selected Off is neutral)",
                               (int)g, k_enhanced_parts[part].name,
                               word != NULL ? word : "the library's value");
                CHECK(right, message);
            }
        }
    }
    memset(g_enhanced_value, 0, sizeof(g_enhanced_value));
    g_enhanced_tab = saved_tab;
    g_enhanced_focus_id = saved_focus;
    g_enhanced_mode_index = saved_mode;
}

/* Settings > Enhanced keeps its rows where they are. On every tab of the library's page and
   of a game's: the tab shows the parts k_enhanced_shown gives it and no other, from the top in
   that order, every row's name starts at one left edge and every row's values end at one right
   edge, and no setting moves a row: Smooth motion on with Widescreen off, Smooth motion off
   while a game's 60 FPS game logic runs, any play mode, or any part of the tab at any of its
   values. (Before the tabs a wider value could widen the button column and restack every row;
   a row's values are all drawn now, so a change only moves the mark.) */
static void test_enhanced_rows_stay_put(void) {
    static const FlowCase pages[] = {FLOW_SETTINGS_ACE, FLOW_SETTINGS_ACE_TITLE};
    int saved_tab = g_enhanced_tab;
    for (int part = 0; part < PLAYER_PART_COUNT; ++part) {
        CHECK(k_enhanced_words[part].count > 0 &&
                  k_enhanced_words[part].count <= ENHANCED_MAX_WORDS,
              "every Settings > Enhanced part has its words in this test");
        if (k_enhanced_words[part].count <= 0 || k_enhanced_words[part].count > ENHANCED_MAX_WORDS)
            return;
    }
    for (size_t g = 0u; g < sizeof(pages) / sizeof(pages[0]); ++g) {
        for (int tab = 0; tab < PLAYER_UI_ENHANCED_GROUP_COUNT; ++tab) {
            EnhancedRowPlaces base;
            int last_top = -1;
            int left = -1;
            int right = -1;
            char message[200];
            g_enhanced_tab = tab;
            memset(g_enhanced_value, 0, sizeof(g_enhanced_value));
            g_enhanced_mode_index = -1;
            base = enhanced_row_places(pages[g]);
            CHECK(base.box[0][0] >= 0 && base.box[0][1] > base.box[0][0] &&
                      base.box[1][0] >= 0 && base.box[1][1] > base.box[1][0],
                  "Graphics preset and Play mode draw their value boxes on every tab");
            left = base.name[0][0];
            right = base.box[0][1];
            CHECK(base.name[1][0] == left && base.box[1][1] == right &&
                      base.box[0][0] == base.box[1][0],
                  "Graphics preset and Play mode line up: one left edge, one value box");
            /* Exactly the tab's parts, from the top in the order written out above. */
            for (int part = 0; part < PLAYER_PART_COUNT; ++part) {
                bool drawn = base.name[2 + part][0] >= 0;
                (void)snprintf(message, sizeof(message),
                               "page %d: %s is %s the %s tab", (int)g,
                               k_enhanced_parts[part].name,
                               enhanced_tab_of(part) == tab ? "on" : "not on",
                               k_enhanced_shown[tab].tab);
                CHECK(drawn == (enhanced_tab_of(part) == tab), message);
            }
            for (int row = 0; row < k_enhanced_shown[tab].count; ++row) {
                int place = 2 + k_enhanced_shown[tab].parts[row];
                (void)snprintf(message, sizeof(message),
                               "page %d, %s: %s is row %d from the top, lined up with the rest",
                               (int)g, k_enhanced_shown[tab].tab,
                               k_enhanced_parts[k_enhanced_shown[tab].parts[row]].name, row + 1);
                CHECK(base.name[place][1] > last_top && base.name[place][0] == left &&
                          base.box[place][0] >= 0 && base.box[place][1] == right,
                      message);
                last_top = base.name[place][1];
            }
            if (tab == PLAYER_UI_ENHANCED_GROUP_MOTION) {
                int pacing = ENHANCED_PLACE_ROWS - 1;
                CHECK(base.name[pacing][1] > last_top && base.name[pacing][0] == left &&
                          base.box[pacing][1] == right,
                      "Frame pacing is Motion's last row, lined up with the rest");
            } else {
                CHECK(base.name[ENHANCED_PLACE_ROWS - 1][0] < 0,
                      "Frame pacing is on the Motion tab alone");
            }
            /* -3: on a game's page, Smooth motion off while the play mode runs the game's 60
               FPS game logic; -2: Smooth motion on, Widescreen off; -1 and up: the play
               modes, then each part of the tab at each of its values. */
            for (int step = -3; step < 4 + PLAYER_PART_COUNT * ENHANCED_MAX_WORDS; ++step) {
                EnhancedRowPlaces moved;
                memset(g_enhanced_value, 0, sizeof(g_enhanced_value));
                g_enhanced_mode_index = -1;
                if (step == -3) {
                    if (pages[g] != FLOW_SETTINGS_ACE_TITLE) continue;
                    g_enhanced_value[PLAYER_PART_SMOOTH] = k_enhanced_smooth_at_60;
                    (void)snprintf(message, sizeof(message),
                                   "page %d, %s: Smooth motion off at 60 FPS moves no row",
                                   (int)g, k_enhanced_shown[tab].tab);
                } else if (step == -2) {
                    g_enhanced_value[PLAYER_PART_SMOOTH] = "On";
                    g_enhanced_value[PLAYER_PART_WIDE] = "Off";
                    (void)snprintf(message, sizeof(message),
                                   "page %d, %s: Smooth motion on (Widescreen off) moves no row",
                                   (int)g, k_enhanced_shown[tab].tab);
                } else if (step < 4) {
                    int count = pages[g] == FLOW_SETTINGS_ACE_TITLE ? 4 : 2;
                    if (step + 1 >= count) continue;
                    g_enhanced_mode_index = step + 1;
                    (void)snprintf(message, sizeof(message),
                                   "page %d, %s: play mode choice %d moves no row", (int)g,
                                   k_enhanced_shown[tab].tab, g_enhanced_mode_index);
                } else {
                    int part = (step - 4) / ENHANCED_MAX_WORDS;
                    int value = (step - 4) % ENHANCED_MAX_WORDS;
                    if (enhanced_tab_of(part) != tab || value >= k_enhanced_words[part].count) {
                        continue;
                    }
                    g_enhanced_value[part] = k_enhanced_words[part].labels[value];
                    (void)snprintf(message, sizeof(message), "page %d: %s at %s moves no row",
                                   (int)g, k_enhanced_parts[part].name,
                                   k_enhanced_words[part].labels[value]);
                }
                moved = enhanced_row_places(pages[g]);
                CHECK(memcmp(&moved, &base, sizeof(base)) == 0, message);
            }
        }
    }
    g_enhanced_tab = saved_tab;
    memset(g_enhanced_value, 0, sizeof(g_enhanced_value));
    g_enhanced_mode_index = -1;
}

/* The find page (FLOW_PAGE_LIBRARY_FIND, the shared keyboard under its field) at
   this window and text size: whether it fits the window, whether every key row of
   the keyboard (every key, Done and Cancel) is drawn whole, and whether the first card is drawn whole, inside the window
   and nothing of it cut off by the scrolling body. */
typedef struct {
    bool fits;
    bool keyboard;
    bool card;
    bool scrolls; /* the page body (scr_library.c's LIBRARY_ID_BODY) has room to scroll */
    bool cards;   /* every card drawn is whole, and the page's rows fit under the box */
    bool tight;   /* one more row of cards would not fit under the box */
} LibraryFindFit;

static LibraryFindFit library_find_fit(int width, int height, int text_size_pct) {
    LibraryFindFit fit = {false, false, false, false, false, false};
    bool any_card_cut = false;
    bool card_seen[64];
    size_t cards_whole = 0u;
    size_t page_cards;
    size_t page_rows = 0u;
    float card_top = 0.0f;
    float card_height = 0.0f;
    float body_bottom = 0.0f;
    NkUiScrollState scroll;
    bool key_drawn[UI_KEYBOARD_KEY_COUNT + 2u];
    bool key_cut = false;
    NkUi *ui = NULL;
    const NkUiDrawList *draw;
    bool card_drawn = false;
    bool card_cut = false;
    int saved = g_flow_text_size_pct;
    memset(key_drawn, 0, sizeof(key_drawn));
    memset(card_seen, 0, sizeof(card_seen));
    {
        /* The page's cards, as draw_page_case works them out (Clay drops a card that is
           wholly off the body, so a card too many is missing rather than cut). */
        NkUiViewport viewport = launcher_viewport(width, height, 1.0f);
        NkUiScale scale;
        size_t columns = 0u;
        viewport.text_size_pct = text_size_pct;
        scale = nk_ui_scale_for_viewport(&viewport);
        page_cards = player_ui_library_page_size_at(scale.logical_w, scale.logical_h,
                                                    (float)text_size_pct / 100.0f, true, 0u,
                                                    &columns);
        /* The rows the page size claims, whatever the fixture's title count. */
        page_rows = columns > 0u ? page_cards / columns : 0u;
        /* The scrolling body ends above the prompt bar (logical px; density 1 here). */
        body_bottom = (scale.logical_h - NK_UI_PROMPT_BAR_HEIGHT) * scale.density;
        if (page_cards > sizeof(k_titles) / sizeof(k_titles[0])) {
            page_cards = sizeof(k_titles) / sizeof(k_titles[0]);
        }
    }
    g_flow_text_size_pct = text_size_pct;
    fit.fits = flow_case_fits(FLOW_PAGE_LIBRARY_FIND, width, height, NULL, 0u);
    draw = flow_case_layout(FLOW_PAGE_LIBRARY_FIND, width, height, &ui);
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &draw->cmd[i];
        NkUiId id = cmd->element_id;
        bool cut = false;
        if (cmd->kind == NK_UI_DRAW_SCISSOR_START || cmd->kind == NK_UI_DRAW_SCISSOR_END) {
            continue;
        }
        for (int k = 0; k < 4; ++k) {
            if (cmd->bounds[k] != cmd->clip[k]) cut = true;
        }
        if (cmd->bounds[0] < 0 || cmd->bounds[1] < 0 || cmd->bounds[2] > width ||
            cmd->bounds[3] > height) {
            cut = true;
        }
        /* The keyboard's keys, then its Done and Cancel. */
        if (id >= PLAYER_UI_ID_LIBRARY_FIND_KEY_BASE &&
            id < PLAYER_UI_ID_LIBRARY_FIND_KEY_BASE + UI_KEYBOARD_KEY_COUNT) {
            key_drawn[id - PLAYER_UI_ID_LIBRARY_FIND_KEY_BASE] = true;
            if (cut) key_cut = true;
        } else if (id == PLAYER_UI_ID_LIBRARY_FIND_DONE ||
                   id == PLAYER_UI_ID_LIBRARY_FIND_CANCEL) {
            key_drawn[UI_KEYBOARD_KEY_COUNT + (id == PLAYER_UI_ID_LIBRARY_FIND_DONE ? 0u : 1u)] =
                true;
            if (cut) key_cut = true;
        }
        if (id >= PLAYER_UI_ID_LIBRARY_ITEM(0u) &&
            id < PLAYER_UI_ID_LIBRARY_ITEM(0u) + PLAYER_UI_ID_LIBRARY_ITEM_BASE_SPAN) {
            size_t index = (size_t)(id - PLAYER_UI_ID_LIBRARY_ITEM(0u));
            if (cut) any_card_cut = true;
            if (index < sizeof(card_seen) / sizeof(card_seen[0]) && !card_seen[index]) {
                card_seen[index] = true;
                ++cards_whole;
            }
        }
        if (id != PLAYER_UI_ID_LIBRARY_ITEM(0u)) continue;
        if (!card_drawn || (float)(cmd->bounds[3] - cmd->bounds[1]) > card_height) {
            card_top = (float)cmd->bounds[1];
            card_height = (float)(cmd->bounds[3] - cmd->bounds[1]);
        }
        card_drawn = true;
        if (cut) card_cut = true;
    }
    /* A page always holds one row (library_page_size); when even that does not fit under
       the box, the body scrolls to it, which the 853 x 480 case checks. */
    fit.cards = card_drawn &&
                (page_rows <= 1u ||
                 (!any_card_cut && cards_whole == page_cards && card_height > 0.0f &&
                  card_top + (float)page_rows * card_height +
                          (float)(page_rows - 1u) * NK_UI_TILE_ROW_GAP <=
                      body_bottom - NK_UI_BODY_PAD_BOTTOM + 0.5f));
    /* The page holds every row that fits: one more would end below the body's padding, where
       library_page_size stops. */
    fit.tight = card_drawn && card_height > 0.0f &&
                card_top + (float)(page_rows + 1u) * card_height +
                        (float)page_rows * NK_UI_TILE_ROW_GAP >
                    body_bottom - NK_UI_BODY_PAD_BOTTOM - 0.5f;
    fit.card = card_drawn && !card_cut;
    fit.keyboard = !key_cut;
    fit.scrolls = ui != NULL &&
                  nk_ui_scroll_state(ui, NK_UI_ID(NK_UI_ID_SCREEN_LIBRARY, 0x000020u), &scroll) &&
                  scroll.max_offset > 0.0f;
    for (size_t k = 0u; k < sizeof(key_drawn) / sizeof(key_drawn[0]); ++k) {
        if (!key_drawn[k]) fit.keyboard = false;
    }
    if (ui != NULL) nk_ui_destroy(ui);
    g_flow_text_size_pct = saved;
    return fit;
}

/* #2206: the find box with the shared keyboard. At the design text size every
   window size the launcher supports (each lays out at 1280 x 720 or larger) keeps a
   row of cards whole under the box; at the smallest size and the largest text the
   page still fits the window with every key row, and the grid scrolls under it. */
static void test_library_find_box_fits(void) {
    static const struct { int w; int h; } sizes[] = {
        {1280, 720}, {960, 540}, {1366, 705}, {853, 480}
    };
    for (size_t s = 0u; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
        char message[160];
        LibraryFindFit fit = library_find_fit(sizes[s].w, sizes[s].h, 100);
        (void)snprintf(message, sizeof(message),
                       "the find box at %d x %d, 100%% text, fits with its keyboard and a whole "
                       "row of cards", sizes[s].w, sizes[s].h);
        CHECK(fit.fits && fit.keyboard && fit.card, message);
    }
    {
        /* Too short for a row of cards under the box: the body scrolls, so they can be reached. */
        LibraryFindFit fit = library_find_fit(853, 480, 150);
        CHECK(fit.fits && fit.keyboard && fit.scrolls,
              "the find box at 853 x 480 with 150% text fits the window with every key row, "
              "and the page body scrolls to the cards");
    }
    {
        /* Larger windows (density 1): the page holds exactly the rows of cards that fit
           under the box at the text size, every card whole and no row left out. The box grows
           with the text, and the page size has to grow it the same way; window heights 4 px
           apart meet every way a row can be miscounted by a key's growth. */
        static const int text_sizes[] = {100, 125, 150};
        for (size_t t = 0u; t < sizeof(text_sizes) / sizeof(text_sizes[0]); ++t) {
            for (int h = 900; h <= 1440; h += 4) {
                char message[160];
                LibraryFindFit fit = library_find_fit(1920, h, text_sizes[t]);
                (void)snprintf(message, sizeof(message),
                               "the find page at 1920 x %d, %d%% text, holds the rows of cards "
                               "that fit under the box and no fewer", h, text_sizes[t]);
                CHECK(fit.fits && fit.keyboard && fit.cards && fit.tight, message);
            }
        }
    }
}

/* #2206: the find box's filter takes what a title name or disc ID can hold: printable
   characters, no C0 or C1 control and no DEL; and the box's keyboard stops at its cap. */
static void test_library_find_filter_and_cap(void) {
    static const struct { uint32_t cp; bool accepted; } cases[] = {
        {0x00u, false}, {0x09u, false}, {0x1Fu, false}, {0x20u, true}, {0x41u, true},
        {0x7Eu, true}, {0x7Fu, false}, {0x80u, false}, {0x9Fu, false}, {0xA0u, true},
        {0xE9u, true}, {0x30A2u, true}, {0x1F600u, true}
    };
    char query[64] = "";
    char typed[80];
    UiKeyboard keyboard;
    for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        char message[96];
        (void)snprintf(message, sizeof(message), "the find filter %s U+%04X",
                       cases[i].accepted ? "takes" : "refuses", (unsigned)cases[i].cp);
        CHECK(player_ui_find_accepts(cases[i].cp, NULL) == cases[i].accepted, message);
    }
    /* The player's query buffer and cap (player_ui_nk.c: find_query[64], 63 bytes). */
    ui_keyboard_init(&keyboard, query, sizeof(query) - 1u, player_ui_find_accepts, NULL);
    memset(typed, 'a', sizeof(typed) - 1u);
    typed[sizeof(typed) - 1u] = '\0';
    CHECK(ui_keyboard_type(&keyboard, typed) && strlen(query) == 63u,
          "the find box stops at 63 bytes");
    CHECK(!ui_keyboard_type(&keyboard, "b") && strlen(query) == 63u,
          "a full find box types nothing more");
    /* A two-byte character with one byte of room is refused whole; a one-byte one fits. */
    query[62] = '\0';
    CHECK(!ui_keyboard_type(&keyboard, "\xc3\xa9") && strlen(query) == 62u,
          "a two-byte character that would cross the cap is refused whole");
    CHECK(!ui_keyboard_type(&keyboard, "\xc3\xa9" "b") && strlen(query) == 62u,
          "typing stops at the character that does not fit, so what follows is not reordered");
    CHECK(ui_keyboard_type(&keyboard, "b") && strlen(query) == 63u && query[62] == 'b',
          "a one-byte character still fills the last byte");
    query[62] = '\0';
    CHECK(ui_keyboard_type(&keyboard, "\xc2\x85" "b") && strlen(query) == 63u &&
              query[62] == 'b',
          "a character the filter leaves out does not stop the typing, even at the cap");
    query[0] = '\0';
    CHECK(ui_keyboard_type(&keyboard, "a\tb\x7f" "c\xc2\x85" "d\xe3\x82" "e") &&
              strcmp(query, "abcde") == 0,
          "the find box leaves out a tab, DEL, a C1 control and a cut-off UTF-8 sequence, "
          "and types what follows it");
}

static void test_every_screen_fits_the_window(void) {
    static char dump[CASE_DUMP_CAP];
    /* The default window, the minimum, a small laptop's maximised window, and
       the 1280 x 720 pixels of a 150% display (853 x 480 at 1x). */
    static const struct { int w; int h; } sizes[] = {
        {1280, 720}, {960, 540}, {1366, 705}, {853, 480}
    };
    static const int text_sizes[] = {100, 125, 150};
    {
        /* A window under the design size draws the 1280 x 720 layout smaller;
           a larger one keeps its density and gains room. */
        NkUiViewport small = launcher_viewport(960, 540, 1.0f);
        NkUiViewport hidpi = launcher_viewport(1920, 1080, 1.5f);
        NkUiViewport hidpi_small = launcher_viewport(1440, 810, 1.5f);
        NkUiViewport large = launcher_viewport(1920, 1080, 1.0f);
        NkUiScale a = nk_ui_scale_for_viewport(&small);
        NkUiScale b = nk_ui_scale_for_viewport(&hidpi);
        NkUiScale c = nk_ui_scale_for_viewport(&hidpi_small);
        NkUiScale d = nk_ui_scale_for_viewport(&large);
        CHECK(a.density == 0.75f && a.logical_w == 1280.0f && a.logical_h == 720.0f,
              "a 960 x 540 window lays the launcher out at 1280 x 720, drawn at 0.75");
        CHECK(b.density == 1.5f && b.logical_w == 1280.0f && b.logical_h == 720.0f,
              "a 1280 x 720 window on a 150% display keeps its density");
        CHECK(c.density == 1.125f && c.logical_w == 1280.0f && c.logical_h == 720.0f,
              "the 960 x 540 minimum on a 150% display lays out at 1280 x 720");
        CHECK(d.density == 1.0f && d.logical_w == 1920.0f && d.logical_h == 1080.0f,
              "a large window keeps its density and gains room");
    }
    for (size_t t = 0u; t < sizeof(text_sizes) / sizeof(text_sizes[0]); ++t) {
        g_flow_text_size_pct = text_sizes[t];
        for (size_t s = 0u; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
            for (int which = FLOW_BUILD; which < FLOW_COUNT; ++which) {
                char message[160];
                if (which == FLOW_DEVLOG) continue; /* cuts its lines to the box by design */
                (void)snprintf(message, sizeof(message),
                               "screen case %d fits a %d x %d window at %d%% text", which,
                               sizes[s].w, sizes[s].h, text_sizes[t]);
                CHECK(flow_case_fits((FlowCase)which, sizes[s].w, sizes[s].h, dump,
                                     sizeof(dump)),
                      message);
            }
            /* A long error message is wrapped, never cut: its last sentence shows. */
            CHECK(flow_case_shows(FLOW_ERROR_LONG, sizes[s].w, sizes[s].h, "screen."),
                  "a long error message keeps its last sentence in the window");
        }
    }
    g_flow_text_size_pct = 100;
}

/* Whether a screen's prompt bar is whole in a width x height window: the bar is drawn
   unclipped along the window's bottom edge, and each of its prompt words that the screen
   shows is painted whole inside it. A page taller than the room between the bars used to
   push its bar out of the window, where it was not drawn at all, so the fit checks (which
   look only at what is drawn) passed (#2245). */
static bool hint_bar_whole(FlowCase which, int width, int height) {
    /* Every screen's prompt bar has offset 0x40 in its own screen's ids; one-card flows
       share the flow screen's. */
    static const NkUiId bars[] = {
        NK_UI_ID(NK_UI_ID_SCREEN_LIBRARY, 0x000040u), NK_UI_ID(NK_UI_ID_SCREEN_TITLE, 0x000040u),
        NK_UI_ID(NK_UI_ID_SCREEN_ABOUT, 0x000040u), NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x000040u),
        NK_UI_ID(NK_UI_ID_SCREEN_CONTROLS, 0x000040u),
        NK_UI_ID(NK_UI_ID_SCREEN_DEVELOPER_LOG, 0x000040u), FLOW_ID_PROMPTS
    };
    static const char *const labels[] = {"MOVE", "SELECT", "BACK"};
    NkUi *ui = NULL;
    const NkUiDrawList *draw = flow_case_layout(which, width, height, &ui);
    const NkUiDrawCmd *bar = NULL;
    uint32_t after_bar = 0u;
    bool whole = draw != NULL;
    for (uint32_t i = 0u; whole && i < draw->ncmd && bar == NULL; ++i) {
        for (size_t b = 0u; b < sizeof(bars) / sizeof(bars[0]); ++b) {
            if (draw->cmd[i].kind == NK_UI_DRAW_RECTANGLE && draw->cmd[i].element_id == bars[b]) {
                bar = &draw->cmd[i];
                after_bar = i + 1u;
            }
        }
    }
    whole = whole && bar != NULL && memcmp(bar->clip, bar->bounds, sizeof(bar->clip)) == 0 &&
            bar->bounds[0] >= 0 && bar->bounds[1] >= 0 && bar->bounds[2] <= width &&
            bar->bounds[3] <= height && bar->bounds[3] >= height - 1;
    /* The bar's own words are drawn after its fill. A card's controls scrolled out of its
       view can lie under the bar too; they are not shown, so they are not the bar's. */
    for (uint32_t i = after_bar; whole && i < draw->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &draw->cmd[i];
        const NkUiTextRun *run = cmd->kind == NK_UI_DRAW_TEXT ? (const NkUiTextRun *)cmd->custom
                                                              : NULL;
        if (run == NULL || run->text == NULL || cmd->bounds[1] < bar->bounds[1] ||
            !command_shows(cmd)) {
            continue;
        }
        for (size_t l = 0u; l < sizeof(labels) / sizeof(labels[0]); ++l) {
            if (run->length == strlen(labels[l]) &&
                memcmp(run->text, labels[l], run->length) == 0 &&
                (memcmp(cmd->clip, cmd->bounds, sizeof(cmd->clip)) != 0 ||
                 cmd->bounds[3] > bar->bounds[3])) {
                whole = false;
            }
        }
    }
    if (!whole) {
        fprintf(stderr, "  prompt bar of case %d at %d x %d: %s\n", (int)which, width, height,
                bar == NULL ? "not drawn (pushed out of the window)" : "cut off");
    }
    if (ui != NULL) nk_ui_destroy(ui);
    return whole;
}

/* Whether a game's page, scrolled to the end of its body, shows the text run `label`
   whole and above the prompt bar: what the page scrolls away is still reachable. */
static bool title_end_shows_after_scroll(FlowCase which, int width, int height,
                                         const char *label, bool *scrolled) {
    NkUi *ui = NULL;
    const NkUiDrawList *draw = flow_case_layout(which, width, height, &ui);
    NkUiScrollState state;
    NkUiScale scale;
    NkUiViewport viewport = launcher_viewport(width, height, 1.0f);
    size_t length = strlen(label);
    bool shown = false;
    *scrolled = false;
    if (draw == NULL || ui == NULL) {
        if (ui != NULL) nk_ui_destroy(ui);
        return false;
    }
    viewport.text_size_pct = g_flow_text_size_pct;
    scale = nk_ui_scale_for_viewport(&viewport);
    *scrolled = nk_ui_scroll_state(ui, NK_UI_ID(NK_UI_ID_SCREEN_TITLE, 0x000020u), &state) &&
                state.max_offset > 0.0f;
    nk_ui_scroll_to(ui, NK_UI_ID(NK_UI_ID_SCREEN_TITLE, 0x000020u), 1.0e6f);
    g_flow_width = scale.logical_w;
    g_flow_height = scale.logical_h;
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)draw_flow_case(ui, which);
        draw = end_frame(ui);
    }
    g_flow_width = 1280.0f;
    g_flow_height = 800.0f;
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd && !shown; ++i) {
        const NkUiDrawCmd *cmd = &draw->cmd[i];
        const NkUiTextRun *run = cmd->kind == NK_UI_DRAW_TEXT ? (const NkUiTextRun *)cmd->custom
                                                              : NULL;
        shown = run != NULL && run->text != NULL && run->length == length &&
                memcmp(run->text, label, length) == 0 &&
                memcmp(cmd->clip, cmd->bounds, sizeof(cmd->clip)) == 0 &&
                cmd->bounds[3] <= height;
    }
    nk_ui_destroy(ui);
    return shown;
}

/* #2245: every screen keeps its prompt bar whole at every window size the launcher
   supports and at every text size: a game's page in each play mode, with the fullest
   Enhancements card, included. What does not fit scrolls between the bars. */
static void test_prompt_bar_stays_whole(void) {
    /* The default window, the minimum, a small laptop's maximised window, the
       1280 x 720 pixels of a 150% display (853 x 480 at 1x), and a large window. */
    static const struct { int w; int h; } sizes[] = {
        {1280, 720}, {960, 540}, {1366, 705}, {853, 480}, {1920, 1080}
    };
    static const int text_sizes[] = {100, 125, 150};
    int saved = g_flow_text_size_pct;
    for (size_t t = 0u; t < sizeof(text_sizes) / sizeof(text_sizes[0]); ++t) {
        g_flow_text_size_pct = text_sizes[t];
        for (size_t s = 0u; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
            for (int which = FLOW_BUILD; which < FLOW_COUNT; ++which) {
                char message[160];
                (void)snprintf(message, sizeof(message),
                               "screen case %d keeps its prompt bar whole at %d x %d, %d%% text",
                               which, sizes[s].w, sizes[s].h, text_sizes[t]);
                CHECK(hint_bar_whole((FlowCase)which, sizes[s].w, sizes[s].h), message);
            }
        }
    }
    g_flow_text_size_pct = 100;
    for (size_t s = 0u; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
        bool scrolled = false;
        CHECK(title_end_shows_after_scroll(FLOW_PAGE_TITLE_ENHANCED, sizes[s].w, sizes[s].h,
                                           "REPORT A PROBLEM", &scrolled),
              "a game's page scrolled to its end shows its last row, Report a problem");
        if (sizes[s].h <= 720) {
            CHECK(scrolled, "the fullest Enhanced page is taller than the room at the design "
                            "size, so its body scrolls (#2245)");
        }
    }
    g_flow_text_size_pct = saved;
}

/* Whether a text run ends in an ellipsis: nk_ui_text_clamp's "…", or three full stops. */
static bool run_ends_in_ellipsis(const NkUiTextRun *run) {
    static const char mark[] = "\xE2\x80\xA6";
    size_t length = run->length;
    while (length > 0u && run->text[length - 1u] == ' ') --length;
    return (length >= sizeof(mark) - 1u &&
            memcmp(run->text + length - (sizeof(mark) - 1u), mark, sizeof(mark) - 1u) == 0) ||
           (length >= 3u && memcmp(run->text + length - 3u, "...", 3u) == 0);
}

/* Lays a case out at width x height and reads its text runs from the top of the scrolling
   container `scroller` to its end, 120 px at a time, as the player scrolls: whether no run
   ends in an ellipsis (each one found is named) and every needle in `ends` is drawn.
   With ids, each needle must show unclipped in its own element, even for identical endings. */
static bool flow_case_text_whole_by_id(FlowCase which, int width, int height, NkUiId scroller,
                                       const char *const *ends, size_t end_count, const NkUiId *ids) {
    NkUi *ui = NULL;
    const NkUiDrawList *draw = flow_case_layout(which, width, height, &ui);
    NkUiViewport viewport = launcher_viewport(width, height, 1.0f);
    NkUiScale scale;
    NkUiScrollState state;
    bool found[8] = {false};
    bool whole = draw != NULL && ui != NULL && end_count <= sizeof(found) / sizeof(found[0]);
    float offset = 0.0f;
    viewport.text_size_pct = g_flow_text_size_pct;
    scale = nk_ui_scale_for_viewport(&viewport);
    while (whole && draw != NULL) {
        for (uint32_t i = 0u; i < draw->ncmd; ++i) {
            const NkUiTextRun *run = draw->cmd[i].kind == NK_UI_DRAW_TEXT
                                         ? (const NkUiTextRun *)draw->cmd[i].custom : NULL;
            if (run == NULL || run->text == NULL) continue;
            if (run_ends_in_ellipsis(run)) {
                size_t shown = run->length > 70u ? 70u : run->length;
                fprintf(stderr, "  cut short at %d x %d, %d%% text: %08X \"...%.*s\"\n", width,
                        height, g_flow_text_size_pct, (unsigned)draw->cmd[i].element_id,
                        (int)shown, run->text + run->length - shown);
                whole = false;
            }
            for (size_t e = 0u; command_shows(&draw->cmd[i]) && e < end_count; ++e) {
                const NkUiDrawCmd *cmd = &draw->cmd[i];
                if (ids != NULL && (cmd->element_id != ids[e] ||
                                    memcmp(cmd->clip, cmd->bounds, sizeof(cmd->clip)) != 0)) continue;
                size_t n = strlen(ends[e]);
                for (size_t at = 0u; !found[e] && at + n <= run->length; ++at) {
                    found[e] = memcmp(run->text + at, ends[e], n) == 0;
                }
            }
        }
        if (!nk_ui_scroll_state(ui, scroller, &state) || offset >= state.max_offset) break;
        /* 120 px at a time, or a quarter of the view where that is less, as a wheel's notches
           go: in a short list a longer step can pass every stop at which an item taller than
           half the view shows whole (the picker's list settles on item boundaries). */
        offset += state.viewport > 0.0f && 0.25f * state.viewport < 120.0f
                      ? 0.25f * state.viewport
                      : 120.0f;
        nk_ui_scroll_to(ui, scroller, offset);
        g_flow_width = scale.logical_w;
        g_flow_height = scale.logical_h;
        /* Four frames: the scroll, and a list that settles on an item boundary after it (the
           Online play picker's) with the frame that draws it there. */
        for (int frame = 0; frame < 4; ++frame) {
            nk_ui_begin(ui, 0.0);
            (void)draw_flow_case(ui, which);
            draw = end_frame(ui);
        }
        g_flow_width = 1280.0f;
        g_flow_height = 800.0f;
    }
    for (size_t e = 0u; whole && e < end_count; ++e) {
        if (!found[e]) {
            fprintf(stderr, "  not drawn at %d x %d, %d%% text: \"%s\"\n", width, height,
                    g_flow_text_size_pct, ends[e]);
            whole = false;
        }
    }
    if (ui != NULL) nk_ui_destroy(ui);
    return whole;
}

/* flow_case_text_whole for lines that end in their own "…", such as "Measuring…": each line
   is drawn in full in one run somewhere from the top of `scroller` to its end. A line cut
   short is clamped before its end, so no run holds all of it. */
static bool flow_case_lines_drawn_whole(FlowCase which, int width, int height, NkUiId scroller,
                                        const char *const *lines, size_t count) {
    NkUi *ui = NULL;
    const NkUiDrawList *draw = flow_case_layout(which, width, height, &ui);
    NkUiViewport viewport = launcher_viewport(width, height, 1.0f);
    NkUiScale scale;
    NkUiScrollState state;
    bool found[8] = {false};
    bool whole = draw != NULL && ui != NULL && count <= sizeof(found) / sizeof(found[0]);
    float offset = 0.0f;
    viewport.text_size_pct = g_flow_text_size_pct;
    scale = nk_ui_scale_for_viewport(&viewport);
    while (whole && draw != NULL) {
        for (uint32_t i = 0u; i < draw->ncmd; ++i) {
            const NkUiTextRun *run = draw->cmd[i].kind == NK_UI_DRAW_TEXT
                                         ? (const NkUiTextRun *)draw->cmd[i].custom : NULL;
            if (run == NULL || run->text == NULL || !command_shows(&draw->cmd[i])) continue;
            for (size_t e = 0u; e < count; ++e) {
                size_t n = strlen(lines[e]);
                for (size_t at = 0u; !found[e] && at + n <= run->length; ++at)
                    found[e] = memcmp(run->text + at, lines[e], n) == 0;
            }
        }
        if (!nk_ui_scroll_state(ui, scroller, &state) || offset >= state.max_offset) break;
        offset += 120.0f;
        nk_ui_scroll_to(ui, scroller, offset);
        g_flow_width = scale.logical_w;
        g_flow_height = scale.logical_h;
        for (int frame = 0; frame < 4; ++frame) {
            nk_ui_begin(ui, 0.0);
            (void)draw_flow_case(ui, which);
            draw = end_frame(ui);
        }
        g_flow_width = 1280.0f;
        g_flow_height = 800.0f;
    }
    for (size_t e = 0u; whole && e < count; ++e) {
        if (!found[e]) {
            fprintf(stderr, "  not drawn whole at %d x %d, %d%% text: \"%s\"\n", width, height,
                    g_flow_text_size_pct, lines[e]);
            whole = false;
        }
    }
    if (ui != NULL) nk_ui_destroy(ui);
    return whole;
}

/* Never an ellipsis on what the player cannot read another way: the game page's
   ENHANCEMENTS card, with every part on and a last session, wraps both sentences whole in
   Authentic, Enhanced and Ace, as does Settings > Enhanced, at the 960 x 540 minimum window
   and at 960 x 544 (the PSP's picture at 2x), at every text size. On main the card cut the
   parts and the last session to one or two lines, ending in "…". Above the design text
   size, Settings' Online, Developer, Discord status and Nickname rows, and the wizard's, stack
   under their buttons when a sentence would be cut beside them, and wrap whole there; at
   the design size those rows stay beside their buttons by design (two lines at most). */
/* Draws `which` again in `ui` at the size flow_case_layout laid it out at, two frames, as a
   scroll or an event takes effect on the next frame. */
static const NkUiDrawList *flow_case_redraw(NkUi *ui, FlowCase which, int width, int height) {
    NkUiViewport viewport = launcher_viewport(width, height, 1.0f);
    NkUiScale scale;
    const NkUiDrawList *draw = NULL;
    viewport.text_size_pct = g_flow_text_size_pct;
    scale = nk_ui_scale_for_viewport(&viewport);
    g_flow_width = scale.logical_w;
    g_flow_height = scale.logical_h;
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)draw_flow_case(ui, which);
        draw = end_frame(ui);
    }
    g_flow_width = 1280.0f;
    g_flow_height = 800.0f;
    return draw;
}

/* #1139, #4756: the consent card as a keyboard or pad player meets it. Its first lines (what
   Online play does, the server, who can see you) and its buttons TURN ON, NOT NOW and CHANGE
   SERVER show at once. The full list scrolls in its own box between them (`must_scroll`: it
   does at the 960 x 540 minimum with Larger (150%) text), and the card says how: Page Up (the
   Page Up key, or a pad's left trigger: both arrive as NK_UI_EV_PAGE) and Page Down move the
   box a view less one line, and so does the mouse wheel over it. Focus on a button never moves
   it, and the first lines stay where they are while it scrolls. */
static bool online_play_card_reads(int width, int height, int text_pct, bool must_scroll) {
    NkUi *ui = NULL;
    const NkUiDrawList *draw;
    NkUiEvent page;
    NkUiScrollState state;
    NkUiRect box;
    const char *stage = "opening";
    bool ok;
    bool scrolls;
    int saved = g_flow_text_size_pct;
    memset(&state, 0, sizeof(state));
    g_flow_text_size_pct = text_pct;
    draw = flow_case_layout(FLOW_SETTINGS_ONLINE_PLAY_CARD, width, height, &ui);
    ok = draw != NULL && ui != NULL;
    if (ok) {
        nk_ui_focus(ui, PLAYER_UI_ID_ONLINE_PLAY_NOT_NOW);
        for (int i = 0; i < 2; ++i) {
            draw = flow_case_redraw(ui, FLOW_SETTINGS_ONLINE_PLAY_CARD, width, height);
        }
        ok = nk_ui_scroll_state(ui, PLAYER_UI_ID_ONLINE_PLAY_CONSENT_TEXT, &state) &&
             draw_shows(draw, "TURN ON") && draw_shows(draw, "NOT NOW") &&
             draw_shows(draw, "CHANGE SERVER") && draw_shows(draw, "Online play lets this game") &&
             draw_shows(draw, "relay-usa.arenaanywhere.site") &&
             (must_scroll || draw_shows(draw, "your IP address and nickname"));
    }
    scrolls = state.max_offset > 0.5f;
    if (ok && !scrolls) {
        ok = !must_scroll && !draw_shows(draw, "Page Up and Page Down");
    } else if (ok) {
        ok = state.offset < 0.5f && draw_shows(draw, "Page Up and Page Down");
        memset(&page, 0, sizeof(page));
        page.type = NK_UI_EV_PAGE;
        page.down = true;
        page.dir = NK_UI_DIR_RIGHT;
        stage = "Page Down";
        if (ok) {
            nk_ui_push_event(ui, &page);
            draw = flow_case_redraw(ui, FLOW_SETTINGS_ONLINE_PLAY_CARD, width, height);
            ok = nk_ui_scroll_state(ui, PLAYER_UI_ID_ONLINE_PLAY_CONSENT_TEXT, &state) &&
                 state.offset > 0.5f && draw_shows(draw, "Online play lets this game") &&
                 draw_shows(draw, "NOT NOW");
        }
        page.dir = NK_UI_DIR_LEFT;
        stage = "Page Up";
        for (int i = 0; ok && i < 8; ++i) {
            nk_ui_push_event(ui, &page);
            draw = flow_case_redraw(ui, FLOW_SETTINGS_ONLINE_PLAY_CARD, width, height);
        }
        ok = ok && nk_ui_scroll_state(ui, PLAYER_UI_ID_ONLINE_PLAY_CONSENT_TEXT, &state) &&
             state.offset < 0.5f && draw_shows(draw, "Online play lets this game");
        stage = "wheel";
        if (ok && nk_ui_element_rect(ui, PLAYER_UI_ID_ONLINE_PLAY_CONSENT_TEXT, &box)) {
            NkUiEvent wheel;
            memset(&wheel, 0, sizeof(wheel));
            wheel.type = NK_UI_EV_WHEEL;
            wheel.x = box.x + 0.5f * box.w;
            wheel.y = box.y + 0.5f * box.h;
            wheel.dir = NK_UI_DIR_DOWN;
            wheel.down = true;
            nk_ui_push_event(ui, &wheel);
            draw = flow_case_redraw(ui, FLOW_SETTINGS_ONLINE_PLAY_CARD, width, height);
            ok = nk_ui_scroll_state(ui, PLAYER_UI_ID_ONLINE_PLAY_CONSENT_TEXT, &state) &&
                 state.offset > 0.5f;
        } else {
            ok = false;
        }
    }
    if (!ok) {
        fprintf(stderr, "  the card at %d x %d, %d%% text, %s: offset %.1f of %.1f\n", width, height,
                text_pct, stage, (double)state.offset, (double)state.max_offset);
    }
    nk_ui_destroy(ui);
    g_flow_text_size_pct = saved;
    return ok;
}

/* #4756: the Online play card opens with its first line showing: the card itself and its text
   start at the top, with the buttons in view, as the page first opens, with focus on each of
   its buttons in turn, and again after a visit that scrolled the text and another page between.
   Failing before: the card scrolled as one piece and focus on NOT NOW, at its foot, scrolled it
   to the foot too, cutting off the top. */
static bool online_play_card_opens_at_top(int width, int height, int text_pct) {
    static const NkUiId buttons[] = {PLAYER_UI_ID_ONLINE_PLAY_NOT_NOW,
                                     PLAYER_UI_ID_ONLINE_PLAY_TURN_ON,
                                     PLAYER_UI_ID_ONLINE_PLAY_CHANGE_SERVER};
    NkUi *ui = NULL;
    const NkUiDrawList *draw;
    NkUiScrollState card;
    NkUiScrollState text;
    NkUiEvent page;
    const char *why = "";
    bool ok;
    int saved = g_flow_text_size_pct;
    memset(&card, 0, sizeof(card));
    memset(&text, 0, sizeof(text));
    g_flow_text_size_pct = text_pct;
    draw = flow_case_layout(FLOW_SETTINGS_ONLINE_PLAY_CARD, width, height, &ui);
    ok = draw != NULL && ui != NULL;
    for (int visit = 0; ok && visit < 2; ++visit) {
        for (size_t b = 0u; ok && b < sizeof(buttons) / sizeof(buttons[0]); ++b) {
            nk_ui_focus(ui, buttons[b]);
            for (int i = 0; i < 3; ++i) {
                draw = flow_case_redraw(ui, FLOW_SETTINGS_ONLINE_PLAY_CARD, width, height);
            }
            if (!nk_ui_scroll_state(ui, FLOW_ID_CARD, &card) || card.offset > 0.5f) {
                why = "the card is scrolled";
                ok = false;
            } else if (nk_ui_scroll_state(ui, PLAYER_UI_ID_ONLINE_PLAY_CONSENT_TEXT, &text) &&
                       text.offset > 0.5f) {
                why = "the text is scrolled";
                ok = false;
            } else if (!draw_shows(draw, "Online play lets this game") ||
                       !draw_shows(draw, "relay-usa.arenaanywhere.site") ||
                       !draw_shows(draw, "TURN ON") || !draw_shows(draw, "NOT NOW") ||
                       !draw_shows(draw, "CHANGE SERVER")) {
                why = "the first lines or the buttons are cut off";
                ok = false;
            }
        }
        if (ok && visit == 0) {
            /* A visit that scrolled the text, and the Online play page after it. */
            memset(&page, 0, sizeof(page));
            page.type = NK_UI_EV_PAGE;
            page.down = true;
            page.dir = NK_UI_DIR_RIGHT;
            for (int i = 0; i < 3; ++i) {
                nk_ui_push_event(ui, &page);
                draw = flow_case_redraw(ui, FLOW_SETTINGS_ONLINE_PLAY_CARD, width, height);
            }
            for (int i = 0; i < 2; ++i) {
                draw = flow_case_redraw(ui, FLOW_SETTINGS_ONLINE_PLAY, width, height);
            }
        }
    }
    if (!ok) {
        fprintf(stderr, "  the card at %d x %d, %d%% text: %s (card %.1f of %.1f, text %.1f of %.1f)\n",
                width, height, text_pct, why, (double)card.offset, (double)card.max_offset,
                (double)text.offset, (double)text.max_offset);
    }
    if (ui != NULL) nk_ui_destroy(ui);
    g_flow_text_size_pct = saved;
    return ok;
}

/* #1139: focus moving down the picker at 960 x 540 with Larger (150%) text to a row below the
   list's edge brings the whole row into view: its name, its host and where it is. */
static bool online_play_picker_row_reveals(void) {
    NkUi *ui = NULL;
    const NkUiDrawList *draw;
    bool ok;
    int saved = g_flow_text_size_pct;
    g_flow_text_size_pct = 150;
    draw = flow_case_layout(FLOW_SETTINGS_ONLINE_PLAY_SERVERS, 960, 540, &ui);
    ok = draw != NULL && ui != NULL && !draw_shows(draw, "relay-long.example.invalid");
    if (ok) {
        nk_ui_focus(ui, PLAYER_UI_ID_ONLINE_PLAY_SERVER_BASE + 6u);
        for (int i = 0; i < 3; ++i) {
            draw = flow_case_redraw(ui, FLOW_SETTINGS_ONLINE_PLAY_SERVERS, 960, 540);
        }
        ok = draw_shows(draw, "An example relay") &&
             draw_shows(draw, "relay-long.example.invalid") &&
             !draw_shows(draw, "FROM THE DOWNLOADED LIST");
    }
    nk_ui_destroy(ui);
    g_flow_text_size_pct = saved;
    return ok;
}

/* #1139: on the Online play page at 960 x 540 with Larger (150%) text, NEW CONSOLE ID focused
   and in view; its press adds a notice above the buttons, and the button stays wholly inside the
   card after it. */
static bool online_play_console_button_stays_in_view(void) {
    NkUi *ui = NULL;
    const NkUiDrawList *draw;
    NkUiRect card = {0.0f, 0.0f, 0.0f, 0.0f};
    NkUiRect button = {0.0f, 0.0f, 0.0f, 0.0f};
    bool ok;
    int saved = g_flow_text_size_pct;
    g_flow_text_size_pct = 150;
    g_online_play_note = NULL;
    draw = flow_case_layout(FLOW_SETTINGS_ONLINE_PLAY, 960, 540, &ui);
    ok = draw != NULL && ui != NULL;
    if (ok) {
        nk_ui_focus(ui, PLAYER_UI_ID_SETTINGS_CONSOLE_ID);
        for (int i = 0; i < 2; ++i) {
            draw = flow_case_redraw(ui, FLOW_SETTINGS_ONLINE_PLAY, 960, 540);
        }
        g_online_play_note = "New console ID made. Games use it from the next one you start.";
        for (int i = 0; i < 3; ++i) {
            draw = flow_case_redraw(ui, FLOW_SETTINGS_ONLINE_PLAY, 960, 540);
        }
        ok = draw_shows(draw, "New console ID made.") &&
             nk_ui_element_rect(ui, FLOW_ID_CARD, &card) &&
             nk_ui_element_rect(ui, PLAYER_UI_ID_SETTINGS_CONSOLE_ID, &button) &&
             button.y >= card.y - 0.5f && button.y + button.h <= card.y + card.h + 0.5f;
        if (!ok) {
            fprintf(stderr, "  NEW CONSOLE ID at y %.1f to %.1f, the card shows %.1f to %.1f\n",
                    (double)button.y, (double)(button.y + button.h), (double)card.y,
                    (double)(card.y + card.h));
        }
    }
    g_online_play_note = NULL;
    nk_ui_destroy(ui);
    g_flow_text_size_pct = saved;
    return ok;
}

/* Whether `rect` lies wholly inside `view`, to the half pixel. */
static bool rect_inside(NkUiRect rect, NkUiRect view) {
    return rect.y >= view.y - 0.5f && rect.y + rect.h <= view.y + view.h + 0.5f &&
           rect.x >= view.x - 0.5f && rect.x + rect.w <= view.x + view.w + 0.5f;
}

/* Whether the focus ring drawn round `focused` (the border pieces drawn for it, the outermost
   `grow` logical px outside the element `rect`) crosses a line of text that shows and is not
   inside that element: a line under or over the row, not the row's own. Names what it
   crosses. The ring must be drawn where the element is: the UI's motion cut (Reduce motion),
   as the clock of these tests does not move. */
static bool ring_crosses_other_text(const NkUiDrawList *draw, NkUiId focused, NkUiRect rect,
                                    float grow) {
    float outer[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float inner[4];
    float scale;
    bool any = false;
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &draw->cmd[i];
        if (cmd->kind != NK_UI_DRAW_BORDER || cmd->element_id != focused) continue;
        if (!any || (float)cmd->bounds[0] < outer[0]) outer[0] = (float)cmd->bounds[0];
        if (!any || (float)cmd->bounds[1] < outer[1]) outer[1] = (float)cmd->bounds[1];
        if (!any || (float)cmd->bounds[2] > outer[2]) outer[2] = (float)cmd->bounds[2];
        if (!any || (float)cmd->bounds[3] > outer[3]) outer[3] = (float)cmd->bounds[3];
        any = true;
    }
    if (!any || rect.w <= 0.0f) return false;
    /* Device px per logical px, from the ring's own width. */
    scale = (outer[2] - outer[0]) / (rect.w + 2.0f * grow);
    inner[0] = outer[0] + grow * scale;
    inner[1] = outer[1] + grow * scale;
    inner[2] = outer[2] - grow * scale;
    inner[3] = outer[3] - grow * scale;
    for (uint32_t i = 0u; i < draw->ncmd; ++i) {
        const NkUiDrawCmd *text = &draw->cmd[i];
        const NkUiTextRun *run;
        if (text->kind != NK_UI_DRAW_TEXT || !command_shows(text)) continue;
        run = (const NkUiTextRun *)text->custom;
        if (run == NULL || run->length == 0u) continue;
        if ((float)text->clip[0] >= inner[0] - 0.5f && (float)text->clip[2] <= inner[2] + 0.5f &&
            (float)text->clip[1] >= inner[1] - 0.5f && (float)text->clip[3] <= inner[3] + 0.5f) {
            continue; /* the row's own text */
        }
        for (uint32_t k = 0u; k < draw->ncmd; ++k) {
            const NkUiDrawCmd *piece = &draw->cmd[k];
            if (piece->kind != NK_UI_DRAW_BORDER || piece->element_id != focused ||
                !command_shows(piece)) {
                continue;
            }
            if (text->clip[0] < piece->clip[2] && text->clip[2] > piece->clip[0] &&
                text->clip[1] < piece->clip[3] && text->clip[3] > piece->clip[1]) {
                report_misfit("the focus ring crosses", text);
                return true;
            }
        }
    }
    return false;
}
/* Whether a run of text that shows is cut by a scroll container's edge: it shows, but only in
   part, above or below. */
static bool draw_cuts_a_line(const NkUiDrawList *draw) {
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &draw->cmd[i];
        const NkUiTextRun *run = cmd->kind == NK_UI_DRAW_TEXT ? (const NkUiTextRun *)cmd->custom
                                                              : NULL;
        if (run == NULL || !command_shows(cmd)) continue;
        if (cmd->clip[1] > cmd->bounds[1] + 1 || cmd->clip[3] < cmd->bounds[3] - 1) {
            report_misfit("a line cut by the list's edge", cmd);
            return true;
        }
    }
    return false;
}

/* #1139, the picker's look (owner review of 2026-11-20): one row per server across the list,
   and the list scrolls inside the card. At 960 x 540 and 1280 x 720 with 100% text every
   shipped server and the own server's row show whole without scrolling; at every text size,
   Online play on and off, every row is reachable and focus brings its whole hit box inside
   the list (or, where the list cannot hold two rows, the card); scrolled from top to foot no
   line is ever cut at the list's edge; and at 150% the list scrolls with its bar showing. */
static void test_online_play_picker_rows(void) {
    static const struct { int w; int h; } sizes[] = {{960, 540}, {1280, 720}};
    static const int text_sizes[] = {100, 125, 150};
    const int saved = g_flow_text_size_pct;
    for (int off = 0; off < 2; ++off) {
        g_online_play_picker_off = off != 0;
        for (size_t t = 0u; t < sizeof(text_sizes) / sizeof(text_sizes[0]); ++t) {
            g_flow_text_size_pct = text_sizes[t];
            for (size_t z = 0u; z < sizeof(sizes) / sizeof(sizes[0]); ++z) {
                const int w = sizes[z].w;
                const int h = sizes[z].h;
                NkUi *ui = NULL;
                const NkUiDrawList *draw =
                    flow_case_layout(FLOW_SETTINGS_ONLINE_PLAY_SERVERS, w, h, &ui);
                NkUiId controls[16];
                size_t control_count = 0u;
                NkUiScrollState state;
                NkUiRect view;
                NkUiRect rect;
                NkUiRect panel;
                bool whole = draw != NULL && ui != NULL;
                bool reachable = whole;
                bool uncut = whole;
                bool ring_clear = whole;
                char message[200];
                /* The ring jumps to the focused control (Reduce motion): this clock stands. */
                if (ui != NULL) set_still_prefs(ui, nk_ui_prompt_style(ui));
                for (NkUiId i = 0u; i < (off ? 5u : 7u); ++i) {
                    controls[control_count++] = PLAYER_UI_ID_ONLINE_PLAY_SERVER_BASE + i;
                    if (i == 4u) {
                        controls[control_count++] = PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_SERVER;
                        controls[control_count++] = PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_PORT;
                    }
                }
                if (text_sizes[t] == 100 && whole) {
                    /* Unscrolled: the shipped rows, the own row and its Port offset whole. */
                    whole = nk_ui_element_rect(ui, ONLINE_PLAY_TEST_LIST, &view);
                    for (size_t c = 0u; whole && c < 7u; ++c) {
                        /* Each row, and Port offset, at least 44 px high (ACCESSIBILITY.md). */
                        whole = nk_ui_element_rect(ui, controls[c], &rect) &&
                                rect_inside(rect, view) && rect.h >= 44.0f - 0.01f;
                        if (!whole) {
                            fprintf(stderr, "  %08X at y %.1f to %.1f, the list shows %.1f to "
                                    "%.1f\n", (unsigned)controls[c], (double)rect.y,
                                    (double)(rect.y + rect.h), (double)view.y,
                                    (double)(view.y + view.h));
                        }
                    }
                    /* The card itself does not scroll: the list takes what it leaves. */
                    if (whole && nk_ui_scroll_state(ui, FLOW_ID_CARD, &state) &&
                        state.max_offset > 0.5f) {
                        fprintf(stderr, "  the card scrolls by %.1f\n", (double)state.max_offset);
                        whole = false;
                    }
                    /* The hint under the intro (owner, 2026-11-20) is there too. */
                    /* The own server's caption whole too, in the list's view, with at least
                       the list's padding (8 px) between it and the panel's bottom edge. */
                    if (whole && !(nk_ui_element_rect(ui, ONLINE_PLAY_TEST_OWN_CAPTION, &rect) &&
                                   nk_ui_element_rect(ui, ONLINE_PLAY_TEST_PANEL, &panel) &&
                                   rect_inside(rect, view) &&
                                   rect.y + rect.h <= panel.y + panel.h - 8.0f + 0.5f)) {
                        fprintf(stderr, "  own caption at y %.1f to %.1f, the list shows %.1f to "
                                "%.1f, the panel ends at %.1f\n", (double)rect.y,
                                (double)(rect.y + rect.h), (double)view.y,
                                (double)(view.y + view.h), (double)(panel.y + panel.h));
                        whole = false;
                    }
                    whole = whole && draw_shows(draw, "Everyone you play with") &&
                            draw_shows(draw, "faster.") &&
                            draw_shows(draw, "relay-asia.arenaanywhere.site") &&
                            draw_shows(draw, "Other server") &&
                            draw_shows(draw, "host[:lobby_port[,data_port]]");
                    (void)snprintf(message, sizeof(message),
                                   "at %d x %d with 100%% text and Online play %s the picker "
                                   "shows every shipped server and the own server's row and caption whole, "
                                   "unscrolled", w, h, off ? "off" : "on");
                    CHECK(whole, message);
                }
                if (text_sizes[t] == 150 && ui != NULL) {
                    (void)snprintf(message, sizeof(message),
                                   "at %d x %d with 150%% text and Online play %s the picker's "
                                   "list scrolls, its bar showing", w, h, off ? "off" : "on");
                    CHECK(nk_ui_scroll_state(ui, ONLINE_PLAY_TEST_LIST, &state) &&
                              state.max_offset > 0.5f &&
                              nk_ui_element_rect(ui, nk_ui_child_id(ONLINE_PLAY_TEST_TRACK, 2u),
                                                 &rect) && rect.h > 0.0f,
                          message);
                }
                for (size_t c = 0u; reachable && c < control_count; ++c) {
                    NkUiId scroller = ONLINE_PLAY_TEST_LIST;
                    nk_ui_focus(ui, controls[c]);
                    for (int f = 0; f < 3; ++f) {
                        draw = flow_case_redraw(ui, FLOW_SETTINGS_ONLINE_PLAY_SERVERS, w, h);
                    }
                    if (!nk_ui_scroll_state(ui, scroller, &state) || state.max_offset <= 0.5f) {
                        scroller = FLOW_ID_CARD;
                    }
                    reachable = nk_ui_focused(ui) == controls[c] &&
                                nk_ui_element_rect(ui, scroller, &view) &&
                                nk_ui_element_rect(ui, controls[c], &rect) &&
                                rect_inside(rect, view) && !draw_cuts_a_line(draw);
                    /* Its focus ring crosses no line of text outside it (review of
                       2026-11-20: the own row's note was under its ring). */
                    if (reachable &&
                        ring_crosses_other_text(draw, controls[c], rect,
                                                NK_UI_FOCUS_RING_GAP + NK_UI_FOCUS_RING_WIDTH)) {
                        fprintf(stderr, "  with focus on %08X\n", (unsigned)controls[c]);
                        ring_clear = false;
                    }
                    if (!reachable) {
                        fprintf(stderr, "  focus on %08X: at y %.1f to %.1f, %08X shows %.1f to "
                                "%.1f\n", (unsigned)controls[c], (double)rect.y,
                                (double)(rect.y + rect.h), (unsigned)scroller, (double)view.y,
                                (double)(view.y + view.h));
                    }
                }
                (void)snprintf(message, sizeof(message),
                               "at %d x %d with %d%% text and Online play %s focus reaches every "
                               "picker row, the own server's and Port offset, each wholly inside "
                               "the list", w, h, text_sizes[t], off ? "off" : "on");
                CHECK(reachable, message);
                (void)snprintf(message, sizeof(message),
                               "at %d x %d with %d%% text and Online play %s no picker row's "
                               "focus ring crosses a line of text outside the row", w, h,
                               text_sizes[t], off ? "off" : "on");
                CHECK(ring_clear, message);
                if (off && ui != NULL) {
                    /* PPSSPP's list is not shown with Online play off, though the model holds
                       it: its rows have no place, and Down from the own server's row and from
                       Port offset reaches neither. */
                    bool absent = !nk_ui_element_rect(ui, PLAYER_UI_ID_ONLINE_PLAY_SERVER_BASE + 5u,
                                                      &rect) &&
                                  !nk_ui_element_rect(ui, PLAYER_UI_ID_ONLINE_PLAY_SERVER_BASE + 6u,
                                                      &rect);
                    static const NkUiId from[] = {PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_SERVER,
                                                  PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_PORT};
                    for (size_t k = 0u; absent && k < 2u; ++k) {
                        NkUiEvent down_key;
                        memset(&down_key, 0, sizeof(down_key));
                        down_key.type = NK_UI_EV_NAV;
                        down_key.dir = NK_UI_DIR_DOWN;
                        down_key.down = true;
                        nk_ui_focus(ui, from[k]);
                        (void)flow_case_redraw(ui, FLOW_SETTINGS_ONLINE_PLAY_SERVERS, w, h);
                        nk_ui_push_event(ui, &down_key);
                        (void)flow_case_redraw(ui, FLOW_SETTINGS_ONLINE_PLAY_SERVERS, w, h);
                        absent = nk_ui_focused(ui) != PLAYER_UI_ID_ONLINE_PLAY_SERVER_BASE + 5u &&
                                 nk_ui_focused(ui) != PLAYER_UI_ID_ONLINE_PLAY_SERVER_BASE + 6u &&
                                 !nk_ui_element_rect(ui, PLAYER_UI_ID_ONLINE_PLAY_SERVER_BASE + 5u,
                                                     &rect);
                    }
                    (void)snprintf(message, sizeof(message),
                                   "at %d x %d with %d%% text and Online play off PPSSPP's list's "
                                   "rows are neither laid out nor reached by Down", w, h,
                                   text_sizes[t]);
                    CHECK(absent, message);
                }
                /* From the top to the foot, a third of a view at a time: no line cut. */
                if (uncut && nk_ui_scroll_state(ui, ONLINE_PLAY_TEST_LIST, &state) &&
                    state.max_offset > 0.5f) {
                    for (float at = 0.0f; uncut && at <= state.max_offset + 0.5f;
                         at += state.viewport / 3.0f) {
                        nk_ui_focus(ui, PLAYER_UI_ID_SETTINGS_BACK);
                        nk_ui_scroll_to(ui, ONLINE_PLAY_TEST_LIST, at);
                        for (int f = 0; f < 3; ++f) {
                            draw = flow_case_redraw(ui, FLOW_SETTINGS_ONLINE_PLAY_SERVERS, w, h);
                        }
                        uncut = !draw_cuts_a_line(draw);
                    }
                }
                (void)snprintf(message, sizeof(message),
                               "at %d x %d with %d%% text and Online play %s no line of the "
                               "picker is cut at the list's edge, scrolled top to foot", w, h,
                               text_sizes[t], off ? "off" : "on");
                CHECK(uncut, message);
                if (ui != NULL) nk_ui_destroy(ui);
            }
        }
    }
    g_online_play_picker_off = false;
    g_flow_text_size_pct = saved;
}

/* One click (press and release in one frame) at x, y on the picker at width x height. */
static PlayerUiAction online_play_picker_click(NkUi *ui, float x, float y, int width,
                                               int height) {
    NkUiViewport viewport = launcher_viewport(width, height, 1.0f);
    NkUiScale scale;
    NkUiEvent pointer;
    PlayerUiAction action;
    viewport.text_size_pct = g_flow_text_size_pct;
    scale = nk_ui_scale_for_viewport(&viewport);
    memset(&pointer, 0, sizeof(pointer));
    pointer.type = NK_UI_EV_POINTER;
    pointer.x = x;
    pointer.y = y;
    pointer.down = true;
    nk_ui_push_event(ui, &pointer);
    pointer.down = false;
    nk_ui_push_event(ui, &pointer);
    g_flow_width = scale.logical_w;
    g_flow_height = scale.logical_h;
    nk_ui_begin(ui, 0.0);
    action = draw_flow_case(ui, FLOW_SETTINGS_ONLINE_PLAY_SERVERS);
    (void)end_frame(ui);
    g_flow_width = 1280.0f;
    g_flow_height = 800.0f;
    return action;
}

/* Review of #2832 at 5c7468852: a row the list cuts is drawn blank, and a click on the strip
   of it that shows at the list's edge opens nothing (the player has not seen the server it
   names); the press focuses the row, which comes into view whole, and a click on it then opens
   it. Failing-before: the click on the blank strip opened that server's card. Also: with no
   list naming the server in use (typed in, or from PPSSPP's list while it is not loaded), the
   own row and the Online play page call it "Other server", with Current alone marking it in use. */
static void test_online_play_picker_cut_row_click(void) {
    static char dump[CASE_DUMP_CAP];
    static const struct { int w; int h; } sizes[] = {{960, 540}, {1280, 720}};
    const int saved = g_flow_text_size_pct;
    g_flow_text_size_pct = 150;
    for (size_t z = 0u; z < sizeof(sizes) / sizeof(sizes[0]); ++z) {
        const int w = sizes[z].w;
        const int h = sizes[z].h;
        NkUi *ui = NULL;
        NkUiId controls[9];
        size_t control_count = 0u;
        NkUiId hit = 0u;
        NkUiRect view;
        NkUiRect rect;
        NkUiScrollState state;
        PlayerUiAction first;
        PlayerUiAction second;
        char message[200];
        bool shown = false;
        (void)flow_case_layout(FLOW_SETTINGS_ONLINE_PLAY_SERVERS, w, h, &ui);
        for (NkUiId i = 0u; i < 7u; ++i) {
            controls[control_count++] = PLAYER_UI_ID_ONLINE_PLAY_SERVER_BASE + i;
            if (i == 4u) {
                controls[control_count++] = PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_SERVER;
                controls[control_count++] = PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_PORT;
            }
        }
        if (ui == NULL) {
            CHECK(false, "lay out the picker for the cut-row click");
            continue;
        }
        /* Scrolled a little at a time, focus on Back, until the list's foot cuts a control
           with at least 3 px of it showing. */
        nk_ui_focus(ui, PLAYER_UI_ID_SETTINGS_BACK);
        for (float at = 0.0f; hit == 0u && nk_ui_scroll_state(ui, ONLINE_PLAY_TEST_LIST, &state) &&
                              at <= state.max_offset + 0.5f;
             at += 3.0f) {
            nk_ui_scroll_to(ui, ONLINE_PLAY_TEST_LIST, at);
            for (int f = 0; f < 2; ++f) {
                (void)flow_case_redraw(ui, FLOW_SETTINGS_ONLINE_PLAY_SERVERS, w, h);
            }
            if (!nk_ui_element_rect(ui, ONLINE_PLAY_TEST_LIST, &view)) break;
            for (size_t c = 0u; hit == 0u && c < control_count; ++c) {
                if (nk_ui_element_rect(ui, controls[c], &rect) &&
                    rect.y < view.y + view.h - 3.0f && rect.y + rect.h > view.y + view.h + 0.5f) {
                    hit = controls[c];
                }
            }
        }
        (void)snprintf(message, sizeof(message),
                       "at %d x %d with 150%% text the list's foot cuts a row (the case the "
                       "click needs)", w, h);
        CHECK(hit != 0u, message);
        if (hit != 0u) {
            first = online_play_picker_click(ui, rect.x + 0.5f * rect.w,
                                             0.5f * (rect.y + view.y + view.h), w, h);
            (void)snprintf(message, sizeof(message),
                           "at %d x %d a click on the cut strip of %08X at the list's foot opens "
                           "nothing", w, h, (unsigned)hit);
            CHECK(first.kind == PLAYER_UI_ACTION_NONE, message);
            for (int f = 0; f < 3; ++f) {
                (void)flow_case_redraw(ui, FLOW_SETTINGS_ONLINE_PLAY_SERVERS, w, h);
            }
            shown = nk_ui_focused(ui) == hit && nk_ui_element_rect(ui, hit, &rect) &&
                    nk_ui_element_rect(ui, ONLINE_PLAY_TEST_LIST, &view) &&
                    rect_inside(rect, view);
            (void)snprintf(message, sizeof(message),
                           "at %d x %d that click focuses the row and brings it into view whole",
                           w, h);
            CHECK(shown, message);
            if (shown) {
                second = online_play_picker_click(ui, rect.x + 0.5f * rect.w,
                                                  rect.y + 0.5f * rect.h, w, h);
                (void)snprintf(message, sizeof(message),
                               "at %d x %d a click on the row, now in view, opens it", w, h);
                CHECK(second.kind != PLAYER_UI_ACTION_NONE, message);
            }
        }
        nk_ui_destroy(ui);
    }
    g_flow_text_size_pct = 100;
    g_online_play_host = "relay-gone.example.invalid";
    CHECK(flow_case_fits(FLOW_SETTINGS_ONLINE_PLAY_SERVERS, 1280, 720, dump, sizeof(dump)) &&
              strstr(dump, "Other server") != NULL &&
              strstr(dump, "relay-gone.example.invalid") != NULL &&
              strstr(dump, "Server in use") == NULL && strstr(dump, "Your own server") == NULL,
          "a server in use that no list names is on the own row, \"Other server\"");
    CHECK(flow_case_fits(FLOW_SETTINGS_ONLINE_PLAY, 1280, 720, dump, sizeof(dump)) &&
              strstr(dump, "Other server. Choose to pick another.") != NULL &&
              strstr(dump, "A community server: Nakagawa does not run it") == NULL &&
              strstr(dump, "Server in use") == NULL && strstr(dump, "Your own server") == NULL,
          "the Online play page names a server no list names \"Other server\"");
    /* Empty, the own row is "Other server" too. */
    CHECK(dump_flow_case(FLOW_SETTINGS_ONLINE_PLAY_SERVERS, dump, sizeof(dump)) &&
              strstr(dump, "Other server") != NULL && strstr(dump, "Your own server") == NULL,
          "the empty own row is \"Other server\"");
    g_online_play_host = NULL;
    g_flow_text_size_pct = saved;
}

/* The text drawn for element `id` with its line breaks taken out, in `out`; false where none is
   drawn. */
static bool draw_text_of(const NkUiDrawList *draw, NkUiId id, char *out, size_t cap) {
    size_t n = 0u;
    bool found = false;
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
        const NkUiTextRun *run = draw->cmd[i].kind == NK_UI_DRAW_TEXT
                                     ? (const NkUiTextRun *)draw->cmd[i].custom : NULL;
        if (run == NULL || run->text == NULL || draw->cmd[i].element_id != id) continue;
        /* A wrapped text is drawn one run per line. */
        for (size_t at = 0u; at < run->length && n + 1u < cap; ++at) {
            if (run->text[at] != '\n') out[n++] = run->text[at];
        }
        found = true;
    }
    if (cap > 0u) out[n] = '\0';
    return found;
}

/* The union of the text runs drawn for `id`, in layout units; false when none is drawn. A text
   run has no layout element of its own, so its rect comes from its drawn runs (device px). */
static bool drawn_text_rect(NkUi *ui, const NkUiDrawList *draw, int pixel_w, NkUiId id,
                            NkUiRect *out, bool *clipped) {
    float px = (float)pixel_w / nk_ui_layout_width(ui);
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    bool any = false;
    *clipped = false;
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &draw->cmd[i];
        if (cmd->kind != NK_UI_DRAW_TEXT || cmd->element_id != id) continue;
        if (!any || cmd->bounds[0] < x0) x0 = cmd->bounds[0];
        if (!any || cmd->bounds[1] < y0) y0 = cmd->bounds[1];
        if (!any || cmd->bounds[2] > x1) x1 = cmd->bounds[2];
        if (!any || cmd->bounds[3] > y1) y1 = cmd->bounds[3];
        if (cmd->clip[0] > cmd->bounds[0] || cmd->clip[1] > cmd->bounds[1] ||
            cmd->clip[2] < cmd->bounds[2] || cmd->clip[3] < cmd->bounds[3]) {
            *clipped = true;
        }
        any = true;
    }
    if (!any || !(px > 0.0f)) return false;
    out->x = (float)x0 / px;
    out->y = (float)y0 / px;
    out->w = (float)(x1 - x0) / px;
    out->h = (float)(y1 - y0) / px;
    return true;
}

static bool same_rect(NkUiRect a, NkUiRect b) {
    return fabsf(a.x - b.x) < 0.01f && fabsf(a.y - b.y) < 0.01f &&
           fabsf(a.w - b.w) < 0.01f && fabsf(a.h - b.h) < 0.01f;
}

/* #2151 (owner decision): a render notice (Vulkan on the CPU, missing graphics features) puts
   only a GRAPHICS NOTE indicator on its library card, a badge at the art's top right on a disc
   card (beside Ace when it has one) or a word in a demo card's status line, and every card keeps
   the size it has without a notice. The card keeps its package status and never draws the
   notice's own sentences; the title page carries those (test_title_render_notice_full_text). */
static void test_library_render_notices(void) {
    static char dump[CASE_DUMP_CAP];
    static const char *const notices[] = {
        "Graphics features unavailable: anisotropic filtering, fragment storage.",
        "Vulkan is running on the CPU.",
        "Vulkan is running on the CPU. Graphics features unavailable: "
        "anisotropic filtering, fragment storage."
    };
    static const int text_sizes[] = {100, 150};
    for (size_t t = 0u; t < sizeof(text_sizes) / sizeof(text_sizes[0]); ++t) {
        /* kind 0: a disc card; 1: a disc card with the Ace badge; 2: a demo card. */
        for (int kind = 0; kind < 3; ++kind) {
            for (size_t n = 0u; n < sizeof(notices) / sizeof(notices[0]); ++n) {
                bool demo = kind == 2;
                NkUiConfig config;
                NkUiTextBackend text = screen_test_text_backend();
                NkUiViewport viewport = {960, 800, 1.0f, 0, 100, 1280.0f, 720.0f};
                PlayerUiTitle titles[4];
                PlayerUiLibraryModel model;
                const NkUiDrawList *draw = NULL;
                size_t index = demo ? 0u : 3u;  /* a lower grid row, or a demo before another */
                NkUiId card = PLAYER_UI_ID_LIBRARY_ITEM(index);
                NkUiId mark = demo ? nk_ui_child_id(card, 6u)
                                   : nk_ui_child_id(nk_ui_child_id(card, 14u), 1u);
                NkUiRect plain[4], card_rect = {0}, mark_rect = {0};
                bool clipped = false;
                char shown[256], status[96];
                memset(&config, 0, sizeof(config));
                config.host = NK_UI_HOST_LAUNCHER;
                config.text = &text;
                NkUi *ui = screen_ui_create(&config);
                CHECK(ui != NULL, "create a library render-notice context");
                if (!ui) continue;
                viewport.text_size_pct = text_sizes[t];
                nk_ui_set_viewport(ui, &viewport);
                for (size_t i = 0u; i < 4u; ++i) {
                    titles[i] = k_titles[i];
                    titles[i].library_status = "Ready";
                    titles[i].status_marker = NULL;
                }
                if (kind == 1) titles[index].play_badge = "Ace";
                if (demo) titles[0].is_demo = titles[3].is_demo = true;
                memset(&model, 0, sizeof(model));
                model.titles = titles;
                model.title_count = 4u;
                model.logical_width = 960.0f;
                model.logical_height = 800.0f;
                (void)player_ui_library_page_size_at(960.0f, 800.0f,
                    (float)text_sizes[t] / 100.0f, false, demo ? 2u : 0u, &model.columns);
                model.page_size = 4u;
                /* Without a notice: each card's size, and no indicator. */
                (void)library_frame_dump(ui, &model, NULL);
                nk_ui_focus(ui, card);
                for (int frame = 0; frame < 3; ++frame) {
                    nk_ui_begin(ui, 0.0);
                    (void)player_ui_screen_library(ui, &model);
                    draw = end_frame(ui);
                }
                bool sized = draw != NULL && g_ended_ok;
                for (size_t i = 0u; i < 4u; ++i) {
                    sized = sized && nk_ui_element_rect(ui, PLAYER_UI_ID_LIBRARY_ITEM(i), &plain[i]);
                }
                CHECK(sized, "the library's cards have a size without a render notice");
                CHECK(draw != NULL && !draw_text_of(draw, mark, shown, sizeof(shown)),
                      "a card without a render notice draws no GRAPHICS NOTE indicator");
                /* With a notice: the same sizes, the indicator, and no notice sentences. */
                titles[index].render_notice = notices[n];
                (void)library_frame_dump(ui, &model, NULL);
                for (int frame = 0; frame < 3; ++frame) {
                    nk_ui_begin(ui, 0.0);
                    (void)player_ui_screen_library(ui, &model);
                    draw = end_frame(ui);
                }
                bool dumped = draw != NULL && g_ended_ok &&
                    dump_frame(ui, dump, sizeof(dump)) < sizeof(dump);
                CHECK(dumped, "dump the library with a render notice");
                for (size_t i = 0u; i < 4u; ++i) {
                    NkUiRect now = {0};
                    CHECK(nk_ui_element_rect(ui, PLAYER_UI_ID_LIBRARY_ITEM(i), &now) &&
                              same_rect(now, plain[i]),
                          "a render notice leaves every library card the size and place it has "
                          "without one");
                }
                CHECK(draw_text_of(draw, mark, shown, sizeof(shown)) &&
                          strcmp(shown, "GRAPHICS NOTE") == 0,
                      "a card with a render notice draws the GRAPHICS NOTE indicator");
                CHECK(nk_ui_element_rect(ui, card, &card_rect) &&
                          drawn_text_rect(ui, draw, viewport.pixel_w, mark, &mark_rect, &clipped) &&
                          rect_inside(mark_rect, card_rect) && !clipped,
                      "the GRAPHICS NOTE indicator is drawn whole inside its card");
                CHECK(dumped && !dump_says(dump, "Vulkan is running") &&
                          !dump_says(dump, "unavailable"),
                      "the library card does not draw the render notice's own sentences");
                CHECK(draw_text_of(draw, nk_ui_child_id(card, demo ? 5u : 8u),
                                   status, sizeof(status)) && strstr(status, "READY") != NULL,
                      "a render notice keeps the card's package status");
                if (kind == 1) {
                    NkUiRect ace = {0};
                    CHECK(draw_text_of(draw, nk_ui_child_id(nk_ui_child_id(card, 13u), 1u),
                                       shown, sizeof(shown)) && strcmp(shown, "ACE") == 0 &&
                              drawn_text_rect(ui, draw, viewport.pixel_w,
                                              nk_ui_child_id(nk_ui_child_id(card, 13u), 1u),
                                              &ace, &clipped) &&
                              rect_inside(ace, card_rect) && !clipped &&
                              ace.x >= mark_rect.x + mark_rect.w,
                          "the Ace badge stays whole at the top right, after the indicator");
                }
                /* Hide, or the next launch, clears the notice and its indicator. */
                titles[index].render_notice = NULL;
                (void)library_frame_dump(ui, &model, NULL);
                nk_ui_begin(ui, 0.0);
                (void)player_ui_screen_library(ui, &model);
                draw = end_frame(ui);
                CHECK(draw != NULL && !draw_text_of(draw, mark, shown, sizeof(shown)),
                      "hiding or clearing the render notice removes the card's indicator");
                nk_ui_destroy(ui);
            }
        }
    }
}

/* #2151: the title page, which a library card's GRAPHICS NOTE leads to, carries the full render
   notice: the CPU sentence and the missing features, as player_app_render_notice composes
   them, at the design text size and at 150%. */
static void test_title_render_notice_full_text(void) {
    static char dump[CASE_DUMP_CAP];
    static const char full[] =
        "Vulkan is running on the CPU, so the game may run slower. Selecting a graphics card "
        "or updating its driver may help. Graphics features unavailable: anisotropic "
        "filtering, fragment storage.";
    static const int text_sizes[] = {100, 150};
    for (size_t t = 0u; t < sizeof(text_sizes) / sizeof(text_sizes[0]); ++t) {
        NkUiConfig config;
        NkUiTextBackend text = screen_test_text_backend();
        NkUiViewport viewport = {1280, 800, 1.0f, 0, 100, 1280.0f, 720.0f};
        PlayerUiTitle fixture = k_titles[6];
        PlayerUiTitleModel title;
        const NkUiDrawList *draw = NULL;
        memset(&config, 0, sizeof(config));
        config.host = NK_UI_HOST_LAUNCHER;
        config.text = &text;
        NkUi *ui = screen_ui_create(&config);
        CHECK(ui != NULL, "create a title render-notice context");
        if (!ui) continue;
        viewport.text_size_pct = text_sizes[t];
        nk_ui_set_viewport(ui, &viewport);
        fixture.render_notice = "Vulkan is running on the CPU.";
        memset(&title, 0, sizeof(title));
        title.title = &fixture;
        title.title_index = 6u;
        title.logical_width = 1280.0f;
        title.logical_height = 800.0f;
        title.render_notice_heading = "Drawn in software";
        title.render_notice_text = full;
        for (int frame = 0; frame < 2; ++frame) {
            nk_ui_begin(ui, 0.0);
            (void)player_ui_screen_title(ui, &title);
            draw = end_frame(ui);
        }
        CHECK(draw != NULL && g_ended_ok && dump_frame(ui, dump, sizeof(dump)) < sizeof(dump) &&
                  dump_says(dump, full) && dump_says(dump, "DRAWN IN SOFTWARE"),
              "the title page carries the full render notice the card's indicator points to");
        nk_ui_destroy(ui);
    }
}

/* Whether PLAY's button and its label are drawn whole, unclipped and inside the window. */
static bool title_play_whole(const NkUiDrawList *draw, int width, int height) {
    bool button = false;
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &draw->cmd[i];
        if (cmd->element_id == PLAYER_UI_ID_TITLE_PRIMARY && cmd->kind == NK_UI_DRAW_RECTANGLE &&
            command_shows(cmd) && cmd->clip[0] == cmd->bounds[0] && cmd->clip[1] == cmd->bounds[1] &&
            cmd->clip[2] == cmd->bounds[2] && cmd->clip[3] == cmd->bounds[3] &&
            cmd->bounds[0] >= 0 && cmd->bounds[1] >= 0 && cmd->bounds[2] <= width &&
            cmd->bounds[3] <= height) {
            button = true;
        }
    }
    return button && draw_shows_whole(draw, "PLAY", width, height);
}

static void test_title_android_inbox_notice(void) {
    /* Last words of each line: a wrapped line is drawn as several runs. The notice's first
       line ends "has not changed."; the steps state adds the warning and the steps. */
    static const char *const steps_ends[] = {"changed.", "build.", "kept.", "play."};
    static const char *const state_ends[] = {"changed.", "build."};
    static const struct { int w, h, pct; } sizes[] = {
        {1280, 720, 100}, {640, 480, 100}, {640, 480, 150}, {960, 540, 150}};
    const NkUiId body = NK_UI_ID(NK_UI_ID_SCREEN_TITLE, 0x000020u);
    int saved = g_flow_text_size_pct;
    NkUi *ui = NULL;
    const NkUiDrawList *draw = NULL;
    for (int c = 0; c < INBOX_CASES; ++c) {
        g_inbox_case = c;
        for (size_t s = 0u; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
            g_flow_text_size_pct = sizes[s].pct;
            /* At rest, before any scrolling: PLAY whole on screen and focused. */
            draw = flow_case_layout(FLOW_PAGE_TITLE_INBOX, sizes[s].w, sizes[s].h, &ui);
            if (!title_play_whole(draw, sizes[s].w, sizes[s].h))
                fprintf(stderr, "  PLAY not whole at rest: notice %d at %d x %d, %d%% text\n", c,
                        sizes[s].w, sizes[s].h, sizes[s].pct);
            CHECK(title_play_whole(draw, sizes[s].w, sizes[s].h),
                  "PLAY is whole on screen at rest with the inbox notice");
            CHECK(draw && ui && nk_ui_focused(ui) == PLAYER_UI_ID_TITLE_PRIMARY,
                  "Play stays the default controller focus");
            nk_ui_destroy(ui);
            ui = NULL;
            /* The notice, its warning and its steps are reached by scrolling, uncut. */
            CHECK(flow_case_text_whole(FLOW_PAGE_TITLE_INBOX, sizes[s].w, sizes[s].h, body,
                                       c == 0 ? steps_ends : state_ends, c == 0 ? 4u : 2u),
                  "the whole inbox notice can be read without truncation");
        }
    }
    g_inbox_case = 0;
    g_flow_text_size_pct = saved;
    draw = flow_case_layout(FLOW_PAGE_TITLE_INBOX, 640, 480, &ui);
    if (ui) {
        NkUiViewport viewport = launcher_viewport(640, 480, 1.0f);
        NkUiScale scale = nk_ui_scale_for_viewport(&viewport);
        NkUiEvent accept = {.type = NK_UI_EV_ACTIVATE, .down = true};
        g_flow_width = scale.logical_w;
        g_flow_height = scale.logical_h;
        nk_ui_push_event(ui, &accept);
        nk_ui_begin(ui, 0.0);
        PlayerUiAction result = draw_flow_case(ui, FLOW_PAGE_TITLE_INBOX);
        (void)end_frame(ui);
        CHECK(result.kind == PLAYER_UI_ACTION_PRIMARY && result.primary == PLAYER_UI_PRIMARY_PLAY,
              "controller activation still plays the installed game");
        g_flow_width = 1280.0f;
        g_flow_height = 800.0f;
        nk_ui_destroy(ui);
    }
}

/* The text run drawn whose text starts with `prefix`; NULL where none is. */
static const NkUiDrawCmd *draw_run_starting(const NkUiDrawList *draw, const char *prefix) {
    const size_t length = strlen(prefix);
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
        const NkUiTextRun *run = draw->cmd[i].kind == NK_UI_DRAW_TEXT
                                     ? (const NkUiTextRun *)draw->cmd[i].custom : NULL;
        if (run != NULL && run->text != NULL && run->length >= length &&
            memcmp(run->text, prefix, length) == 0) {
            return &draw->cmd[i];
        }
    }
    return NULL;
}

/* #1139, the owner's look note of 2026-11-20 ("text at bottom looks a little too close to
   each other"): PPSSPP's list's heading keeps the launcher's gap between blocks (16 px) under
   the last row above it (the Other server row and its Port offset) and the heading-to-text gap
   (8 px) above its status line, at 960 x 540 and 1280 x 720, 100%, 125% and 150% text, the
   list downloaded and its shipped copy. The list is scrolled so the three show; the gaps are
   read from what is drawn, in the window's pixels. */
/* Settings > Online and developer after the RetroAchievements merge (owner look notes of
   2026-11-20): a switch uses its own track, never the fill of the focused
   primary action; Online play's button names its server in parentheses, and a host too wide
   for the button goes whole into the row's sentence (no ellipsis); RetroAchievements'
   "stays off" warning shows only while it is off. */
static void test_online_page_on_state_and_lead(void) {
    static const char k_long_host[] =
        "weekend-league-relay-for-players-who-meet-every-friday-and-sund."
        "the-longest-host-name-this-player-accepts-for-own-serve.example";
    static const char k_warning[] =
        "RetroAchievements stays off until you turn it on and agree to what is sent.";
    for (int pass = 0; pass < 2; ++pass) {
        NkUiConfig config;
        NkUiTextBackend text = screen_test_text_backend();
        PlayerUiSettingsModel model;
        const NkUiDrawList *draw = NULL;
        char value[256];
        static char dump[262144];
        const bool long_host = pass == 1;
        memset(&config, 0, sizeof(config));
        config.host = NK_UI_HOST_LAUNCHER;
        config.text = &text;
        NkUi *ui = screen_ui_create(&config);
        CHECK(ui != NULL, "create UI for the Online and developer on-state checks");
        if (ui == NULL) return;
        set_test_viewport(ui, 1280, 720);
        set_still_prefs(ui, nk_ui_prompt_style(ui));
        memset(&model, 0, sizeof(model));
        model.page = PLAYER_UI_SETTINGS_PAGE_ONLINE;
        model.nickname = "Player";
        model.online_play = true;
        model.online_play_server = long_host ? k_long_host : "socom.cc";
        (void)snprintf(value, sizeof value, "On (%s)", model.online_play_server);
        model.online_play_row_value = value;
        model.download_cover_art = true;
        model.achievements_available = true;
        model.achievements_enabled = long_host;
        model.logical_width = 1280.0f;
        model.logical_height = 720.0f;
        for (int frame = 0; frame < 2; ++frame) {
            nk_ui_begin(ui, 0.0);
            (void)player_ui_screen_settings(ui, &model);
            draw = nk_ui_end(ui);
        }
        CHECK(draw != NULL && nk_ui_dump(ui, dump, sizeof(dump)) > 0u, "Online page dumps");
        if (!long_host) {
            CHECK(strstr(dump, "\"ONLINE PLAY: ON (SOCOM.CC)\"") != NULL &&
                      strstr(dump, "ON: SOCOM") == NULL,
                  "Online play's button names its server in parentheses, one colon");
            CHECK(dump_says(dump, k_warning), "the RetroAchievements warning shows while it is off");
        } else {
            CHECK(strstr(dump, "\"ONLINE PLAY: ON\"") != NULL,
                  "a host too wide for the button leaves it reading ONLINE PLAY: ON");
            {
                /* The sentence breaks inside the host only at line ends: the dump's quoted
                   lines, joined without their spaces, read the host whole. */
                static char joined[sizeof(dump)];
                size_t used = 0u;
                bool quoted = false;
                for (const char *at = dump; *at != '\0' && used + 1u < sizeof(joined); ++at) {
                    if (*at == '"') quoted = !quoted;
                    else if (*at == '\n') quoted = false;
                    else if (quoted && *at != ' ') joined[used++] = *at;
                }
                joined[used] = '\0';
                CHECK(strstr(joined, k_long_host) != NULL &&
                          strstr(dump, "\xE2\x80\xA6") == NULL,
                      "that host shows whole in the row's sentence, and nothing ends in an "
                      "ellipsis");
            }
            CHECK(!dump_says(dump, k_warning),
                  "the RetroAchievements warning is gone once it is on");
        }
        {
            const uint32_t accent = nk_ui_theme(ui)->accent_dark;
            bool filled = false, outlined = false, track = false;
            for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
                const NkUiDrawCmd *cmd = &draw->cmd[i];
                if (cmd->element_id == nk_ui_child_id(PLAYER_UI_ID_SETTINGS_COVER_ART, 4u) &&
                    cmd->kind == NK_UI_DRAW_RECTANGLE && cmd->rgba_pm == accent) track = true;
                if (cmd->element_id != PLAYER_UI_ID_SETTINGS_COVER_ART) continue;
                if (cmd->kind == NK_UI_DRAW_RECTANGLE && cmd->rgba_pm == accent) filled = true;
                if (cmd->kind == NK_UI_DRAW_BORDER && cmd->rgba_pm == accent) outlined = true;
            }
            CHECK(track && !filled && !outlined, "only the cover art track gets the accent");
        }
        nk_ui_destroy(ui);
    }
}

static void test_online_play_list_heading_gaps(void) {
    static const struct { int w; int h; } sizes[] = {{960, 540}, {1280, 720}};
    static const int text_sizes[] = {100, 125, 150};
    const NkUiId own_line = NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x001000u + 0x7E8u);
    const NkUiId heading_box = NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x001000u + 0x7E4u + 2u);
    const int saved = g_flow_text_size_pct;
    for (int shipped = 0; shipped < 2; ++shipped) {
        g_online_play_list_shipped = shipped != 0;
        for (size_t t = 0u; t < sizeof(text_sizes) / sizeof(text_sizes[0]); ++t) {
            g_flow_text_size_pct = text_sizes[t];
            for (size_t z = 0u; z < sizeof(sizes) / sizeof(sizes[0]); ++z) {
                const int w = sizes[z].w;
                const int h = sizes[z].h;
                NkUi *ui = NULL;
                const NkUiDrawList *draw =
                    flow_case_layout(FLOW_SETTINGS_ONLINE_PLAY_SERVERS, w, h, &ui);
                const NkUiDrawCmd *list = NULL;
                const NkUiDrawCmd *heading;
                const NkUiDrawCmd *status;
                NkUiScrollState state;
                NkUiRect view;
                NkUiRect line;
                float scale = 0.0f;
                float above = -1.0f;
                float below = -1.0f;
                char message[240];
                if (draw != NULL && ui != NULL) {
                    set_still_prefs(ui, nk_ui_prompt_style(ui));
                    nk_ui_focus(ui, PLAYER_UI_ID_SETTINGS_BACK);
                    draw = flow_case_redraw(ui, FLOW_SETTINGS_ONLINE_PLAY_SERVERS, w, h);
                    /* Scroll so the heading is at the top of the list (the row above may
                       then be drawn blank; its place is what counts). */
                    if (nk_ui_scroll_state(ui, ONLINE_PLAY_TEST_LIST, &state) &&
                        nk_ui_element_rect(ui, ONLINE_PLAY_TEST_LIST, &view) &&
                        nk_ui_element_rect(ui, heading_box, &line)) {
                        nk_ui_scroll_to(ui, ONLINE_PLAY_TEST_LIST,
                                        state.offset + line.y - view.y - 8.0f);
                        for (int f = 0; f < 3; ++f) {
                            draw = flow_case_redraw(ui, FLOW_SETTINGS_ONLINE_PLAY_SERVERS, w, h);
                        }
                    }
                }
                for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
                    if (draw->cmd[i].kind == NK_UI_DRAW_SCISSOR_START &&
                        draw->cmd[i].element_id == ONLINE_PLAY_TEST_LIST) {
                        list = &draw->cmd[i];
                    }
                }
                heading = draw_run_starting(draw, "PPSSPP'S LIST");
                status = draw_run_starting(draw, shipped ? "Live list unavailable"
                                                         : "Downloaded now");
                if (list != NULL && heading != NULL && status != NULL && ui != NULL &&
                    nk_ui_element_rect(ui, ONLINE_PLAY_TEST_LIST, &view) &&
                    nk_ui_element_rect(ui, own_line, &line) && view.w > 0.0f &&
                    command_shows(heading) && command_shows(status)) {
                    /* Window pixels per layout pixel, from the list's own scissor. */
                    scale = (float)(list->bounds[2] - list->bounds[0]) / view.w;
                    above = (float)heading->bounds[1] -
                            ((float)list->bounds[1] + (line.y + line.h - view.y) * scale);
                    below = (float)(status->bounds[1] - heading->bounds[3]);
                }
                (void)snprintf(message, sizeof(message),
                               "at %d x %d, %d%% text, PPSSPP's list %s: its heading is at "
                               "least 16 px under the last row (%.1f) and its status at least "
                               "8 px under it (%.1f), in layout px",
                               w, h, text_sizes[t], shipped ? "shipped" : "downloaded",
                               scale > 0.0f ? (double)(above / scale) : -1.0,
                               scale > 0.0f ? (double)(below / scale) : -1.0);
                CHECK(scale > 0.0f && above >= (16.0f - 1.0f) * scale &&
                          below >= (8.0f - 1.0f) * scale,
                      message);
                if (ui != NULL) nk_ui_destroy(ui);
            }
        }
    }
    g_online_play_list_shipped = false;
    g_flow_text_size_pct = saved;
}

/* #1139, review of 2026-11-20 ("is it tested how custom servers are shown?"). A server the
   player typed, in each form the player accepts (host; host:lobby_port;
   host:lobby_port,data_port; an IPv4 literal; the longest host, 127 bytes), shows on the own
   row with the host exactly as typed (a host too wide for the row wraps whole, never an
   ellipsis), the row and Port offset whole in the list and inside the window, and Current on
   it, at 960 x 540 and 1280 x 720 with 100% and 150% text. A typed server equal to a shipped
   or listed host marks that row and is not shown a second time on the own row. The card for
   a typed server names the host and both ports a game connects to, and a refused Done in the
   server editor says why. */
static void test_online_play_own_server_shown(void) {
    static char dump[CASE_DUMP_CAP];
    static const char *const forms[] = {
        "relay.example.org", "relay.example.org:40000", "relay.example.org:40000,40001",
        "192.0.2.10",
        ("weekend-league-relay-for-players-who-meet-every-friday-and-sund."
         "the-longest-host-name-this-player-accepts-for-own-serve.example")};
    static const struct { int w; int h; } sizes[] = {{960, 540}, {1280, 720}};
    static const int text_sizes[] = {100, 150};
    const NkUiId own = PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_SERVER;
    const int saved = g_flow_text_size_pct;
    CHECK(strlen(forms[4]) == 127u, "the longest example host is 127 bytes, the field's most");
    for (size_t f = 0u; f < sizeof(forms) / sizeof(forms[0]); ++f) {
        g_online_play_host = forms[f];
        for (size_t t = 0u; t < 2u; ++t) {
            g_flow_text_size_pct = text_sizes[t];
            for (size_t z = 0u; z < 2u; ++z) {
                const int w = sizes[z].w;
                const int h = sizes[z].h;
                NkUi *ui = NULL;
                const NkUiDrawList *draw =
                    flow_case_layout(FLOW_SETTINGS_ONLINE_PLAY_SERVERS, w, h, &ui);
                NkUiScrollState state;
                NkUiRect view;
                NkUiRect row;
                NkUiRect port;
                NkUiRect pill;
                char shown[160];
                char message[240];
                bool ok = draw != NULL && ui != NULL;
                NkUiId scroller = ONLINE_PLAY_TEST_LIST;
                if (ok) {
                    nk_ui_focus(ui, own);
                    for (int i = 0; i < 3; ++i) {
                        draw = flow_case_redraw(ui, FLOW_SETTINGS_ONLINE_PLAY_SERVERS, w, h);
                    }
                    if (!nk_ui_scroll_state(ui, scroller, &state) || state.max_offset <= 0.5f) {
                        scroller = FLOW_ID_CARD;
                    }
                    ok = nk_ui_element_rect(ui, scroller, &view) &&
                         nk_ui_element_rect(ui, own, &row) && rect_inside(row, view) &&
                         nk_ui_element_rect(ui, PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_PORT, &port) &&
                         port.x >= view.x - 0.5f && port.x + port.w <= view.x + view.w + 0.5f &&
                         draw_text_of(draw, nk_ui_child_id(own, 3u), shown, sizeof(shown)) &&
                         strcmp(shown, forms[f]) == 0 &&
                         nk_ui_element_rect(ui, nk_ui_child_id(own, 6u), &pill) &&
                         rect_inside(pill, row) && !draw_cuts_a_line(draw);
                    for (uint32_t i = 0u; ok && i < draw->ncmd; ++i) {
                        const NkUiTextRun *run =
                            draw->cmd[i].kind == NK_UI_DRAW_TEXT
                                ? (const NkUiTextRun *)draw->cmd[i].custom : NULL;
                        ok = run == NULL || !run_ends_in_ellipsis(run);
                    }
                }
                (void)snprintf(message, sizeof(message),
                               "own server form %zu at %d x %d, %d%% text: the own row shows the "
                               "host as typed, whole, with Current, and it and Port offset sit "
                               "whole in the list", f, w, h, text_sizes[t]);
                CHECK(ok, message);
                if (ui != NULL) nk_ui_destroy(ui);
            }
        }
    }
    g_flow_text_size_pct = 100;
    {
        /* A typed server equal to a shipped host, then to a listed one: that row is Current,
           and the own row shows what to type, not the host a second time. */
        static const struct { const char *host; NkUiId row; } same[] = {
            {"relay-usa.arenaanywhere.site", PLAYER_UI_ID_ONLINE_PLAY_SERVER_BASE + 2u},
            {"relay.example.invalid", PLAYER_UI_ID_ONLINE_PLAY_SERVER_BASE + 5u}};
        for (size_t s = 0u; s < 2u; ++s) {
            NkUi *ui = NULL;
            const NkUiDrawList *draw;
            NkUiRect pill;
            char shown[160];
            bool ok;
            g_online_play_host = same[s].host;
            draw = flow_case_layout(FLOW_SETTINGS_ONLINE_PLAY_SERVERS, 1280, 720, &ui);
            ok = draw != NULL && ui != NULL &&
                 draw_text_of(draw, nk_ui_child_id(own, 3u), shown, sizeof(shown)) &&
                 strcmp(shown, "host[:lobby_port[,data_port]]") == 0 &&
                 !nk_ui_element_rect(ui, nk_ui_child_id(own, 6u), &pill);
            if (ok) {
                nk_ui_focus(ui, same[s].row);
                for (int i = 0; i < 3; ++i) {
                    draw = flow_case_redraw(ui, FLOW_SETTINGS_ONLINE_PLAY_SERVERS, 1280, 720);
                }
                ok = nk_ui_element_rect(ui, nk_ui_child_id(same[s].row, 6u), &pill) &&
                     draw_text_of(draw, nk_ui_child_id(own, 3u), shown, sizeof(shown)) &&
                     strcmp(shown, "host[:lobby_port[,data_port]]") == 0;
            }
            CHECK(ok, s == 0u ? "a typed server equal to a shipped host marks that row Current "
                                "and is not shown again on the own row"
                              : "a typed server equal to a listed host marks that row Current "
                                "and is not shown again on the own row");
            if (ui != NULL) nk_ui_destroy(ui);
        }
    }
    /* The card for a typed server names the host and both ports a game connects to. */
    g_online_play_host = "relay.example.org:40000,40001";
    g_online_play_card_host = "relay.example.org";
    g_online_play_card_ports[0] = 40000u;
    g_online_play_card_ports[1] = 40001u;
    CHECK(flow_case_fits(FLOW_SETTINGS_ONLINE_PLAY_CARD, 1280, 720, dump, sizeof(dump)) &&
              dump_says(dump, "Nakagawa connects to relay.example.org on ports 40000 and 40001."),
          "the card for a typed server names its host and both ports");
    g_online_play_card_host = NULL;
    g_online_play_card_ports[0] = g_online_play_card_ports[1] = 0u;
    g_online_play_host = NULL;
    /* PPSSPP's list says once, in its heading, where it came from; no row carries a chip
       that says it again, nor Built in. */
    CHECK(dump_flow_case(FLOW_SETTINGS_ONLINE_PLAY_SERVERS, dump, sizeof(dump)) &&
              strstr(dump, "PPSSPP'S LIST") != NULL && strstr(dump, "SHIPPED COPY") == NULL &&
              strstr(dump, "FROM THE") == NULL && strstr(dump, "BUILT IN") == NULL,
          "the picker's downloaded list is named once in its heading, and no row has a chip "
          "but Current");
    g_online_play_list_shipped = true;
    CHECK(dump_flow_case(FLOW_SETTINGS_ONLINE_PLAY_SERVERS, dump, sizeof(dump)) &&
              strstr(dump, "PPSSPP'S LIST (SHIPPED COPY)") != NULL &&
              strstr(dump, "FROM THE") == NULL,
          "the shipped copy of PPSSPP's list says so once, in its heading");
    g_online_play_list_shipped = false;
    /* A refused Done in the server editor says why, by name. */
    g_server_refused_reason = "it has a path (a '/'): enter the host only";
    CHECK(dump_flow_case(FLOW_NICKNAME_REFUSED, dump, sizeof(dump)) &&
              strstr(dump, "Not used: it has a path") != NULL,
          "the server editor's refused Done names the reason");
    g_server_refused_reason = NULL;
    g_flow_text_size_pct = saved;
}

/* #1139: in the Online play server picker and on the consent card nothing is cut, at the
   960 x 540 minimum and at 1280 x 720, at every text size: no run ends in an ellipsis, scrolled
   through to the end (flow_case_text_whole), and the picker shows every server's whole name and
   whole host, the longest shipped ones among them. */
static void test_online_play_text_is_never_cut(void) {
    static char dump[CASE_DUMP_CAP];
    static const struct { int w; int h; } sizes[] = {{960, 540}, {1280, 720}};
    static const int text_sizes[] = {100, 125, 150};
    static const FlowCase pages[] = {FLOW_SETTINGS_ONLINE_PLAY_SERVERS,
                                     FLOW_SETTINGS_ONLINE_PLAY_CARD,
                                     FLOW_SETTINGS_ACHIEVEMENTS_CARD};
    int saved = g_flow_text_size_pct;
    for (size_t t = 0u; t < sizeof(text_sizes) / sizeof(text_sizes[0]); ++t) {
        g_flow_text_size_pct = text_sizes[t];
        for (size_t s = 0u; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
            for (size_t p = 0u; p < sizeof(pages) / sizeof(pages[0]); ++p) {
                char message[160];
                (void)snprintf(message, sizeof(message),
                               "the Online play %s cuts no text at %d x %d, %d%% text",
                               p == 0u ? "server picker" : "card", sizes[s].w, sizes[s].h,
                               text_sizes[t]);
                CHECK(flow_case_text_whole(pages[p], sizes[s].w, sizes[s].h,
                                           p == 0u ? ONLINE_PLAY_TEST_LIST : FLOW_ID_CARD, NULL,
                                           0u),
                      message);
            }
        }
    }
    {
        /* Scrolled through, each whole name and whole host shows (no run ends in an ellipsis:
           flow_case_text_whole fails on one). */
        static const char *const names[] = {"Socom Adhoc Server (France)", "socom.cc",
                                            "Africa)",
                                            "relay-sa.arenaanywhere.site",
                                            "relay-asia.arenaanywhere.site",
                                            "relay-long.example.invalid",
                                            "Other server", "PORT OFFSET: 10000"};
        g_flow_text_size_pct = 150;
        CHECK(flow_case_fits(FLOW_SETTINGS_ONLINE_PLAY_SERVERS, 960, 540, dump, sizeof(dump)) &&
                  strstr(dump, "\xE2\x80\xA6") == NULL &&
                  flow_case_text_whole(FLOW_SETTINGS_ONLINE_PLAY_SERVERS, 960, 540,
                                       ONLINE_PLAY_TEST_LIST, names,
                                       sizeof(names) / sizeof(names[0])),
              "at 960 x 540 with 150% text no label in the picker is elided: every server's "
              "whole name and whole host, and the own server's row with its Port offset");
        g_flow_text_size_pct = saved;
    }
    {
        /* A player's own server can be a long host with both ports: on the Online play page
           the button then reads SERVER: CHOOSE and the host leads its sentence, and the card
           names it in its first line; neither cuts it, nor runs past the window. */
        static const char *const ends[] = {"my-own-relay-for-the-weekend-league", "27313"};
        static const FlowCase host_pages[] = {FLOW_SETTINGS_ONLINE_PLAY,
                                              FLOW_SETTINGS_ONLINE_PLAY_CARD};
        g_online_play_host =
            "my-own-relay-for-the-weekend-league.players-of-this-game.example.invalid:27312,27313";
        for (size_t t = 0u; t < 2u; ++t) {
            g_flow_text_size_pct = t == 0u ? 100 : 150;
            for (size_t z = 0u; z < sizeof(sizes) / sizeof(sizes[0]); ++z) {
                for (size_t p = 0u; p < 2u; ++p) {
                    char message[160];
                    (void)snprintf(message, sizeof(message),
                                   "the Online play %s shows a long own host whole at %d x %d, "
                                   "%d%% text",
                                   p == 0u ? "page" : "card", sizes[z].w, sizes[z].h,
                                   g_flow_text_size_pct);
                    CHECK(flow_case_fits(host_pages[p], sizes[z].w, sizes[z].h, NULL, 0u) &&
                              flow_case_text_whole(host_pages[p], sizes[z].w, sizes[z].h,
                                                   p == 0u ? FLOW_ID_CARD
                                                           : PLAYER_UI_ID_ONLINE_PLAY_CONSENT_TEXT,
                                                   ends, 2u),
                          message);
                }
            }
        }
        g_flow_text_size_pct = 150;
        CHECK(flow_case_text_whole(FLOW_SETTINGS_ONLINE_PLAY, 960, 540, FLOW_ID_CARD,
                                   (const char *const[]){"SERVER: CHOOSE"}, 1u),
              "a host too long for the Server button reads SERVER: CHOOSE");
        g_online_play_host = NULL;
        g_flow_text_size_pct = saved;
    }
    {
        /* The card names the list host the picker downloads from, says the room name is sent,
           and that a nickname a game saved goes in place of the setting's (review of #2832,
           2026-11-20), whole at the minimum window with Larger text and at 1280 x 720. */
        static const char *const told[] = {"metadata.ppsspp.org", "- The name of the room",
                                           "instead."};
        static const struct { int w; int h; int pct; } at[] = {{960, 540, 150},
                                                               {1280, 720, 100}};
        for (size_t i = 0u; i < sizeof(at) / sizeof(at[0]); ++i) {
            char message[160];
            g_flow_text_size_pct = at[i].pct;
            (void)snprintf(message, sizeof(message),
                           "the Online play card names the list host, the room name and whose "
                           "nickname is sent, whole at %d x %d, %d%% text",
                           at[i].w, at[i].h, at[i].pct);
            CHECK(flow_case_text_whole(FLOW_SETTINGS_ONLINE_PLAY_CARD, at[i].w, at[i].h,
                                       PLAYER_UI_ID_ONLINE_PLAY_CONSENT_TEXT, told,
                                       sizeof(told) / sizeof(told[0])),
                  message);
        }
        g_flow_text_size_pct = saved;
    }
    CHECK(online_play_console_button_stays_in_view(),
          "the notice NEW CONSOLE ID leaves does not push the focused button past the card's "
          "edge at 960 x 540 with 150% text");
    CHECK(online_play_picker_row_reveals(),
          "focus moving to a picker row below the list's edge shows the row whole: its name, "
          "its host and where it comes from");
    CHECK(online_play_card_reads(960, 540, 150, true),
          "Page Up (keyboard) and Page Down, the triggers (pad) and the mouse wheel scroll the "
          "Online play card's list at 960 x 540 with 150% text, which leaves its first lines "
          "and its buttons where they are");
    {
        /* #4756: the owner's window (1872 x 1048), the design size, a large window, the
           minimum window and its larger text sizes. */
        static const struct { int w; int h; int pct; } opens[] = {
            {1872, 1048, 100}, {1280, 800, 100}, {1280, 720, 100}, {960, 540, 100},
            {960, 540, 125}, {960, 540, 150}, {1280, 720, 150}, {1920, 1080, 100}};
        for (size_t i = 0u; i < sizeof(opens) / sizeof(opens[0]); ++i) {
            char message[160];
            (void)snprintf(message, sizeof(message),
                           "the Online play card opens at its first line, with its buttons in "
                           "view, at %d x %d, %d%% text",
                           opens[i].w, opens[i].h, opens[i].pct);
            CHECK(online_play_card_opens_at_top(opens[i].w, opens[i].h, opens[i].pct), message);
        }
    }
}

static void test_game_page_text_is_never_cut(void) {
    static const struct { int w; int h; } sizes[] = {{960, 540}, {960, 544}};
    static const int text_sizes[] = {100, 125, 150};
    static const char *const authentic_ends[] = {"added.", "Hz."};
    static const char *const enhanced_ends[] = {"enlarging.", "Hz."};
    static const char *const ace_ends[] = {"enlarging.", "games.", "Hz."};
    static const struct {
        FlowCase which;
        const char *const *ends;
        size_t end_count;
        const char *what;
        int min_text_pct; /* the smallest text size the case is checked at */
    } cases[] = {
        {FLOW_PAGE_TITLE_LONGEST_AUTHENTIC, authentic_ends, 2u, "Authentic game page", 100},
        {FLOW_PAGE_TITLE_LONGEST_ENHANCED, enhanced_ends, 2u, "Enhanced game page", 100},
        {FLOW_PAGE_TITLE_LONGEST_ACE, ace_ends, 3u, "Ace game page", 100},
        {FLOW_SETTINGS_ACE, NULL, 0u, "Settings > Enhanced", 100},
        {FLOW_SETTINGS_ACE_TITLE, NULL, 0u, "a game's Settings > Enhanced", 100},
        {FLOW_SETTINGS_ACCESSIBILITY, NULL, 0u, "Settings > Accessibility", 125},
        {FLOW_SETTINGS_BUILD_CACHE, NULL, 0u, "Settings > Build tools", 125},
        {FLOW_SETTINGS_ONLINE, NULL, 0u, "Settings > Online", 125},
        {FLOW_SETTINGS_ONLINE_PLAY, NULL, 0u, "Settings > Online play", 125},
        {FLOW_SETTINGS_ONLINE_PLAY_CARD, NULL, 0u, "the Online play card", 125},
        {FLOW_SETTINGS_ACHIEVEMENTS_CARD, NULL, 0u, "RetroAchievements' consent card", 125},
        {FLOW_SETTINGS_ACHIEVEMENTS_SIGN_IN, NULL, 0u, "RetroAchievements' sign-in form", 125},
        {FLOW_SETTINGS_ONLINE_PLAY_SERVERS, NULL, 0u, "the Online play server picker", 125},
        {FLOW_SETTINGS_ONLINE_ON, NULL, 0u, "Settings > Online with Online mode on", 125},
        {FLOW_SETTINGS_ONLINE_DISCORD_ON, NULL, 0u, "Settings > Online with Discord status on",
         125},
        {FLOW_SETTINGS_ONLINE_NO_DISCORD, NULL, 0u, "Settings > Online without Discord status",
         125},
        {FLOW_WIZ_OPTIONS, NULL, 0u, "wizard's options", 125},
        {FLOW_WIZ_OPTIONS_ON, NULL, 0u, "wizard's options with Online mode on", 125}
    };
    int saved = g_flow_text_size_pct;
    for (size_t t = 0u; t < sizeof(text_sizes) / sizeof(text_sizes[0]); ++t) {
        g_flow_text_size_pct = text_sizes[t];
        for (size_t s = 0u; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
            for (size_t c = 0u; c < sizeof(cases) / sizeof(cases[0]); ++c) {
                char message[160];
                bool title = cases[c].end_count > 0u;
                if (text_sizes[t] < cases[c].min_text_pct) continue;
                (void)snprintf(message, sizeof(message),
                               "the %s ends no sentence in an ellipsis at %d x %d, %d%% text",
                               cases[c].what, sizes[s].w, sizes[s].h, text_sizes[t]);
                CHECK(flow_case_text_whole(cases[c].which, sizes[s].w, sizes[s].h,
                                           title ? NK_UI_ID(NK_UI_ID_SCREEN_TITLE, 0x000020u)
                                                 : FLOW_ID_CARD,
                                           cases[c].ends, cases[c].end_count),
                      message);
            }
        }
    }
    g_flow_text_size_pct = saved;
}

/* #4562: Remove build tools on a moved tools folder removes only the link, and the notice on
   Build tools and cache ends with the folder the tools are still in, the part the player acts
   on. It is never cut: at the 960 x 540 minimum and at 1280 x 720, at every text size, the
   page fits the window; at 100% every folder of the path is on it, the last one included; and
   from 125% (where the page's row sentences are whole too, as the sweep above has them; a
   taller card scrolls) no run scrolled through ends in an ellipsis and each folder is drawn. The
   path is one word wider than the card. The notice was clamped to two lines, which cut the
   folder's end off with an ellipsis. */
static void test_build_cache_moved_tools_folder_is_whole(void) {
    static char dump[CASE_DUMP_CAP];
    static const struct { int w; int h; } sizes[] = {{960, 540}, {1280, 720}};
    static const int text_sizes[] = {100, 125, 150};
    /* No '-', '_' or '.' inside a folder name, so the path breaks only between folders
       (nk_ui_text_break) and each name is found whole on one line. */
    static const char notice[] =
        "Only the link was removed. The build tools are still in "
        "E:\\SyntheticToolsDrive\\MovedBuildTools\\KeptForLaterBuilds\\NakagawaRecomp\\"
        "NakagawaPrerequisites\\SecondToolchainCopy\\FolderThatHoldsThem\\"
        "PrerequisitesMovedHere";
    static const char *const ends[] = {
        "Only the link was removed.", "SyntheticToolsDrive", "MovedBuildTools",
        "KeptForLaterBuilds", "NakagawaPrerequisites", "SecondToolchainCopy",
        "FolderThatHoldsThem", "PrerequisitesMovedHere"
    };
    int saved = g_flow_text_size_pct;
    g_build_cache_notice = notice;
    for (size_t t = 0u; t < sizeof(text_sizes) / sizeof(text_sizes[0]); ++t) {
        g_flow_text_size_pct = text_sizes[t];
        for (size_t s = 0u; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
            char message[192];
            bool every = flow_case_fits(FLOW_SETTINGS_BUILD_CACHE, sizes[s].w, sizes[s].h, dump,
                                        sizeof(dump));
            /* At 100% the page does not scroll, so the dump has all of it. */
            for (size_t e = 1u; every && text_sizes[t] < 125 &&
                                e < sizeof(ends) / sizeof(ends[0]); ++e) {
                every = strstr(dump, ends[e]) != NULL;
            }
            (void)snprintf(message, sizeof(message),
                           "Build tools and cache with a moved folder's notice fits %d x %d, "
                           "%d%% text%s",
                           sizes[s].w, sizes[s].h, text_sizes[t],
                           text_sizes[t] < 125 ? ", and names every folder of its path" : "");
            CHECK(every, message);
            if (text_sizes[t] < 125) continue;
            (void)snprintf(message, sizeof(message),
                           "Build tools and cache shows the whole folder moved build tools are "
                           "still in at %d x %d, %d%% text",
                           sizes[s].w, sizes[s].h, text_sizes[t]);
            CHECK(flow_case_text_whole(FLOW_SETTINGS_BUILD_CACHE, sizes[s].w, sizes[s].h,
                                       FLOW_ID_CARD, ends, sizeof(ends) / sizeof(ends[0])),
                  message);
        }
    }
    g_build_cache_notice = NULL;
    g_flow_text_size_pct = saved;
}

/* Texture scaling and the Smart 2D filter (contract 11.3.3) with the parts on, on Settings >
   Enhanced and on a game's own page: each row marks its value at every factor, and at the 960 x
   540 minimum window, at 960 x 544 (the PSP's picture at 2x) and at 1280 x 720, at every text
   size up to Larger (150%), focusing either row shows its value and what it costs whole in the
   panel, with no sentence cut to an ellipsis. (Before the tabs each row carried its sentence
   and the page scrolled to both; a row's sentence is in the panel now, so each is focused.) */
static void test_texture_scaling_rows(void) {
    static char dump[CASE_DUMP_CAP];
    static const FlowCase pages[] = {FLOW_SETTINGS_ACE, FLOW_SETTINGS_ACE_TITLE};
    static const struct { int w; int h; } sizes[] = {{960, 540}, {960, 544}, {1280, 720}};
    static const int text_sizes[] = {100, 125, 150};
    int saved = g_flow_text_size_pct;
    int saved_tab = g_enhanced_tab;
    g_enhanced_tab = PLAYER_UI_ENHANCED_GROUP_PICTURE;
    memset(g_enhanced_value, 0, sizeof(g_enhanced_value));
    g_enhanced_mode_index = -1;
    for (size_t g = 0u; g < sizeof(pages) / sizeof(pages[0]); ++g) {
        /* Every factor's word in the panel, with the smart 2D filter on beside it. */
        for (int factor = 2; factor <= 6; ++factor) {
            char value[12], message[160];
            g_enhanced_value[PLAYER_PART_TEXSCALE] = k_enhanced_texscale_labels[factor - 2];
            g_enhanced_value[PLAYER_PART_SMART2D] = "On";
            (void)snprintf(value, sizeof(value), "%dx", factor);
            (void)snprintf(message, sizeof(message),
                           "page %d: the Texture scaling row reads %dx and the Smart 2D filter row On",
                           (int)g, factor);
            g_enhanced_focus_id = PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_TEXSCALE);
            CHECK(enhanced_panel_reads(pages[g], 1600, 1200, "Texture scaling", value,
                                       k_enhanced_parts[PLAYER_PART_TEXSCALE].sentence, NULL,
                                       true),
                  message);
            g_enhanced_focus_id = PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_SMART2D);
            CHECK(enhanced_panel_reads(pages[g], 1600, 1200, "Smart 2D filter", "On",
                                       k_enhanced_parts[PLAYER_PART_SMART2D].sentence, NULL,
                                       true),
                  message);
        }
        /* A game's page follows the library until it has its own value. */
        if (pages[g] == FLOW_SETTINGS_ACE_TITLE) {
            g_enhanced_value[PLAYER_PART_TEXSCALE] = NULL;
            g_enhanced_value[PLAYER_PART_SMART2D] = NULL;
            g_enhanced_focus_id = PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_TEXSCALE);
            CHECK(enhanced_panel_reads(pages[g], 1600, 1200, "Texture scaling", "Library (Off)",
                                       k_enhanced_parts[PLAYER_PART_TEXSCALE].sentence, NULL,
                                       true),
                  "a game's page shows Texture scaling following the library");
            g_enhanced_focus_id = PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_SMART2D);
            CHECK(enhanced_panel_reads(pages[g], 1600, 1200, "Smart 2D filter", "Library (Off)",
                                       k_enhanced_parts[PLAYER_PART_SMART2D].sentence, NULL,
                                       true),
                  "a game's page shows the Smart 2D filter following the library");
        }
        g_enhanced_value[PLAYER_PART_TEXSCALE] = "6x";
        g_enhanced_value[PLAYER_PART_SMART2D] = "On";
        for (size_t t = 0u; t < sizeof(text_sizes) / sizeof(text_sizes[0]); ++t) {
            g_flow_text_size_pct = text_sizes[t];
            for (size_t s = 0u; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
                char message[200];
                (void)snprintf(message, sizeof(message),
                               "page %d with Texture scaling 6x and Smart 2D filter on draws both rows' "
                               "sentences whole at %d x %d, %d%% text",
                               (int)g, sizes[s].w, sizes[s].h, text_sizes[t]);
                g_enhanced_focus_id = PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_TEXSCALE);
                CHECK(enhanced_panel_reads(pages[g], sizes[s].w, sizes[s].h, "Texture scaling",
                                           "6x", k_enhanced_parts[PLAYER_PART_TEXSCALE].sentence,
                                           NULL, true),
                      message);
                g_enhanced_focus_id = PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_SMART2D);
                CHECK(enhanced_panel_reads(pages[g], sizes[s].w, sizes[s].h, "Smart 2D filter",
                                           "On", k_enhanced_parts[PLAYER_PART_SMART2D].sentence,
                                           NULL, true),
                      message);
            }
        }
        g_flow_text_size_pct = saved;
        g_enhanced_focus_id = 0u;
        CHECK(flow_case_fits(pages[g], 960, 540, dump, sizeof(dump)) &&
                  enhanced_list_scrolls(pages[g], 960, 540),
              "the page with both parts on fits the 960 x 540 window; its rows scroll in their list");
    }
    g_flow_text_size_pct = saved;
    g_enhanced_tab = saved_tab;
    g_enhanced_focus_id = 0u;
    memset(g_enhanced_value, 0, sizeof(g_enhanced_value));
    g_enhanced_mode_index = -1;
}

/* Supersampling's guard (owner, 2026-11-15): at a render scale of 3x or 4x the row with 4x picked
   says what it costs and that games use 2x (PLAYER_SSAA_WARNING), and with 4x anyway the cost line
   (PLAYER_SSAA_ANYWAY_SENTENCE). On Settings > Enhanced and on a game's own page, at 960 x 540,
   960 x 544 and 1280 x 720 and every text size up to Larger (150%), the focused row's panel
   draws each whole, never cut to an ellipsis, and names the row's value. */
static void test_ssaa_warning_rows(void) {
    static const FlowCase pages[] = {FLOW_SETTINGS_ACE, FLOW_SETTINGS_ACE_TITLE};
    static const struct { int w; int h; } sizes[] = {{960, 540}, {960, 544}, {1280, 720}};
    static const int text_sizes[] = {100, 125, 150};
    static const struct {
        const char *value;
        const char *sentence;
    } cases[] = {
        {"4x", PLAYER_SSAA_WARNING},
        {"4x anyway", PLAYER_SSAA_ANYWAY_SENTENCE},
    };
    int saved = g_flow_text_size_pct;
    int saved_tab = g_enhanced_tab;
    g_enhanced_tab = PLAYER_UI_ENHANCED_GROUP_PICTURE;
    g_enhanced_focus_id = PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_SSAA);
    memset(g_enhanced_value, 0, sizeof(g_enhanced_value));
    memset(g_enhanced_sentence, 0, sizeof(g_enhanced_sentence));
    g_enhanced_mode_index = -1;
    for (size_t k = 0u; k < sizeof(cases) / sizeof(cases[0]); ++k) {
        g_enhanced_value[PLAYER_PART_SSAA] = cases[k].value;
        g_enhanced_sentence[PLAYER_PART_SSAA] = cases[k].sentence;
        for (size_t g = 0u; g < sizeof(pages) / sizeof(pages[0]); ++g) {
            char message[200];
            for (size_t t = 0u; t < sizeof(text_sizes) / sizeof(text_sizes[0]); ++t) {
                g_flow_text_size_pct = text_sizes[t];
                for (size_t s = 0u; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
                    (void)snprintf(message, sizeof(message),
                                   "page %d with Supersampling %s draws its sentence whole at %d x %d, "
                                   "%d%% text",
                                   (int)g, cases[k].value, sizes[s].w, sizes[s].h, text_sizes[t]);
                    CHECK(enhanced_panel_reads(pages[g], sizes[s].w, sizes[s].h, "Supersampling",
                                               cases[k].value, cases[k].sentence, NULL, true),
                          message);
                }
            }
            g_flow_text_size_pct = saved;
        }
    }
    g_flow_text_size_pct = saved;
    g_enhanced_tab = saved_tab;
    g_enhanced_focus_id = 0u;
    memset(g_enhanced_value, 0, sizeof(g_enhanced_value));
    memset(g_enhanced_sentence, 0, sizeof(g_enhanced_sentence));
}

static void test_refresh_advice_classifier(void) {
    static const double silent[] = {60.0, 120.0, 180.0, 240.0, 360.0, 59.94, 119.88, 179.82,
                                    60000.0 / 1001.0, 59.9401, 0.0, -1.0};
    static const double advised[] = {75.0, 144.0, 165.0, 90.0, 100.0, 30.0, 200.0, 59.0, 61.0,
                                     143.98};
    char text[192];
    for (size_t i = 0u; i < sizeof(silent) / sizeof(silent[0]); ++i) {
        CHECK(player_ui_refresh_advice(silent[i]) == PLAYER_UI_REFRESH_SILENT,
              "60, 120, 180, 240, 360, 59.94 Hz and an unknown rate give no advisory");
    }
    CHECK(player_ui_refresh_advice(0.0 / 0.0) == PLAYER_UI_REFRESH_SILENT &&
              player_ui_refresh_advice(1.0 / 0.0) == PLAYER_UI_REFRESH_SILENT,
          "a NaN or infinite rate gives no advisory");
    for (size_t i = 0u; i < sizeof(advised) / sizeof(advised[0]); ++i) {
        CHECK(player_ui_refresh_advice(advised[i]) == PLAYER_UI_REFRESH_ADVISORY,
              "75, 144 and 165 Hz (and other non-multiples of 60) get the advisory");
    }
    player_ui_refresh_advisory_text(75.0, text, sizeof(text));
    CHECK(strstr(text, "Your display runs at 75 Hz") != NULL, "the advisory names a whole rate");
    player_ui_refresh_advisory_text(143.98, text, sizeof(text));
    CHECK(strstr(text, "143.98 Hz") != NULL, "the advisory keeps a fractional rate's decimals");
    player_ui_refresh_advisory_text(60.0, text, sizeof(text));
    CHECK(text[0] == '\0', "a silent rate gives an empty advisory");
    player_ui_refresh_advisory_text(144.0, text, 16u);
    CHECK(strlen(text) < 16u, "a short buffer is cut, not overrun");
}

static void test_error_details_fit_the_minimum_window(void) {
    static char dump[CASE_DUMP_CAP];
    static const char details[] =
        "tools/nk_cli.py was not found. Searched, in order: the NK_INSTALL_ROOT environment "
        "variable, D:/Synthetic/Players/Install Folder/Nakagawa Recomp/bin/tools, "
        "D:/Synthetic/Players/Install Folder/Nakagawa Recomp/bin/../tools, "
        "D:/Synthetic/Players/Install Folder/Nakagawa Recomp/bin/../source/tools (the "
        "release layout), the working directory and its parent. Fix: run the "
        "player from a Nakagawa Recomp source checkout, keep a tools folder beside "
        "nakagawa_player.exe, or set NK_INSTALL_ROOT to the folder that contains tools/ "
        "(for example the release's source folder).";
    NkUiConfig config;
    NkUiTextBackend text = screen_test_text_backend();
    PlayerUiErrorModel error;
    text.measure = screen_test_wide_measure;
    NkUi *ui;
    const NkUiDrawList *draw = NULL;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create a UI for the error card at the minimum window");
    if (ui == NULL) return;
    set_test_viewport(ui, 960, 540);
    memset(&error, 0, sizeof(error));
    error.badge = "CLI_NOT_FOUND";
    error.title = "Build tools not found";
    error.message = "Nakagawa Recomp's build tools were not found next to the app. Reinstall "
                    "Nakagawa Recomp and keep its folder together.";
    error.details = details;
    error.recovery_label = "Back to library";
    error.logical_width = 960.0f;
    error.logical_height = 540.0f;
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_error(ui, &error);
        draw = end_frame(ui);
    }
    CHECK(draw != NULL, "lay out the error card at the minimum window");
    if (draw != NULL) {
        size_t used = nk_ui_dump(ui, dump, sizeof(dump));
        CHECK(used > 0u && strstr(dump, "folder).") != NULL,
              "the error details keep their last sentence at 960 x 540");
    }
    nk_ui_destroy(ui);
}

/* Whether a text run holding `needle` is drawn whole in the window: unclipped, inside it. */
static bool draw_shows_in_full(const NkUiDrawList *draw, const char *needle, int width,
                               int height) {
    const size_t needle_length = strlen(needle);
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &draw->cmd[i];
        const NkUiTextRun *run = (const NkUiTextRun *)cmd->custom;
        if (cmd->kind != NK_UI_DRAW_TEXT || run == NULL || !command_shows(cmd) ||
            run->length < needle_length) {
            continue;
        }
        for (size_t at = 0u; at + needle_length <= run->length; ++at) {
            if (memcmp(run->text + at, needle, needle_length) == 0 &&
                cmd->clip[0] == cmd->bounds[0] && cmd->clip[1] == cmd->bounds[1] &&
                cmd->clip[2] == cmd->bounds[2] && cmd->clip[3] == cmd->bounds[3] &&
                cmd->bounds[0] >= 0 && cmd->bounds[1] >= 0 && cmd->bounds[2] <= width &&
                cmd->bounds[3] <= height) {
                return true;
            }
        }
    }
    return false;
}

/* Whether no run of element `id` that shows is cut off at its sides: a word wider than its box
   was drawn past the box's edge and clipped there. */
static bool draw_runs_not_cut_at_sides(const NkUiDrawList *draw, NkUiId id) {
    bool any = false;
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &draw->cmd[i];
        if (cmd->kind != NK_UI_DRAW_TEXT || cmd->element_id != id || !command_shows(cmd)) continue;
        any = true;
        if (cmd->clip[0] != cmd->bounds[0] || cmd->clip[2] != cmd->bounds[2]) return false;
    }
    return any;
}

/* Whether `id` is a button drawn whole in the window, with nothing scrolled: every box, border
   and word of it is unclipped and inside the window. */
static bool draw_button_on_screen(const NkUiDrawList *draw, NkUiId id, int width, int height) {
    bool any = false;
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &draw->cmd[i];
        if (cmd->element_id != id || cmd->kind == NK_UI_DRAW_SCISSOR_START ||
            cmd->kind == NK_UI_DRAW_SCISSOR_END) {
            continue;
        }
        any = true;
        if (!command_shows(cmd) || cmd->clip[0] != cmd->bounds[0] ||
            cmd->clip[1] != cmd->bounds[1] || cmd->clip[2] != cmd->bounds[2] ||
            cmd->clip[3] != cmd->bounds[3] || cmd->bounds[0] < 0 || cmd->bounds[1] < 0 ||
            cmd->bounds[2] > width || cmd->bounds[3] > height) {
            return false;
        }
    }
    return any;
}

/* The error card at width x height, after Page Down has been pressed to its end: its last
   words, where a card that scrolls its reason brings them. */
static bool error_card_paged_shows(FlowCase which, int width, int height, const char *needle) {
    NkUi *ui = NULL;
    const NkUiDrawList *draw = flow_case_layout(which, width, height, &ui);
    NkUiViewport viewport = launcher_viewport(width, height, 1.0f);
    const NkUiScale scale = nk_ui_scale_for_viewport(&viewport);
    bool shows = false;
    for (int page = 0; ui != NULL && page < 64; ++page) {
        NkUiEvent event;
        memset(&event, 0, sizeof(event));
        event.type = NK_UI_EV_PAGE;
        event.down = true;
        event.dir = NK_UI_DIR_RIGHT;
        nk_ui_push_event(ui, &event);
        for (int frame = 0; frame < 2; ++frame) {
            nk_ui_begin(ui, 0.0);
            g_flow_width = scale.logical_w;
            g_flow_height = scale.logical_h;
            (void)draw_flow_case(ui, which);
            draw = end_frame(ui);
        }
    }
    g_flow_width = 1280.0f;
    g_flow_height = 800.0f;
    shows = draw_shows_in_full(draw, needle, width, height);
    if (ui != NULL) nk_ui_destroy(ui);
    return shows;
}

/* #4662: a build failure reason of 591 and 2,047 bytes, with a path and a run of letters no
   wider box can wrap, is kept whole on the error card: every word is drawn uncut across the
   card, the card's last words can be read by paging its Details, and Back to library, Try
   again and Copy details stay on screen without scrolling the card. */
static void test_error_card_keeps_a_long_reason(void) {
    static const struct { int w; int h; } sizes[] = {{1280, 720}, {960, 540}, {640, 480}};
    static const int text_sizes[] = {100, 150};
    static const FlowCase cases[] = {FLOW_ERROR_REASON_591, FLOW_ERROR_REASON_2047};
    static const NkUiId details_text = FLOW_ID_DETAILS + 2u;
    CHECK(strlen(error_long_reason(591u)) == 591u && strlen(error_long_reason(2047u)) == 2047u,
          "the synthetic reasons are 591 and 2,047 bytes");
    for (size_t t = 0u; t < sizeof(text_sizes) / sizeof(text_sizes[0]); ++t) {
        g_flow_text_size_pct = text_sizes[t];
        for (size_t s = 0u; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
            for (size_t c = 0u; c < sizeof(cases) / sizeof(cases[0]); ++c) {
                NkUi *ui = NULL;
                const NkUiDrawList *draw =
                    flow_case_layout(cases[c], sizes[s].w, sizes[s].h, &ui);
                char what[200];
                const int bytes = cases[c] == FLOW_ERROR_REASON_591 ? 591 : 2047;
                (void)snprintf(what, sizeof(what),
                               "%d-byte reason, %d x %d window, %d%% text: the path and the run "
                               "of letters are drawn whole",
                               bytes, sizes[s].w, sizes[s].h, text_sizes[t]);
                CHECK(draw_text_holds(draw, details_text, ERROR_REASON_PATH) &&
                          draw_text_holds(draw, details_text, ERROR_REASON_RUN),
                      what);
                (void)snprintf(what, sizeof(what),
                               "%d-byte reason, %d x %d window, %d%% text: no word is cut off "
                               "at the box's edge", bytes, sizes[s].w, sizes[s].h,
                               text_sizes[t]);
                CHECK(draw_runs_not_cut_at_sides(draw, details_text), what);
                (void)snprintf(what, sizeof(what),
                               "%d-byte reason, %d x %d window, %d%% text: the buttons stay on "
                               "screen", bytes, sizes[s].w, sizes[s].h, text_sizes[t]);
                CHECK(draw_button_on_screen(draw, PLAYER_UI_ID_ERROR_RECOVER, sizes[s].w,
                                            sizes[s].h) &&
                          draw_button_on_screen(draw, PLAYER_UI_ID_ERROR_RETRY, sizes[s].w,
                                                sizes[s].h) &&
                          draw_button_on_screen(draw, PLAYER_UI_ID_ERROR_COPY, sizes[s].w,
                                                sizes[s].h),
                      what);
                if (ui != NULL) nk_ui_destroy(ui);
                (void)snprintf(what, sizeof(what),
                               "%d-byte reason, %d x %d window, %d%% text: paging the Details "
                               "brings its last words into view", bytes, sizes[s].w,
                               sizes[s].h, text_sizes[t]);
                CHECK(error_card_paged_shows(cases[c], sizes[s].w, sizes[s].h,
                                             ERROR_REASON_END),
                      what);
            }
        }
    }
    g_flow_text_size_pct = 100;
}

static void test_screen_actions(void) {
    PlayerUiLibraryModel library;
    PlayerUiTitleModel detail;
    PlayerUiAction action;
    memset(&library, 0, sizeof(library));
    memset(&detail, 0, sizeof(detail));
    library.columns = 2u;
    library.page_size = 4u;
    library.logical_width = 640.0f;
    action = activate_library_button(PLAYER_UI_ID_LIBRARY_EMPTY_ADD, &library);
    CHECK(action.kind == PLAYER_UI_ACTION_ADD_DISC,
          "empty Library action requests a PSP disc image");
    action = activate_library_button(PLAYER_UI_ID_LIBRARY_EMPTY_WIZARD, &library);
    CHECK(action.kind == PLAYER_UI_ACTION_START_WIZARD,
          "the empty Library's main action starts the setup wizard");
    /* #1281: the top bar opens About, and Settings has a visible tab there. */
    action = activate_library_button(PLAYER_UI_ID_TAB_SETTINGS, &library);
    CHECK(action.kind == PLAYER_UI_ACTION_OPEN_SETTINGS,
          "the empty Library's SETTINGS tab opens Settings");
    action = activate_library_button(PLAYER_UI_ID_TAB_ABOUT, &library);
    CHECK(action.kind == PLAYER_UI_ACTION_OPEN_ABOUT, "the ABOUT tab opens About");
    {
        /* The menu prompt (Start, F1) opens Settings as well. */
        NkUiConfig config;
        NkUiEvent menu;
        NkUi *ui;
        memset(&config, 0, sizeof(config));
        config.host = NK_UI_HOST_LAUNCHER;
        ui = screen_ui_create(&config);
        CHECK(ui != NULL, "create a UI for the Library's menu prompt");
        if (ui != NULL) {
            set_test_viewport(ui, 1280, 800);
            memset(&menu, 0, sizeof(menu));
            menu.type = NK_UI_EV_MENU;
            menu.down = true;
            nk_ui_push_event(ui, &menu);
            nk_ui_begin(ui, 0.0);
            action = player_ui_screen_library(ui, &library);
            (void)end_frame(ui);
            CHECK(action.kind == PLAYER_UI_ACTION_OPEN_SETTINGS,
                  "the Library's menu prompt opens Settings");
            nk_ui_destroy(ui);
        }
    }
    {
        /* With nothing focused, START SETUP WIZARD is the one default. */
        NkUiConfig config;
        NkUi *ui;
        memset(&config, 0, sizeof(config));
        config.host = NK_UI_HOST_LAUNCHER;
        ui = screen_ui_create(&config);
        CHECK(ui != NULL, "create a UI for the empty Library's default focus");
        if (ui != NULL) {
            set_test_viewport(ui, 1280, 800);
            for (int frame = 0; frame < 2; ++frame) {
                nk_ui_begin(ui, 0.0);
                (void)player_ui_screen_library(ui, &library);
                (void)end_frame(ui);
            }
            CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_LIBRARY_EMPTY_WIZARD,
                  "the empty Library focuses START SETUP WIZARD by default");
            nk_ui_destroy(ui);
        }
    }
    library.titles = k_titles;
    library.title_count = sizeof(k_titles) / sizeof(k_titles[0]);
    action = activate_library_button(PLAYER_UI_ID_LIBRARY_ITEM(2u), &library);
    CHECK(action.kind == PLAYER_UI_ACTION_OPEN_TITLE && action.title_index == 2u,
          "a Library card opens its matching Title detail");
    action = activate_library_button(PLAYER_UI_ID_TAB_SETTINGS, &library);
    CHECK(action.kind == PLAYER_UI_ACTION_OPEN_SETTINGS,
          "the Library's SETTINGS tab opens Settings");
    detail.title = &k_titles[0];
    detail.title_index = 0u;
    action = activate_title_button(PLAYER_UI_ID_TITLE_PRIMARY, &detail);
    CHECK(action.kind == PLAYER_UI_ACTION_PRIMARY &&
          action.primary == PLAYER_UI_PRIMARY_PLAY,
          "the primary button returns its existing Play action");
    /* The LIBRARY tab is the title page's highlighted parent; choosing it goes
       back to the library grid, as it does from Settings and About. */
    action = activate_title_button(PLAYER_UI_ID_TAB_LIBRARY, &detail);
    CHECK(action.kind == PLAYER_UI_ACTION_OPEN_LIBRARY,
          "the LIBRARY tab on a title page opens the library");
    {
        /* An INCOMPATIBLE package (#1147): REBUILD PACKAGE, not a dead label. */
        PlayerUiTitle incompatible = k_titles[1];
        incompatible.library_status_detail =
            "Built for another player version, or its package file is unreadable.";
        incompatible.primary_action_label = "REBUILD PACKAGE";
        incompatible.primary_action = PLAYER_UI_PRIMARY_REBUILD;
        detail.title = &incompatible;
        action = activate_title_button(PLAYER_UI_ID_TITLE_PRIMARY, &detail);
        CHECK(action.kind == PLAYER_UI_ACTION_PRIMARY &&
              action.primary == PLAYER_UI_PRIMARY_REBUILD,
              "the REBUILD PACKAGE button returns the rebuild action");
        detail.title = &k_titles[0];
    }
    action = activate_title_button(PLAYER_UI_ID_TITLE_SAVES, &detail);
    CHECK(action.kind == PLAYER_UI_ACTION_OPEN_SAVES && action.title_index == 0u,
          "the Saves button opens the title's Saves dialog");
    action = activate_title_button(PLAYER_UI_ID_TITLE_BACK, &detail);
    CHECK(action.kind == PLAYER_UI_ACTION_BACK,
          "the back button returns to the Library");
    action = activate_title_button(PLAYER_UI_ID_TITLE_REPORT, &detail);
    CHECK(action.kind == PLAYER_UI_ACTION_REPORT_PROBLEM && action.title_index == 0u,
          "Report a problem asks for that title's report link");
    library.page_size = 8u;
    library.columns = 4u;
    library.logical_width = 1280.0f;
    action = activate_library_button(PLAYER_UI_ID_LIBRARY_ADD, &library);
    CHECK(action.kind == PLAYER_UI_ACTION_ADD_DISC,
          "the add card at the end of the grid requests a disc image");
}

/* Design-system checks on the real layout: the focus ring sits outside the
   focused card, the primary label is centred in its button, and the card grid
   keeps its gaps. */
static const NkUiDrawCmd *find_command(const NkUiDrawList *list, NkUiId id, int kind,
                                       uint32_t rgba) {
    for (uint32_t i = 0u; list != NULL && i < list->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &list->cmd[i];
        if (cmd->element_id == id && cmd->kind == kind &&
            (rgba == 0u || cmd->rgba_pm == rgba)) {
            return cmd;
        }
    }
    return NULL;
}

static void test_library_status(void) {
    /* The same four titles also feed the screen goldens and captures. */
    static const struct { bool ready, unrecorded, booted; const char *why; } cases[] = {
        {true, true, true, "Ready takes precedence and keeps its teal dot"},
        {false, false, false, "Needs setup keeps its gold triangle"},
        {false, true, true, "a seen boot keeps the violet Experimental diamond"},
        {false, true, false, "Untested uses a quiet question mark before a seen boot"}
    };
    const NkUiTheme *theme = nk_ui_theme_n1();
    const uint32_t colors[] = {theme->ready, theme->warning, theme->info, theme->muted};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        PlayerUiTitle actual = {0};
        player_ui_library_status(&actual, theme, cases[i].ready, cases[i].unrecorded, cases[i].booted);
        CHECK(actual.status_rgba == colors[i] && k_titles[i].status_rgba == colors[i] &&
                  actual.status_marker && actual.library_status &&
                  strcmp(actual.status_marker, k_titles[i].status_marker) == 0 &&
                  strcmp(actual.library_status, k_titles[i].library_status) == 0, cases[i].why);
    }
}

static void check_switch(const NkUiDrawList *draw, NkUiId id, bool on, bool disabled, float density) {
    const NkUiTheme *theme = nk_ui_theme_n1();
    const NkUiId track_id = nk_ui_child_id(id, 4u);
    const NkUiDrawCmd *track = find_command(draw, track_id, NK_UI_DRAW_RECTANGLE,
        !disabled && on ? theme->accent_dark : theme->line_strong);
    const NkUiDrawCmd *edge = find_command(draw, track_id, NK_UI_DRAW_BORDER,
        disabled ? theme->selected_neutral_edge_dimmed : theme->selected_neutral_edge);
    const NkUiDrawCmd *knob = find_command(draw, nk_ui_child_id(track_id, 1u), NK_UI_DRAW_RECTANGLE,
        disabled ? theme->dim : on ? theme->ink : theme->muted);
    const NkUiDrawCmd *word = find_command(draw, id, NK_UI_DRAW_TEXT,
        disabled ? theme->dim : on ? theme->paper : theme->muted);
    char label[96];
    CHECK(word && draw_text_of(draw, id, label, sizeof(label)) &&
              (id == PLAYER_UI_ID_TITLE_60FPS ? strstr(label, ": ON") != NULL
                                                : strcmp(label, on ? "ON" : "OFF") == 0),
          "switch word reports the stored state in the matching tone");
    CHECK(track && knob && word && word->bounds[2] <= track->bounds[0] &&
              track->bounds[2] - track->bounds[0] == nk_ui_round_edge(46, density) &&
              track->bounds[3] - track->bounds[1] == nk_ui_round_edge(26, density) &&
              knob->bounds[2] - knob->bounds[0] == nk_ui_round_edge(20, density) &&
              knob->bounds[3] - knob->bounds[1] == nk_ui_round_edge(20, density),
          "switch has a density-sized track after the word and a round knob with equal width and height");
    CHECK(track && knob && (on ? knob->bounds[0] + knob->bounds[2] > track->bounds[0] + track->bounds[2]
                               : knob->bounds[0] + knob->bounds[2] < track->bounds[0] + track->bounds[2]),
          "switch knob is right for ON and left for OFF, even when disabled");
    CHECK(track && (on && !disabled ? edge == NULL : edge && edge->bounds[3] - edge->bounds[1] == 1) &&
              !find_command(draw, id, NK_UI_DRAW_RECTANGLE, theme->accent_dark) &&
              !find_command(draw, id, NK_UI_DRAW_BORDER, theme->line_strong),
          "switch uses a track with an OFF edge instead of a filled or outlined button");
}

static void test_settings_switch_focus(int w, int h, int pct, bool contrast) {
    const NkUiTheme *theme = nk_ui_theme_n1();
    const NkUiId on = PLAYER_UI_ID_SETTINGS_VSYNC;
    const NkUiId off = PLAYER_UI_ID_SETTINGS_FULLSCREEN;
    const NkUiId mode = PLAYER_UI_ID_SETTINGS_ACE_OPEN;
    NkUiViewport vp = launcher_viewport(w, h, 1.0f);
    vp.text_size_pct = pct;
    if (w == 1920) vp.ui_scale_pct = 150;
    NkUiScale scale = nk_ui_scale_for_viewport(&vp);
    NkUiTextBackend text = screen_test_text_backend();
    NkUiConfig config = {0};
    NkUiPrefs prefs = {0};
    PlayerUiSettingsModel model = {0};
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    NkUi *ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create Settings switch UI");
    if (!ui) return;
    nk_ui_set_viewport(ui, &vp);
    prefs.reduce_motion = true;
    prefs.high_contrast_focus = contrast;
    nk_ui_set_prefs(ui, &prefs);
    model.logical_width = scale.logical_w;
    model.logical_height = scale.logical_h;
    model.vsync = true;
    model.enhanced_library_on = true;
    const NkUiId focus[] = {mode, off, on};
    for (size_t i = 0; i < sizeof(focus) / sizeof(focus[0]); ++i) {
        const NkUiId id = focus[i];
        const NkUiDrawList *draw = NULL;
        char label[48];
        for (int frame = 0; frame < 3; ++frame) {
            nk_ui_focus(ui, id);
            nk_ui_begin(ui, 0.0);
            (void)player_ui_screen_settings(ui, &model);
            draw = end_frame(ui);
        }
        if (id == mode) {
            CHECK(draw_text_of(draw, id, label, sizeof(label)) && strcmp(label, "ENHANCED: OPTIONS") == 0 &&
                      find_command(draw, id, NK_UI_DRAW_BORDER, theme->line_strong) &&
                      !find_command(draw, nk_ui_child_id(id, 4u), NK_UI_DRAW_RECTANGLE, 0u),
                  "Play mode remains a plain options button");
            continue;
        }
        check_switch(draw, id, id == on, false, scale.density);
        const NkUiDrawCmd *word = find_command(draw, id, NK_UI_DRAW_TEXT, 0u);
        const NkUiTextRun *run = word ? word->custom : NULL;
        NkUiTextStyle small = nk_ui_type(NK_UI_TYPE_LABEL_S, 0u);
        const NkUiDrawCmd *track = find_command(draw, nk_ui_child_id(id, 4u), NK_UI_DRAW_RECTANGLE, 0u);
        CHECK(run && track && word->bounds[2] < track->bounds[0] && run->font == small.font &&
                  run->size_px == (int)floorf(small.size_px * scale.density * pct / 100.0f + 0.5f),
              "the switch word follows LABEL_S and Text size");
        NkUiRect rect = {0};
        const bool located = nk_ui_element_rect(ui, id, &rect);
        NkUiPixelRect box = nk_ui_round_rect(rect, scale.density);
        /* The switch takes the place of the small button the row had (#4530 picture review):
           its target is that button's box, as wide and as high as Scaling's below it. */
        NkUiRect button = {0};
        CHECK(located && track && nk_ui_element_rect(ui, PLAYER_UI_ID_SETTINGS_SCALING, &button) &&
                  fabsf(rect.x - button.x) < 0.01f && fabsf(rect.w - button.w) < 0.01f &&
                  fabsf(rect.h - button.h) < 0.01f,
              "switch target is the small button's box the row had");
        /* A rounded border is several straight strips and corners. */
        bool left = false, right = false, top = false, bottom = false;
        for (uint32_t k = 0; draw && k < draw->ncmd; ++k) {
            const NkUiDrawCmd *ring = &draw->cmd[k];
            if (ring->kind != NK_UI_DRAW_BORDER || ring->element_id != id ||
                ring->rgba_pm != (contrast ? 0xFFFFFFFFu : theme->focus)) continue;
            left |= ring->bounds[0] < box.x0;
            right |= ring->bounds[2] > box.x1;
            top |= ring->bounds[1] < box.y0;
            bottom |= ring->bounds[3] > box.y1;
        }
        CHECK(nk_ui_focused(ui) == id && word && track &&
                  word->bounds[0] >= box.x0 && track->bounds[2] <= box.x1 &&
                  left && right && top && bottom &&
                  (!contrast || find_command(draw, id, NK_UI_DRAW_BORDER, 0x000000FFu)),
              "switch focus ring encloses the whole target, including blank space and word");
        for (int corner = 0; corner < 4; ++corner) {
            NkUiEvent press = {0};
            prefs.touch = corner >= 2;
            nk_ui_set_prefs(ui, &prefs);
            press.type = NK_UI_EV_POINTER;
            press.x = rect.x + ((corner & 1) ? rect.w - 2 : 2);
            press.y = rect.y + ((corner & 2) ? rect.h - 2 : 2);
            press.down = true;
            nk_ui_push_event(ui, &press);
            press.down = false;
            nk_ui_push_event(ui, &press);
            nk_ui_begin(ui, 0.0);
            PlayerUiAction result = player_ui_screen_settings(ui, &model);
            draw = end_frame(ui);
            CHECK(settings_op_is(result, id == on ? PLAYER_UI_SETTINGS_TOGGLE_VSYNC
                                                  : PLAYER_UI_SETTINGS_TOGGLE_FULLSCREEN) &&
                      find_command(draw, nk_ui_child_id(id, 4u), NK_UI_DRAW_RECTANGLE, 0u),
                  "click or tap in each corner of the switch target toggles the row");
        }
        prefs.touch = false;
        nk_ui_set_prefs(ui, &prefs);
    }
    nk_ui_destroy(ui);
}

static void test_settings_and_untested_tones(void) {
    static const struct { int w, h, pct; } sizes[] = {{1280, 720, 100}, {960, 540, 150}, {640, 480, 150}};
    const NkUiTheme *theme = nk_ui_theme_n1();
    const NkUiId pill = NK_UI_ID(NK_UI_ID_SCREEN_DISC, 2u);
    test_settings_switch_focus(1920, 1080, 100, false);
    test_settings_switch_focus(1280, 720, 150, false);
    const int saved = g_flow_text_size_pct;
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        NkUi *ui = NULL;
        test_settings_switch_focus(sizes[i].w, sizes[i].h, sizes[i].pct, false);
        test_settings_switch_focus(sizes[i].w, sizes[i].h, sizes[i].pct, true);
        g_flow_text_size_pct = sizes[i].pct;
        NkUiViewport vp = launcher_viewport(sizes[i].w, sizes[i].h, 1.0f);
        const NkUiDrawList *draw = flow_case_layout(FLOW_CONTROLLER_AIM_ON, sizes[i].w, sizes[i].h, &ui);
        check_switch(draw, PLAYER_UI_ID_CONTROLLER_AIM_TOGGLE, true, false,
                     nk_ui_scale_for_viewport(&vp).density);
        nk_ui_destroy(ui);
        const int tab = g_enhanced_tab;
        const char *wide = g_enhanced_value[PLAYER_PART_WIDE];
        g_enhanced_tab = PLAYER_UI_ENHANCED_GROUP_PICTURE;
        g_enhanced_value[PLAYER_PART_WIDE] = "On";
        draw = flow_case_layout(FLOW_SETTINGS_ACE_OFF, sizes[i].w, sizes[i].h, &ui);
        check_switch(draw, PLAYER_UI_ID_ENHANCED_PART(PLAYER_PART_WIDE), true, true,
                     nk_ui_scale_for_viewport(&vp).density);
        nk_ui_destroy(ui);
        g_enhanced_value[PLAYER_PART_WIDE] = wide;
        g_enhanced_tab = tab;
        draw = flow_case_layout(FLOW_DISC_UNTESTED, sizes[i].w, sizes[i].h, &ui);
        CHECK(find_command(draw, nk_ui_child_id(pill, 1u), NK_UI_DRAW_TEXT, theme->muted) &&
                  find_command(draw, nk_ui_child_id(pill, 2u), NK_UI_DRAW_TEXT, theme->muted),
              "the untested disc's question mark and words both use quiet text");
        nk_ui_destroy(ui);
    }
    g_flow_text_size_pct = saved;
}

/* The main Settings page in a launcher window of w x h at pct text size, with
   VSync on and Resolution focused (where the page opens), laid out a few times. */
static NkUi *settings_main_ui(int w, int h, int pct, PlayerUiSettingsModel *model,
                              NkUiTextBackend *text, float *density) {
    NkUiViewport vp = launcher_viewport(w, h, 1.0f);
    NkUiConfig config = {0};
    NkUiPrefs prefs = {0};
    vp.text_size_pct = pct;
    if (w == 1920) vp.ui_scale_pct = 150;
    NkUiScale scale = nk_ui_scale_for_viewport(&vp);
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = text;
    NkUi *ui = screen_ui_create(&config);
    if (ui == NULL) return NULL;
    nk_ui_set_viewport(ui, &vp);
    prefs.reduce_motion = true;
    nk_ui_set_prefs(ui, &prefs);
    memset(model, 0, sizeof(*model));
    model->logical_width = scale.logical_w;
    model->logical_height = scale.logical_h;
    model->vsync = true;
    model->volume = 80;
    model->music_volume = 80;
    model->save_backup_keep = 5;
    model->controller_line = "keyboard and mouse";
    model->saves_folder = "C:/Saves";
    if (density) *density = scale.density;
    nk_ui_focus(ui, PLAYER_UI_ID_SETTINGS_RESOLUTION);
    for (int frame = 0; frame < 3; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_settings(ui, model);
        (void)end_frame(ui);
    }
    return ui;
}

/* #4530: the page opens at its top, with the SETTINGS heading and its sentence
   in view, as before the switches; the Controller and Saves lines stay at the
   end of the LAUNCHER AND SOUND card. */
static void test_settings_main_opens_at_top(int w, int h, int pct) {
    const NkUiId body = NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x000020u);
    const NkUiId heading = NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x001000u);
    const NkUiId sentence = NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x001001u);
    const NkUiId launcher = NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x000025u);
    const NkUiId lines[] = {NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x001021u),
                            NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x001022u)};
    NkUiTextBackend text = screen_test_text_backend();
    PlayerUiSettingsModel model;
    NkUiScrollState state;
    NkUiRect view = {0}, card = {0}, music = {0};
    float density = 1.0f;
    NkUi *ui = settings_main_ui(w, h, pct, &model, &text, &density);
    CHECK(ui != NULL, "create the Settings page at rest");
    if (!ui) return;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_settings(ui, &model);
    const NkUiDrawList *draw = end_frame(ui);
    const NkUiDrawCmd *head = find_command(draw, heading, NK_UI_DRAW_TEXT, 0u);
    const NkUiDrawCmd *line = find_command(draw, sentence, NK_UI_DRAW_TEXT, 0u);
    char words[32] = "";
    CHECK(nk_ui_scroll_state(ui, body, &state) && state.offset == 0.0f,
          "Settings opens at the top of its page, not scrolled");
    const bool placed = nk_ui_element_rect(ui, body, &view);
    const NkUiPixelRect page = nk_ui_round_rect(view, density);
    CHECK(placed && head && line && draw_text_of(draw, heading, words, sizeof(words)) &&
              strcmp(words, "SETTINGS") == 0 &&
              head->bounds[1] >= page.y0 && head->bounds[3] <= page.y1 &&
              line->bounds[1] >= head->bounds[3] && line->bounds[3] <= page.y1,
          "the SETTINGS heading and its sentence show at the top of the page at rest");
    /* The lines end the page's cards, which can run below the window. */
    nk_ui_scroll_to(ui, body, 100000.0f);
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_settings(ui, &model);
        draw = end_frame(ui);
    }
    CHECK(nk_ui_element_rect(ui, launcher, &card) &&
              nk_ui_element_rect(ui, PLAYER_UI_ID_SETTINGS_GAME_MUSIC, &music),
          "the LAUNCHER AND SOUND card and its last switch are laid out");
    const NkUiPixelRect beside = nk_ui_round_rect(card, density);
    const NkUiPixelRect last = nk_ui_round_rect(music, density);
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); ++i) {
        const NkUiDrawCmd *at = find_command(draw, lines[i], NK_UI_DRAW_TEXT, 0u);
        CHECK(at && at->bounds[0] >= beside.x0 && at->bounds[2] <= beside.x1 &&
                  at->bounds[1] >= last.y1,
              "the Controller and Saves lines end the LAUNCHER AND SOUND card");
    }
    nk_ui_destroy(ui);
}

/* #4530: Left and Right keep to the row beside, as with the old buttons, by name, so a
   name that wraps at a larger text size (and sets the two cards' rows unevenly) never
   sends a move to the row above or below: from Scaling, Right is Menu sounds and Left comes
   back to Scaling. */
static NkUiId settings_main_move(int w, int h, int pct, NkUiId from, NkUiNavDir dir) {
    NkUiTextBackend text = screen_test_text_backend();
    PlayerUiSettingsModel model;
    NkUi *ui = settings_main_ui(w, h, pct, &model, &text, NULL);
    NkUiId to = 0u;
    if (!ui) return 0u;
    nk_ui_focus(ui, from);
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_settings(ui, &model);
        (void)end_frame(ui);
    }
    push_nav(ui, dir);
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_settings(ui, &model);
    (void)end_frame(ui);
    to = nk_ui_focused(ui);
    nk_ui_destroy(ui);
    return to;
}

static void test_settings_main_rows_stay_level(int w, int h, int pct) {
    static const struct { NkUiId game, launcher; const char *what; } rows[] = {
        {PLAYER_UI_ID_SETTINGS_RESOLUTION, PLAYER_UI_ID_SETTINGS_VOLUME_DOWN, "Resolution and Game volume"},
        {PLAYER_UI_ID_SETTINGS_VSYNC, PLAYER_UI_ID_SETTINGS_LAUNCHER_FULLSCREEN, "VSync and Launcher fullscreen"},
        {PLAYER_UI_ID_SETTINGS_FULLSCREEN, PLAYER_UI_ID_SETTINGS_ACCESSIBILITY, "Game fullscreen and Accessibility"},
        {PLAYER_UI_ID_SETTINGS_SCALING, PLAYER_UI_ID_SETTINGS_UI_SOUNDS, "Scaling and Menu sounds"},
        {PLAYER_UI_ID_SETTINGS_ACE_OPEN, PLAYER_UI_ID_SETTINGS_CONTROLLER, "Play mode and Controls"},
        {PLAYER_UI_ID_SETTINGS_SAVE_BACKUPS_UP, PLAYER_UI_ID_SETTINGS_UPDATES, "Auto save backups + and Updates"},
    };
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); ++i) {
        const NkUiId right = settings_main_move(w, h, pct, rows[i].game, NK_UI_DIR_RIGHT);
        const NkUiId left = settings_main_move(w, h, pct, rows[i].launcher, NK_UI_DIR_LEFT);
        if (right != rows[i].launcher || left != rows[i].game) {
            fprintf(stderr, "FAIL: %dx%d at %d%%: %s: Right gave 0x%X, Left gave 0x%X\n", w, h, pct,
                    rows[i].what, (unsigned)right, (unsigned)left);
            ++failures;
        }
    }
}

/* #4530: a switch takes the place of a button and changes nothing else about the page. Every
   row, control, caption line and page button of the main Settings page, and the heading, sit
   where origin/main put them when VSync, the fullscreen rows, Menu sounds and the music rows
   were buttons, and the page opens at the same scroll position with the same length to scroll.
   The numbers are origin/main's own (9726b8647): its tree, built with this file's text backend
   and settings_main_ui's model, focus on Resolution, four frames; rects in device pixels
   (x0, y0, x1, y1), a text's from its drawn run. */
typedef struct { NkUiId id; int x0, y0, x1, y1; } SettingsMainPlace;
#define SETTINGS_MAIN_PLACES 50
static const struct {
    int w, h, pct;
    float max_scroll;
    SettingsMainPlace at[SETTINGS_MAIN_PLACES];
} k_settings_main_places[] = {
    {1280, 720, 100, 105.0f, {
        {0x63001000u, 120, 96, 248, 128}, {0x63001001u, 120, 132, 708, 153}, {0x63000024u, 120, 169, 632, 649},
        {0x63000025u, 648, 169, 1160, 649}, {0x63001010u, 140, 185, 166, 199}, {0x63001020u, 668, 185, 785, 199},
        {0x63000100u, 140, 207, 612, 241}, {0x63000108u, 140, 249, 612, 283}, {0x6300010Cu, 140, 291, 612, 325},
        {0x63000110u, 140, 333, 612, 367}, {0x63000130u, 140, 375, 612, 409}, {0x63000144u, 140, 417, 612, 451},
        {0x63000114u, 668, 207, 1140, 241}, {0x63000118u, 668, 249, 1140, 283}, {0x6300011Cu, 668, 291, 1140, 325},
        {0x63000120u, 668, 333, 1140, 367}, {0x63000124u, 668, 375, 1140, 409}, {0x63000128u, 668, 417, 1140, 451},
        {0x63000138u, 668, 459, 1140, 493}, {0x6300013Cu, 668, 501, 1140, 535}, {0x63000140u, 668, 543, 1140, 577},
        {0x004501u, 352, 207, 612, 241}, {0x004503u, 352, 249, 612, 283}, {0x004504u, 352, 291, 612, 325},
        {0x004505u, 352, 333, 612, 367}, {0x004541u, 352, 375, 612, 409}, {0x0045BAu, 352, 417, 383, 451},
        {0x0045BBu, 459, 417, 489, 451}, {0x004506u, 880, 207, 911, 241}, {0x004507u, 987, 207, 1017, 241},
        {0x00450Au, 880, 249, 1140, 283}, {0x00452Cu, 880, 291, 1140, 325}, {0x004508u, 880, 333, 1140, 367},
        {0x00450Bu, 880, 375, 1140, 409}, {0x004520u, 880, 417, 1140, 451}, {0x004557u, 880, 459, 1140, 493},
        {0x004558u, 880, 501, 911, 535}, {0x004559u, 987, 501, 1017, 535}, {0x00455Eu, 880, 543, 1140, 577},
        {0x63001021u, 668, 585, 863, 604}, {0x63001022u, 668, 612, 766, 631}, {0x00450Cu, 120, 665, 184, 709},
        {0x00450Du, 196, 665, 372, 709}, {0x00450Eu, 384, 665, 553, 709}, {0x00451Au, 565, 665, 748, 709},
        {0x00451Du, 760, 665, 859, 709}, {0x004550u, 871, 665, 1005, 709}, {0x004553u, 120, 725, 268, 769},
        {0x004554u, 280, 725, 379, 769}, {0x004529u, 391, 725, 518, 769},
    }},
    {960, 540, 100, 105.0f, {
        {0x63001000u, 90, 72, 190, 96}, {0x63001001u, 90, 99, 552, 115}, {0x63000024u, 90, 127, 474, 487},
        {0x63000025u, 486, 127, 870, 487}, {0x63001010u, 105, 139, 125, 149}, {0x63001020u, 501, 139, 591, 149},
        {0x63000100u, 105, 155, 459, 181}, {0x63000108u, 105, 187, 459, 212}, {0x6300010Cu, 105, 218, 459, 244},
        {0x63000110u, 105, 250, 459, 275}, {0x63000130u, 105, 281, 459, 307}, {0x63000144u, 105, 313, 459, 338},
        {0x63000114u, 501, 155, 855, 181}, {0x63000118u, 501, 187, 855, 212}, {0x6300011Cu, 501, 218, 855, 244},
        {0x63000120u, 501, 250, 855, 275}, {0x63000124u, 501, 281, 855, 307}, {0x63000128u, 501, 313, 855, 338},
        {0x63000138u, 501, 344, 855, 370}, {0x6300013Cu, 501, 376, 855, 401}, {0x63000140u, 501, 407, 855, 433},
        {0x004501u, 264, 155, 459, 181}, {0x004503u, 264, 187, 459, 212}, {0x004504u, 264, 218, 459, 244},
        {0x004505u, 264, 250, 459, 275}, {0x004541u, 264, 281, 459, 307}, {0x0045BAu, 264, 313, 286, 338},
        {0x0045BBu, 343, 313, 365, 338}, {0x004506u, 660, 155, 682, 181}, {0x004507u, 739, 155, 761, 181},
        {0x00450Au, 660, 187, 855, 212}, {0x00452Cu, 660, 218, 855, 244}, {0x004508u, 660, 250, 855, 275},
        {0x00450Bu, 660, 281, 855, 307}, {0x004520u, 660, 313, 855, 338}, {0x004557u, 660, 344, 855, 370},
        {0x004558u, 660, 376, 682, 401}, {0x004559u, 739, 376, 761, 401}, {0x00455Eu, 660, 407, 855, 433},
        {0x63001021u, 501, 439, 651, 453}, {0x63001022u, 501, 459, 576, 473}, {0x00450Cu, 90, 499, 139, 532},
        {0x00450Du, 148, 499, 285, 532}, {0x00450Eu, 294, 499, 425, 532}, {0x00451Au, 434, 499, 577, 532},
        {0x00451Du, 586, 499, 662, 532}, {0x004550u, 671, 499, 776, 532}, {0x004553u, 90, 544, 205, 577},
        {0x004554u, 214, 544, 291, 577}, {0x004529u, 300, 544, 398, 577},
    }},
    {960, 540, 150, 191.0f, {
        {0x63001000u, 90, 72, 234, 108}, {0x63001001u, 90, 111, 762, 135}, {0x63000024u, 90, 147, 474, 551},
        {0x63000025u, 486, 147, 870, 551}, {0x63001010u, 105, 159, 137, 175}, {0x63001020u, 501, 159, 645, 175},
        {0x63000100u, 105, 181, 459, 206}, {0x63000108u, 105, 212, 459, 238}, {0x6300010Cu, 105, 244, 459, 269},
        {0x63000110u, 105, 275, 459, 301}, {0x63000130u, 105, 307, 459, 332}, {0x63000144u, 105, 338, 459, 364},
        {0x63000114u, 501, 181, 855, 206}, {0x63000118u, 501, 212, 855, 262}, {0x6300011Cu, 501, 268, 855, 293},
        {0x63000120u, 501, 299, 855, 325}, {0x63000124u, 501, 331, 855, 356}, {0x63000128u, 501, 362, 855, 388},
        {0x63000138u, 501, 394, 855, 419}, {0x6300013Cu, 501, 425, 855, 451}, {0x63000140u, 501, 457, 855, 482},
        {0x004501u, 264, 181, 459, 206}, {0x004503u, 264, 212, 459, 238}, {0x004504u, 264, 244, 459, 269},
        {0x004505u, 264, 275, 459, 301}, {0x004541u, 264, 307, 459, 332}, {0x0045BAu, 264, 338, 289, 364},
        {0x0045BBu, 346, 338, 371, 364}, {0x004506u, 660, 181, 685, 206}, {0x004507u, 742, 181, 767, 206},
        {0x00450Au, 660, 224, 855, 250}, {0x00452Cu, 660, 268, 855, 293}, {0x004508u, 660, 299, 855, 325},
        {0x00450Bu, 660, 331, 855, 356}, {0x004520u, 660, 362, 855, 388}, {0x004557u, 660, 394, 855, 419},
        {0x004558u, 660, 425, 685, 451}, {0x004559u, 742, 425, 767, 451}, {0x00455Eu, 660, 457, 855, 482},
        {0x63001021u, 501, 488, 726, 510}, {0x63001022u, 501, 516, 614, 538}, {0x00450Cu, 90, 563, 149, 596},
        {0x00450Du, 158, 563, 345, 596}, {0x00450Eu, 354, 563, 533, 596}, {0x00451Au, 542, 563, 737, 596},
        {0x00451Du, 746, 563, 845, 596}, {0x004550u, 90, 608, 229, 641}, {0x004553u, 238, 608, 393, 641},
        {0x004554u, 402, 608, 501, 641}, {0x004529u, 510, 608, 641, 641},
    }},
    {640, 480, 150, 0.0f, {
        {0x63001000u, 60, 48, 160, 72}, {0x63001001u, 60, 74, 522, 90}, {0x63000024u, 60, 98, 316, 368},
        {0x63000025u, 324, 98, 580, 368}, {0x63001010u, 70, 106, 90, 117}, {0x63001020u, 334, 106, 424, 117},
        {0x63000100u, 70, 121, 306, 138}, {0x63000108u, 70, 142, 306, 159}, {0x6300010Cu, 70, 163, 306, 180},
        {0x63000110u, 70, 184, 306, 201}, {0x63000130u, 70, 205, 306, 222}, {0x63000144u, 70, 226, 306, 243},
        {0x63000114u, 334, 121, 570, 138}, {0x63000118u, 334, 142, 570, 175}, {0x6300011Cu, 334, 179, 570, 196},
        {0x63000120u, 334, 200, 570, 217}, {0x63000124u, 334, 221, 570, 238}, {0x63000128u, 334, 242, 570, 259},
        {0x63000138u, 334, 263, 570, 280}, {0x6300013Cu, 334, 284, 570, 301}, {0x63000140u, 334, 305, 570, 322},
        {0x004501u, 176, 121, 306, 138}, {0x004503u, 176, 142, 306, 159}, {0x004504u, 176, 163, 306, 180},
        {0x004505u, 176, 184, 306, 201}, {0x004541u, 176, 205, 306, 222}, {0x0045BAu, 176, 226, 192, 243},
        {0x0045BBu, 230, 226, 246, 243}, {0x004506u, 440, 121, 456, 138}, {0x004507u, 494, 121, 510, 138},
        {0x00450Au, 440, 150, 570, 167}, {0x00452Cu, 440, 179, 570, 196}, {0x004508u, 440, 200, 570, 217},
        {0x00450Bu, 440, 221, 570, 238}, {0x004520u, 440, 242, 570, 259}, {0x004557u, 440, 263, 570, 280},
        {0x004558u, 440, 284, 456, 301}, {0x004559u, 494, 284, 510, 301}, {0x00455Eu, 440, 305, 570, 322},
        {0x63001021u, 334, 326, 484, 340}, {0x63001022u, 334, 344, 409, 359}, {0x00450Cu, 60, 376, 100, 398},
        {0x00450Du, 106, 376, 234, 398}, {0x00450Eu, 240, 376, 363, 398}, {0x00451Au, 369, 376, 502, 398},
        {0x00451Du, 508, 376, 576, 398}, {0x004550u, 60, 406, 155, 428}, {0x004553u, 161, 406, 267, 428},
        {0x004554u, 273, 406, 341, 428}, {0x004529u, 347, 406, 436, 428},
    }},
};

static void test_settings_main_keeps_main_layout(void) {
    for (size_t s = 0; s < sizeof(k_settings_main_places) / sizeof(k_settings_main_places[0]); ++s) {
        const int w = k_settings_main_places[s].w, h = k_settings_main_places[s].h;
        const int pct = k_settings_main_places[s].pct;
        NkUiTextBackend text = screen_test_text_backend();
        PlayerUiSettingsModel model;
        NkUiScrollState state = {0};
        float density = 1.0f;
        NkUi *ui = settings_main_ui(w, h, pct, &model, &text, &density);
        CHECK(ui != NULL, "create the Settings page to measure");
        if (!ui) continue;
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_settings(ui, &model);
        const NkUiDrawList *draw = end_frame(ui);
        if (!nk_ui_scroll_state(ui, NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x000020u), &state) ||
            state.offset != 0.0f ||
            fabsf(state.max_offset - k_settings_main_places[s].max_scroll) > 0.5f) {
            fprintf(stderr, "FAIL: %dx%d at %d%%: the page opens at %.2f of %.2f, main at 0 of %.0f\n",
                    w, h, pct, state.offset, state.max_offset, k_settings_main_places[s].max_scroll);
            ++failures;
        }
        for (int i = 0; i < SETTINGS_MAIN_PLACES; ++i) {
            const SettingsMainPlace *want = &k_settings_main_places[s].at[i];
            SettingsMainPlace got = {want->id, -1, -1, -1, -1};
            NkUiRect rect = {0};
            if (nk_ui_element_rect(ui, want->id, &rect)) {
                NkUiPixelRect p = nk_ui_round_rect(rect, density);
                got.x0 = p.x0; got.y0 = p.y0; got.x1 = p.x1; got.y1 = p.y1;
            } else {
                const NkUiDrawCmd *run = find_command(draw, want->id, NK_UI_DRAW_TEXT, 0u);
                if (run) {
                    got.x0 = (int)run->bounds[0]; got.y0 = (int)run->bounds[1];
                    got.x1 = (int)run->bounds[2]; got.y1 = (int)run->bounds[3];
                }
            }
            if (got.x0 != want->x0 || got.y0 != want->y0 || got.x1 != want->x1 || got.y1 != want->y1) {
                fprintf(stderr, "FAIL: %dx%d at %d%%: 0x%08X at %d,%d-%d,%d, main %d,%d-%d,%d\n", w, h,
                        pct, (unsigned)want->id, got.x0, got.y0, got.x1, got.y1, want->x0, want->y0,
                        want->x1, want->y1);
                ++failures;
            }
        }
        nk_ui_destroy(ui);
    }
}

static void test_small_text_colours(void) {
    const PlayerUiAchievementRow locked = {"First steps", "Finish a lap.", 5u, false, NULL};
    PlayerUiTitleModel title = {
        .title = &k_titles[3],
        .achievements_status = "Set loaded",
        .achievement_rows = &locked,
        .achievement_count = 1u,
        .achievement_total = 2u,
        .achievements_more = "Showing 1 of 2."
    };
    PlayerUiLoveAllModel credits = {1280.0f, 800.0f, false, 1.0e6f};
    NkUiTextBackend text = screen_test_text_backend();
    NkUiConfig config = {0};
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    for (size_t i = 0u; i < launcher_theme_count(); ++i) {
        NkUiTheme theme;
        launcher_theme_colors(launcher_theme_at(i), &theme);
        config.theme = &theme;
        NkUi *ui = screen_ui_create(&config);
        CHECK(ui != NULL, "create the small text colour test");
        if (ui == NULL) return;
        set_test_viewport(ui, 1280, 800);
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_title(ui, &title);
        const NkUiDrawList *draw = end_frame(ui);
        CHECK(find_command(draw, NK_UI_ID(NK_UI_ID_SCREEN_TITLE, 0x001005u),
                           NK_UI_DRAW_TEXT, theme.muted) != NULL,
              "locked achievement description uses muted text");
        CHECK(find_command(draw, NK_UI_ID(NK_UI_ID_SCREEN_TITLE, 0x0000D0u),
                           NK_UI_DRAW_TEXT, theme.muted) != NULL,
              "achievement overflow note uses muted text");
        CHECK(enhanced_contrast(theme.muted, theme.surface_raised) >= 4.5,
              "achievement text reaches 4.5:1 on the card");

        /* Love All opens after another page, as in the launcher, and the host asks for the
           end of the credits on every frame after the first. After another page the list's
           size is known only once the page has drawn twice, so the third frame shows the note
           at the end. */
        credits.scroll_set = false;
        for (int frame = 0; frame < 3; ++frame) {
            nk_ui_begin(ui, 0.0);
            (void)player_ui_screen_love_all(ui, &credits);
            draw = end_frame(ui);
            credits.scroll_set = true;
        }
        NkUiScrollState list;
        CHECK(nk_ui_scroll_state(ui, player_ui_love_all_list_id(), &list) && list.max_offset > 0.0f &&
                  list.offset == list.max_offset,
              "Love All's credits scroll to their end");
        const NkUiDrawCmd *note = find_command(draw, NK_UI_ID(NK_UI_ID_SCREEN_ABOUT, 0x00A00Du),
                                               NK_UI_DRAW_TEXT, 0u);
        /* A missing note fails every check below: no colour reaches 4.5:1. */
        uint32_t note_rgba = note != NULL ? note->rgba_pm : 0u;
        CHECK(note != NULL, "Love All draws its credits note at the end of the credits");
        CHECK(note_rgba == theme.paper, "Love All credits note uses paper text");
        double wave = (enhanced_luminance(note_rgba) + 0.05) / (NK_UI_WAVES_LUMINANCE_MAX + 0.05);
        CHECK(enhanced_contrast(note_rgba, theme.surface) >= 4.5 && wave >= 4.5,
              "Love All credits note reaches 4.5:1 on the ground and the brightest wave");

        /* #4773: About's footnotes over the waves (source commit and data folder) and its
           credits note inside the card reach 4.5:1 in every launcher theme. */
        {
            PlayerUiAboutModel about = {0};
            about.logical_width = 1280.0f;
            about.logical_height = 800.0f;
            about.build_commit = "0123abc";
            about.data_root_line = "Data folder: C:\\example";
            nk_ui_begin(ui, 0.0);
            (void)player_ui_screen_about(ui, &about);
            draw = end_frame(ui);
            const NkUiId over_waves[2] = {
                NK_UI_ID(NK_UI_ID_SCREEN_ABOUT, 0x00002Du),
                NK_UI_ID(NK_UI_ID_SCREEN_ABOUT, 0x00002Fu)
            };
            for (size_t f = 0u; f < 2u; ++f) {
                const NkUiDrawCmd *foot = find_command(draw, over_waves[f], NK_UI_DRAW_TEXT, 0u);
                uint32_t foot_rgba = foot != NULL ? foot->rgba_pm : 0u;
                double foot_wave =
                    (enhanced_luminance(foot_rgba) + 0.05) / (NK_UI_WAVES_LUMINANCE_MAX + 0.05);
                CHECK(foot != NULL, "About draws its over-wave footnote");
                CHECK(foot_rgba == theme.muted, "About over-wave footnote uses muted text");
                CHECK(enhanced_contrast(foot_rgba, theme.surface) >= 4.5 && foot_wave >= 4.5,
                      "About over-wave footnote reaches 4.5:1 on the ground and brightest wave");
            }
            const NkUiDrawCmd *credits_note = find_command(draw, 0x500003F0u, NK_UI_DRAW_TEXT, 0u);
            uint32_t credits_rgba = credits_note != NULL ? credits_note->rgba_pm : 0u;
            CHECK(credits_note != NULL, "About draws its credits note inside the card");
            CHECK(credits_rgba == theme.muted, "About credits note uses muted text");
            CHECK(enhanced_contrast(credits_rgba, theme.surface_raised) >= 4.5,
                  "About credits note reaches 4.5:1 on its card");
        }
        nk_ui_destroy(ui);
    }
}

static void test_title_play_then_fonts(void) {
    static const struct { int w, h, pct; } sizes[] = {{1280, 720, 100}, {960, 540, 150}, {640, 480, 150}};
    static const NkUiNavDir moves[] = {NK_UI_DIR_DOWN, NK_UI_DIR_RIGHT, NK_UI_DIR_LEFT, NK_UI_DIR_UP};
    static const NkUiId order[] = {PLAYER_UI_ID_TITLE_PRIMARY, PLAYER_UI_ID_TITLE_FONT_NOTE_GET,
                                    PLAYER_UI_ID_TITLE_FONT_NOTE_HIDE, PLAYER_UI_ID_TITLE_FONT_NOTE_GET,
                                    PLAYER_UI_ID_TITLE_PRIMARY};
    const NkUiId package = NK_UI_ID(NK_UI_ID_SCREEN_TITLE, 0x26u);
    const NkUiId header = NK_UI_ID(NK_UI_ID_SCREEN_TITLE, 0x28u);
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        NkUiViewport vp = launcher_viewport(sizes[i].w, sizes[i].h, 1.0f);
        NkUiScale scale = nk_ui_scale_for_viewport(&vp);
        NkUiTextBackend text = screen_test_text_backend();
        NkUiConfig config = {0};
        PlayerUiTitleModel model = {0};
        config.host = NK_UI_HOST_LAUNCHER;
        config.text = &text;
        NkUi *ui = screen_ui_create(&config);
        CHECK(ui != NULL, "create the title navigation UI");
        if (!ui) continue;
        vp.text_size_pct = sizes[i].pct;
        nk_ui_set_viewport(ui, &vp);
        model.logical_width = scale.logical_w;
        model.logical_height = scale.logical_h;
        model.title = &k_titles[0];
        model.font_note_text = PLAYER_FONT_NOTE_TEXT;
        for (size_t step = 0; step < sizeof(order) / sizeof(order[0]); ++step) {
            if (step) push_nav(ui, moves[step - 1]);
            const NkUiDrawList *draw = NULL;
            for (int frame = 0; frame < 2; ++frame) {
                nk_ui_begin(ui, 0.0);
                (void)player_ui_screen_title(ui, &model);
                draw = end_frame(ui);
            }
            char why[128];
            snprintf(why, sizeof(why), "PLAY to Fonts and back at %dx%d step %zu: expected %04X, got %04X",
                     sizes[i].w, sizes[i].h, step, order[step], nk_ui_focused(ui));
            CHECK(nk_ui_focused(ui) == order[step], why);
            if (!step) {
                NkUiRect body, play, back, fonts;
                CHECK(nk_ui_element_rect(ui, NK_UI_ID(NK_UI_ID_SCREEN_TITLE, 0x20u), &body) &&
                          nk_ui_element_rect(ui, PLAYER_UI_ID_TITLE_PRIMARY, &play) &&
                          rect_inside(play, body) &&
                          rect_inside(play, (NkUiRect){0, 0, scale.logical_w, scale.logical_h}) &&
                          find_command(draw, PLAYER_UI_ID_TITLE_PRIMARY, NK_UI_DRAW_TEXT, 0u),
                      "PLAY is fully visible in the title body at rest with Fonts shown");
                /* Back is last, even when the action buttons wrap. */
                CHECK(nk_ui_element_rect(ui, PLAYER_UI_ID_TITLE_BACK, &back) &&
                          nk_ui_element_rect(ui, NK_UI_ID(NK_UI_ID_SCREEN_TITLE, 0x78u), &fonts) &&
                          fonts.y >= back.y + back.h,
                      "the Fonts card starts below the last action button");
                CHECK(find_command(draw, header, NK_UI_DRAW_RECTANGLE, 0u) &&
                          !find_command(draw, package, NK_UI_DRAW_RECTANGLE, 0u),
                      "READY appears under the title alone");
            }
        }
        PlayerUiTitle older = k_titles[0];
        char warning[32];
        older.library_status = "Out of date";
        older.status_marker = "▲";
        older.status_rgba = nk_ui_theme_n1()->warning;
        older.rebuild_offered = true;
        model.title = &older;
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_title(ui, &model);
        const NkUiDrawList *draw = end_frame(ui);
        CHECK(find_command(draw, package, NK_UI_DRAW_RECTANGLE, 0u) &&
                  draw_text_of(draw, nk_ui_child_id(package, 2u), warning, sizeof(warning)) &&
                  strcmp(warning, "OUT OF DATE") == 0,
              "a playable older build keeps OUT OF DATE on the package card beside Rebuild");
        model.title = &k_titles[1];
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_title(ui, &model);
        CHECK(find_command(end_frame(ui), package, NK_UI_DRAW_RECTANGLE, 0u),
              "Needs setup keeps the package chip");
        nk_ui_destroy(ui);
    }
}

/* #4530 review: after a walk down to the page buttons, which scrolls the page where it is
   longer than the window, and back up to Resolution, Right and Left keep to the first row
   (Game volume - and back) and Confirm changes the resolution; focus never leaves the cards
   for the top bar's SETTINGS tab, whose Confirm would close the page. */
static void test_settings_main_walk_back_keeps_the_row(int w, int h, int pct) {
    static const NkUiNavDir walk[] = {NK_UI_DIR_DOWN, NK_UI_DIR_DOWN, NK_UI_DIR_DOWN, NK_UI_DIR_DOWN,
                                      NK_UI_DIR_DOWN, NK_UI_DIR_DOWN, NK_UI_DIR_UP, NK_UI_DIR_UP,
                                      NK_UI_DIR_UP, NK_UI_DIR_UP, NK_UI_DIR_UP, NK_UI_DIR_UP};
    NkUiTextBackend text = screen_test_text_backend();
    PlayerUiSettingsModel model;
    NkUi *ui = settings_main_ui(w, h, pct, &model, &text, NULL);
    NkUiId seen[16] = {0};
    size_t n = 0;
    CHECK(ui != NULL, "create the Settings page to walk");
    if (!ui) return;
    for (size_t i = 0; i < sizeof(walk) / sizeof(walk[0]) + 2u; ++i) {
        push_nav(ui, i < sizeof(walk) / sizeof(walk[0]) ? walk[i]
                     : i == sizeof(walk) / sizeof(walk[0]) ? NK_UI_DIR_RIGHT : NK_UI_DIR_LEFT);
        for (int frame = 0; frame < 2; ++frame) {
            nk_ui_begin(ui, 0.0);
            (void)player_ui_screen_settings(ui, &model);
            (void)end_frame(ui);
        }
        if (n < sizeof(seen) / sizeof(seen[0])) seen[n++] = nk_ui_focused(ui);
    }
    NkUiEvent activate = {0};
    activate.type = NK_UI_EV_ACTIVATE;
    activate.down = true;
    nk_ui_push_event(ui, &activate);
    nk_ui_begin(ui, 0.0);
    PlayerUiAction action = player_ui_screen_settings(ui, &model);
    (void)end_frame(ui);
    const bool below = seen[5] == PLAYER_UI_ID_SETTINGS_DONE || seen[5] == PLAYER_UI_ID_SETTINGS_ONLINE ||
                       seen[5] == PLAYER_UI_ID_SETTINGS_NOTICES;
    if (!below || seen[11] != PLAYER_UI_ID_SETTINGS_RESOLUTION ||
        seen[12] != PLAYER_UI_ID_SETTINGS_VOLUME_DOWN || seen[13] != PLAYER_UI_ID_SETTINGS_RESOLUTION ||
        !settings_op_is(action, PLAYER_UI_SETTINGS_CYCLE_RESOLUTION)) {
        fprintf(stderr, "FAIL: %dx%d at %d%%: walk down and back, Right, Left, Confirm:", w, h, pct);
        for (size_t i = 0; i < n; ++i) fprintf(stderr, " %X", (unsigned)seen[i]);
        fprintf(stderr, " then action %d op %d\n", (int)action.kind, (int)action.primary);
        ++failures;
    }
    nk_ui_destroy(ui);
}

/* A held switch's track as the held press paints it: ON takes the pressed accent, as a held
   primary button's fill does, and OFF lights its edge in the knob's tone. The knob and the
   word keep the stored state until the release. */
static void check_held_switch(const NkUiDrawList *draw, NkUiId id, bool on) {
    const NkUiTheme *theme = nk_ui_theme_n1();
    const NkUiId track_id = nk_ui_child_id(id, 4u);
    const NkUiDrawCmd *track = find_command(draw, track_id, NK_UI_DRAW_RECTANGLE,
                                            on ? theme->accent_pressed : theme->line_strong);
    const NkUiDrawCmd *knob = find_command(draw, nk_ui_child_id(track_id, 1u), NK_UI_DRAW_RECTANGLE,
                                           on ? theme->ink : theme->muted);
    const NkUiDrawCmd *word = find_command(draw, id, NK_UI_DRAW_TEXT, on ? theme->paper : theme->muted);
    char label[16] = "";
    CHECK(track && knob && word && draw_text_of(draw, id, label, sizeof(label)) &&
              strcmp(label, on ? "ON" : "OFF") == 0 &&
              (on ? knob->bounds[0] + knob->bounds[2] > track->bounds[0] + track->bounds[2]
                  : knob->bounds[0] + knob->bounds[2] < track->bounds[0] + track->bounds[2]),
          "a held switch keeps its word and knob for the stored state");
    if (on) {
        CHECK(!find_command(draw, track_id, NK_UI_DRAW_RECTANGLE, theme->accent_dark) &&
                  theme->accent_pressed != theme->accent_dark,
              "a held ON switch's track takes the pressed accent of a held primary button");
    } else {
        CHECK(find_command(draw, track_id, NK_UI_DRAW_BORDER, theme->muted) &&
                  !find_command(draw, track_id, NK_UI_DRAW_BORDER, theme->selected_neutral_edge),
              "a held OFF switch's track edge lights up in the knob's tone");
    }
}

/* #4530 picture review P4: the held cue reads as clearly as a held primary button's, for an
   ON and an OFF switch (VSync and Game fullscreen), with the mouse and with touch. */
static void test_settings_switch_held_cue(int w, int h, int pct) {
    static const NkUiId ids[] = {PLAYER_UI_ID_SETTINGS_VSYNC, PLAYER_UI_ID_SETTINGS_FULLSCREEN};
    for (int touch = 0; touch < 2; ++touch) {
        for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
            NkUiTextBackend text = screen_test_text_backend();
            PlayerUiSettingsModel model;
            NkUiPrefs prefs = {0};
            NkUiEvent press = {0};
            NkUiRect rect = {0};
            NkUi *ui = settings_main_ui(w, h, pct, &model, &text, NULL);
            CHECK(ui != NULL, "create the Settings page for a held switch");
            if (!ui) return;
            prefs.reduce_motion = true;
            prefs.touch = touch != 0;
            nk_ui_set_prefs(ui, &prefs);
            CHECK(nk_ui_element_rect(ui, ids[i], &rect), "the switch is laid out");
            press.type = NK_UI_EV_POINTER;
            press.x = rect.x + rect.w * 0.5f;
            press.y = rect.y + rect.h * 0.5f;
            press.down = true;
            nk_ui_push_event(ui, &press);
            for (int frame = 0; frame < 2; ++frame) {
                nk_ui_begin(ui, 0.0);
                (void)player_ui_screen_settings(ui, &model);
                const NkUiDrawList *draw = end_frame(ui);
                CHECK(nk_ui_pressed(ui, ids[i]), "the switch is held");
                check_held_switch(draw, ids[i], ids[i] == PLAYER_UI_ID_SETTINGS_VSYNC);
            }
            press.down = false;
            nk_ui_push_event(ui, &press);
            for (int frame = 0; frame < 2; ++frame) {
                nk_ui_begin(ui, 0.0);
                (void)player_ui_screen_settings(ui, &model);
                const NkUiDrawList *draw = end_frame(ui);
                /* Released: back to the rest look of the stored state. */
                if (frame == 1) {
                    check_switch(draw, ids[i], ids[i] == PLAYER_UI_ID_SETTINGS_VSYNC, false,
                                 nk_ui_density(ui));
                }
            }
            nk_ui_destroy(ui);
        }
    }
}

/* #4530: a switch held down shows the pressed ground and keeps its state (the ON word,
   the knob to the right, no solid accent fill), and the release changes it once. */
static void test_settings_switch_held_press(int w, int h, int pct, bool touch) {
    const NkUiTheme *theme = nk_ui_theme_n1();
    const NkUiId id = PLAYER_UI_ID_SETTINGS_VSYNC;
    NkUiTextBackend text = screen_test_text_backend();
    PlayerUiSettingsModel model;
    NkUiPrefs prefs = {0};
    NkUiEvent press = {0};
    NkUiRect rect = {0};
    float density = 1.0f;
    int toggles = 0;
    NkUi *ui = settings_main_ui(w, h, pct, &model, &text, &density);
    CHECK(ui != NULL, "create the Settings page for a held press");
    if (!ui) return;
    prefs.reduce_motion = true;
    prefs.touch = touch;
    nk_ui_set_prefs(ui, &prefs);
    CHECK(nk_ui_element_rect(ui, id, &rect), "the VSync switch is laid out");
    press.type = NK_UI_EV_POINTER;
    press.x = rect.x + rect.w * 0.5f;
    press.y = rect.y + rect.h * 0.5f;
    press.down = true;
    nk_ui_push_event(ui, &press);
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        PlayerUiAction held = player_ui_screen_settings(ui, &model);
        const NkUiDrawList *draw = end_frame(ui);
        toggles += settings_op_is(held, PLAYER_UI_SETTINGS_TOGGLE_VSYNC) ? 1 : 0;
        CHECK(nk_ui_pressed(ui, id) && find_command(draw, id, NK_UI_DRAW_RECTANGLE, theme->pressed) &&
                  !find_command(draw, id, NK_UI_DRAW_RECTANGLE, theme->accent_dark) &&
                  !find_command(draw, id, NK_UI_DRAW_RECTANGLE, theme->accent_pressed),
              "a held ON switch shows the pressed ground, not a solid accent fill");
        check_held_switch(draw, id, true);
    }
    CHECK(toggles == 0, "holding the switch down changes nothing yet");
    press.down = false;
    nk_ui_push_event(ui, &press);
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        PlayerUiAction released = player_ui_screen_settings(ui, &model);
        (void)end_frame(ui);
        toggles += settings_op_is(released, PLAYER_UI_SETTINGS_TOGGLE_VSYNC) ? 1 : 0;
    }
    CHECK(toggles == 1, "the release changes the switch exactly once");
    nk_ui_destroy(ui);
}

/* #4530 round 6: a switch elsewhere takes the place of a button too, and changes nothing
   else about its page. On Controls (mouse aiming), the wizard's options, Settings > Online,
   Online play, Updates and Build tools and cache, the Cheats panel, a game page's 60 FPS
   switch, the developer log and Settings > Enhanced (the library's rows on every tab), each
   switch, and the card it sits in, keeps the top and bottom that origin/main gave the button
   or row there, at four window and text sizes. The numbers are origin/main's own (b903b0e6f):
   except Build tools and cache, measured on 51a6af322 after #4594 added the size rows.
   The probes used this file's flow cases and this selftest's flags (-O2: at -O0 one
   Enhanced card at 960x540/150% rounds a pixel differently), in device pixels (x0, y0, x1,
   y1); only the tops and bottoms are compared, since a switch reads ON or OFF where the button had a longer
   label. tab is the Enhanced tab, -1 for the other pages. The game page's rows (Play mode,
   Enhanced options, the 60 FPS switch and the ENHANCEMENTS card, FLOW_PAGE_TITLE_ACE) are the
   branch base's (9726b8647), probed the same way. A switch is not as wide as the button it
   replaced, so between these sizes the 60 FPS switch can start the card's next line at a
   window a few pixels from where the button did: test_title_ace_row_keeps_its_order holds
   Left and Right across that band. */
typedef struct { FlowCase which; int tab, w, h, pct; NkUiId id; int x0, y0, x1, y1; } SwitchPagePlace;
static const SwitchPagePlace k_switch_page_places[] = {
/* SWITCH_PAGE_PLACES_BEGIN (generated by the probe of origin/main) */
/* The Online page rows 0x455C, 0x4563 and 0x4565 sit one row lower than on origin/main: the Local play
   switch (#4085) is a new row above them. Every other place is origin/main's. */
    {FLOW_CONTROLLER_AIM_ON, -1, 1280, 720, 100, 0x00462Fu, 324, 277, 436, 321},
    {FLOW_CONTROLLER_AIM_ON, -1, 1280, 720, 100, 0x004634u, 324, 427, 436, 471},
    {FLOW_CONTROLLER_AIM_ON, -1, 1280, 720, 100, 0x004635u, 324, 477, 436, 521},
    {FLOW_CONTROLLER_AIM_ON, -1, 1280, 720, 100, 0x60000021u, 280, 109, 1000, 619},
    {FLOW_WIZ_OPTIONS, -1, 1280, 720, 100, 0x004308u, 254, 361, 474, 405},
    {FLOW_WIZ_OPTIONS, -1, 1280, 720, 100, 0x60000021u, 210, 193, 1070, 536},
    {FLOW_SETTINGS_ONLINE, -1, 1280, 720, 100, 0x004515u, 304, 225, 551, 269},
    {FLOW_SETTINGS_ONLINE, -1, 1280, 720, 100, 0x004556u, 304, 275, 551, 319},
    {FLOW_SETTINGS_ONLINE, -1, 1280, 720, 100, 0x004563u, 304, 475, 551, 519},
    {FLOW_SETTINGS_ONLINE, -1, 1280, 720, 100, 0x004565u, 304, 525, 551, 569},
    {FLOW_SETTINGS_ONLINE, -1, 1280, 720, 100, 0x00455Cu, 304, 575, 551, 619},
    {FLOW_SETTINGS_ONLINE, -1, 1280, 720, 100, 0x60000021u, 260, 80, 1020, 648},
    {FLOW_SETTINGS_ONLINE_PLAY, -1, 1280, 720, 100, 0x00456Du, 304, 267, 524, 311},
    {FLOW_SETTINGS_ONLINE_PLAY, -1, 1280, 720, 100, 0x60000021u, 260, 80, 1020, 648},
    {FLOW_SETTINGS_UPDATES, -1, 1280, 720, 100, 0x004522u, 304, 437, 524, 481},
    {FLOW_SETTINGS_UPDATES, -1, 1280, 720, 100, 0x60000021u, 260, 149, 1020, 579},
    {FLOW_SETTINGS_BUILD_CACHE, -1, 1280, 720, 100, 0x00451Bu, 204, 278, 435, 322},
    {FLOW_SETTINGS_BUILD_CACHE, -1, 1280, 720, 100, 0x60000021u, 160, 112, 1120, 617},
    {FLOW_PAGE_CHEATS, -1, 1280, 720, 100, 0x004461u, 308, 288, 428, 332},
    {FLOW_PAGE_CHEATS, -1, 1280, 720, 100, 0x004470u, 871, 458, 958, 492},
    {FLOW_PAGE_CHEATS, -1, 1280, 720, 100, 0x004471u, 879, 496, 958, 530},
    {FLOW_PAGE_CHEATS, -1, 1280, 720, 100, 0x004472u, 879, 534, 958, 568},
    {FLOW_PAGE_CHEATS, -1, 1280, 720, 100, 0x004473u, 871, 618, 958, 652},
    {FLOW_PAGE_CHEATS, -1, 1280, 720, 100, 0x60000021u, 280, 80, 1000, 648},
    {FLOW_DEVLOG, -1, 1280, 720, 100, 0x004704u, 216, 586, 429, 630},
    {FLOW_SETTINGS_ACE, 0, 1280, 720, 100, 0x004543u, 124, 406, 771, 450},
    {FLOW_SETTINGS_ACE, 0, 1280, 720, 100, 0x004544u, 124, 856, 771, 900},
    {FLOW_SETTINGS_ACE, 0, 1280, 720, 100, 0x004547u, 124, 451, 771, 495},
    {FLOW_SETTINGS_ACE, 0, 1280, 720, 100, 0x00454Cu, 124, 496, 771, 540},
    {FLOW_SETTINGS_ACE, 0, 1280, 720, 100, 0x00454Fu, 124, 586, 771, 630},
    {FLOW_SETTINGS_ACE, 0, 1280, 720, 100, 0x004680u, 124, 631, 771, 675},
    {FLOW_SETTINGS_ACE, 0, 1280, 720, 100, 0x004681u, 124, 676, 771, 720},
    {FLOW_SETTINGS_ACE, 0, 1280, 720, 100, 0x004682u, 124, 541, 771, 585},
    {FLOW_SETTINGS_ACE, 0, 1280, 720, 100, 0x004686u, 124, 721, 771, 765},
    {FLOW_SETTINGS_ACE, 0, 1280, 720, 100, 0x004687u, 124, 766, 771, 810},
    {FLOW_SETTINGS_ACE, 0, 1280, 720, 100, 0x004688u, 124, 811, 771, 855},
    {FLOW_SETTINGS_ACE, 0, 1280, 720, 100, 0x60000021u, 80, 93, 1200, 636},
    {FLOW_SETTINGS_ACE, 1, 1280, 720, 100, 0x004548u, 124, 406, 771, 450},
    {FLOW_SETTINGS_ACE, 1, 1280, 720, 100, 0x60000021u, 80, 93, 1200, 636},
    {FLOW_SETTINGS_ACE, 2, 1280, 720, 100, 0x004549u, 124, 406, 771, 450},
    {FLOW_SETTINGS_ACE, 2, 1280, 720, 100, 0x004685u, 124, 451, 771, 495},
    {FLOW_SETTINGS_ACE, 2, 1280, 720, 100, 0x60000021u, 80, 93, 1200, 636},
    {FLOW_SETTINGS_ACE, 3, 1280, 720, 100, 0x00454Du, 124, 406, 771, 450},
    {FLOW_SETTINGS_ACE, 3, 1280, 720, 100, 0x60000021u, 80, 93, 1200, 636},
    {FLOW_SETTINGS_ACE, 4, 1280, 720, 100, 0x004545u, 124, 406, 771, 450},
    {FLOW_SETTINGS_ACE, 4, 1280, 720, 100, 0x004546u, 124, 451, 771, 495},
    {FLOW_SETTINGS_ACE, 4, 1280, 720, 100, 0x60000021u, 80, 93, 1200, 636},
    {FLOW_SETTINGS_ACE, 5, 1280, 720, 100, 0x00454Au, 124, 406, 771, 450},
    {FLOW_SETTINGS_ACE, 5, 1280, 720, 100, 0x00454Bu, 124, 451, 771, 495},
    {FLOW_SETTINGS_ACE, 5, 1280, 720, 100, 0x00454Eu, 124, 496, 771, 540},
    {FLOW_SETTINGS_ACE, 5, 1280, 720, 100, 0x004683u, 124, 541, 771, 585},
    {FLOW_SETTINGS_ACE, 5, 1280, 720, 100, 0x004684u, 124, 586, 771, 630},
    {FLOW_SETTINGS_ACE, 5, 1280, 720, 100, 0x60000021u, 80, 93, 1200, 636},
    {FLOW_CONTROLLER_AIM_ON, -1, 960, 540, 100, 0x00462Fu, 243, 208, 327, 241},
    {FLOW_CONTROLLER_AIM_ON, -1, 960, 540, 100, 0x004634u, 243, 320, 327, 353},
    {FLOW_CONTROLLER_AIM_ON, -1, 960, 540, 100, 0x004635u, 243, 358, 327, 391},
    {FLOW_CONTROLLER_AIM_ON, -1, 960, 540, 100, 0x60000021u, 210, 82, 750, 464},
    {FLOW_WIZ_OPTIONS, -1, 960, 540, 100, 0x004308u, 191, 270, 356, 303},
    {FLOW_WIZ_OPTIONS, -1, 960, 540, 100, 0x60000021u, 158, 144, 803, 402},
    {FLOW_SETTINGS_ONLINE, -1, 960, 540, 100, 0x004515u, 228, 169, 420, 202},
    {FLOW_SETTINGS_ONLINE, -1, 960, 540, 100, 0x004556u, 228, 206, 420, 239},
    {FLOW_SETTINGS_ONLINE, -1, 960, 540, 100, 0x004563u, 228, 356, 420, 389},
    {FLOW_SETTINGS_ONLINE, -1, 960, 540, 100, 0x004565u, 228, 394, 420, 427},
    {FLOW_SETTINGS_ONLINE, -1, 960, 540, 100, 0x00455Cu, 228, 431, 420, 464},
    {FLOW_SETTINGS_ONLINE, -1, 960, 540, 100, 0x60000021u, 195, 60, 765, 486},
    {FLOW_SETTINGS_ONLINE_PLAY, -1, 960, 540, 100, 0x00456Du, 228, 200, 393, 233},
    {FLOW_SETTINGS_ONLINE_PLAY, -1, 960, 540, 100, 0x60000021u, 195, 60, 765, 486},
    {FLOW_SETTINGS_UPDATES, -1, 960, 540, 100, 0x004522u, 228, 328, 393, 361},
    {FLOW_SETTINGS_UPDATES, -1, 960, 540, 100, 0x60000021u, 195, 112, 765, 434},
    {FLOW_SETTINGS_BUILD_CACHE, -1, 960, 540, 100, 0x00451Bu, 153, 208, 332, 241},
    {FLOW_SETTINGS_BUILD_CACHE, -1, 960, 540, 100, 0x60000021u, 120, 84, 840, 462},
    {FLOW_PAGE_CHEATS, -1, 960, 540, 100, 0x004461u, 231, 216, 324, 249},
    {FLOW_PAGE_CHEATS, -1, 960, 540, 100, 0x004470u, 661, 344, 718, 369},
    {FLOW_PAGE_CHEATS, -1, 960, 540, 100, 0x004471u, 666, 372, 719, 398},
    {FLOW_PAGE_CHEATS, -1, 960, 540, 100, 0x004472u, 666, 401, 719, 426},
    {FLOW_PAGE_CHEATS, -1, 960, 540, 100, 0x004473u, 661, 464, 719, 489},
    {FLOW_PAGE_CHEATS, -1, 960, 540, 100, 0x60000021u, 210, 60, 750, 486},
    {FLOW_DEVLOG, -1, 960, 540, 100, 0x004704u, 164, 440, 329, 473},
    {FLOW_SETTINGS_ACE, 0, 960, 540, 100, 0x004543u, 93, 304, 578, 337},
    {FLOW_SETTINGS_ACE, 0, 960, 540, 100, 0x004544u, 93, 642, 578, 675},
    {FLOW_SETTINGS_ACE, 0, 960, 540, 100, 0x004547u, 93, 338, 578, 371},
    {FLOW_SETTINGS_ACE, 0, 960, 540, 100, 0x00454Cu, 93, 372, 578, 405},
    {FLOW_SETTINGS_ACE, 0, 960, 540, 100, 0x00454Fu, 93, 439, 578, 472},
    {FLOW_SETTINGS_ACE, 0, 960, 540, 100, 0x004680u, 93, 473, 578, 506},
    {FLOW_SETTINGS_ACE, 0, 960, 540, 100, 0x004681u, 93, 507, 578, 540},
    {FLOW_SETTINGS_ACE, 0, 960, 540, 100, 0x004682u, 93, 405, 578, 438},
    {FLOW_SETTINGS_ACE, 0, 960, 540, 100, 0x004686u, 93, 540, 578, 573},
    {FLOW_SETTINGS_ACE, 0, 960, 540, 100, 0x004687u, 93, 574, 578, 607},
    {FLOW_SETTINGS_ACE, 0, 960, 540, 100, 0x004688u, 93, 608, 578, 641},
    {FLOW_SETTINGS_ACE, 0, 960, 540, 100, 0x60000021u, 60, 69, 900, 477},
    {FLOW_SETTINGS_ACE, 1, 960, 540, 100, 0x004548u, 93, 304, 578, 337},
    {FLOW_SETTINGS_ACE, 1, 960, 540, 100, 0x60000021u, 60, 69, 900, 477},
    {FLOW_SETTINGS_ACE, 2, 960, 540, 100, 0x004549u, 93, 304, 578, 337},
    {FLOW_SETTINGS_ACE, 2, 960, 540, 100, 0x004685u, 93, 338, 578, 371},
    {FLOW_SETTINGS_ACE, 2, 960, 540, 100, 0x60000021u, 60, 69, 900, 477},
    {FLOW_SETTINGS_ACE, 3, 960, 540, 100, 0x00454Du, 93, 304, 578, 337},
    {FLOW_SETTINGS_ACE, 3, 960, 540, 100, 0x60000021u, 60, 69, 900, 477},
    {FLOW_SETTINGS_ACE, 4, 960, 540, 100, 0x004545u, 93, 304, 578, 337},
    {FLOW_SETTINGS_ACE, 4, 960, 540, 100, 0x004546u, 93, 338, 578, 371},
    {FLOW_SETTINGS_ACE, 4, 960, 540, 100, 0x60000021u, 60, 69, 900, 477},
    {FLOW_SETTINGS_ACE, 5, 960, 540, 100, 0x00454Au, 93, 304, 578, 337},
    {FLOW_SETTINGS_ACE, 5, 960, 540, 100, 0x00454Bu, 93, 338, 578, 371},
    {FLOW_SETTINGS_ACE, 5, 960, 540, 100, 0x00454Eu, 93, 372, 578, 405},
    {FLOW_SETTINGS_ACE, 5, 960, 540, 100, 0x004683u, 93, 405, 578, 438},
    {FLOW_SETTINGS_ACE, 5, 960, 540, 100, 0x004684u, 93, 439, 578, 472},
    {FLOW_SETTINGS_ACE, 5, 960, 540, 100, 0x60000021u, 60, 69, 900, 477},
    {FLOW_CONTROLLER_AIM_ON, -1, 960, 540, 150, 0x00462Fu, 243, 236, 327, 269},
    {FLOW_CONTROLLER_AIM_ON, -1, 960, 540, 150, 0x004634u, 243, 349, 327, 382},
    {FLOW_CONTROLLER_AIM_ON, -1, 960, 540, 150, 0x004635u, 243, 386, 327, 419},
    {FLOW_CONTROLLER_AIM_ON, -1, 960, 540, 150, 0x60000021u, 210, 53, 750, 493},
    {FLOW_WIZ_OPTIONS, -1, 960, 540, 150, 0x004308u, 191, 247, 402, 280},
    {FLOW_WIZ_OPTIONS, -1, 960, 540, 150, 0x60000021u, 158, 100, 803, 446},
    {FLOW_SETTINGS_ONLINE, -1, 960, 540, 150, 0x004515u, 228, 193, 497, 226},
    {FLOW_SETTINGS_ONLINE, -1, 960, 540, 150, 0x004556u, 228, 290, 497, 323},
    {FLOW_SETTINGS_ONLINE, -1, 960, 540, 150, 0x004563u, 228, 704, 497, 737},
    {FLOW_SETTINGS_ONLINE, -1, 960, 540, 150, 0x004565u, 228, 802, 497, 835},
    {FLOW_SETTINGS_ONLINE, -1, 960, 540, 150, 0x00455Cu, 228, 923, 497, 956},
    {FLOW_SETTINGS_ONLINE, -1, 960, 540, 150, 0x60000021u, 195, 60, 765, 486},
    {FLOW_SETTINGS_ONLINE_PLAY, -1, 960, 540, 150, 0x00456Du, 228, 265, 430, 298},
    {FLOW_SETTINGS_ONLINE_PLAY, -1, 960, 540, 150, 0x60000021u, 195, 60, 765, 486},
    {FLOW_SETTINGS_UPDATES, -1, 960, 540, 150, 0x004522u, 228, 347, 440, 380},
    {FLOW_SETTINGS_UPDATES, -1, 960, 540, 150, 0x60000021u, 195, 60, 765, 486},
    {FLOW_SETTINGS_BUILD_CACHE, -1, 960, 540, 150, 0x00451Bu, 153, 241, 403, 274},
    {FLOW_SETTINGS_BUILD_CACHE, -1, 960, 540, 150, 0x60000021u, 120, 60, 840, 486},
    {FLOW_PAGE_CHEATS, -1, 960, 540, 150, 0x004461u, 231, 289, 355, 322},
    {FLOW_PAGE_CHEATS, -1, 960, 540, 150, 0x004470u, 633, 457, 718, 482},
    {FLOW_PAGE_CHEATS, -1, 960, 540, 150, 0x004471u, 641, 485, 718, 511},
    {FLOW_PAGE_CHEATS, -1, 960, 540, 150, 0x004472u, 641, 514, 718, 539},
    {FLOW_PAGE_CHEATS, -1, 960, 540, 150, 0x004473u, 633, 617, 718, 643},
    {FLOW_PAGE_CHEATS, -1, 960, 540, 150, 0x60000021u, 210, 60, 750, 486},
    {FLOW_DEVLOG, -1, 960, 540, 150, 0x004704u, 188, 440, 419, 473},
    {FLOW_SETTINGS_ACE, 0, 960, 540, 150, 0x004543u, 93, 337, 629, 375},
    {FLOW_SETTINGS_ACE, 0, 960, 540, 150, 0x004544u, 93, 720, 629, 757},
    {FLOW_SETTINGS_ACE, 0, 960, 540, 150, 0x004547u, 93, 375, 629, 413},
    {FLOW_SETTINGS_ACE, 0, 960, 540, 150, 0x00454Cu, 93, 414, 629, 451},
    {FLOW_SETTINGS_ACE, 0, 960, 540, 150, 0x00454Fu, 93, 490, 629, 528},
    {FLOW_SETTINGS_ACE, 0, 960, 540, 150, 0x004680u, 93, 528, 629, 566},
    {FLOW_SETTINGS_ACE, 0, 960, 540, 150, 0x004681u, 93, 567, 629, 604},
    {FLOW_SETTINGS_ACE, 0, 960, 540, 150, 0x004682u, 93, 452, 629, 489},
    {FLOW_SETTINGS_ACE, 0, 960, 540, 150, 0x004686u, 93, 605, 629, 642},
    {FLOW_SETTINGS_ACE, 0, 960, 540, 150, 0x004687u, 93, 643, 629, 681},
    {FLOW_SETTINGS_ACE, 0, 960, 540, 150, 0x004688u, 93, 681, 629, 719},
    {FLOW_SETTINGS_ACE, 0, 960, 540, 150, 0x60000021u, 60, 61, 900, 485},
    {FLOW_SETTINGS_ACE, 1, 960, 540, 150, 0x004548u, 93, 337, 629, 375},
    {FLOW_SETTINGS_ACE, 1, 960, 540, 150, 0x60000021u, 60, 61, 900, 485},
    {FLOW_SETTINGS_ACE, 2, 960, 540, 150, 0x004549u, 93, 337, 629, 375},
    {FLOW_SETTINGS_ACE, 2, 960, 540, 150, 0x004685u, 93, 375, 629, 413},
    {FLOW_SETTINGS_ACE, 2, 960, 540, 150, 0x60000021u, 60, 61, 900, 485},
    {FLOW_SETTINGS_ACE, 3, 960, 540, 150, 0x00454Du, 93, 337, 629, 375},
    {FLOW_SETTINGS_ACE, 3, 960, 540, 150, 0x60000021u, 60, 61, 900, 485},
    {FLOW_SETTINGS_ACE, 4, 960, 540, 150, 0x004545u, 93, 337, 629, 375},
    {FLOW_SETTINGS_ACE, 4, 960, 540, 150, 0x004546u, 93, 375, 629, 413},
    {FLOW_SETTINGS_ACE, 4, 960, 540, 150, 0x60000021u, 60, 61, 900, 485},
    {FLOW_SETTINGS_ACE, 5, 960, 540, 150, 0x00454Au, 93, 337, 629, 375},
    {FLOW_SETTINGS_ACE, 5, 960, 540, 150, 0x00454Bu, 93, 375, 629, 413},
    {FLOW_SETTINGS_ACE, 5, 960, 540, 150, 0x00454Eu, 93, 414, 629, 451},
    {FLOW_SETTINGS_ACE, 5, 960, 540, 150, 0x004683u, 93, 452, 629, 489},
    {FLOW_SETTINGS_ACE, 5, 960, 540, 150, 0x004684u, 93, 490, 629, 528},
    {FLOW_SETTINGS_ACE, 5, 960, 540, 150, 0x60000021u, 60, 61, 900, 485},
    {FLOW_CONTROLLER_AIM_ON, -1, 640, 480, 150, 0x00462Fu, 162, 218, 218, 240},
    {FLOW_CONTROLLER_AIM_ON, -1, 640, 480, 150, 0x004634u, 162, 293, 218, 315},
    {FLOW_CONTROLLER_AIM_ON, -1, 640, 480, 150, 0x004635u, 162, 318, 218, 340},
    {FLOW_CONTROLLER_AIM_ON, -1, 640, 480, 150, 0x60000021u, 140, 96, 500, 389},
    {FLOW_WIZ_OPTIONS, -1, 640, 480, 150, 0x004308u, 127, 225, 271, 247},
    {FLOW_WIZ_OPTIONS, -1, 640, 480, 150, 0x60000021u, 105, 127, 535, 357},
    {FLOW_SETTINGS_ONLINE, -1, 640, 480, 150, 0x004515u, 152, 129, 335, 151},
    {FLOW_SETTINGS_ONLINE, -1, 640, 480, 150, 0x004556u, 152, 194, 335, 216},
    {FLOW_SETTINGS_ONLINE, -1, 640, 480, 150, 0x004563u, 152, 470, 335, 492},
    {FLOW_SETTINGS_ONLINE, -1, 640, 480, 150, 0x004565u, 152, 535, 335, 557},
    {FLOW_SETTINGS_ONLINE, -1, 640, 480, 150, 0x00455Cu, 152, 616, 335, 638},
    {FLOW_SETTINGS_ONLINE, -1, 640, 480, 150, 0x60000021u, 130, 40, 510, 444},
    {FLOW_SETTINGS_ONLINE_PLAY, -1, 640, 480, 150, 0x00456Du, 152, 177, 289, 199},
    {FLOW_SETTINGS_ONLINE_PLAY, -1, 640, 480, 150, 0x60000021u, 130, 40, 510, 444},
    {FLOW_SETTINGS_UPDATES, -1, 640, 480, 150, 0x004522u, 152, 282, 296, 304},
    {FLOW_SETTINGS_UPDATES, -1, 640, 480, 150, 0x60000021u, 130, 91, 510, 393},
    {FLOW_SETTINGS_BUILD_CACHE, -1, 640, 480, 150, 0x00451Bu, 102, 167, 272, 189},
    {FLOW_SETTINGS_BUILD_CACHE, -1, 640, 480, 150, 0x60000021u, 80, 46, 560, 438},
    {FLOW_PAGE_CHEATS, -1, 640, 480, 150, 0x004461u, 154, 193, 238, 215},
    {FLOW_PAGE_CHEATS, -1, 640, 480, 150, 0x004470u, 427, 305, 479, 322},
    {FLOW_PAGE_CHEATS, -1, 640, 480, 150, 0x004471u, 432, 324, 479, 341},
    {FLOW_PAGE_CHEATS, -1, 640, 480, 150, 0x004472u, 432, 343, 479, 360},
    {FLOW_PAGE_CHEATS, -1, 640, 480, 150, 0x004473u, 427, 412, 479, 429},
    {FLOW_PAGE_CHEATS, -1, 640, 480, 150, 0x60000021u, 140, 40, 500, 444},
    {FLOW_DEVLOG, -1, 640, 480, 150, 0x004704u, 127, 413, 283, 435},
    {FLOW_SETTINGS_ACE, 0, 640, 480, 150, 0x004543u, 62, 234, 425, 259},
    {FLOW_SETTINGS_ACE, 0, 640, 480, 150, 0x004544u, 62, 489, 425, 514},
    {FLOW_SETTINGS_ACE, 0, 640, 480, 150, 0x004547u, 62, 259, 425, 284},
    {FLOW_SETTINGS_ACE, 0, 640, 480, 150, 0x00454Cu, 62, 285, 425, 310},
    {FLOW_SETTINGS_ACE, 0, 640, 480, 150, 0x00454Fu, 62, 336, 425, 361},
    {FLOW_SETTINGS_ACE, 0, 640, 480, 150, 0x004680u, 62, 361, 425, 386},
    {FLOW_SETTINGS_ACE, 0, 640, 480, 150, 0x004681u, 62, 387, 425, 412},
    {FLOW_SETTINGS_ACE, 0, 640, 480, 150, 0x004682u, 62, 310, 425, 335},
    {FLOW_SETTINGS_ACE, 0, 640, 480, 150, 0x004686u, 62, 412, 425, 437},
    {FLOW_SETTINGS_ACE, 0, 640, 480, 150, 0x004687u, 62, 438, 425, 463},
    {FLOW_SETTINGS_ACE, 0, 640, 480, 150, 0x004688u, 62, 463, 425, 488},
    {FLOW_SETTINGS_ACE, 0, 640, 480, 150, 0x60000021u, 40, 50, 600, 434},
    {FLOW_SETTINGS_ACE, 1, 640, 480, 150, 0x004548u, 62, 234, 425, 259},
    {FLOW_SETTINGS_ACE, 1, 640, 480, 150, 0x60000021u, 40, 50, 600, 434},
    {FLOW_SETTINGS_ACE, 2, 640, 480, 150, 0x004549u, 62, 234, 425, 259},
    {FLOW_SETTINGS_ACE, 2, 640, 480, 150, 0x004685u, 62, 259, 425, 284},
    {FLOW_SETTINGS_ACE, 2, 640, 480, 150, 0x60000021u, 40, 50, 600, 434},
    {FLOW_SETTINGS_ACE, 3, 640, 480, 150, 0x00454Du, 62, 234, 425, 259},
    {FLOW_SETTINGS_ACE, 3, 640, 480, 150, 0x60000021u, 40, 50, 600, 434},
    {FLOW_SETTINGS_ACE, 4, 640, 480, 150, 0x004545u, 62, 234, 425, 259},
    {FLOW_SETTINGS_ACE, 4, 640, 480, 150, 0x004546u, 62, 259, 425, 284},
    {FLOW_SETTINGS_ACE, 4, 640, 480, 150, 0x60000021u, 40, 50, 600, 434},
    {FLOW_SETTINGS_ACE, 5, 640, 480, 150, 0x00454Au, 62, 234, 425, 259},
    {FLOW_SETTINGS_ACE, 5, 640, 480, 150, 0x00454Bu, 62, 259, 425, 284},
    {FLOW_SETTINGS_ACE, 5, 640, 480, 150, 0x00454Eu, 62, 285, 425, 310},
    {FLOW_SETTINGS_ACE, 5, 640, 480, 150, 0x004683u, 62, 310, 425, 335},
    {FLOW_SETTINGS_ACE, 5, 640, 480, 150, 0x004684u, 62, 336, 425, 361},
    {FLOW_SETTINGS_ACE, 5, 640, 480, 150, 0x60000021u, 40, 50, 600, 434},
    {FLOW_PAGE_TITLE_ACE, -1, 1280, 720, 100, 0x00200Au, 604, 477, 758, 521},
    {FLOW_PAGE_TITLE_ACE, -1, 1280, 720, 100, 0x00200Bu, 770, 477, 941, 521},
    {FLOW_PAGE_TITLE_ACE, -1, 1280, 720, 100, 0x002009u, 953, 477, 1175, 521},
    {FLOW_PAGE_TITLE_ACE, -1, 1280, 720, 100, 0x20000060u, 584, 423, 1248, 701},
    {FLOW_PAGE_TITLE_ACE, -1, 960, 540, 100, 0x00200Au, 453, 358, 572, 391},
    {FLOW_PAGE_TITLE_ACE, -1, 960, 540, 100, 0x00200Bu, 581, 358, 713, 391},
    {FLOW_PAGE_TITLE_ACE, -1, 960, 540, 100, 0x002009u, 722, 358, 894, 391},
    {FLOW_PAGE_TITLE_ACE, -1, 960, 540, 100, 0x20000060u, 438, 317, 936, 526},
    {FLOW_PAGE_TITLE_ACE, -1, 960, 540, 150, 0x00200Au, 453, 404, 616, 437},
    {FLOW_PAGE_TITLE_ACE, -1, 960, 540, 150, 0x00200Bu, 625, 404, 806, 437},
    {FLOW_PAGE_TITLE_ACE, -1, 960, 540, 150, 0x002009u, 453, 446, 693, 479},
    {FLOW_PAGE_TITLE_ACE, -1, 960, 540, 150, 0x20000060u, 438, 359, 936, 735},
    {FLOW_PAGE_TITLE_ACE, -1, 640, 480, 150, 0x00200Au, 302, 269, 412, 291},
    {FLOW_PAGE_TITLE_ACE, -1, 640, 480, 150, 0x00200Bu, 418, 269, 541, 291},
    {FLOW_PAGE_TITLE_ACE, -1, 640, 480, 150, 0x002009u, 302, 297, 465, 319},
    {FLOW_PAGE_TITLE_ACE, -1, 640, 480, 150, 0x20000060u, 292, 239, 624, 490},
/* SWITCH_PAGE_PLACES_END */
};

static void test_switch_pages_keep_main_rows(void) {
    const size_t count = sizeof(k_switch_page_places) / sizeof(k_switch_page_places[0]);
    NkUi *ui = NULL;
    const SwitchPagePlace *laid = NULL;
    float density = 1.0f;
    const int saved_pct = g_flow_text_size_pct;
    const int saved_tab = g_enhanced_tab;
    CHECK(count > 40u, "origin/main's places for the switch pages are recorded");
    for (size_t i = 0; i < count; ++i) {
        const SwitchPagePlace *want = &k_switch_page_places[i];
        if (!laid || laid->which != want->which || laid->tab != want->tab || laid->w != want->w ||
            laid->h != want->h || laid->pct != want->pct) {
            if (ui) nk_ui_destroy(ui);
            ui = NULL;
            g_flow_text_size_pct = want->pct;
            if (want->tab >= 0) g_enhanced_tab = want->tab;
            NkUiViewport vp = launcher_viewport(want->w, want->h, 1.0f);
            vp.text_size_pct = want->pct;
            density = nk_ui_scale_for_viewport(&vp).density;
            (void)flow_case_layout(want->which, want->w, want->h, &ui);
            g_enhanced_tab = saved_tab;
            laid = want;
        }
        NkUiRect rect = {0};
        int y0 = -1, y1 = -1;
        if (ui && nk_ui_element_rect(ui, want->id, &rect)) {
            NkUiPixelRect p = nk_ui_round_rect(rect, density);
            y0 = p.y0;
            y1 = p.y1;
        }
        if (y0 != want->y0 || y1 != want->y1) {
            fprintf(stderr, "FAIL: flow case %d tab %d at %dx%d %d%%: 0x%06X spans %d-%d (height %d), "
                    "main %d-%d (height %d)\n", (int)want->which, want->tab, want->w, want->h, want->pct,
                    (unsigned)want->id, y0, y1, y1 - y0, want->y0, want->y1, want->y1 - want->y0);
            ++failures;
        }
    }
    if (ui) nk_ui_destroy(ui);
    g_flow_text_size_pct = saved_pct;
    g_enhanced_tab = saved_tab;
}

/* The focus after one move from `from` on the game page's fullest ENHANCEMENTS card
   (FLOW_PAGE_TITLE_ACE) in a w x h launcher at pct % text. */
static NkUiId title_ace_move(int w, int h, int pct, NkUiId from, NkUiNavDir dir) {
    NkUi *ui = NULL;
    NkUiId to = 0u;
    const int saved_pct = g_flow_text_size_pct;
    g_flow_text_size_pct = pct;
    (void)flow_case_layout(FLOW_PAGE_TITLE_ACE, w, h, &ui);
    if (ui) {
        NkUiViewport viewport = launcher_viewport(w, h, 1.0f);
        viewport.text_size_pct = pct;
        NkUiScale scale = nk_ui_scale_for_viewport(&viewport);
        g_flow_width = scale.logical_w;
        g_flow_height = scale.logical_h;
        nk_ui_focus(ui, from);
        for (int frame = 0; frame < 2; ++frame) {
            nk_ui_begin(ui, 0.0);
            (void)draw_flow_case(ui, FLOW_PAGE_TITLE_ACE);
            (void)end_frame(ui);
        }
        push_nav(ui, dir);
        nk_ui_begin(ui, 0.0);
        (void)draw_flow_case(ui, FLOW_PAGE_TITLE_ACE);
        (void)end_frame(ui);
        to = nk_ui_focused(ui);
        nk_ui_destroy(ui);
        g_flow_width = 1280.0f;
        g_flow_height = 800.0f;
    }
    g_flow_text_size_pct = saved_pct;
    return to;
}

static bool rect_holds(NkUiRect outer, NkUiRect inner) {
    const float slack = 0.01f;
    return inner.x >= outer.x - slack && inner.y >= outer.y - slack &&
           inner.x + inner.w <= outer.x + outer.w + slack &&
           inner.y + inner.h <= outer.y + outer.h + slack;
}

/* #4530 round 7: the game page's ENHANCEMENTS row. The 60 FPS switch is not as wide as the
   button it replaced (wider at 100 % and 125 % text, narrower at 150 %), so where the row wraps
   it takes the card's next line at a window a few pixels from where the button did (on
   origin/main, Right from Enhanced options found nothing once it had wrapped). At every window
   width from 960 to 1920 px at three text sizes: Right from Enhanced options reaches the
   switch and Left comes back, on one line or wrapped; the switch's track lies inside the
   switch, and the switch inside the card. */
static void test_title_ace_row_keeps_its_order(void) {
    static const int text_sizes[] = {100, 125, 150};
    /* scr_title.c's TITLE_ID_ENH_CARD */
    const NkUiId card_id = NK_UI_ID(NK_UI_ID_SCREEN_TITLE, 0x000060u);
    const int saved_pct = g_flow_text_size_pct;
    int wrapped = 0, level = 0, reported = 0;
    for (size_t k = 0; k < sizeof(text_sizes) / sizeof(text_sizes[0]); ++k) {
        const int pct = text_sizes[k];
        for (int w = 960; w <= 1920; w += 8) {
            NkUi *ui = NULL;
            NkUiRect options = {0}, toggle = {0}, track = {0}, card = {0};
            g_flow_text_size_pct = pct;
            (void)flow_case_layout(FLOW_PAGE_TITLE_ACE, w, 800, &ui);
            const bool found =
                ui && nk_ui_element_rect(ui, PLAYER_UI_ID_TITLE_PLAY_OPTIONS, &options) &&
                nk_ui_element_rect(ui, PLAYER_UI_ID_TITLE_60FPS, &toggle) &&
                nk_ui_element_rect(ui, nk_ui_child_id(PLAYER_UI_ID_TITLE_60FPS, 4u), &track) &&
                nk_ui_element_rect(ui, card_id, &card);
            if (ui) nk_ui_destroy(ui);
            g_flow_text_size_pct = saved_pct;
            const bool below = found && toggle.y >= options.y + options.h;
            const NkUiId right = title_ace_move(w, 800, pct, PLAYER_UI_ID_TITLE_PLAY_OPTIONS,
                                                NK_UI_DIR_RIGHT);
            const NkUiId left = title_ace_move(w, 800, pct, PLAYER_UI_ID_TITLE_60FPS,
                                               NK_UI_DIR_LEFT);
            if (found) {
                if (below) ++wrapped; else ++level;
            }
            if (!found || right != PLAYER_UI_ID_TITLE_60FPS ||
                left != PLAYER_UI_ID_TITLE_PLAY_OPTIONS || !rect_holds(toggle, track) ||
                !rect_holds(card, toggle)) {
                if (reported++ < 8) {
                    fprintf(stderr, "FAIL: game page %dx800 at %d%% (%s): Right from Enhanced options "
                            "gave 0x%X, Left from 60 FPS gave 0x%X; switch %.1f,%.1f %.1fx%.1f, track "
                            "%.1f,%.1f %.1fx%.1f, card %.1f,%.1f %.1fx%.1f\n", w, pct,
                            !found ? "missing" : below ? "wrapped" : "one line", (unsigned)right,
                            (unsigned)left, toggle.x, toggle.y, toggle.w, toggle.h, track.x, track.y,
                            track.w, track.h, card.x, card.y, card.w, card.h);
                }
                ++failures;
            }
        }
    }
    CHECK(wrapped > 0 && level > 0,
          "the game page's widths cover the 60 FPS switch on Enhanced options' line and wrapped");
}

/* At 150% the old button wrapped just before the narrower switch would. */
static void test_title_ace_vertical_wrap(void) {
    for (int width = 1444; width <= 1448; ++width) {
        NkUiId down = title_ace_move(width, 800, 150, PLAYER_UI_ID_TITLE_PLAY_OPTIONS,
                                     NK_UI_DIR_DOWN);
        NkUiId up = title_ace_move(width, 800, 150, PLAYER_UI_ID_TITLE_60FPS, NK_UI_DIR_UP);
        if (down != PLAYER_UI_ID_TITLE_60FPS || up != PLAYER_UI_ID_TITLE_PLAY_OPTIONS) {
            fprintf(stderr, "FAIL: %dx800 at 150%%: Enhanced options Down gave 0x%X, "
                    "60 FPS Up gave 0x%X\n", width, (unsigned)down, (unsigned)up);
            ++failures;
        }
    }
}

static void test_settings_main_page_keeps_its_shape(void) {
    static const struct { int w, h, pct; } sizes[] = {
        {1280, 720, 100}, {1280, 720, 150}, {960, 540, 150}, {640, 480, 150}, {1920, 1080, 100}};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        test_settings_main_opens_at_top(sizes[i].w, sizes[i].h, sizes[i].pct);
        test_settings_main_rows_stay_level(sizes[i].w, sizes[i].h, sizes[i].pct);
        test_settings_switch_held_press(sizes[i].w, sizes[i].h, sizes[i].pct, false);
        test_settings_switch_held_press(sizes[i].w, sizes[i].h, sizes[i].pct, true);
    }
    /* The smallest window at the design text size: its cards open whole and the page buttons
       scroll into view, as on main; Left and Right keep to the row beside all the same. */
    test_settings_main_rows_stay_level(960, 540, 100);
    test_settings_switch_held_press(960, 540, 100, false);
    test_settings_main_keeps_main_layout();
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        test_settings_main_walk_back_keeps_the_row(sizes[i].w, sizes[i].h, sizes[i].pct);
        test_settings_switch_held_cue(sizes[i].w, sizes[i].h, sizes[i].pct);
    }
    test_settings_main_walk_back_keeps_the_row(960, 540, 100);
    test_settings_switch_held_cue(960, 540, 100);
    test_switch_pages_keep_main_rows();
    test_title_ace_row_keeps_its_order();
    test_title_ace_vertical_wrap();
}

/* The build card borrows its four lines from the session's output ring, each with the mark
   the builder gave it (package_builder_get_output_mark; tests/native/test_package_builder.c
   checks which events get which). A marked line shows its sentence after its mark; any other
   line shows as it is, however much it reads like a step: the screen never takes a mark from
   a line's text (review of b79264d49: "[compile] PASS: Ready] FAIL: ..." came from an event
   of no known stage, and the player's own start line kept its wrapper). */
static void test_build_output_lines(void) {
    static const struct { int w, h, pct; } sizes[] = {{1280, 720, 100}, {960, 540, 150}, {640, 480, 150}};
    static const struct { const char *raw, *shown; PlayerUiBuildLineMark mark; } cases[] = {
        {"[preflight] PASS: Files ready", "✓ Files ready", PLAYER_UI_BUILD_LINE_PASSED},
        {"[compile] START: Building café", "◆ Building café", PLAYER_UI_BUILD_LINE_STARTED},
        {"[compile] FAIL: Missing part: end", "× Missing part: end", PLAYER_UI_BUILD_LINE_FAILED},
        {"[build] CANCEL: Still raw", NULL, PLAYER_UI_BUILD_LINE_RAW},
        {"[", NULL, PLAYER_UI_BUILD_LINE_RAW}, {"[compile", NULL, PLAYER_UI_BUILD_LINE_RAW},
        {"[] PASS: Missing stage", NULL, PLAYER_UI_BUILD_LINE_RAW},
        {"[compile] START: ", NULL, PLAYER_UI_BUILD_LINE_RAW},
        {"[compile] FAIL:", NULL, PLAYER_UI_BUILD_LINE_RAW},
        {"[unreasonably_long_stage_name_over_31] PASS: Keep", NULL, PLAYER_UI_BUILD_LINE_RAW},
        {"[compile] PASS:  ", NULL, PLAYER_UI_BUILD_LINE_RAW},
        {"[café] PASS: Raw", NULL, PLAYER_UI_BUILD_LINE_RAW},
        {"[compile] PASS:No space", NULL, PLAYER_UI_BUILD_LINE_RAW},
        /* Only a stage the builder knows gets a mark: the parser counts no other as a
           stage, so an unknown one passing is no step done (review of 938f7794b). */
        {"[future] PASS: Needs attention", NULL, PLAYER_UI_BUILD_LINE_RAW},
        {"[future] FAIL: Unknown stage", NULL, PLAYER_UI_BUILD_LINE_RAW},
        /* An event whose stage is "compile] PASS: Ready": no stage the parser knows. */
        {"[compile] PASS: Ready] FAIL: Needs attention", NULL, PLAYER_UI_BUILD_LINE_RAW},
        /* Read as a step only from its text, never: the builder did not mark it. */
        {"[compile] PASS: Unmarked by the builder", NULL, PLAYER_UI_BUILD_LINE_RAW},
        /* The player's own start of a build, which the builder marks. */
        {"[build] START: Building package for TEST00007", "◆ Building package for TEST00007",
         PLAYER_UI_BUILD_LINE_STARTED},
        {"[codegen] PASS: Code translated", "✓ Code translated", PLAYER_UI_BUILD_LINE_PASSED},
        {"[build_package] START: Packing the game", "◆ Packing the game",
         PLAYER_UI_BUILD_LINE_STARTED},
        {"[Compile] PASS: Case counts", NULL, PLAYER_UI_BUILD_LINE_RAW},
        {"[compile] FAIL: A very long reason must wrap and still show its final words "
         "including the file name that tells the player exactly what went wrong. LAST_FILE",
         "× A very long reason must wrap and still show its final words "
         "including the file name that tells the player exactly what went wrong. LAST_FILE",
         PLAYER_UI_BUILD_LINE_FAILED},
        {"unrecognised_0123456789012345678901234567890123456789012345678901234567890123456789"
         "0123456789012345678901234567890123456789012345678901234567890123456789_END", NULL,
         PLAYER_UI_BUILD_LINE_RAW},
    };
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        NkUiViewport vp = launcher_viewport(sizes[i].w, sizes[i].h, 1.0f);
        NkUiScale scale = nk_ui_scale_for_viewport(&vp);
        NkUiTextBackend text = screen_test_text_backend();
        NkUiConfig config = {0};
        PlayerUiBuildModel model = {0};
        config.host = NK_UI_HOST_LAUNCHER;
        config.text = &text;
        NkUi *ui = screen_ui_create(&config);
        CHECK(ui != NULL, "create build output UI");
        if (!ui) continue;
        vp.text_size_pct = sizes[i].pct;
        nk_ui_set_viewport(ui, &vp);
        model.logical_width = scale.logical_w;
        model.logical_height = scale.logical_h;
        model.title_line = "Synthetic build";
        model.stage = 2;
        for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); ++k) {
            char raw[PACKAGE_BUILD_LINE_LEN], shown[PACKAGE_BUILD_LINE_LEN + 1];
            const char *want = cases[k].shown ? cases[k].shown : cases[k].raw;
            snprintf(raw, sizeof(raw), "%s", cases[k].raw);
            model.lines[0] = raw;
            /* As the builder gives it: a marked line's sentence follows "[stage] STATUS: ". */
            model.marks[0] = cases[k].mark;
            model.sentences[0] = cases[k].mark != PLAYER_UI_BUILD_LINE_RAW
                ? strstr(raw, ": ") + 2 : NULL;
            model.line_count = 1;
            nk_ui_begin(ui, 0.0);
            (void)player_ui_screen_build(ui, &model);
            const NkUiDrawList *draw = end_frame(ui);
            /* Clay consumes the separating space at a word wrap. A long
               unbroken token, by contrast, must rejoin without spaces. */
            static char dump[CASE_DUMP_CAP];
            char quoted[PACKAGE_BUILD_LINE_LEN + 2];
            snprintf(quoted, sizeof(quoted), "\"%s\"", want);
            CHECK(draw_text_of(draw, FLOW_ID_LOG + 1u, shown, sizeof(shown)) &&
                      (strcmp(shown, want) == 0 ||
                       (dump_frame(ui, dump, sizeof(dump)) < sizeof(dump) &&
                        dump_says(dump, quoted))), want);
            CHECK(strcmp(raw, cases[k].raw) == 0, "drawing leaves the borrowed build line byte-identical");
            if (cases[k].shown && strstr(raw, "] FAIL: ")) {
                CHECK(find_command(draw, FLOW_ID_LOG + 1u, NK_UI_DRAW_TEXT, nk_ui_theme(ui)->error),
                      "the marked failure reason uses danger text");
            } else {
                CHECK(find_command(draw, FLOW_ID_LOG + 1u, NK_UI_DRAW_TEXT, nk_ui_theme(ui)->muted),
                      "ordinary progress and unknown lines keep the normal log colour");
            }
        }
        {
            /* The longest line the ring holds: a failure whose reason is the 511 bytes an event
               carries (package_builder_apply_event). It shows whole, to its last word. */
            static char dump[CASE_DUMP_CAP];
            char raw[16u + 512u], want[16u + 512u + 4u];
            char shown[sizeof(want)];
            size_t used = (size_t)snprintf(raw, sizeof(raw), "[compile] FAIL: ");
            const size_t head = used;
            while (used - head + 7u <= 507u) {
                memcpy(raw + used, "detail ", 7u);
                used += 7u;
            }
            while (used - head < 507u) raw[used++] = 'x';
            memcpy(raw + used, "TAIL", 5u);
            CHECK(strlen(raw) == 16u + 511u, "the longest event line is built");
            snprintf(want, sizeof(want), "\"" FLOW_MARK_CROSS " %s\"", raw + head);
            model.lines[0] = raw;
            model.marks[0] = PLAYER_UI_BUILD_LINE_FAILED;
            model.sentences[0] = raw + head;
            model.line_count = 1;
            nk_ui_begin(ui, 0.0);
            (void)player_ui_screen_build(ui, &model);
            const NkUiDrawList *draw = end_frame(ui);
            CHECK(draw_text_of(draw, FLOW_ID_LOG + 1u, shown, sizeof(shown)) &&
                      strstr(shown, "TAIL") != NULL &&
                      dump_frame(ui, dump, sizeof(dump)) < sizeof(dump) && dump_says(dump, want),
                  "a 511-byte failure reason shows whole on the build card");
        }
        nk_ui_destroy(ui);
    }
}

/* Whether every run the text `id` draws is drawn whole: some of it is drawn, and nothing of
   it is cut by the card's scroll clip or lies outside it. */
static bool build_text_whole(const NkUiDrawList *draw, NkUiId id) {
    bool any = false;
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &draw->cmd[i];
        if (cmd->kind != NK_UI_DRAW_TEXT || cmd->element_id != id) continue;
        if (!command_shows(cmd) || cmd->clip[0] != cmd->bounds[0] ||
            cmd->clip[1] != cmd->bounds[1] || cmd->clip[2] != cmd->bounds[2] ||
            cmd->clip[3] != cmd->bounds[3]) {
            return false;
        }
        any = true;
    }
    return any;
}

/* Lays the build card out over a few frames (a new line's room is laid out a frame before the
   card can follow it) and returns the last frame. */
static const NkUiDrawList *build_frames(NkUi *ui, const PlayerUiBuildModel *model,
                                        double *clock_s) {
    const NkUiDrawList *draw = NULL;
    for (int frame = 0; frame < 3; ++frame) {
        *clock_s += 1.0 / 60.0;
        nk_ui_begin(ui, *clock_s);
        (void)player_ui_screen_build(ui, model);
        draw = end_frame(ui);
    }
    return draw;
}

/* The review of #4530's build lines: at 960x540 and 640x480 with 150 % text the card scrolls,
   and the newest line, a failure among them, fell below it as the log grew. The newest line
   stays whole in view as each of four long lines arrives; Page Up and Page Down (the pad's
   triggers) scroll the card both ways with nothing focused; paged away from the newest line,
   the card stays where it was put while a line comes in, and paged back it follows again. */
static void test_build_log_follows_newest_line(void) {
    static const struct { int w, h, pct; } sizes[] = {{1280, 720, 100}, {960, 540, 150}, {640, 480, 150}};
    static const char *const output[] = {
        "[preflight] PASS: The game and its title file are in order, the build tools on this PC "
        "are ready to use, and there is room on the drive for the package and its build files.",
        "[extract] PASS: The game's program files are ready, every module the title manifest "
        "names was found on the disc, and each one matched the size and checksum it lists.",
        "[compile] START: Compiling the translated code for this PC, which takes a few minutes "
        "the first time a game is built and much less when only a few parts have changed.",
        "[compile] FAIL: The compiler stopped on a part of the translated code, so the package "
        "was not written; Copy details has the whole report to send with an issue. FIRST_FAILURE",
        "[package] FAIL: A line that comes in while the card is scrolled away from the newest "
        "line keeps it where the player put it. HELD_LINE",
        "[package] FAIL: Paged back to the newest line, the card follows each new line again "
        "as it comes in. FOLLOWED_LINE",
    };
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        NkUiViewport vp = launcher_viewport(sizes[i].w, sizes[i].h, 1.0f);
        NkUiScale scale = nk_ui_scale_for_viewport(&vp);
        NkUiTextBackend text = screen_test_text_backend();
        NkUiConfig config = {0};
        PlayerUiBuildModel model = {0};
        PlayerUiBuildScroll keep = {0.0f, false, false};
        NkUiScrollState state;
        const NkUiDrawList *draw = NULL;
        const bool scrolls = sizes[i].pct > 100;
        double clock_s = 0.0;
        char what[160];
        text.measure = screen_test_wide_measure;
        config.host = NK_UI_HOST_LAUNCHER;
        config.text = &text;
        NkUi *ui = screen_ui_create(&config);
        CHECK(ui != NULL, "create the growing build log UI");
        if (!ui) continue;
        vp.text_size_pct = sizes[i].pct;
        nk_ui_set_viewport(ui, &vp);
        model.logical_width = scale.logical_w;
        model.logical_height = scale.logical_h;
        model.title_line = "Synthetic Showcase Scene (TEST00007)";
        model.stage = 2;
        model.fraction = -1.0f;
        model.message = "Compiling the translated game for this PC.";
        model.speed_line = "Build speed: Balanced. 6 parts at a time, as many as the free "
                           "memory allows (14.2 GB free).";
        model.queue_line = "Then 2 more games from the build queue.";
        model.notice = "Building uses most of your PC's power for a few minutes, so other apps "
                       "may feel slower until it finishes.";
        model.scroll = &keep;
        for (size_t n = 1u; n <= 4u; ++n) {
            model.lines[n - 1u] = output[n - 1u];
            model.line_count = n;
            draw = build_frames(ui, &model, &clock_s);
            snprintf(what, sizeof(what), "%dx%d at %d %%: line %zu of a growing log is whole "
                     "in view", sizes[i].w, sizes[i].h, sizes[i].pct, n);
            CHECK(build_text_whole(draw, (NkUiId)(FLOW_ID_LOG + n)), what);
        }
        CHECK(nk_ui_scroll_state(ui, FLOW_ID_BUILD_CONTENT, &state), "the build card is laid out");
        snprintf(what, sizeof(what), "%dx%d at %d %%: the card scrolls, so following the newest "
                 "line is tested", sizes[i].w, sizes[i].h, sizes[i].pct);
        CHECK(!scrolls || state.max_offset > 0.5f, what);
        snprintf(what, sizeof(what), "%dx%d at %d %%: the card scrolled to follow the newest "
                 "line (offset %.1f of %.1f)", sizes[i].w, sizes[i].h, sizes[i].pct,
                 (double)state.offset, (double)state.max_offset);
        CHECK(!scrolls || state.offset > 0.5f, what);
        if (scrolls && state.offset > 0.5f) {
            const NkUiId focus = nk_ui_focused(ui);
            const float followed = state.offset;
            NkUiEvent page;
            CHECK(focus != PLAYER_UI_ID_BUILD_ACTION, "nothing has Cancel Build focused yet");
            memset(&page, 0, sizeof(page));
            page.type = NK_UI_EV_PAGE;
            page.down = true;
            page.dir = NK_UI_DIR_LEFT;
            nk_ui_push_event(ui, &page);
            draw = build_frames(ui, &model, &clock_s);
            CHECK(nk_ui_scroll_state(ui, FLOW_ID_BUILD_CONTENT, &state) && state.offset < followed - 0.5f,
                  "Page Up (the left trigger) scrolls the build card up");
            CHECK(!build_text_whole(draw, (NkUiId)(FLOW_ID_LOG + 4u)),
                  "a page up takes the newest line out of view");
            CHECK(nk_ui_focused(ui) == focus, "paging the build card moves no focus");
            {
                const float paged = state.offset;
                model.lines[0] = output[1];
                model.lines[1] = output[2];
                model.lines[2] = output[3];
                model.lines[3] = output[4];
                draw = build_frames(ui, &model, &clock_s);
                CHECK(nk_ui_scroll_state(ui, FLOW_ID_BUILD_CONTENT, &state) &&
                          fabsf(state.offset - paged) < 0.5f,
                      "a new line leaves the card where the player paged it");
                page.dir = NK_UI_DIR_RIGHT;
                for (int press = 0; press < 8 && !build_text_whole(draw, (NkUiId)(FLOW_ID_LOG + 4u));
                     ++press) {
                    nk_ui_push_event(ui, &page);
                    draw = build_frames(ui, &model, &clock_s);
                }
                CHECK(nk_ui_scroll_state(ui, FLOW_ID_BUILD_CONTENT, &state) && state.offset > paged + 0.5f,
                      "Page Down (the right trigger) scrolls the build card down");
                CHECK(build_text_whole(draw, (NkUiId)(FLOW_ID_LOG + 4u)),
                      "Page Down brings the newest line back into view");
                CHECK(nk_ui_focused(ui) == focus, "paging the build card moves no focus");
            }
            model.lines[0] = output[2];
            model.lines[1] = output[3];
            model.lines[2] = output[4];
            model.lines[3] = output[5];
            draw = build_frames(ui, &model, &clock_s);
            CHECK(build_text_whole(draw, (NkUiId)(FLOW_ID_LOG + 4u)),
                  "paged back to the newest line, the card follows a new line again");
        }
        nk_ui_destroy(ui);
    }
}

/* The card's offset now, or -1 before it is laid out. */
static float build_card_offset(NkUi *ui) {
    NkUiScrollState state;
    return nk_ui_scroll_state(ui, FLOW_ID_BUILD_CONTENT, &state) ? state.offset : -1.0f;
}

/* Exercise both input devices through the same input model as the launcher. */
static void build_press(NkUi *ui, NkUiInput *input, NkUiInputButton button, bool pad, double now) {
    NkUiEvent events[NK_UI_INPUT_MAX_EVENTS];
    size_t count = nk_ui_input_button(input, button, true, pad ? 1 : NK_UI_DEVICE_KEYBOARD_MOUSE,
                                     pad ? NK_UI_PAD_LETTERS_A_SOUTH : NK_UI_PAD_KEYBOARD,
                                     now, events, NK_UI_INPUT_MAX_EVENTS);
    for (size_t i = 0; i < count; ++i) nk_ui_push_event(ui, &events[i]);
}

static void test_build_cancel_visible(bool pad, bool page) {
    NkUiViewport vp = launcher_viewport(960, 540, 1.0f);
    NkUiScale scale = nk_ui_scale_for_viewport(&vp);
    NkUiTextBackend text = screen_test_text_backend();
    NkUiConfig config = {.host = NK_UI_HOST_LAUNCHER, .text = &text};
    PlayerUiBuildScroll keep = {0};
    PlayerUiBuildModel model = {0};
    NkUiInput input;
    double clock_s = 0.0;
    char warning[1200];
    memset(warning, 'x', sizeof(warning) - 1u);
    warning[sizeof(warning) - 1u] = '\0';
    text.measure = screen_test_wide_measure;
    NkUi *ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create the focused Build screen");
    if (!ui) return;
    nk_ui_input_init(&input);
    vp.text_size_pct = 150;
    nk_ui_set_viewport(ui, &vp);
    model.logical_width = scale.logical_w;
    model.logical_height = scale.logical_h;
    model.title_line = "Synthetic build";
    model.stage = 2;
    model.scroll = &keep;
    model.lines[0] = page ? warning : "Compiling";
    model.line_count = 1u;
    (void)build_frames(ui, &model, &clock_s);
    build_press(ui, &input, NK_UI_BTN_DOWN, pad, clock_s);
    (void)build_frames(ui, &model, &clock_s);
    CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_BUILD_ACTION, "Down focuses Cancel Build");
    float before = build_card_offset(ui);
    if (page) {
        build_press(ui, &input, NK_UI_BTN_PAGE_PREV, pad, clock_s);
    } else {
        model.lines[1] = warning;
        model.line_count = 2u;
    }
    for (int frame = 0; frame < 4; ++frame) {
        NkUiRect card, button;
        if (frame == 3) build_press(ui, &input, NK_UI_BTN_CONFIRM, pad, clock_s);
        clock_s += 1.0 / 60.0;
        nk_ui_begin(ui, clock_s);
        PlayerUiAction result = player_ui_screen_build(ui, &model);
        const NkUiDrawList *draw = end_frame(ui);
        bool visible = nk_ui_focused(ui) == PLAYER_UI_ID_BUILD_ACTION &&
                       nk_ui_element_rect(ui, FLOW_ID_CARD, &card) &&
                       nk_ui_element_rect(ui, PLAYER_UI_ID_BUILD_ACTION, &button) &&
                       rect_holds(card, button) && build_text_whole(draw, PLAYER_UI_ID_BUILD_ACTION);
        if (!visible) {
            fprintf(stderr, "FAIL: Cancel Build hidden after %s, %s frame %d, cancelled=%d\n",
                    page ? "paging" : "incoming output", pad ? "pad" : "keyboard", frame,
                    result.kind == PLAYER_UI_ACTION_CANCEL_BUILD);
            ++failures;
        }
        CHECK(result.kind == (frame == 3 ? PLAYER_UI_ACTION_CANCEL_BUILD : PLAYER_UI_ACTION_NONE),
              "only Enter or South activates the visible Cancel Build button");
    }
    if (page) CHECK(build_card_offset(ui) < before, "Page Up or left trigger moves the output");
    nk_ui_destroy(ui);
}

/* One frame of the build screen. */
static const NkUiDrawList *build_frame(NkUi *ui, const PlayerUiBuildModel *model, double *clock_s) {
    *clock_s += 1.0 / 60.0;
    nk_ui_begin(ui, *clock_s);
    (void)player_ui_screen_build(ui, model);
    return end_frame(ui);
}

/* One wheel notch with the pointer over the middle of the build card. */
static void build_card_wheel(NkUi *ui, NkUiNavDir dir) {
    NkUiRect card;
    NkUiEvent wheel;
    CHECK(nk_ui_element_rect(ui, FLOW_ID_CARD, &card), "the build card has a place for the wheel");
    memset(&wheel, 0, sizeof(wheel));
    wheel.type = NK_UI_EV_WHEEL;
    wheel.x = card.x + card.w * 0.5f;
    wheel.y = card.y + card.h * 0.5f;
    wheel.dir = dir;
    wheel.down = true;
    nk_ui_push_event(ui, &wheel);
}

/* The review of b79264d49 (#4530 round 3): following the newest line was derived from where
   the card had moved, so a move that was not the player's turned it off, and a wheel notch
   was judged against rows laid out before the wheel moved them. Following is now a state only
   the player's input changes:
   - a burst of short lines in one frame pulls the card back inside its shorter content, a text
     size change and back moves it again, and long lines then come back, all with no input:
     the newest line is whole in view at the end;
   - one wheel notch up stays exactly where it put the card, frame after frame and while a new
     line comes in; wheeled back down to the newest line, the card follows new lines again. */
static void test_build_log_following_is_the_players(void) {
    static const struct { int w, h, pct; } sizes[] = {{960, 540, 150}, {640, 480, 150}};
    static const char *const long_lines[] = {
        "[preflight] PASS: The game and its title file are in order, the build tools on this PC "
        "are ready to use, and there is room on the drive for the package and its build files.",
        "[extract] PASS: The game's program files are ready, every module the title manifest "
        "names was found on the disc, and each one matched the size and checksum it lists.",
        "[compile] START: Compiling the translated code for this PC, which takes a few minutes "
        "the first time a game is built and much less when only a few parts have changed.",
        "[compile] FAIL: The compiler stopped on a part of the translated code, so the package "
        "was not written; Copy details has the whole report to send with an issue. FIRST_FAILURE",
        "[package] FAIL: A line that comes in while the wheel has the card away from the newest "
        "line keeps the card exactly where the wheel left it. HELD_LINE",
        "[package] FAIL: Wheeled back down to the newest line, the card follows each new line "
        "again as it comes in. FOLLOWED_LINE",
    };
    static const char *const short_lines[] = {"[compile] RUNNING: a", "[compile] RUNNING: b",
                                              "[compile] RUNNING: c", "[compile] RUNNING: d"};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        NkUiViewport vp = launcher_viewport(sizes[i].w, sizes[i].h, 1.0f);
        NkUiScale scale = nk_ui_scale_for_viewport(&vp);
        NkUiTextBackend text = screen_test_text_backend();
        NkUiConfig config = {0};
        PlayerUiBuildModel model = {0};
        PlayerUiBuildScroll keep = {0.0f, false, false};
        NkUiScrollState state;
        const NkUiDrawList *draw = NULL;
        double clock_s = 0.0;
        char what[200];
        text.measure = screen_test_wide_measure;
        config.host = NK_UI_HOST_LAUNCHER;
        config.text = &text;
        NkUi *ui = screen_ui_create(&config);
        CHECK(ui != NULL, "create the build log following UI");
        if (!ui) continue;
        vp.text_size_pct = sizes[i].pct;
        nk_ui_set_viewport(ui, &vp);
        model.logical_width = scale.logical_w;
        model.logical_height = scale.logical_h;
        model.title_line = "Synthetic Showcase Scene (TEST00007)";
        model.stage = 2;
        model.fraction = -1.0f;
        model.message = "Compiling the translated game for this PC.";
        model.speed_line = "Build speed: Balanced. 6 parts at a time, as many as the free "
                           "memory allows (14.2 GB free).";
        model.queue_line = "Then 2 more games from the build queue.";
        model.notice = "Building uses most of your PC's power for a few minutes, so other apps "
                       "may feel slower until it finishes.";
        model.scroll = &keep;
        /* Four long lines in one frame, then four short ones in one frame (the card pulled
           back inside shorter content), a text size change and back, then long lines again:
           nothing the player did, so the card still follows. */
        for (size_t k = 0; k < 4u; ++k) model.lines[k] = long_lines[k];
        model.line_count = 4u;
        draw = build_frames(ui, &model, &clock_s);
        snprintf(what, sizeof(what), "%dx%d at %d %%: four long lines make the card scroll to "
                 "follow the newest one", sizes[i].w, sizes[i].h, sizes[i].pct);
        CHECK(nk_ui_scroll_state(ui, FLOW_ID_BUILD_CONTENT, &state) && state.max_offset > 0.5f &&
                  state.offset > 0.5f, what);
        CHECK(build_text_whole(draw, (NkUiId)(FLOW_ID_LOG + 4u)),
              "a burst of four long lines: the newest is whole in view");
        for (size_t k = 0; k < 4u; ++k) model.lines[k] = short_lines[k];
        draw = build_frames(ui, &model, &clock_s);
        snprintf(what, sizeof(what), "%dx%d at %d %%: four short lines in one frame: the newest "
                 "is whole in view", sizes[i].w, sizes[i].h, sizes[i].pct);
        CHECK(build_text_whole(draw, (NkUiId)(FLOW_ID_LOG + 4u)), what);
        vp.text_size_pct = 100;
        nk_ui_set_viewport(ui, &vp);
        (void)build_frames(ui, &model, &clock_s);
        vp.text_size_pct = sizes[i].pct;
        nk_ui_set_viewport(ui, &vp);
        (void)build_frames(ui, &model, &clock_s);
        for (size_t k = 0; k < 4u; ++k) model.lines[k] = long_lines[k];
        draw = build_frames(ui, &model, &clock_s);
        snprintf(what, sizeof(what), "%dx%d at %d %%: long lines again after the card was pulled "
                 "back and the text size changed, with no input: the newest is whole in view "
                 "(offset %.1f)", sizes[i].w, sizes[i].h, sizes[i].pct,
                 (double)build_card_offset(ui));
        CHECK(build_text_whole(draw, (NkUiId)(FLOW_ID_LOG + 4u)), what);

        /* One wheel notch up over the card: it stays exactly there. */
        {
            const float followed = build_card_offset(ui);
            float wheeled;
            build_card_wheel(ui, NK_UI_DIR_UP);
            draw = build_frame(ui, &model, &clock_s);
            wheeled = build_card_offset(ui);
            snprintf(what, sizeof(what), "%dx%d at %d %%: a wheel notch up scrolls the card "
                     "(%.1f to %.1f)", sizes[i].w, sizes[i].h, sizes[i].pct, (double)followed,
                     (double)wheeled);
            CHECK(wheeled < followed - 0.5f, what);
            for (int frame = 0; frame < 4; ++frame) {
                draw = build_frame(ui, &model, &clock_s);
                snprintf(what, sizeof(what), "%dx%d at %d %%: frame %d after the wheel, the card "
                         "stays where the wheel put it (%.1f, now %.1f)", sizes[i].w, sizes[i].h,
                         sizes[i].pct, frame + 1, (double)wheeled, (double)build_card_offset(ui));
                CHECK(fabsf(build_card_offset(ui) - wheeled) < 0.5f, what);
            }
            CHECK(!build_text_whole(draw, (NkUiId)(FLOW_ID_LOG + 4u)),
                  "the wheel notch took the newest line out of view");
            model.lines[0] = long_lines[1];
            model.lines[1] = long_lines[2];
            model.lines[2] = long_lines[3];
            model.lines[3] = long_lines[4];
            draw = build_frames(ui, &model, &clock_s);
            snprintf(what, sizeof(what), "%dx%d at %d %%: a new line leaves the card where the "
                     "wheel put it (%.1f, now %.1f)", sizes[i].w, sizes[i].h, sizes[i].pct,
                     (double)wheeled, (double)build_card_offset(ui));
            CHECK(fabsf(build_card_offset(ui) - wheeled) < 0.5f, what);
            for (int notch = 0; notch < 40 && !build_text_whole(draw, (NkUiId)(FLOW_ID_LOG + 4u));
                 ++notch) {
                build_card_wheel(ui, NK_UI_DIR_DOWN);
                draw = build_frame(ui, &model, &clock_s);
            }
            CHECK(build_text_whole(draw, (NkUiId)(FLOW_ID_LOG + 4u)),
                  "the wheel brings the newest line back into view");
            model.lines[0] = long_lines[2];
            model.lines[1] = long_lines[3];
            model.lines[2] = long_lines[4];
            model.lines[3] = long_lines[5];
            draw = build_frames(ui, &model, &clock_s);
            CHECK(build_text_whole(draw, (NkUiId)(FLOW_ID_LOG + 4u)),
                  "wheeled back to the newest line, the card follows a new line again");
        }

        /* A failure reason taller than the card (an event keeps up to 2047 bytes) is the
           newest line, under three as long. They become short in one frame: the card is
           pulled back to the end of the shorter content, where the tall line does not fill
           the card from its start. That pull is not the player's, so the longer lines that
           come next are still followed, each whole in view. */
        {
            static char big[4][1700];
            /* Each new line is taller than the short one it pushes out, so the content grows
               and only a card that follows keeps the newest line in view. */
            const char *const after[] = {long_lines[3], long_lines[4], long_lines[5]};
            NkUiRect tall;
            NkUiRect card;
            for (size_t k = 0; k < 4u; ++k) {
                static const char head[] = "[compile] FAIL: ";
                char word[] = "reason0 words ";
                size_t used = sizeof(head) - 1u;
                memcpy(big[k], head, used);
                word[6] = (char)('0' + (int)k);
                while (used + sizeof(word) < sizeof(big[k])) {
                    memcpy(big[k] + used, word, sizeof(word) - 1u);
                    used += sizeof(word) - 1u;
                }
                big[k][used] = '\0';
                model.lines[k] = big[k];
            }
            model.marks[3] = PLAYER_UI_BUILD_LINE_FAILED;
            model.sentences[3] = big[3] + strlen("[compile] FAIL: ");
            draw = build_frames(ui, &model, &clock_s);
            /* The newest line's row (scr_build.c's BUILD_LOG_ROW(3)) is taller than the card. */
            CHECK(nk_ui_element_rect(ui, (NkUiId)(FLOW_ID_LOG + 9u + 3u), &tall) &&
                      nk_ui_element_rect(ui, FLOW_ID_CARD, &card) && tall.h > card.h,
                  "the tall failure reason is taller than the card");
            for (size_t k = 0; k < 3u; ++k) model.lines[k] = short_lines[k];
            draw = build_frames(ui, &model, &clock_s);
            for (size_t step = 0; step < 3u; ++step) {
                model.lines[0] = step == 0u ? short_lines[1] : step == 1u ? short_lines[2] : big[3];
                model.lines[1] = step == 0u ? short_lines[2] : step == 1u ? big[3] : after[0];
                model.lines[2] = step == 0u ? big[3] : step == 1u ? after[0] : after[1];
                model.lines[3] = after[step];
                for (size_t k = 0; k < 4u; ++k) {
                    model.marks[k] = model.lines[k] == big[3] ? PLAYER_UI_BUILD_LINE_FAILED
                                                              : PLAYER_UI_BUILD_LINE_RAW;
                    model.sentences[k] = model.lines[k] == big[3]
                        ? big[3] + strlen("[compile] FAIL: ") : NULL;
                }
                draw = build_frames(ui, &model, &clock_s);
                snprintf(what, sizeof(what), "%dx%d at %d %%: line %zu after the card was pulled "
                         "back under a tall failure: the newest is whole in view (offset %.1f)",
                         sizes[i].w, sizes[i].h, sizes[i].pct, step + 1u,
                         (double)build_card_offset(ui));
                CHECK(build_text_whole(draw, (NkUiId)(FLOW_ID_LOG + 4u)), what);
            }
        }
        nk_ui_destroy(ui);
    }
}

/* The review of 93d9ed634 (#4530 round 3): the newest line, a 2047-byte reason with no
   space to break at, is taller than the card. Page Down to the end of the card shows its end
   above the card's own controls, which the following rule did not count as showing it, so
   the player's own move to the end of the output turned following off and the lines that
   came next fell below the card. Paged to the end, the card follows again: a short warning
   and then two longer lines come in with no input (the older lines they push out are short, so
   the content grows and only a card that follows keeps the newest line in view), and each
   is whole in view. */
static void test_build_log_follows_again_at_the_end(void) {
    static const struct { int w, h, pct; } sizes[] = {{1280, 720, 100}, {960, 540, 150}, {640, 480, 150}};
    static const char *const older[] = {
        "[preflight] PASS: Files in order",
        "[extract] PASS: Program files ready",
        "[compile] START: Compiling",
    };
    static const char warning[] = "[compile] WARN: SHORT_WARNING";
    static const char last[] =
        "[package] FAIL: A line that comes in after the player paged to the end of the card "
        "is followed, as every line is while the card follows the newest one. TAIL";
    static const char after_last[] =
        "[package] FAIL: And the line after that one is followed too, with no input from the "
        "player, while the card follows the newest line it shows. TAIL2";
    static char tall[2048];
    static const char head[] = "[compile] FAIL: ";
    memcpy(tall, head, sizeof(head) - 1u);
    memset(tall + sizeof(head) - 1u, 'x', sizeof(tall) - sizeof(head));
    tall[sizeof(tall) - 1u] = '\0';
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        NkUiViewport vp = launcher_viewport(sizes[i].w, sizes[i].h, 1.0f);
        NkUiScale scale = nk_ui_scale_for_viewport(&vp);
        NkUiTextBackend text = screen_test_text_backend();
        NkUiConfig config = {0};
        PlayerUiBuildModel model = {0};
        PlayerUiBuildScroll keep = {0.0f, false, false};
        NkUiScrollState state;
        NkUiRect row;
        NkUiRect card;
        NkUiEvent page;
        const NkUiDrawList *draw = NULL;
        double clock_s = 0.0;
        char what[200];
        text.measure = screen_test_wide_measure;
        config.host = NK_UI_HOST_LAUNCHER;
        config.text = &text;
        NkUi *ui = screen_ui_create(&config);
        CHECK(ui != NULL, "create the build log end-of-card UI");
        if (!ui) continue;
        vp.text_size_pct = sizes[i].pct;
        nk_ui_set_viewport(ui, &vp);
        model.logical_width = scale.logical_w;
        model.logical_height = scale.logical_h;
        model.title_line = "Synthetic Showcase Scene (TEST00007)";
        model.stage = 2;
        model.fraction = -1.0f;
        model.message = "Compiling the translated game for this PC.";
        model.speed_line = "Build speed: Balanced. 6 parts at a time, as many as the free "
                           "memory allows (14.2 GB free).";
        model.queue_line = "Then 2 more games from the build queue.";
        model.scroll = &keep;
        model.lines[0] = older[0];
        model.lines[1] = older[1];
        model.lines[2] = older[2];
        model.lines[3] = tall;
        model.marks[3] = PLAYER_UI_BUILD_LINE_FAILED;
        model.sentences[3] = tall + sizeof(head) - 1u;
        model.line_count = 4u;
        draw = build_frames(ui, &model, &clock_s);
        /* The newest line's row (scr_build.c's BUILD_LOG_ROW(3)): taller than the card at
           150 % text; at 1280x720 with 100 % the card still scrolls. */
        snprintf(what, sizeof(what), "%dx%d at %d %%: the 2047-byte newest line makes the card "
                 "scroll (taller than the card at 150 %% text)", sizes[i].w, sizes[i].h,
                 sizes[i].pct);
        CHECK(nk_ui_element_rect(ui, (NkUiId)(FLOW_ID_LOG + 9u + 3u), &row) &&
                  nk_ui_element_rect(ui, FLOW_ID_CARD, &card) &&
                  (sizes[i].pct == 100 || row.h > card.h) &&
                  nk_ui_scroll_state(ui, FLOW_ID_BUILD_CONTENT, &state) && state.max_offset > 0.5f,
              what);

        /* Page Down until the card is at its end. */
        memset(&page, 0, sizeof(page));
        page.type = NK_UI_EV_PAGE;
        page.down = true;
        page.dir = NK_UI_DIR_RIGHT;
        for (int press = 0; press < 40 && nk_ui_scroll_state(ui, FLOW_ID_BUILD_CONTENT, &state) &&
                            state.offset < state.max_offset - 0.5f;
             ++press) {
            nk_ui_push_event(ui, &page);
            draw = build_frames(ui, &model, &clock_s);
        }
        snprintf(what, sizeof(what), "%dx%d at %d %%: Page Down reaches the end of the card "
                 "(%.1f of %.1f)", sizes[i].w, sizes[i].h, sizes[i].pct, (double)state.offset,
                 (double)state.max_offset);
        CHECK(nk_ui_scroll_state(ui, FLOW_ID_BUILD_CONTENT, &state) &&
                  state.offset >= state.max_offset - 0.5f, what);
        snprintf(what, sizeof(what), "%dx%d at %d %%: paged to the end of the card, the card "
                 "follows the newest line again", sizes[i].w, sizes[i].h, sizes[i].pct);
        CHECK(!keep.held, what);

        /* A short warning comes in, then a longer line: no input, each followed. */
        model.lines[0] = older[1];
        model.lines[1] = older[2];
        model.lines[2] = tall;
        model.lines[3] = warning;
        model.marks[2] = PLAYER_UI_BUILD_LINE_FAILED;
        model.sentences[2] = tall + sizeof(head) - 1u;
        model.marks[3] = PLAYER_UI_BUILD_LINE_RAW;
        model.sentences[3] = NULL;
        for (int frame = 0; frame < 4; ++frame) draw = build_frame(ui, &model, &clock_s);
        snprintf(what, sizeof(what), "%dx%d at %d %%: a short warning after the end of the card "
                 "is whole in view (offset %.1f)", sizes[i].w, sizes[i].h, sizes[i].pct,
                 (double)build_card_offset(ui));
        CHECK(build_text_whole(draw, (NkUiId)(FLOW_ID_LOG + 4u)), what);
        model.lines[0] = older[2];
        model.lines[1] = tall;
        model.lines[2] = warning;
        model.lines[3] = last;
        model.marks[1] = PLAYER_UI_BUILD_LINE_FAILED;
        model.sentences[1] = tall + sizeof(head) - 1u;
        model.marks[2] = PLAYER_UI_BUILD_LINE_RAW;
        model.sentences[2] = NULL;
        for (int frame = 0; frame < 4; ++frame) draw = build_frame(ui, &model, &clock_s);
        snprintf(what, sizeof(what), "%dx%d at %d %%: the line after it, ending in TAIL, is "
                 "whole in view (offset %.1f)", sizes[i].w, sizes[i].h, sizes[i].pct,
                 (double)build_card_offset(ui));
        CHECK(build_text_whole(draw, (NkUiId)(FLOW_ID_LOG + 4u)), what);
        /* One more long line: the content has now grown past the room the card's controls
           took at its end, so only a card that follows shows it. */
        model.lines[0] = tall;
        model.lines[1] = warning;
        model.lines[2] = last;
        model.lines[3] = after_last;
        model.marks[0] = PLAYER_UI_BUILD_LINE_FAILED;
        model.sentences[0] = tall + sizeof(head) - 1u;
        model.marks[1] = PLAYER_UI_BUILD_LINE_RAW;
        model.sentences[1] = NULL;
        for (int frame = 0; frame < 4; ++frame) draw = build_frame(ui, &model, &clock_s);
        snprintf(what, sizeof(what), "%dx%d at %d %%: a second long line, ending in TAIL2, is "
                 "whole in view (offset %.1f)", sizes[i].w, sizes[i].h, sizes[i].pct,
                 (double)build_card_offset(ui));
        CHECK(build_text_whole(draw, (NkUiId)(FLOW_ID_LOG + 4u)), what);
        CHECK(!keep.held, "nothing the player did since turned following off");
        nk_ui_destroy(ui);
    }
}

static void test_wizard_summary_fits_the_card(void) {
    static const int widths[] = {960, 1280};
    static const int text_sizes[] = {90, 100, 125, 150};
    static char dump[CASE_DUMP_CAP];
    const NkUiId card_id = NK_UI_ID(NK_UI_ID_SCREEN_WIZARD, 0x000010u);
    const NkUiId summary_id = NK_UI_ID(NK_UI_ID_SCREEN_WIZARD, 0x001002u);
    NkUiTextBackend text = screen_test_text_backend();
    NkUiConfig config = {0};
    PlayerUiWizardModel wizard = {0};
    char summary[128];
    text.measure = screen_test_wide_measure;
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    NkUi *ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create the wizard summary layout");
    if (ui == NULL) return;
    set_still_prefs(ui, nk_ui_prompt_style(ui));
    wizard.step = WIZARD_STEP_READY_LAUNCH;
    wizard.logical_width = 1280.0f;
    wizard.logical_height = 720.0f;
    wizard.title_name = "Synthetic Showcase Scene";
    wizard.disc_id = "TEST00007";
    wizard.summary_line = summary;
    for (int ready = 0; ready < 2; ++ready) {
        wizard.runtime_ready = ready != 0;
        snprintf(summary, sizeof(summary), NK_UI_EN_ADAPTER_DISC_SUMMARY,
                 NK_UI_EN_ADAPTER_RESOLUTION_NATIVE, NK_UI_EN_ADAPTER_WINDOWED, 80,
                 wizard.runtime_ready ? NK_UI_EN_ADAPTER_PACKAGE_READY
                                      : NK_UI_EN_ADAPTER_PACKAGE_NOT_BUILT);
        for (size_t w = 0u; w < sizeof(widths) / sizeof(widths[0]); ++w) {
            for (size_t t = 0u; t < sizeof(text_sizes) / sizeof(text_sizes[0]); ++t) {
                NkUiViewport viewport = launcher_viewport(widths[w], widths[w] * 9 / 16, 1.0f);
                viewport.text_size_pct = text_sizes[t];
                nk_ui_set_viewport(ui, &viewport);
                nk_ui_begin(ui, 0.0);
                (void)player_ui_screen_wizard(ui, &wizard);
                const NkUiDrawList *draw = end_frame(ui);
                const NkUiDrawCmd *card = find_command(draw, card_id, NK_UI_DRAW_RECTANGLE, 0u);
                int inset = (int)floorf(16.0f * nk_ui_scale_for_viewport(&viewport).density);
                bool whole = card != NULL && find_command(draw, summary_id, NK_UI_DRAW_TEXT, 0u) != NULL &&
                             nk_ui_dump(ui, dump, sizeof(dump)) > 0u &&
                             dump_says(dump, summary);
                for (uint32_t i = 0u; whole && i < draw->ncmd; ++i) {
                    const NkUiDrawCmd *line = &draw->cmd[i];
                    if (line->element_id != summary_id || line->kind != NK_UI_DRAW_TEXT) continue;
                    whole = line->bounds[0] >= card->bounds[0] + inset - 1 &&
                            line->bounds[2] <= card->bounds[2] - inset + 1 &&
                            line->bounds[1] >= card->bounds[1] && line->bounds[3] <= card->bounds[3] &&
                            memcmp(line->bounds, line->clip, sizeof(line->bounds)) == 0;
                }
                if (!whole) {
                    fprintf(stderr, "  wizard summary at %d x %d with %d%% text: %s\n",
                            viewport.pixel_w, viewport.pixel_h, viewport.text_size_pct, summary);
                }
                CHECK(whole, "the final wizard step draws the whole summary inside its card");
            }
        }
    }
    nk_ui_destroy(ui);
}

static void test_design_system_layout(void) {
    NkUiConfig config;
    NkUi *ui;
    PlayerUiLibraryModel library;
    PlayerUiTitleModel detail;
    const NkUiDrawList *draw;
    const NkUiTheme *theme = nk_ui_theme_n1();
    NkUiTextBackend text = screen_test_text_backend();
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create the design-system probe");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);
    memset(&library, 0, sizeof(library));
    library.titles = k_titles;
    library.title_count = sizeof(k_titles) / sizeof(k_titles[0]);
    library.page_size = player_ui_library_page_size(1280.0f, 800.0f, &library.columns);
    library.logical_width = 1280.0f;
    library.logical_height = 800.0f;
    nk_ui_focus(ui, PLAYER_UI_ID_LIBRARY_ITEM(0u));
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 37.0);
        (void)player_ui_screen_library(ui, &library);
        draw = end_frame(ui);
    }
    CHECK(draw != NULL, "lay out the Library");
    {
        const NkUiDrawCmd *card = find_command(draw, PLAYER_UI_ID_LIBRARY_ITEM(0u),
                                               NK_UI_DRAW_RECTANGLE, 0u);
        const NkUiDrawCmd *next = find_command(draw, PLAYER_UI_ID_LIBRARY_ITEM(1u),
                                               NK_UI_DRAW_RECTANGLE, 0u);
        const NkUiDrawCmd *ring = NULL;
        int ring_x0 = 1 << 30;
        int ring_x1 = -(1 << 30);
        for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
            const NkUiDrawCmd *cmd = &draw->cmd[i];
            if (cmd->element_id == PLAYER_UI_ID_LIBRARY_ITEM(0u) &&
                cmd->kind == NK_UI_DRAW_BORDER && cmd->rgba_pm == theme->focus) {
                ring = cmd;
                if (cmd->bounds[0] < ring_x0) ring_x0 = cmd->bounds[0];
                if (cmd->bounds[2] > ring_x1) ring_x1 = cmd->bounds[2];
            }
        }
        CHECK(card != NULL && next != NULL, "the first two cards are drawn");
        CHECK(ring != NULL, "the focused card carries the accent focus ring");
        if (card != NULL && ring != NULL) {
            CHECK(ring_x0 == card->bounds[0] - 6 && ring_x1 == card->bounds[2] + 6,
                  "the ring is 3 px wide, 3 px outside the card");
        }
        if (card != NULL && next != NULL) {
            CHECK(next->bounds[0] - card->bounds[2] == (int)NK_UI_TILE_GAP,
                  "cards keep the 20 px grid gap");
            CHECK(card->bounds[0] == (int)NK_UI_GUTTER, "the grid starts at the page gutter");
        }
    }
    memset(&detail, 0, sizeof(detail));
    detail.title = &k_titles[0];
    detail.logical_width = 1280.0f;
    detail.logical_height = 800.0f;
    nk_ui_focus(ui, PLAYER_UI_ID_TITLE_PRIMARY);
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 37.0);
        (void)player_ui_screen_title(ui, &detail);
        draw = end_frame(ui);
    }
    CHECK(draw != NULL, "lay out Title detail");
    {
        const NkUiDrawCmd *button = find_command(draw, PLAYER_UI_ID_TITLE_PRIMARY,
                                                 NK_UI_DRAW_RECTANGLE, theme->accent_dark);
        const NkUiDrawCmd *label = find_command(draw, PLAYER_UI_ID_TITLE_PRIMARY,
                                                NK_UI_DRAW_TEXT, 0u);
        CHECK(button != NULL && label != NULL, "the primary action is drawn with its label");
        if (button != NULL && label != NULL) {
            int left = label->bounds[0] - button->bounds[0];
            int right = button->bounds[2] - label->bounds[2];
            int top = label->bounds[1] - button->bounds[1];
            int bottom = button->bounds[3] - label->bounds[3];
            CHECK(button->bounds[3] - button->bounds[1] == (int)NK_UI_CONTROL_HEIGHT_LARGE,
                  "the primary action is the 52 px large button");
            CHECK(left - right <= 1 && right - left <= 1,
                  "the label is centred across the button");
            CHECK(top - bottom <= 1 && bottom - top <= 1,
                  "the label is centred down the button, not stuck to its top");
        }
    }
    nk_ui_destroy(ui);
}

#if defined(NK_UI_SCREEN_CAPTURE) && defined(NK_UI_WITH_SDL) && \
    defined(NK_UI_WITH_SDL_TTF)
typedef struct {
    NkUi *ui;
    NkUiSdlr *backend;
    SDL_Renderer *renderer;
    SDL_Surface *surface;
    const char *directory;
} CaptureRig;

/* Lays the screen out twice (the focus graph uses the previous frame's
   rectangles), draws it and saves <directory>/<name>.bmp. */
static bool capture_one(CaptureRig *rig, const char *name,
                        const PlayerUiLibraryModel *library,
                        const PlayerUiTitleModel *title) {
    const NkUiDrawList *draw = NULL;
    char path[4096];
    FlowCase flow = g_flow_case;
    const char separator =
#if defined(_WIN32) || defined(_WIN64)
        '\\';
#else
        '/';
#endif
    int written = snprintf(path, sizeof(path), "%s%c%s.bmp", rig->directory, separator, name);
    if (written <= 0 || (size_t)written >= sizeof(path)) return false;
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(rig->ui, 37.0);
        if (flow != FLOW_NONE) {
            (void)draw_flow_case(rig->ui, flow);
        } else if (library != NULL) {
            (void)player_ui_screen_library(rig->ui, library);
        } else if (title != NULL) {
            (void)player_ui_screen_title(rig->ui, title);
        } else {
            (void)player_ui_screen_about(rig->ui, g_about_case);
        }
        draw = end_frame(rig->ui);
    }
    if (draw == NULL ||
        !SDL_SetRenderDrawColor(rig->renderer, 11u, 15u, 20u, 255u) ||
        !SDL_RenderClear(rig->renderer) ||
        !nk_ui_sdlr_render(rig->backend, draw)) {
        return false;
    }
    SDL_RenderPresent(rig->renderer);
    return SDL_SaveBMP(rig->surface, path);
}

static void capture_prefs(NkUi *ui, NkUiPromptStyle style, bool high_contrast) {
    NkUiPrefs prefs;
    memset(&prefs, 0, sizeof(prefs));
    prefs.prompt_style = style;
    prefs.high_contrast_focus = high_contrast;
    prefs.reduce_motion = true;
    nk_ui_set_prefs(ui, &prefs);
}

/* One capture at another window size and UI scale, with its own surface,
   renderer, layout core and backend (the logical layout follows the scale). */
static bool capture_scaled(const char *directory, const NkUiTextBackend *text,
                           const char *name, int pixel_w, int pixel_h, float display_scale,
                           const PlayerUiTitle *titles, size_t title_count,
                           const PlayerUiTitle *detail, NkUiId focus) {
    SDL_Surface *surface = SDL_CreateSurface(pixel_w, pixel_h, SDL_PIXELFORMAT_RGBA32);
    SDL_Renderer *renderer = surface != NULL ? SDL_CreateSoftwareRenderer(surface) : NULL;
    NkUiConfig config;
    NkUi *ui = NULL;
    NkUiSdlr *backend = NULL;
    CaptureRig rig;
    bool ok = false;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = text;
    if (renderer != NULL) ui = screen_ui_create(&config);
    if (ui != NULL) backend = nk_ui_sdlr_create(renderer, text);
    if (backend != NULL) {
        NkUiViewport viewport = launcher_viewport(pixel_w, pixel_h, display_scale);
        NkUiScale scale = nk_ui_scale_for_viewport(&viewport);
        nk_ui_set_viewport(ui, &viewport);
        nk_ui_sdlr_set_scale(backend, scale.density);
        capture_prefs(ui, NK_UI_PROMPT_KEYCAPS, false);
        rig.ui = ui;
        rig.backend = backend;
        rig.renderer = renderer;
        rig.surface = surface;
        rig.directory = directory;
        nk_ui_focus(ui, focus);
        if (detail == NULL) {
            PlayerUiLibraryModel library;
            memset(&library, 0, sizeof(library));
            library.titles = titles;
            library.title_count = title_count;
            size_t demos = player_ui_library_demo_count(titles, title_count);
            library.page_size = player_ui_library_page_size_with_demos(
                scale.logical_w, scale.logical_h, demos, &library.columns);
            library.logical_width = scale.logical_w;
            library.logical_height = scale.logical_h;
            if (library.title_count - demos > 0u &&
                library.title_count - demos + 1u > library.page_size) {
                library.page_label = "Page 1 of 2";
            }
            ok = capture_one(&rig, name, &library, NULL);
        } else {
            PlayerUiTitleModel model;
            memset(&model, 0, sizeof(model));
            model.title = detail;
            model.logical_width = scale.logical_w;
            model.logical_height = scale.logical_h;
            ok = capture_one(&rig, name, NULL, &model);
        }
    }
    nk_ui_sdlr_destroy(backend);
    nk_ui_destroy(ui);
    if (renderer != NULL) SDL_DestroyRenderer(renderer);
    if (surface != NULL) SDL_DestroySurface(surface);
    return ok;
}

/* Captures at a text size (Settings > Accessibility > Text size) in a 1x window
   of pixel_w x pixel_h: the library, a title page, Settings, Accessibility and
   Controls, saved as text-<pct>-<w>x<h>-<screen>.bmp. */
static bool capture_text_size(const char *directory, const NkUiTextBackend *text,
                              int pixel_w, int pixel_h, int text_size_pct,
                              const PlayerUiTitle *detail) {
    static const struct { FlowCase which; const char *name; NkUiId focus; } flows[] = {
        {FLOW_SETTINGS, "settings", PLAYER_UI_ID_SETTINGS_RESOLUTION},
        {FLOW_SETTINGS_ACCESSIBILITY, "accessibility", PLAYER_UI_ID_SETTINGS_TEXT_SIZE},
        {FLOW_CONTROLLER, "controls", PLAYER_UI_ID_CONTROLLER_BUTTON(0u)},
        /* Settings > Enhanced at its last rows, Texture scaling at 4x and the Smart 2D filter on. */
        {FLOW_SETTINGS_ACE, "enhanced-texture-scaling",
         ENHANCED_TEST_CHOICE_ID(PLAYER_PART_SMART2D, 0)},
        {FLOW_ERROR_REASON_2047, "error-reason-2047", PLAYER_UI_ID_ERROR_RECOVER}
    };
    SDL_Surface *surface = SDL_CreateSurface(pixel_w, pixel_h, SDL_PIXELFORMAT_RGBA32);
    SDL_Renderer *renderer = surface != NULL ? SDL_CreateSoftwareRenderer(surface) : NULL;
    NkUiConfig config;
    NkUi *ui = NULL;
    NkUiSdlr *backend = NULL;
    CaptureRig rig;
    bool ok = false;
    char name[96];
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = text;
    if (renderer != NULL) ui = screen_ui_create(&config);
    if (ui != NULL) backend = nk_ui_sdlr_create(renderer, text);
    if (backend != NULL) {
        NkUiViewport viewport = launcher_viewport(pixel_w, pixel_h, 1.0f);
        NkUiScale scale;
        PlayerUiLibraryModel library;
        PlayerUiTitleModel title;
        size_t demos = player_ui_library_demo_count(k_titles, sizeof(k_titles) /
                                                              sizeof(k_titles[0]));
        viewport.text_size_pct = text_size_pct;
        scale = nk_ui_scale_for_viewport(&viewport);
        nk_ui_set_viewport(ui, &viewport);
        nk_ui_sdlr_set_scale(backend, scale.density);
        capture_prefs(ui, NK_UI_PROMPT_KEYCAPS, false);
        rig.ui = ui;
        rig.backend = backend;
        rig.renderer = renderer;
        rig.surface = surface;
        rig.directory = directory;
        memset(&library, 0, sizeof(library));
        library.titles = k_titles;
        library.title_count = sizeof(k_titles) / sizeof(k_titles[0]);
        library.page_size = player_ui_library_page_size_at(
            scale.logical_w, scale.logical_h, nk_ui_text_scale(ui), false, demos,
            &library.columns);
        library.logical_width = scale.logical_w;
        library.logical_height = scale.logical_h;
        if (library.title_count - demos + 1u > library.page_size) {
            library.page_label = "Page 1 of 2";
        }
        library.sort_label = "Recently played";
        nk_ui_focus(ui, PLAYER_UI_ID_LIBRARY_ITEM(0u));
        (void)snprintf(name, sizeof(name), "text-%d-%dx%d-library", text_size_pct, pixel_w,
                       pixel_h);
        ok = capture_one(&rig, name, &library, NULL);
        memset(&title, 0, sizeof(title));
        title.title = detail;
        title.logical_width = scale.logical_w;
        title.logical_height = scale.logical_h;
        nk_ui_focus(ui, PLAYER_UI_ID_TITLE_PRIMARY);
        (void)snprintf(name, sizeof(name), "text-%d-%dx%d-title", text_size_pct, pixel_w,
                       pixel_h);
        ok = ok && capture_one(&rig, name, NULL, &title);
        g_flow_width = scale.logical_w;
        g_flow_height = scale.logical_h;
        g_flow_text_size_pct = text_size_pct;
        g_enhanced_value[PLAYER_PART_TEXSCALE] = "4x";
        g_enhanced_value[PLAYER_PART_SMART2D] = "On";
        for (size_t i = 0u; ok && i < sizeof(flows) / sizeof(flows[0]); ++i) {
            g_flow_case = flows[i].which;
            nk_ui_focus(ui, flows[i].focus);
            (void)snprintf(name, sizeof(name), "text-%d-%dx%d-%s", text_size_pct, pixel_w,
                           pixel_h, flows[i].name);
            ok = capture_one(&rig, name, NULL, &title);
        }
        g_enhanced_value[PLAYER_PART_TEXSCALE] = NULL;
        g_enhanced_value[PLAYER_PART_SMART2D] = NULL;
        g_flow_case = FLOW_NONE;
        g_flow_width = 1280.0f;
        g_flow_height = 800.0f;
        g_flow_text_size_pct = 100;
    }
    nk_ui_sdlr_destroy(backend);
    nk_ui_destroy(ui);
    if (renderer != NULL) SDL_DestroyRenderer(renderer);
    if (surface != NULL) SDL_DestroySurface(surface);
    return ok;
}

/* Settings > Enhanced's detail panel under each stress case of
   test_enhanced_panel_fits_its_content, in a 1x window of pixel_w x pixel_h, saved as
   enhanced-panel-<case>-<pixel_w>.bmp; the long description also scrolled to its end by
   Page Down, as enhanced-panel-manylines-end-<pixel_w>.bmp. */
static bool capture_enhanced_panel(const char *directory, const NkUiTextBackend *text,
                                   int pixel_w, int pixel_h) {
    SDL_Surface *surface = SDL_CreateSurface(pixel_w, pixel_h, SDL_PIXELFORMAT_RGBA32);
    SDL_Renderer *renderer = surface != NULL ? SDL_CreateSoftwareRenderer(surface) : NULL;
    NkUiConfig config;
    NkUi *ui = NULL;
    NkUiSdlr *backend = NULL;
    CaptureRig rig;
    bool ok = false;
    char name[96];
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = text;
    if (renderer != NULL) ui = screen_ui_create(&config);
    if (ui != NULL) backend = nk_ui_sdlr_create(renderer, text);
    if (backend != NULL) {
        NkUiViewport viewport = launcher_viewport(pixel_w, pixel_h, 1.0f);
        NkUiScale scale = nk_ui_scale_for_viewport(&viewport);
        nk_ui_set_viewport(ui, &viewport);
        nk_ui_sdlr_set_scale(backend, scale.density);
        capture_prefs(ui, NK_UI_PROMPT_KEYCAPS, false);
        rig.ui = ui;
        rig.backend = backend;
        rig.renderer = renderer;
        rig.surface = surface;
        rig.directory = directory;
        g_flow_width = scale.logical_w;
        g_flow_height = scale.logical_h;
        g_flow_text_size_pct = 100;
        ok = true;
        for (int which = 0; ok && which <= ENHANCED_PANEL_CASES; ++which) {
            const int c = which < ENHANCED_PANEL_CASES ? which : ENHANCED_PANEL_CASES - 1;
            enhanced_panel_case_set(c);
            g_flow_case = k_enhanced_panel_cases[c].page;
            nk_ui_focus(ui, k_enhanced_panel_cases[c].focus);
            /* Frames for the focus to settle and its row to scroll into view; for the last
               picture, Page Down until the panel is at its end. */
            for (int frame = 0; frame < (which < ENHANCED_PANEL_CASES ? 6 : 30); ++frame) {
                if (which == ENHANCED_PANEL_CASES && frame >= 6) {
                    NkUiEvent page;
                    memset(&page, 0, sizeof(page));
                    page.type = NK_UI_EV_PAGE;
                    page.dir = NK_UI_DIR_RIGHT;
                    page.down = true;
                    nk_ui_push_event(ui, &page);
                }
                nk_ui_begin(ui, 37.0);
                (void)draw_flow_case(ui, g_flow_case);
                (void)nk_ui_end(ui);
            }
            (void)snprintf(name, sizeof(name), "enhanced-panel-%s%s-%d",
                           k_enhanced_panel_cases[c].name,
                           which < ENHANCED_PANEL_CASES ? "" : "-end", pixel_w);
            ok = capture_one(&rig, name, NULL, NULL);
        }
        enhanced_panel_case_set(-1);
        g_flow_case = FLOW_NONE;
        g_flow_width = 1280.0f;
        g_flow_height = 800.0f;
    }
    nk_ui_sdlr_destroy(backend);
    nk_ui_destroy(ui);
    if (renderer != NULL) SDL_DestroyRenderer(renderer);
    if (surface != NULL) SDL_DestroySurface(surface);
    return ok;
}

/* A project-made stand-in for disc art: a diagonal gradient, so a capture shows
   how a disc's ICON0.PNG / PIC1.PNG sits on the card and the hero without any
   game image. */
static bool capture_gradient(NkUiImage *image, uint32_t w, uint32_t h, uint64_t serial) {
    image->rgba_pm = (uint8_t *)malloc((size_t)w * h * 4u);
    if (image->rgba_pm == NULL) return false;
    image->width = w;
    image->height = h;
    image->serial = serial;
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t *p = image->rgba_pm + ((size_t)y * w + x) * 4u;
            p[0] = (uint8_t)(40u + 180u * x / w);
            p[1] = (uint8_t)(60u + 120u * y / h);
            p[2] = (uint8_t)(200u - 120u * x / w);
            p[3] = 255u;
        }
    }
    return true;
}

static int capture_screens(const char *directory) {
    static NkUiPromptImages prompt_images;
    NkUiImage icon_art = {0u, 0u, NULL, 0u};
    NkUiImage picture_art = {0u, 0u, NULL, 0u};
    SDL_Surface *surface = NULL;
    SDL_Renderer *renderer = NULL;
    NkUiTtf *ttf = NULL;
    NkUiSdlr *backend = NULL;
    NkUi *ui = NULL;
    NkUiTextBackend text;
    NkUiConfig config;
    PlayerUiLibraryModel library;
    PlayerUiTitleModel title;
    PlayerUiTitle title_fixture = k_titles[0];
    PlayerUiTitle setup_fixture = k_titles[4];
    CaptureRig rig;
    bool ok = false;

    /* --capture-dir asks for the captures, so a run that cannot write them fails. */
    if (SDL_Init(SDL_INIT_VIDEO) == false) {
        fprintf(stderr, "FAIL: SDL video is unavailable for screen captures: %s\n",
                SDL_GetError());
        return 1;
    }
    surface = SDL_CreateSurface(1280, 800, SDL_PIXELFORMAT_RGBA32);
    if (surface == NULL) goto done;
    renderer = SDL_CreateSoftwareRenderer(surface);
    if (renderer == NULL) goto done;
    ttf = nk_ui_ttf_create(NULL, 0u);
    if (ttf == NULL) {
        fprintf(stderr, "FAIL: SDL3_ttf is unavailable for screen captures: %s\n",
                nk_ui_ttf_last_error());
        ok = false;
        goto done;
    }
    for (int i = 0; i < NK_UI_FONT_COUNT; ++i) {
        if (!nk_ui_ttf_add_font(ttf, i, nk_ui_font_path(i))) goto done;
    }
    for (int i = 0; i < NK_UI_FONT_COUNT; ++i) {
        if (i == NK_UI_FONT_CJK) continue;
        if (i != NK_UI_FONT_BODY && !nk_ui_ttf_set_fallback(ttf, i, NK_UI_FONT_BODY)) goto done;
        if (!nk_ui_ttf_set_fallback(ttf, i, NK_UI_FONT_CJK)) goto done;
    }
    text = nk_ui_ttf_backend(ttf);
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    if (ui == NULL) goto done;
    backend = nk_ui_sdlr_create(renderer, &text);
    if (backend == NULL) goto done;
    {
        NkUiViewport viewport = {1280, 800, 1.0f, 100, 100, 0.0f, 0.0f};
        nk_ui_set_viewport(ui, &viewport);
        nk_ui_sdlr_set_scale(backend, 1.0f);
    }
    rig.ui = ui;
    rig.backend = backend;
    rig.renderer = renderer;
    rig.surface = surface;
    rig.directory = directory;
    /* The player draws the embedded Kenney glyphs; so do the captures. */
    if (nk_ui_prompt_images_load(&prompt_images) == 0u) goto done;
    nk_ui_set_prompt_images(ui, &prompt_images);

    memset(&library, 0, sizeof(library));
    library.titles = k_titles;
    library.title_count = sizeof(k_titles) / sizeof(k_titles[0]);
    library.page_size = player_ui_library_page_size(1280.0f, 800.0f, &library.columns);
    library.logical_width = 1280.0f;
    library.logical_height = 800.0f;
    capture_prefs(ui, NK_UI_PROMPT_KEYCAPS, false);
    nk_ui_focus(ui, PLAYER_UI_ID_LIBRARY_ITEM(0u));
    if (!capture_one(&rig, "library", &library, NULL)) goto done;
    nk_ui_focus(ui, PLAYER_UI_ID_LIBRARY_ADD);
    if (!capture_one(&rig, "library-add-focused", &library, NULL)) goto done;
    {
        /* Focus on the first card, the pointer over the third: hover beside the ring. */
        NkUiEvent pointer;
        memset(&pointer, 0, sizeof(pointer));
        pointer.type = NK_UI_EV_POINTER;
        pointer.x = 32.0f + 2.0f * (236.0f + 20.0f) + 118.0f;
        pointer.y = 260.0f;
        nk_ui_focus(ui, PLAYER_UI_ID_LIBRARY_ITEM(0u));
        nk_ui_push_event(ui, &pointer);
        if (!capture_one(&rig, "library-pointer-hover", &library, NULL)) goto done;
        pointer.type = NK_UI_EV_POINTER_LEAVE;
        nk_ui_push_event(ui, &pointer);
    }
    capture_prefs(ui, NK_UI_PROMPT_NEUTRAL, true);
    nk_ui_focus(ui, PLAYER_UI_ID_LIBRARY_ITEM(1u));
    if (!capture_one(&rig, "library-controller-high-contrast", &library, NULL)) goto done;
    {
        /* The find box with a controller: "SYN" typed, two matches, focus on a key. */
        static const size_t matches[] = {0u, 1u};
        PlayerUiLibraryModel find = library;
        find.find_open = true;
        find.find_query = "SYN";
        find.game_total = library.title_count;
        find.grid = matches;
        find.grid_count = 2u;
        find.sort_label = "Recently played";
        find.page_size = player_ui_library_page_size_finding(1280.0f, 800.0f, &find.columns);
        capture_prefs(ui, NK_UI_PROMPT_LETTERS_A_SOUTH, false);
        nk_ui_focus(ui, PLAYER_UI_ID_LIBRARY_FIND_KEY_BASE + 12u);
        if (!capture_one(&rig, "library-find", &find, NULL)) goto done;
    }
    {
        static const struct { NkUiPromptStyle style; const char *name; } sets[] = {
            {NK_UI_PROMPT_LETTERS_A_SOUTH, "library-prompts-letters-a-south"},
            {NK_UI_PROMPT_LETTERS_A_EAST, "library-prompts-letters-a-east"},
            {NK_UI_PROMPT_SHAPES, "library-prompts-shapes"}
        };
        for (size_t i = 0u; i < sizeof(sets) / sizeof(sets[0]); ++i) {
            capture_prefs(ui, sets[i].style, false);
            nk_ui_focus(ui, PLAYER_UI_ID_LIBRARY_ITEM(0u));
            if (!capture_one(&rig, sets[i].name, &library, NULL)) goto done;
        }
    }
    capture_prefs(ui, NK_UI_PROMPT_KEYCAPS, false);
    {
        /* Disc art: every title but the showcase demos gets the stand-in icon. */
        static PlayerUiTitle art_titles[sizeof(k_titles) / sizeof(k_titles[0])];
        PlayerUiLibraryModel art = library;
        if (!capture_gradient(&icon_art, 144u, 80u, 0xA47001ull) ||
            !capture_gradient(&picture_art, 480u, 272u, 0xA47002ull)) {
            goto done;
        }
        for (size_t i = 0u; i < sizeof(k_titles) / sizeof(k_titles[0]); ++i) {
            art_titles[i] = k_titles[i];
            if (art_titles[i].art_kind == NK_UI_ART_NONE) art_titles[i].icon = &icon_art;
        }
        art.titles = art_titles;
        nk_ui_focus(ui, PLAYER_UI_ID_LIBRARY_ITEM(2u));
        if (!capture_one(&rig, "library-disc-art", &art, NULL)) goto done;
    }
    {
        PlayerUiLibraryModel empty = library;
        empty.titles = NULL;
        empty.title_count = 0u;
        nk_ui_focus(ui, 0u);
        if (!capture_one(&rig, "library-empty", &empty, NULL)) goto done;
    }
    {
        PlayerUiLibraryModel paged = library;
        paged.page_size = 4u;
        paged.page_index = 1u;
        paged.page_label = "Page 2 of 2";
        nk_ui_focus(ui, PLAYER_UI_ID_LIBRARY_ITEM(4u));
        if (!capture_one(&rig, "library-second-page", &paged, NULL)) goto done;
    }

    memset(&title, 0, sizeof(title));
    title_fixture.compatibility_expect =
        "Shows a lit, rotating cube that answers the stick and buttons, with sound.";
    title_fixture.compatibility_known_issues = "";
    title.title = &title_fixture;
    title.title_index = 0u;
    title.logical_width = 1280.0f;
    title.logical_height = 800.0f;
    nk_ui_focus(ui, PLAYER_UI_ID_TITLE_PRIMARY);
    if (!capture_one(&rig, "title", NULL, &title)) goto done;
    nk_ui_focus(ui, PLAYER_UI_ID_TITLE_SAVES);
    if (!capture_one(&rig, "title-save-folder-focused", NULL, &title)) goto done;
    capture_prefs(ui, NK_UI_PROMPT_LETTERS_A_SOUTH, false);
    nk_ui_focus(ui, PLAYER_UI_ID_TITLE_PRIMARY);
    if (!capture_one(&rig, "title-controller", NULL, &title)) goto done;
    capture_prefs(ui, NK_UI_PROMPT_KEYCAPS, false);
    {
        PlayerUiTitle with_art = k_titles[4];
        PlayerUiTitleModel art_title = title;
        with_art.icon = &icon_art;
        with_art.picture = &picture_art;
        art_title.title = &with_art;
        art_title.title_index = 4u;
        nk_ui_focus(ui, PLAYER_UI_ID_TITLE_PRIMARY);
        if (!capture_one(&rig, "title-disc-art", NULL, &art_title)) goto done;
        with_art.picture = NULL;
        if (!capture_one(&rig, "title-disc-icon-only", NULL, &art_title)) goto done;
        with_art.cover = &picture_art;
        if (!capture_one(&rig, "title-cover-art", NULL, &art_title)) goto done;
    }
    title.title = &setup_fixture;
    title.title_index = 4u;
    setup_fixture.library_status_detail =
        "Build the package for this PC before playing. It takes a few minutes.";
    setup_fixture.input_note =
        "Nakagawa decrypts this game's program from your own disc, on this PC.";
    nk_ui_focus(ui, PLAYER_UI_ID_TITLE_PRIMARY);
    if (!capture_one(&rig, "title-needs-setup", NULL, &title)) goto done;
    {
        /* The showcase demo's title page while it runs (#1297). */
        PlayerUiTitle running = title_fixture;
        PlayerUiTitleModel running_title = title;
        running.library_status = "Running";
        running.package_state = PLAYER_UI_PACKAGE_RUNNING;
        running.primary_action_label = "STOP GAME";
        running.primary_action = PLAYER_UI_PRIMARY_STOP_GAME;
        running_title.title = &running;
        running_title.title_index = 0u;
        nk_ui_focus(ui, PLAYER_UI_ID_TITLE_PRIMARY);
        if (!capture_one(&rig, "title-game-running", NULL, &running_title)) goto done;
        /* The same title before its window opens: the starting card. */
        running.library_status = "Starting";
        running.package_state = PLAYER_UI_PACKAGE_STARTING;
        running_title.now_s = 0.4;
        if (!capture_one(&rig, "title-game-starting", NULL, &running_title)) goto done;
    }
    {
        static const struct { FlowCase which; const char *name; NkUiId focus; } flows[] = {
            {FLOW_BUILD, "flow-build-running", PLAYER_UI_ID_BUILD_ACTION},
            {FLOW_BUILT, "flow-build-written", PLAYER_UI_ID_BUILD_ACTION},
            {FLOW_CONSENT, "flow-prereq-consent", PLAYER_UI_ID_PREREQ_ACCEPT},
            {FLOW_PROGRESS, "flow-prereq-progress", PLAYER_UI_ID_PREREQ_CANCEL},
            {FLOW_ERROR, "flow-error", PLAYER_UI_ID_ERROR_RECOVER},
            {FLOW_ERROR_REASON_591, "flow-error-reason-591", PLAYER_UI_ID_ERROR_RECOVER},
            {FLOW_ERROR_REASON_2047, "flow-error-reason-2047", PLAYER_UI_ID_ERROR_RECOVER},
            {FLOW_PAGE_QUEUE, "flow-build-queue", PLAYER_UI_ID_QUEUE_PAUSE},
            {FLOW_PAGE_QUEUE_HELD, "flow-build-queue-held", PLAYER_UI_ID_QUEUE_PAUSE},
            {FLOW_WIZ_WELCOME, "wizard-welcome", PLAYER_UI_ID_WIZARD_PRIMARY},
            {FLOW_WIZ_CHOSEN, "wizard-chosen", PLAYER_UI_ID_WIZARD_PRIMARY},
            {FLOW_WIZ_COPYING, "wizard-copying", PLAYER_UI_ID_WIZARD_CANCEL},
            {FLOW_WIZ_VERIFY, "wizard-verify", PLAYER_UI_ID_WIZARD_PRIMARY},
            {FLOW_WIZ_FONTS, "wizard-fonts", PLAYER_UI_ID_WIZARD_PRIMARY},
            {FLOW_WIZ_READY, "wizard-ready", PLAYER_UI_ID_WIZARD_PRIMARY},
            {FLOW_WIZ_OPTIONS, "wizard-options", PLAYER_UI_ID_WIZARD_PRIMARY},
            {FLOW_DISC_CHECKING, "disc-checking", PLAYER_UI_ID_DISC_PRIMARY},
            {FLOW_DISC_SUPPORTED, "disc-supported", PLAYER_UI_ID_DISC_PRIMARY},
            {FLOW_DISC_UNTESTED, "disc-untested", PLAYER_UI_ID_DISC_PRIMARY},
            {FLOW_DISC_FONTS, "disc-fonts-missing", PLAYER_UI_ID_DISC_PRIMARY},
            {FLOW_DISC_BLOCKED, "disc-blocked", PLAYER_UI_ID_DISC_PRIMARY},
            {FLOW_DISC_GUIDED, "disc-needs-files", PLAYER_UI_ID_DISC_PRIMARY},
            {FLOW_WIZ_GUIDED, "wizard-needs-files", PLAYER_UI_ID_WIZARD_PRIMARY},
            {FLOW_DISC_UNSUPPORTED, "disc-unsupported", PLAYER_UI_ID_DISC_PRIMARY},
            {FLOW_SETTINGS, "settings", PLAYER_UI_ID_SETTINGS_RESOLUTION},
            {FLOW_SETTINGS_ONLINE, "settings-online", PLAYER_UI_ID_SETTINGS_DEVELOPER},
            {FLOW_SETTINGS_ONLINE_PLAY, "settings-online-play",
             PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_TOGGLE},
            {FLOW_SETTINGS_ONLINE_PLAY_CARD, "settings-online-play-card",
             PLAYER_UI_ID_ONLINE_PLAY_NOT_NOW},
            {FLOW_SETTINGS_ACHIEVEMENTS_CARD, "settings-achievements-card",
             PLAYER_UI_ID_ACHIEVEMENTS_NOT_NOW},
            {FLOW_SETTINGS_ACHIEVEMENTS_SIGN_IN, "settings-achievements-sign-in",
             PLAYER_UI_ID_ACHIEVEMENTS_USERNAME},
            {FLOW_SETTINGS_ONLINE_PLAY_SERVERS, "settings-online-play-servers",
             PLAYER_UI_ID_ONLINE_PLAY_SERVER_BASE},
            {FLOW_SETTINGS_NOTICES, "settings-notices", PLAYER_UI_ID_SETTINGS_BACK},
            {FLOW_SETTINGS_REMOVE, "settings-remove-tools", PLAYER_UI_ID_SETTINGS_BACK},
            {FLOW_SETTINGS_BUILD_CACHE, "settings-build-cache",
             PLAYER_UI_ID_SETTINGS_SHARE_LIBRARIES},
            {FLOW_SETTINGS_UPDATES, "settings-updates", PLAYER_UI_ID_UPDATE_DOWNLOAD},
            {FLOW_SETTINGS_UPDATE_FAILED, "settings-update-offline", PLAYER_UI_ID_UPDATE_CHECK},
            {FLOW_SETTINGS_UPDATE_NO_KEY, "settings-update-no-key", PLAYER_UI_ID_UPDATE_PAGE},
            {FLOW_SETTINGS_UPDATE_REFUSED, "settings-update-refused", PLAYER_UI_ID_UPDATE_CHECK},
            {FLOW_SETTINGS_ACCESSIBILITY, "settings-accessibility",
             PLAYER_UI_ID_SETTINGS_INTERFACE_SIZE},
            {FLOW_CONTROLLER, "controller", PLAYER_UI_ID_CONTROLLER_BUTTON(0u)},
            {FLOW_CONTROLLER_GAME, "controller-game-mapping", PLAYER_UI_ID_CONTROLLER_BUTTON(10u)},
            {FLOW_CONTROLLER_KEYS, "controller-keyboard", PLAYER_UI_ID_CONTROLLER_BUTTON(1u)},
            {FLOW_CALIBRATE_REST, "controller-calibrate-rest",
             PLAYER_UI_ID_CONTROLLER_CALIBRATION_CANCEL},
            {FLOW_CALIBRATE_EXTREMES, "controller-calibrate-range",
             PLAYER_UI_ID_CONTROLLER_CALIBRATION_PRIMARY},
            {FLOW_CALIBRATE_RESULT, "controller-calibrate-result",
             PLAYER_UI_ID_CONTROLLER_CALIBRATION_PRIMARY},
            {FLOW_DEVLOG, "developer-log", PLAYER_UI_ID_DEVELOPER_LOG_CLOSE},
            /* #2245 and #2151: the fullest Enhanced page, and with the render notice. */
            {FLOW_PAGE_TITLE_ENHANCED, "title-enhanced-full", PLAYER_UI_ID_TITLE_PRIMARY},
            {FLOW_PAGE_TITLE_RENDER, "title-render-notice", PLAYER_UI_ID_TITLE_PRIMARY},
            {FLOW_PAGE_TITLE_RENDER_EFFECTS, "title-render-effects", PLAYER_UI_ID_TITLE_PRIMARY},
            {FLOW_PAGE_TITLE_FONT_NOTE, "title-font-note", PLAYER_UI_ID_TITLE_PRIMARY},
            /* Settings > Enhanced and a game's own page at their last rows, with Texture scaling at
               4x and the Smart 2D filter on (contract 11.3.3). */
            {FLOW_SETTINGS_ACE, "settings-enhanced-texture-scaling",
             ENHANCED_TEST_CHOICE_ID(PLAYER_PART_SMART2D, 0)},
            {FLOW_SETTINGS_ACE_TITLE, "settings-enhanced-title-texture-scaling",
             ENHANCED_TEST_CHOICE_ID(PLAYER_PART_SMART2D, 0)},
            /* #2639: the Cheats panel with every row state, with the setting off, and empty. */
            {FLOW_PAGE_CHEATS, "flow-cheats", PLAYER_UI_ID_CHEATS_SWITCH},
            {FLOW_PAGE_CHEATS_OFF, "flow-cheats-off", PLAYER_UI_ID_CHEATS_SWITCH},
            {FLOW_PAGE_CHEATS_NONE, "flow-cheats-none", PLAYER_UI_ID_CHEATS_SWITCH},
            /* #3956: Build for Android, from the title page's button to the result card. */
            {FLOW_PAGE_TITLE_ANDROID, "title-build-for-android", PLAYER_UI_ID_TITLE_ANDROID},
            {FLOW_PAGE_ANDROID, "android-choose-apk", PLAYER_UI_ID_ANDROID_CHOOSE},
            {FLOW_PAGE_ANDROID_BUILDING, "android-building", PLAYER_UI_ID_ANDROID_BACK},
            {FLOW_PAGE_ANDROID_READY, "android-ready", PLAYER_UI_ID_ANDROID_OPEN_FOLDER},
            {FLOW_PAGE_ANDROID_FAILED, "android-failed", PLAYER_UI_ID_ANDROID_BUILD},
            {FLOW_PAGE_ANDROID_NDK, "android-ndk-needed", PLAYER_UI_ID_ANDROID_CHECK_AGAIN}
        };
        g_enhanced_value[PLAYER_PART_TEXSCALE] = "4x";
        g_enhanced_value[PLAYER_PART_SMART2D] = "On";
        for (size_t i = 0u; i < sizeof(flows) / sizeof(flows[0]); ++i) {
            g_flow_case = flows[i].which;
            nk_ui_focus(ui, flows[i].focus);
            if (!capture_one(&rig, flows[i].name, NULL, &title)) {
                g_flow_case = FLOW_NONE;
                g_enhanced_value[PLAYER_PART_TEXSCALE] = NULL;
                g_enhanced_value[PLAYER_PART_SMART2D] = NULL;
                goto done;
            }
        }
        g_enhanced_value[PLAYER_PART_TEXSCALE] = NULL;
        g_enhanced_value[PLAYER_PART_SMART2D] = NULL;
        /* The developer log with Clay's layout inspector on. */
        nk_ui_set_layout_debug(ui, true);
        if (!capture_one(&rig, "developer-log-inspector", NULL, &title)) {
            nk_ui_set_layout_debug(ui, false);
            g_flow_case = FLOW_NONE;
            goto done;
        }
        nk_ui_set_layout_debug(ui, false);
        g_flow_case = FLOW_NONE;
    }
    {
        char line[64];
        PlayerUiAboutModel about;
        player_ui_version_line(NK_PLAYER_VERSION, 1792713600LL, line, sizeof(line));
        memset(&about, 0, sizeof(about));
        about.version_line = line;
        about.build_commit = "0123abc";
        about.logical_width = 1280.0f;
        about.logical_height = 800.0f;
        g_about_case = &about;
        nk_ui_focus(ui, PLAYER_UI_ID_TAB_ABOUT);
        if (!capture_one(&rig, "about", NULL, NULL)) goto done;
        capture_prefs(ui, NK_UI_PROMPT_LETTERS_A_SOUTH, false);
        nk_ui_focus(ui, PLAYER_UI_ID_ABOUT_NOTICES);
        if (!capture_one(&rig, "about-controller", NULL, NULL)) goto done;
        capture_prefs(ui, NK_UI_PROMPT_KEYCAPS, false);
        g_about_case = NULL;
    }
    /* The same layouts at 150% on a 1920x1200 display, and in a small window. */
    if (!capture_scaled(directory, &text, "library-1920x1200-150pct", 1920, 1200, 1.5f,
                        k_titles, sizeof(k_titles) / sizeof(k_titles[0]), NULL,
                        PLAYER_UI_ID_LIBRARY_ITEM(0u)) ||
        !capture_scaled(directory, &text, "title-1920x1200-150pct", 1920, 1200, 1.5f,
                        k_titles, 0u, &title_fixture, PLAYER_UI_ID_TITLE_PRIMARY) ||
        !capture_scaled(directory, &text, "library-960x600", 960, 600, 1.0f,
                        k_titles, sizeof(k_titles) / sizeof(k_titles[0]), NULL,
                        PLAYER_UI_ID_LIBRARY_ITEM(0u)) ||
        !capture_scaled(directory, &text, "title-960x600", 960, 600, 1.0f,
                        k_titles, 0u, &title_fixture, PLAYER_UI_ID_TITLE_PRIMARY)) {
        goto done;
    }
    /* Text size Larger (150%) in the default window and the minimum, and Large
       (125%) in the default window. */
    if (!capture_text_size(directory, &text, 1280, 720, 150, &title_fixture) ||
        !capture_text_size(directory, &text, 960, 540, 150, &title_fixture) ||
        !capture_text_size(directory, &text, 1280, 720, 125, &title_fixture) ||
        !capture_enhanced_panel(directory, &text, 1280, 720) ||
        !capture_enhanced_panel(directory, &text, 960, 540)) {
        goto done;
    }
    {
        /* TEST THIS PC at the window sizes people start in: the 960x540
           minimum, the 1280x720 default, a 1366x705 laptop and 1920x1009. */
        static const struct { const char *name; int w; int h; } sizes[] = {
            {"960x540", 960, 540}, {"1280x720", 1280, 720},
            {"1366x705", 1366, 705}, {"1920x1009", 1920, 1009}
        };
        for (size_t i = 0u; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
            char name[64];
            (void)snprintf(name, sizeof(name), "library-demos-no-games-%s", sizes[i].name);
            if (!capture_scaled(directory, &text, name, sizes[i].w, sizes[i].h, 1.0f,
                                k_demo_only_titles,
                                sizeof(k_demo_only_titles) / sizeof(k_demo_only_titles[0]),
                                NULL, PLAYER_UI_ID_LIBRARY_ITEM(0u))) {
                goto done;
            }
            (void)snprintf(name, sizeof(name), "library-demos-with-games-%s", sizes[i].name);
            if (!capture_scaled(directory, &text, name, sizes[i].w, sizes[i].h, 1.0f,
                                k_demo_titles,
                                sizeof(k_demo_titles) / sizeof(k_demo_titles[0]),
                                NULL, PLAYER_UI_ID_LIBRARY_ITEM(2u))) {
                goto done;
            }
        }
    }
    ok = true;
done:
    if (!ok && SDL_GetError()[0] != '\0') {
        fprintf(stderr, "FAIL: screen capture failed: %s\n", SDL_GetError());
    }
    nk_ui_sdlr_destroy(backend);
    nk_ui_destroy(ui);
    nk_ui_prompt_images_free(&prompt_images);
    free(icon_art.rgba_pm);
    free(picture_art.rgba_pm);
    nk_ui_ttf_destroy(ttf);
    if (renderer != NULL) SDL_DestroyRenderer(renderer);
    if (surface != NULL) SDL_DestroySurface(surface);
    SDL_Quit();
    if (!ok) return 1;
    printf("synthetic Library and Title detail captures saved in %s\n", directory);
    return 0;
}
#else
static int capture_screens(const char *directory) {
    (void)directory;
    fputs("FAIL: --capture-dir needs a build with SDL3 and SDL3_ttf "
          "(make nk-ui-player-screens-capture)\n", stderr);
    return 1;
}
#endif

/* #1297: the title page of a game that runs now. Failing before: the package
   card said "not ready yet" under a READY pill (its text followed the primary
   action, STOP GAME), the decryption note showed on a built package, and the
   compatibility card carried a "Boots to a named boundary" chip. */
/* Launcher review B6: focus lands on the page's main action. Opening a title
   from a focused library card focuses PLAY (or BUILD PACKAGE), not the first
   control drawn (the LIBRARY tab); with that action off it lands on the next
   enabled action, still not a tab. A running build focuses nothing, so a
   stray Enter or South cannot cancel it, and a move reaches CANCEL BUILD. */
static void test_default_focus_lands_on_the_main_action(void) {
    NkUiConfig config;
    NkUi *ui;
    NkUiTextBackend text = screen_test_text_backend();
    PlayerUiLibraryModel library;
    PlayerUiTitleModel title;
    PlayerUiTitle off = k_titles[1];
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create the default-focus UI");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);
    memset(&library, 0, sizeof(library));
    library.page_size = player_ui_library_page_size(1280.0f, 800.0f, &library.columns);
    library.titles = k_titles;
    library.title_count = 3u;
    library.logical_width = 1280.0f;
    library.logical_height = 800.0f;
    nk_ui_focus(ui, PLAYER_UI_ID_LIBRARY_ITEM(0u));
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_library(ui, &library);
        (void)end_frame(ui);
    }
    CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_LIBRARY_ITEM(0u), "the first card has focus");
    memset(&title, 0, sizeof(title));
    title.title = &k_titles[0];
    title.logical_width = 1280.0f;
    title.logical_height = 800.0f;
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_title(ui, &title);
        (void)end_frame(ui);
    }
    CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_TITLE_PRIMARY,
          "opening a title focuses PLAY, not the LIBRARY tab");

    off.primary_action_enabled = false;
    title.title = &off;
    nk_ui_focus(ui, PLAYER_UI_ID_LIBRARY_ITEM(1u));
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_title(ui, &title);
        (void)end_frame(ui);
    }
    CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_TITLE_SAVES,
          "with BUILD PACKAGE off, focus lands on the next action, not a tab");

    {
        PlayerUiBuildModel build;
        NkUiEvent move;
        memset(&build, 0, sizeof(build));
        build.title_line = "Synthetic Showcase Scene (TEST00007)";
        build.stage = 2;
        build.fraction = -1.0f;
        build.message = "Compiling the translated game for this PC.";
        build.logical_width = 1280.0f;
        build.logical_height = 800.0f;
        nk_ui_focus(ui, 0u);
        for (int frame = 0; frame < 2; ++frame) {
            nk_ui_begin(ui, 0.0);
            (void)player_ui_screen_build(ui, &build);
            (void)end_frame(ui);
        }
        CHECK(nk_ui_focused(ui) != PLAYER_UI_ID_BUILD_ACTION,
              "CANCEL BUILD is never the default focus");
        memset(&move, 0, sizeof(move));
        move.type = NK_UI_EV_NAV;
        move.dir = NK_UI_DIR_DOWN;
        nk_ui_push_event(ui, &move);
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_build(ui, &build);
        (void)end_frame(ui);
        CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_BUILD_ACTION,
              "a move from no focus reaches CANCEL BUILD");
        build.built = true;
        nk_ui_focus(ui, 0u);
        for (int frame = 0; frame < 2; ++frame) {
            nk_ui_begin(ui, 0.0);
            (void)player_ui_screen_build(ui, &build);
            (void)end_frame(ui);
        }
        CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_BUILD_ACTION,
              "a finished build focuses BACK TO LIBRARY");
    }
    nk_ui_destroy(ui);
}

/* The owner: STOP GAME once. While the no-new-frames card is up, its STOP
   GAME is the only one; the primary row drops its own. */
static void test_stalled_game_offers_stop_once(void) {
    static char dump[CASE_DUMP_CAP];
    NkUiConfig config;
    NkUi *ui;
    NkUiTextBackend text = screen_test_text_backend();
    PlayerUiTitle running = k_titles[0];
    PlayerUiTitleModel model;
    size_t stops = 0u;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create the stalled-game title UI");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);
    running.library_status = "Running";
    running.package_state = PLAYER_UI_PACKAGE_RUNNING;
    running.primary_action_label = "STOP GAME";
    running.primary_action = PLAYER_UI_PRIMARY_STOP_GAME;
    memset(&model, 0, sizeof(model));
    model.title = &running;
    model.stalled_game_notice_visible = true;
    model.logical_width = 1280.0f;
    model.logical_height = 800.0f;
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_title(ui, &model);
        (void)end_frame(ui);
    }
    (void)dump_frame(ui, dump, sizeof(dump));
    for (const char *at = strstr(dump, "STOP GAME"); at != NULL; at = strstr(at + 1, "STOP GAME")) {
        ++stops;
    }
    CHECK(stops == 1u, "a stalled game's page offers STOP GAME once");
    CHECK(strstr(dump, "KEEP WAITING") != NULL, "the stall card keeps Keep waiting");
    CHECK(strstr(dump, "hasn't drawn anything new") != NULL, "a no-new-frames card says so");
    /* #308: frames keep coming but show nothing: the same card, worded for a black screen. */
    model.stalled_game_dark_picture = true;
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_title(ui, &model);
        (void)end_frame(ui);
    }
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "only a black screen") != NULL, "a dark-picture card names the black screen");
    CHECK(strstr(dump, "hasn't drawn anything new") == NULL, "a dark-picture card drops the no-frames text");
    CHECK(strstr(dump, "KEEP WAITING") != NULL, "the dark-picture card keeps Keep waiting");
    model.stalled_game_dark_picture = false;
    model.startup_stop = "PGD_SETUP_UNAVAILABLE";
    model.host = NK_HOST_ANDROID;
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_title(ui, &model);
        (void)end_frame(ui);
    }
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "PGD_SETUP_UNAVAILABLE") && strstr(dump, "DETAILS"),
          "a named startup stop puts the code under Details");
    CHECK(strstr(dump, "QUIT TO LIBRARY") && !strstr(dump, "KEEP WAITING") &&
          !strstr(dump, "STOP GAME"), "only Quit to library ends a named startup stop");
    CHECK(activate_title_button(PLAYER_UI_ID_TITLE_STALL_STOP_GAME, &model).kind ==
              PLAYER_UI_ACTION_STALL_STOP_GAME, "Quit to library reaches the notice action");
    nk_ui_destroy(ui);
}

/* The ENHANCEMENTS card (docs/ENHANCEMENT_CONTRACT.md section 9): only for a
   title with an enhancement package, never the default focus, reached from PLAY
   by the pad, and its switch reports the toggle only while it may change. */
static void test_title_enhancement_card(void) {
    static char dump[CASE_DUMP_CAP];
    NkUiConfig config;
    NkUi *ui;
    NkUiTextBackend text = screen_test_text_backend();
    PlayerUiTitle title = k_titles[0];
    PlayerUiTitleModel model;
    PlayerUiAction result;
    bool reached = false;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create the enhancement-card UI");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);
    memset(&model, 0, sizeof(model));
    model.title = &title;
    model.logical_width = 1280.0f;
    model.logical_height = 800.0f;

    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_title(ui, &model);
    CHECK(end_frame(ui) != NULL, "draw a title without an enhancement package");
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "60 FPS") == NULL && strstr(dump, "original game as released") == NULL,
          "a title without an enhancement package has no enhancement card");

    title.enhancement_shown = true;
    title.enhancement_enabled = true;
    nk_ui_focus(ui, 0u);
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_title(ui, &model);
        (void)end_frame(ui);
    }
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "60 FPS game logic: Off") != NULL ||
              strstr(dump, "60 FPS GAME LOGIC: OFF") != NULL,
          "the card's switch says 60 FPS game logic is off");
    /* The sentence wraps; its lines are dumped one by one. */
    CHECK(strstr(dump, "improvement made for this game") != NULL &&
              strstr(dump, "Off plays the original") != NULL,
          "the card says it is Ace's improvement for this game and that off is the original");
    CHECK(strstr(dump, "Experimental") != NULL || strstr(dump, "EXPERIMENTAL") != NULL,
          "the card is tagged experimental unless its package is released");
    CHECK(strstr(dump, "Optional") == NULL && strstr(dump, "OPTIONAL") == NULL,
          "an experimental package's card is not tagged optional");
    CHECK(strstr(dump, "Turn it off to play the original game.") == NULL,
          "a usable package has no problem line");
    /* A package that declares "experimental": false (ENHANCEMENT_CONTRACT.md section 9.10). */
    title.enhancement_released = true;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_title(ui, &model);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "Optional") != NULL || strstr(dump, "OPTIONAL") != NULL,
          "a released package's card is tagged optional");
    CHECK(strstr(dump, "Experimental") == NULL && strstr(dump, "EXPERIMENTAL") == NULL,
          "a released package's card is not tagged experimental");
    title.enhancement_released = false;
    CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_TITLE_PRIMARY,
          "PLAY, not the enhancement switch, is the title's default focus");
    for (int move = 0; move < 6 && !reached; ++move) {
        push_nav(ui, NK_UI_DIR_DOWN);
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_title(ui, &model);
        (void)end_frame(ui);
        reached = nk_ui_focused(ui) == PLAYER_UI_ID_TITLE_60FPS;
    }
    CHECK(reached, "the pad reaches the 60 FPS switch from PLAY");
    result = activate_title_button(PLAYER_UI_ID_TITLE_60FPS, &model);
    CHECK(result.kind == PLAYER_UI_ACTION_TOGGLE_60FPS,
          "the 60 FPS switch reports the toggle");

    title.enhancement_enabled = false;
    result = activate_title_button(PLAYER_UI_ID_TITLE_60FPS, &model);
    CHECK(result.kind != PLAYER_UI_ACTION_TOGGLE_60FPS,
          "a disabled 60 FPS switch reports nothing");

    title.enhancement_on = true;
    title.enhancement_problem = "Its enhancement package is missing.";
    title.primary_action_label = "ENHANCEMENT UNAVAILABLE";
    title.primary_action_enabled = false;
    title.primary_action = PLAYER_UI_PRIMARY_NONE;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_title(ui, &model);
    check_switch(end_frame(ui), PLAYER_UI_ID_TITLE_60FPS, true, true, 1.0f);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "Its enhancement package is missing. Turn it off") != NULL,
          "a saved switch without its package says why and how to get the original game");
    nk_ui_destroy(ui);
}

static void test_title_with_a_running_game(void) {
    static char dump[CASE_DUMP_CAP];
    NkUiConfig config;
    NkUi *ui;
    NkUiTextBackend text = screen_test_text_backend();
    PlayerUiTitle running = k_titles[0];
    PlayerUiTitleModel model;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create the running-game title UI");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);
    running.library_status = "Running";
    running.package_state = PLAYER_UI_PACKAGE_RUNNING;
    running.primary_action_label = "STOP GAME";
    running.primary_action = PLAYER_UI_PRIMARY_STOP_GAME;
    running.input_note =
        "Nakagawa decrypts this game's program from your own disc, on this PC.";
    running.compatibility_expect = "Plays full matches and Story Mode.";
    running.compatibility_known_issues =
        "Known issues: low frame rate, sound drops out, and movies show black.";
    running.compatibility_category = NULL;
    running.compatibility_tier = PLAYER_UI_TIER_PLAYABLE;
    memset(&model, 0, sizeof(model));
    model.title = &running;
    model.logical_width = 1280.0f;
    model.logical_height = 800.0f;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_title(ui, &model);
    CHECK(end_frame(ui) != NULL, "draw the running-game title");
    (void)dump_frame(ui, dump, sizeof(dump));
    {
        /* The owner: "Running" once on the page. The header badge says it; the
           package card says the package is ready and in use. */
        size_t running = 0u;
        for (const char *at = strstr(dump, "RUNNING"); at != NULL; at = strstr(at + 1, "RUNNING")) {
            ++running;
        }
        CHECK(running == 1u, "a running game's title page says RUNNING once");
    }
    CHECK(strstr(dump, "Built, in use by the running game.") != NULL,
          "the package card says the game runs now");
    CHECK(strstr(dump, "not ready yet") == NULL,
          "a running game's ready package is never called not ready");
    CHECK(strstr(dump, "Starting Synthetic") == NULL,
          "a game whose window is up has no starting card");
    CHECK(strstr(dump, "decrypts this game's program") == NULL,
          "the decryption note stays off a running game's built package");
    CHECK(strstr(dump, "Plays full matches and Story Mode.") != NULL &&
              strstr(dump, "Known issues: low frame rate") != NULL,
          "the compatibility card says what to expect and the known issues");
    CHECK(strstr(dump, "PLAYABLE") != NULL || strstr(dump, "Playable") != NULL,
          "the compatibility card carries the player tier chip");
    CHECK(strstr(dump, "named boundary") == NULL && strstr(dump, "NAMED BOUNDARY") == NULL &&
              strstr(dump, "COMPATIBILITY.md") == NULL,
          "the compatibility card names no docs category outside the developer view");
    /* #1289: a neutral no-frame observation stays actionable while the game
       process remains alive; choosing either button returns its real action. */
    model.stalled_game_notice_visible = true;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_title(ui, &model);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "The game hasn't drawn anything new for 30 seconds. It may be stuck.") != NULL,
          "the running title displays the no-frame notice");
    CHECK(strstr(dump, "KEEP WAITING") != NULL && strstr(dump, "STOP GAME") != NULL,
          "the running title offers both no-frame choices");
    PlayerUiAction keep_waiting = activate_title_button(
        PLAYER_UI_ID_TITLE_STALL_KEEP_WAITING, &model);
    CHECK(keep_waiting.kind == PLAYER_UI_ACTION_STALL_KEEP_WAITING,
          "Keep waiting returns the live-session action");
    PlayerUiAction stop_game = activate_title_button(
        PLAYER_UI_ID_TITLE_STALL_STOP_GAME, &model);
    CHECK(stop_game.kind == PLAYER_UI_ACTION_STALL_STOP_GAME,
          "Stop game returns the stop-session action");
    model.stalled_game_notice_visible = false;
    running.compatibility_tier = PLAYER_UI_TIER_NONE;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_title(ui, &model);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "PLAYABLE") == NULL && strstr(dump, "Playable") == NULL,
          "a title with no tier draws no tier chip");
    running.compatibility_tier = PLAYER_UI_TIER_PLAYABLE;
    /* The same game while its window is not up yet, then with its package
       missing: the note comes back only where decrypted files are needed. */
    running.package_state = PLAYER_UI_PACKAGE_STARTING;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_title(ui, &model);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "Starting the game. Its window opens when it is ready.") != NULL &&
              strstr(dump, "decrypts this game's program") == NULL,
          "a starting game gets the starting card and no decryption note");
    /* The showcase walkthrough: the first start waited 7 to 9 s with only a
       chip and that line. The main column names the game being started. */
    CHECK(strstr(dump, "Starting Synthetic Showcase Scene\xE2\x80\xA6") != NULL &&
              strstr(dump, "The first start can take several seconds.") != NULL,
          "a starting game gets a card naming it");
    running.package_state = PLAYER_UI_PACKAGE_MISSING;
    running.library_status = "Needs setup";
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_title(ui, &model);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "not ready yet") != NULL && strstr(dump, "decrypts this game's program") != NULL,
          "a missing package keeps its text and the decryption note");
    running.compatibility_category = "Boots to a named boundary";
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_title(ui, &model);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "Developer view: \\\"Boots to a named boundary\\\"") != NULL ||
              strstr(dump, "Developer view: \"Boots to a named boundary\"") != NULL,
          "the developer view still names the category");
    nk_ui_destroy(ui);
}

static PlayerUiAction activate_remove_button(NkUiId id, const PlayerUiRemoveModel *model) {
    NkUiConfig config;
    NkUiEvent activate;
    NkUi *ui;
    PlayerUiAction result = {PLAYER_UI_ACTION_NONE, PLAYER_UI_PRIMARY_NONE, 0u, -1};
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    ui = screen_ui_create(&config);
    if (ui == NULL) return result;
    set_test_viewport(ui, 1280, 800);
    nk_ui_focus(ui, id);
    memset(&activate, 0, sizeof(activate));
    activate.type = NK_UI_EV_ACTIVATE;
    activate.down = true;
    nk_ui_push_event(ui, &activate);
    nk_ui_begin(ui, 0.0);
    result = player_ui_screen_remove(ui, model);
    (void)end_frame(ui);
    nk_ui_destroy(ui);
    return result;
}

/* The quoted text of the dump's first run that starts with `start`, copied into out. */
static bool dump_quoted_run(const char *dump, const char *start, char *out, size_t cap) {
    char needle[96];
    const char *at;
    const char *end;
    (void)snprintf(needle, sizeof(needle), "\"%s", start);
    at = strstr(dump, needle);
    if (at == NULL) return false;
    ++at;
    end = strstr(at, "\"\n");
    if (end == NULL || (size_t)(end - at) >= cap) return false;
    memcpy(out, at, (size_t)(end - at));
    out[end - at] = '\0';
    return true;
}

static bool utf8_whole(const char *text) {
    const unsigned char *p = (const unsigned char *)text;
    while (*p != 0u) {
        size_t follow = *p < 0x80u ? 0u : (*p & 0xE0u) == 0xC0u ? 1u
                      : (*p & 0xF0u) == 0xE0u ? 2u : (*p & 0xF8u) == 0xF0u ? 3u : 4u;
        if (follow == 4u) return false;
        ++p;
        for (size_t i = 0u; i < follow; ++i, ++p) {
            if ((*p & 0xC0u) != 0x80u) return false;
        }
    }
    return true;
}

/* One setting row drawn alone in a box `width` px across; returns its dump. */
static void draw_setting_row(NkUi *ui, const char *name, const char *value, float width,
                             char *dump, size_t cap) {
    NkUiLayout box = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(width), sizing_fit(), 0.0f);
    nk_ui_begin(ui, 0.0);
    if (nk_ui_begin_container(ui, 0x7E000100u, &box, NULL)) {
        (void)scr_wizard_value(ui, PLAYER_UI_ID_SETTINGS_TEXPACK_CHOOSE, 0x7E000110u, name,
                               value, "Chooses the folder.", true, width, NULL);
        nk_ui_end_container(ui);
    }
    (void)nk_ui_end(ui);
    (void)nk_ui_dump(ui, dump, cap);
}

/* Audit F-3b26bca1: a setting button's "name: value" was formatted into 48 bytes, so a
   texture pack's folder and count were cut short with no ellipsis, a cut could split a
   character, and the column was measured on the cut text. Failing-before: the first
   two checks read "... 1520 T" and a lone 0xC2. */
static void test_setting_label_holds_a_long_value(void) {
    static char dump[CASE_DUMP_CAP];
    char shown[512];
    char value[200];
    NkUiConfig config;
    NkUi *ui;
    NkUiTextBackend text = screen_test_text_backend();
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create the setting row UI");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);
    draw_setting_row(ui, "Texture pack folder", "HotShotsTennisHD \xC2\xB7 1520 textures",
                     1000.0f, dump, sizeof(dump));
    CHECK(strstr(dump, "\"TEXTURE PACK FOLDER: HOTSHOTSTENNISHD \xC2\xB7 1520 TEXTURES\"") !=
              NULL,
          "a pack's folder and count show whole");
    draw_setting_row(ui, "Texture pack folder", "ABCDEFGHIJKLMNOPQRSTUVWX \xC2\xB7 3 textures",
                     1000.0f, dump, sizeof(dump));
    CHECK(strstr(dump, "\"TEXTURE PACK FOLDER: ABCDEFGHIJKLMNOPQRSTUVWX \xC2\xB7 3 TEXTURES\"") !=
              NULL,
          "a 24-byte folder name keeps its middle dot whole");
    /* A folder name far wider than its row ends in an ellipsis on a whole character, and
       the button fits the row. */
    value[0] = '\0';
    for (int i = 0; i < 20; ++i) (void)strcat(value, "\xE3\x83\x97\xE3\x83\xAC ");
    (void)strcat(value, "\xC2\xB7 9 textures");
    draw_setting_row(ui, "Texture pack folder", value, 400.0f, dump, sizeof(dump));
    CHECK(dump_quoted_run(dump, "TEXTURE PACK FOLDER: ", shown, sizeof(shown)) &&
              utf8_whole(shown) && strlen(shown) >= 3u &&
              strcmp(shown + strlen(shown) - 3u, "\xE2\x80\xA6") == 0,
          "a label wider than its row ends in an ellipsis on a whole character");
    nk_ui_begin(ui, 0.0);
    CHECK(nk_ui_button_width(ui, shown, 0u) <= 400.0f, "and its button fits the row");
    (void)nk_ui_end(ui);
    nk_ui_destroy(ui);
}

/* #1304: Remove from library sits on a disc's title page, never a showcase
   demo's, and asks first: the dialog lists what Nakagawa built with sizes,
   warns that disc images can be deleted, and keeps the saves unless their box is ticked. */
static void test_remove_from_library(void) {
    static char dump[CASE_DUMP_CAP];
    static const char disc_warning[] = "Removing this game can delete disc images. "
                                       "Back up any image you want to keep before removing the game.";
    static const PlayerUiRemoveItem items[] = {
        {"Built package", 3u * 1024u * 1024u}, {"Build cache", 512u * 1024u},
        {"Disc files Nakagawa copied", 40u * 1024u * 1024u}
    };
    NkUiConfig config;
    NkUi *ui;
    NkUiTextBackend text = screen_test_text_backend();
    PlayerUiTitleModel title;
    PlayerUiRemoveModel remove;
    PlayerUiAction action;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create the remove-from-library UI");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);
    memset(&title, 0, sizeof(title));
    title.title = &k_titles[3];
    title.title_index = 3u;
    title.logical_width = 1280.0f;
    title.logical_height = 800.0f;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_title(ui, &title);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "REMOVE FROM LIBRARY") != NULL, "a disc's title page offers removal");
    action = activate_title_button(PLAYER_UI_ID_TITLE_REMOVE, &title);
    CHECK(action.kind == PLAYER_UI_ACTION_REMOVE_TITLE && action.title_index == 3u,
          "Remove from library asks for the dialog for that title");
    title.title = &k_titles[0];
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_title(ui, &title);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "REMOVE FROM LIBRARY") == NULL,
          "a showcase demo's title page offers no removal");

    memset(&remove, 0, sizeof(remove));
    remove.title = "Synthetic Untested Fixture";
    remove.disc_id = "TEST00005";
    remove.title_index = 3u;
    remove.items = items;
    remove.item_count = sizeof(items) / sizeof(items[0]);
    remove.has_saves = true;
    remove.saves_bytes = 2048u;
    remove.has_disc_copy = true;
    remove.disc_copy_bytes = 5u * 1024u * 1024u;
    remove.logical_width = 1280.0f;
    remove.logical_height = 800.0f;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_remove(ui, &remove);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "Remove Synthetic Untested Fixture?") != NULL,
          "the dialog names the game");
    CHECK(strstr(dump, "Built package") != NULL && strstr(dump, "3.0 MB") != NULL &&
              strstr(dump, "Build cache") != NULL && strstr(dump, "512.0 KB") != NULL &&
              strstr(dump, "Disc files Nakagawa copied") != NULL &&
              strstr(dump, "40.0 MB") != NULL,
          "the dialog lists each item with its size");
    CHECK(strstr(dump, "LISTED FILE SIZE: 43.5 MB") != NULL, "the dialog totals the files listed");
    CHECK(dump_says(dump, disc_warning),
          "the dialog warns to back up disc images before removing the game");
    CHECK(strstr(dump, "Your saves stay.") != NULL &&
              !dump_says(dump, "backs up saves before deleting them") &&
              !dump_says(dump, "will be deleted too"),
          "the saves box starts unticked and the saves stay");
    action = activate_remove_button(PLAYER_UI_ID_REMOVE_CONFIRM, &remove);
    CHECK(action.kind == PLAYER_UI_ACTION_REMOVE_CONFIRM && action.title_index == 3u &&
              action.primary == PLAYER_UI_PRIMARY_NONE,
          "Remove without the box keeps the saves");
    action = activate_remove_button(PLAYER_UI_ID_REMOVE_SAVES, &remove);
    CHECK(action.kind == PLAYER_UI_ACTION_REMOVE_TOGGLE_SAVES, "the saves box toggles");
    /* #2003: the decrypted files and disc copy have their own box, also unticked. */
    /* Button labels draw in capitals; each wrapped line is its own text run. */
    CHECK(strstr(dump, "ALSO DELETE THE DECRYPTED FILES AND DISC COPY") != NULL &&
              strstr(dump, "5.0 MB") != NULL && strstr(dump, "They stay") != NULL,
          "the disc copy box starts unticked with its size and says the files stay");
    action = activate_remove_button(PLAYER_UI_ID_REMOVE_DISC_COPY, &remove);
    CHECK(action.kind == PLAYER_UI_ACTION_REMOVE_TOGGLE_DISC_COPY && action.title_index == 3u,
          "the disc copy box toggles");
    action = activate_remove_button(PLAYER_UI_ID_REMOVE_CANCEL, &remove);
    CHECK(action.kind == PLAYER_UI_ACTION_BACK, "Cancel leaves the dialog");
    remove.delete_saves = true;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_remove(ui, &remove);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(dump_says(dump, "Nakagawa backs up saves before deleting them. "
                         "Shared saves and saves it cannot match to this game can stay."),
          "a ticked saves box explains the backup and which saves can stay");
    action = activate_remove_button(PLAYER_UI_ID_REMOVE_CONFIRM, &remove);
    CHECK(action.kind == PLAYER_UI_ACTION_REMOVE_CONFIRM &&
              (unsigned)action.primary == PLAYER_UI_REMOVE_ALSO_SAVES,
          "Remove with the box ticked deletes the saves");
    remove.delete_saves = false;
    remove.delete_disc_copy = true;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_remove(ui, &remove);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "This can remove the copied disc and decrypted files,") != NULL &&
              strstr(dump, "including files you added.") != NULL,
          "a ticked disc copy box warns about manually added files too");
    CHECK(dump_says(dump, disc_warning),
          "the disc-image backup warning still shows with the disc copy box ticked");
    /* Audit F-7ec512c1: the ticked disc copy (5.0 MB) is freed too, so the total counts
       it. Failing-before: the total stayed at the built files' 43.5 MB. */
    CHECK(strstr(dump, "LISTED FILE SIZE: 48.5 MB") != NULL &&
              strstr(dump, "LISTED FILE SIZE: 43.5 MB") == NULL,
          "the total counts the ticked disc copy");
    remove.item_count = 0u;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_remove(ui, &remove);
    (void)nk_ui_end(ui);
    (void)nk_ui_dump(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "LISTED FILE SIZE: 5.0 MB") != NULL,
          "with nothing built, the listed size still includes the selected disc copy");
    remove.item_count = sizeof(items) / sizeof(items[0]);
    action = activate_remove_button(PLAYER_UI_ID_REMOVE_CONFIRM, &remove);
    CHECK(action.kind == PLAYER_UI_ACTION_REMOVE_CONFIRM &&
              (unsigned)action.primary == PLAYER_UI_REMOVE_ALSO_DISC_COPY,
          "Remove with the disc copy box ticked deletes the disc copy, not the saves");
    remove.delete_saves = true;
    action = activate_remove_button(PLAYER_UI_ID_REMOVE_CONFIRM, &remove);
    CHECK(action.kind == PLAYER_UI_ACTION_REMOVE_CONFIRM &&
              (unsigned)action.primary ==
                  (PLAYER_UI_REMOVE_ALSO_SAVES | PLAYER_UI_REMOVE_ALSO_DISC_COPY),
          "both boxes ticked delete both");
    remove.files_shared = true;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_remove(ui, &remove);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "DISC COPY") == NULL, "files another image uses offer no disc copy box");
    remove.files_shared = false;
    remove.has_disc_copy = false;
    remove.delete_disc_copy = false;
    remove.item_count = 0u;
    remove.has_saves = false;
    remove.delete_saves = false;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_remove(ui, &remove);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "no built files listed for removal.") != NULL &&
              strstr(dump, "No saves are listed for removal.") != NULL &&
              dump_says(dump, disc_warning),
          "a game with nothing listed says so and keeps the disc-image warning");
    remove.imported_discs[0] = "first.iso";
    remove.imported_discs[1] = "second.iso";
    remove.item_count = sizeof(items) / sizeof(items[0]);
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_remove(ui, &remove);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "Imported disc copy to delete: first.iso") != NULL &&
              strstr(dump, "Imported disc copy to delete: second.iso") != NULL &&
              dump_says(dump, disc_warning),
          "each imported disc copy Remove deletes is named, beside the disc-image warning");
    CHECK(strstr(dump, "Built package") != NULL && strstr(dump, "3.0 MB") != NULL &&
              strstr(dump, "Build cache") != NULL && strstr(dump, "512.0 KB") != NULL,
          "the built files and their sizes still show beside the imported disc copies");
    {
        /* The longest name setup_staging accepts, with no spaces in the stem. */
        char name[243 + 1], shown[320];
        const NkUiId row = FLOW_ID_ITEMS + 0x41u;
        const NkUiDrawList *draw;
        NkUiRect card, lines;
        bool clipped;
        memset(name, 'W', sizeof(name) - sizeof(".iso"));
        memcpy(name + sizeof(name) - sizeof(".iso"), ".iso", sizeof(".iso"));
        remove.imported_discs[1] = name;
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_remove(ui, &remove);
        draw = end_frame(ui);
        CHECK(draw_text_of(draw, row, shown, sizeof(shown)) && strstr(shown, name) != NULL,
              "Remove shows the entire imported disc name including its extension");
        CHECK(nk_ui_element_rect(ui, FLOW_ID_CARD, &card) &&
                  drawn_text_rect(ui, draw, 1280, row, &lines, &clipped) && !clipped &&
                  lines.x >= card.x + NK_UI_DIALOG_PAD_LEFT - 0.5f &&
                  lines.x + lines.w <= card.x + card.w - NK_UI_DIALOG_PAD_RIGHT + 0.5f,
              "Remove wraps the longest imported disc name inside the card padding");
    }
    nk_ui_destroy(ui);
}

/* Whether the dump has a step chip naming `step` ("5  READY" or a check mark
   then "READY"), as opposed to a text that is the word alone, such as a check's
   "READY" status. */
static bool dump_has_step_chip(const char *dump, const char *step) {
    char needle[32];
    (void)snprintf(needle, sizeof(needle), "%s\"", step);
    for (const char *at = strstr(dump, needle); at != NULL; at = strstr(at + 1, needle)) {
        if (at > dump && at[-1] != '"') return true;
    }
    return false;
}

/* The walkthrough: the wizard's chips promised Fonts and Ready steps that a
   first run never shows (copying the files ends on the library card). Every
   step a first run shows names only the steps on that route. */
static void test_wizard_steps_match_the_route(void) {
    static char dump[CASE_DUMP_CAP];
    static const FlowCase route[] = {FLOW_WIZ_WELCOME, FLOW_WIZ_OPTIONS, FLOW_WIZ_CHOOSE,
                                     FLOW_WIZ_VERIFY, FLOW_WIZ_COPYING};
    for (size_t i = 0u; i < sizeof(route) / sizeof(route[0]); ++i) {
        CHECK(dump_flow_case(route[i], dump, sizeof(dump)), "lay out a wizard step");
        CHECK(!dump_has_step_chip(dump, "FONTS") && !dump_has_step_chip(dump, "READY"),
              "no Fonts or Ready chip promises a step the first run never shows");
        CHECK(strstr(dump, "WELCOME\"") != NULL && strstr(dump, "OPTIONS\"") != NULL &&
                  strstr(dump, "GAME\"") != NULL && strstr(dump, "VERIFY\"") != NULL,
              "the chips name Welcome, Options, Game and Verify");
    }
    CHECK(dump_flow_case(FLOW_WIZ_WELCOME, dump, sizeof(dump)) &&
              strstr(dump, "\"4  VERIFY\"") != NULL,
          "Verify is the last of four steps");
}

/* The walkthrough: lines that report something that worked, or nothing at
   all, were drawn in the warning colour. Only a warning is amber. */
static void test_outcome_lines_take_their_colour(void) {
    static char dump[CASE_DUMP_CAP];
    char expect[96];
    const NkUiTheme *theme = nk_ui_theme_n1();
    (void)snprintf(expect, sizeof(expect), "%08X \"Imported 3 fonts", (unsigned)theme->ready);
    CHECK(dump_flow_case(FLOW_SETTINGS_FONTS, dump, sizeof(dump)) && strstr(dump, expect) != NULL,
          "a font import that worked reads in the ready colour");
    (void)snprintf(expect, sizeof(expect), "%08X \"To get your PSP's own fonts",
                   (unsigned)theme->muted);
    CHECK(dump_flow_case(FLOW_WIZ_FONTS, dump, sizeof(dump)) && strstr(dump, expect) != NULL,
          "the Fonts step's hint, before any import, is muted");
    (void)snprintf(expect, sizeof(expect), "%08X \"Choose a disc image below",
                   (unsigned)theme->muted);
    CHECK(dump_flow_case(FLOW_WIZ_CHOOSE, dump, sizeof(dump)) && strstr(dump, expect) != NULL,
          "the Game step with nothing chosen yet shows the muted hint");
}

static PlayerUiAction activate_saves_button(NkUiId id, const PlayerUiSavesModel *model) {
    NkUiConfig config;
    NkUiEvent activate;
    NkUi *ui;
    PlayerUiAction result = {PLAYER_UI_ACTION_NONE, PLAYER_UI_PRIMARY_NONE, 0u, -1};
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    ui = screen_ui_create(&config);
    if (ui == NULL) return result;
    set_test_viewport(ui, 1280, 800);
    nk_ui_focus(ui, id);
    memset(&activate, 0, sizeof(activate));
    activate.type = NK_UI_EV_ACTIVATE;
    activate.down = true;
    nk_ui_push_event(ui, &activate);
    nk_ui_begin(ui, 0.0);
    result = player_ui_screen_saves(ui, model);
    (void)end_frame(ui);
    nk_ui_destroy(ui);
    return result;
}

static unsigned saves_op(PlayerUiAction action) {
    return action.kind == PLAYER_UI_ACTION_SAVES ? (unsigned)action.primary : 0u;
}

/* #4414: the app-private Android folder has no file manager action. Check
   the rendered row and controller navigation with and without a save. */
static void check_saves_folder(NkUi *ui, PlayerUiSavesModel saves) {
    static char dump[CASE_DUMP_CAP];
    const NkHostKind hosts[] = {NK_HOST_WINDOWS, NK_HOST_LINUX, NK_HOST_ANDROID};
    for (size_t i = 0; i < sizeof(hosts) / sizeof(hosts[0]); ++i) {
        saves.host = hosts[i];
        bool android = saves.host == NK_HOST_ANDROID;
        nk_ui_focus(ui, PLAYER_UI_ID_SAVES_ADD);
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_saves(ui, &saves);
        (void)end_frame(ui);
        (void)dump_frame(ui, dump, sizeof(dump));
        CHECK(dump_says(dump, saves.has_saves ? "Backups are copies on this device."
                                               : NK_UI_EN_REMOVE_SAVES_EMPTY),
              "Saves describes local backups only when there are saves");
        CHECK((strstr(dump, "OPEN SAVE FOLDER") != NULL) == !android,
              "only desktop Saves cards show Open save folder");
        push_nav(ui, NK_UI_DIR_RIGHT);
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_saves(ui, &saves);
        (void)end_frame(ui);
        CHECK(nk_ui_focused(ui) == (android ? PLAYER_UI_ID_SAVES_BACK
                                            : PLAYER_UI_ID_SAVES_OPEN_FOLDER),
              "Right from Add goes straight to Back on Android and to the folder on desktop");
        PlayerUiAction open = activate_saves_button(PLAYER_UI_ID_SAVES_OPEN_FOLDER, &saves);
        CHECK((saves_op(open) == PLAYER_UI_SAVES_OPEN_FOLDER) == !android,
              "only desktop Saves cards can request a file manager");
    }
}

/* #1883: the Saves dialog's controls say what they ask for, Restore and a
   replacing Add ask first, and a running game keeps every change off. */
static void test_saves_dialog(void) {
    static char dump[CASE_DUMP_CAP];
    static const PlayerUiSavesRow rows[] = {
        {"2026-11-04 14:05:01", "Backed up, 120 KB"},
        {"2026-11-04 13:58:44", "Before a restore, 118 KB"}
    };
    NkUiConfig config;
    NkUi *ui;
    NkUiTextBackend text = screen_test_text_backend();
    PlayerUiSavesModel saves;
    PlayerUiAction action;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create the Saves UI");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);
    memset(&saves, 0, sizeof(saves));
    saves.title = "Synthetic Untested Fixture";
    saves.title_index = 2u;
    saves.has_saves = true;
    saves.saves_bytes = 2048u;
    saves.rows = rows;
    saves.row_count = 2u;
    saves.total = 2u;
    saves.logical_width = 1280.0f;
    saves.logical_height = 800.0f;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_saves(ui, &saves);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "Synthetic Untested Fixture") != NULL &&
              strstr(dump, "BACK UP SAVES") != NULL && strstr(dump, "ADD A SAVE") != NULL &&
              strstr(dump, "OPEN SAVE FOLDER") != NULL,
          "the dialog names the game and offers back up, add and the folder");
    CHECK(strstr(dump, "BACKUPS 1-2 OF 2, NEWEST FIRST") != NULL &&
              strstr(dump, "2026-11-04 14:05:01") != NULL &&
              strstr(dump, "Before a restore, 118 KB") != NULL,
          "the dialog lists the backups newest first with what made them");
    /* Quoted: OPEN SAVE FOLDER holds the letters OLDER too. */
    CHECK(strstr(dump, "\"OLDER\"") == NULL && strstr(dump, "\"NEWER\"") == NULL,
          "one page of backups offers no Newer or Older");
    action = activate_saves_button(PLAYER_UI_ID_SAVES_BACK_UP, &saves);
    CHECK(saves_op(action) == PLAYER_UI_SAVES_BACK_UP && action.title_index == 2u,
          "Back up saves asks for a backup of this title");
    action = activate_saves_button(PLAYER_UI_ID_SAVES_ADD, &saves);
    CHECK(saves_op(action) == PLAYER_UI_SAVES_ADD, "Add a save asks for the folder picker");
    action = activate_saves_button(PLAYER_UI_ID_SAVES_OPEN_FOLDER, &saves);
    CHECK(saves_op(action) == PLAYER_UI_SAVES_OPEN_FOLDER,
          "Open save folder is still one button away");
    action = activate_saves_button((NkUiId)(PLAYER_UI_ID_SAVES_RESTORE_BASE + 1u), &saves);
    CHECK(saves_op(action) == PLAYER_UI_SAVES_RESTORE_BASE + 1u,
          "a row's Restore names its row (and only asks)");
    action = activate_saves_button(PLAYER_UI_ID_SAVES_BACK, &saves);
    CHECK(action.kind == PLAYER_UI_ACTION_BACK, "Back leaves the dialog");
    check_saves_folder(ui, saves);
    saves.total = 9u;
    saves.first_row = 4u;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_saves(ui, &saves);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "BACKUPS 5-6 OF 9, NEWEST FIRST") != NULL &&
              strstr(dump, "\"NEWER\"") != NULL && strstr(dump, "\"OLDER\"") != NULL,
          "a middle page counts its backups and turns both ways");
    action = activate_saves_button(PLAYER_UI_ID_SAVES_OLDER, &saves);
    CHECK(saves_op(action) == PLAYER_UI_SAVES_OLDER, "Older turns the page");
    action = activate_saves_button(PLAYER_UI_ID_SAVES_NEWER, &saves);
    CHECK(saves_op(action) == PLAYER_UI_SAVES_NEWER, "Newer turns the page back");
    /* Audit F-c070bc9e: 80 backups, the newest 64 listed. The page of 63-64 is the last
       the pages reach, so it offers Newer and no Older that could not turn. */
    saves.total = 80u;
    saves.listed = 64u;
    saves.first_row = 62u;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_saves(ui, &saves);
    (void)nk_ui_end(ui);
    (void)nk_ui_dump(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "BACKUPS 63-64 OF 80, NEWEST FIRST; THE NEWEST 64 ARE LISTED") != NULL &&
              strstr(dump, "\"NEWER\"") != NULL && strstr(dump, "\"OLDER\"") == NULL,
          "the last listed page counts every backup, says how many are listed, and has no Older");
    saves.first_row = 56u;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_saves(ui, &saves);
    (void)nk_ui_end(ui);
    (void)nk_ui_dump(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "\"OLDER\"") != NULL, "a page before the last listed one still has Older");
    saves.listed = 0u;
    saves.total = 2u;
    saves.first_row = 0u;
    saves.ask = PLAYER_UI_SAVES_ASK_RESTORE;
    saves.ask_row = 1u;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_saves(ui, &saves);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "Restore the backup from 2026-11-04 13:58:44?") != NULL &&
              dump_says(dump, "Nakagawa backs up this game's current saves before restoring. "
                              "On the shared Memory Stick, it skips existing saves that another game uses.") &&
              strstr(dump, "BACK UP SAVES") == NULL,
          "Restore asks first, explains backup before restore and the shared-save skip, and holds the card");
    action = activate_saves_button(PLAYER_UI_ID_SAVES_CONFIRM, &saves);
    CHECK(saves_op(action) == PLAYER_UI_SAVES_CONFIRM, "the question's Restore confirms");
    action = activate_saves_button(PLAYER_UI_ID_SAVES_CANCEL, &saves);
    CHECK(saves_op(action) == PLAYER_UI_SAVES_CANCEL, "the question's Cancel cancels");
    saves.ask = PLAYER_UI_SAVES_ASK_REPLACE;
    saves.ask_name = "ULUS99999DATA00";
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_saves(ui, &saves);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "A save named ULUS99999DATA00 is already here. Replace it?") != NULL &&
              strstr(dump, "\"REPLACE\"") != NULL,
          "a save of the same name asks before it is replaced");
    /* #2744: on the shared Memory Stick a save whose name is not the game's asks first. */
    saves.ask = PLAYER_UI_SAVES_ASK_OTHER_NAME;
    saves.ask_name = "FOREIGN001";
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_saves(ui, &saves);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "FOREIGN001 does not start with this game's ID") != NULL &&
              strstr(dump, "\"ADD ANYWAY\"") != NULL && strstr(dump, "BACK UP SAVES") == NULL,
          "a save named for another game asks before it goes on the shared stick, and holds the card");
    action = activate_saves_button(PLAYER_UI_ID_SAVES_CONFIRM, &saves);
    CHECK(saves_op(action) == PLAYER_UI_SAVES_CONFIRM, "the question's Add anyway confirms");
    action = activate_saves_button(PLAYER_UI_ID_SAVES_CANCEL, &saves);
    CHECK(saves_op(action) == PLAYER_UI_SAVES_CANCEL, "the question's Cancel cancels");
    saves.ask = PLAYER_UI_SAVES_ASK_NONE;
    {
        static const char *const unit_lines[] = {
            "PSP/SAVEDATA/ULUS99999DATA00 \xC2\xB7 2.0 KB",
            "PSP/SAVEDATA/SHARED01 \xC2\xB7 1.0 KB \xC2\xB7 shared with another game"
        };
        saves.units = unit_lines;
        saves.unit_count = 2u;
        saves.units_more = 3u;
        saves.units_note = "The shared Memory Stick also holds 2 saves that belong to no game in "
                           "your library.";
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_saves(ui, &saves);
        (void)end_frame(ui);
        (void)dump_frame(ui, dump, sizeof(dump));
        CHECK(strstr(dump, "PSP/SAVEDATA/ULUS99999DATA00") != NULL &&
                  strstr(dump, "shared with another game") != NULL &&
                  strstr(dump, "and 3 more") != NULL &&
                  strstr(dump, "2 saves that belong to no game") != NULL,
              "on the shared stick the card lists the game's saves and counts the unclaimed ones");
        saves.units = NULL;
        saves.unit_count = 0u;
        saves.units_more = 0u;
        saves.units_note = NULL;
    }
    saves.blocked = "Stop the game first: it uses its save folder while it runs.";
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_saves(ui, &saves);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "Stop the game first") != NULL, "a running game says why");
    action = activate_saves_button(PLAYER_UI_ID_SAVES_BACK_UP, &saves);
    CHECK(action.kind == PLAYER_UI_ACTION_NONE, "a running game keeps Back up saves off");
    action = activate_saves_button(PLAYER_UI_ID_SAVES_ADD, &saves);
    CHECK(action.kind == PLAYER_UI_ACTION_NONE, "a running game keeps Add a save off");
    action = activate_saves_button(PLAYER_UI_ID_SAVES_RESTORE_BASE, &saves);
    CHECK(action.kind == PLAYER_UI_ACTION_NONE, "a running game keeps Restore off");
    action = activate_saves_button(PLAYER_UI_ID_SAVES_OPEN_FOLDER, &saves);
    CHECK(saves_op(action) == PLAYER_UI_SAVES_OPEN_FOLDER,
          "a running game still opens the save folder");
    saves.blocked = NULL;
    saves.has_saves = false;
    saves.total = 0u;
    saves.row_count = 0u;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_saves(ui, &saves);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "No current saves found here.") != NULL && strstr(dump, "NO BACKUPS YET") != NULL,
          "a game with nothing saved says so");
    action = activate_saves_button(PLAYER_UI_ID_SAVES_BACK_UP, &saves);
    CHECK(action.kind == PLAYER_UI_ACTION_NONE, "no saves keeps Back up saves off");
    check_saves_folder(ui, saves);
    nk_ui_destroy(ui);
}

static PlayerUiAction activate_steam_button(NkUiId id, const PlayerUiSteamModel *model) {
    NkUiConfig config;
    NkUiEvent activate;
    NkUi *ui;
    PlayerUiAction result = {PLAYER_UI_ACTION_NONE, PLAYER_UI_PRIMARY_NONE, 0u, -1};
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    ui = screen_ui_create(&config);
    if (ui == NULL) return result;
    set_test_viewport(ui, 1280, 800);
    nk_ui_focus(ui, id);
    memset(&activate, 0, sizeof(activate));
    activate.type = NK_UI_EV_ACTIVATE;
    activate.down = true;
    nk_ui_push_event(ui, &activate);
    nk_ui_begin(ui, 0.0);
    result = player_ui_screen_steam(ui, model);
    (void)end_frame(ui);
    nk_ui_destroy(ui);
    return result;
}

static unsigned steam_op(PlayerUiAction action) {
    return action.kind == PLAYER_UI_ACTION_STEAM ? (unsigned)action.primary : 0u;
}

/* #2152: the title page offers Add to Steam for the user's own games, and its dialog
   says what the shortcut starts and what changes, lets the user pick among several
   accounts (the chosen one in words, not colour alone), writes only on Add to Steam,
   and keeps only Back when Steam is missing. Every case fits 960 x 540. */
static void test_add_to_steam_dialog(void) {
    static char dump[CASE_DUMP_CAP];
    static const char *const accounts[] = {"Synthetic Player One", "Synthetic Player Two"};
    NkUiConfig config;
    NkUi *ui;
    NkUiTextBackend text = screen_test_text_backend();
    PlayerUiTitleModel title;
    PlayerUiTitle fixture;
    PlayerUiSteamModel steam;
    PlayerUiAction action;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create the Add to Steam UI");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);

    fixture = k_titles[3];
    fixture.can_add_to_steam = true;
    memset(&title, 0, sizeof(title));
    title.title = &fixture;
    title.title_index = 3u;
    title.logical_width = 1280.0f;
    title.logical_height = 800.0f;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_title(ui, &title);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "ADD TO STEAM") != NULL, "a disc's title page offers Add to Steam");
    action = activate_title_button(PLAYER_UI_ID_TITLE_STEAM, &title);
    CHECK(action.kind == PLAYER_UI_ACTION_ADD_TO_STEAM && action.title_index == 3u,
          "Add to Steam asks for the dialog for that title");
    /* #4002: the button only where a shortcut can be written. Windows (above) and Linux offer
       it; Android, macOS and other POSIX hosts, whose dialog could only say it is
       unavailable, do not, and no press there opens it. */
    {
        static const struct {
            NkHostKind host;
            bool offered;
            const char *what;
        } hosts[] = {
            {NK_HOST_LINUX, true, "a Linux title page offers Add to Steam"},
            {NK_HOST_ANDROID, false, "an Android title page offers no Add to Steam"},
            {NK_HOST_MACOS, false, "a macOS title page offers no Add to Steam"},
            {NK_HOST_OTHER_POSIX, false, "another POSIX host's title page offers no Add to Steam"},
        };
        for (size_t i = 0u; i < sizeof(hosts) / sizeof(hosts[0]); ++i) {
            title.host = hosts[i].host;
            nk_ui_begin(ui, 0.0);
            (void)player_ui_screen_title(ui, &title);
            (void)end_frame(ui);
            (void)dump_frame(ui, dump, sizeof(dump));
            CHECK((strstr(dump, "ADD TO STEAM") != NULL) == hosts[i].offered, hosts[i].what);
            action = activate_title_button(PLAYER_UI_ID_TITLE_STEAM, &title);
            CHECK((action.kind == PLAYER_UI_ACTION_ADD_TO_STEAM) == hosts[i].offered,
                  hosts[i].what);
        }
        title.host = NK_HOST_WINDOWS;
        CHECK(nk_steam_host_supported(NK_HOST_WINDOWS) && nk_steam_host_supported(NK_HOST_LINUX) &&
                  !nk_steam_host_supported(NK_HOST_ANDROID) &&
                  !nk_steam_host_supported(NK_HOST_MACOS) &&
                  !nk_steam_host_supported(NK_HOST_OTHER_POSIX),
              "Add to Steam's host answer is Windows and Linux only");
    }
    fixture.can_add_to_steam = false;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_title(ui, &title);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "ADD TO STEAM") == NULL,
          "a demo, or a disc ID a shortcut can't carry, offers no Add to Steam");

    memset(&steam, 0, sizeof(steam));
    steam.title = "Synthetic Untested Fixture";
    steam.title_index = 3u;
    steam.accounts = accounts;
    steam.account_count = 1u;
    steam.command = "nakagawa_player.exe --launch-title=TEST00005";
    steam.logical_width = 1280.0f;
    steam.logical_height = 800.0f;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_steam(ui, &steam);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "Synthetic Untested Fixture") != NULL &&
              strstr(dump, "nakagawa_player.exe --launch-title=TEST00005") != NULL &&
              strstr(dump, "Synthetic Player One") != NULL,
          "the dialog names the game, what the shortcut starts and the one account");
    CHECK(strstr(dump, "after saving a copy of it, and downloads nothing") != NULL &&
              strstr(dump, "Exit Steam first") != NULL,
          "it says what changes, the backup, no download, and that Steam must be closed");
    CHECK(strstr(dump, "WHICH STEAM ACCOUNT?") == NULL && strstr(dump, "portable copy") == NULL,
          "one account asks no question; an installed copy has no portable note");
    action = activate_steam_button(PLAYER_UI_ID_STEAM_ADD, &steam);
    CHECK(steam_op(action) == PLAYER_UI_STEAM_ADD && action.title_index == 3u,
          "Add to Steam asks for the shortcut for this title");
    action = activate_steam_button(PLAYER_UI_ID_STEAM_BACK, &steam);
    CHECK(action.kind == PLAYER_UI_ACTION_BACK, "Back leaves the dialog");

    steam.account_count = 2u;
    steam.chosen = 1u;
    steam.portable = true;
    steam.status = "Synthetic Untested Fixture is already in this Steam library with this "
                   "shortcut. Nothing was changed.";
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_steam(ui, &steam);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "WHICH STEAM ACCOUNT?") != NULL &&
              strstr(dump, "CHOSEN: SYNTHETIC PLAYER TWO") != NULL &&
              strstr(dump, "CHOSEN: SYNTHETIC PLAYER ONE") == NULL,
          "several accounts are a choice, and the chosen one says so in words");
    CHECK(strstr(dump, "portable copy") != NULL && strstr(dump, "already in this Steam") != NULL,
          "a portable copy says moving the folder needs Add to Steam again; the result shows");
    action = activate_steam_button(PLAYER_UI_ID_STEAM_ACCOUNT_BASE, &steam);
    CHECK(steam_op(action) == PLAYER_UI_STEAM_ACCOUNT_BASE,
          "an account's button chooses that account");
    action = activate_steam_button(PLAYER_UI_ID_STEAM_ACCOUNT_BASE + 1u, &steam);
    CHECK(steam_op(action) == PLAYER_UI_STEAM_ACCOUNT_BASE + 1u, "each account is its own row");

    steam.blocked = "Steam wasn't found for this user, so nothing was added.";
    steam.status = NULL;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_steam(ui, &steam);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "Steam wasn't found") != NULL &&
              strstr(dump, "WHICH STEAM ACCOUNT?") == NULL,
          "without Steam the dialog says so and offers no account");
    action = activate_steam_button(PLAYER_UI_ID_STEAM_ADD, &steam);
    CHECK(action.kind == PLAYER_UI_ACTION_NONE, "without Steam there is no Add to Steam");
    action = activate_steam_button(PLAYER_UI_ID_STEAM_BACK, &steam);
    CHECK(action.kind == PLAYER_UI_ACTION_BACK, "without Steam, Back still leaves");
    nk_ui_destroy(ui);

    {
        static const FlowCase cases[] = {FLOW_PAGE_TITLE_STEAM, FLOW_PAGE_STEAM,
                                         FLOW_PAGE_STEAM_ACCOUNTS, FLOW_PAGE_STEAM_BLOCKED};
        for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
            CHECK(flow_case_fits(cases[i], 960, 540, dump, sizeof(dump)),
                  "Add to Steam, its dialog and its results fit the 960 x 540 minimum window");
        }
        CHECK(flow_case_shows(FLOW_PAGE_STEAM_ACCOUNTS, 960, 540, "Steam is running") &&
                  flow_case_shows(FLOW_PAGE_STEAM, 960, 540, "nakagawa-backup-20261108"),
              "at 960 x 540 the result, with its backup's name, is on screen");
    }
}

static PlayerUiAction activate_android_button(NkUiId id, const PlayerUiAndroidModel *model) {
    NkUiConfig config;
    NkUiEvent activate;
    NkUi *ui;
    PlayerUiAction result = {PLAYER_UI_ACTION_NONE, PLAYER_UI_PRIMARY_NONE, 0u, -1};
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    ui = screen_ui_create(&config);
    if (ui == NULL) return result;
    set_test_viewport(ui, 1280, 800);
    nk_ui_focus(ui, id);
    memset(&activate, 0, sizeof(activate));
    activate.type = NK_UI_EV_ACTIVATE;
    activate.down = true;
    nk_ui_push_event(ui, &activate);
    nk_ui_begin(ui, 0.0);
    result = player_ui_screen_android(ui, model);
    (void)end_frame(ui);
    nk_ui_destroy(ui);
    return result;
}

static unsigned android_op(PlayerUiAction action) {
    return action.kind == PLAYER_UI_ACTION_ANDROID ? (unsigned)action.primary : 0u;
}

/* The control the Build for Android dialog gives focus to on its own. */
static NkUiId android_default_focus(const PlayerUiAndroidModel *model) {
    NkUiConfig config;
    NkUi *ui;
    NkUiId focused = 0u;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    ui = screen_ui_create(&config);
    if (ui == NULL) return 0u;
    set_test_viewport(ui, 1280, 800);
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_android(ui, model);
        (void)end_frame(ui);
    }
    focused = nk_ui_focused(ui);
    nk_ui_destroy(ui);
    return focused;
}

/* #3956: the title page offers Build for Android (Experimental) for a game on a PC, and its
   dialog says what it makes and that nothing is sent, keeps Build off until an APK is
   chosen, shows the build with Stop build, then a card with the export's folder and how to
   copy it to the phone, a failure with its log, and for a missing NDK one screen that names
   the version and how to install it. Every case fits 960 x 540. */

static void test_build_for_android_dialog(void) {
    static char dump[CASE_DUMP_CAP];
    NkUiConfig config;
    NkUi *ui;
    NkUiTextBackend text = screen_test_text_backend();
    PlayerUiTitleModel title;
    PlayerUiTitle fixture;
    PlayerUiAndroidModel android;
    PlayerUiAction action;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create the Build for Android UI");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);

    fixture = k_titles[3];
    fixture.can_build_for_android = true;
    memset(&title, 0, sizeof(title));
    title.title = &fixture;
    title.title_index = 3u;
    title.logical_width = 1280.0f;
    title.logical_height = 800.0f;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_title(ui, &title);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "BUILD FOR ANDROID (EXPERIMENTAL)") != NULL,
          "a game's title page on a PC offers Build for Android (Experimental)");
    action = activate_title_button(PLAYER_UI_ID_TITLE_ANDROID, &title);
    CHECK(action.kind == PLAYER_UI_ACTION_BUILD_FOR_ANDROID && action.title_index == 3u,
          "Build for Android asks for the dialog for that title");
    fixture.can_build_for_android = false;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_title(ui, &title);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "BUILD FOR ANDROID") == NULL,
          "a game that can't be built, or the Android app itself, offers no Build for Android");

    memset(&android, 0, sizeof(android));
    android.title = "Synthetic Untested Fixture";
    android.title_index = 3u;
    android.logical_width = 1280.0f;
    android.logical_height = 800.0f;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_android(ui, &android);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "Synthetic Untested Fixture") != NULL &&
              strstr(dump, "Nakagawa sends nothing anywhere") != NULL &&
              strstr(dump, "Enhanced and Ace aren't in it") != NULL,
          "the dialog names the game, says nothing is sent and that it is the original game");
    /* Review of #3996: a needed build tools download comes first, after its consent card, so
       the dialog never says nothing downloads. */
    CHECK(strstr(dump, "asks before downloading") != NULL &&
              strstr(dump, "downloads the Android NDK") != NULL &&
              strstr(dump, "downloads nothing") == NULL,
          "the dialog says it asks before a build tools download and never downloads the NDK");
    CHECK(strstr(dump, "None chosen.") != NULL, "with no APK the dialog says to choose one");
    CHECK(android_default_focus(&android) == PLAYER_UI_ID_ANDROID_CHOOSE,
          "with no APK, Choose APK has the focus");
    action = activate_android_button(PLAYER_UI_ID_ANDROID_BUILD, &android);
    CHECK(action.kind == PLAYER_UI_ACTION_NONE, "with no APK there is no Build");
    action = activate_android_button(PLAYER_UI_ID_ANDROID_CHOOSE, &android);
    CHECK(android_op(action) == PLAYER_UI_ANDROID_OP_CHOOSE_APK && action.title_index == 3u,
          "Choose APK asks for the file picker");
    action = activate_android_button(PLAYER_UI_ID_ANDROID_BACK, &android);
    CHECK(action.kind == PLAYER_UI_ACTION_BACK, "Back leaves the dialog");

    android.apk_name = "nakagawa-android-arm64.apk";
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_android(ui, &android);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "nakagawa-android-arm64.apk") != NULL && strstr(dump, "None chosen.") == NULL,
          "the APK chosen shows by its file name");
    CHECK(android_default_focus(&android) == PLAYER_UI_ID_ANDROID_BUILD,
          "with an APK, Build has the focus");
    action = activate_android_button(PLAYER_UI_ID_ANDROID_BUILD, &android);
    CHECK(android_op(action) == PLAYER_UI_ANDROID_OP_BUILD && action.title_index == 3u,
          "Build starts the build for Android of this title");
    android.blocked = "Another game is building.";
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_android(ui, &android);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "Another game is building.") != NULL,
          "while another build runs the dialog says why Build waits");
    action = activate_android_button(PLAYER_UI_ID_ANDROID_BUILD, &android);
    CHECK(action.kind == PLAYER_UI_ACTION_NONE, "while another build runs there is no Build");
    android.blocked = NULL;
    android.replaces_other_image = true;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_android(ui, &android);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "Another image of this game") != NULL &&
              strstr(dump, "replaces it") != NULL,
          "another image's export in the same folder: the dialog says Build replaces it");
    action = activate_android_button(PLAYER_UI_ID_ANDROID_BUILD, &android);
    CHECK(android_op(action) == PLAYER_UI_ANDROID_OP_BUILD,
          "Build still builds this image, replacing the other's");
    android.replaces_other_image = false;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_android(ui, &android);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "Another image of this game") == NULL,
          "with no other image's export there is nothing to replace");

    android.stage = PLAYER_UI_ANDROID_BUILDING;
    android.progress = "Compiling the game";
    android.parts_done = 3u;
    android.parts_total = 9u;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_android(ui, &android);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "Building for Android: Compiling the game (3 of 9 parts)") != NULL &&
              strstr(dump, "the build goes on") != NULL,
          "while it builds the dialog says what it is doing and that Back doesn't stop it");
    CHECK(android_default_focus(&android) == PLAYER_UI_ID_ANDROID_BACK,
          "while it builds, Back has the focus, not Stop build");
    action = activate_android_button(PLAYER_UI_ID_ANDROID_STOP, &android);
    CHECK(android_op(action) == PLAYER_UI_ANDROID_OP_STOP, "Stop build stops the build");
    action = activate_android_button(PLAYER_UI_ID_ANDROID_CHOOSE, &android);
    CHECK(action.kind == PLAYER_UI_ACTION_NONE, "while it builds the APK can't be changed");

    android.stage = PLAYER_UI_ANDROID_READY;
    android.folder = "C:\\Nakagawa data\\exports\\android\\TEST00005";
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_android(ui, &android);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "ANDROID PACKAGE READY") != NULL &&
              /* The dump escapes each backslash. */
              strstr(dump, "C:\\\\Nakagawa data\\\\exports\\\\android\\\\TEST00005") != NULL,
          "the result card says the package is ready and where it is");
    CHECK(dump_says(dump, "Open Nakagawa on your device once to create the folder. Copy the packages"),
          "the PC tells the player to open the app before copying the folders");
    /* Wrapped text is dumped a line at a time, so the phone folder is read from
       the card's runs, joined as the person reads it. */
    CHECK(flow_case_text_holds(FLOW_PAGE_ANDROID_READY, 1280, 800, FLOW_ID_DETAILS + 3u,
                               "Android/data/io.github.jstar269.nakagawa/files/package-import/") &&
              dump_says(dump, "choose Import and play."),
          "the result card says where it goes on the phone and what to choose there");
    CHECK(strstr(dump, "BUILD AGAIN") != NULL, "a built game offers Build again");
    {
        /* Review of #3996: once built the result card leads, before the APK and the buttons. */
        const char *ready = strstr(dump, "ANDROID PACKAGE READY");
        const char *choose = strstr(dump, "CHOOSE APK");
        CHECK(ready != NULL && choose != NULL && ready < choose &&
                  strstr(dump, "Nakagawa sends nothing anywhere") == NULL,
              "once built the result card leads the dialog");
    }
    action = activate_android_button(PLAYER_UI_ID_ANDROID_OPEN_FOLDER, &android);
    CHECK(android_op(action) == PLAYER_UI_ANDROID_OP_OPEN_FOLDER, "Open folder shows the export");

    android.stage = PLAYER_UI_ANDROID_FAILED;
    android.problem = "the APK has no libSDL3.so for arm64-v8a.";
    android.log_path = "C:\\Nakagawa data\\logs\\build_TEST00005_android.log";
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_android(ui, &android);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "The Android package wasn't built: the APK has no libSDL3.so") != NULL &&
              strstr(dump, "build_TEST00005_android.log") != NULL,
          "a failure says what the build said and where its log is");
    action = activate_android_button(PLAYER_UI_ID_ANDROID_BUILD, &android);
    CHECK(android_op(action) == PLAYER_UI_ANDROID_OP_BUILD, "after a failure Build tries again");

    android.stage = PLAYER_UI_ANDROID_NDK_MISSING;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_android(ui, &android);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "Android NDK needed") != NULL &&
              strstr(dump, "30.0.16248370 where") != NULL &&
              strstr(dump, "Android Studio installs it") != NULL &&
              strstr(dump, "open Android Studio") != NULL &&
              strstr(dump, "tick NDK (Side by") != NULL,
          "without the NDK one screen names the version, where it is looked for and how to "
          "install it");
    /* Review of #3996: nk_cli.py takes the NDK that ANDROID_NDK_HOME names at any version, so
       the screen doesn't say another version won't do. */
    CHECK(strstr(dump, "won't do") == NULL,
          "the NDK screen claims no version rule the build doesn't apply");
    CHECK(strstr(dump, "CHOOSE APK") == NULL && strstr(dump, "None chosen.") == NULL,
          "the NDK screen is about the NDK alone");
    CHECK(android_default_focus(&android) == PLAYER_UI_ID_ANDROID_CHECK_AGAIN,
          "the NDK screen gives Check again the focus");
    action = activate_android_button(PLAYER_UI_ID_ANDROID_CHECK_AGAIN, &android);
    CHECK(android_op(action) == PLAYER_UI_ANDROID_OP_CHECK_AGAIN,
          "Check again looks for the NDK again");
    action = activate_android_button(PLAYER_UI_ID_ANDROID_BACK, &android);
    CHECK(action.kind == PLAYER_UI_ACTION_BACK, "the NDK screen's Back leaves");
    nk_ui_destroy(ui);

    {
        static const FlowCase cases[] = {FLOW_PAGE_TITLE_ANDROID, FLOW_PAGE_ANDROID,
                                         FLOW_PAGE_ANDROID_BUILDING, FLOW_PAGE_ANDROID_READY,
                                         FLOW_PAGE_ANDROID_FAILED, FLOW_PAGE_ANDROID_NDK};
        for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
            CHECK(flow_case_fits(cases[i], 960, 540, dump, sizeof(dump)),
                  "Build for Android, its dialog and its results fit the 960 x 540 minimum window");
        }
        CHECK(flow_case_text_holds(FLOW_PAGE_ANDROID_READY, 960, 540, FLOW_ID_DETAILS + 3u,
                                   "package-import") &&
                  flow_case_shows(FLOW_PAGE_ANDROID_NDK, 960, 540, "CHECK AGAIN"),
              "at 960 x 540 the copy steps and Check again are on screen");
    }
    {
        /* Review of #3996: at 125% and 150% text the copy steps and Open folder of the
           result card are on screen as it opens, at the minimum window and at 1280 x 720. */
        static const struct { int w; int h; } sizes[] = {{960, 540}, {1280, 720}};
        static const int pcts[] = {125, 150};
        const int saved = g_flow_text_size_pct;
        for (size_t p = 0u; p < sizeof(pcts) / sizeof(pcts[0]); ++p) {
            for (size_t z = 0u; z < sizeof(sizes) / sizeof(sizes[0]); ++z) {
                char message[160];
                g_flow_text_size_pct = pcts[p];
                (void)snprintf(message, sizeof(message),
                               "at %d x %d with %d%% text the result card's copy steps and Open "
                               "folder are on screen unscrolled",
                               sizes[z].w, sizes[z].h, pcts[p]);
                CHECK(flow_case_shows(FLOW_PAGE_ANDROID_READY, sizes[z].w, sizes[z].h,
                                      "package-import") &&
                          flow_case_shows(FLOW_PAGE_ANDROID_READY, sizes[z].w, sizes[z].h,
                                          "OPEN FOLDER"),
                      message);
                /* #4224: the phone folder, the export's folder and the APK name read in
                   full, character for character, however the card breaks them. The
                   export's folder and the APK name are compared exactly, from the runs
                   joined as drawn with every space kept; the phone folder is a path
                   inside a prose sentence, so it is found in the runs joined exactly. */
                CHECK(flow_case_text_holds(
                          FLOW_PAGE_ANDROID_READY, sizes[z].w, sizes[z].h, FLOW_ID_DETAILS + 3u,
                          "Android/data/io.github.jstar269.nakagawa/files/package-import/"),
                      "the result card shows the phone folder in full");
                CHECK(flow_case_text_is(
                          FLOW_PAGE_ANDROID_READY, sizes[z].w, sizes[z].h, FLOW_ID_DETAILS + 2u,
                          "D:\\Games\\Nakagawa portable copy\\Nakagawa data\\exports\\android"
                          "\\TEST00005"),
                      "the result card shows the export folder in full, every space and character");
                CHECK(flow_case_text_is(
                          FLOW_PAGE_ANDROID_READY, sizes[z].w, sizes[z].h, FLOW_ID_ITEMS + 1u,
                          "nakagawa-android-arm64-synthetic-build-with-a-long-name.apk"),
                      "the result card shows the APK name in full");
            }
        }
        /* Review of #4224 (round 2): at 150% text in an 800 x 480 or 1366 x 705 window the
           export path wraps after "Nakagawa"; every space still shows when the runs are
           read in order. */
        {
            static const struct { int w; int h; } narrow[] = {{800, 480}, {1366, 705}};
            g_flow_text_size_pct = 150;
            for (size_t z = 0u; z < sizeof(narrow) / sizeof(narrow[0]); ++z) {
                CHECK(flow_case_text_is(
                          FLOW_PAGE_ANDROID_READY, narrow[z].w, narrow[z].h,
                          FLOW_ID_DETAILS + 2u,
                          "D:\\Games\\Nakagawa portable copy\\Nakagawa data\\exports\\android"
                          "\\TEST00005"),
                      "the wrapped export folder reads as the exact path, every space in place");
                CHECK(flow_case_text_is(
                          FLOW_PAGE_ANDROID_READY, narrow[z].w, narrow[z].h,
                          FLOW_ID_ITEMS + 1u,
                          "nakagawa-android-arm64-synthetic-build-with-a-long-name.apk"),
                      "the wrapped APK name reads exactly, every character in place");
            }
        }
        g_flow_text_size_pct = saved;
    }
    {
        /* The control each stage the dialog reaches leads to (the player's focus on a change),
           and that it is a live control on that stage's screen. */
        static const struct { PlayerUiAndroidStage stage; NkUiId id; } leads[] = {
            {PLAYER_UI_ANDROID_CHOOSE, PLAYER_UI_ID_ANDROID_BUILD},
            {PLAYER_UI_ANDROID_BUILDING, PLAYER_UI_ID_ANDROID_BACK},
            {PLAYER_UI_ANDROID_READY, PLAYER_UI_ID_ANDROID_OPEN_FOLDER},
            {PLAYER_UI_ANDROID_FAILED, PLAYER_UI_ID_ANDROID_BUILD},
            {PLAYER_UI_ANDROID_NDK_MISSING, PLAYER_UI_ID_ANDROID_CHECK_AGAIN}};
        PlayerUiAndroidModel model;
        memset(&model, 0, sizeof(model));
        model.title = "Synthetic Untested Fixture";
        model.title_index = 3u;
        model.apk_name = "nakagawa-android-arm64.apk";
        model.folder = "D:\\Nakagawa data\\exports\\android\\TEST00005";
        model.problem = "the APK has no libSDL3.so for arm64-v8a.";
        for (size_t i = 0u; i < sizeof(leads) / sizeof(leads[0]); ++i) {
            PlayerUiAction pressed;
            char message[120];
            model.stage = leads[i].stage;
            pressed = activate_android_button(player_ui_android_focus_for(leads[i].stage), &model);
            (void)snprintf(message, sizeof(message),
                           "stage %d leads to its own live control", (int)leads[i].stage);
            CHECK(player_ui_android_focus_for(leads[i].stage) == leads[i].id &&
                      pressed.kind != PLAYER_UI_ACTION_NONE,
                  message);
        }
    }
}

/* Review of #4224 (round 2, Addition E): the result card keeps the dialog's inner width
   at every size; a very deep export path (482 bytes at 1366 x 705 with 150% text) scrolls
   its start out of view when Open folder takes focus, and Page Up (or the pad's left
   trigger) brings it back; every line of a long multiword APK name stays inside its
   padded box after scrolling. */
typedef struct {
    NkUi *ui;
    NkUiScale scale;
    double clock_s;
} AndroidTestScreen;

static bool android_test_open(AndroidTestScreen *screen, int width, int height, int text_size_pct) {
    NkUiConfig config;
    NkUiTextBackend text = screen_test_text_backend();
    NkUiViewport viewport = launcher_viewport(width, height, 1.0f);
    memset(screen, 0, sizeof(*screen));
    viewport.text_size_pct = text_size_pct;
    screen->scale = nk_ui_scale_for_viewport(&viewport);
    text.measure = screen_test_wide_measure;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    screen->ui = screen_ui_create(&config);
    if (screen->ui == NULL) return false;
    nk_ui_set_viewport(screen->ui, &viewport);
    return true;
}

static const NkUiDrawList *android_test_frames(AndroidTestScreen *screen,
                                               const PlayerUiAndroidModel *model, int frames) {
    PlayerUiAndroidModel laid_out = *model;
    const NkUiDrawList *draw = NULL;
    laid_out.logical_width = screen->scale.logical_w;
    laid_out.logical_height = screen->scale.logical_h;
    for (int frame = 0; frame < frames; ++frame) {
        screen->clock_s += 0.25;
        nk_ui_begin(screen->ui, screen->clock_s);
        (void)player_ui_screen_android(screen->ui, &laid_out);
        draw = end_frame(screen->ui);
    }
    return draw;
}

static void android_test_push_page(NkUi *ui, NkUiNavDir dir) {
    NkUiEvent event;
    memset(&event, 0, sizeof(event));
    event.type = NK_UI_EV_PAGE;
    event.dir = dir;
    event.down = true;
    nk_ui_push_event(ui, &event);
}

static void test_android_ready_card_deep_path_and_widths(void) {
    static const char normal_folder[] =
        "D:\\Games\\Nakagawa portable copy\\Nakagawa data\\exports\\android\\TEST00005";
    static const char multiword_apk[] =
        "nakagawa android arm64 synthetic build with a long name that wraps in its box.apk";
    char deep_folder[512];
    size_t deep_len = 0u;
    {
        static const char base[] =
            "D:\\Games\\Nakagawa portable copy\\Nakagawa data\\exports\\android\\";
        static const char segment[] = "synthetic-deep-folder\\";
        static const char leaf[] = "TEST00005";
        size_t n = strlen(base);
        memcpy(deep_folder, base, n);
        while (n + (sizeof(segment) - 1u) + 1u + (sizeof(leaf) - 1u) <= 482u) {
            memcpy(deep_folder + n, segment, sizeof(segment) - 1u);
            n += sizeof(segment) - 1u;
        }
        {
            size_t pad = 482u - (n + 1u + (sizeof(leaf) - 1u));
            memset(deep_folder + n, 'x', pad);
            n += pad;
            deep_folder[n++] = '\\';
            memcpy(deep_folder + n, leaf, sizeof(leaf) - 1u);
            n += sizeof(leaf) - 1u;
        }
        deep_folder[n] = '\0';
        deep_len = n;
    }
    CHECK(deep_len == 482u, "the deep export path fixture is 482 bytes");
    {
        /* The result card keeps the dialog's inner width: card - 2 x 28 px padding. */
        static const struct { int w; int h; int pct; } sizes[] = {
            {960, 540, 125}, {1280, 720, 150}, {1366, 705, 150}
        };
        PlayerUiAndroidModel model;
        memset(&model, 0, sizeof(model));
        model.title = "Synthetic Untested Fixture";
        model.title_index = 3u;
        model.stage = PLAYER_UI_ANDROID_READY;
        model.apk_name = "nakagawa-android-arm64-synthetic-build-with-a-long-name.apk";
        model.folder = normal_folder;
        for (size_t z = 0u; z < sizeof(sizes) / sizeof(sizes[0]); ++z) {
            AndroidTestScreen screen;
            const NkUiDrawList *draw;
            const NkUiDrawCmd *card;
            const NkUiDrawCmd *details;
            const NkUiDrawCmd *rows;
            float density;
            float expected_card;
            float expected_inner;
            if (!android_test_open(&screen, sizes[z].w, sizes[z].h, sizes[z].pct)) {
                CHECK(false, "create the Android result card layout");
                continue;
            }
            draw = android_test_frames(&screen, &model, 4);
            card = find_command(draw, FLOW_ID_CARD, NK_UI_DRAW_RECTANGLE, 0u);
            details = find_command(draw, FLOW_ID_DETAILS, NK_UI_DRAW_RECTANGLE, 0u);
            rows = find_command(draw, FLOW_ID_ROWS, NK_UI_DRAW_RECTANGLE, 0u);
            density = screen.scale.density;
            expected_card = screen.scale.logical_w - 2.0f * NK_UI_GUTTER_NARROW;
            if (expected_card > 640.0f) expected_card = 640.0f;
            expected_inner = expected_card - 56.0f;
            CHECK(card != NULL && details != NULL && rows != NULL &&
                      fabsf((float)(card->bounds[2] - card->bounds[0]) - expected_card * density) <= 2.0f &&
                      fabsf((float)(details->bounds[2] - details->bounds[0]) - expected_inner * density) <= 2.0f &&
                      details->bounds[2] - details->bounds[0] == rows->bounds[2] - rows->bounds[0],
                  "the result card and the APK box keep the dialog's inner width");
            {
                const float inset = 14.0f * density;
                bool any = false;
                bool contained = details != NULL;
                for (uint32_t i = 0u; contained && draw != NULL && i < draw->ncmd; ++i) {
                    const NkUiDrawCmd *cmd = &draw->cmd[i];
                    if (cmd->kind != NK_UI_DRAW_TEXT ||
                        (cmd->element_id != FLOW_ID_DETAILS + 1u &&
                         cmd->element_id != FLOW_ID_DETAILS + 2u &&
                         cmd->element_id != FLOW_ID_DETAILS + 3u)) {
                        continue;
                    }
                    any = true;
                    if ((float)cmd->bounds[0] < (float)details->bounds[0] + inset - 1.5f ||
                        (float)cmd->bounds[2] > (float)details->bounds[2] - inset + 1.5f ||
                        cmd->clip[0] != cmd->bounds[0] || cmd->clip[2] != cmd->bounds[2]) {
                        contained = false;
                    }
                }
                CHECK(any && contained,
                      "the result card's text runs stay inside its padded card, uncut");
            }
            nk_ui_destroy(screen.ui);
        }
    }
    {
        /* A 482-byte export path wraps deep at 1366 x 705 with 150% text. */
        AndroidTestScreen screen;
        PlayerUiAndroidModel model;
        const NkUiDrawList *draw;
        NkUiScrollState state;
        int step;
        memset(&model, 0, sizeof(model));
        model.title = "Synthetic Untested Fixture";
        model.title_index = 3u;
        model.stage = PLAYER_UI_ANDROID_READY;
        model.apk_name = multiword_apk;
        model.folder = deep_folder;
        if (!android_test_open(&screen, 1366, 705, 150)) {
            CHECK(false, "create the deep export path layout");
            return;
        }
        (void)android_test_frames(&screen, &model, 2);
        /* The player gives Open folder focus when the dialog opens on this stage
           (player_ui_nk.c), which scrolls the card to show it. */
        nk_ui_focus(screen.ui, PLAYER_UI_ID_ANDROID_OPEN_FOLDER);
        draw = android_test_frames(&screen, &model, 4);
        CHECK(nk_ui_focused(screen.ui) == PLAYER_UI_ID_ANDROID_OPEN_FOLDER &&
                  nk_ui_scroll_state(screen.ui, FLOW_ID_CARD, &state) &&
                  state.max_offset > 0.5f && state.offset > 0.5f,
              "revealing Open folder on a 482-byte export path at 1366 x 705 150% starts the card below its first lines");
        for (step = 0; step < 12; ++step) {
            if (nk_ui_scroll_state(screen.ui, FLOW_ID_CARD, &state) && state.offset < 0.5f) break;
            android_test_push_page(screen.ui, NK_UI_DIR_LEFT);
            draw = android_test_frames(&screen, &model, 1);
        }
        draw = android_test_frames(&screen, &model, 1);
        CHECK(nk_ui_scroll_state(screen.ui, FLOW_ID_CARD, &state) && state.offset < 0.5f,
              "Page Up scrolls the deep export path card back to its start");
        CHECK(draw_text_is(draw, FLOW_ID_DETAILS + 2u, deep_folder),
              "the deep export path's runs join to the exact path, every character in order");
        {
            const NkUiDrawCmd *first = NULL;
            const NkUiTextRun *first_run = NULL;
            for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
                const NkUiTextRun *run = (const NkUiTextRun *)draw->cmd[i].custom;
                if (draw->cmd[i].kind == NK_UI_DRAW_TEXT &&
                    draw->cmd[i].element_id == FLOW_ID_DETAILS + 2u && run != NULL &&
                    run->length > 0u) {
                    first = &draw->cmd[i];
                    first_run = run;
                    break;
                }
            }
            CHECK(first != NULL && first_run != NULL && command_shows(first) &&
                      first->clip[0] == first->bounds[0] && first->clip[1] == first->bounds[1] &&
                      first->clip[2] == first->bounds[2] && first->clip[3] == first->bounds[3] &&
                      first->bounds[0] >= 0 && first->bounds[1] >= 0 && first->bounds[2] <= 1366 &&
                      first->bounds[3] <= 705 &&
                      strncmp(first_run->text, "D:\\Games\\", 9) == 0,
                  "at the card's start the first export path line shows whole");
        }
        for (step = 0; step < 20; ++step) {
            if (nk_ui_scroll_state(screen.ui, FLOW_ID_CARD, &state) &&
                state.offset >= state.max_offset - 0.5f) {
                break;
            }
            android_test_push_page(screen.ui, NK_UI_DIR_RIGHT);
            draw = android_test_frames(&screen, &model, 1);
        }
        draw = android_test_frames(&screen, &model, 1);
        CHECK(nk_ui_scroll_state(screen.ui, FLOW_ID_CARD, &state) && state.max_offset > 0.5f &&
                  state.offset >= state.max_offset - 0.5f,
              "Page Down scrolls the deep export path card to its end");
        {
            const NkUiDrawCmd *box = find_command(draw, FLOW_ID_ROWS, NK_UI_DRAW_RECTANGLE, 0u);
            const float inset = 14.0f * screen.scale.density;
            bool any = false;
            bool inside = box != NULL;
            for (uint32_t i = 0u; inside && draw != NULL && i < draw->ncmd; ++i) {
                const NkUiDrawCmd *cmd = &draw->cmd[i];
                if (cmd->kind != NK_UI_DRAW_TEXT || cmd->element_id != FLOW_ID_ITEMS + 1u) continue;
                any = true;
                if ((float)cmd->bounds[0] < (float)box->bounds[0] + inset - 1.5f ||
                    (float)cmd->bounds[2] > (float)box->bounds[2] - inset + 1.5f ||
                    cmd->clip[0] != cmd->bounds[0] || cmd->clip[2] != cmd->bounds[2]) {
                    inside = false;
                }
            }
            CHECK(any && inside,
                  "after scrolling, every line of the multiword APK name stays inside its padded box, uncut");
        }
        nk_ui_destroy(screen.ui);
    }
}

static PlayerUiAction activate_cheats_button(NkUiId id, const PlayerUiCheatsModel *model) {
    NkUiConfig config;
    NkUiEvent activate;
    NkUi *ui;
    PlayerUiAction result = {PLAYER_UI_ACTION_NONE, PLAYER_UI_PRIMARY_NONE, 0u, -1};
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    ui = screen_ui_create(&config);
    if (ui == NULL) return result;
    set_test_viewport(ui, 1280, 800);
    nk_ui_focus(ui, id);
    memset(&activate, 0, sizeof(activate));
    activate.type = NK_UI_EV_ACTIVATE;
    activate.down = true;
    nk_ui_push_event(ui, &activate);
    nk_ui_begin(ui, 0.0);
    result = player_ui_screen_cheats(ui, model);
    (void)end_frame(ui);
    nk_ui_destroy(ui);
    return result;
}

static unsigned cheats_op(PlayerUiAction action) {
    return action.kind == PLAYER_UI_ACTION_CHEATS ? (unsigned)action.primary : 0u;
}

/* #2639: the Cheats panel lists a game's cheats with each one's state in words, its switches
   say what they ask for, a cheat that cannot run gives its reason and cannot be turned on,
   and the note says what a launch applies. The cheats are made up. */
static void test_cheats_panel(void) {
    static char dump[CASE_DUMP_CAP];
    static const PlayerUiCheatsRow rows[] = {
        {"Synthetic counter stays full", "On", NULL, true, true},
        {"Synthetic timer stops", "Off", NULL, false, true},
        {"Synthetic patch", "Cannot run",
         "Line 14 of the file is code type 0xA (PPSSPP's vibration and shader codes), which is not "
         "supported.", false, false},
        {"Synthetic table fill", "On, cannot run", "Line 22 of the file has no code lines.", true, false}
    };
    NkUiConfig config;
    NkUi *ui;
    NkUiTextBackend text = screen_test_text_backend();
    PlayerUiCheatsModel cheats;
    PlayerUiAction action;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create the Cheats UI");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);
    memset(&cheats, 0, sizeof(cheats));
    cheats.title = "Synthetic Untested Fixture";
    cheats.title_index = 2u;
    cheats.switch_on = true;
    cheats.lead = "From your file cheats/TEST00001.ini.";
    cheats.note = "Cheats on for this game: 1, and 1 more that cannot run.";
    cheats.note_kind = PLAYER_UI_NOTE_WARNING;
    cheats.rows = rows;
    cheats.row_count = 4u;
    cheats.total = 4u;
    cheats.logical_width = 1280.0f;
    cheats.logical_height = 800.0f;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_cheats(ui, &cheats);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "Synthetic Untested Fixture") != NULL && strstr(dump, "CHEATS: ON") != NULL &&
              strstr(dump, "TEST00001.ini") != NULL,
          "the panel names the game, the file and the Cheats setting");
    CHECK(strstr(dump, "Synthetic counter stays full") != NULL && strstr(dump, "Synthetic timer stops") != NULL &&
              strstr(dump, "\"OFF\"") != NULL && strstr(dump, "\"ON\"") != NULL &&
              strstr(dump, "CHEATS 1-4 OF 4") != NULL,
          "the panel lists each cheat with a switch for it");
    CHECK(strstr(dump, "Cannot run") != NULL && strstr(dump, "On, cannot run") != NULL &&
              strstr(dump, "Line 14 of the file is code type 0xA") != NULL &&
              strstr(dump, "Line 22 of the file has no code lines.") != NULL,
          "a cheat that cannot run says so in words, with the file's line and the reason");
    CHECK(strstr(dump, "Cheats on for this game: 1, and 1 more that cannot run.") != NULL,
          "the note says what a launch applies while a cheat is on");
    CHECK(strstr(dump, "\"PREVIOUS\"") == NULL && strstr(dump, "\"NEXT\"") == NULL,
          "one page of cheats offers no Previous or Next");
    action = activate_cheats_button(PLAYER_UI_ID_CHEATS_SWITCH, &cheats);
    CHECK(cheats_op(action) == PLAYER_UI_CHEATS_SWITCH && action.title_index == 2u,
          "the Cheats switch asks for the setting, for this game's panel");
    action = activate_cheats_button(PLAYER_UI_ID_CHEATS_ROW_BASE + 0u, &cheats);
    CHECK(cheats_op(action) == PLAYER_UI_CHEATS_ROW_BASE + 0u, "Turn off asks for its row");
    action = activate_cheats_button(PLAYER_UI_ID_CHEATS_ROW_BASE + 1u, &cheats);
    CHECK(cheats_op(action) == PLAYER_UI_CHEATS_ROW_BASE + 1u, "Turn on asks for its row");
    action = activate_cheats_button(PLAYER_UI_ID_CHEATS_ROW_BASE + 2u, &cheats);
    CHECK(action.kind == PLAYER_UI_ACTION_NONE, "a cheat that cannot run has no Turn on to press");
    action = activate_cheats_button(PLAYER_UI_ID_CHEATS_ROW_BASE + 3u, &cheats);
    CHECK(cheats_op(action) == PLAYER_UI_CHEATS_ROW_BASE + 3u,
          "a cheat that is on and cannot run can still be turned off");
    action = activate_cheats_button(PLAYER_UI_ID_CHEATS_BACK, &cheats);
    CHECK(action.kind == PLAYER_UI_ACTION_BACK, "Back leaves the panel");

    /* A middle page of a longer list: both page buttons, each asking for its page. */
    cheats.first_row = 4u;
    cheats.total = 12u;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_cheats(ui, &cheats);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "CHEATS 5-8 OF 12") != NULL && strstr(dump, "\"PREVIOUS\"") != NULL &&
              strstr(dump, "\"NEXT\"") != NULL,
          "a middle page says which cheats it shows and offers both pages");
    action = activate_cheats_button(PLAYER_UI_ID_CHEATS_PREVIOUS, &cheats);
    CHECK(cheats_op(action) == PLAYER_UI_CHEATS_PREVIOUS, "Previous asks for the page before");
    action = activate_cheats_button(PLAYER_UI_ID_CHEATS_NEXT, &cheats);
    CHECK(cheats_op(action) == PLAYER_UI_CHEATS_NEXT, "Next asks for the page after");

    /* The setting off: the switch says so, and so does the note. No file: no list. */
    cheats.switch_on = false;
    cheats.note = "Cheats are off. Nothing here applies until you turn Cheats on.";
    cheats.note_kind = PLAYER_UI_NOTE_NEUTRAL;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_cheats(ui, &cheats);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "CHEATS: OFF") != NULL && strstr(dump, "Nothing here applies") != NULL,
          "with the setting off the panel says nothing here applies");
    cheats.rows = NULL;
    cheats.row_count = 0u;
    cheats.first_row = 0u;
    cheats.total = 0u;
    cheats.lead = "No cheats for this game yet.";
    cheats.problem = "The saved choices for this game cannot be used.";
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_cheats(ui, &cheats);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "No cheats for this game yet.") != NULL && strstr(dump, "TURN O") == NULL &&
              strstr(dump, "CHEATS 1-") == NULL &&
              strstr(dump, "The saved choices for this game cannot be used.") != NULL,
          "a game with no cheats shows where they go, a warning when there is one, and no list");
    action = activate_cheats_button(PLAYER_UI_ID_CHEATS_ROW_BASE + 0u, &cheats);
    CHECK(action.kind == PLAYER_UI_ACTION_NONE, "an empty list has no row to press");
    nk_ui_destroy(ui);

    {
        static const FlowCase cases[] = {FLOW_PAGE_CHEATS, FLOW_PAGE_CHEATS_OFF, FLOW_PAGE_CHEATS_NONE};
        for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
            CHECK(flow_case_fits(cases[i], 960, 540, dump, sizeof(dump)),
                  "the Cheats panel, full, off and empty, fits the 960 x 540 minimum window");
        }
        /* At the minimum window a page of four rows, each in a different state, with a refused
           change above them, is taller than the card: PREVIOUS and NEXT sit beside the count,
           above the list, and every row's switch is on screen before any scroll; the last
           row's three-line reason is reached by scrolling the card. */
        CHECK(flow_case_shows_whole(FLOW_PAGE_CHEATS, 960, 540, "PREVIOUS") &&
                  flow_case_shows_whole(FLOW_PAGE_CHEATS, 960, 540, "NEXT") &&
                  flow_case_shows_whole(FLOW_PAGE_CHEATS, 960, 540, "On, cannot run"),
              "at 960 x 540 the page buttons and the last row's state and switch are on screen");
        CHECK(flow_case_scrolled_shows_whole(FLOW_PAGE_CHEATS, 960, 540,
                                             "turn another cheat off to use this one."),
              "at 960 x 540 the longest reason is shown whole once the card is scrolled");
    }
}

/* The text of a lead format after its file name, the sentence a shortened name must not cut. */
static const char *lead_after_name(const char *format) {
    const char *at = strstr(format, "%s");
    return at != NULL ? at + 2 : "";
}

static bool ends_with(const char *text, const char *end) {
    size_t text_length = strlen(text);
    size_t end_length = strlen(end);
    return end_length <= text_length && strcmp(text + text_length - end_length, end) == 0;
}

/* #3508: the Cheats panel's lead names the cheat file, whose path holds up to NK_MAX_PATH - 1
   bytes. A 511-byte name is shortened around an ellipsis, keeping its start and its ".ini",
   with no character cut, and the sentence after it stays whole in the panel's lead buffer. */
static void test_cheats_lead_bounds_the_file_name(void) {
    static const char ellipsis[] = NK_UI_STR(FORM_ELLIPSIS);
    static const char *const formats[2] = {NK_UI_STR(ADAPTER_CHEATS_NO_FILE_FORMAT),
                                           NK_UI_STR(ADAPTER_CHEATS_LEAD_OWN_FORMAT)};
    static const char kana[] = "\xE3\x81\x82"; /* a three-byte character */
    char path[8u + 511u + 1u];
    char lead[PLAYER_UI_CHEATS_LEAD_SIZE];
    char expected[PLAYER_UI_CHEATS_LEAD_SIZE];
    char small[41]; /* the cut for its ellipsis lands inside the name's third character */
    size_t used;
    /* "UL", 168 three-byte characters, then "1.ini": 511 bytes, laid out so that both cuts, the
       start's and the end's, land inside a character and move to its edge. */
    memcpy(path, "/cheats/UL", 10u);
    used = 10u;
    for (size_t i = 0u; i < 168u; ++i) {
        memcpy(path + used, kana, 3u);
        used += 3u;
    }
    memcpy(path + used, "1.ini", 6u);
    CHECK(strlen(path) - 8u == 511u, "the long cheat file name is 511 bytes");
    for (size_t has_file = 0u; has_file < 2u; ++has_file) {
        const char *at = strstr(formats[has_file], "%s");
        const char *after = lead_after_name(formats[has_file]);
        const char *name = lead + (at != NULL ? (size_t)(at - formats[has_file]) : 0u);
        const char *mark;
        memset(lead, 'x', sizeof(lead));
        CHECK(!player_ui_cheats_lead(lead, sizeof(lead), path, has_file != 0u),
              "a 511-byte cheat file name is reported as shortened");
        CHECK(at != NULL && strlen(lead) < sizeof(lead) && after[0] != '\0' && ends_with(lead, after),
              "a 511-byte cheat file name leaves the lead's sentence after it whole");
        CHECK(strncmp(name, "UL", 2u) == 0 && strncmp(name + 2u, kana, 3u) == 0,
              "the shortened name keeps its start");
        mark = strstr(name, ellipsis);
        CHECK(mark != NULL && (size_t)(mark - name) < PLAYER_UI_CHEATS_NAME_SHOWN,
              "the shortened name shows an ellipsis where it was cut");
        CHECK(mark != NULL && strncmp(mark + strlen(ellipsis), kana, 3u) == 0 &&
                  strlen(lead) - strlen(after) - (size_t)(name - lead) < PLAYER_UI_CHEATS_NAME_SHOWN,
              "the shortened name is shorter than the room for a name and starts its end whole");
        CHECK(strlen(lead) > strlen(after) + 4u &&
                  strncmp(lead + strlen(lead) - strlen(after) - 4u, ".ini", 4u) == 0,
              "the shortened name keeps its extension");
        CHECK(utf8_whole(lead), "the shortened name cuts no character");
    }

    /* A launch's own name is shown whole, exactly as the format places it. */
    CHECK(player_ui_cheats_lead(lead, sizeof(lead), "/data/cheats/ULUS10001.ini", true),
          "a disc's own cheat file name is whole");
    CHECK(snprintf(expected, sizeof(expected), NK_UI_STR(ADAPTER_CHEATS_LEAD_OWN_FORMAT), "ULUS10001.ini") <
              (int)sizeof(expected),
          "the expected lead fits its buffer");
    CHECK(strcmp(lead, expected) == 0, "a disc's own cheat file name is in the lead unchanged");
    CHECK(player_ui_cheats_lead(lead, sizeof(lead), "", false) && lead[0] == '\0',
          "no cheat file path gives no lead");

    /* A buffer too small for the sentence: it ends in an ellipsis, on a character boundary. */
    CHECK(!player_ui_cheats_lead(small, sizeof(small), path, true) && strlen(small) < sizeof(small) &&
              ends_with(small, ellipsis) && utf8_whole(small),
          "a lead that does not fit ends in an ellipsis and cuts no character");
}

static PlayerUiAction activate_stop_button(NkUiId id, const PlayerUiStopModel *model) {
    NkUiConfig config;
    NkUiEvent activate;
    NkUi *ui;
    PlayerUiAction result = {PLAYER_UI_ACTION_NONE, PLAYER_UI_PRIMARY_NONE, 0u, -1};
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    ui = screen_ui_create(&config);
    if (ui == NULL) return result;
    set_test_viewport(ui, 1280, 800);
    nk_ui_focus(ui, id);
    memset(&activate, 0, sizeof(activate));
    activate.type = NK_UI_EV_ACTIVATE;
    activate.down = true;
    nk_ui_push_event(ui, &activate);
    nk_ui_begin(ui, 0.0);
    result = player_ui_screen_stop(ui, model);
    (void)end_frame(ui);
    nk_ui_destroy(ui);
    return result;
}

static void test_cancel_job_questions(void) {
    int saved = g_flow_text_size_pct;
    for (int download = 0; download <= 1; ++download) {
        FlowCase which = download ? FLOW_CANCEL_DOWNLOAD : FLOW_CANCEL_BUILD;
        for (int small = 0; small <= 1; ++small) {
            int width = small ? 960 : 1280;
            int height = small ? 540 : 720;
            NkUi *ui = NULL;
            g_flow_text_size_pct = small ? 150 : 100;
            CHECK(flow_case_fits(which, width, height, NULL, 0u),
                  "the cancel question fits without covering any text");
            const NkUiDrawList *draw = flow_case_layout(which, width, height, &ui);
            CHECK(draw_shows_whole(draw, download ? "Cancel the download?" : "Cancel the build?",
                                   width, height), "the whole cancel question shows");
            CHECK(draw_shows_whole(draw, download ? "Unfinished files download again."
                                                  : "You can't resume this build.", width, height),
                  "the explanation fits on one line");
            CHECK(draw_shows_whole(draw, download ? "KEEP DOWNLOADING" : "KEEP BUILDING",
                                   width, height), "the whole Keep button label shows");
            CHECK(draw_shows_whole(draw, download ? "CANCEL DOWNLOAD" : "CANCEL BUILD",
                                   width, height), "the whole Cancel button label shows");
            CHECK(ui && nk_ui_focused(ui) == PLAYER_UI_ID_JOB_KEEP,
                  "Keep has the first focus on each cancel question");
            nk_ui_destroy(ui);
        }
    }
    g_flow_text_size_pct = saved;
}

/* The walkthrough: STOP GAME ended the game at once. It asks first, as
   quitting with a game running does: KEEP PLAYING is focused first, STOP
   GAME is the danger button, and Back (the router's pop) keeps playing. */
static void test_stop_game_asks_first(void) {
    static char dump[CASE_DUMP_CAP];
    NkUiConfig config;
    NkUi *ui;
    NkUiTextBackend text = screen_test_text_backend();
    NkUiRouter *router;
    NkUiEvent back;
    PlayerUiStopModel stop;
    PlayerUiAction action;
    char expect[96];
    const NkUiTheme *theme = nk_ui_theme_n1();
    memset(&stop, 0, sizeof(stop));
    stop.title = "Synthetic Showcase Scene";
    stop.title_index = 2u;
    stop.logical_width = 1280.0f;
    stop.logical_height = 800.0f;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create the stop-game UI");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_stop(ui, &stop);
        (void)end_frame(ui);
    }
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_STOP_KEEP,
          "Keep playing has the first focus, never Stop game");
    CHECK(strstr(dump, "\"Stop Synthetic Showcase Scene?\"") != NULL &&
              strstr(dump, "anything since its last save is lost") != NULL,
          "the dialog names the game and says what stopping loses");
    (void)snprintf(expect, sizeof(expect), "%08X \"STOP GAME\"", (unsigned)theme->error);
    CHECK(strstr(dump, expect) != NULL, "Stop game is the danger button");
    nk_ui_destroy(ui);
    action = activate_stop_button(PLAYER_UI_ID_STOP_CONFIRM, &stop);
    CHECK(action.kind == PLAYER_UI_ACTION_PRIMARY &&
              action.primary == PLAYER_UI_PRIMARY_STOP_GAME && action.title_index == 2u,
          "Stop game stops the game");
    action = activate_stop_button(PLAYER_UI_ID_STOP_KEEP, &stop);
    CHECK(action.kind == PLAYER_UI_ACTION_BACK, "Keep playing leaves the dialog");
    router = nk_ui_router_create();
    CHECK(router != NULL, "router allocates");
    if (router == NULL) return;
    CHECK(nk_ui_router_push(router, PLAYER_UI_ROUTE_TITLE) &&
              nk_ui_router_push(router, PLAYER_UI_ROUTE_STOP) &&
              nk_ui_router_current(router) == PLAYER_UI_ROUTE_STOP,
          "the question opens over the title page");
    memset(&back, 0, sizeof(back));
    back.type = NK_UI_EV_BACK;
    CHECK(nk_ui_router_handle_event(router, &back) &&
              nk_ui_router_current(router) == PLAYER_UI_ROUTE_TITLE,
          "Back (Esc or B) pops the question back to the title page");
    nk_ui_router_destroy(router);
}

static PlayerUiAction activate_rebuild_button(NkUiId id, const PlayerUiRebuildModel *model) {
    NkUiConfig config;
    NkUiEvent activate;
    NkUi *ui;
    PlayerUiAction result = {PLAYER_UI_ACTION_NONE, PLAYER_UI_PRIMARY_NONE, 0u, -1};
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    ui = screen_ui_create(&config);
    if (ui == NULL) return result;
    set_test_viewport(ui, 1280, 800);
    nk_ui_focus(ui, id);
    memset(&activate, 0, sizeof(activate));
    activate.type = NK_UI_EV_ACTIVATE;
    activate.down = true;
    nk_ui_push_event(ui, &activate);
    nk_ui_begin(ui, 0.0);
    result = player_ui_screen_rebuild(ui, model);
    (void)end_frame(ui);
    nk_ui_destroy(ui);
    return result;
}

static bool rebuild_op_is(PlayerUiAction action, PlayerUiRebuildOp op) {
    return action.kind == PLAYER_UI_ACTION_REBUILD && (PlayerUiRebuildOp)action.primary == op;
}

/* Games an older Nakagawa built (owner, 2026-10-29). The prompt names the
   count and offers Rebuild all first, then Later; the launch reminder offers
   Rebuild now first, then Play anyway; Back (the router's pop) is the second
   choice. The library line offers Rebuild all and Hide, or only the count
   while the queue runs, and the title page puts Rebuild beside PLAY. */
static void test_rebuild_prompt_reminder_and_banner(void) {
    static char dump[CASE_DUMP_CAP];
    NkUiConfig config;
    NkUi *ui;
    NkUiTextBackend text = screen_test_text_backend();
    PlayerUiRebuildModel prompt;
    PlayerUiRebuildModel reminder;
    PlayerUiAction action;
    char expect[96];
    const NkUiTheme *theme = nk_ui_theme_n1();
    memset(&prompt, 0, sizeof(prompt));
    prompt.text = "3 games were built by an older Nakagawa. Rebuild them to get this "
                  "version's fixes and new features.";
    prompt.logical_width = 1280.0f;
    prompt.logical_height = 800.0f;
    reminder = prompt;
    reminder.title = "Synthetic Outdated Fixture";
    reminder.text = "This game was built by an older Nakagawa. Rebuild it for the latest fixes.";
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create the rebuild prompt UI");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_rebuild(ui, &prompt);
        (void)end_frame(ui);
    }
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "3 games were built by an older Nakagawa. Rebuild them") != NULL,
          "the prompt names the count");
    (void)snprintf(expect, sizeof(expect), "\"REBUILD ALL\"");
    CHECK(strstr(dump, expect) != NULL && strstr(dump, "\"LATER\"") != NULL,
          "the prompt offers Rebuild all and Later");
    nk_ui_destroy(ui);
    CHECK(rebuild_op_is(activate_rebuild_button(PLAYER_UI_ID_REBUILD_PRIMARY, &prompt),
                        PLAYER_UI_REBUILD_ALL), "Rebuild all rebuilds them");
    CHECK(rebuild_op_is(activate_rebuild_button(PLAYER_UI_ID_REBUILD_SECOND, &prompt),
                        PLAYER_UI_REBUILD_LATER), "Later leaves them");
    CHECK(rebuild_op_is(activate_rebuild_button(PLAYER_UI_ID_REBUILD_PRIMARY, &reminder),
                        PLAYER_UI_REBUILD_NOW), "Rebuild now rebuilds the game");
    CHECK(rebuild_op_is(activate_rebuild_button(PLAYER_UI_ID_REBUILD_SECOND, &reminder),
                        PLAYER_UI_REBUILD_PLAY_ANYWAY), "Play anyway plays it");
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create the launch reminder UI");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);
    nk_ui_focus(ui, PLAYER_UI_ID_REBUILD_PRIMARY);
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_rebuild(ui, &reminder);
        (void)end_frame(ui);
    }
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "\"Synthetic Outdated Fixture\"") != NULL &&
              strstr(dump, "Rebuild it for the latest fixes.") != NULL,
          "the reminder names the game and says why");
    (void)snprintf(expect, sizeof(expect), "\"REBUILD NOW\"");
    CHECK(strstr(dump, expect) != NULL && strstr(dump, "\"PLAY ANYWAY\"") != NULL,
          "the reminder offers Rebuild now and Play anyway");
    CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_REBUILD_PRIMARY, "Rebuild now is the main action");
    nk_ui_destroy(ui);
    {
        NkUiRouter *router = nk_ui_router_create();
        NkUiEvent back;
        CHECK(router != NULL, "router allocates");
        if (router == NULL) return;
        memset(&back, 0, sizeof(back));
        back.type = NK_UI_EV_BACK;
        CHECK(nk_ui_router_push(router, PLAYER_UI_ROUTE_TITLE) &&
                  nk_ui_router_push(router, PLAYER_UI_ROUTE_REBUILD) &&
                  nk_ui_router_handle_event(router, &back) &&
                  nk_ui_router_current(router) == PLAYER_UI_ROUTE_TITLE,
              "Back closes the reminder over the title page");
        nk_ui_router_destroy(router);
    }

    /* The library line. */
    {
        PlayerUiTitle titles[1];
        PlayerUiLibraryModel library;
        memset(titles, 0, sizeof(titles));
        titles[0].title = "Synthetic Outdated Fixture";
        titles[0].disc_id = "TEST00006";
        titles[0].library_status = "Older build";
        memset(&library, 0, sizeof(library));
        library.titles = titles;
        library.title_count = 1u;
        library.columns = 4u;
        library.page_size = 8u;
        library.logical_width = 1280.0f;
        library.logical_height = 800.0f;
        library.rebuild_notice = "1 game was built by an older Nakagawa.";
        library.rebuild_notice_offers_all = true;
        action = activate_library_button(PLAYER_UI_ID_LIBRARY_REBUILD_ALL, &library);
        CHECK(rebuild_op_is(action, PLAYER_UI_REBUILD_ALL), "the library's Rebuild all");
        action = activate_library_button(PLAYER_UI_ID_LIBRARY_REBUILD_HIDE, &library);
        CHECK(rebuild_op_is(action, PLAYER_UI_REBUILD_HIDE_BANNER), "the library's Hide");
        ui = screen_ui_create(&config);
        CHECK(ui != NULL, "create the library line UI");
        if (ui == NULL) return;
        set_test_viewport(ui, 1280, 800);
        for (int frame = 0; frame < 2; ++frame) {
            nk_ui_begin(ui, 0.0);
            (void)player_ui_screen_library(ui, &library);
            (void)end_frame(ui);
        }
        (void)dump_frame(ui, dump, sizeof(dump));
        (void)snprintf(expect, sizeof(expect), "%08X \"1 game was built by an older Nakagawa.\"",
                       (unsigned)theme->warning);
        CHECK(strstr(dump, expect) != NULL, "the library says so, in the warning colour");
        CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_LIBRARY_ITEM(0u),
              "the first card keeps the default focus");
        library.rebuild_notice = "Rebuilding 2 of 5";
        library.rebuild_notice_offers_all = false;
        for (int frame = 0; frame < 2; ++frame) {
            nk_ui_begin(ui, 0.0);
            (void)player_ui_screen_library(ui, &library);
            (void)end_frame(ui);
        }
        (void)dump_frame(ui, dump, sizeof(dump));
        CHECK(strstr(dump, "\"Rebuilding 2 of 5\"") != NULL &&
                  strstr(dump, "\"REBUILD ALL\"") == NULL,
              "while the queue runs the library shows its count, not Rebuild all");
        nk_ui_destroy(ui);
    }

    /* The title page: PLAY stays the main action, Rebuild beside it. */
    {
        PlayerUiTitle title;
        PlayerUiTitleModel detail;
        memset(&title, 0, sizeof(title));
        title.title = "Synthetic Outdated Fixture";
        title.disc_id = "TEST00006";
        title.library_status = "Older build";
        title.library_status_detail = "Built by an older Nakagawa. Rebuild for the latest fixes.";
        title.primary_action_label = "PLAY";
        title.primary_action = PLAYER_UI_PRIMARY_PLAY;
        title.primary_action_enabled = true;
        title.package_state = PLAYER_UI_PACKAGE_READY;
        title.rebuild_offered = true;
        memset(&detail, 0, sizeof(detail));
        detail.title = &title;
        detail.title_index = 3u;
        detail.logical_width = 1280.0f;
        detail.logical_height = 800.0f;
        action = activate_title_button(PLAYER_UI_ID_TITLE_REBUILD, &detail);
        CHECK(rebuild_op_is(action, PLAYER_UI_REBUILD_TITLE) && action.title_index == 3u,
              "the title page's Rebuild rebuilds that game");
        action = activate_title_button(PLAYER_UI_ID_TITLE_PRIMARY, &detail);
        CHECK(action.kind == PLAYER_UI_ACTION_PRIMARY &&
                  action.primary == PLAYER_UI_PRIMARY_PLAY,
              "an older build still plays");
        ui = screen_ui_create(&config);
        CHECK(ui != NULL, "create the older-build title UI");
        if (ui == NULL) return;
        set_test_viewport(ui, 1280, 800);
        for (int frame = 0; frame < 2; ++frame) {
            nk_ui_begin(ui, 0.0);
            (void)player_ui_screen_title(ui, &detail);
            (void)end_frame(ui);
        }
        (void)dump_frame(ui, dump, sizeof(dump));
        CHECK(strstr(dump, "Built by an older Nakagawa. Rebuild for the latest fixes.") != NULL,
              "the package card gives the label");
        CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_TITLE_PRIMARY, "PLAY keeps the default focus");
        title.rebuild_offered = false;
        for (int frame = 0; frame < 2; ++frame) {
            nk_ui_begin(ui, 0.0);
            (void)player_ui_screen_title(ui, &detail);
            (void)end_frame(ui);
        }
        (void)dump_frame(ui, dump, sizeof(dump));
        CHECK(strstr(dump, "\"REBUILD\"") == NULL, "a current package offers no Rebuild");
        nk_ui_destroy(ui);
    }
}

static PlayerUiAction activate_queue_button(NkUiId id, const PlayerUiQueueModel *model) {
    NkUiConfig config;
    NkUiEvent activate;
    NkUi *ui;
    PlayerUiAction result = {PLAYER_UI_ACTION_NONE, PLAYER_UI_PRIMARY_NONE, 0u, -1};
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    ui = screen_ui_create(&config);
    if (ui == NULL) return result;
    set_test_viewport(ui, 1280, 800);
    /* One frame lays the rows out, so the focus lands on a drawn button. */
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_queue(ui, model);
    (void)end_frame(ui);
    nk_ui_focus(ui, id);
    memset(&activate, 0, sizeof(activate));
    activate.type = NK_UI_EV_ACTIVATE;
    activate.down = true;
    nk_ui_push_event(ui, &activate);
    nk_ui_begin(ui, 0.0);
    result = player_ui_screen_queue(ui, model);
    (void)end_frame(ui);
    nk_ui_destroy(ui);
    return result;
}

static bool queue_op_is(PlayerUiAction action, PlayerUiQueueOp op, size_t title_index) {
    return action.kind == PLAYER_UI_ACTION_QUEUE && (PlayerUiQueueOp)action.primary == op &&
           action.title_index == title_index;
}

/* The build queue: the queue screen lists the one building first, then the
   games that wait with Up, Down and Remove, a page at a time, and one Pause or
   Resume button; the library line opens it; the title page offers Add to queue beside
   BUILD PACKAGE and Remove from queue while the game waits; the build card
   says how many follow. */
static void test_build_queue_screens(void) {
    static char dump[CASE_DUMP_CAP];
    static const PlayerUiQueueRow rows[3] = {
        {"Synthetic Showcase Scene", "Building 40%", 4u, true, false, false},
        {"Synthetic Showcase Breakout", "Next", 5u, false, false, true},
        {"Synthetic Experimental Fixture", "Waiting", 6u, false, true, false}
    };
    NkUiConfig config;
    NkUi *ui;
    NkUiTextBackend text = screen_test_text_backend();
    PlayerUiQueueModel queue;
    PlayerUiAction action;
    char expect[128];
    const NkUiTheme *theme = nk_ui_theme_n1();
    memset(&queue, 0, sizeof(queue));
    queue.rows = rows;
    queue.row_count = 3u;
    queue.total = 3u;
    queue.logical_width = 1280.0f;
    queue.logical_height = 800.0f;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create the build queue UI");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_queue(ui, &queue);
        (void)end_frame(ui);
    }
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "\"3 games in the queue\"") != NULL, "the queue names its count");
    {
        const char *building = strstr(dump, "\"Synthetic Showcase Scene\"");
        const char *next = strstr(dump, "\"Synthetic Showcase Breakout\"");
        const char *waiting = strstr(dump, "\"Synthetic Experimental Fixture\"");
        CHECK(building != NULL && next != NULL && waiting != NULL && building < next &&
                  next < waiting,
              "the queue lists the one building first, then the rest in build order");
    }
    (void)snprintf(expect, sizeof(expect), "%08X \"BUILDING 40%%\"",
                   (unsigned)theme->accent_dark);
    CHECK(strstr(dump, expect) != NULL, "the one building shows its progress in brand blue");
    CHECK(strstr(dump, "\"NEXT\"") != NULL && strstr(dump, "\"WAITING\"") != NULL,
          "each game that waits says whether it is next");
    CHECK(strstr(dump, "One game builds at a time, in this order.") != NULL,
          "the queue says it builds one game at a time");
    CHECK(strstr(dump, "\"PAGE\"") == NULL && strstr(dump, "\"RESUME\"") == NULL &&
              strstr(dump, "\"LATER GAMES\"") == NULL,
          "one page and a running queue need no pager and no Resume");
    CHECK(strstr(dump, "\"PAUSE\"") != NULL, "a running queue offers Pause");
    CHECK(strstr(dump, "One build at a time, so this PC stays usable.") != NULL,
          "a running queue's hint says one build runs at a time");
    nk_ui_destroy(ui);
    CHECK(queue_op_is(activate_queue_button(PLAYER_UI_ID_QUEUE_PAUSE, &queue),
                      PLAYER_UI_QUEUE_PAUSE, 0u), "Pause pauses a running queue");

    /* Paused by the person while a game builds: the title, the lead and the
       hint say so, and the same button resumes. */
    queue.held = true;
    queue.building = true;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create the held build queue UI");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_queue(ui, &queue);
        (void)end_frame(ui);
    }
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "\"Paused: 3 games in the queue\"") != NULL,
          "a paused queue says so in its title");
    CHECK(strstr(dump, "The current build finishes, then the queue waits.") != NULL,
          "a paused queue says the current build finishes first");
    CHECK(strstr(dump, "Paused after this build. Resume starts the next game.") != NULL,
          "a paused queue's hint says so");
    CHECK(strstr(dump, "\"RESUME\"") != NULL && strstr(dump, "\"PAUSE\"") == NULL,
          "a paused queue's one button is Resume");
    nk_ui_destroy(ui);
    CHECK(queue_op_is(activate_queue_button(PLAYER_UI_ID_QUEUE_PAUSE, &queue),
                      PLAYER_UI_QUEUE_RESUME, 0u), "Resume goes on with a paused queue");
    queue.held = false;
    queue.building = false;

    CHECK(queue_op_is(activate_queue_button(PLAYER_UI_ID_QUEUE_DOWN_BASE + 1u, &queue),
                      PLAYER_UI_QUEUE_LATER, 5u), "Down moves that game one place later");
    CHECK(queue_op_is(activate_queue_button(PLAYER_UI_ID_QUEUE_UP_BASE + 2u, &queue),
                      PLAYER_UI_QUEUE_EARLIER, 6u), "Up moves that game one place earlier");
    CHECK(queue_op_is(activate_queue_button(PLAYER_UI_ID_QUEUE_REMOVE_BASE + 2u, &queue),
                      PLAYER_UI_QUEUE_REMOVE, 6u), "Remove takes that game out");
    CHECK(activate_queue_button(PLAYER_UI_ID_QUEUE_UP_BASE + 1u, &queue).kind ==
              PLAYER_UI_ACTION_NONE,
          "the next game cannot move past the one building");
    CHECK(activate_queue_button(PLAYER_UI_ID_QUEUE_DOWN_BASE + 2u, &queue).kind ==
              PLAYER_UI_ACTION_NONE, "the last game cannot move later");
    CHECK(activate_queue_button(PLAYER_UI_ID_QUEUE_REMOVE_BASE + 0u, &queue).kind ==
              PLAYER_UI_ACTION_NONE,
          "the one building has no Remove (Cancel build stops it)");
    CHECK(activate_queue_button(PLAYER_UI_ID_QUEUE_BACK, &queue).kind == PLAYER_UI_ACTION_BACK,
          "Back leaves the queue");

    CHECK(flow_case_fits(FLOW_PAGE_QUEUE_TOOLS_CANCELLED, 960, 540, dump, sizeof(dump)),
          "the cancelled tools question fits on the queue screen");
    CHECK(dump_says(dump, "You cancelled the build tools request. Resume asks again for the same game."),
          "the queue explains the cancelled tools request and retry for the same game");
    CHECK(!dump_says(dump, "Resume starts the next game."),
          "the cancelled tools hint does not promise the next game");

    /* Paused, on the second of three pages. */
    queue.paused = true;
    queue.first_row = 4u;
    queue.total = 9u;
    CHECK(queue_op_is(activate_queue_button(PLAYER_UI_ID_QUEUE_PAUSE, &queue),
                      PLAYER_UI_QUEUE_RESUME, 0u), "Resume starts a paused queue");
    CHECK(queue_op_is(activate_queue_button(PLAYER_UI_ID_QUEUE_PAGE_BACK, &queue),
                      PLAYER_UI_QUEUE_PAGE_BACK, 0u), "Earlier games turns back a page");
    CHECK(queue_op_is(activate_queue_button(PLAYER_UI_ID_QUEUE_PAGE_NEXT, &queue),
                      PLAYER_UI_QUEUE_PAGE_NEXT, 0u), "Later games turns on a page");
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create the paused build queue UI");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_queue(ui, &queue);
        (void)end_frame(ui);
    }
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "\"GAMES 5-7 OF 9, IN BUILD ORDER\"") != NULL,
          "a page names which games it shows");
    (void)snprintf(expect, sizeof(expect), "%08X \"A build could not start.",
                   (unsigned)theme->warning);
    CHECK(strstr(dump, expect) != NULL, "a paused queue says why, in the warning colour");
    CHECK(strstr(dump, "\"RESUME\"") != NULL, "a paused queue offers Resume");
    nk_ui_destroy(ui);
    {
        NkUiRouter *router = nk_ui_router_create();
        NkUiEvent back;
        CHECK(router != NULL, "router allocates");
        if (router == NULL) return;
        memset(&back, 0, sizeof(back));
        back.type = NK_UI_EV_BACK;
        CHECK(nk_ui_router_current(router) == PLAYER_UI_ROUTE_LIBRARY &&
                  nk_ui_router_push(router, PLAYER_UI_ROUTE_QUEUE) &&
                  nk_ui_router_handle_event(router, &back) &&
                  nk_ui_router_current(router) == PLAYER_UI_ROUTE_LIBRARY,
              "Back (Esc or B) closes the queue over the library");
        nk_ui_router_destroy(router);
    }

    /* The library line opens the queue, and keeps the first card's focus. */
    {
        PlayerUiTitle titles[1];
        PlayerUiLibraryModel library;
        memset(titles, 0, sizeof(titles));
        titles[0].title = "Synthetic Showcase Breakout";
        titles[0].disc_id = "TEST00008";
        titles[0].library_status = "Queued 2 of 3";
        memset(&library, 0, sizeof(library));
        library.titles = titles;
        library.title_count = 1u;
        library.columns = 4u;
        library.page_size = 8u;
        library.logical_width = 1280.0f;
        library.logical_height = 800.0f;
        library.rebuild_notice = "Building 1 of 3";
        library.rebuild_notice_offers_queue = true;
        action = activate_library_button(PLAYER_UI_ID_LIBRARY_QUEUE, &library);
        CHECK(queue_op_is(action, PLAYER_UI_QUEUE_OPEN, 0u), "the library's Queue opens it");
        ui = screen_ui_create(&config);
        CHECK(ui != NULL, "create the library queue line UI");
        if (ui == NULL) return;
        set_test_viewport(ui, 1280, 800);
        for (int frame = 0; frame < 2; ++frame) {
            nk_ui_begin(ui, 0.0);
            (void)player_ui_screen_library(ui, &library);
            (void)end_frame(ui);
        }
        (void)dump_frame(ui, dump, sizeof(dump));
        CHECK(strstr(dump, "\"Building 1 of 3\"") != NULL && strstr(dump, "\"QUEUE\"") != NULL,
              "the library line shows the queue's count and Queue");
        CHECK(strstr(dump, "\"QUEUED 2 OF 3\"") != NULL, "a queued card shows its place");
        CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_LIBRARY_ITEM(0u),
              "the first card keeps the default focus");
        nk_ui_destroy(ui);
    }

    /* The title page: BUILD PACKAGE stays the main action; Add to queue sits
       beside it, and becomes Remove from queue while the game waits. */
    {
        PlayerUiTitle title = k_titles[1];
        PlayerUiTitleModel detail;
        title.queue_add_offered = true;
        memset(&detail, 0, sizeof(detail));
        detail.title = &title;
        detail.title_index = 5u;
        detail.logical_width = 1280.0f;
        detail.logical_height = 800.0f;
        action = activate_title_button(PLAYER_UI_ID_TITLE_QUEUE, &detail);
        CHECK(queue_op_is(action, PLAYER_UI_QUEUE_ADD, 5u), "Add to queue queues that game");
        action = activate_title_button(PLAYER_UI_ID_TITLE_PRIMARY, &detail);
        CHECK(action.kind == PLAYER_UI_ACTION_PRIMARY &&
                  action.primary == PLAYER_UI_PRIMARY_BUILD,
              "BUILD PACKAGE still builds it now");
        ui = screen_ui_create(&config);
        CHECK(ui != NULL, "create the Add to queue title UI");
        if (ui == NULL) return;
        set_test_viewport(ui, 1280, 800);
        for (int frame = 0; frame < 2; ++frame) {
            nk_ui_begin(ui, 0.0);
            (void)player_ui_screen_title(ui, &detail);
            (void)end_frame(ui);
        }
        (void)dump_frame(ui, dump, sizeof(dump));
        {
            const char *build = strstr(dump, "\"BUILD PACKAGE\"");
            const char *add = strstr(dump, "\"ADD TO QUEUE\"");
            CHECK(build != NULL && add != NULL && build < add,
                  "Add to queue sits after BUILD PACKAGE");
        }
        CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_TITLE_PRIMARY,
              "BUILD PACKAGE keeps the default focus");
        title.queue_add_offered = false;
        title.queue_remove_offered = true;
        title.library_status = "Queued 2 of 3";
        title.library_status_detail = "Place in the build queue: 2 of 3. Waiting in the "
                                      "build queue. It builds when its turn comes.";
        for (int frame = 0; frame < 2; ++frame) {
            nk_ui_begin(ui, 0.0);
            (void)player_ui_screen_title(ui, &detail);
            (void)end_frame(ui);
        }
        (void)dump_frame(ui, dump, sizeof(dump));
        CHECK(strstr(dump, "\"REMOVE FROM QUEUE\"") != NULL &&
                  strstr(dump, "\"ADD TO QUEUE\"") == NULL,
              "a game that waits offers Remove from queue");
        CHECK(strstr(dump, "Place in the build queue: 2 of 3.") != NULL,
              "the package card gives its place in the queue");
        nk_ui_destroy(ui);
        action = activate_title_button(PLAYER_UI_ID_TITLE_QUEUE, &detail);
        CHECK(queue_op_is(action, PLAYER_UI_QUEUE_REMOVE, 5u),
              "Remove from queue takes that game out");
    }

    /* The build card says how many games the queue builds after this one. */
    {
        PlayerUiBuildModel build;
        memset(&build, 0, sizeof(build));
        build.title_line = "Synthetic Showcase Scene (TEST00007)";
        build.stage = 2;
        build.fraction = 0.25f;
        build.message = "Compiling part 4 of 12";
        build.queue_line = "Then 2 more games from the build queue.";
        build.logical_width = 1280.0f;
        build.logical_height = 800.0f;
        ui = screen_ui_create(&config);
        CHECK(ui != NULL, "create the build card UI");
        if (ui == NULL) return;
        set_test_viewport(ui, 1280, 800);
        for (int frame = 0; frame < 2; ++frame) {
            nk_ui_begin(ui, 0.0);
            (void)player_ui_screen_build(ui, &build);
            (void)end_frame(ui);
        }
        (void)dump_frame(ui, dump, sizeof(dump));
        (void)snprintf(expect, sizeof(expect), "%08X \"Then 2 more games from the build queue.\"",
                       (unsigned)theme->muted);
        CHECK(strstr(dump, expect) != NULL, "the build card names what the queue builds next");
        build.built = true;
        for (int frame = 0; frame < 2; ++frame) {
            nk_ui_begin(ui, 0.0);
            (void)player_ui_screen_build(ui, &build);
            (void)end_frame(ui);
        }
        (void)dump_frame(ui, dump, sizeof(dump));
        CHECK(strstr(dump, "from the build queue") == NULL,
              "a written package's card drops the queue line");
        nk_ui_destroy(ui);
    }
}

static bool disc_verify_op_is(PlayerUiAction action, PlayerUiDiscVerifyOp op) {
    return action.kind == PLAYER_UI_ACTION_DISC_VERIFY &&
           (PlayerUiDiscVerifyOp)action.primary == op;
}

/* Disc verification: the library's line shows an added image's check with
   Cancel, or one that could not finish with Hide, and never takes the default
   focus from the first card; the card's badge names the tier; the title page
   says what it means; and removing one of two images of a disc ID says its
   files stay. */
static void test_disc_verify_line_badge_and_note(void) {
    static char dump[CASE_DUMP_CAP];
    NkUiConfig config;
    NkUi *ui;
    NkUiTextBackend text = screen_test_text_backend();
    PlayerUiAction action;
    char expect[96];
    const NkUiTheme *theme = nk_ui_theme_n1();
    PlayerUiTitle titles[1];
    PlayerUiLibraryModel library;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    memset(titles, 0, sizeof(titles));
    titles[0].title = "Synthetic Checked Fixture";
    titles[0].disc_id = "TEST70021";
    titles[0].library_status = "Ready";
    titles[0].badge = "Verified retail";
    memset(&library, 0, sizeof(library));
    library.titles = titles;
    library.title_count = 1u;
    library.columns = 4u;
    library.page_size = 8u;
    library.logical_width = 1280.0f;
    library.logical_height = 800.0f;
    library.verify_notice = "Checking disc image: 40%";
    library.verify_offers_cancel = true;
    action = activate_library_button(PLAYER_UI_ID_DISC_VERIFY_CANCEL, &library);
    CHECK(disc_verify_op_is(action, PLAYER_UI_DISC_VERIFY_CANCEL), "the check's Cancel");
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create the disc check line UI");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_library(ui, &library);
        (void)end_frame(ui);
    }
    (void)dump_frame(ui, dump, sizeof(dump));
    (void)snprintf(expect, sizeof(expect), "%08X \"Checking disc image: 40%%\"",
                   (unsigned)theme->muted);
    CHECK(strstr(dump, expect) != NULL, "the library shows the check's progress");
    CHECK(strstr(dump, "\"VERIFIED RETAIL\"") != NULL, "the card's badge names the tier");
    CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_LIBRARY_ITEM(0u),
          "the first card keeps the default focus");
    library.verify_notice = "A disc image could not be checked";
    library.verify_offers_cancel = false;
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_library(ui, &library);
        (void)end_frame(ui);
    }
    (void)dump_frame(ui, dump, sizeof(dump));
    (void)snprintf(expect, sizeof(expect), "%08X \"A disc image could not be checked\"",
                   (unsigned)theme->warning);
    CHECK(strstr(dump, expect) != NULL && strstr(dump, "\"CANCEL\"") == NULL,
          "a check that could not finish says so in the warning colour, with no Cancel");
    nk_ui_destroy(ui);
    action = activate_library_button(PLAYER_UI_ID_DISC_VERIFY_HIDE, &library);
    CHECK(disc_verify_op_is(action, PLAYER_UI_DISC_VERIFY_HIDE), "the line's Hide");

    /* The title page: the tier's sentence under its tags; PLAY keeps focus. */
    {
        PlayerUiTitle title;
        PlayerUiTitleModel detail;
        memset(&title, 0, sizeof(title));
        title.title = "Synthetic Checked Fixture";
        title.disc_id = "TEST70021";
        title.library_status = "Ready";
        title.badge = "Unknown dump";
        title.disc_check_note = "Disc check: not in the disc list. That doesn't mean it's bad: it "
                                "is only not shown to be retail, and its disc ID isn't one the "
                                "list names.";
        title.primary_action_label = "PLAY";
        title.primary_action = PLAYER_UI_PRIMARY_PLAY;
        title.primary_action_enabled = true;
        title.package_state = PLAYER_UI_PACKAGE_READY;
        memset(&detail, 0, sizeof(detail));
        detail.title = &title;
        detail.logical_width = 1280.0f;
        detail.logical_height = 800.0f;
        ui = screen_ui_create(&config);
        CHECK(ui != NULL, "create the checked title UI");
        if (ui == NULL) return;
        set_test_viewport(ui, 1280, 800);
        for (int frame = 0; frame < 2; ++frame) {
            nk_ui_begin(ui, 0.0);
            (void)player_ui_screen_title(ui, &detail);
            (void)end_frame(ui);
        }
        (void)dump_frame(ui, dump, sizeof(dump));
        CHECK(strstr(dump, "\"UNKNOWN DUMP\"") != NULL &&
                  strstr(dump, "That doesn't mean it's bad") != NULL,
              "the title page names the tier and what it means");
        CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_TITLE_PRIMARY, "PLAY keeps the default focus");
        nk_ui_destroy(ui);
    }

    /* Removing one of two images of a disc ID: its files and saves stay. */
    {
        PlayerUiRemoveModel remove;
        memset(&remove, 0, sizeof(remove));
        remove.title = "Synthetic Checked Fixture";
        remove.disc_id = "TEST70021";
        remove.files_shared = true;
        remove.logical_width = 1280.0f;
        remove.logical_height = 800.0f;
        ui = screen_ui_create(&config);
        CHECK(ui != NULL, "create the shared removal UI");
        if (ui == NULL) return;
        set_test_viewport(ui, 1280, 800);
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_remove(ui, &remove);
        (void)end_frame(ui);
        (void)dump_frame(ui, dump, sizeof(dump));
        CHECK(strstr(dump, "image of this disc in your library uses them.") != NULL &&
                  !dump_says(dump, "No saves are listed for removal.") &&
                  !dump_says(dump, "no built files listed for removal") &&
                  !dump_says(dump, "This game has no saves.") &&
                  !dump_says(dump, "has not built anything"),
              "the dialog says the shared files and saves stay");
        nk_ui_destroy(ui);
    }
}

/* The walkthrough: three of the Controls page's binding buttons ended in
   "...". The words input_settings.c writes for the defaults and for any one
   input stay within PLAYER_UI_CONTROLLER_BINDING_CHARS, and a label that long
   shows whole at every launcher size. */
static void test_binding_labels_fit(void) {
    static char dump[CASE_DUMP_CAP];
    static const struct { int w; int h; } sizes[] = {
        {1280, 720}, {960, 540}, {1366, 705}, {853, 480}, {1920, 1080}
    };
    static char widest[PLAYER_UI_CONTROLLER_BINDING_CHARS + 1u];
    char caps[64];
    memset(widest, 'W', PLAYER_UI_CONTROLLER_BINDING_CHARS);
    widest[PLAYER_UI_CONTROLLER_BINDING_CHARS] = '\0';
    for (size_t s = 0u; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
        for (int keys = 0; keys < 2; ++keys) {
            const char *const *words = keys ? k_key_bindings : k_pad_bindings;
            CHECK(flow_case_fits(keys ? FLOW_CONTROLLER_KEYS : FLOW_CONTROLLER, sizes[s].w,
                                 sizes[s].h, dump, sizeof(dump)),
                  "the Controls page fits the window");
            for (size_t i = 0u; i < PLAYER_UI_CONTROLLER_BUTTONS; ++i) {
                size_t n = 0u;
                if (keys && i == 1u) continue; /* Start waits for a key in that case */
                caps[n++] = '"';
                for (const char *c = words[i]; *c != '\0' && n + 2u < sizeof(caps); ++c) {
                    caps[n++] = (*c >= 'a' && *c <= 'z') ? (char)(*c - 'a' + 'A') : *c;
                }
                caps[n++] = '"';
                caps[n] = '\0';
                CHECK(strstr(dump, caps) != NULL, "every default binding shows whole");
            }
        }
    }
    /* The widest label the words may take, in place of Select's binding. */
    k_pad_bindings_override = widest;
    for (size_t s = 0u; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
        bool fits = flow_case_fits(FLOW_CONTROLLER, sizes[s].w, sizes[s].h, dump, sizeof(dump));
        (void)snprintf(caps, sizeof(caps), "\"%s\"", widest);
        CHECK(fits && strstr(dump, caps) != NULL,
              "a binding of PLAYER_UI_CONTROLLER_BINDING_CHARS characters shows whole");
    }
    k_pad_bindings_override = NULL;
}

/* The walkthrough: the top bar's chip read "Controller · Letters, A south".
   It names the pad as a player would. */
static void test_input_chip_words(void) {
    CHECK(strcmp(nk_ui_input_label(NK_UI_PROMPT_KEYCAPS), "KEYBOARD AND MOUSE") == 0,
          "the keyboard chip");
    CHECK(strcmp(nk_ui_input_label(NK_UI_PROMPT_LETTERS_A_SOUTH), "XBOX-STYLE CONTROLLER") == 0,
          "A on the south button is an Xbox-style controller");
    CHECK(strcmp(nk_ui_input_label(NK_UI_PROMPT_LETTERS_A_EAST),
                 "NINTENDO-STYLE CONTROLLER") == 0,
          "A on the east button is a Nintendo-style controller");
    CHECK(strcmp(nk_ui_input_label(NK_UI_PROMPT_SHAPES), "PLAYSTATION-STYLE CONTROLLER") == 0,
          "shape labels are a PlayStation-style controller");
    CHECK(strcmp(nk_ui_input_label(NK_UI_PROMPT_NEUTRAL), "CONTROLLER") == 0,
          "any other pad is a controller");
}

/* Android is a phone, tablet, headset or handheld, not "this PC", and its window takes no
   dropped files: on it the launcher's main path says "this device" and offers no drop. The
   host comes in the model (nk_platform_host_kind at run time), so both wordings run here. */
/* The launcher draws inside the window's safe area (#3215): an Android app draws edge to edge,
   and a footer control under the 78 px gesture-navigation inset lost its taps to the system's
   back gesture. The area is scaled from window points to output pixels and rounded inward. */
static void test_safe_area_pixel_rect(void) {
    NkUiPixelRect r;
    /* A desktop window: the safe area is the whole window, so nothing moves. */
    r = player_ui_safe_pixel_rect(1280, 720, 1280, 720, (NkUiPixelRect){ 0, 0, 1280, 720 });
    CHECK(r.x0 == 0 && r.y0 == 0 && r.x1 == 1280 && r.y1 == 720, "a whole-window safe area");
    /* A phone in landscape, 2342 x 1080 pixels: a status-bar inset at the top and the
       gesture-navigation inset at the bottom. */
    r = player_ui_safe_pixel_rect(2342, 1080, 2342, 1080, (NkUiPixelRect){ 0, 161, 2342, 1002 });
    CHECK(r.x0 == 0 && r.y0 == 161 && r.x1 == 2342 && r.y1 == 1002,
          "the system-bar and gesture insets are left out");
    /* Points to pixels at 2x, with odd edges rounded inward. */
    r = player_ui_safe_pixel_rect(1000, 500, 1999, 1000, (NkUiPixelRect){ 31, 41, 969, 461 });
    CHECK(r.x0 == 62 && r.y0 == 82 && r.x1 == 1937 && r.y1 == 922,
          "scaled to the output and rounded inward");
    /* Out of range is kept inside the output; nothing left, or no size, is the whole. */
    r = player_ui_safe_pixel_rect(800, 600, 800, 600, (NkUiPixelRect){ -20, -5, 900, 700 });
    CHECK(r.x0 == 0 && r.y0 == 0 && r.x1 == 800 && r.y1 == 600, "kept inside the output");
    r = player_ui_safe_pixel_rect(800, 600, 800, 600, (NkUiPixelRect){ 400, 300, 400, 600 });
    CHECK(r.x0 == 0 && r.y0 == 0 && r.x1 == 800 && r.y1 == 600, "an empty safe area is the whole");
    r = player_ui_safe_pixel_rect(0, 600, 800, 600, (NkUiPixelRect){ 10, 10, 20, 20 });
    CHECK(r.x0 == 0 && r.y0 == 0 && r.x1 == 800 && r.y1 == 600, "a window with no size is the whole");
}

/* #4034: only a PC can find a PSP connected by USB, so on Android neither the game page's font
   note nor the wizard's Fonts step offers Get fonts from my PSP or tells the user to connect the
   PSP by USB. The note offers Choose font files, which asks for Settings > PSP fonts and its
   picker, and the step keeps Choose font files and Remove imported fonts. A PC keeps the search. */
static PlayerUiAction android_fonts_frame(NkUi *ui, const PlayerUiTitleModel *title,
                                          const PlayerUiWizardModel *wizard, NkUiId activate_id,
                                          char *dump, size_t dump_size) {
    PlayerUiAction result;
    if (activate_id != 0u) {
        NkUiEvent activate;
        nk_ui_focus(ui, activate_id);
        memset(&activate, 0, sizeof(activate));
        activate.type = NK_UI_EV_ACTIVATE;
        activate.down = true;
        nk_ui_push_event(ui, &activate);
    }
    nk_ui_begin(ui, 0.0);
    result = title != NULL ? player_ui_screen_title(ui, title) : player_ui_screen_wizard(ui, wizard);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, dump_size);
    return result;
}

static void test_android_inbox_page(void) {
    static const struct { NkInboxCopy copy; const char *words; } cases[] = {
        {NK_INBOX_PENDING, "Checking the package for this game."},
        {NK_INBOX_EMPTY, "Copy this game's packages and title-input-identities folders here."},
        {NK_INBOX_NESTED, "Move packages and title-input-identities up one folder."},
        {NK_INBOX_MISSING_IDENTITY, "Copy the title-input-identities folder again."},
        {NK_INBOX_MISSING_MANIFEST, "Copy the packages folder again to include the missing manifest."},
        {NK_INBOX_UNAVAILABLE, "This app can't import packages on this device."},
        {NK_INBOX_READY, "Choose Import and play to check the copied package."},
    };
    static const char folder[] = "Android/data/io.github.jstar269.nakagawa/files/package-import/";
    static char dump[CASE_DUMP_CAP];
    NkUiConfig config = {0};
    config.host = NK_UI_HOST_LAUNCHER;
    NkUiTextBackend text = screen_test_text_backend();
    config.text = &text;
    NkUi *ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create a UI for the inbox states");
    if (!ui) return;
    set_test_viewport(ui, 1280, 800);
    PlayerUiTitleModel model = {0};
    model.host = NK_HOST_ANDROID;
    model.build_unavailable = !title_page_can_build_here(model.host);
    model.logical_width = 1280.0f;
    model.logical_height = 800.0f;
    CHECK(!title_page_can_build_here(model.host) && title_page_can_build_here(NK_HOST_WINDOWS),
          "only the desktop offers a build for a missing package");
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        PlayerUiTitle game = k_titles[3];
        model.title = &game;
        model.inbox_folder = cases[i].copy == NK_INBOX_UNAVAILABLE ? NULL : folder;
        bool ready = cases[i].copy == NK_INBOX_READY;
        player_ui_package_action(&game, !model.build_unavailable, NK_RUNTIME_PACKAGE_MISSING, ready, false);
        player_ui_title_inbox(&game, cases[i].copy);
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_title(ui, &model);
        const NkUiDrawList *draw = end_frame(ui);
        CHECK(dump_frame(ui, dump, sizeof(dump)) && dump_says(dump, cases[i].words), cases[i].words);
        CHECK(draw_text_is(draw, NK_UI_ID(NK_UI_ID_SCREEN_TITLE, 0x0000D6u), folder) ==
                  (model.inbox_folder != NULL), "the inbox path is its own detail line when available");
        CHECK(!dump_says(dump, "Use Build for Android"), "inbox advice replaces generic transfer steps");
        CHECK(!strstr(dump, "BUILD PACKAGE") && (strstr(dump, "IMPORT AND PLAY") != NULL) == ready &&
                  game.primary_action_enabled == ready &&
                  game.primary_action == (ready ? PLAYER_UI_PRIMARY_PLAY : PLAYER_UI_PRIMARY_NONE),
              "only a complete copy offers Import and play, never Build package");
    }
    nk_ui_destroy(ui);
}

static void test_android_fonts_offer_no_psp_search(void) {
    NkUiTextBackend text = screen_test_text_backend();
    NkUiConfig config;
    NkUi *ui;
    PlayerUiTitleModel title;
    PlayerUiWizardModel wizard;
    PlayerUiAction act;
    static char dump[CASE_DUMP_CAP];
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create a UI for the font routes");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);

    memset(&title, 0, sizeof(title));
    title.title = &k_titles[6];
    title.title_index = 6u;
    title.logical_width = 1280.0f;
    title.logical_height = 800.0f;
    title.font_note_text = PLAYER_FONT_NOTE_TEXT;
    title.host = NK_HOST_ANDROID;
    (void)android_fonts_frame(ui, &title, NULL, 0u, dump, sizeof(dump));
    (void)android_fonts_frame(ui, &title, NULL, 0u, dump, sizeof(dump));
    CHECK(strstr(dump, "Text uses stand-in fonts.") != NULL &&
              strstr(dump, "\"CHOOSE FONT FILES\"") != NULL && strstr(dump, "\"HIDE\"") != NULL,
          "on Android the font note offers Choose font files and Hide");
    CHECK(strstr(dump, "GET FONTS FROM MY PSP") == NULL,
          "on Android the font note never offers Get fonts from my PSP");
    act = android_fonts_frame(ui, &title, NULL, PLAYER_UI_ID_TITLE_FONT_NOTE_CHOOSE, dump,
                              sizeof(dump));
    CHECK(act.kind == PLAYER_UI_ACTION_FONT_NOTE_CHOOSE_FONTS && act.title_index == 6u,
          "on Android the font note's Choose font files asks for the fonts page's picker");
    act = android_fonts_frame(ui, &title, NULL, PLAYER_UI_ID_TITLE_FONT_NOTE_GET, dump,
                              sizeof(dump));
    CHECK(act.kind != PLAYER_UI_ACTION_FONT_NOTE_GET_FONTS,
          "on Android nothing on the font note starts the search for a PSP");
    title.host = NK_HOST_WINDOWS;
    (void)android_fonts_frame(ui, &title, NULL, 0u, dump, sizeof(dump));
    (void)android_fonts_frame(ui, &title, NULL, 0u, dump, sizeof(dump));
    CHECK(strstr(dump, "\"GET FONTS FROM MY PSP\"") != NULL &&
              strstr(dump, "CHOOSE FONT FILES") == NULL,
          "a PC's font note keeps Get fonts from my PSP");
    act = android_fonts_frame(ui, &title, NULL, PLAYER_UI_ID_TITLE_FONT_NOTE_GET, dump,
                              sizeof(dump));
    CHECK(act.kind == PLAYER_UI_ACTION_FONT_NOTE_GET_FONTS,
          "a PC's font note still looks for a PSP");

    memset(&wizard, 0, sizeof(wizard));
    wizard.step = 4;
    wizard.logical_width = 1280.0f;
    wizard.logical_height = 800.0f;
    wizard.host = NK_HOST_ANDROID;
    (void)android_fonts_frame(ui, NULL, &wizard, 0u, dump, sizeof(dump));
    (void)android_fonts_frame(ui, NULL, &wizard, 0u, dump, sizeof(dump));
    CHECK(strstr(dump, "\"CHOOSE FONT FILES\"") != NULL &&
              strstr(dump, "\"REMOVE IMPORTED FONTS\"") != NULL,
          "on Android the Fonts step offers Choose font files and Remove imported fonts");
    CHECK(strstr(dump, "GET FONTS FROM MY PSP") == NULL &&
              strstr(dump, "Get fonts from my PSP") == NULL && strstr(dump, "by USB") == NULL &&
              strstr(dump, "this device") != NULL,
          "on Android the Fonts step neither offers nor names the search for a PSP by USB");
    act = android_fonts_frame(ui, NULL, &wizard, PLAYER_UI_ID_WIZARD_PSP_FONTS, dump,
                              sizeof(dump));
    CHECK(!(act.kind == PLAYER_UI_ACTION_WIZARD &&
            (PlayerUiWizardOp)act.primary == PLAYER_UI_WIZARD_PSP_FONTS),
          "on Android nothing on the Fonts step starts the search for a PSP");
    act = android_fonts_frame(ui, NULL, &wizard, PLAYER_UI_ID_WIZARD_IMPORT_FONTS, dump,
                              sizeof(dump));
    CHECK(act.kind == PLAYER_UI_ACTION_WIZARD &&
              (PlayerUiWizardOp)act.primary == PLAYER_UI_WIZARD_IMPORT_FONTS,
          "on Android the Fonts step's Choose font files opens the picker");
    wizard.host = NK_HOST_LINUX;
    (void)android_fonts_frame(ui, NULL, &wizard, 0u, dump, sizeof(dump));
    (void)android_fonts_frame(ui, NULL, &wizard, 0u, dump, sizeof(dump));
    CHECK(strstr(dump, "\"GET FONTS FROM MY PSP\"") != NULL && strstr(dump, "by USB") != NULL,
          "a PC's Fonts step keeps Get fonts from my PSP and its USB help");
    nk_ui_destroy(ui);
}

static void check_phone_setup_text(const char *dump) {
    static const char *const forbidden[] = {
        "PC", "computer", "drive", "Close other programs", "BUILD PACKAGE", "Reinstall",
        "build it there", "build the package next"
    };
    for (size_t i = 0; i < sizeof(forbidden) / sizeof(forbidden[0]); ++i) {
        CHECK(!dump_says(dump, forbidden[i]), forbidden[i]);
    }
}

/* #4869: exercise the same package decision the adapter makes, then draw it.
   A cached status detail normally takes precedence over the card's sentence. */
static void test_package_actions_by_host(NkUi *ui) {
    static const struct {
        NkHostKind host;
        bool can_build;
    } cases[] = {
        {NK_HOST_ANDROID, false}, {NK_HOST_WINDOWS, true}, {NK_HOST_LINUX, true},
        {NK_HOST_ANDROID, true} /* same device wording with local tools */
    };
    static const char advice[] =
        "Use Build for Android in Nakagawa on a desktop or laptop, then copy the package to this device.";
    static char dump[CASE_DUMP_CAP];
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const bool phone = cases[i].host == NK_HOST_ANDROID;
        const bool can_build = cases[i].can_build;
        PlayerUiTitle game = k_titles[1];
        PlayerUiTitleModel title = {0};
        PlayerUiWizardModel wizard = {0};
        PlayerUiDiscModel disc = {0};
        PlayerUiSettingsModel settings = {0};
        title.host = wizard.host = settings.host = cases[i].host;
        title.build_unavailable = wizard.build_unavailable = disc.build_unavailable =
            settings.build_unavailable = !can_build;
        title.logical_width = wizard.logical_width = disc.logical_width = settings.logical_width = 1280;
        title.logical_height = wizard.logical_height = disc.logical_height = settings.logical_height = 800;
        title.title = &game;
        game.library_status_detail = "Status: Not prepared";
        player_ui_package_action(&game, can_build, NK_RUNTIME_PACKAGE_MISSING, false, false);
        (void)android_fonts_frame(ui, &title, NULL, 0u, dump, sizeof(dump));
        if (!can_build) {
            CHECK(game.primary_action == PLAYER_UI_PRIMARY_NONE && !game.primary_action_enabled &&
                      strcmp(game.primary_action_label, "BUILD PACKAGE") != 0,
                  "a missing Android package has no build action or label");
            CHECK(dump_says(dump, advice) && dump_says(dump, "Status: Not prepared"),
                  "the phone explains the transfer alongside the package status");
            check_phone_setup_text(dump);
            PlayerUiAction act = android_fonts_frame(ui, &title, NULL, PLAYER_UI_ID_TITLE_PRIMARY,
                                                      dump, sizeof(dump));
            CHECK(act.kind != PLAYER_UI_ACTION_PRIMARY, "Confirm cannot start a phone build");
            player_ui_package_action(&game, can_build, NK_RUNTIME_PACKAGE_MISSING, true, false);
            (void)android_fonts_frame(ui, &title, NULL, 0u, dump, sizeof(dump));
            CHECK(dump_says(dump, "IMPORT AND PLAY") && !dump_says(dump, advice),
                  "an import arriving on the open card clears the transfer note");
            game = k_titles[1];
            player_ui_package_action(&game, can_build, NK_RUNTIME_PACKAGE_MISSING, false, false);
            (void)android_fonts_frame(ui, &title, NULL, 0u, dump, sizeof(dump));
            CHECK(dump_says(dump, advice), "a card without a diagnostic explains the transfer");
            player_ui_package_action(&game, can_build, NK_RUNTIME_PACKAGE_MISSING, true, false);
            (void)android_fonts_frame(ui, &title, NULL, 0u, dump, sizeof(dump));
            CHECK(dump_says(dump, "IMPORT AND PLAY") && !dump_says(dump, advice),
                  "an available import also replaces the default transfer sentence");
            game.library_status_detail = "Status: Not prepared";
            player_ui_package_action(&game, can_build, NK_RUNTIME_PACKAGE_MISSING, true, false);
            (void)android_fonts_frame(ui, &title, NULL, 0u, dump, sizeof(dump));
            CHECK(game.primary_action == PLAYER_UI_PRIMARY_PLAY && game.primary_action_enabled &&
                      dump_says(dump, "IMPORT AND PLAY") && !dump_says(dump, advice),
                  "an available package still imports without asking for a copy");
        } else {
            CHECK(game.primary_action == PLAYER_UI_PRIMARY_BUILD && game.primary_action_enabled &&
                      dump_says(dump, "BUILD PACKAGE") && dump_says(dump, "Status: Not prepared"),
                  "an available builder keeps Build and its status detail");
            game.library_status_detail = "";
            (void)android_fonts_frame(ui, &title, NULL, 0u, dump, sizeof(dump));
            CHECK(dump_says(dump, "The package for this game is not ready yet."),
                  "an available builder keeps the missing package sentence");
        }
        player_ui_package_action(&game, can_build, NK_RUNTIME_PACKAGE_STALE, false, false);
        CHECK(game.primary_action == (can_build ? PLAYER_UI_PRIMARY_BUILD : PLAYER_UI_PRIMARY_NONE) &&
                  !strcmp(game.primary_action_label, can_build ? "REBUILD PACKAGE" : ""),
              "a stale package needs a builder to rebuild");
        player_ui_package_action(&game, can_build, NK_RUNTIME_PACKAGE_INCOMPATIBLE, false, false);
        CHECK(game.primary_action == (can_build ? PLAYER_UI_PRIMARY_REBUILD : PLAYER_UI_PRIMARY_NONE) &&
                  !strcmp(game.primary_action_label, can_build ? "REBUILD PACKAGE" : ""),
              "an incompatible package needs a builder to replace it");

        disc.kind = PLAYER_UI_DISC_SUPPORTED;
        disc.iso_path = phone ? "data/imports/Game.iso" : "D:/Games/Game.iso";
        disc.copied = phone;
        if (disc.copied) memcpy(disc.copy_size, "1.77 GB", sizeof("1.77 GB"));
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_disc(ui, &disc);
        (void)end_frame(ui);
        (void)dump_frame(ui, dump, sizeof(dump));
        CHECK(dump_says(dump, !can_build ? "On Nakagawa's list. Add it to your library."
              : "On Nakagawa's list. Add it to your library, then build it there to play."),
              "the disc card describes what this host can do");
        if (phone) {
            CHECK(!dump_says(dump, "Your disc image stays where it is."),
                  "a picked Android import still says Your disc image stays where it is.");
            CHECK(dump_says(dump, "Nakagawa keeps its own copy (1.77 GB).") &&
                      dump_says(dump, "Once the game is in your library, you can delete the original file.") &&
                      dump_says(dump, "Nothing is uploaded."),
                  "the copied disc names its size and when the original can be deleted");
        } else {
            CHECK(dump_says(dump, "Your disc image stays where it is. Nothing is uploaded.") &&
                      !dump_says(dump, "delete the original"),
                  "a desktop file opened in place keeps the original privacy note");
        }
        if (!can_build) check_phone_setup_text(dump);

        /* A compressed import has no size for the picked file. Its expanded ISO
           can be larger. The same card can also open a local file in place. */
        disc.kind = PLAYER_UI_DISC_UNTESTED;
        disc.iso_path = phone ? "data/imports/Game.cso" : "D:/Games/Game.cso";
        disc.copy_size[0] = '\0';
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_disc(ui, &disc);
        (void)end_frame(ui);
        (void)dump_frame(ui, dump, sizeof(dump));
        CHECK(dump_says(dump, phone ? "Nakagawa keeps its own copy. Nothing is uploaded."
                                    : "Your disc image stays where it is. Nothing is uploaded.") &&
                  dump_says(dump, "delete the original file.") == phone,
              "an untested disc distinguishes a copy of unknown size from a file opened in place");

        if (phone && can_build) {
            (void)android_fonts_frame(ui, NULL, &wizard, 0u, dump, sizeof(dump));
            CHECK(dump_says(dump, "this device, and gets it ready to build and play.") &&
                      !dump_says(dump, "this PC"),
                  "a phone with tools can build and keeps the device wording");
        }
        wizard.step = 3;
        wizard.recorded = wizard.supported = true;
        (void)android_fonts_frame(ui, NULL, &wizard, 0u, dump, sizeof(dump));
        CHECK(dump_says(dump, !can_build ? "On Nakagawa's list. Add it to your library."
              : "On Nakagawa's compatibility list. Add it to your library, then build it there to play."),
              "Verify gives the right advice for a recorded disc");
        if (!can_build) check_phone_setup_text(dump);
        wizard.extracting = wizard.converting_package = true;
        (void)android_fonts_frame(ui, NULL, &wizard, 0u, dump, sizeof(dump));
        CHECK(dump_says(dump, phone
              ? "Nakagawa converts the PSN package to a disc image on this device only once."
              : "The PSN package is being turned back into its disc image on this PC. This happens once."),
              "the conversion note names the host");
        if (phone) check_phone_setup_text(dump);
        wizard.extracting = wizard.converting_package = false;
        wizard.step = 5;
        (void)android_fonts_frame(ui, NULL, &wizard, 0u, dump, sizeof(dump));
        CHECK(dump_says(dump, !can_build ? "\"Files copied\"" : "Files copied: build the package next") &&
                  dump_says(dump, !can_build ? advice : "The game is saved to your library. Open it there "
                                                       "and choose BUILD PACKAGE to make it playable."),
              "the last setup step gives a usable next step");
        if (!can_build) check_phone_setup_text(dump);

        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_settings(ui, &settings);
        (void)end_frame(ui);
        (void)dump_frame(ui, dump, sizeof(dump));
        CHECK((strstr(dump, "BUILD TOOLS AND CACHE") != NULL) == can_build,
              "Settings offers build tools only with a builder");
    }
}

/* These lines are shared by Android and desktop. Check the full English
   strings, including text below the scroll area or beyond a clamp. */
static void test_shared_device_words(void) {
    static const char *const lines[] = {
        NK_UI_EN_SHARED_DEVELOPER_DESCRIPTION,
        NK_UI_EN_SHARED_NICKNAME_DESCRIPTION,
        NK_UI_EN_SHARED_ONLINE_PLAY_CUSTOM_SERVER,
        NK_UI_EN_FORM_SERVER_ADDRESS_HELP,
        NK_UI_EN_SETTINGS_ONLINE_PLAY_NO_CONSOLE_ID,
        NK_UI_EN_SETTINGS_ONLINE_PLAY_CONSOLE_ID_FORMAT,
        NK_UI_EN_SETTINGS_ONLINE_CONSENT_CONSOLE_ID,
        NK_UI_EN_SETTINGS_ONLINE_CONSENT_UNSHARED_DATA,
        NK_UI_EN_DEVLOG_PRIVACY_NOTE,
        NK_UI_EN_REMOVE_SAVES_USAGE_FORMAT,
        NK_UI_EN_SETTINGS_UPDATE_LEAD,
        NK_UI_EN_SETTINGS_REPORT_LEAD,
        NK_UI_EN_SETTINGS_FACTORY_RESET_NO_USER_DATA,
    };
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); ++i) {
        CHECK(!strstr(lines[i], "this PC") && !strstr(lines[i], "your PC") &&
                  !strstr(lines[i], "PC's") && !strstr(lines[i], "computer"),
              lines[i]);
    }
}

static void test_host_words_on_android(void) {
    NkUiTextBackend text = screen_test_text_backend();
    NkUiConfig config;
    NkUi *ui;
    PlayerUiLibraryModel library;
    PlayerUiWizardModel wizard;
    PlayerUiTitleModel title;
    static char dump[CASE_DUMP_CAP];
    const char *frame;
    int step;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create a UI for the host's words");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);
    test_package_actions_by_host(ui);
    CHECK(player_ui_host_is_pc(NK_HOST_WINDOWS) && player_ui_host_is_pc(NK_HOST_LINUX) &&
              player_ui_host_is_pc(NK_HOST_MACOS) && !player_ui_host_is_pc(NK_HOST_ANDROID),
          "Windows, Linux and macOS are PCs; Android is not");

    memset(&library, 0, sizeof(library));
    library.logical_width = 1280.0f;
    library.logical_height = 800.0f;
    library.titles = k_demo_only_titles;
    library.title_count = sizeof(k_demo_only_titles) / sizeof(k_demo_only_titles[0]);
    library.page_size = player_ui_library_page_size_with_demos(1280.0f, 800.0f, 2u,
                                                               &library.columns);
    (void)library_frame_dump(ui, &library, NULL);
    frame = library_frame_dump(ui, &library, NULL);
    CHECK(strstr(frame, "ready to play on this PC.") != NULL &&
              strstr(frame, "Or drop an .iso onto this window.") != NULL &&
              strstr(frame, "\"TEST THIS PC\"") != NULL,
          "a PC's empty library says this PC and offers the drop");
    library.host = NK_HOST_ANDROID;
    (void)library_frame_dump(ui, &library, NULL);
    frame = library_frame_dump(ui, &library, NULL);
    CHECK(strstr(frame, "ready to play on this device.") != NULL &&
              strstr(frame, "this PC") == NULL && strstr(frame, "THIS PC") == NULL &&
              strstr(frame, "drop an .iso") == NULL && strstr(frame, "this window") == NULL &&
              strstr(frame, "\"TEST THIS DEVICE\"") != NULL,
          "on Android the empty library says this device and offers no drop");

    for (step = 0; step <= 2; ++step) { /* welcome, options, then choose a disc */
        memset(&wizard, 0, sizeof(wizard));
        wizard.step = step;
        wizard.logical_width = 1280.0f;
        wizard.logical_height = 800.0f;
        wizard.host = NK_HOST_ANDROID;
        wizard.build_unavailable = true;
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_wizard(ui, &wizard);
        (void)end_frame(ui);
        (void)dump_frame(ui, dump, sizeof(dump));
        CHECK(strstr(dump, "this PC") == NULL && strstr(dump, "A PC ") == NULL &&
                  strstr(dump, "this window") == NULL && strstr(dump, "drop an") == NULL,
              "on Android the wizard never says this PC, a PC or this window");
        if (step == 0) {
            CHECK(strstr(dump, "copies its files to this device.") != NULL &&
                      strstr(dump, "build and play") == NULL &&
                      strstr(dump, "Your games stay on this device.") != NULL &&
                      strstr(dump, "A device with a recent graphics driver") != NULL &&
                      strstr(dump, "Touch, a controller, or a keyboard and mouse") != NULL,
                  "on Android the welcome step names the device and its inputs");
        } else if (step == 1) {
            CHECK(dump_says(dump, NK_UI_EN_SHARED_DEVELOPER_DESCRIPTION),
                  "the Android wizard shows the shared developer log description");
        } else {
            CHECK(strstr(dump, "\"Choose a disc image below.\"") != NULL,
                  "on Android the choose step only says to choose");
        }
        wizard.host = NK_HOST_WINDOWS;
        wizard.build_unavailable = false;
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_wizard(ui, &wizard);
        (void)end_frame(ui);
        (void)dump_frame(ui, dump, sizeof(dump));
        if (step == 1) {
            CHECK(dump_says(dump, NK_UI_EN_SHARED_DEVELOPER_DESCRIPTION),
                  "the desktop wizard shows the shared developer log description");
        } else {
            CHECK(step == 0 ? strstr(dump, "Your games stay on this PC.") != NULL &&
                                  strstr(dump, "Keyboard and mouse, or a controller") != NULL
                            : strstr(dump, "or drop an .iso file onto this window.") != NULL,
                  "a PC's wizard keeps its words");
        }
    }

    memset(&title, 0, sizeof(title));
    title.title = &k_titles[0];
    title.logical_width = 1280.0f;
    title.logical_height = 800.0f;
    title.host = NK_HOST_ANDROID;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_title(ui, &title);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "Built for this device and ready to play.") != NULL &&
              strstr(dump, "this PC") == NULL,
          "on Android a ready package is built for this device");
    title.host = NK_HOST_WINDOWS;
    nk_ui_begin(ui, 0.0);
    (void)player_ui_screen_title(ui, &title);
    (void)end_frame(ui);
    (void)dump_frame(ui, dump, sizeof(dump));
    CHECK(strstr(dump, "Built for this PC and ready to play.") != NULL,
          "a PC's ready package is built for this PC");

    /* #4031: Settings, PSP fonts. A device copies the .pgf files to itself and chooses them;
       Get fonts from my PSP, which looks for a PSP among a PC's drives, is a PC's. */
    CHECK(dump_flow_case(FLOW_SETTINGS_FONTS_DEVICE, dump, sizeof(dump)) &&
              strstr(dump, "Download") != NULL && strstr(dump, "indexed") != NULL &&
              strstr(dump, "storage") != NULL && strstr(dump, "flash0:/font") != NULL &&
              strstr(dump, "\"CHOOSE FONT FILES\"") != NULL,
          "on Android PSP fonts says to copy the files to the device and choose them");
    CHECK(dump_flow_case(FLOW_SETTINGS_FONTS_DEVICE, dump, sizeof(dump)) &&
              strstr(dump, "this PC") == NULL && strstr(dump, "USB") == NULL &&
              strstr(dump, "GET FONTS FROM MY PSP") == NULL &&
              strstr(dump, "Get fonts from my PSP") == NULL,
          "on Android PSP fonts offers no PC folder and no Get fonts from my PSP");
    CHECK(dump_flow_case(FLOW_SETTINGS_FONTS, dump, sizeof(dump)) &&
              strstr(dump, "USB") != NULL && strstr(dump, "\"GET FONTS FROM MY PSP\"") != NULL &&
              strstr(dump, "\"CHOOSE FONT FILES\"") != NULL &&
              strstr(dump, "Download") == NULL && strstr(dump, "indexed") == NULL,
          "a PC's PSP fonts keeps its USB route and its folder on this PC");
    nk_ui_destroy(ui);

    /* The page's primary button is its main way in: Choose font files on a device, which
       has no Get fonts from my PSP, and Get fonts from my PSP on a PC. */
    for (int device = 0; device < 2; ++device) {
        const NkUiDrawList *draw = NULL;
        const NkUiTheme *theme;
        bool choose;
        bool get;
        memset(&config, 0, sizeof(config));
        config.host = NK_UI_HOST_LAUNCHER;
        config.text = &text;
        ui = screen_ui_create(&config);
        CHECK(ui != NULL, "create a UI for the PSP fonts buttons");
        if (ui == NULL) return;
        set_test_viewport(ui, 1280, 800);
        theme = nk_ui_theme(ui);
        for (int frame = 0; frame < 2; ++frame) {
            nk_ui_begin(ui, 0.0);
            (void)draw_flow_case(ui, device ? FLOW_SETTINGS_FONTS_DEVICE : FLOW_SETTINGS_FONTS);
            draw = end_frame(ui);
        }
        choose = find_command(draw, PLAYER_UI_ID_SETTINGS_IMPORT_FONTS, NK_UI_DRAW_RECTANGLE,
                              theme->accent_dark) != NULL;
        get = find_command(draw, PLAYER_UI_ID_SETTINGS_PSP_FONTS, NK_UI_DRAW_RECTANGLE,
                           theme->accent_dark) != NULL;
        CHECK(find_command(draw, PLAYER_UI_ID_SETTINGS_IMPORT_FONTS, NK_UI_DRAW_TEXT, 0u) != NULL,
              "PSP fonts draws Choose font files");
        if (device) {
            CHECK(choose && !get, "on Android Choose font files is the primary button");
        } else {
            CHECK(get && !choose, "on a PC Get fonts from my PSP is the primary button");
        }
        nk_ui_destroy(ui);
    }
}

/* With touch, the top bar's chip says TOUCH and the library's prompt bar offers FIND and
   SETTINGS as buttons, with no key glyphs, MOVE or OPEN: a tap on SETTINGS opens Settings
   as F1 and Start do. */
static void test_library_touch_prompts(void) {
    NkUiTextBackend text = screen_test_text_backend();
    NkUiConfig config;
    NkUiPrefs prefs;
    NkUi *ui;
    PlayerUiLibraryModel library;
    PlayerUiAction action;
    NkUiRect settings;
    NkUiEvent tap;
    const char *frame;
    /* The library's prompt bar, and its fourth prompt (nk_ui_prompt_bar's ids). */
    const NkUiId settings_prompt =
        nk_ui_child_id(NK_UI_ID(NK_UI_ID_SCREEN_LIBRARY, 0x000040u), 16u + 3u * 4u);
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create a UI for the touch prompts");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);
    memset(&library, 0, sizeof(library));
    library.logical_width = 1280.0f;
    library.logical_height = 800.0f;
    library.titles = k_titles;
    library.title_count = sizeof(k_titles) / sizeof(k_titles[0]);
    library.page_size = player_ui_library_page_size(1280.0f, 800.0f, &library.columns);
    memset(&prefs, 0, sizeof(prefs));
    prefs.reduce_motion = true;
    prefs.prompt_style = NK_UI_PROMPT_KEYCAPS;
    nk_ui_set_prefs(ui, &prefs);
    (void)library_frame_dump(ui, &library, NULL);
    frame = library_frame_dump(ui, &library, NULL);
    CHECK(strstr(frame, "\"KEYBOARD AND MOUSE\"") != NULL && strstr(frame, "\"MOVE\"") != NULL,
          "keys: the chip and the glyph prompts");
    CHECK(nk_ui_element_rect(ui, nk_ui_child_id(settings_prompt, 1u), &settings),
          "keys: SETTINGS has its key's glyph");
    prefs.touch = true;
    nk_ui_set_prefs(ui, &prefs);
    (void)library_frame_dump(ui, &library, NULL);
    frame = library_frame_dump(ui, &library, NULL);
    CHECK(strstr(frame, "\"TOUCH\"") != NULL && strstr(frame, "KEYBOARD AND MOUSE") == NULL,
          "touch: the chip says TOUCH");
    CHECK(strstr(frame, "\"FIND\"") != NULL && strstr(frame, "\"SETTINGS\"") != NULL &&
              strstr(frame, "\"MOVE\"") == NULL,
          "touch: FIND and SETTINGS are offered, MOVE is not");
    CHECK(!nk_ui_element_rect(ui, nk_ui_child_id(settings_prompt, 1u), &settings),
          "touch: no key glyph");
    CHECK(nk_ui_element_rect(ui, settings_prompt, &settings) && settings.y > 700.0f &&
              settings.x + settings.w <= 1280.0f,
          "touch: the SETTINGS button sits in the prompt bar at the bottom");
    memset(&tap, 0, sizeof(tap));
    tap.type = NK_UI_EV_POINTER;
    tap.x = settings.x + settings.w * 0.5f;
    tap.y = settings.y + settings.h * 0.5f;
    tap.down = true;
    nk_ui_push_event(ui, &tap);
    tap.down = false;
    nk_ui_push_event(ui, &tap);
    (void)library_frame_dump(ui, &library, &action);
    CHECK(action.kind == PLAYER_UI_ACTION_NONE, "the tap's own frame opens nothing yet");
    (void)library_frame_dump(ui, &library, &action);
    CHECK(action.kind == PLAYER_UI_ACTION_OPEN_SETTINGS, "the next frame opens Settings");
    nk_ui_destroy(ui);
}

/* The category -> player tier table in scr_title.c and the "Status words"
   table in docs/COMPATIBILITY.md say the same thing, row for row (#1297). */
static void test_tier_table_matches_the_docs(void) {
    static const struct { const char *category; const char *tier; } expected[] = {
        {"Works", "Perfect"},
        {"Partially works", "In-game"},
        {"Boots to a named boundary", "Title screen"},
        {"Not started", "Won't boot"},
        {"Not supported", "Won't boot"},
        {"Experimental", NULL},
        {"Untested", NULL},
        {"A word the docs never use", NULL},
        {NULL, NULL}
    };
    for (size_t i = 0u; i < sizeof(expected) / sizeof(expected[0]); ++i) {
        const char *word = player_ui_tier_word(player_ui_tier_for_category(expected[i].category));
        CHECK((word == NULL && expected[i].tier == NULL) ||
                  (word != NULL && expected[i].tier != NULL &&
                   strcmp(word, expected[i].tier) == 0),
              "a docs category maps to its player tier");
    }
    CHECK(player_ui_tier_word(PLAYER_UI_TIER_PLAYABLE) != NULL &&
              strcmp(player_ui_tier_word(PLAYER_UI_TIER_PLAYABLE), "Playable") == 0 &&
              strcmp(player_ui_tier_word(PLAYER_UI_TIER_MENU), "Menu") == 0 &&
              player_ui_tier_word(PLAYER_UI_TIER_NONE) == NULL,
          "every tier has its word, and no tier has none");

    FILE *docs = fopen("docs/COMPATIBILITY.md", "rb");
    CHECK(docs != NULL, "open docs/COMPATIBILITY.md from the repository root");
    if (docs == NULL) return;
    char line[1024];
    bool in_table = false;
    size_t rows = 0u;
    while (fgets(line, sizeof(line), docs) != NULL) {
        if (strncmp(line, "| Status | Player tier | Meaning |", 34u) == 0) {
            in_table = true;
            continue;
        }
        if (!in_table) continue;
        if (line[0] != '|') break;
        if (strncmp(line, "| :---", 6u) == 0) continue;
        char category[96];
        char tier[64];
        const char *a = line + 2;
        const char *b = strstr(a, " | ");
        if (b == NULL || (size_t)(b - a) >= sizeof(category)) break;
        memcpy(category, a, (size_t)(b - a));
        category[b - a] = '\0';
        const char *c = b + 3;
        const char *d = strstr(c, " | ");
        if (d == NULL || (size_t)(d - c) >= sizeof(tier)) break;
        memcpy(tier, c, (size_t)(d - c));
        tier[d - c] = '\0';
        const char *word = player_ui_tier_word(player_ui_tier_for_category(category));
        if (strcmp(tier, "No tier") == 0) {
            CHECK(word == NULL, "a docs row with no tier maps to no tier");
        } else {
            CHECK(word != NULL && strcmp(word, tier) == 0,
                  "a docs row's player tier matches scr_title.c");
        }
        ++rows;
    }
    fclose(docs);
    CHECK(rows == 6u, "the docs Status words table has its six rows");
}

/* One frame of the nickname editor; *draw, when not NULL, gets its draw list. */
static PlayerUiAction nickname_frame(NkUi *ui, const PlayerUiNicknameModel *model,
                                     const NkUiDrawList **draw) {
    PlayerUiAction action;
    const NkUiDrawList *list;
    nk_ui_begin(ui, 0.0);
    action = player_ui_screen_nickname(ui, model);
    list = end_frame(ui);
    if (draw != NULL) *draw = list;
    return action;
}

static void nickname_push(NkUi *ui, NkUiEventType type, NkUiNavDir dir) {
    NkUiEvent event;
    memset(&event, 0, sizeof(event));
    event.type = type;
    event.dir = dir;
    event.down = true;
    nk_ui_push_event(ui, &event);
}

/* Focuses `id` and presses confirm on it, as the pad's A does. */
static PlayerUiAction nickname_press(NkUi *ui, const PlayerUiNicknameModel *model, NkUiId id) {
    (void)nickname_frame(ui, model, NULL);
    nk_ui_focus(ui, id);
    nickname_push(ui, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    return nickname_frame(ui, model, NULL);
}

/* Where focus lands from `from` after one move in `dir`. */
static NkUiId nickname_move(NkUi *ui, const PlayerUiNicknameModel *model, NkUiId from,
                            NkUiNavDir dir) {
    (void)nickname_frame(ui, model, NULL);
    nk_ui_focus(ui, from);
    (void)nickname_frame(ui, model, NULL);
    nickname_push(ui, NK_UI_EV_NAV, dir);
    (void)nickname_frame(ui, model, NULL);
    return nk_ui_focused(ui);
}

static bool nickname_op(PlayerUiAction action, PlayerUiNicknameOp op) {
    return action.kind == PLAYER_UI_ACTION_NICKNAME && (unsigned)action.primary == (unsigned)op;
}

static bool nickname_dump_has(NkUi *ui, const PlayerUiNicknameModel *model, const char *needle) {
    static char dump[CASE_DUMP_CAP];
    (void)nickname_frame(ui, model, NULL);
    (void)dump_frame(ui, dump, sizeof(dump));
    return strstr(dump, needle) != NULL;
}

/* #2197: the nickname editor's on-screen keyboard. Its keys type, in the letter case
   Shift picks; Space and Delete; Done and Cancel (and Start and B) answer; the count
   follows the text; the 32-byte cap and the nickname rule hold for every way of typing;
   a key that cannot type is dimmed but keeps its focus stop; left and right stop at a
   row's ends, as the find box's keys do. Failing-before: the editor had no keys. */
static void test_nickname_keyboard(void) {
    const NkUiId key = PLAYER_UI_ID_NICKNAME_KEY_BASE;
    const NkUiId q = PLAYER_UI_ID_NICKNAME_KEY_BASE + UI_KEYBOARD_KEY_DEFAULT;
    NkUiConfig config;
    NkUiTextBackend text = screen_test_text_backend();
    NkUi *ui;
    char typed[NK_NICKNAME_MAX_BYTES + 1u] = "";
    UiKeyboard keyboard;
    PlayerUiNicknameModel model;
    PlayerUiAction action;
    const NkUiDrawList *draw = NULL;
    const NkUiTheme *theme;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create a context for the nickname keyboard");
    if (ui == NULL) return;
    theme = nk_ui_theme(ui);
    set_test_viewport(ui, 1280, 720);
    ui_keyboard_init(&keyboard, typed, NK_NICKNAME_MAX_BYTES, player_ui_nickname_accepts, NULL);
    memset(&model, 0, sizeof(model));
    model.keyboard = &keyboard;
    model.current = "Old name";
    model.logical_width = 1280.0f;
    model.logical_height = 720.0f;

    (void)nickname_frame(ui, &model, NULL);
    nk_ui_focus(ui, q);
    (void)nickname_frame(ui, &model, &draw);
    CHECK(nk_ui_focused(ui) == q &&
              find_command(draw, q, NK_UI_DRAW_BORDER, theme->focus) != NULL,
          "the keyboard's first letter takes focus, with the focus ring");
    CHECK(nickname_dump_has(ui, &model, "\"0 / 32 bytes\"") &&
              nickname_dump_has(ui, &model, "\"1\"") && nickname_dump_has(ui, &model, "\"q\"") &&
              nickname_dump_has(ui, &model, "\"!\"") &&
              nickname_dump_has(ui, &model, "\"SHIFT\"") &&
              nickname_dump_has(ui, &model, "\"SPACE\"") &&
              nickname_dump_has(ui, &model, "\"DELETE\"") &&
              nickname_dump_has(ui, &model, "\"CANCEL\"") &&
              nickname_dump_has(ui, &model, "\"DONE\"") &&
              nickname_dump_has(ui, &model, "\"Old name\""),
          "the editor shows the count, digits, letters, symbols, Shift, Space, Delete, "
          "Cancel and Done, and the nickname in use while nothing is typed");

    action = nickname_press(ui, &model, q);
    CHECK(nickname_op(action, PLAYER_UI_NICKNAME_EDITED) && strcmp(typed, "q") == 0,
          "a letter key types its letter");
    action = nickname_press(ui, &model, key + UI_KEYBOARD_KEY_SHIFT);
    CHECK(nickname_op(action, PLAYER_UI_NICKNAME_EDITED) && keyboard.shifted &&
              nickname_dump_has(ui, &model, "\"Q\""),
          "Shift turns the letters to upper case");
    (void)nickname_press(ui, &model, q);
    (void)nickname_press(ui, &model, key + UI_KEYBOARD_KEY_SPACE);
    /* Shift: the 0 key shows and types its second character, ~ (#1316). */
    (void)nickname_press(ui, &model, key + 9u);
    CHECK(strcmp(typed, "qQ ~") == 0 && nickname_dump_has(ui, &model, "\"~\""),
          "keys type in the case shown; Space types a space");
    action = nickname_press(ui, &model, key + UI_KEYBOARD_KEY_DELETE);
    CHECK(nickname_op(action, PLAYER_UI_NICKNAME_EDITED) && strcmp(typed, "qQ ") == 0 &&
              nickname_dump_has(ui, &model, "\"3 / 32 bytes\""),
          "Delete removes the last character, and the count follows");

    CHECK(nickname_move(ui, &model, key + 19u, NK_UI_DIR_RIGHT) == key + 19u &&
              nickname_move(ui, &model, q, NK_UI_DIR_LEFT) == q,
          "left and right stop at a row's ends, as the find box's keys do");
    CHECK(nickname_move(ui, &model, q, NK_UI_DIR_DOWN) == key + 20u &&
              nickname_move(ui, &model, key + 20u, NK_UI_DIR_UP) == q,
          "up and down move between rows");

    (void)nickname_frame(ui, &model, NULL);
    nickname_push(ui, NK_UI_EV_OPTIONS, NK_UI_DIR_NONE);
    (void)nickname_frame(ui, &model, NULL);
    CHECK(strcmp(typed, "qQ") == 0, "the pad's X deletes");
    nickname_push(ui, NK_UI_EV_DETAILS, NK_UI_DIR_NONE);
    (void)nickname_frame(ui, &model, NULL);
    CHECK(strcmp(typed, "qQ ") == 0, "the pad's Y types a space");
    nickname_push(ui, NK_UI_EV_TAB, NK_UI_DIR_RIGHT);
    (void)nickname_frame(ui, &model, NULL);
    CHECK(!keyboard.shifted, "L or R turns the letter case over");
    nickname_push(ui, NK_UI_EV_MENU, NK_UI_DIR_NONE);
    CHECK(nickname_op(nickname_frame(ui, &model, NULL), PLAYER_UI_NICKNAME_SAVE),
          "Start is Done");
    nickname_push(ui, NK_UI_EV_BACK, NK_UI_DIR_NONE);
    CHECK(nickname_op(nickname_frame(ui, &model, NULL), PLAYER_UI_NICKNAME_SKIP),
          "Back is Cancel");
    CHECK(nickname_op(nickname_press(ui, &model, PLAYER_UI_ID_NICKNAME_SAVE),
                      PLAYER_UI_NICKNAME_SAVE) &&
              nickname_op(nickname_press(ui, &model, PLAYER_UI_ID_NICKNAME_SKIP),
                          PLAYER_UI_NICKNAME_SKIP),
          "Done saves and Cancel cancels");

    {
        /* The mouse: a click (press and release on the same key) types it. */
        const NkUiDrawCmd *w;
        NkUiEvent pointer;
        (void)snprintf(typed, sizeof(typed), "%s", "");
        nk_ui_focus(ui, q);
        (void)nickname_frame(ui, &model, &draw);
        w = find_command(draw, key + 11u, NK_UI_DRAW_BORDER, 0u);
        CHECK(w != NULL, "the w key is drawn");
        if (w != NULL) {
            memset(&pointer, 0, sizeof(pointer));
            pointer.type = NK_UI_EV_POINTER;
            pointer.x = 0.5f * (float)(w->bounds[0] + w->bounds[2]);
            pointer.y = 0.5f * (float)(w->bounds[1] + w->bounds[3]);
            pointer.down = true;
            nk_ui_push_event(ui, &pointer);
            (void)nickname_frame(ui, &model, NULL);
            pointer.down = false;
            nk_ui_push_event(ui, &pointer);
            action = nickname_frame(ui, &model, NULL);
            CHECK(nickname_op(action, PLAYER_UI_NICKNAME_EDITED) && strcmp(typed, "w") == 0 &&
                      nk_ui_focused(ui) == key + 11u,
                  "a mouse click on a key types it");
        }
    }

    /* The cap: 31 bytes take one more letter, then no key types. */
    (void)snprintf(typed, sizeof(typed), "%s", "abcdefghijklmnopqrstuvwxyz01234");
    action = nickname_press(ui, &model, q);
    CHECK(strlen(typed) == 32u && nickname_op(action, PLAYER_UI_NICKNAME_EDITED),
          "the 32nd byte is typed");
    action = nickname_press(ui, &model, q);
    (void)nickname_press(ui, &model, key + UI_KEYBOARD_KEY_SPACE);
    CHECK(strlen(typed) == 32u && action.kind == PLAYER_UI_ACTION_NONE &&
              strcmp(typed + 26, "01234q") == 0,
          "past 32 bytes a key does nothing");
    CHECK(!ui_keyboard_type(&keyboard, "x") && strlen(typed) == 32u,
          "typed text stops at the cap too");
    nk_ui_focus(ui, q);
    (void)nickname_frame(ui, &model, &draw);
    CHECK(nk_ui_focused(ui) == q && find_command(draw, q, NK_UI_DRAW_TEXT, theme->muted) != NULL &&
              nickname_dump_has(ui, &model, "\"32 / 32 bytes\""),
          "a full text dims the keys, keeps the focus where it was, and reads 32 / 32 bytes");
    {
        /* #2197 review: colour is not the only cue. A key that cannot type also loses its
           outline (w here, not focused, so no focus ring either), and keeps its size: its
           label sits where it does once the key can type again. */
        const NkUiDrawCmd *label = find_command(draw, key + 11u, NK_UI_DRAW_TEXT, theme->muted);
        int dimmed[4] = {0, 0, 0, 0};
        bool outlined = find_command(draw, key + 11u, NK_UI_DRAW_BORDER, 0u) != NULL;
        if (label != NULL) memcpy(dimmed, label->bounds, sizeof(dimmed));
        CHECK(label != NULL && !outlined, "a key that cannot type is drawn without its outline");
        typed[31] = '\0';
        (void)nickname_frame(ui, &model, &draw);
        label = find_command(draw, key + 11u, NK_UI_DRAW_TEXT, 0u);
        CHECK(label != NULL && label->rgba_pm != theme->muted &&
                  find_command(draw, key + 11u, NK_UI_DRAW_BORDER, 0u) != NULL &&
                  memcmp(label->bounds, dimmed, sizeof(dimmed)) == 0,
              "a key that can type again has its outline back, in the same place and size");
    }
    {
        /* Audit 2026-11-17: Space is a key that types, so it follows the same rule. With
           room left it is an outlined button; with the text full it is dimmed and loses
           its outline, keeps its label where it was, and keeps its focus stop. */
        const NkUiId space = key + UI_KEYBOARD_KEY_SPACE;
        const NkUiDrawCmd *label;
        int usable[4] = {0, 0, 0, 0};
        bool outlined;
        (void)nickname_frame(ui, &model, &draw);
        label = find_command(draw, space, NK_UI_DRAW_TEXT, 0u);
        outlined = find_command(draw, space, NK_UI_DRAW_BORDER, 0u) != NULL;
        if (label != NULL) memcpy(usable, label->bounds, sizeof(usable));
        CHECK(label != NULL && label->rgba_pm != theme->muted && outlined,
              "Space with room left is drawn as an outlined key");
        typed[31] = 'z';
        typed[32] = '\0';
        (void)nickname_frame(ui, &model, &draw);
        label = find_command(draw, space, NK_UI_DRAW_TEXT, theme->muted);
        outlined = find_command(draw, space, NK_UI_DRAW_BORDER, 0u) != NULL;
        CHECK(label != NULL && !outlined && memcmp(label->bounds, usable, sizeof(usable)) == 0,
              "a full text dims Space and drops its outline, in the same place and size");
        CHECK(nickname_dump_has(ui, &model, "\"SPACE\""), "the dimmed Space keeps its label");
        nk_ui_focus(ui, space);
        (void)nickname_frame(ui, &model, NULL);
        (void)nickname_frame(ui, &model, NULL);
        CHECK(nk_ui_focused(ui) == space, "the dimmed Space keeps its focus stop");
        action = nickname_press(ui, &model, space);
        CHECK(action.kind == PLAYER_UI_ACTION_NONE && strlen(typed) == 32u,
              "the dimmed Space does nothing");
    }
    (void)snprintf(typed, sizeof(typed), "%s", "abcdefghijklmnopqrstuvwxyz01234");
    CHECK(!ui_keyboard_type(&keyboard, "\xC3\xA9") && strlen(typed) == 31u,
          "a 2-byte character does not fit in the last byte");

    /* The nickname rule: no control character, from any way of typing. */
    (void)snprintf(typed, sizeof(typed), "%s", "ab");
    CHECK(!ui_keyboard_type(&keyboard, "\x01") && !ui_keyboard_type(&keyboard, "\x1F") &&
              !ui_keyboard_type(&keyboard, "\x7F") &&
              !ui_keyboard_type(&keyboard, "\xC2\x85") &&
              !ui_keyboard_type(&keyboard, "\xED\xA0\x80") &&
              !ui_keyboard_type(&keyboard, "\xC0\xA1") && strcmp(typed, "ab") == 0,
          "control characters (C0, DEL, C1), a surrogate and an overlong form are refused");
    CHECK(ui_keyboard_type(&keyboard, "\x01" "c\xC3\xA9") && strcmp(typed, "ab" "c\xC3\xA9") == 0,
          "what the rule takes in the same run is still typed");
    CHECK(player_ui_nickname_accepts('A', NULL) && player_ui_nickname_accepts(0xA0u, NULL) &&
              player_ui_nickname_accepts(0x3042u, NULL) &&
              !player_ui_nickname_accepts(0x00u, NULL) &&
              !player_ui_nickname_accepts(0x1Fu, NULL) &&
              !player_ui_nickname_accepts(0x7Fu, NULL) &&
              !player_ui_nickname_accepts(0x9Fu, NULL) &&
              !player_ui_nickname_accepts(0xD800u, NULL) &&
              !player_ui_nickname_accepts(0x110000u, NULL),
          "the filter is nk_nickname_valid's rule for one character");
    nk_ui_destroy(ui);

    /* The editor at the smallest window the fit tests use, at every text size: the
       count and the keys show (a larger text size scrolls the card instead). */
    for (int size = 100; size <= 150; size += 25) {
        char message[96];
        g_flow_text_size_pct = size;
        (void)snprintf(message, sizeof(message),
                       "the full editor shows its count and first keys at 853 x 480, %d%% text",
                       size);
        CHECK(flow_case_shows(FLOW_NICKNAME_FULL, 853, 480, "32 / 32 bytes") &&
                  flow_case_shows(FLOW_NICKNAME_FULL, 853, 480, "q") &&
                  flow_case_shows(FLOW_NICKNAME_FIRST, 853, 480, "Player"),
              message);
    }
    g_flow_text_size_pct = 100;
    CHECK(flow_case_shows(FLOW_NICKNAME_FULL, 853, 480, "DONE") &&
              flow_case_shows(FLOW_NICKNAME_REFUSED, 853, 480, "DONE") &&
              flow_case_shows(FLOW_NICKNAME_FIRST, 960, 540, "SKIP"),
          "at the design text size the whole keyboard fits the smallest window");
    {
        static char dump[CASE_DUMP_CAP];
        CHECK(strcmp(NK_UI_STR(FORM_NICKNAME_REFUSED),
                     "Use 1 to 32 letters. Accented and Japanese letters count more.") == 0 &&
                  dump_flow_case(FLOW_NICKNAME_REFUSED, dump, sizeof(dump)) &&
                  strstr(dump, "Use 1 to 32 letters.") != NULL &&
                  strstr(dump, "count more.") != NULL &&
                  strstr(dump, "A nickname is 1 to 32 bytes") == NULL,
              "a refused nickname shows the short refusal sentence");
        CHECK(dump_flow_case(FLOW_NICKNAME_FIRST, dump, sizeof(dump)) &&
                  strstr(dump, "Use 1 to 32 letters") == NULL,
              "the first-launch nickname prompt shows no refusal before one happens");
    }
}

/* #4542: pasted text goes through the field's own rules, as typed text does. ui_keyboard_paste
   keeps the filter and the cap, never cuts a UTF-8 character in half, and says whether all,
   part or none of it was typed; the editor's PASTE key asks the caller to paste (the keyboard
   never reads the clipboard), and the editor says when a paste left something out.
   Failing-before: there was no paste and no PASTE key. */
static void test_keyboard_paste(void) {
    const NkUiId key = PLAYER_UI_ID_NICKNAME_KEY_BASE;
    char password[PLAYER_UI_RA_PASSWORD_MAX + 1u] = "";
    char nickname[NK_NICKNAME_MAX_BYTES + 1u] = "";
    char long_text[300];
    UiKeyboard keyboard;
    NkUiConfig config;
    NkUiTextBackend text = screen_test_text_backend();
    NkUi *ui;
    PlayerUiNicknameModel model;
    PlayerUiAction action;

    ui_keyboard_init(&keyboard, password, PLAYER_UI_RA_PASSWORD_MAX, player_ui_ra_password_accepts,
                     NULL);
    CHECK(ui_keyboard_paste(&keyboard, "s3cret pass") == UI_KEYBOARD_PASTE_WHOLE &&
              strcmp(password, "s3cret pass") == 0,
          "a password that fits is pasted whole, its space too");
    password[0] = '\0';
    memset(long_text, 'p', 254u);
    memcpy(long_text + 254u, "\xC3\xA9z", 4u); /* e-acute ends at byte 256, then z */
    CHECK(ui_keyboard_paste(&keyboard, long_text) == UI_KEYBOARD_PASTE_PART &&
              strlen(password) == 254u && password[253] == 'p',
          "an over-long password stops before the character that does not fit, whole");
    CHECK(ui_keyboard_paste(&keyboard, "z") == UI_KEYBOARD_PASTE_WHOLE && strlen(password) == 255u &&
              ui_keyboard_paste(&keyboard, "z") == UI_KEYBOARD_PASTE_NOTHING &&
              strlen(password) == 255u,
          "a full field takes one more byte, then nothing");
    password[0] = '\0';
    CHECK(ui_keyboard_paste(&keyboard, "ab\r\ncd") == UI_KEYBOARD_PASTE_PART &&
              strcmp(password, "abcd") == 0,
          "a control character the filter refuses is left out, and the paste says so");
    password[0] = '\0';
    CHECK(ui_keyboard_paste(&keyboard, "") == UI_KEYBOARD_PASTE_NOTHING &&
              ui_keyboard_paste(&keyboard, "\n\t") == UI_KEYBOARD_PASTE_NOTHING &&
              ui_keyboard_paste(&keyboard, "\xC3") == UI_KEYBOARD_PASTE_NOTHING &&
              password[0] == '\0',
          "nothing pasted: no text, only refused characters, or a cut-off character");
    ui_keyboard_init(&keyboard, nickname, NK_NICKNAME_MAX_BYTES, player_ui_nickname_accepts, NULL);
    memset(long_text, 'n', 31u);
    memcpy(long_text + 31u, "\xC3\xA9", 3u);
    CHECK(ui_keyboard_paste(&keyboard, long_text) == UI_KEYBOARD_PASTE_PART &&
              strlen(nickname) == 31u,
          "a nickname keeps its 32-byte cap: the 2-byte character that would end at byte 33 "
          "is left out whole");

    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create a context for the PASTE key");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 720);
    nickname[0] = '\0';
    memset(&model, 0, sizeof(model));
    model.keyboard = &keyboard;
    model.current = "Old name";
    model.logical_width = 1280.0f;
    model.logical_height = 720.0f;
    CHECK(nickname_dump_has(ui, &model, "\"PASTE\"") &&
              !nickname_dump_has(ui, &model, "Some of the pasted text was left out"),
          "the keyboard shows PASTE, and no note before a paste");
    action = nickname_press(ui, &model, key + UI_KEYBOARD_KEY_PASTE);
    CHECK(nickname_op(action, PLAYER_UI_NICKNAME_PASTE) && nickname[0] == '\0',
          "PASTE asks the editor to paste, and types nothing itself");
    model.paste = UI_KEYBOARD_PASTE_PART;
    CHECK(nickname_dump_has(ui, &model, "Some of the pasted text was left out"),
          "a paste that left something out is said under the field");
    model.paste = UI_KEYBOARD_PASTE_NOTHING;
    CHECK(nickname_dump_has(ui, &model, "Nothing was pasted"),
          "a paste that typed nothing is said too");
    nk_ui_destroy(ui);
}

/* Audit 2026-11-17: a keyboard whose key block cannot open (here, the container
   nesting is full) still takes the pad's shortcuts, so none reaches the screen drawn
   under it, and still answers Back. */
static void test_keyboard_takes_the_pad_when_its_block_cannot_open(void) {
    NkUiConfig config;
    NkUiTextBackend text = screen_test_text_backend();
    NkUi *ui;
    char typed[NK_NICKNAME_MAX_BYTES + 1u] = "ab";
    UiKeyboard keyboard;
    UiKeyboardView view;
    UiKeyboardResult result;
    NkUiEvent event;
    unsigned depth = 0u;
    bool left_queued;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create a context for the keyboard's pad");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 720);
    ui_keyboard_init(&keyboard, typed, NK_NICKNAME_MAX_BYTES, player_ui_nickname_accepts, NULL);
    memset(&view, 0, sizeof(view));
    view.key_base = PLAYER_UI_ID_NICKNAME_KEY_BASE;
    view.part_base = FLOW_ID_NICKNAME_KEYS;
    view.done_id = PLAYER_UI_ID_NICKNAME_SAVE;
    view.cancel_id = PLAYER_UI_ID_NICKNAME_SKIP;
    memset(&event, 0, sizeof(event));
    event.type = NK_UI_EV_BACK;
    event.down = true;
    nk_ui_push_event(ui, &event);
    nk_ui_begin(ui, 0.0);
    for (;;) {
        NkUiLayout layout = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 0.0f);
        if (!nk_ui_begin_container(ui, NK_UI_ID(NK_UI_ID_SCREEN_FLOW, 0x7000u + depth), &layout,
                                   NULL)) {
            break;
        }
        ++depth;
    }
    result = ui_keyboard_draw(ui, &keyboard, &view);
    left_queued = nk_ui_take_event(ui, NK_UI_EV_BACK, NULL);
    while (depth-- > 0u) nk_ui_end_container(ui);
    (void)nk_ui_end(ui);
    CHECK(result == UI_KEYBOARD_CANCEL && !left_queued && strcmp(typed, "ab") == 0,
          "a keyboard that cannot draw its keys still takes Back, and answers it as Cancel");
    nk_ui_destroy(ui);
}

/* Audit 2026-11-17: a size is shown in the unit its rounded figure fits, so just
   under 1 MiB reads 1.0 MB, never 1024.0 KB. */
static void test_flow_bytes_unit_boundaries(void) {
    static const struct {
        unsigned long long bytes;
        const char *shown;
    } cases[] = {
        {0ull, "0 bytes"},
        {1023ull, "1023 bytes"},
        {1024ull, "1.0 KB"},
        {1048524ull, "1023.9 KB"},
        {1048525ull, "1.0 MB"},
        {1048575ull, "1.0 MB"},
        {1048576ull, "1.0 MB"},
        {1073689395ull, "1023.9 MB"},
        {1073741823ull, "1.0 GB"},
        {1073741824ull, "1.0 GB"},
        {3221225472ull, "3.0 GB"},
    };
    for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        char shown[32];
        char message[96];
        scr_flow_bytes(shown, sizeof(shown), cases[i].bytes);
        (void)snprintf(message, sizeof(message), "%llu bytes read \"%s\" (got \"%s\")",
                       cases[i].bytes, cases[i].shown, shown);
        CHECK(strcmp(shown, cases[i].shown) == 0, message);
    }
}

/* The launcher's display rule for these tests: a synthetic profile folder
   shown as "~" (player_display_text's rule), never growing its input. */
static const char k_test_home[] = "D:/SyntheticProfiles/SyntheticPlayerName";

static size_t test_display_home(const char *in, char *out, size_t out_size) {
    size_t home = sizeof(k_test_home) - 1u;
    size_t used = 0u;
    if (out == NULL || out_size == 0u) return 0u;
    while (*in != '\0' && used + 1u < out_size) {
        if (strncmp(in, k_test_home, home) == 0 && (in[home] == '/' || in[home] == '\0')) {
            out[used++] = '~';
            in += home;
        } else {
            out[used++] = *in++;
        }
    }
    out[used] = '\0';
    return used;
}

/* One Settings > Updates frame at `step`, with the folder or error message given,
   drawn by a context that applies test_display_home. data_folder and portable say
   where this copy keeps its data when a new version would not find it (#4583). */
static bool dump_update_page_data(PlayerUiUpdateStep step, const char *folder, const char *message,
                                  const char *data_folder, bool portable, char *dump, size_t cap) {
    NkUiConfig config;
    NkUiTextBackend text = screen_test_text_backend();
    PlayerUiSettingsModel settings;
    NkUi *ui;
    size_t used = 0u;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    config.display_text = test_display_home;
    ui = screen_ui_create(&config);
    if (ui == NULL) return false;
    set_test_viewport(ui, 1280, 800);
    memset(&settings, 0, sizeof(settings));
    settings.page = PLAYER_UI_SETTINGS_PAGE_UPDATES;
    settings.current_version = "0.0.5";
    settings.update_step = step;
    settings.update_version = "0.0.6";
    settings.update_folder = folder;
    settings.update_data_folder = data_folder;
    settings.update_data_portable = portable;
    settings.update_failed_step = PLAYER_UI_UPDATE_INSTALLING;
    settings.update_error_title = "Couldn't install the update";
    settings.update_error_message = message;
    settings.logical_width = 1280.0f;
    settings.logical_height = 800.0f;
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_settings(ui, &settings);
        (void)nk_ui_end(ui);
    }
    used = nk_ui_dump(ui, dump, cap);
    nk_ui_destroy(ui);
    return used > 0u;
}

static bool dump_update_page(PlayerUiUpdateStep step, const char *folder, const char *message,
                             char *dump, size_t cap) {
    return dump_update_page_data(step, folder, message, NULL, false, dump, cap);
}

/* #4583: a portable copy keeps its data in bin\data beside it, and a copy started with
   --user-data-root in that folder; the new version's own folder has neither. Before and
   after Install the page names the data folder and the step to take, and never says the
   data carries over. The per-user copy's text is unchanged. The checks look for single
   words: the text wraps, and each line is a run of its own. */
static void test_update_page_names_the_data_that_stays(void) {
    static char dump[CASE_DUMP_CAP];
    static const char folder[] = "E:/Games/nakagawa_recomp-0.0.6-windows-x64";
    static const char data[] = "E:/Games/nakagawa_recomp-0.0.5-windows-x64/bin/data";
    static const char root[] = "F:/NakagawaData";
    CHECK(dump_update_page_data(PLAYER_UI_UPDATE_DOWNLOADED, folder, NULL, NULL, false, dump,
                                sizeof(dump)) &&
              strstr(dump, "portable.txt") == NULL && strstr(dump, "--user-data-root") == NULL,
          "per-user data: before Install the page names no data folder to copy");
    CHECK(dump_update_page_data(PLAYER_UI_UPDATE_INSTALLED, folder, NULL, NULL, false, dump,
                                sizeof(dump)) &&
              strstr(dump, "carry") != NULL && strstr(dump, "portable.txt") == NULL,
          "per-user data: after Install the library, saves and settings carry over");
    CHECK(dump_update_page_data(PLAYER_UI_UPDATE_DOWNLOADED, folder, NULL, data, true, dump,
                                sizeof(dump)) &&
              strstr(dump, data) != NULL && strstr(dump, "portable.txt") != NULL &&
              strstr(dump, "carry") == NULL,
          "portable: before Install the page names the data folder and the copy step");
    CHECK(dump_update_page_data(PLAYER_UI_UPDATE_INSTALLED, folder, NULL, data, true, dump,
                                sizeof(dump)) &&
              strstr(dump, "nakagawa_recomp-0.0.6-windows-x64.") != NULL && strstr(dump, data) != NULL &&
              strstr(dump, "portable.txt") != NULL && strstr(dump, "carry") == NULL,
          "portable: after Install the page names both folders and the copy step, not carry over");
    CHECK(dump_update_page_data(PLAYER_UI_UPDATE_DOWNLOADED, folder, NULL, root, false, dump,
                                sizeof(dump)) &&
              strstr(dump, root) != NULL && strstr(dump, "--user-data-root") != NULL &&
              strstr(dump, "portable.txt") == NULL && strstr(dump, "carry") == NULL,
          "--user-data-root: before Install the page names the folder and the option");
    CHECK(dump_update_page_data(PLAYER_UI_UPDATE_INSTALLED, folder, NULL, root, false, dump,
                                sizeof(dump)) &&
              strstr(dump, root) != NULL && strstr(dump, "--user-data-root") != NULL &&
              strstr(dump, "portable.txt") == NULL && strstr(dump, "carry") == NULL,
          "--user-data-root: after Install the page names the folder and the option, not carry over");
    /* The option names the whole folder, quoted, so a relative --user-data-root reused from
       another folder can't open an empty profile; and both pages tell the player to keep
       the old copy until the saves are checked and nothing the library uses is inside it. */
    CHECK(dump_update_page_data(PLAYER_UI_UPDATE_DOWNLOADED, folder, NULL, root, false, dump,
                                sizeof(dump)) &&
              strstr(dump, "--user-data-root=\\\"F:/NakagawaData\\\"") != NULL &&
              strstr(dump, "whole") != NULL,
          "--user-data-root: before Install the option names the whole folder");
    CHECK(dump_update_page_data(PLAYER_UI_UPDATE_INSTALLED, folder, NULL, root, false, dump,
                                sizeof(dump)) &&
              strstr(dump, "--user-data-root=\\\"F:/NakagawaData\\\"") != NULL &&
              strstr(dump, "relative") != NULL && strstr(dump, "saves") != NULL &&
              strstr(dump, "prepared") != NULL,
          "--user-data-root: after Install the option names the whole folder; keep the old copy");
    CHECK(dump_update_page_data(PLAYER_UI_UPDATE_INSTALLED, folder, NULL, data, true, dump,
                                sizeof(dump)) &&
              strstr(dump, "checked") != NULL && strstr(dump, "prepared") != NULL &&
              strstr(dump, "shows your games") == NULL,
          "portable: keep the old copy until the saves are checked and nothing it uses is in it");
    /* A --user-data-root folder may itself be inside the old copy: the page keeps the copy
       while it is, and says how to move the folder out first. Failing-before: the only
       conditions were the saves and the games, so deleting the copy deleted the data. */
    CHECK(dump_update_page_data(PLAYER_UI_UPDATE_INSTALLED, folder, NULL, root, false, dump,
                                sizeof(dump)) &&
              strstr(dump, "neither") != NULL && strstr(dump, "elsewhere") != NULL,
          "--user-data-root: keep the old copy while the data folder is inside it");
    /* Both portable notes name the data folder itself as what to copy (an executable needn't
       be in a bin folder) and offer an empty portable.txt for a marker no longer there. */
    for (int installed = 0; installed < 2; ++installed) {
        CHECK(dump_update_page_data(installed ? PLAYER_UI_UPDATE_INSTALLED : PLAYER_UI_UPDATE_DOWNLOADED,
                                    folder, NULL, data, true, dump, sizeof(dump)) &&
                  strstr(dump, data) != NULL && strstr(dump, "empty") != NULL,
              "portable: the data folder to copy, and an empty portable.txt if this copy has none");
    }
    /* The option's folder never ends in a separator: Windows reads a backslash before the
       closing quote as a quote, so the player got a folder ending in one. A drive root keeps
       its backslash, doubled. */
    for (int installed = 0; installed < 2; ++installed) {
        PlayerUiUpdateStep step = installed ? PLAYER_UI_UPDATE_INSTALLED : PLAYER_UI_UPDATE_DOWNLOADED;
        CHECK(dump_update_page_data(step, folder, NULL, "F:\\NakagawaData\\", false, dump,
                                    sizeof(dump)) &&
                  strstr(dump, "--user-data-root=\\\"F:\\\\NakagawaData\\\"") != NULL,
              "--user-data-root ending in a backslash: none before the closing quote");
        CHECK(dump_update_page_data(step, folder, NULL, "F:\\", false, dump, sizeof(dump)) &&
                  strstr(dump, "--user-data-root=\\\"F:\\\\\\\\\\\"") != NULL,
              "--user-data-root at a drive root: its backslash doubled before the quote");
    }
    /* A root under the user's own folder is shown from "~", which a command line doesn't
       read: the note says what to type in its place; a root elsewhere has no such note. */
    for (int installed = 0; installed < 2; ++installed) {
        PlayerUiUpdateStep step = installed ? PLAYER_UI_UPDATE_INSTALLED : PLAYER_UI_UPDATE_DOWNLOADED;
        CHECK(dump_update_page_data(step, folder, NULL, "~/NakagawaData", false, dump, sizeof(dump)) &&
                  strstr(dump, "stands") != NULL,
              "--user-data-root under the user's folder: the page says what ~ stands for");
        CHECK(dump_update_page_data(step, folder, NULL, root, false, dump, sizeof(dump)) &&
                  strstr(dump, "stands") == NULL,
              "--user-data-root elsewhere: no note about ~");
        CHECK(dump_update_page_data(step, folder, NULL, "~/Nakagawa/bin/data", true, dump, sizeof(dump)) &&
                  strstr(dump, "stands") == NULL,
              "portable: the copy steps name no folder to type, so no note about ~");
    }
}

/* #4583: a data folder longer than a line is drawn whole on both pages, broken across
   lines, never cut with an ellipsis: the player copies it or types it after
   --user-data-root. Failing-before: the page shortened any word over 72 characters to
   its first 12 and last 57, so the middle folders were missing. */
static void test_update_page_shows_a_long_data_folder_whole(void) {
    static char dump[CASE_DUMP_CAP];
    static const char folder[] = "E:/Games/nakagawa_recomp-0.0.6-windows-x64";
    static const char long_root[] =
        "F:/Profiles/SharedFamilyComputer/NakagawaRecompData/SecondProfileForTheLivingRoomTV/"
        "SavesAndLibrary/KeepThisFolderSafe";
    static const char *const parts[] = {
        "Profiles", "SharedFamilyComputer", "NakagawaRecompData",
        "SecondProfileForTheLivingRoomTV", "SavesAndLibrary", "KeepThisFolderSafe"
    };
    static const PlayerUiUpdateStep steps[] = {PLAYER_UI_UPDATE_DOWNLOADED,
                                                PLAYER_UI_UPDATE_INSTALLED};
    for (size_t s = 0u; s < sizeof(steps) / sizeof(steps[0]); ++s) {
        for (int portable = 0; portable < 2; ++portable) {
            bool whole = dump_update_page_data(steps[s], folder, NULL, long_root, portable != 0,
                                               dump, sizeof(dump));
            for (size_t p = 0u; whole && p < sizeof(parts) / sizeof(parts[0]); ++p) {
                whole = strstr(dump, parts[p]) != NULL;
            }
            CHECK(whole, steps[s] == PLAYER_UI_UPDATE_DOWNLOADED
                             ? "a long data folder is whole before Install"
                             : "a long data folder is whole after Install");
        }
    }
}

/* Audit 2026-11-17: the Updates page names the update's folder whole, shows
   no part of the user name in an error, and cuts a long word only between
   characters. */
static void test_update_page_folder_and_error_text(void) {
    static char dump[CASE_DUMP_CAP];
    /* Every word is short, so nothing is shortened: a 96-byte buffer cut the
       version's folder name off the end with no mark. The text wraps, so the
       checks look for the folder's own name and the word after it. */
    static const char folder[] =
        "~/Downloads/Nakagawa Recomp/updates/kept here for the next version/"
        "nakagawa_recomp-0.0.6-windows-x64";
    static const char failed[] =
        "Nakagawa couldn't create a folder for the new version "
        "(D:/SyntheticProfiles/SyntheticPlayerName/Documents/Emulators/"
        "nakagawa-recomp-0.0.6-windows-x64.staging). Nothing was changed.";
    /* "~/" then three 3-byte characters end at byte 11: the 12-byte head
       would end inside the fourth. */
    static const char wide[] =
        "It stopped at ~/\xE3\x82\xB2\xE3\x83\xBC\xE3\x83\xA0\xE3\x82\xBA/"
        "emulators/nakagawa-recomp-0.0.6-windows-x64-with-a-long-name.staging today.";
    CHECK(dump_update_page(PLAYER_UI_UPDATE_DOWNLOADED, folder, NULL, dump, sizeof(dump)) &&
              strstr(dump, "nakagawa_recomp-0.0.6-windows-x64. Install") != NULL,
          "Downloaded names the whole folder the ZIP was saved in");
    CHECK(dump_update_page(PLAYER_UI_UPDATE_INSTALLED, folder, NULL, dump, sizeof(dump)) &&
              strstr(dump, "nakagawa_recomp-0.0.6-windows-x64. Close") != NULL,
          "Installed names the whole folder the new version is in");
    CHECK(dump_update_page(PLAYER_UI_UPDATE_FAILED, NULL, failed, dump, sizeof(dump)) &&
              strstr(dump, "SyntheticPlayerName") == NULL && strstr(dump, "D:/SyntheticProfiles/") == NULL &&
              strstr(dump, "(~/Documents/Emulators/nakagawa-recomp-0.0.6-windows-x64.staging)") !=
                  NULL,
          "an error's path shows the profile folder as ~ before any word is shortened");
    CHECK(dump_update_page(PLAYER_UI_UPDATE_FAILED, NULL, wide, dump, sizeof(dump)) &&
              strstr(dump, "~/\xE3\x82\xB2\xE3\x83\xBC\xE3\x83\xA0\xE2\x80\xA6") != NULL &&
              strstr(dump, "\xA0\xE3\xE2\x80\xA6") == NULL,
          "a long word's head ends on a whole character before the ellipsis");
}

/* Audit 2026-11-17: Back on the Saves card answers its question with Cancel and
   keeps the card (docs/PLAYER_UI_DESIGN.md); with no question up it closes it. */
static void test_saves_back_answers_the_question(void) {
    static const PlayerUiSavesRow rows[] = {{"2026-11-04 14:05:01", "Backed up, 120 KB"}};
    PlayerUiSavesModel saves;
    PlayerUiAction result[2];
    for (int asked = 0; asked < 2; ++asked) {
        NkUiConfig config;
        NkUiEvent back;
        NkUi *ui;
        memset(&config, 0, sizeof(config));
        config.host = NK_UI_HOST_LAUNCHER;
        ui = screen_ui_create(&config);
        CHECK(ui != NULL, "create the Saves UI for Back");
        if (ui == NULL) return;
        set_test_viewport(ui, 1280, 800);
        memset(&saves, 0, sizeof(saves));
        saves.title = "Synthetic Untested Fixture";
        saves.title_index = 2u;
        saves.has_saves = true;
        saves.rows = rows;
        saves.row_count = 1u;
        saves.total = 1u;
        saves.ask = asked ? PLAYER_UI_SAVES_ASK_RESTORE : PLAYER_UI_SAVES_ASK_NONE;
        saves.logical_width = 1280.0f;
        saves.logical_height = 800.0f;
        memset(&back, 0, sizeof(back));
        back.type = NK_UI_EV_BACK;
        back.down = true;
        nk_ui_push_event(ui, &back);
        nk_ui_begin(ui, 0.0);
        result[asked] = player_ui_screen_saves(ui, &saves);
        (void)nk_ui_end(ui);
        nk_ui_destroy(ui);
    }
    CHECK(saves_op(result[1]) == PLAYER_UI_SAVES_CANCEL && result[1].title_index == 2u,
          "Back while Restore asks answers it with Cancel");
    CHECK(result[0].kind == PLAYER_UI_ACTION_BACK && result[0].title_index == 2u,
          "Back given to the card with no question up closes it");
}

/* Audit 2026-11-17: a refused pick clears iso_selected but leaves the last
   disc's path, so the Game step must not show that disc as chosen in green. */
static void test_wizard_refused_pick_is_not_chosen(void) {
    static char dump[CASE_DUMP_CAP];
    NkUiConfig config;
    NkUiTextBackend text = screen_test_text_backend();
    PlayerUiWizardModel wizard;
    NkUi *ui;
    char expect[96];
    const NkUiTheme *theme = nk_ui_theme_n1();
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = screen_ui_create(&config);
    CHECK(ui != NULL, "create the wizard UI");
    if (ui == NULL) return;
    set_test_viewport(ui, 1280, 800);
    memset(&wizard, 0, sizeof(wizard));
    wizard.logical_width = 1280.0f;
    wizard.logical_height = 800.0f;
    wizard.step = 2;
    wizard.has_iso = true;
    wizard.iso_selected = false;
    wizard.iso_path = "C:/synthetic/discs/synthetic-showcase.iso";
    wizard.iso_detail = "Size: 12.00 MB \xC2\xB7 Disc ID: TEST00007";
    wizard.status_message = "This file isn't a PSP disc image.";
    for (int frame = 0; frame < 2; ++frame) {
        nk_ui_begin(ui, 0.0);
        (void)player_ui_screen_wizard(ui, &wizard);
        (void)nk_ui_end(ui);
    }
    (void)nk_ui_dump(ui, dump, sizeof(dump));
    nk_ui_destroy(ui);
    (void)snprintf(expect, sizeof(expect), "%08X \"This file isn't a PSP disc image.\"",
                   (unsigned)theme->warning);
    CHECK(strstr(dump, "synthetic-showcase.iso") == NULL &&
              strstr(dump, "TEST00007") == NULL,
          "a refused pick shows no disc as chosen");
    CHECK(strstr(dump, expect) != NULL, "the refusal reads in the warning colour");
}

/* #1316: RetroAchievements' consent card and sign-in form are launcher pages, not a Windows
   message box and the Windows credential dialog. The card names both hosts and every item the
   consent covers, whole, at the smallest window with Larger text; its buttons are AGREE AND TURN
   ON and NOT NOW. The form shows the username and one star for each password character, and its
   SIGN IN waits for both. The password editor shows stars, never the password. */
/* Whether a dump's text, every drawn run's text in order joined by spaces, holds `sentence`:
   a wrapped paragraph reads whole even where its box's border is dumped between its lines. */
static bool dump_text_says(const char *dump, const char *sentence) {
    static char text[CASE_DUMP_CAP];
    size_t used = 0u;
    for (const char *line = dump; line != NULL && *line != '\0';) {
        const char *eol = strchr(line, '\n');
        const char *end = eol != NULL ? eol : line + strlen(line);
        const char *open = memchr(line, '"', (size_t)(end - line));
        const char *close = end;
        while (close > line && close[-1] != '"') --close;
        if (open != NULL && close - 1 > open + 1) {
            size_t n = (size_t)(close - 1 - (open + 1));
            if (used + n + 2u >= sizeof(text)) return false;
            if (used > 0u) text[used++] = ' ';
            memcpy(text + used, open + 1, n);
            used += n;
        }
        line = eol != NULL ? eol + 1 : NULL;
    }
    text[used] = '\0';
    return strstr(text, sentence) != NULL;
}

/* Button text in draw order is the golden for each confirmation. The
   second page action cancels without answering a launch or update prompt. */
static void test_rebuild_choice_goldens(void) {
    static const struct {
        PlayerUiRebuildOp origin;
        PlayerUiRebuildOp primary;
        PlayerUiRebuildOp back;
        const char *buttons;
        const char *with_others;
    } goldens[] = {
        {PLAYER_UI_REBUILD_NONE, PLAYER_UI_REBUILD_ALL, PLAYER_UI_REBUILD_LATER,
         "REBUILD ALL LATER", "REBUILD ALL LATER REBUILD EVERY OLD VERSION OF THESE GAMES"},
        {PLAYER_UI_REBUILD_ALL, PLAYER_UI_REBUILD_ALL, PLAYER_UI_REBUILD_NONE,
         "REBUILD ALL CANCEL", "REBUILD ALL CANCEL REBUILD EVERY OLD VERSION OF THESE GAMES"},
        {PLAYER_UI_REBUILD_NONE, PLAYER_UI_REBUILD_NOW, PLAYER_UI_REBUILD_PLAY_ANYWAY,
         "REBUILD NOW PLAY ANYWAY", "REBUILD NOW PLAY ANYWAY REBUILD ALL OLD VERSIONS"},
        {PLAYER_UI_REBUILD_TITLE, PLAYER_UI_REBUILD_TITLE, PLAYER_UI_REBUILD_NONE,
         "REBUILD NOW CANCEL", "REBUILD NOW CANCEL REBUILD ALL OLD VERSIONS"}
    };
    NkUiTextBackend text = screen_test_text_backend();
    NkUiConfig config = {0};
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    for (size_t i = 0; i < sizeof(goldens) / sizeof(goldens[0]); ++i) {
        PlayerUiRebuildModel model = {0};
        model.origin = goldens[i].origin;
        model.title = goldens[i].primary == PLAYER_UI_REBUILD_ALL ? NULL : "Synthetic game";
        model.text = "Built by an older Nakagawa.";
        model.logical_width = 1280;
        model.logical_height = 800;
        for (int offer = 0; offer <= 1; ++offer) {
            static char dump[CASE_DUMP_CAP];
            NkUi *ui = screen_ui_create(&config);
            CHECK(ui != NULL, "create the package choice UI");
            if (!ui) return;
            model.offer_others = offer != 0;
            set_test_viewport(ui, 1280, 800);
            nk_ui_focus(ui, PLAYER_UI_ID_REBUILD_PRIMARY);
            for (int frame = 0; frame < 2; ++frame) {
                nk_ui_begin(ui, 0.0);
                (void)player_ui_screen_rebuild(ui, &model);
                (void)end_frame(ui);
            }
            (void)dump_frame(ui, dump, sizeof(dump));
            CHECK(dump_text_says(dump, goldens[i].buttons) &&
                  dump_text_says(dump, goldens[i].with_others) == model.offer_others,
                  "the confirmation offers extra packages only when another build is old");
            CHECK(nk_ui_focused(ui) == PLAYER_UI_ID_REBUILD_PRIMARY, "extra packages are opt-in");
            nk_ui_destroy(ui);
            PlayerUiAction primary = activate_rebuild_button(PLAYER_UI_ID_REBUILD_PRIMARY, &model);
            CHECK(rebuild_op_is(primary, goldens[i].primary) && primary.choice_index == -1,
                  "the usual action keeps the selected build");
            CHECK(rebuild_op_is(activate_rebuild_button(PLAYER_UI_ID_REBUILD_SECOND, &model),
                                goldens[i].back), "the second choice never rebuilds");
            if (offer) {
                PlayerUiAction extra = activate_rebuild_button(PLAYER_UI_ID_REBUILD_OTHERS, &model);
                CHECK(rebuild_op_is(extra, goldens[i].primary) && extra.choice_index == 1,
                      "only the extra action requests every old build");
            }
        }
    }
}

/* Whether a text run containing `needle` is drawn whole in the window on the page's first,
   unscrolled frame: not clipped at all, by a scroll container or by the window's edge. */
static void test_achievements_card_and_sign_in(void) {
    static char dump[CASE_DUMP_CAP];
    /* The Windows message box this card replaces was wider than the screen, its buttons and even
       its title bar's off the edge, so Enter (its default) agreed with no choice in sight. The
       card shows both choices whole on its first frame, before any scroll, at every window and
       text size; the UI test (test_player_ui.py) shows its focus starts on NOT NOW. */
    static const int card_sizes[][3] = {
        {960, 540, 100}, {960, 540, 150}, {1280, 720, 100}, {1280, 720, 150},
        {1920, 1080, 100}, {1920, 1080, 150}
    };
    for (size_t i = 0u; i < sizeof(card_sizes) / sizeof(card_sizes[0]); ++i) {
        const int saved = g_flow_text_size_pct;
        bool both;
        g_flow_text_size_pct = card_sizes[i][2];
        both = flow_case_shows_whole(FLOW_SETTINGS_ACHIEVEMENTS_CARD, card_sizes[i][0],
                                     card_sizes[i][1], "AGREE AND TURN ON") &&
               flow_case_shows_whole(FLOW_SETTINGS_ACHIEVEMENTS_CARD, card_sizes[i][0],
                                     card_sizes[i][1], "NOT NOW");
        g_flow_text_size_pct = saved;
        if (!both) {
            fprintf(stderr, "  at %d x %d, %d%% text\n", card_sizes[i][0], card_sizes[i][1],
                    card_sizes[i][2]);
        }
        CHECK(both, "the consent card shows AGREE AND TURN ON and NOT NOW whole on its first "
                    "frame, before any scroll");
    }
    static const char *const card_says[] = {
        "What Nakagawa sends to " NK_ACH_HOST,
        "Your RetroAchievements username and its sign-in token.",
        "Your password, once, when you sign in, to get that token. It is never saved; the token "
        "is kept in Windows Credential Manager.",
        "The game's RetroAchievements hash",
        "The achievements you unlock.",
        "Every two minutes while a game runs, its Rich Presence text: what the game's "
        "achievement set says you are doing.",
        "this player's name and version, your operating system and the rcheevos version.",
        "downloaded from " NK_ACH_BADGE_HOST ", the only other host.",
        "Those requests send no username, token or console ID",
        "The pictures are kept on this PC until you sign out.",
        "Hardcore is not available. Achievements are off while cheats are on or with 60 FPS game "
        "logic.",
        "Nakagawa never sends your game files, your saves, the game's memory",
        "RetroAchievements stays off until you choose AGREE AND TURN ON."
    };
    /* Whole on one screen at 1920 x 1080, so the dump holds every line; at smaller windows the
       card scrolls, and flow_case_text_whole below reads it to its end. */
    bool says_all = flow_case_fits(FLOW_SETTINGS_ACHIEVEMENTS_CARD, 1920, 1080, dump,
                                   sizeof(dump));
    for (size_t i = 0u; says_all && i < sizeof(card_says) / sizeof(card_says[0]); ++i) {
        if (!dump_text_says(dump, card_says[i])) {
            fprintf(stderr, "  the card does not say: %s\n", card_says[i]);
            says_all = false;
        }
    }
    CHECK(says_all && strstr(dump, "\"AGREE AND TURN ON\"") != NULL &&
              strstr(dump, "\"NOT NOW\"") != NULL,
          "RetroAchievements' consent card says every host and item sent, with AGREE AND TURN "
          "ON and NOT NOW");
    /* The last word of each of the card's long lines, which no wrap splits (flow_case_text_whole
       looks for 8 at most). */
    static const char *const card_ends[] = {
        "Manager.", "play.", "doing.", "version.", "out.", "logic.", "PC.", "Achievements."
    };
    for (int pct = 100; pct <= 150; pct += 50) {
        const int saved = g_flow_text_size_pct;
        g_flow_text_size_pct = pct;
        CHECK(flow_case_fits(FLOW_SETTINGS_ACHIEVEMENTS_CARD, 960, 540, NULL, 0u) &&
                  flow_case_text_whole(FLOW_SETTINGS_ACHIEVEMENTS_CARD, 960, 540,
                                       PLAYER_UI_ID_ACHIEVEMENTS_CONSENT_TEXT,
                                       card_ends, sizeof(card_ends) / sizeof(card_ends[0])),
              "RetroAchievements' consent card fits 960 x 540 and shows every line whole as it "
              "is scrolled, at 100% and 150% text");
        g_flow_text_size_pct = saved;
    }
    CHECK(flow_case_fits(FLOW_SETTINGS_ACHIEVEMENTS_SIGN_IN, 960, 540, dump, sizeof(dump)) &&
              strstr(dump, "\"USERNAME: PLAYER_ONE\"") != NULL &&
              strstr(dump, "\"PASSWORD: *********\"") != NULL &&
              dump_says(dump, "RetroAchievements has no sign-in web page for other apps"),
          "the sign-in form shows the username and nine stars for a nine-character password");
    CHECK(settings_op_is(activate_flow_button(PLAYER_UI_ID_ACHIEVEMENTS_SIGN_IN,
                                              FLOW_SETTINGS_ACHIEVEMENTS_SIGN_IN),
                         PLAYER_UI_SETTINGS_ACHIEVEMENTS_SUBMIT),
          "a filled sign-in form's SIGN IN signs in");
    g_ra_form_empty = true;
    CHECK(flow_case_fits(FLOW_SETTINGS_ACHIEVEMENTS_SIGN_IN, 960, 540, dump, sizeof(dump)) &&
              strstr(dump, "\"USERNAME: ENTER\"") != NULL &&
              strstr(dump, "\"PASSWORD: ENTER\"") != NULL &&
              activate_flow_button(PLAYER_UI_ID_ACHIEVEMENTS_SIGN_IN,
                                   FLOW_SETTINGS_ACHIEVEMENTS_SIGN_IN).kind ==
                  PLAYER_UI_ACTION_NONE,
          "an empty sign-in form's SIGN IN does nothing");
    g_ra_form_empty = false;
    CHECK(flow_case_fits(FLOW_RA_PASSWORD, 960, 540, dump, sizeof(dump)) &&
              strstr(dump, "hunter2") == NULL && strstr(dump, "cret") == NULL &&
              strstr(dump, "\"**************|\"") != NULL &&
              strstr(dump, "bytes") == NULL,
          "the password editor shows one star per character and neither the password nor its "
          "byte count");
    {
        /* A controller types any password RetroAchievements takes: between its two layers, the
           on-screen keyboard has every printable ASCII character but the space (its own key),
           and the password field takes each of them. Failing before: no layer had
           $ % ^ = / \ ; " | ~ < > ` [ ] { }. */
        char missing[96];
        size_t n_missing = 0u;
        for (uint32_t ch = 0x21u; ch <= 0x7Eu; ++ch) {
            bool found = false;
            for (unsigned place = 0u; place < UI_KEYBOARD_CHAR_KEYS && !found; ++place) {
                found = ui_keyboard_key_char(place, false) == ch ||
                        ui_keyboard_key_char(place, true) == ch;
            }
            if (!found || !player_ui_ra_password_accepts(ch, NULL)) {
                missing[n_missing++] = (char)ch;
            }
        }
        missing[n_missing] = '\0';
        if (n_missing != 0u) fprintf(stderr, "  not typeable: %s\n", missing);
        CHECK(n_missing == 0u,
              "the on-screen keyboard types every printable ASCII character into a password");
        CHECK(ui_keyboard_key_char(0u, false) == '1' && ui_keyboard_key_char(0u, true) == '$' &&
                  ui_keyboard_key_char(10u, true) == 'Q' &&
                  ui_keyboard_key_char(29u, true) == ':',
              "Shift gives the digits' row its symbols, upper-case letters, and ' its colon");
    }
    {
        /* The form's helpers: SIGN IN takes the password once and wipes the form's copy. */
        PlayerUiSignInForm form;
        char user[PLAYER_UI_RA_USERNAME_MAX + 1u];
        char pass[PLAYER_UI_RA_PASSWORD_MAX + 1u];
        bool wiped = true;
        memset(&form, 0, sizeof(form));
        (void)snprintf(form.username, sizeof(form.username), "%s", "player_one");
        (void)snprintf(form.password, sizeof(form.password), "%s", "p\xc3\xa4ss word");
        CHECK(player_ui_sign_in_password_chars(&form) == 9u,
              "the form counts the password's characters, not its bytes");
        CHECK(player_ui_sign_in_take(&form, user, sizeof(user), pass, sizeof(pass)) &&
                  strcmp(user, "player_one") == 0 && strcmp(pass, "p\xc3\xa4ss word") == 0,
              "SIGN IN takes the username and the password");
        for (size_t i = 0u; i < sizeof(form.password); ++i) wiped = wiped && form.password[i] == 0;
        CHECK(wiped && strcmp(form.username, "player_one") == 0,
              "taking the password wipes every byte of the form's copy; the username stays");
        CHECK(!player_ui_sign_in_take(&form, user, sizeof(user), pass, sizeof(pass)),
              "a second SIGN IN has no password to send: it is sent once");
        (void)snprintf(form.password, sizeof(form.password), "%s", "secret");
        CHECK(!player_ui_sign_in_take(&form, user, 4u, pass, sizeof(pass)) &&
                  form.password[0] == 0,
              "a username too long for the request is refused, and the password is wiped all "
              "the same");
        (void)snprintf(form.password, sizeof(form.password), "%s", "secret");
        player_ui_sign_in_wipe(&form);
        CHECK(form.username[0] == 0 && form.password[0] == 0,
              "wiping the form empties both fields");
        CHECK(player_ui_ra_username_accepts('a', NULL) && !player_ui_ra_username_accepts(' ', NULL) &&
                  !player_ui_ra_username_accepts(0xE9u, NULL) &&
                  player_ui_ra_password_accepts(' ', NULL) &&
                  player_ui_ra_password_accepts(0xE9u, NULL) &&
                  !player_ui_ra_password_accepts('\t', NULL) &&
                  !player_ui_ra_password_accepts(0x85u, NULL),
              "a username takes printable ASCII without spaces; a password anything but a "
              "control character");
    }
}

static bool draw_list_rect_for_id(const NkUiDrawList *draw, NkUiId id, int out[4]) {
    if (draw == NULL) return false;
    for (uint32_t i = 0u; i < draw->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &draw->cmd[i];
        if (cmd->kind == NK_UI_DRAW_RECTANGLE && cmd->element_id == id) {
            out[0] = cmd->bounds[0];
            out[1] = cmd->bounds[1];
            out[2] = cmd->bounds[2];
            out[3] = cmd->bounds[3];
            return true;
        }
    }
    return false;
}

static bool rect_overlaps_px(const int a[4], const int b[4]) {
    return a[0] < b[2] && a[2] > b[0] && a[1] < b[3] && a[3] > b[1];
}

/* Any scrolling page body draws a thin display-only scroll bar at its right edge
   above the control-hint bar, covering no control or text, with its thumb moving
   from top to bottom as the page scrolls and sized to the visible share of the
   page; a page that fits draws no bar (#4891). */
static void test_page_scroll_bar(void) {
    static const NkUiId k_set_body = NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x000020u);
    static const NkUiId k_set_prompts = NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x000040u);
    static const NkUiId k_about_body = NK_UI_ID(NK_UI_ID_SCREEN_ABOUT, 0x000020u);
    static const uint32_t k_track_part = NK_UI_SCROLLBAR_TRACK_PART;
    static const uint32_t k_thumb_part = NK_UI_SCROLLBAR_THUMB_PART;
    static const struct { int w; int h; int pct; } cases[] = {
        {960, 540, 150},
        {1280, 720, 100}
    };
    const int saved_pct = g_flow_text_size_pct;
    for (size_t c = 0u; c < sizeof(cases) / sizeof(cases[0]); ++c) {
        NkUi *ui = NULL;
        const NkUiDrawList *draw;
        NkUiScrollState state;
        NkUiRect body = {0};
        NkUiRect prompts = {0};
        const NkUiId track_id = nk_ui_child_id(k_set_body, k_track_part);
        const NkUiId thumb_id = nk_ui_child_id(k_set_body, k_thumb_part);
        int thumb_top[4] = {0, 0, 0, 0};
        int thumb_end[4] = {0, 0, 0, 0};
        int track_px[4] = {0, 0, 0, 0};
        bool has_thumb = false;
        bool has_track = false;
        bool covers_content = false;
        g_flow_text_size_pct = cases[c].pct;
        draw = flow_case_layout(FLOW_SETTINGS, cases[c].w, cases[c].h, &ui);
        CHECK(ui != NULL && draw != NULL, "settings scroll bar case laid out");
        if (ui != NULL && draw != NULL) {
            CHECK(nk_ui_scroll_state(ui, k_set_body, &state) && state.max_offset > 0.5f &&
                      state.viewport > 1.0f,
                  "settings page scrolls at this size");
            CHECK(nk_ui_element_rect(ui, k_set_body, &body) &&
                      nk_ui_element_rect(ui, k_set_prompts, &prompts),
                  "settings body and prompt bar rects present");
            has_thumb = draw_list_rect_for_id(draw, thumb_id, thumb_top);
            has_track = draw_list_rect_for_id(draw, track_id, track_px);
            CHECK(has_thumb, "scrolling settings page draws a scroll bar thumb");
            if (has_thumb) {
                NkUiViewport vp = launcher_viewport(cases[c].w, cases[c].h, 1.0f);
                float density = nk_ui_scale_for_viewport(&vp).density;
                int body_x0 = (int)floorf(body.x * density + 0.5f);
                int body_y0 = (int)floorf(body.y * density + 0.5f);
                int body_x1 = (int)floorf((body.x + body.w) * density + 0.5f);
                int body_y1 = (int)floorf((body.y + body.h) * density + 0.5f);
                int prompt_y0 = (int)floorf(prompts.y * density + 0.5f);
                int inset_limit = (int)ceilf(12.0f * density) + 1;
                int right_margin = (int)ceilf(16.0f * density) + 1;
                int bar_box[4] = {
                    has_track ? track_px[0] : thumb_top[0],
                    has_track ? track_px[1] : thumb_top[1],
                    has_track ? track_px[2] : thumb_top[2],
                    has_track ? track_px[3] : thumb_top[3]
                };
                CHECK(thumb_top[0] >= body_x1 - right_margin && thumb_top[2] <= body_x1 &&
                          thumb_top[2] - thumb_top[0] >= 2 && thumb_top[2] - thumb_top[0] <= 10,
                      "scroll bar thumb sits cleanly at the right edge of the body");
                CHECK(thumb_top[1] >= body_y0 && thumb_top[3] <= body_y1 &&
                          thumb_top[3] <= prompt_y0,
                      "scroll bar thumb stays inside the body and above the prompt bar");
                CHECK(thumb_top[1] <= body_y0 + inset_limit && thumb_top[3] < body_y1,
                      "scroll bar thumb starts at the top before scrolling");
                for (uint32_t i = 0u; i < draw->ncmd; ++i) {
                    const NkUiDrawCmd *cmd = &draw->cmd[i];
                    int vis[4];
                    if (cmd->element_id == thumb_id || cmd->element_id == track_id ||
                        cmd->element_id == k_set_body ||
                        cmd->element_id == NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x000001u) ||
                        cmd->element_id == NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x000050u)) {
                        continue;
                    }
                    if (cmd->kind != NK_UI_DRAW_TEXT && cmd->kind != NK_UI_DRAW_RECTANGLE &&
                        cmd->kind != NK_UI_DRAW_BORDER) {
                        continue;
                    }
                    vis[0] = cmd->bounds[0] > cmd->clip[0] ? cmd->bounds[0] : cmd->clip[0];
                    vis[1] = cmd->bounds[1] > cmd->clip[1] ? cmd->bounds[1] : cmd->clip[1];
                    vis[2] = cmd->bounds[2] < cmd->clip[2] ? cmd->bounds[2] : cmd->clip[2];
                    vis[3] = cmd->bounds[3] < cmd->clip[3] ? cmd->bounds[3] : cmd->clip[3];
                    if (vis[2] <= vis[0] || vis[3] <= vis[1]) continue;
                    if (vis[0] < body_x0 || vis[2] > body_x1 ||
                        vis[1] < body_y0 || vis[3] > body_y1) {
                        continue;
                    }
                    if (rect_overlaps_px(bar_box, vis)) {
                        covers_content = true;
                        break;
                    }
                }
                CHECK(!covers_content, "scroll bar covers no control or text");
                /* Not focusable: requesting focus on the thumb leaves focus elsewhere. */
                nk_ui_focus(ui, thumb_id);
                nk_ui_scroll_to(ui, k_set_body, state.max_offset);
                nk_ui_begin(ui, 0.0);
                (void)draw_flow_case(ui, FLOW_SETTINGS);
                draw = end_frame(ui);
                CHECK(draw != NULL, "scrolled settings frame succeeds");
                CHECK(nk_ui_focused(ui) != thumb_id, "scroll bar thumb is not focusable");
                if (draw != NULL) {
                    bool has_end = draw_list_rect_for_id(draw, thumb_id, thumb_end);
                    CHECK(has_end, "scroll bar thumb still drawn after scrolling to end");
                    if (has_end) {
                        float track_h = (float)(thumb_end[3] - thumb_top[1]);
                        float thumb_h = (float)(thumb_top[3] - thumb_top[1]);
                        float share = state.viewport / (state.viewport + state.max_offset);
                        float expected_h = track_h * share;
                        float min_thumb = 24.0f * density;
                        if (expected_h < min_thumb) expected_h = min_thumb;
                        if (expected_h > track_h) expected_h = track_h;
                        CHECK(thumb_end[1] > thumb_top[1] && thumb_end[3] >= body_y1 - inset_limit &&
                                  thumb_end[3] <= body_y1 && thumb_end[3] <= prompt_y0,
                              "scroll bar thumb sits at the bottom after scrolling to the end");
                        CHECK(abs((thumb_end[3] - thumb_end[1]) - (thumb_top[3] - thumb_top[1])) <= 1,
                              "scroll bar thumb keeps its length when scrolled");
                        CHECK(fabsf(thumb_h - expected_h) <= 2.5f,
                              "scroll bar thumb length matches the visible share of the page");
                    }
                }
            }
        }
        nk_ui_destroy(ui);
    }
    /* A page that fits at 1280 x 720 (100 % text) draws no scroll bar. */
    {
        NkUi *ui = NULL;
        const NkUiDrawList *draw;
        NkUiScrollState state;
        int dummy[4];
        g_flow_text_size_pct = 100;
        draw = flow_case_layout(FLOW_PAGE_ABOUT, 1280, 720, &ui);
        CHECK(ui != NULL && draw != NULL, "about page laid out at 1280 x 720");
        if (ui != NULL && draw != NULL) {
            CHECK(nk_ui_scroll_state(ui, k_about_body, &state) && state.max_offset <= 0.5f,
                  "about page fits at 1280 x 720 without scrolling");
            CHECK(!draw_list_rect_for_id(draw, nk_ui_child_id(k_about_body, k_thumb_part), dummy) &&
                      !draw_list_rect_for_id(draw, nk_ui_child_id(k_about_body, k_track_part), dummy),
                  "no scroll bar is drawn when the page fits");
        }
        nk_ui_destroy(ui);
    }
    g_flow_text_size_pct = saved_pct;
}

int main(int argc, char **argv) {
    static char library[DUMP_CAP];
    static char title[DUMP_CAP];
    size_t library_size = 0u;
    size_t title_size = 0u;
    bool write = false;
    const char *capture_dir = NULL;
    for (int i = 1; i < argc; ++i) {
#ifdef NK_UI_PSEUDO_LAYOUT_TEST
        if (strcmp(argv[i], "--pseudo-layout") == 0) return pseudo_layout_report(true);
        if (strcmp(argv[i], "--english-layout") == 0) return pseudo_layout_report(false);
#endif
        if (strcmp(argv[i], "--write-goldens") == 0) {
            write = true;
        } else if (strncmp(argv[i], "--capture-dir=", 14u) == 0) {
            capture_dir = argv[i] + 14u;
        }
    }
    library[0] = '\0';
    title[0] = '\0';
    test_router();
    test_screen_actions();
    test_refresh_advice_classifier();
    test_error_details_fit_the_minimum_window();
    test_error_card_keeps_a_long_reason();
    test_every_screen_fits_the_window();
    test_tall_title_page_scrolls();
    test_page_scroll_bar();
    test_title_page_lists_256_achievements();
    test_small_text_colours();
    test_enhanced_rows_stay_put();
    test_enhanced_target_sizes();
    test_font_note_target_sizes();
    test_enhanced_selected_value_styles();
    test_enhanced_walk_at_every_text_size();
    test_enhanced_title_with_an_ellipsis();
    test_enhanced_stale_ace_steps_from_ace();
    test_enhanced_load_choices_without_ace();
    test_enhanced_row_takes_the_press_made_on_it();
    test_enhanced_pacing_says_all_games();
    test_enhanced_wheel_scrolls_past_the_focused_row();
    test_enhanced_panel_fits_its_content();
    test_enhanced_page_fills_its_room();
    test_enhanced_row_with_nine_values();
    test_prompt_bar_stays_whole();
    test_game_page_text_is_never_cut();
    test_online_play_text_is_never_cut();
    test_build_cache_moved_tools_folder_is_whole();
    test_online_play_picker_rows();
    test_online_play_picker_cut_row_click();
    test_online_play_own_server_shown();
    test_online_play_list_heading_gaps();
    test_online_page_on_state_and_lead();
    test_psp_fonts_page();
    test_wizard_actions();
    test_wizard_summary_fits_the_card();
    test_flow_dumps_fail_closed();
    test_plain_cards();
    test_disc_cards();
    test_input_guides();
    test_settings_pages();
    test_display_settings_reach_the_design_system();
    test_accessibility_settings_reach_the_design_system();
    test_controller_and_developer_log_pages();
    test_controller_keyboard_page();
    test_controller_mouse_aim();
    test_controller_touch_pad();
    test_controller_binding_glyphs();
    test_version_line();
    test_library_status();
    test_settings_and_untested_tones();
    test_settings_main_page_keeps_its_shape();
    test_title_play_then_fonts();
    test_design_system_layout();
    test_title_with_a_running_game();
    test_title_enhancement_card();
    test_stalled_game_offers_stop_once();
    test_default_focus_lands_on_the_main_action();
    test_tier_table_matches_the_docs();
    test_setting_label_holds_a_long_value();
    test_remove_from_library();
    test_saves_dialog();
    test_cheats_panel();
    test_cheats_lead_bounds_the_file_name();
    test_saves_back_answers_the_question();
    test_update_page_folder_and_error_text();
    test_update_page_names_the_data_that_stays();
    test_update_page_shows_a_long_data_folder_whole();
    test_wizard_refused_pick_is_not_chosen();
    test_add_to_steam_dialog();
    test_build_for_android_dialog();
    test_android_ready_card_deep_path_and_widths();
    test_wizard_steps_match_the_route();
    test_outcome_lines_take_their_colour();
    test_cancel_job_questions();
    test_stop_game_asks_first();
    test_rebuild_prompt_reminder_and_banner();
    test_rebuild_choice_goldens();
    test_build_queue_screens();
    test_disc_verify_line_badge_and_note();
    test_binding_labels_fit();
    test_input_chip_words();
    test_shared_device_words();
    test_android_inbox_page();
    test_host_words_on_android();
    test_android_fonts_offer_no_psp_search();
    test_safe_area_pixel_rect();
    test_library_touch_prompts();
    test_build_output_lines();
    test_build_log_follows_newest_line();
    for (int pad = 0; pad < 2; ++pad) {
        test_build_cancel_visible(pad != 0, true);
        test_build_cancel_visible(pad != 0, false);
    }
    test_build_log_following_is_the_players();
    test_build_log_follows_again_at_the_end();
    test_build_bar_shows_compiled_parts();
    test_library_demos();
    test_library_render_notices();
    test_title_render_notice_full_text();
    test_title_android_inbox_notice();
    test_library_centres_in_a_wide_window();
    test_library_sort_button();
    test_library_find_box();
    test_library_find_box_is_the_shared_keyboard();
    test_library_find_box_fits();
    test_library_find_filter_and_cap();
    test_nickname_keyboard();
    test_keyboard_paste();
    test_keyboard_takes_the_pad_when_its_block_cannot_open();
    test_flow_bytes_unit_boundaries();
    test_texture_scaling_rows();
    test_ssaa_warning_rows();
    CHECK(build_library_golden(library, sizeof(library), &library_size),
          "build Library screen dumps");
    CHECK(build_title_golden(title, sizeof(title), &title_size),
          "build Title detail screen dumps");
    if (write && failures == 0) {
        CHECK(write_golden("tests/fixtures/nk_ui/library.golden", library, library_size),
              "write Library screen golden");
        CHECK(write_golden("tests/fixtures/nk_ui/title.golden", title, title_size),
              "write Title detail screen golden");
    } else if (write) {
        fprintf(stderr, "NOTE: goldens not written: %d check(s) failed first\n", failures);
    } else if (failures == 0) {
        compare_golden("tests/fixtures/nk_ui/library.golden", library, library_size);
        compare_golden("tests/fixtures/nk_ui/title.golden", title, title_size);
    }
    if (capture_dir != NULL && failures == 0) {
        if (capture_screens(capture_dir) != 0) ++failures;
    }
    if (failures != 0) return 1;
    puts("player screen snapshots and router focus tests passed");
    return 0;
}
