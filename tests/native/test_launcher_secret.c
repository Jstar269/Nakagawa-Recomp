/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The launcher's hidden moment and its themes (src/player/ui/launcher_secret.c,
   launcher_themes.c), SDL-free: the classic cheat code's detector, the greeting by the hour,
   the moment's frames with and without motion and sound, the pictures, the jingle, the theme
   rules and the derived colours' contrast, a game card's small text in every theme, and the
   generated Love All table. The player's own path (keys, pad, settings.json, the routes) is in
   tests/native/test_player_ui.py. */

#include "launcher_secret.h"
#include "launcher_themes.h"
#include "nk_ui.h"
#include "nk_ui_draw.h"
#include "nk_ui_waves.h"
#include "nk_ui_widgets.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
            ++g_failures;                                                              \
        }                                                                              \
    } while (0)

static const LauncherSecretKey kCode[LAUNCHER_SECRET_STEPS] = {
    LAUNCHER_SECRET_KEY_UP, LAUNCHER_SECRET_KEY_UP, LAUNCHER_SECRET_KEY_DOWN,
    LAUNCHER_SECRET_KEY_DOWN, LAUNCHER_SECRET_KEY_LEFT, LAUNCHER_SECRET_KEY_RIGHT,
    LAUNCHER_SECRET_KEY_LEFT, LAUNCHER_SECRET_KEY_RIGHT, LAUNCHER_SECRET_KEY_B,
    LAUNCHER_SECRET_KEY_A};

/* Feeds keys 0.2 s apart from *now; returns the last verdict and counts the swallows. */
static LauncherSecretVerdict feed_keys(LauncherSecretDetector *det, const LauncherSecretKey *keys,
                                       size_t count, double *now, size_t *swallowed) {
    LauncherSecretVerdict verdict = LAUNCHER_SECRET_PASS;
    for (size_t i = 0u; i < count; ++i) {
        *now += 0.2;
        verdict = launcher_secret_feed(det, keys[i], *now);
        if (verdict == LAUNCHER_SECRET_SWALLOW && swallowed != NULL) ++*swallowed;
    }
    return verdict;
}

static void test_detector(void) {
    LauncherSecretDetector det;
    double now = 10.0;
    size_t swallowed = 0u;
    launcher_secret_reset(&det);

    /* The code, once: only the B before the A is swallowed, the A is FOUND. */
    for (size_t i = 0u; i < LAUNCHER_SECRET_STEPS; ++i) {
        LauncherSecretVerdict v;
        now += 0.2;
        v = launcher_secret_feed(&det, kCode[i], now);
        if (i < 8u) CHECK(v == LAUNCHER_SECRET_PASS);
        if (i == 8u) CHECK(v == LAUNCHER_SECRET_SWALLOW);
        if (i == 9u) CHECK(v == LAUNCHER_SECRET_FOUND);
        if (i < 9u) CHECK(launcher_secret_progress(&det) == i + 1u);
    }
    CHECK(launcher_secret_progress(&det) == 0u);

    /* A wrong press: the code is not found; Back and Select are not swallowed. */
    {
        const LauncherSecretKey wrong[] = {
            LAUNCHER_SECRET_KEY_UP, LAUNCHER_SECRET_KEY_UP, LAUNCHER_SECRET_KEY_DOWN,
            LAUNCHER_SECRET_KEY_DOWN, LAUNCHER_SECRET_KEY_LEFT, LAUNCHER_SECRET_KEY_LEFT,
            LAUNCHER_SECRET_KEY_LEFT, LAUNCHER_SECRET_KEY_RIGHT, LAUNCHER_SECRET_KEY_B,
            LAUNCHER_SECRET_KEY_A};
        swallowed = 0u;
        CHECK(feed_keys(&det, wrong, 10u, &now, &swallowed) == LAUNCHER_SECRET_PASS);
        CHECK(swallowed == 0u);
    }
    /* Another key in the middle starts it again. */
    {
        LauncherSecretKey other[LAUNCHER_SECRET_STEPS + 1u];
        memcpy(other, kCode, 5u * sizeof(other[0]));
        other[5] = LAUNCHER_SECRET_KEY_OTHER;
        memcpy(other + 6, kCode + 5, 5u * sizeof(other[0]));
        launcher_secret_reset(&det);
        CHECK(feed_keys(&det, other, 11u, &now, NULL) == LAUNCHER_SECRET_PASS);
    }
    /* Extra presses before it do not matter (Up, Up, Up, ... still matches). */
    {
        const LauncherSecretKey extra[] = {LAUNCHER_SECRET_KEY_UP, LAUNCHER_SECRET_KEY_DOWN,
                                           LAUNCHER_SECRET_KEY_UP};
        launcher_secret_reset(&det);
        (void)feed_keys(&det, extra, 3u, &now, NULL);
        CHECK(feed_keys(&det, kCode, 10u, &now, NULL) == LAUNCHER_SECRET_FOUND);
    }
    /* A pause longer than the gap starts it again; the rest of the code then is no code. */
    launcher_secret_reset(&det);
    (void)feed_keys(&det, kCode, 4u, &now, NULL);
    now += LAUNCHER_SECRET_GAP_S + 0.1;
    CHECK(feed_keys(&det, kCode + 4, 6u, &now, NULL) == LAUNCHER_SECRET_PASS);
    CHECK(launcher_secret_progress(&det) == 0u);
    /* A pause just inside the gap keeps it. */
    launcher_secret_reset(&det);
    (void)feed_keys(&det, kCode, 4u, &now, NULL);
    now += LAUNCHER_SECRET_GAP_S - 0.25;
    CHECK(feed_keys(&det, kCode + 4, 6u, &now, NULL) == LAUNCHER_SECRET_FOUND);
    /* No press (a release, a repeat) changes nothing, not even the clock. */
    launcher_secret_reset(&det);
    (void)feed_keys(&det, kCode, 9u, &now, NULL);
    CHECK(launcher_secret_feed(&det, LAUNCHER_SECRET_KEY_NONE, now + 0.1) == LAUNCHER_SECRET_PASS);
    CHECK(launcher_secret_progress(&det) == 9u);
    CHECK(launcher_secret_feed(&det, LAUNCHER_SECRET_KEY_A, now + 0.2) == LAUNCHER_SECRET_FOUND);
    CHECK(launcher_secret_feed(NULL, LAUNCHER_SECRET_KEY_A, now) == LAUNCHER_SECRET_PASS);
}

static void test_key_for_event(void) {
    NkUiEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.down = true;
    ev.type = NK_UI_EV_NAV;
    ev.dir = NK_UI_DIR_UP;
    CHECK(launcher_secret_key_for_event(&ev) == LAUNCHER_SECRET_KEY_UP);
    ev.dir = NK_UI_DIR_DOWN;
    CHECK(launcher_secret_key_for_event(&ev) == LAUNCHER_SECRET_KEY_DOWN);
    ev.dir = NK_UI_DIR_LEFT;
    CHECK(launcher_secret_key_for_event(&ev) == LAUNCHER_SECRET_KEY_LEFT);
    ev.dir = NK_UI_DIR_RIGHT;
    CHECK(launcher_secret_key_for_event(&ev) == LAUNCHER_SECRET_KEY_RIGHT);
    ev.type = NK_UI_EV_BACK;
    CHECK(launcher_secret_key_for_event(&ev) == LAUNCHER_SECRET_KEY_B);
    ev.type = NK_UI_EV_ACTIVATE;
    CHECK(launcher_secret_key_for_event(&ev) == LAUNCHER_SECRET_KEY_A);
    ev.type = NK_UI_EV_PAGE;
    CHECK(launcher_secret_key_for_event(&ev) == LAUNCHER_SECRET_KEY_OTHER);
    ev.type = NK_UI_EV_ACTIVATE;
    ev.repeat = true;
    CHECK(launcher_secret_key_for_event(&ev) == LAUNCHER_SECRET_KEY_NONE);
    ev.repeat = false;
    ev.down = false;
    CHECK(launcher_secret_key_for_event(&ev) == LAUNCHER_SECRET_KEY_NONE);
    ev.down = true;
    ev.type = NK_UI_EV_POINTER;
    CHECK(launcher_secret_key_for_event(&ev) == LAUNCHER_SECRET_KEY_NONE);
    ev.type = NK_UI_EV_WHEEL;
    CHECK(launcher_secret_key_for_event(&ev) == LAUNCHER_SECRET_KEY_NONE);
    CHECK(launcher_secret_key_for_event(NULL) == LAUNCHER_SECRET_KEY_NONE);
}

static void test_greeting(void) {
    struct { int h, m; const char *want; } cases[] = {
        {4, 59, "Good evening."},   {5, 0, "Good morning."},    {11, 59, "Good morning."},
        {12, 0, "Good afternoon."}, {17, 59, "Good afternoon."}, {18, 0, "Good evening."},
        {0, 0, "Good evening."},    {23, 59, "Good evening."},
    };
    for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const char *got = launcher_secret_greeting(cases[i].h, cases[i].m);
        if (strcmp(got, cases[i].want) != 0) {
            fprintf(stderr, "FAIL greeting %02d:%02d: %s, want %s\n", cases[i].h, cases[i].m, got,
                    cases[i].want);
            ++g_failures;
        }
    }
    CHECK(strcmp(LAUNCHER_SECRET_FAREWELL, "Please come again soon!") == 0);
}

static void test_moment(void) {
    LauncherMoment m;
    LauncherMomentFrame f;
    bool opened = false;
    double prev = 100.0;

    /* With motion: ripple, confetti, the toast easing in, then Love All at the handover. */
    launcher_moment_start(&m, LAUNCHER_MOMENT_FOUND, 100.0, false, true, "Good morning.");
    CHECK(m.motion && m.sound);
    f = launcher_moment_frame(&m, 100.0, 100.5);
    CHECK(f.active && f.ripple && f.confetti && f.toast);
    CHECK(f.ripple_strength > 0.5f && f.toast_alpha > 0.9f);
    f = launcher_moment_frame(&m, 100.0, 100.2);
    CHECK(f.toast && f.toast_alpha < 0.5f && f.toast_rise > 0.0f);
    for (int i = 1; i <= 240; ++i) {
        double now = 100.0 + i / 60.0;
        f = launcher_moment_frame(&m, prev, now);
        if (f.open_love_all) {
            CHECK(!opened);
            CHECK(now >= 100.0 + LAUNCHER_MOMENT_RIPPLE_S);
            opened = true;
        }
        prev = now;
    }
    CHECK(opened);
    f = launcher_moment_frame(&m, 102.0, 102.0 + 0.01);
    CHECK(f.active && !f.ripple && f.confetti);
    f = launcher_moment_frame(&m, 104.0, 100.0 + LAUNCHER_MOMENT_TOAST_S + 0.01);
    CHECK(!f.active && !f.toast);

    /* Reduce motion: no ripple, no confetti, the toast alone at full strength, Love All at
       once. UI sounds off: no jingle. */
    launcher_moment_start(&m, LAUNCHER_MOMENT_FOUND, 200.0, true, false, "Good evening.");
    CHECK(!m.motion && !m.sound);
    f = launcher_moment_frame(&m, 199.99, 200.0);
    CHECK(f.active && !f.ripple && !f.confetti && f.toast && f.open_love_all);
    CHECK(f.toast_alpha == 1.0f && f.toast_rise == 0.0f);
    f = launcher_moment_frame(&m, 200.0, 201.0);
    CHECK(!f.ripple && !f.confetti && f.toast && !f.open_love_all && f.toast_alpha == 1.0f);

    /* The farewell: the toast alone, never a jingle, never Love All. */
    launcher_moment_start(&m, LAUNCHER_MOMENT_FAREWELL, 300.0, false, true, LAUNCHER_SECRET_FAREWELL);
    CHECK(!m.sound);
    f = launcher_moment_frame(&m, 300.0, 301.0);
    CHECK(f.active && f.toast && !f.ripple && !f.confetti && !f.open_love_all);
    f = launcher_moment_frame(&m, 301.0, 300.0 + LAUNCHER_MOMENT_FAREWELL_S + 0.01);
    CHECK(!f.active);
    f = launcher_moment_frame(NULL, 0.0, 1.0);
    CHECK(!f.active);
}

static bool shape_in(const NkUiShape *s, float x0, float y0, float x1, float y1) {
    if (s->kind == NK_UI_SHAPE_POLY) {
        for (unsigned i = 0u; i < s->count; ++i) {
            float x = s->v[2u * i], y = s->v[2u * i + 1u];
            if (x < x0 || x > x1 || y < y0 || y > y1) return false;
        }
    }
    return true;
}

static void test_pictures(void) {
    NkUiShape ripple[LAUNCHER_RIPPLE_SHAPES_MAX];
    NkUiShape confetti[LAUNCHER_CONFETTI_PIECES];
    const NkUiShapeArt *mark = nk_ui_art_n1_mark();
    const uint32_t colors[] = {0xFF0000FFu, 0x00FF00FFu};
    size_t n = launcher_ripple_shapes(0.6f, 1.0f, ripple, LAUNCHER_RIPPLE_SHAPES_MAX);
    CHECK(n > mark->count && n <= LAUNCHER_RIPPLE_SHAPES_MAX);
    for (size_t i = 0u; i < n; ++i) {
        CHECK(ripple[i].kind == NK_UI_SHAPE_POLY && ripple[i].count >= 3u &&
              ripple[i].count <= NK_UI_SHAPE_MAX_POINTS);
        CHECK(shape_in(&ripple[i], mark->view_x - 14.0f, mark->view_y - 14.0f,
                       mark->view_x + mark->view_w + 14.0f, mark->view_y + mark->view_h + 14.0f));
    }
    /* At rest the strips tile the mark unmoved: a strength of 0 is the mark itself. */
    CHECK(launcher_ripple_shapes(0.6f, 0.0f, ripple, LAUNCHER_RIPPLE_SHAPES_MAX) == n);
    CHECK(launcher_ripple_shapes(0.6f, 1.0f, ripple, 3u) <= 3u);

    n = launcher_confetti_shapes(1.0f, 1280.0f, 720.0f, colors, 2u, confetti,
                                 LAUNCHER_CONFETTI_PIECES);
    CHECK(n > 0u && n <= LAUNCHER_CONFETTI_PIECES);
    for (size_t i = 0u; i < n; ++i) {
        CHECK((confetti[i].rgba & 0xFFFFFF00u) == 0xFF000000u ||
              (confetti[i].rgba & 0xFFFFFF00u) == 0x00FF0000u);
    }
    {
        /* The same fall every run. */
        NkUiShape again[LAUNCHER_CONFETTI_PIECES];
        size_t m = launcher_confetti_shapes(1.0f, 1280.0f, 720.0f, colors, 2u, again,
                                            LAUNCHER_CONFETTI_PIECES);
        CHECK(m == n && memcmp(again, confetti, n * sizeof(again[0])) == 0);
    }
    CHECK(launcher_confetti_shapes(1.0f, 1280.0f, 720.0f, colors, 0u, confetti,
                                   LAUNCHER_CONFETTI_PIECES) == 0u);
}

static void test_jingle(void) {
    size_t total = launcher_jingle_pcm(NULL, 0u, LAUNCHER_JINGLE_RATE);
    int16_t *pcm;
    double energy = 0.0;
    int peak = 0;
    CHECK(total > (size_t)(LAUNCHER_JINGLE_RATE * 0.6) && total < (size_t)LAUNCHER_JINGLE_RATE * 2u);
    pcm = (int16_t *)calloc(total, sizeof(*pcm));
    CHECK(pcm != NULL);
    if (pcm == NULL) return;
    CHECK(launcher_jingle_pcm(pcm, total, LAUNCHER_JINGLE_RATE) == total);
    for (size_t i = 0u; i < total; ++i) {
        int v = pcm[i] < 0 ? -pcm[i] : pcm[i];
        if (v > peak) peak = v;
        energy += (double)pcm[i] * pcm[i];
    }
    CHECK(peak > 4000 && peak < 32767);
    CHECK(sqrt(energy / (double)total) > 800.0);
    /* It ends in silence: no click when the stream runs out. */
    CHECK(abs(pcm[total - 1u]) < 64);
    free(pcm);
}

static LauncherThemeContext context(const char (*unlocks)[LAUNCHER_THEME_ID_MAX], size_t count) {
    LauncherThemeContext ctx;
    ctx.unlocks = unlocks;
    ctx.unlock_count = count;
    ctx.month = 6;
    ctx.day = 15;
    return ctx;
}

static void test_theme_rules(void) {
    static const char unlocks[1][LAUNCHER_THEME_ID_MAX] = {LAUNCHER_THEME_UNLOCK_WAVE};
    LauncherThemeContext none = context(NULL, 0u);
    LauncherThemeContext found = context(unlocks, 1u);
    const LauncherTheme *wave = launcher_theme_find(LAUNCHER_THEME_WAVE_ID);
    const LauncherTheme *standard = launcher_theme_standard();
    CHECK(launcher_theme_count() >= 2u);
    CHECK(standard != NULL && strcmp(standard->id, LAUNCHER_THEME_STANDARD_ID) == 0);
    CHECK(wave != NULL && strcmp(wave->name, LAUNCHER_THEME_WAVE_NAME) == 0);
    CHECK(wave != NULL && wave->rule == LAUNCHER_THEME_UNLOCKED && wave->colors == NULL);
    if (wave == NULL || standard == NULL) return;

    /* Before the code: only Standard is offered, and a saved choice of the wave theme draws
       Standard. */
    CHECK(!launcher_theme_available(wave, &none));
    CHECK(launcher_theme_available_count(&none) == 1u);
    CHECK(launcher_theme_pick(LAUNCHER_THEME_WAVE_ID, &none) == standard);
    CHECK(launcher_theme_pick(NULL, &none) == standard);
    CHECK(launcher_theme_next(NULL, &none) == standard);
    /* After it: both are offered and cycle. */
    CHECK(launcher_theme_has_unlock(&found, LAUNCHER_THEME_UNLOCK_WAVE));
    CHECK(launcher_theme_available(wave, &found));
    CHECK(launcher_theme_available_count(&found) == 2u);
    CHECK(launcher_theme_pick(LAUNCHER_THEME_WAVE_ID, &found) == wave);
    CHECK(launcher_theme_pick("", &found) == standard);
    CHECK(launcher_theme_pick("no-such-theme", &found) == standard);
    CHECK(launcher_theme_next(LAUNCHER_THEME_STANDARD_ID, &found) == wave);
    CHECK(launcher_theme_next(LAUNCHER_THEME_WAVE_ID, &found) == standard);
    for (size_t i = 0u; i < launcher_theme_count(); ++i) {
        const LauncherTheme *t = launcher_theme_at(i);
        CHECK(t != NULL && strlen(t->id) < LAUNCHER_THEME_ID_MAX);
    }
    CHECK(launcher_theme_at(launcher_theme_count()) == NULL);
}

static void test_theme_date_rule(void) {
    /* A dated entry, checked by the rule alone (no seasonal theme ships). */
    LauncherTheme winter;
    LauncherThemeContext ctx = context(NULL, 0u);
    memset(&winter, 0, sizeof(winter));
    winter.id = "test-dates";
    winter.name = "Test";
    winter.rule = LAUNCHER_THEME_DATES;
    winter.from_mmdd = 1215;
    winter.to_mmdd = 105;
    ctx.month = 12; ctx.day = 14;
    CHECK(!launcher_theme_available(&winter, &ctx));
    ctx.day = 15;
    CHECK(launcher_theme_available(&winter, &ctx));
    ctx.month = 1; ctx.day = 5;
    CHECK(launcher_theme_available(&winter, &ctx));
    ctx.day = 6;
    CHECK(!launcher_theme_available(&winter, &ctx));
    ctx.month = 0; ctx.day = 0;
    CHECK(!launcher_theme_available(&winter, &ctx));
    winter.from_mmdd = 301;
    winter.to_mmdd = 331;
    ctx.month = 3; ctx.day = 31;
    CHECK(launcher_theme_available(&winter, &ctx));
    ctx.month = 4; ctx.day = 1;
    CHECK(!launcher_theme_available(&winter, &ctx));
}

static void check_contrast(const char *what, uint32_t fg, uint32_t bg, double want) {
    double got = launcher_theme_contrast(fg, bg);
    if (got + 1e-6 < want) {
        fprintf(stderr, "FAIL %s: %.2f:1 < %.2f:1 (%08X on %08X)\n", what, got, want, fg, bg);
        ++g_failures;
    }
}

/* The brightest wave the launcher draws behind text is a luminance, not a colour
   (NK_UI_WAVES_LUMINANCE_MAX), so text over the waves is checked against that luminance. */
static double srgb_relative_luminance(uint32_t rgba) {
    double lin[3];
    unsigned i;
    for (i = 0u; i < 3u; ++i) {
        double c = (double)((rgba >> (24u - 8u * i)) & 0xFFu) / 255.0;
        lin[i] = c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
    }
    return 0.2126 * lin[0] + 0.7152 * lin[1] + 0.0722 * lin[2];
}

static void check_over_waves(const char *what, uint32_t fg, double want) {
    double got = (srgb_relative_luminance(fg) + 0.05) / (NK_UI_WAVES_LUMINANCE_MAX + 0.05);
    if (got + 1e-6 < want) {
        fprintf(stderr, "FAIL %s: %.2f:1 < %.2f:1 over the brightest wave (%08X)\n", what, got,
                want, fg);
        ++g_failures;
    }
}

static void check_derived(uint32_t accent, uint32_t ground) {
    NkUiTheme t;
    launcher_theme_derive(accent, ground, &t);
    check_contrast("paper on surface", t.paper, t.surface, 7.0);
    check_contrast("paper on surface_high", t.paper, t.surface_high, 7.0);
    check_contrast("muted on surface_high", t.muted, t.surface_high, 4.5);
    check_over_waves("paper", t.paper, 4.5);
    check_over_waves("muted", t.muted, 4.5);
    check_over_waves("error", t.error, 4.5);
    check_contrast("dim on surface_high", t.dim, t.surface_high, 3.0);
    check_contrast("accent on surface_high", t.accent_dark, t.surface_high, 3.0);
    check_contrast("ink on accent", t.ink, t.accent_dark, 4.5);
    check_contrast("ready on surface_high", t.ready, t.surface_high, 4.5);
    check_contrast("warning on surface_high", t.warning, t.surface_high, 4.5);
    check_contrast("info on surface_high", t.info, t.surface_high, 4.5);
    check_contrast("error on surface_high", t.error, t.surface_high, 4.5);
    check_contrast("art_label on surface", t.art_label, t.surface, 7.0);
    CHECK((t.surface & 0xFFu) == 0xFFu && (t.paper & 0xFFu) == 0xFFu);
}

static void test_theme_colors(void) {
    NkUiTheme out;
    double c = launcher_theme_contrast(0xFFFFFFFFu, 0x000000FFu);
    CHECK(c > 20.9 && c < 21.1);
    CHECK(fabs(launcher_theme_contrast(0x777777FFu, 0x777777FFu) - 1.0) < 1e-9);
    /* Standard is the N1 set itself. */
    launcher_theme_colors(launcher_theme_standard(), &out);
    CHECK(memcmp(&out, nk_ui_theme_n1(), sizeof(out)) == 0);
    /* The wave theme, and any accent a later Custom theme may give: every text colour keeps its
       contrast. */
    {
        const LauncherTheme *wave = launcher_theme_find(LAUNCHER_THEME_WAVE_ID);
        if (wave != NULL) check_derived(wave->accent_rgba, wave->ground_rgba);
    }
    {
        const uint32_t accents[] = {0xFF0000FFu, 0xFFFF00FFu, 0x00FF00FFu, 0x0000FFFFu,
                                    0x202020FFu, 0xFFFFFFFFu, 0x8A2BE2FFu, 0xFF8C00FFu};
        for (size_t i = 0u; i < sizeof(accents) / sizeof(accents[0]); ++i) {
            check_derived(accents[i], 0x0B0F14FFu);
            check_derived(accents[i], 0x20262EFFu);
        }
    }
}

/* #4543: a game card's disc ID and the caption of its art placeholder, as nk_ui_tile draws them,
   read at 4.5:1 on what they are drawn on, in every shipped theme, in each state of the card
   (at rest, focused, hovered, pressed) and on each art tint. What lies under a text is the last
   rectangle drawn before it that covers it. */
#define CARD_TEST_ID 0x40u
#define CARD_TEST_BUTTON 0x41u
#define CARD_TEST_WIDTH 220.0f

typedef struct {
    uint32_t fill;
    uint32_t text;
    uint32_t under;
} CardTextLook;

static void card_push_pointer(NkUi *ui, float x, float y, bool down) {
    NkUiEvent event;
    memset(&event, 0, sizeof(event));
    event.type = NK_UI_EV_POINTER;
    event.x = x;
    event.y = y;
    event.down = down;
    nk_ui_push_event(ui, &event);
}

static const NkUiDrawList *card_frame(NkUi *ui, const char *art_key, NkUiId focus) {
    NkUiLayout layout;
    NkUiTileSpec spec;
    memset(&layout, 0, sizeof(layout));
    layout.width = (NkUiSizing){NK_UI_SIZE_GROW, 0.0f, 0.0f, 0.0f};
    layout.height = (NkUiSizing){NK_UI_SIZE_GROW, 0.0f, 0.0f, 0.0f};
    layout.direction = NK_UI_LAYOUT_ROW;
    layout.gap = 16.0f;
    memset(&spec, 0, sizeof(spec));
    spec.title = "Card";
    spec.disc_id = "ULUS00000";
    spec.status_word = "Ready";
    spec.art_key = art_key;
    spec.width = CARD_TEST_WIDTH;
    nk_ui_begin(ui, 1.0);
    if (focus != 0u) nk_ui_focus(ui, focus);
    if (nk_ui_begin_container(ui, 1u, &layout, NULL)) {
        (void)nk_ui_button(ui, CARD_TEST_BUTTON, "Other", 0u);
        (void)nk_ui_tile(ui, CARD_TEST_ID, &spec);
        nk_ui_end_container(ui);
    }
    return nk_ui_end(ui);
}

/* The colour of the text `element` draws, of the card's fill, and of the last rectangle drawn
   before the text that covers it. */
static bool card_text_look(const NkUiDrawList *draw, NkUiId element, CardTextLook *look) {
    memset(look, 0, sizeof(*look));
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &draw->cmd[i];
        if (cmd->element_id == CARD_TEST_ID && cmd->kind == NK_UI_DRAW_RECTANGLE) {
            look->fill = cmd->rgba_pm;
        }
        if (cmd->element_id != element || cmd->kind != NK_UI_DRAW_TEXT) continue;
        look->text = cmd->rgba_pm;
        for (uint32_t j = i; j-- > 0u;) {
            const NkUiDrawCmd *under = &draw->cmd[j];
            if (under->kind == NK_UI_DRAW_RECTANGLE && under->bounds[0] <= cmd->bounds[0] &&
                under->bounds[1] <= cmd->bounds[1] && under->bounds[2] >= cmd->bounds[2] &&
                under->bounds[3] >= cmd->bounds[3]) {
                look->under = under->rgba_pm;
                return true;
            }
        }
        return false;
    }
    return false;
}

static void check_card_texts(const NkUiDrawList *draw, const char *theme, const char *state,
                             uint32_t want_fill, uint32_t tint) {
    const NkUiId texts[2] = {nk_ui_child_id(CARD_TEST_ID, 10u),
                             nk_ui_child_id(nk_ui_child_id(CARD_TEST_ID, 3u), 3u)};
    const char *names[2] = {"the disc ID", "the art placeholder's caption"};
    for (size_t k = 0u; k < 2u; ++k) {
        CardTextLook look;
        char what[160];
        if (!card_text_look(draw, texts[k], &look)) {
            fprintf(stderr, "FAIL %s, %s card: %s not drawn over a rectangle\n", theme, state,
                    names[k]);
            ++g_failures;
            continue;
        }
        if (look.fill != want_fill) {
            fprintf(stderr, "FAIL %s, %s card: filled %08X, not %08X\n", theme, state,
                    (unsigned)look.fill, (unsigned)want_fill);
            ++g_failures;
        }
        /* The disc ID sits on the card's fill, the caption on the art tint; both are opaque. */
        if (look.under != (k == 0u ? want_fill : tint) || (look.text & 0xFFu) != 0xFFu) {
            fprintf(stderr, "FAIL %s, %s card: %s is %08X over %08X\n", theme, state, names[k],
                    (unsigned)look.text, (unsigned)look.under);
            ++g_failures;
        }
        (void)snprintf(what, sizeof(what), "%s, %s card on tint %08X: %s", theme, state,
                       (unsigned)tint, names[k]);
        check_contrast(what, look.text, look.under, 4.5);
    }
}

/* #5006: a page's scroll bar thumb reads at 3:1 on its track and on the page, in every shipped
   theme. The thumb and the track are the first rectangles drawn for their parts. */
static void test_scroll_bar_thumb_contrast(void) {
    NkUiTextBackend fixed = nk_ui_text_fixed();
    const NkUiId page = 0x50u;
    for (size_t index = 0u; index < launcher_theme_count(); ++index) {
        const LauncherTheme *theme = launcher_theme_at(index);
        const NkUiDrawList *draw = NULL;
        NkUiTheme colors;
        NkUiConfig config;
        NkUiViewport viewport;
        NkUiLayout layout;
        uint32_t thumb = 0u;
        uint32_t track = 0u;
        NkUi *ui;
        launcher_theme_colors(theme, &colors);
        memset(&config, 0, sizeof(config));
        config.host = NK_UI_HOST_LAUNCHER;
        config.text = &fixed;
        config.theme = &colors;
        ui = nk_ui_create(&config);
        CHECK(ui != NULL);
        if (ui == NULL) continue;
        memset(&viewport, 0, sizeof(viewport));
        viewport.pixel_w = 640;
        viewport.pixel_h = 400;
        viewport.display_scale = 1.0f;
        viewport.text_size_pct = 100;
        nk_ui_set_viewport(ui, &viewport);
        memset(&layout, 0, sizeof(layout));
        layout.width = (NkUiSizing){NK_UI_SIZE_GROW, 0.0f, 0.0f, 0.0f};
        layout.height = (NkUiSizing){NK_UI_SIZE_FIXED, 120.0f, 0.0f, 0.0f};
        layout.direction = NK_UI_LAYOUT_COLUMN;
        layout.scroll = true;
        layout.scroll_bar = true;
        for (int frame = 0; frame < 3; ++frame) {
            nk_ui_begin(ui, 1.0);
            if (nk_ui_begin_container(ui, page, &layout, NULL)) {
                for (NkUiId id = 0x51u; id < 0x5Bu; ++id) {
                    (void)nk_ui_button(ui, id, "Row", NK_UI_BUTTON_GROW);
                }
                nk_ui_end_container(ui);
            }
            draw = nk_ui_end(ui);
        }
        for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
            if (draw->cmd[i].kind != NK_UI_DRAW_RECTANGLE) continue;
            if (thumb == 0u &&
                draw->cmd[i].element_id == nk_ui_child_id(page, NK_UI_SCROLLBAR_THUMB_PART)) {
                thumb = draw->cmd[i].rgba_pm;
            }
            if (track == 0u &&
                draw->cmd[i].element_id == nk_ui_child_id(page, NK_UI_SCROLLBAR_TRACK_PART)) {
                track = draw->cmd[i].rgba_pm;
            }
        }
        CHECK(thumb != 0u && track != 0u);
        CHECK((thumb & 0xFFu) == 0xFFu && (track & 0xFFu) == 0xFFu);
        check_contrast(theme->id, thumb, track, 3.0);
        check_contrast(theme->id, thumb, colors.surface, 3.0);
        nk_ui_destroy(ui);
    }
}

/* The box round every piece of `id`'s borders in one colour, in device px (a border is drawn as
   its sides and corners). Returns the place in the list of the outermost border's straight run
   along the top, whose height is that border's width; -1 for none. */
static int border_box(const NkUiDrawList *draw, NkUiId id, uint32_t rgba, int box[4]) {
    int top = -1;
    bool any = false;
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &draw->cmd[i];
        if (cmd->kind != NK_UI_DRAW_BORDER || cmd->element_id != id || cmd->rgba_pm != rgba) continue;
        if ((!any || cmd->bounds[1] < box[1]) &&
            cmd->bounds[2] - cmd->bounds[0] > 2 * (cmd->bounds[3] - cmd->bounds[1])) {
            top = (int)i;
        }
        for (int side = 0; side < 4; ++side) {
            if (!any || (side < 2 ? cmd->bounds[side] < box[side] : cmd->bounds[side] > box[side])) {
                box[side] = cmd->bounds[side];
            }
        }
        any = true;
    }
    return top;
}

/* `width` logical px as a whole number of device px, at least one. */
static int ring_px(float width, float density) {
    const int px = (int)floorf(width * density + 0.5f);
    return px > 1 ? px : 1;
}

/* The focus ring in one window, the standard one or the one for high contrast: its bright band
   (the accent, or white) and the dark band under it (the surface, or black), in device px, around
   a primary button, whose fill is the accent's own colour, placed off the pixel grid. */
static void check_ring_bands(const char *theme, const NkUiTheme *colors, bool high_contrast,
                             int pixel_w, int pixel_h, float display_scale) {
    const uint32_t dark_rgba = high_contrast ? 0x000000FFu : colors->surface;
    const uint32_t bright_rgba = high_contrast ? 0xFFFFFFFFu : colors->focus;
    const float bright_logical = high_contrast ? NK_UI_FOCUS_HC_RING_WIDTH : NK_UI_FOCUS_RING_WIDTH;
    const float edge_logical = high_contrast ? NK_UI_FOCUS_HC_KEYLINE : NK_UI_FOCUS_RING_EDGE;
    NkUiPrefs prefs;
    NkUiTextBackend fixed = nk_ui_text_fixed();
    const NkUiId button = 0x61u;
    const NkUiDrawList *draw = NULL;
    NkUiConfig config;
    NkUiViewport viewport;
    NkUiLayout layout;
    NkUiRect rect;
    NkUi *ui;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &fixed;
    config.theme = colors;
    ui = nk_ui_create(&config);
    CHECK(ui != NULL);
    if (ui == NULL) return;
    memset(&viewport, 0, sizeof(viewport));
    viewport.pixel_w = pixel_w;
    viewport.pixel_h = pixel_h;
    viewport.display_scale = display_scale;
    viewport.text_size_pct = 100;
    viewport.min_logical_w = 1280.0f;
    viewport.min_logical_h = 720.0f;
    nk_ui_set_viewport(ui, &viewport);
    memset(&prefs, 0, sizeof(prefs));
    prefs.high_contrast_focus = high_contrast;
    nk_ui_set_prefs(ui, &prefs);
    memset(&layout, 0, sizeof(layout));
    layout.width = (NkUiSizing){NK_UI_SIZE_GROW, 0.0f, 0.0f, 0.0f};
    layout.height = (NkUiSizing){NK_UI_SIZE_FIT, 0.0f, 0.0f, 0.0f};
    layout.direction = NK_UI_LAYOUT_COLUMN;
    for (int step = 0; step < 8; ++step) {
        const float density = nk_ui_scale_for_viewport(&viewport).density;
        layout.padding_left = 40.0f + (float)step * 0.25f;
        layout.padding_top = 40.0f + (float)step * 0.25f;
        nk_ui_focus(ui, button);
        for (int frame = 0; frame < 3; ++frame) {
            nk_ui_begin(ui, 10.0 * step + frame);
            if (nk_ui_begin_container(ui, 0x60u, &layout, NULL)) {
                (void)nk_ui_button(ui, button, "Row", NK_UI_BUTTON_PRIMARY);
                nk_ui_end_container(ui);
            }
            draw = nk_ui_end(ui);
        }
        int dark[4] = {0, 0, 0, 0};
        int accent[4] = {0, 0, 0, 0};
        const int dark_at = border_box(draw, button, dark_rgba, dark);
        const int accent_at = border_box(draw, button, bright_rgba, accent);
        CHECK(dark_at >= 0 && accent_at > dark_at);
        CHECK(nk_ui_element_rect(ui, button, &rect));
        if (dark_at < 0 || accent_at < 0) break;
        const int dark_width = draw->cmd[dark_at].bounds[3] - draw->cmd[dark_at].bounds[1];
        const int accent_width = draw->cmd[accent_at].bounds[3] - draw->cmd[accent_at].bounds[1];
        const NkUiPixelRect at = nk_ui_round_rect(rect, density);
        const int control[4] = {at.x0, at.y0, at.x1, at.y1};
        for (int side = 0; side < 4; ++side) {
            const int out = side < 2 ? -1 : 1;
            const int edge = (dark[side] - accent[side]) * out;
            const int reach = (dark[side] - control[side]) * out;
            const int gap = (accent[side] - control[side]) * out - accent_width;
            /* The dark edge has its own width and the bright band its own; between that and the
               control it is dark for a whole px at least. The dark band ends exactly where the
               control begins: it never covers it and leaves no strip of the page. All of it is
               within the outset, rounded down: a px more is cut off at a list's edge. */
            if (edge != ring_px(edge_logical, density) || gap < 1 ||
                accent_width < (int)(bright_logical * density) || dark_width != reach ||
                reach > (int)floorf(NK_UI_FOCUS_RING_OUTSET * density + 0.01f)) {
                fprintf(stderr, "FAIL %s %sring at %dx%d, %.2fx, side %d: dark %d (%d wide), bright "
                        "%d (%d wide), control %d\n",
                        theme, high_contrast ? "high contrast " : "", pixel_w, pixel_h, (double)density,
                        side, dark[side], dark_width, accent[side], accent_width, control[side]);
                ++g_failures;
            }
        }
    }
    nk_ui_destroy(ui);
}

/* #4573, #6033: the standard ring keeps 4.5:1 on any ground, in every shipped theme. The accent
   touches only its dark edge, on both sides and at every window size, so that pair counts
   wherever the ring is; on a light picture the edge has to stand out from the picture too,
   and on a black one or a panel, where the edge disappears, the accent does. */
static void test_focus_ring_contrast(void) {
    static const int windows[][2] = {{1280, 720}, {960, 540}, {640, 360}, {1600, 900},
                                     {1920, 1080}, {640, 480}, {700, 480}, {800, 600}};
    for (size_t index = 0u; index < launcher_theme_count(); ++index) {
        const LauncherTheme *theme = launcher_theme_at(index);
        NkUiTheme colors;
        launcher_theme_colors(theme, &colors);
        CHECK((colors.focus & 0xFFu) == 0xFFu && (colors.surface & 0xFFu) == 0xFFu);
        check_contrast("focus ring on its dark edge", colors.focus, colors.surface, 4.5);
        check_contrast("focus ring's edge on a white picture", colors.surface, 0xFFFFFFFFu, 4.5);
        check_contrast("focus ring on a black picture", colors.focus, 0x000000FFu, 4.5);
        check_contrast("focus ring on a panel", colors.focus, colors.surface_raised, 4.5);
        check_contrast("focus ring on a control", colors.focus, colors.surface_high, 4.5);
        printf("focus ring, %s: %.2f:1 on its edge, whatever is under it; the edge %.2f:1 on a "
               "white picture; the accent %.2f:1 on black and %.2f:1 against the brightest wave "
               "past the edge\n", theme->id,
               launcher_theme_contrast(colors.focus, colors.surface),
               launcher_theme_contrast(colors.surface, 0xFFFFFFFFu),
               launcher_theme_contrast(colors.focus, 0x000000FFu),
               (srgb_relative_luminance(colors.focus) + 0.05) / (NK_UI_WAVES_LUMINANCE_MAX + 0.05));
        /* The high contrast ring has the same colours in every theme. */
        for (int contrast = 0; contrast < (index == 0u ? 2 : 1); ++contrast) {
            for (size_t w = 0u; w < sizeof(windows) / sizeof(windows[0]); ++w) {
                check_ring_bands(theme->id, &colors, contrast != 0, windows[w][0], windows[w][1], 1.0f);
            }
            /* Every width from the launcher's smallest window to its full layout. */
            for (int w = 640; index == 0u && w < 1280; ++w) {
                check_ring_bands(theme->id, &colors, contrast != 0, w, 720, 1.0f);
            }
            /* Every display scale from 100 to 400 %. At 125 % the standard ring's gap, and at 110 %
               the high contrast ring's black line, went over the last px of the button's own edge,
               which then had no bottom line; at 130 % a strip of the page showed there (#6033). */
            for (int pct = 100; index == 0u && pct <= 400; ++pct) {
                check_ring_bands(theme->id, &colors, contrast != 0, 1280 * pct / 100, 720 * pct / 100,
                                 (float)pct / 100.0f);
            }
        }
    }
}

static void test_card_text_contrast(void) {
    NkUiTextBackend fixed = nk_ui_text_fixed();
    const char *keys[4] = {NULL, NULL, NULL, NULL};
    uint32_t tints[4] = {0u, 0u, 0u, 0u};
    static char key_text[64][8];
    size_t tint_count = 0u;
    /* One art key for each tint nk_ui_art_tint picks. */
    for (unsigned k = 0u; k < 64u && tint_count < 4u; ++k) {
        uint32_t tint;
        bool seen = false;
        (void)snprintf(key_text[k], sizeof(key_text[k]), "K%u", k);
        tint = nk_ui_art_tint(key_text[k]);
        for (size_t t = 0u; t < tint_count; ++t) seen = seen || tints[t] == tint;
        if (!seen) {
            keys[tint_count] = key_text[k];
            tints[tint_count++] = tint;
        }
    }
    CHECK(tint_count == 4u);
    CHECK(launcher_theme_count() >= 2u);
    for (size_t run = 0u; run < 2u * launcher_theme_count(); ++run) {
        const LauncherTheme *theme = launcher_theme_at(run / 2u);
        const bool high_contrast = (run % 2u) != 0u;
        NkUiTheme colors;
        NkUiConfig config;
        NkUiViewport viewport;
        NkUiPrefs prefs;
        NkUi *ui;
        launcher_theme_colors(theme, &colors);
        memset(&config, 0, sizeof(config));
        config.host = NK_UI_HOST_LAUNCHER;
        config.text = &fixed;
        config.theme = &colors;
        ui = nk_ui_create(&config);
        CHECK(ui != NULL);
        if (ui == NULL) continue;
        memset(&viewport, 0, sizeof(viewport));
        viewport.pixel_w = 640;
        viewport.pixel_h = 400;
        viewport.display_scale = 1.0f;
        viewport.text_size_pct = 100;
        nk_ui_set_viewport(ui, &viewport);
        /* The looks are stills: motion is cut, so a fill is its state's own colour. Each theme
           runs with the standard focus ring and with the high-contrast one. */
        memset(&prefs, 0, sizeof(prefs));
        prefs.reduce_motion = true;
        prefs.high_contrast_focus = high_contrast;
        nk_ui_set_prefs(ui, &prefs);
        for (size_t k = 0u; k < tint_count; ++k) {
            const NkUiDrawList *draw = NULL;
            float x = 0.0f;
            float y = 0.0f;
            for (int frame = 0; frame < 3; ++frame) {
                draw = card_frame(ui, keys[k], frame == 0 ? CARD_TEST_BUTTON : 0u);
            }
            for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
                if (draw->cmd[i].element_id == CARD_TEST_ID &&
                    draw->cmd[i].kind == NK_UI_DRAW_RECTANGLE) {
                    x = 0.5f * (float)(draw->cmd[i].bounds[0] + draw->cmd[i].bounds[2]);
                    y = 0.5f * (float)(draw->cmd[i].bounds[1] + draw->cmd[i].bounds[3]);
                }
            }
            CHECK(x > 0.0f && y > 0.0f);
            CHECK(nk_ui_focused(ui) == CARD_TEST_BUTTON);
            check_card_texts(draw, theme->id, "resting", colors.surface_raised, tints[k]);

            (void)card_frame(ui, keys[k], CARD_TEST_ID);
            draw = card_frame(ui, keys[k], 0u);
            CHECK(nk_ui_focused(ui) == CARD_TEST_ID);
            check_card_texts(draw, theme->id, "focused", colors.surface_raised, tints[k]);

            (void)card_frame(ui, keys[k], CARD_TEST_BUTTON);
            card_push_pointer(ui, x, y, false);
            (void)card_frame(ui, keys[k], 0u);
            draw = card_frame(ui, keys[k], 0u);
            CHECK(nk_ui_hovered(ui, CARD_TEST_ID) && nk_ui_focused(ui) == CARD_TEST_BUTTON);
            check_card_texts(draw, theme->id, "hovered", colors.surface_high, tints[k]);

            card_push_pointer(ui, x, y, true);
            (void)card_frame(ui, keys[k], 0u);
            draw = card_frame(ui, keys[k], 0u);
            CHECK(nk_ui_pressed(ui, CARD_TEST_ID));
            check_card_texts(draw, theme->id, "pressed", colors.pressed, tints[k]);

            /* Released away from the card, so nothing is activated, and the pointer leaves. */
            card_push_pointer(ui, 1.0f, 399.0f, false);
            (void)card_frame(ui, keys[k], 0u);
        }
        nk_ui_destroy(ui);
    }
}

static void test_credits_table(void) {
    bool heading = false, entry = false;
    size_t dedications = 0u;
    CHECK(g_love_all_credit_count >= 20u);
    CHECK(g_love_all_credits[0].kind == LOVE_ALL_HEADING);
    for (size_t i = 0u; i < g_love_all_credit_count; ++i) {
        const LoveAllCredit *c = &g_love_all_credits[i];
        CHECK(c->name != NULL && c->name[0] != '\0');
        if (c->kind == LOVE_ALL_HEADING) heading = true;
        if (c->kind == LOVE_ALL_ENTRY) entry = true;
        if (c->kind == LOVE_ALL_DEDICATION) ++dedications;
        if (c->kind != LOVE_ALL_ENTRY) CHECK(c->people == NULL);
    }
    CHECK(heading && entry && dedications == 1u);
    CHECK(g_love_all_credits[g_love_all_credit_count - 1u].kind == LOVE_ALL_DEDICATION);
}

int main(void) {
    test_detector();
    test_key_for_event();
    test_greeting();
    test_moment();
    test_pictures();
    test_jingle();
    test_theme_rules();
    test_theme_date_rule();
    test_theme_colors();
    test_card_text_contrast();
    test_scroll_bar_thumb_contrast();
    test_focus_ring_contrast();
    test_credits_table();
    if (g_failures != 0) {
        fprintf(stderr, "test_launcher_secret: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_launcher_secret: all checks passed\n");
    return 0;
}
