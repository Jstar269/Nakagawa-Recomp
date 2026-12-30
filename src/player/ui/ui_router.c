/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#include "player_ui_nk.h"
#include "../player_state.h"
#include "nk_ui_widgets.h"
#include "nk_ui_text.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PLAYER_UI_ROUTE_DEPTH_MAX 16u

typedef struct {
    PlayerUiRoute route;
    NkUiId focus;
    bool page;  /* the player went to it: opening and leaving it are moves (nk_ui_router_generation) */
} PlayerUiRouteEntry;

struct NkUiRouter {
    PlayerUiRouteEntry entries[PLAYER_UI_ROUTE_DEPTH_MAX];
    size_t depth;
    NkUiId focus_restore; /* 0: nothing to restore */
    unsigned generation;  /* moves when the player goes to another page: what a pick's reply must still match */
};

NkUiRouter *nk_ui_router_create(void) {
    NkUiRouter *router = (NkUiRouter *)calloc(1u, sizeof(*router));
    if (router != NULL) {
        router->entries[0].route = PLAYER_UI_ROUTE_LIBRARY;
        router->depth = 1u;
    }
    return router;
}

void nk_ui_router_destroy(NkUiRouter *router) {
    free(router);
}

typedef enum {
    NK_UI_ROUTE_NOT_DRAWN,
    NK_UI_ROUTE_PAGE,
    NK_UI_ROUTE_QUESTION  /* lies over the page it is asked on */
} NkUiRouteKind;

/* What each route is. A route that is not drawn is refused by replace and push, and its screen can
   never open (#1281: About was missing). A question taken for a page cancels an open file window
   (#5909: "Tell me when a newer version is out?" was missing). There is no default, so a new route
   that is not named here stops the build with -Werror. */
static NkUiRouteKind nk_ui_route_kind(PlayerUiRoute route) {
    switch (route) {
        case PLAYER_UI_ROUTE_LIBRARY:
        case PLAYER_UI_ROUTE_TITLE:
        case PLAYER_UI_ROUTE_ABOUT:
        case PLAYER_UI_ROUTE_REMOVE:
        case PLAYER_UI_ROUTE_SAVES:
        case PLAYER_UI_ROUTE_STEAM:
        case PLAYER_UI_ROUTE_STEAM_ART:
        case PLAYER_UI_ROUTE_QUEUE:
        case PLAYER_UI_ROUTE_LOVE_ALL:
        case PLAYER_UI_ROUTE_CHEATS:
        case PLAYER_UI_ROUTE_ANDROID:
        case PLAYER_UI_ROUTE_ONLINE_UPDATE:
            return NK_UI_ROUTE_PAGE;
        case PLAYER_UI_ROUTE_STOP:
        case PLAYER_UI_ROUTE_REBUILD:
        case PLAYER_UI_ROUTE_LEAVE:
        case PLAYER_UI_ROUTE_ADD_BUILD:
        case PLAYER_UI_ROUTE_UPDATE_QUESTION:
            return NK_UI_ROUTE_QUESTION;
        case PLAYER_UI_ROUTE_SETTINGS:
            break;
    }
    return NK_UI_ROUTE_NOT_DRAWN;
}

static bool nk_ui_router_known(PlayerUiRoute route) {
    return nk_ui_route_kind(route) != NK_UI_ROUTE_NOT_DRAWN;
}

/* Neither a question nor its answer goes to another page. */
bool nk_ui_route_is_question(PlayerUiRoute route) {
    return nk_ui_route_kind(route) == NK_UI_ROUTE_QUESTION;
}

bool nk_ui_router_replace(NkUiRouter *router, PlayerUiRoute route) {
    if (router == NULL || !nk_ui_router_known(route)) {
        return false;
    }
    while (nk_ui_router_pop(router)) {
        /* Each page it leaves counts, a question does not. */
    }
    if (router->entries[0].route != route) router->generation++;
    router->entries[0].route = route;
    router->entries[0].focus = 0u;
    router->depth = 1u;
    router->focus_restore = 0u;
    return true;
}

static bool nk_ui_router_open(NkUiRouter *router, PlayerUiRoute route, bool page) {
    PlayerUiRouteEntry *entry;
    if (router == NULL || !nk_ui_router_known(route) || router->depth == 0u ||
        router->depth >= PLAYER_UI_ROUTE_DEPTH_MAX) {
        return false;
    }
    entry = &router->entries[router->depth++];
    if (page) router->generation++;
    entry->route = route;
    entry->focus = 0u;
    entry->page = page;
    router->focus_restore = 0u;
    return true;
}

bool nk_ui_router_push(NkUiRouter *router, PlayerUiRoute route) {
    return nk_ui_router_open(router, route, !nk_ui_route_is_question(route));
}

bool nk_ui_router_push_by_launcher(NkUiRouter *router, PlayerUiRoute route) {
    return nk_ui_router_open(router, route, false);
}

bool nk_ui_router_pop(NkUiRouter *router) {
    if (router == NULL || router->depth <= 1u) {
        return false;
    }
    --router->depth;
    if (router->entries[router->depth].page) router->generation++;
    router->focus_restore = router->entries[router->depth - 1u].focus;
    return true;
}

bool nk_ui_router_handle_event(NkUiRouter *router, const NkUiEvent *event) {
    if (event == NULL || event->type != NK_UI_EV_BACK) {
        return false;
    }
    (void)nk_ui_router_pop(router);
    return true;
}

PlayerUiRoute nk_ui_router_current(const NkUiRouter *router) {
    return router != NULL && router->depth > 0u
        ? router->entries[router->depth - 1u].route : 0;
}

unsigned nk_ui_router_generation(const NkUiRouter *router) {
    return router != NULL ? router->generation : 0u;
}

size_t nk_ui_router_depth(const NkUiRouter *router) {
    return router != NULL ? router->depth : 0u;
}

void nk_ui_router_set_focus(NkUiRouter *router, NkUiId id) {
    if (router != NULL && router->depth > 0u) {
        router->entries[router->depth - 1u].focus = id;
    }
}

NkUiId nk_ui_router_take_focus_restore(NkUiRouter *router) {
    NkUiId id;
    if (router == NULL) {
        return 0u;
    }
    id = router->focus_restore;
    router->focus_restore = 0u;
    return id;
}

/* Days since 1970-01-01 to a proleptic Gregorian date (civil_from_days, after
   Howard Hinnant's public-domain date algorithms), so the date never depends on
   the host's gmtime or time zone. */
bool player_ui_build_date(long long epoch, char *out, size_t cap) {
    long long z;
    long long era;
    long long doe;
    long long yoe;
    long long doy;
    long long mp;
    long long day;
    long long month;
    long long year;
    int written;
    if (epoch < 0 || out == NULL || cap < 11u) {
        return false;
    }
    z = epoch / 86400 + 719468;
    era = z / 146097;
    doe = z - era * 146097;
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    day = doy - (153 * mp + 2) / 5 + 1;
    month = mp < 10 ? mp + 3 : mp - 9;
    year = yoe + era * 400 + (month <= 2 ? 1 : 0);
    if (year < 1 || year > 9999) {
        return false;
    }
    written = snprintf(out, cap, NK_UI_STR(SHARED_ABOUT_BUILD_DATE), month, day, year);
    return written == 10;
}

void player_ui_version_line(const char *version, long long epoch, char *out, size_t cap) {
    char date[16];
    if (out == NULL || cap == 0u) {
        return;
    }
    if (version == NULL || version[0] == '\0') {
        version = NK_PLAYER_VERSION;
    }
    if (player_ui_build_date(epoch, date, sizeof(date))) {
        (void)snprintf(out, cap, NK_UI_STR(SHARED_ABOUT_VERSION_DATE), version, date);
    } else {
        (void)snprintf(out, cap, NK_UI_STR(SHARED_ABOUT_VERSION_DEV), version);
    }
}

void player_ui_apply_display(NkUi *ui, NkUiViewport *viewport, const PlayerUiDisplay *display,
                             NkUiPromptStyle prompt_style) {
    NkUiPrefs prefs;
    if (ui == NULL || viewport == NULL || display == NULL) {
        return;
    }
    viewport->ui_scale_pct = display->interface_size_pct;
    viewport->text_size_pct = display->text_size_pct == 125 || display->text_size_pct == 150 ||
                                  display->text_size_pct == 200
                                  ? display->text_size_pct : 100;
    memset(&prefs, 0, sizeof(prefs));
    prefs.reduce_motion = display->reduce_motion;
    prefs.high_contrast_focus = display->high_contrast_focus;
    prefs.prompt_style = prompt_style;
    prefs.confirm_east = display->confirm_east;
    prefs.touch = display->touch;
    nk_ui_set_prefs(ui, &prefs);
}

bool player_ui_host_is_pc(NkHostKind host) {
    return host != NK_HOST_ANDROID;
}

bool player_ui_host_offers_recording(NkHostKind host, const char *disc_id) {
    return player_ui_host_is_pc(host) && disc_id != NULL && disc_id[0] != '\0';
}

/* One edge in output pixels: a window-point edge times pixel / window, rounded up for a
   leading edge and down for a trailing one, then kept inside [0, pixel]. */
static int player_ui_safe_edge(int point, int window, int pixel, bool leading) {
    long long scaled = (long long)point * (long long)pixel;
    long long edge = scaled / window;
    if (leading && scaled % window > 0) edge++;
    if (!leading && scaled % window < 0) edge--;
    if (edge < 0) edge = 0;
    if (edge > pixel) edge = pixel;
    return (int)edge;
}

NkUiPixelRect player_ui_safe_pixel_rect(int window_w, int window_h, int pixel_w, int pixel_h,
                                        NkUiPixelRect safe_points) {
    NkUiPixelRect whole = { 0, 0, pixel_w > 0 ? pixel_w : 0, pixel_h > 0 ? pixel_h : 0 };
    NkUiPixelRect safe;
    if (window_w <= 0 || window_h <= 0 || pixel_w <= 0 || pixel_h <= 0) return whole;
    safe.x0 = player_ui_safe_edge(safe_points.x0, window_w, pixel_w, true);
    safe.y0 = player_ui_safe_edge(safe_points.y0, window_h, pixel_h, true);
    safe.x1 = player_ui_safe_edge(safe_points.x1, window_w, pixel_w, false);
    safe.y1 = player_ui_safe_edge(safe_points.y1, window_h, pixel_h, false);
    if (safe.x1 <= safe.x0 || safe.y1 <= safe.y0) return whole;
    return safe;
}

/* A Deck reports the same form in its dock. Treat a wider workspace as a monitor. */
bool player_ui_compact(int form, float width_dp, float height_dp) {
    bool small = width_dp < PLAYER_UI_DESIGN_WIDTH || height_dp < PLAYER_UI_DESIGN_HEIGHT;
    return form == NK_DEVICE_TV || (form == NK_DEVICE_PHONE_OR_TABLET && small) ||
           (form == NK_DEVICE_HANDHELD && (small || width_dp <= PLAYER_UI_DESIGN_WIDTH));
}

/* player_apply_launcher_fullscreen forces compact landscape on and portrait off. */
bool player_ui_launcher_fullscreen_choice(int w, int h, bool compact) {
    return w > h && !compact;
}

int player_ui_fit_panel(NkUiViewport *viewport, bool compact) {
    int system_scale_pct = (int)(viewport->display_scale * 100.0f + 0.5f);
    viewport->min_logical_w = compact ? 960 : PLAYER_UI_DESIGN_WIDTH;
    viewport->min_logical_h = compact ? 540 : PLAYER_UI_DESIGN_HEIGHT;
    if (compact) {
        float x = viewport->pixel_w / viewport->min_logical_w;
        float y = viewport->pixel_h / viewport->min_logical_h;
        viewport->display_scale = x < y ? x : y;
    }
    return system_scale_pct;
}

/* The safe area is in physical pixels. Keep a phone close to its native
   density, allowing space for the keyboard and two full-size tile columns.
   Older dialogs that still need a wide canvas use player_ui_fit_panel. */
int player_ui_fit_viewport(NkUiViewport *viewport, bool compact) {
    if (viewport->pixel_w >= .96f * viewport->pixel_h)
        return player_ui_fit_panel(viewport, compact);
    int system = (int)(viewport->display_scale * 100.0f + .5f);
    viewport->min_logical_w = 390;
    viewport->min_logical_h = 640;
    return system;
}

PlayerUiActionKind player_ui_top_bar(NkUi *ui, NkUiId id, PlayerUiRoute active) {
    NkUiSection sections[3];
    int chosen;
    sections[0].label = NK_UI_STR(SHARED_NAV_LIBRARY);
    sections[0].active = active != PLAYER_UI_ROUTE_ABOUT &&
                         active != PLAYER_UI_ROUTE_SETTINGS;
    sections[0].id = PLAYER_UI_ID_TAB_LIBRARY;
    sections[1].label = NK_UI_STR(SHARED_NAV_ABOUT);
    sections[1].active = active == PLAYER_UI_ROUTE_ABOUT;
    sections[1].id = PLAYER_UI_ID_TAB_ABOUT;
    sections[2].label = NK_UI_STR(SHARED_NAV_SETTINGS);
    sections[2].active = active == PLAYER_UI_ROUTE_SETTINGS;
    sections[2].id = PLAYER_UI_ID_TAB_SETTINGS;
    /* Down from a top-bar tab goes to the nearest control under it. */
    sections[0].down = sections[1].down = sections[2].down = 0u;
    chosen = nk_ui_top_bar(ui, id, sections, 3u,
                           nk_ui_input_chip_label(ui),
                           nk_ui_prompt_style(ui) != NK_UI_PROMPT_KEYCAPS);
    /* LIBRARY stays highlighted on a title page, its parent, and choosing it
       there goes back to the grid; only on the grid itself does it do nothing.
       SETTINGS on the Settings or Controls page closes it, as Start does. */
    if (chosen == 0 && active != PLAYER_UI_ROUTE_LIBRARY) return PLAYER_UI_ACTION_OPEN_LIBRARY;
    if (chosen == 1 && !sections[1].active) return PLAYER_UI_ACTION_OPEN_ABOUT;
    if (chosen == 2 || (chosen < 0 && nk_ui_take_event(ui, NK_UI_EV_MENU, NULL))) {
        return PLAYER_UI_ACTION_OPEN_SETTINGS;
    }
    return PLAYER_UI_ACTION_NONE;
}
