/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#include "nk_ui.h"

#include "nk_ui_draw.h"
#include "nk_ui_focus.h"
#include "nk_ui_input.h"
#include "nk_ui_text.h"
#include "nk_ui_theme.h"
#include "nk_ui_waves.h"
#include "nk_ui_widgets.h"

#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef NK_UI_PSEUDO_LAYOUT_TEST
void nk_ui_pseudo_clamped(const char *source, size_t retained_bytes);
#endif

typedef struct {
    bool active;
    NkUiRect rect;
    NkUiId id;
    NkUiWavesCommand command;
} NkUiPendingWaves;

/* Payload of one Clay custom element, painted when its command comes out of the
   layout so it keeps its place in draw order. */
typedef enum {
    NK_UI_CUSTOM_SLOT_PROMPT = 1,
    NK_UI_CUSTOM_SLOT_SHAPES = 2,
    NK_UI_CUSTOM_SLOT_IMAGE = 3,
    NK_UI_CUSTOM_SLOT_TOGGLE = 4
} NkUiCustomSlotKind;

typedef struct {
    NkUiCustomSlotKind kind;
    NkUiPromptSpec prompt;
    uint32_t symbol_color;
    NkUiShapeArt art;
    const NkUiImage *grey;
    int reveal;
    NkUiImageArt image;
    float image_alpha;      /* how far the image has faded in, 0..1 */
    bool toggle_on;
    bool toggle_disabled;
    bool toggle_held;       /* pressed and not yet released */
    float toggle_pos;       /* where the knob is drawn: 0 at Off's end, 1 at On's (#5338) */
} NkUiCustomSlot;

/* A switch's slide (#5338): when one drawn in the last frame changes state, its knob and track
   ease to the new end over NK_UI_MOTION_FAST. Its state changes at once: only the drawing
   eases. Kept per switch while it is drawn. */
#define NK_UI_TOGGLE_SLIDES 64u
typedef struct {
    NkUiId id;
    uint32_t subject;       /* what the switch stood for (nk_ui_toggle_subject), 0 by default */
    bool on;                /* the state the knob is moving to, or rests at */
    float from;             /* where the knob was when the slide began */
    double start_s;         /* when the slide began */
    bool sliding;
    bool seen;              /* drawn in this frame */
} NkUiToggleSlide;

/* A picture's fade: art that reaches a place already on screen eases in over
   NK_UI_MOTION_SLOW. Kept per picture element while it is drawn. */
#define NK_UI_ART_FADES 64u
typedef struct {
    NkUiId id;
    const NkUiImage *cover;
    const NkUiImage *contain;
    double start_s;         /* when it began to fade in */
    bool fading;            /* it began to fade in; else it was there at once */
    bool seen;              /* drawn in this frame */
} NkUiArtFade;

/* Pictures, shapes and prompt glyphs one frame may draw. A game's page lists up to 256
   achievements (#1316), each with its badge picture or drawn glyph, beside the page's own art and
   the bars' glyphs; 96 dropped the frame of any set past about 80 rows. */
#define NK_UI_CUSTOM_SLOTS 512u /* The small grid can show an icon and a setup badge per game. */
/* A wheel notch scrolls three 16 px lines, Windows' default of three lines a
   notch. A held pointer that scrolls a container further than the slop is a
   drag, so its release is no click. */
#define NK_UI_WHEEL_NOTCH_PX 48.0f
/* The right stick pushed all the way scrolls this many logical px a second, and less in
   proportion. A frame after an idle wait counts as no longer than NK_UI_STICK_FRAME_S, so
   the first one does not jump by the time the launcher slept. */
#define NK_UI_STICK_SCROLL_PX_S 1200.0f
#define NK_UI_STICK_FRAME_S 0.05f
/* Floating layers: a modal card over the page, the focus ring over both. */
#define NK_UI_Z_MODAL 1
#define NK_UI_Z_RING 2
/* Frame text is kept in blocks of at least this many bytes. Clay holds the
   pointers until nk_ui_end, so a block never moves: when the frame's text
   outgrows the blocks, another joins the chain. The blocks stay for the next
   frames. */
#define NK_UI_FRAME_TEXT_BYTES 16384u

typedef struct NkUiTextBlock {
    struct NkUiTextBlock *next;
    size_t capacity;
    size_t used;
    char bytes[];
} NkUiTextBlock;

/* One item of the list for a screen reader, and one part of an item's words: `next` is the
   next part's index plus 1, 0 after the last. */
typedef struct {
    NkUiId id;
    NkUiAccessRole role;
    bool enabled;
    bool focusable;
    bool on;
    bool part;          /* a pointer target inside a control: not in the list */
    bool named;         /* the screen gave the words: drawn text adds none */
    NkUiId box;         /* the element whose place is the item's */
    NkUiId scroller;    /* the scroll container that cuts it, or 0 */
    size_t first;
    size_t last;
} NkUiAccessEntry;

typedef struct {
    const char *text;
    size_t next;
} NkUiAccessWords;

/* nk_ui's own errors, reported through NkUiConfig.report_error beside Clay's
   (nk_ui_clay_report_own takes bits 20 to 28: bit 29 is the layout's
   text-style table, 30 and 31 its draw errors). */
enum {
    NK_UI_ERROR_FRAME_TEXT = 20,
    NK_UI_ERROR_SCROLL_MAX,
    NK_UI_ERROR_CUSTOM_SLOTS,
    NK_UI_ERROR_OPEN_CONTAINER,
    NK_UI_ERROR_DRAW,
    NK_UI_ERROR_EVENT_QUEUE,
    NK_UI_ERROR_SCREEN_CACHE,
    NK_UI_ERROR_END             /* one past the last; stays at most 29 */
};
/* Compile-time check in the C99 form (no _Static_assert under -std=c99): an
   error at bit 29 or above would be refused by nk_ui_clay_report_own and never
   reported. */
typedef char nk_ui_error_bits_fit_check[(NK_UI_ERROR_END <= 29) ? 1 : -1];

/* The buttons on one page whose action can't be undone. */
#define NK_UI_FINALS 8u

/* A page's picture with its shade on it (nk_ui_page_scene), and what it was made from. */
typedef struct {
    NkUiImage image;
    uint64_t source;
    uint32_t paper;
    float aspect, from;
    NkUiSceneShade shade;
} NkUiSceneSlot;

struct NkUi {
    NkUiHostKind host;
    NkUiTheme theme;
    NkUiTextBackend text;
    NkUiViewport viewport;
    NkUiBarStatus bar;
    NkUiScale scale;
    float text_scale;           /* viewport.text_size_pct / 100: type only, over the density */
    NkUiPrefs prefs;
    NkUiDrawBuffer draw;
    void *clay;
    NkUiFocusGraph *focus_graph;
    NkUiEvent events[64];
    size_t event_count;
    NkUiEvent held_events[64];  /* input waiting one frame for a laid-out focus graph */
    size_t held_count;
    bool layout_pending;        /* a control registered this frame before its first layout */
    bool graph_unplaced;        /* the last frame's focus graph has such controls */
    bool input_held;            /* this frame's input was held */
    bool focus_moved;           /* this frame's input moved the focus, also when it came back */
    size_t focus_entry_count;
    NkUiId focused;
    NkUiId focus_request;
    bool focus_pending;
    bool focus_still; /* nk_ui_focus_scrolled asked */
    /* The primary pointer button, and the control it went down on: a click
       activates a control only when its press and its release both land on it. */
    bool pointer_down;
    bool finger_down;
    bool pointer_lifted;        /* a press ended in this frame, first at lift_x, lift_y */
    float lift_x;
    float lift_y;
    NkUiId pointer_press_id;
    double pointer_press_after_s;   /* that press's NkUiEvent.after_s */
    /* NK_UI_BUTTON_FINAL: the buttons this frame and the last drew, and since when each is on the
       screen: the second frame in a row that has it, as the first is shown only when it ends.
       INFINITY before that. final_id is the control registered last when it is one of them. */
    struct {
        NkUiId id;
        double since_s;
        bool drawn;
    } finals[NK_UI_FINALS];
    size_t final_count;
    NkUiId final_id;
    bool finals_full;
    /* Where the pointer is, in logical px, and whether it is over the window.
       Hover shows only while the pointer was the last input: a key or a pad
       button hides it until the pointer moves again. hover_id is the control
       under the pointer, found from the last layout as the frame begins. */
    float pointer_x;
    float pointer_y;
    bool pointer_inside;
    bool pointer_hover;
    bool pointer_sent;          /* this frame's events already told Clay */
    NkUiId hover_id;
    /* Scroll containers: the ones this frame opens, the ones the last layout
       held (Clay's scrolling and the wheel work on those), the innermost one
       open now, the wheel notches this frame's events gave them, and whether
       one moved. */
    NkUiId scroll_ids[NK_UI_SCROLL_MAX];
    bool scroll_bars[NK_UI_SCROLL_MAX];
    bool scroll_modal[NK_UI_SCROLL_MAX]; /* the frame's modal card, or in it */
    size_t scroll_count;
    NkUiId laid_ids[NK_UI_SCROLL_MAX];
    bool laid_modal[NK_UI_SCROLL_MAX];
    size_t laid_count;
    NkUiId open_scroller;
    NkUiId scroller_stack[64];
    NkUiId container_ids[64];   /* the open containers, outermost first */
    float wheel_notches;
    float stick_push;           /* the right stick's last NK_UI_EV_SCROLL */
    NkUiNavDir move_ended;      /* this frame's up or down move that found no control */
    bool scroll_moving;
    /* The laid containers the player's wheel, stick, drag or a drag's momentum moved in this
       frame's nk_ui_begin (nk_ui_scrolled_by_player). */
    NkUiId player_scrolled[NK_UI_SCROLL_MAX];
    size_t player_scrolled_count;
    bool transitioning;     /* a transition ran in the last frame's layout */
    uint32_t ring_generation; /* the focus ring's element; a new one cuts to a new page */
    NkUiArtFade art_fades[NK_UI_ART_FADES];
    size_t art_fade_count;
    bool art_fading;        /* a picture is still fading in this frame */
    NkUiToggleSlide toggle_slides[NK_UI_TOGGLE_SLIDES];
    size_t toggle_slide_count;
    bool toggle_sliding;    /* a switch is still sliding in this frame */
    NkUiId toggle_subject_id;   /* the switch nk_ui_toggle_subject last named, and its subject */
    uint32_t toggle_subject;
    /* The launcher's backdrop (nk_ui_backdrop): its picture, how far it has faded
       in (0-1, before easing), whether it is shown, and whether this frame drew it. */
    struct {
        NkUiId id;
        const NkUiImage *picture;
        uint64_t serial;
        NkUiRect rect;
        float fade;
        bool shown;
        bool asked;
        /* The last scrim solved and the eased fade it was solved for: a backdrop at
           rest keeps one fade, so its scrim is solved once. */
        float scrim;
        float scrim_eased;
        bool scrim_ok;
    } backdrop;
    double now_s;
    double input_read_s;        /* nk_ui_input_read's last */
    /* The waves' rest (NK_UI_WAVES_REST_S): the frame time of the last input, the seconds they
       have rested in all, and an input pushed since the last frame. */
    double waves_input_s;
    double waves_rested_s;
    bool waves_input_pending;
    bool waves_clock_started;
    double final_wait_s;        /* how long a NK_UI_BUTTON_FINAL button takes no press */
    double frame_delta_s;       /* seconds since the previous frame; 0 on the first */
    double frame_period_s;      /* the display's own frame (nk_ui_set_frame_period); 0 unset */
    bool frame_clock_started;
    unsigned container_depth;
    uint32_t text_color_stack[64];
    uint32_t text_color;
    bool frame_open;
    bool frame_ok;
    NkUiPendingWaves waves;
    /* The last wave palette solved (its contrast cap is a bisection), kept across
       frames: it depends only on its tint. */
    NkUiWavePalette wave_palette;
    float wave_level;
    NkUiDrawBuffer previous, blend;
    NkUiSceneSlot scenes[2];
    unsigned scene_last;
    NkUiPage outgoing, incoming;
    NkUiRect mark_from, mark_now;
    float glide;
    bool blending;
    unsigned wave_palette_tint;
    bool wave_palette_ok;
    NkUiCustomSlot custom[NK_UI_CUSTOM_SLOTS];
    size_t custom_count;
    /* What this frame floated over its page (nk_ui_floating_over): whether it declared a
       modal card, and the overlays it declared (overlays_lost: more than were kept). */
    bool modal_declared;
    bool overlays_lost;
    size_t overlay_count;
    NkUiId overlays[8];
    NkUiTextBlock *text_blocks;    /* the chain, first block first */
    NkUiTextBlock *text_block;     /* the block being filled this frame */
    size_t (*display_text)(const char *in, char *out, size_t out_size);
    const NkUiPromptImages *prompt_images;
    /* Prompt-bar actions tapped this frame (nk_ui_prompt_tap): the next frame's first
       events, and a tapped Back for the host (nk_ui_take_prompt_back). */
    NkUiEvent taps[4];
    size_t tap_count;
    bool taps_queued;
    bool tapped_back;
    void *screen_cache;
    void (*screen_cache_destroy)(void *cache);
    /* What the frame's list for a screen reader holds (nk_ui_access_item). The words are in
       the frame's text storage, so the list lives as long as the draw list does. */
    NkUiAccessEntry *access;
    size_t access_count;
    size_t access_cap;
    NkUiAccessWords *access_words;
    size_t access_words_count;
    size_t access_words_cap;
    size_t access_stack[64];    /* per open container: the control it is in or is, plus 1 */
    bool access_quiet;          /* the text drawn now only repeats a control's state */
};

void *nk_ui_clay_create(size_t arena_bytes, float width, float height,
                        const NkUiTextBackend *text,
                        void (*report_error)(void *user, const NkUiLayoutError *error),
                        void *report_user);
void nk_ui_clay_destroy(void *clay);
bool nk_ui_clay_set_dimensions(void *clay, float width, float height, float density,
                               float text_scale);
int nk_ui_clay_device_px(int logical_px, float density, float text_scale);
float nk_ui_clay_device_spacing(float spacing, float density, float text_scale);
float nk_ui_clay_layout_spacing(float letter_spacing);
float nk_ui_clay_word_px(void *clay, int font, int device_px, const char *text,
                         const char *word, size_t length, float alone);
float nk_ui_clay_line_height(float line_height, int size_px, float text_scale);
bool nk_ui_clay_begin(void *clay);
bool nk_ui_clay_open_floating(void *clay, NkUiId id, const NkUiLayout *layout,
                              const NkUiStyle *style, const NkUiFloating *floating);
bool nk_ui_clay_open_container(void *clay, NkUiId id,
                               const NkUiLayout *layout, const NkUiStyle *style);
bool nk_ui_clay_open_element(void *clay, NkUiId id, const NkUiLayout *layout,
                             const NkUiStyle *style, void *custom_data);
bool nk_ui_clay_text_styled(void *clay, NkUiId id, const char *text, size_t length,
                            const NkUiTextStyle *style);
void nk_ui_clay_close_container(void *clay);
bool nk_ui_clay_text(void *clay, NkUiId id, const char *text, size_t length,
                     int font, int size_px, uint32_t rgba);
bool nk_ui_clay_element_rect(void *clay, NkUiId id, NkUiRect *out);
void nk_ui_clay_set_pointer(void *clay, float x, float y, bool down);
bool nk_ui_clay_press(void *clay);
bool nk_ui_clay_dragged(void *clay);
void nk_ui_clay_open_page(void *clay);
void nk_ui_clay_scroll_to(void *clay, NkUiId id, float offset);
bool nk_ui_clay_scroll_state(void *clay, NkUiId id, NkUiScrollState *out);
bool nk_ui_clay_wheel_scrolls(void *clay);
bool nk_ui_clay_transitioning(void *clay);
/* Container `id`, open in this frame, was not in the last frame's layout. */
bool nk_ui_clay_appeared(void *clay, NkUiId id);
void nk_ui_clay_set_debug(void *clay, bool enabled);
bool nk_ui_clay_debug(void *clay);
float nk_ui_clay_update_scroll(void *clay, const NkUiId *ids, size_t count, float wheel_px,
                               float delta_s, float *by_player);
NkUiId nk_ui_clay_pointer_target(void *clay, bool (*accept)(void *user, NkUiId id), void *user);
bool nk_ui_clay_end(void *clay, NkUiDrawBuffer *draw, float density,
                    float delta_s, NkUiClayPaint paint, NkUiClayScissorEnd on_scissor_end,
                    void *paint_user);
size_t nk_ui_dump_draw_list(const NkUiDrawList *list, char *out, size_t cap);
void nk_ui_clay_report_own(void *clay, unsigned bit, const char *kind, const char *text,
                           bool fatal);

/* A limit of nk_ui's own drops the frame, named through report_error. */
static void nk_ui_fail(NkUi *ui, unsigned bit, const char *kind, const char *text) {
    ui->frame_ok = false;
    nk_ui_clay_report_own(ui->clay, bit, kind, text, true);
}

/* Whether a press of `id`, begun no earlier than after_s, is too early for a button whose
   action can't be undone. `id` is the control registered last, as whoever draws a control
   registers it first. */
static bool nk_ui_final_early(const NkUi *ui, NkUiId id, double after_s) {
    size_t i;
    if (id == 0u || id != ui->final_id) return false;
    for (i = 0u; i < ui->final_count; ++i) {
        if (ui->finals[i].id == id) return !(after_s >= ui->finals[i].since_s + ui->final_wait_s);
    }
    return true;   /* more than NK_UI_FINALS on one page: it takes no press at all */
}

static void nk_ui_final_register(NkUi *ui, NkUiId id, uint32_t flags) {
    size_t i;
    ui->final_id = (flags & NK_UI_BUTTON_FINAL) != 0u ? id : 0u;
    if (ui->final_id == 0u) return;
    for (i = 0u; i < ui->final_count && ui->finals[i].id != id; ++i) {}
    if (i == NK_UI_FINALS) {
        ui->finals_full = true;
        return;
    }
    if (i == ui->final_count) {
        ui->finals[i].id = id;
        ui->finals[i].since_s = INFINITY;
        ++ui->final_count;
    }
    ui->finals[i].drawn = true;
}

/* A new frame: a button that the last one did not draw starts afresh when it comes back. */
static void nk_ui_final_frame(NkUi *ui, double now_s) {
    size_t i;
    size_t kept = 0u;
    for (i = 0u; i < ui->final_count; ++i) {
        if (!ui->finals[i].drawn) continue;
        ui->finals[kept] = ui->finals[i];
        ui->finals[kept].drawn = false;
        if (!isfinite(ui->finals[kept].since_s)) ui->finals[kept].since_s = now_s;
        ++kept;
    }
    ui->final_count = kept;
    ui->final_id = 0u;
    ui->finals_full = false;
}

static void nk_ui_consume_event(NkUi *ui, size_t index) {
    if (ui == NULL || index >= ui->event_count) {
        return;
    }
    memmove(&ui->events[index], &ui->events[index + 1u],
            (ui->event_count - index - 1u) * sizeof(ui->events[0]));
    --ui->event_count;
}

/* A scroll container's offset and content in this frame's layout, for
   nk_ui_focus_place (which takes rects from nk_ui_clay_element_rect). */
static bool nk_ui_layout_scroll(void *clay, NkUiId id, float *scroll_y, float *content_h) {
    NkUiScrollState state;
    if (!nk_ui_clay_scroll_state(clay, id, &state)) {
        return false;
    }
    *scroll_y = state.offset;
    *content_h = state.max_offset + state.viewport;
    return true;
}

static bool nk_ui_accepts_pointer(void *user, NkUiId id) {
    return nk_ui_focus_accepts_pointer((const NkUiFocusGraph *)user, id);
}

/* The control under the pointer: the innermost container Clay finds there in
   the last layout that the focus graph lets a pointer reach. */
static NkUiId nk_ui_pointer_target(NkUi *ui) {
    return nk_ui_clay_pointer_target(ui->clay, nk_ui_accepts_pointer, ui->focus_graph);
}

/* Off the window, Clay is told the pointer is at a point no layout reaches. */
static void nk_ui_send_pointer(NkUi *ui) {
    float dx = ui->incoming.divider && ui->pointer_y < NK_UI_TOP_BAR_HEIGHT ? 0 : ui->incoming.x;
    nk_ui_clay_set_pointer(ui->clay, ui->pointer_inside ? ui->pointer_x - dx : -1.0f,
                           ui->pointer_inside ? ui->pointer_y - ui->incoming.y : -1.0f, ui->pointer_down);
    ui->pointer_sent = true;
}

/* Focus is about to move to `next` at queue position `before`: an activation
   queued ahead of that move belongs to the control focused when it was
   pressed, not to the one the move reaches. */
static void nk_ui_bind_activations(NkUi *ui, size_t before, NkUiId next) {
    size_t i;
    if (next == 0u || next == ui->focused || ui->focused == 0u) {
        return;
    }
    for (i = 0u; i < before; ++i) {
        if (ui->events[i].type == NK_UI_EV_ACTIVATE && ui->events[i].target == 0u) {
            ui->events[i].target = ui->focused;
        }
    }
}

void nk_ui_move_presses(NkUi *ui, const NkUiId *from, const NkUiId *to, size_t count) {
    size_t i = 0u;
    while (ui != NULL && i < ui->event_count) {
        NkUiEvent *event = &ui->events[i];
        const NkUiId id = event->target != 0u ? event->target : ui->focused;
        size_t at = 0u;
        while (at < count && (from[at] == 0u || from[at] != id)) ++at;
        if (event->type != NK_UI_EV_ACTIVATE || at == count) {
            ++i;
        } else if (to[at] != 0u) {
            event->target = to[at];
            ++i;
        } else {
            nk_ui_consume_event(ui, i);
        }
    }
}

static void nk_ui_move_focus(NkUi *ui, size_t before, NkUiId next) {
    nk_ui_bind_activations(ui, before, next);
    if (next != ui->focused) ui->focus_moved = true;
    ui->focused = next;
}

static void nk_ui_update_focus_from_events(NkUi *ui) {
    size_t i = 0;
    ui->focus_moved = false;
    while (ui != NULL && i < ui->event_count) {
        NkUiEvent *event = &ui->events[i];
        NkUiId focused = 0;
        if (event->type != NK_UI_EV_POINTER && event->type != NK_UI_EV_WHEEL &&
            event->type != NK_UI_EV_DEVICE) {
            ui->pointer_hover = false;
        }
        if (event->type == NK_UI_EV_NAV &&
            (event->dir == NK_UI_DIR_LEFT || event->dir == NK_UI_DIR_RIGHT) &&
            nk_ui_focus_owns_horizontal(ui->focus_graph)) {
            /* Left and right belong to the focused control; the screen takes them
               with nk_ui_take_event(NK_UI_EV_NAV). */
            ++i;
        } else if (event->type == NK_UI_EV_NAV) {
            focused = nk_ui_focus_move(ui->focus_graph, event->dir);
            if (focused != 0u) {
                nk_ui_move_focus(ui, i, focused);
                ui->move_ended = NK_UI_DIR_NONE;
            } else if (event->dir == NK_UI_DIR_UP || event->dir == NK_UI_DIR_DOWN) {
                ui->move_ended = event->dir;
            }
            nk_ui_consume_event(ui, i);
        } else if (event->type == NK_UI_EV_CYCLE) {
            focused = nk_ui_focus_cycle(ui->focus_graph,
                                        event->dir == NK_UI_DIR_LEFT);
            if (focused != 0u) {
                nk_ui_move_focus(ui, i, focused);
            }
            nk_ui_consume_event(ui, i);
        } else if (event->type == NK_UI_EV_POINTER) {
            /* A press focuses the control under it and scrolls nothing; the
               release brings it into view, and activates it only when it lands
               on the same control. A pointer that moves while held sends more
               down events: they are a drag, never a
               press, so a click whose first frame swapped the screen cannot
               press the control that took the old one's place. Nor does it
               when the held pointer scrolled something (nk_ui_clay_dragged),
               or when the press stopped a list a fling still moved: that one
               does not move the focus either. */
            bool press = event->down && !ui->pointer_down;
            bool release = !event->down && ui->pointer_down;
            ui->pointer_down = event->down;
            ui->pointer_x = event->x;
            ui->pointer_y = event->y;
            ui->pointer_inside = true;
            ui->pointer_hover = true;
            nk_ui_send_pointer(ui);
            focused = press || release ? nk_ui_pointer_target(ui) : 0u;
            if (release && !event->cancelled && !ui->pointer_lifted) {
                ui->pointer_lifted = true;
                ui->lift_x = event->x;
                ui->lift_y = event->y;
            }
            /* Hit-test the lift at the end of the drag before retiring the finger. */
            if (press || release) ui->finger_down = press && event->finger;
            if (event->finger && !event->down) {
                ui->pointer_hover = false;
                ui->pointer_inside = false;
            }
            if (press) {
                if (nk_ui_clay_press(ui->clay)) focused = 0u;
                ui->pointer_press_id = focused;
                ui->pointer_press_after_s = event->after_s;
                if (focused != 0u && nk_ui_focus_hold(ui->focus_graph, focused)) {
                    nk_ui_move_focus(ui, i, focused);
                }
                nk_ui_consume_event(ui, i);
                continue;
            }
            if (ui->pointer_press_id != 0u && nk_ui_clay_dragged(ui->clay)) {
                ui->pointer_press_id = 0u;
            }
            if (release && !event->cancelled && focused != 0u && focused == ui->pointer_press_id &&
                nk_ui_focus_press(ui->focus_graph, focused)) {
                nk_ui_move_focus(ui, i, focused);
                ui->pointer_press_id = 0u;
                event->type = NK_UI_EV_ACTIVATE;
                event->down = true;
                event->repeat = false;
                event->target = focused;   /* a click is on the control it lands on */
                event->after_s = ui->pointer_press_after_s;
                ++i;
            } else {
                /* Hover and drags stay separate from focus and activation. */
                if (release) {
                    /* No click, but what took the focus under the press still shows. */
                    if (ui->pointer_press_id != 0u) {
                        (void)nk_ui_focus_press(ui->focus_graph, ui->focused);
                    }
                    ui->pointer_press_id = 0u;
                }
                nk_ui_consume_event(ui, i);
            }
        } else if (event->type == NK_UI_EV_POINTER_LEAVE) {
            ui->pointer_inside = false;
            nk_ui_consume_event(ui, i);
        } else if (event->type == NK_UI_EV_WHEEL) {
            /* Over a scroll container with room to move, the wheel scrolls it;
               anywhere else it stays for the screen (the library turns its
               page with it). */
            if (!ui->pointer_inside || event->x != ui->pointer_x || event->y != ui->pointer_y) {
                ui->pointer_x = event->x;
                ui->pointer_y = event->y;
                ui->pointer_inside = true;
                nk_ui_send_pointer(ui);
            }
            if ((event->dir == NK_UI_DIR_UP || event->dir == NK_UI_DIR_DOWN) &&
                nk_ui_clay_wheel_scrolls(ui->clay)) {
                ui->wheel_notches += event->dir == NK_UI_DIR_UP ? 1.0f : -1.0f;
                nk_ui_consume_event(ui, i);
            } else {
                ++i;
            }
        } else {
            ++i;
        }
    }
}

static int nk_ui_clamp_edge(double value) {
    if (value <= (double)INT_MIN + 2.0) {
        return INT_MIN + 2;
    }
    if (value >= (double)INT_MAX - 2.0) {
        return INT_MAX - 2;
    }
    return (int)value;
}

int nk_ui_round_edge(float position, float density) {
    double scaled;
    if (!isfinite(position) || !isfinite(density)) {
        return 0;
    }
    scaled = floor((double)position * (double)density + 0.5);
    return nk_ui_clamp_edge(scaled);
}

static float nk_ui_clamp_density(float scale) {
    if (isnan(scale) || scale < 1.0f) {
        return 1.0f;
    }
    if (scale >= 4.0f) {
        return 4.0f;
    }
    return scale;
}

/* The layout density comes from the UI scale alone. The text size is not part
   of it: it scales type on top of the density (nk_ui_text_scale_for_viewport),
   so the boxes, gaps and the window's logical size stay where they are and the
   layout reflows around larger text. */
NkUiScale nk_ui_scale_for_viewport(const NkUiViewport *viewport) {
    NkUiScale result = {1.0f, 0.0f, 0.0f};
    float ui_scale = 1.0f;
    float display_scale = 1.0f;
    if (viewport == NULL) {
        return result;
    }
    if (isfinite(viewport->display_scale) && viewport->display_scale > 0.0f) {
        display_scale = viewport->display_scale;
    }
    if (viewport->ui_scale_pct == 0) {
        ui_scale = display_scale;
    } else if (viewport->ui_scale_pct == 100 || viewport->ui_scale_pct == 125 ||
               viewport->ui_scale_pct == 150 || viewport->ui_scale_pct == 200) {
        ui_scale = (float)viewport->ui_scale_pct / 100.0f;
    }
    result.density = nk_ui_clamp_density(ui_scale);
    if (viewport->pixel_w > 0 && viewport->pixel_h > 0) {
        float fit = result.density;
        if (isfinite(viewport->min_logical_w) && viewport->min_logical_w > 0.0f) {
            float fit_w = (float)viewport->pixel_w / viewport->min_logical_w;
            if (fit_w < fit) fit = fit_w;
        }
        if (isfinite(viewport->min_logical_h) && viewport->min_logical_h > 0.0f) {
            float fit_h = (float)viewport->pixel_h / viewport->min_logical_h;
            if (fit_h < fit) fit = fit_h;
        }
        if (fit < result.density) {
            result.density = fit > NK_UI_MIN_FIT_DENSITY ? fit : NK_UI_MIN_FIT_DENSITY;
        }
    }
    if (viewport->pixel_w > 0) {
        result.logical_w = (float)viewport->pixel_w / result.density;
    }
    if (viewport->pixel_h > 0) {
        result.logical_h = (float)viewport->pixel_h / result.density;
    }
    return result;
}

float nk_ui_text_scale_for_viewport(const NkUiViewport *viewport) {
    if (viewport != NULL && (viewport->text_size_pct == 90 || viewport->text_size_pct == 100 ||
                             viewport->text_size_pct == 125 || viewport->text_size_pct == 150 ||
                             viewport->text_size_pct == 200)) {
        return (float)viewport->text_size_pct / 100.0f;
    }
    return 1.0f;
}

NkUiPixelRect nk_ui_round_rect(NkUiRect rect, float density) {
    NkUiPixelRect result = {0, 0, 0, 0};
    float right = rect.x + rect.w;
    float bottom = rect.y + rect.h;
    if (!isfinite(density) || density <= 0.0f || !isfinite(rect.x) ||
        !isfinite(rect.y) || !isfinite(rect.w) || !isfinite(rect.h) ||
        !isfinite(right) || !isfinite(bottom) ||
        rect.w < 0.0f || rect.h < 0.0f) {
        return result;
    }
    result.x0 = nk_ui_round_edge(rect.x, density);
    result.y0 = nk_ui_round_edge(rect.y, density);
    result.x1 = nk_ui_round_edge(right, density);
    result.y1 = nk_ui_round_edge(bottom, density);
    return result;
}

NkUi *nk_ui_create(const NkUiConfig *config) {
    NkUi *ui = (NkUi *)calloc(1, sizeof(*ui));
    NkUiTextBackend fixed;
    const NkUiTheme *theme;
    size_t arena_bytes = 0;
    void (*report_error)(void *user, const NkUiLayoutError *error) = NULL;
    void *report_user = NULL;
    if (ui == NULL) {
        return NULL;
    }
    ui->focus_graph = nk_ui_focus_graph_create();
    if (ui->focus_graph == NULL) {
        free(ui);
        return NULL;
    }
    /* A control scrolled into view shows its focus ring whole, not cut at the edge. */
    nk_ui_focus_set_reveal_margin(ui->focus_graph, NK_UI_FOCUS_RING_OUTSET);
    ui->host = config != NULL ? config->host : NK_UI_HOST_LAUNCHER;
    ui->final_wait_s = config != NULL && config->final_wait_s > 0.0 ? config->final_wait_s : NK_UI_FINAL_WAIT_S;
    if (ui->host != NK_UI_HOST_LAUNCHER && ui->host != NK_UI_HOST_OVERLAY) {
        nk_ui_focus_graph_destroy(ui->focus_graph);
        free(ui);
        return NULL;
    }
    theme = config != NULL && config->theme != NULL ? config->theme : nk_ui_theme_n1();
    ui->theme = *theme;
    fixed = nk_ui_text_fixed();
    ui->text = config != NULL && config->text != NULL ? *config->text : fixed;
    if (ui->text.measure == NULL) {
        ui->text = fixed;
    }
    ui->display_text = config != NULL ? config->display_text : NULL;
    ui->viewport.pixel_w = 1;
    ui->viewport.pixel_h = 1;
    ui->viewport.display_scale = 1.0f;
    ui->viewport.ui_scale_pct = 0;
    ui->viewport.text_size_pct = 100;
    ui->scale = nk_ui_scale_for_viewport(&ui->viewport);
    ui->text_scale = 1.0f;
    if (config != NULL) {
        arena_bytes = config->arena_bytes;
        report_error = config->report_error;
        report_user = config->report_user;
    }
    ui->clay = nk_ui_clay_create(arena_bytes, ui->scale.logical_w,
                                 ui->scale.logical_h, &ui->text,
                                 report_error, report_user);
    if (ui->clay == NULL) {
        nk_ui_draw_buffer_destroy(&ui->draw);
        nk_ui_focus_graph_destroy(ui->focus_graph);
        free(ui);
        return NULL;
    }
    return ui;
}

void nk_ui_destroy(NkUi *ui) {
    if (ui == NULL) {
        return;
    }
    if (ui->screen_cache != NULL && ui->screen_cache_destroy != NULL) {
        ui->screen_cache_destroy(ui->screen_cache);
        ui->screen_cache = NULL;
        ui->screen_cache_destroy = NULL;
    }
    nk_ui_clay_destroy(ui->clay);
    nk_ui_focus_graph_destroy(ui->focus_graph);
    nk_ui_draw_buffer_destroy(&ui->draw);
    nk_ui_draw_buffer_destroy(&ui->previous);
    nk_ui_draw_buffer_destroy(&ui->blend);
    nk_ui_image_free(&ui->scenes[0].image);
    nk_ui_image_free(&ui->scenes[1].image);
    free(ui->access);
    free(ui->access_words);
    while (ui->text_blocks != NULL) {
        NkUiTextBlock *next = ui->text_blocks->next;
        free(ui->text_blocks);
        ui->text_blocks = next;
    }
    free(ui);
}

void nk_ui_set_viewport(NkUi *ui, const NkUiViewport *viewport) {
    NkUiScale scale;
    float text_scale;
    if (ui == NULL || viewport == NULL) {
        return;
    }
    ui->viewport = *viewport;
    scale = nk_ui_scale_for_viewport(viewport);
    text_scale = nk_ui_text_scale_for_viewport(viewport);
    if (scale.density != ui->scale.density || scale.logical_w != ui->scale.logical_w ||
        scale.logical_h != ui->scale.logical_h || text_scale != ui->text_scale) {
        ui->scale = scale;
        ui->text_scale = text_scale;
        if (!nk_ui_clay_set_dimensions(ui->clay, scale.logical_w, scale.logical_h,
                                       scale.density, text_scale)) {
            ui->frame_ok = false;
        }
    }
}

void nk_ui_set_prefs(NkUi *ui, const NkUiPrefs *prefs) {
    if (ui != NULL && prefs != NULL) {
        ui->prefs = *prefs;
    }
}

void nk_ui_cancel_press(NkUi *ui) {
    if (ui == NULL) return;
    if (ui->pointer_press_id != 0u) {
        /* No release of this press will show what took the focus under it. */
        (void)nk_ui_focus_press(ui->focus_graph, ui->focused);
    }
    ui->pointer_press_id = 0u;
}

void nk_ui_open_page(NkUi *ui) {
    if (ui == NULL) return;
    ui->final_count = 0u;   /* the new page's are not on the screen yet */
    ui->finals_full = false;
    /* Pages share container ids (every card page is one card), so the old page's scroll would
       carry over. A page that keeps a scroll of its own asks for it when it is drawn. */
    nk_ui_clay_open_page(ui->clay);
    nk_ui_focus_open_page(ui->focus_graph);
}

void nk_ui_drop_input(NkUi *ui) {
    size_t i;
    if (ui == NULL) return;
    /* The mouse button is where the dropped events left it, the ones held for a layout first, and a
       click that began before them is over: the pointer's next move is neither its release nor a press. */
    for (i = 0u; i < ui->held_count; ++i) {
        if (ui->held_events[i].type == NK_UI_EV_POINTER && !ui->held_events[i].finger)
            ui->pointer_down = ui->held_events[i].down;
    }
    for (i = 0u; i < ui->event_count; ++i) {
        if (ui->events[i].type == NK_UI_EV_POINTER && !ui->events[i].finger) ui->pointer_down = ui->events[i].down;
    }
    nk_ui_cancel_press(ui);
    /* A closed overlay misses the lift. */
    if (ui->finger_down) {
        ui->finger_down = ui->pointer_down = false;
        ui->pointer_hover = ui->pointer_inside = false;
        ui->hover_id = 0u;
    }
    ui->event_count = 0u;
    ui->held_count = 0u;
    ui->tap_count = 0u;   /* a tapped prompt's, kept for the next frame */
    ui->tapped_back = false;
    ui->input_held = false;
    ui->pointer_lifted = false;
    ui->stick_push = 0.0f;
}

void nk_ui_stop_input(NkUi *ui) {
    if (ui == NULL) return;
    nk_ui_drop_input(ui);
    ui->pointer_down = false;
}

void nk_ui_input_read(NkUi *ui, double now_s) {
    if (ui != NULL && isfinite(now_s)) ui->input_read_s = now_s;
}

void nk_ui_push_event(NkUi *ui, const NkUiEvent *event) {
    bool down;
    size_t i;
    if (ui == NULL || event == NULL) {
        return;
    }
    if (event->type != NK_UI_EV_DEVICE &&
        (event->type != NK_UI_EV_SCROLL || (isfinite(event->y) && event->y != 0.0f))) {
        ui->waves_input_pending = true;   /* a press, a move or a push of the stick (#4027) */
    }
    if (event->type == NK_UI_EV_SCROLL) {
        /* A state, not a press: only the newest counts, so none waits in the queue. */
        ui->stick_push = isfinite(event->y) ? fmaxf(-1.0f, fminf(1.0f, event->y)) : 0.0f;
        return;
    }
    if (ui->event_count == sizeof(ui->events) / sizeof(ui->events[0])) {
        /* Full (a stalled frame under a fast mouse): a pointer move with the
           button as it was, and a later pointer event after it, goes first;
           only its position is lost, never a press or a release. With no
           such move, the oldest event goes, and that is reported. */
        size_t drop = ui->event_count;
        down = ui->pointer_down;
        for (i = 0u; i < ui->event_count && drop == ui->event_count; ++i) {
            if (ui->events[i].type != NK_UI_EV_POINTER) {
                continue;
            }
            if (ui->events[i].down == down) {
                size_t later;
                bool superseded = event->type == NK_UI_EV_POINTER;
                for (later = i + 1u; !superseded && later < ui->event_count; ++later) {
                    superseded = ui->events[later].type == NK_UI_EV_POINTER;
                }
                if (superseded) {
                    drop = i;
                }
            }
            down = ui->events[i].down;
        }
        if (drop == ui->event_count) {
            drop = 0u;
            nk_ui_clay_report_own(ui->clay, NK_UI_ERROR_EVENT_QUEUE, "EVENT_QUEUE_FULL",
                                  "The input queue was full: its oldest event was dropped.",
                                  false);
        }
        nk_ui_consume_event(ui, drop);
    }
    ui->events[ui->event_count] = *event;
    ui->events[ui->event_count].target = 0u;   /* nk_ui's to set */
    /* It came after the last frame began, or the host last found nothing waiting, and can have
       waited since: a frame that took long does not make a press late. */
    ui->events[ui->event_count].after_s = fmax(ui->now_s, ui->input_read_s);
    ++ui->event_count;
}

/* Puts held input back in front of anything that arrived since, in order. */
static void nk_ui_restore_held_events(NkUi *ui) {
    size_t cap = sizeof(ui->events) / sizeof(ui->events[0]);
    size_t keep;
    if (ui->held_count == 0u) {
        return;
    }
    keep = ui->event_count;
    if (keep > cap - ui->held_count) {
        keep = cap - ui->held_count;
    }
    memmove(&ui->events[ui->held_count], ui->events, keep * sizeof(ui->events[0]));
    memcpy(ui->events, ui->held_events, ui->held_count * sizeof(ui->events[0]));
    ui->event_count = ui->held_count + keep;
    ui->held_count = 0u;
}

/* The container the right stick scrolls towards push (down positive), or 0: the innermost
   one around the focused control with room that way, so a list at its end hands on to its
   page. Focus outside every container that can scroll (a card's buttons under its text, a
   top bar's tab) leaves the largest one; a modal card's page never moves behind it. */
static NkUiId nk_ui_stick_target(const NkUi *ui, float push, NkUiScrollState *state) {
    NkUiId around[NK_UI_SCROLL_MAX];
    size_t count = nk_ui_focus_containers(ui->focus_graph, ui->focused, around, NK_UI_SCROLL_MAX);
    NkUiId target = 0u;
    float largest = 0.0f;
    bool scrolls = false;
    size_t i;
    for (i = 0u; i < count; ++i) {
        if (!nk_ui_clay_scroll_state(ui->clay, around[i], state) || state->max_offset <= 0.0f) {
            continue;
        }
        scrolls = true;
        if (push > 0.0f ? state->offset < state->max_offset : state->offset > 0.0f) {
            return around[i];
        }
    }
    for (i = 0u; !scrolls && i < ui->laid_count; ++i) {
        NkUiScrollState laid;
        NkUiRect rect;
        if ((!ui->modal_declared || ui->laid_modal[i]) &&
            nk_ui_clay_scroll_state(ui->clay, ui->laid_ids[i], &laid) &&
            laid.max_offset > 0.0f && nk_ui_clay_element_rect(ui->clay, ui->laid_ids[i], &rect) &&
            rect.w * rect.h > largest) {
            largest = rect.w * rect.h;
            target = ui->laid_ids[i];
            *state = laid;
        }
    }
    return target;
}

/* The right stick's scrolling for this frame, after Clay's own. */
static void nk_ui_stick_scroll(NkUi *ui) {
    NkUiScrollState state;
    NkUiId target;
    float offset;
    size_t i;
    if (ui->stick_push == 0.0f) {
        return;
    }
    target = nk_ui_stick_target(ui, ui->stick_push, &state);
    if (target == 0u) {
        return;
    }
    offset = state.offset + ui->stick_push * NK_UI_STICK_SCROLL_PX_S *
                                fminf((float)ui->frame_delta_s, NK_UI_STICK_FRAME_S);
    offset = fmaxf(0.0f, fminf(state.max_offset, offset));
    /* A held stick with room left is in motion even on a frame that added no time, so the
       host does not go back to waiting for input. */
    if (ui->stick_push > 0.0f ? state.offset < state.max_offset : state.offset > 0.0f) {
        ui->scroll_moving = true;
    }
    if (offset == state.offset) {
        return;
    }
    nk_ui_clay_scroll_to(ui->clay, target, offset);
    for (i = 0u; i < ui->player_scrolled_count; ++i) {
        if (ui->player_scrolled[i] == target) return;
    }
    if (ui->player_scrolled_count < NK_UI_SCROLL_MAX) {
        ui->player_scrolled[ui->player_scrolled_count++] = target;
    }
}

void nk_ui_begin(NkUi *ui, double now_s) {
    size_t first_spatial;
    size_t i;
    if (ui == NULL) {
        return;
    }
    nk_ui_restore_held_events(ui);
    /* A screen's first frame registers its controls before Clay has laid them
       out, so the focus graph it leaves has them all at the origin and a move
       or a pointer hit through it goes nowhere. From the first such event on,
       input waits one frame for the laid-out graph, in order; what comes before
       it (an activation of the focused control) runs now. Input is never held
       twice in a row. */
    first_spatial = ui->event_count;
    if (ui->graph_unplaced && !ui->input_held) {
        for (i = 0u; i < ui->event_count; ++i) {
            if (ui->events[i].type == NK_UI_EV_NAV || ui->events[i].type == NK_UI_EV_CYCLE ||
                ui->events[i].type == NK_UI_EV_POINTER) {
                first_spatial = i;
                break;
            }
        }
    }
    ui->input_held = first_spatial < ui->event_count;
    ui->taps_queued = false;
    ui->tapped_back = false;
    if (ui->input_held) {
        ui->held_count = ui->event_count - first_spatial;
        memcpy(ui->held_events, &ui->events[first_spatial],
               ui->held_count * sizeof(ui->events[0]));
        ui->event_count = first_spatial;
    }
    ui->pointer_sent = false;
    ui->move_ended = NK_UI_DIR_NONE;
    nk_ui_update_focus_from_events(ui);
    now_s = isfinite(now_s) ? now_s : NK_UI_STILL_TIME_S;
    /* Clay's time-based layout and scrolling advance by the time since the last
       frame. The first frame, and a clock that stands still or steps back, add
       none. */
    ui->frame_delta_s = ui->frame_clock_started && now_s > ui->now_s ? now_s - ui->now_s : 0.0;
    ui->frame_clock_started = true;
    ui->now_s = now_s;
    /* The waves count their rest from the first frame and from each frame after an input; the
       time they rested is left out of their clock, so they move on from where they stopped. */
    if (!ui->waves_clock_started) {
        ui->waves_clock_started = true;
        ui->waves_input_s = now_s;
    } else if (ui->waves_input_pending && now_s >= ui->waves_input_s) {
        if (now_s - ui->waves_input_s > NK_UI_WAVES_REST_S) {
            ui->waves_rested_s += now_s - ui->waves_input_s - NK_UI_WAVES_REST_S;
        }
        ui->waves_input_s = now_s;
    }
    ui->waves_input_pending = false;
    nk_ui_final_frame(ui, now_s);
    /* Once a frame, as Clay's lifecycle asks: the layout under a still pointer
       may have moved. A frame whose events told Clay already keeps that state,
       so Clay sees a press or release as this frame's. Then Clay's scrolling,
       over the containers the last frame opened. */
    if (!ui->pointer_sent) {
        nk_ui_send_pointer(ui);
    }
    ui->hover_id = ui->pointer_hover && ui->pointer_inside ? nk_ui_pointer_target(ui) : 0u;
    {
        NkUiFocusScrollRequest request;
        float by_player[NK_UI_SCROLL_MAX];
        size_t laid;
        float moved = nk_ui_clay_update_scroll(ui->clay, ui->laid_ids, ui->laid_count,
                                               ui->wheel_notches * NK_UI_WHEEL_NOTCH_PX,
                                               (float)ui->frame_delta_s, by_player);
        ui->scroll_moving = moved > 0.0f;
        ui->wheel_notches = 0.0f;
        ui->player_scrolled_count = 0u;
        for (laid = 0u; laid < ui->laid_count && laid < NK_UI_SCROLL_MAX; ++laid) {
            if (by_player[laid] > 0.01f) {
                ui->player_scrolled[ui->player_scrolled_count++] = ui->laid_ids[laid];
            }
        }
        nk_ui_stick_scroll(ui);
        /* Focus that moved into a scroll container brings its control into view. */
        while (nk_ui_focus_take_scroll(ui->focus_graph, &request)) {
            nk_ui_clay_scroll_to(ui->clay, request.scroller, request.scroll_y);
        }
        ui->scroll_count = 0u;
        ui->open_scroller = 0u;
    }
    ui->layout_pending = false;
    nk_ui_focus_begin_frame(ui->focus_graph);
    ui->focus_entry_count = 0u;
    nk_ui_draw_buffer_reset(&ui->draw);
    ui->container_depth = 0;
    ui->text_color = ui->theme.paper;
    ui->frame_ok = true;
    memset(&ui->waves, 0, sizeof(ui->waves));
    ui->custom_count = 0u;
    ui->bar.dialog = false;
    ui->modal_declared = false;
    ui->overlays_lost = false;
    ui->overlay_count = 0u;
    ui->access_count = 0u;
    ui->access_words_count = 0u;
    ui->access_quiet = false;
    {
        NkUiTextBlock *block;
        for (block = ui->text_blocks; block != NULL; block = block->next) {
            block->used = 0u;
        }
        ui->text_block = ui->text_blocks;
    }
    ui->frame_open = nk_ui_clay_begin(ui->clay);
    if (!ui->frame_open) {
        ui->frame_ok = false;
    }
}

/* The index plus 1 of control `id` in the frame's list for a screen reader, 0 for none. The
   last one registered is nearly always the one asked for. */
static size_t nk_ui_access_find(const NkUi *ui, NkUiId id) {
    size_t i = ui->access_count;
    while (i > 0u && (ui->access[i - 1u].role == NK_UI_ACCESS_TEXT || ui->access[i - 1u].id != id)) {
        --i;
    }
    return i;
}

/* A new item at the end of the list, or NULL: an overlay host keeps none, and a frame with
   no memory left for it fails as one with none left for its text does. */
static NkUiAccessEntry *nk_ui_access_new(NkUi *ui, NkUiId id, NkUiAccessRole role) {
    NkUiAccessEntry *entry;
    if (ui->host != NK_UI_HOST_LAUNCHER || !ui->frame_open) {
        return NULL;
    }
    if (ui->access_count == ui->access_cap) {
        size_t cap = ui->access_cap != 0u ? ui->access_cap * 2u : 64u;
        NkUiAccessEntry *grown = (NkUiAccessEntry *)realloc(ui->access, cap * sizeof(*grown));
        if (grown == NULL) {
            nk_ui_fail(ui, NK_UI_ERROR_FRAME_TEXT, "FRAME_TEXT_FULL",
                       "No memory was left for the frame's text.");
            return NULL;
        }
        ui->access = grown;
        ui->access_cap = cap;
    }
    entry = &ui->access[ui->access_count++];
    memset(entry, 0, sizeof(*entry));
    entry->id = id;
    entry->role = role;
    entry->box = id;
    entry->scroller = ui->open_scroller;
    return entry;
}

/* Adds one part, already in the frame's text storage, to an item's words. */
static void nk_ui_access_append(NkUi *ui, NkUiAccessEntry *entry, const char *stored) {
    if (stored[0] == '\0') {
        return;
    }
    if (ui->access_words_count == ui->access_words_cap) {
        size_t cap = ui->access_words_cap != 0u ? ui->access_words_cap * 2u : 128u;
        NkUiAccessWords *grown =
            (NkUiAccessWords *)realloc(ui->access_words, cap * sizeof(*grown));
        if (grown == NULL) {
            nk_ui_fail(ui, NK_UI_ERROR_FRAME_TEXT, "FRAME_TEXT_FULL",
                       "No memory was left for the frame's text.");
            return;
        }
        ui->access_words = grown;
        ui->access_words_cap = cap;
    }
    ui->access_words[ui->access_words_count].text = stored;
    ui->access_words[ui->access_words_count].next = 0u;
    ++ui->access_words_count;
    if (entry->last != 0u) {
        ui->access_words[entry->last - 1u].next = ui->access_words_count;
    } else {
        entry->first = ui->access_words_count;
    }
    entry->last = ui->access_words_count;
}

/* Text the page draws: the open control's words, or an item of its own. */
static void nk_ui_access_drawn(NkUi *ui, NkUiId id, const char *stored) {
    size_t control = ui->container_depth > 0u ? ui->access_stack[ui->container_depth - 1u] : 0u;
    NkUiAccessEntry *entry;
    if (ui->access_quiet || stored[0] == '\0') {
        return;
    }
    if (control != 0u) {
        entry = &ui->access[control - 1u];
        if (entry->named) return;
    } else {
        entry = nk_ui_access_new(ui, id, NK_UI_ACCESS_TEXT);
        if (entry == NULL) return;
        entry->enabled = true;
        entry->box = ui->container_depth > 0u ? ui->container_ids[ui->container_depth - 1u] : 0u;
    }
    nk_ui_access_append(ui, entry, stored);
}

/* A scroll container joins the focus graph, so focus moving to a control
   inside it can bring the control into view. nk_ui_focus_place gives it this
   frame's layout once the frame is laid out; a container Clay has not laid
   out yet joins on its second frame. */
static void nk_ui_register_scroller(NkUi *ui, NkUiId id) {
    NkUiFocusScroller scroller;
    NkUiScrollState state;
    if (!nk_ui_clay_scroll_state(ui->clay, id, &state) ||
        !nk_ui_clay_element_rect(ui->clay, id, &scroller.viewport)) {
        return;
    }
    scroller.id = id;
    scroller.scroll_x = 0.0f;
    scroller.scroll_y = state.offset;
    scroller.content_w = scroller.viewport.w;
    scroller.content_h = state.max_offset + state.viewport;
    /* The scroll container this one is opened in: nk_ui_open names it after this call. */
    scroller.parent = ui->open_scroller;
    (void)nk_ui_focus_register_scroller(ui->focus_graph, &scroller);
}

static bool nk_ui_open(NkUi *ui, NkUiId id, const NkUiLayout *layout, const NkUiStyle *style,
                       const NkUiFloating *floating) {
    NkUiStyle cut;
    /* Reduce motion: every change is a cut. */
    if (ui != NULL && ui->prefs.reduce_motion && style != NULL && style->transition != 0u) {
        cut = *style;
        cut.transition = 0u;
        style = &cut;
    }
    if (ui == NULL || !ui->frame_open || layout == NULL || ui->container_depth >= 64u ||
        !(floating != NULL ? nk_ui_clay_open_floating(ui->clay, id, layout, style, floating)
                           : nk_ui_clay_open_container(ui->clay, id, layout, style))) {
        return false;
    }
    ui->scroller_stack[ui->container_depth] = ui->open_scroller;
    ui->container_ids[ui->container_depth] = id;
    {
        size_t control = nk_ui_access_find(ui, id);
        ui->access_stack[ui->container_depth] =
            control != 0u || ui->container_depth == 0u
                ? control : ui->access_stack[ui->container_depth - 1u];
    }
    if (layout->scroll) {
        if (ui->scroll_count == NK_UI_SCROLL_MAX) {
            nk_ui_fail(ui, NK_UI_ERROR_SCROLL_MAX, "SCROLL_CONTAINERS_EXCEEDED",
                       "The frame opened more scroll containers than NK_UI_SCROLL_MAX.");
        } else {
            ui->scroll_bars[ui->scroll_count] = layout->scroll_bar;
            ui->scroll_modal[ui->scroll_count] =
                ui->modal_declared || (floating != NULL && floating->z == NK_UI_Z_MODAL);
            ui->scroll_ids[ui->scroll_count++] = id;
        }
        nk_ui_register_scroller(ui, id);
        ui->open_scroller = id;
    }
    ui->text_color_stack[ui->container_depth] = ui->text_color;
    if (style != NULL && (style->fill_rgba == ui->theme.accent_dark ||
                          style->fill_rgba == ui->theme.accent_hover ||
                          style->fill_rgba == ui->theme.accent_pressed ||
                          style->fill_rgba == ui->theme.accent_light)) {
        ui->text_color = ui->theme.ink;
    } else {
        ui->text_color = ui->theme.paper;
    }
    ++ui->container_depth;
    return true;
}

bool nk_ui_begin_container(NkUi *ui, NkUiId id,
                           const NkUiLayout *layout, const NkUiStyle *style) {
    return nk_ui_open(ui, id, layout, style, NULL);
}

bool nk_ui_begin_modal(NkUi *ui, NkUiId id, const NkUiLayout *layout, const NkUiStyle *style) {
    NkUiFloating modal;
    memset(&modal, 0, sizeof(modal));
    modal.z = NK_UI_Z_MODAL;
    modal.centered = true;
    if (!nk_ui_open(ui, id, layout, style, &modal)) {
        return false;
    }
    ui->modal_declared = true;
    return true;
}

bool nk_ui_begin_decoration(NkUi *ui, NkUiId id, const NkUiLayout *layout) {
    NkUiFloating layer = {0};
    layer.z = 1;
    layer.passthrough = true;
    layer.clip_to_parent = true;
    return nk_ui_open(ui, id, layout, NULL, &layer);
}

bool nk_ui_begin_overlay(NkUi *ui, NkUiId id, const NkUiLayout *layout, const NkUiStyle *style,
                         int16_t z) {
    NkUiFloating overlay;
    memset(&overlay, 0, sizeof(overlay));
    overlay.z = z > NK_UI_Z_RING ? z : (int16_t)(NK_UI_Z_RING + 1);
    overlay.passthrough = true;
    if (!nk_ui_open(ui, id, layout, style, &overlay)) {
        return false;
    }
    if (ui->overlay_count < sizeof(ui->overlays) / sizeof(ui->overlays[0])) {
        ui->overlays[ui->overlay_count++] = id;
    } else {
        ui->overlays_lost = true;
    }
    return true;
}

void nk_ui_end_container(NkUi *ui) {
    if (ui == NULL || !ui->frame_open || ui->container_depth == 0u) {
        return;
    }
    nk_ui_clay_close_container(ui->clay);
    --ui->container_depth;
    ui->text_color = ui->text_color_stack[ui->container_depth];
    ui->open_scroller = ui->scroller_stack[ui->container_depth];
}

NkUiTypeRole nk_ui_button_role(uint32_t flags) {
    return (flags & NK_UI_BUTTON_WELCOME) != 0u ? NK_UI_TYPE_TAB_WIDE :
           (flags & NK_UI_BUTTON_LARGE) != 0u ? NK_UI_TYPE_LABEL_L :
           (flags & NK_UI_BUTTON_SMALL) != 0u ? NK_UI_TYPE_LABEL_S : NK_UI_TYPE_LABEL;
}

void nk_ui_button_configuration(const NkUi *ui, uint32_t flags,
                                NkUiLayout *layout, NkUiStyle *style) {
    float height = NK_UI_CONTROL_HEIGHT;
    float padding = 18.0f;
    bool disabled = (flags & NK_UI_BUTTON_DISABLED) != 0u;
    bool primary = (flags & NK_UI_BUTTON_PRIMARY) != 0u;
    NkUiTextStyle label;
    if (ui == NULL || layout == NULL || style == NULL) {
        return;
    }
    if ((flags & NK_UI_BUTTON_WELCOME) != 0u) {
        height = 64.0f;
        padding = 30.0f;
    } else if ((flags & NK_UI_BUTTON_LARGE) != 0u) {
        height = NK_UI_CONTROL_HEIGHT_LARGE;
        padding = ui->bar.compact ? NK_UI_SPACE_3 : primary ? 34.0f : 22.0f;
    } else if ((flags & NK_UI_BUTTON_SMALL) != 0u) {
        height = nk_ui_small_height(ui);
        padding = NK_UI_SPACE_3;
    }
    /* The label's own size: a larger text size grows the button around it. */
    label = nk_ui_type(nk_ui_button_role(flags), 0u);
    height = nk_ui_line_box(ui, height, &label);
    memset(layout, 0, sizeof(*layout));
    layout->width = (flags & NK_UI_BUTTON_GROW) != 0u
        ? (NkUiSizing){NK_UI_SIZE_GROW, 0.0f, 0.0f, 0.0f}
        : (NkUiSizing){NK_UI_SIZE_FIT, 0.0f, 0.0f, 0.0f};
    layout->height = (NkUiSizing){NK_UI_SIZE_FIXED, height, 0.0f, 0.0f};
    layout->direction = NK_UI_LAYOUT_ROW;
    layout->gap = NK_UI_SPACE_2;
    layout->padding_left = padding;
    layout->padding_right = padding;
    layout->align_x = NK_UI_ALIGN_CENTER;
    layout->align_y = NK_UI_ALIGN_CENTER;
    memset(style, 0, sizeof(*style));
    style->border_width = NK_UI_BORDER_HAIRLINE;
    style->corner_radius = NK_UI_PAGE_RADIUS;
    if (disabled) {
        style->fill_rgba = primary ? ui->theme.surface_high : 0x00000000u;
        style->border_rgba = ui->theme.line;
    } else if (primary) {
        style->fill_rgba = ui->theme.accent_dark;
        style->border_rgba = ui->theme.accent_dark;
    } else {
        bool welcome = (flags & NK_UI_BUTTON_WELCOME) != 0u;
        style->fill_rgba = welcome ? ui->theme.scrim : NK_UI_ACTION_FILL;
        style->border_rgba = welcome ? ui->theme.welcome_edge : NK_UI_ACTION_EDGE;
    }
}

uint32_t nk_ui_button_text_rgba(const NkUi *ui, uint32_t flags) {
    if (ui == NULL) {
        return 0u;
    }
    if ((flags & NK_UI_BUTTON_DISABLED) != 0u) {
        return ui->theme.dim;
    }
    if ((flags & NK_UI_BUTTON_PRIMARY) != 0u) {
        return ui->theme.ink;
    }
    if ((flags & NK_UI_BUTTON_DANGER) != 0u) {
        return ui->theme.error;
    }
    return ui->theme.paper;
}

bool nk_ui_take_activation(NkUi *ui, NkUiId id) {
    size_t i;
    if (ui == NULL) {
        return false;
    }
    for (i = 0; i < ui->event_count; ++i) {
        const NkUiEvent *event = &ui->events[i];
        if (event->type == NK_UI_EV_ACTIVATE && event->down && !event->repeat &&
            (event->target != 0u ? event->target : ui->focused) == id) {
            const bool early = nk_ui_final_early(ui, id, event->after_s);
            nk_ui_consume_event(ui, i);
            return !early;
        }
    }
    return false;
}

bool nk_ui_take_event(NkUi *ui, NkUiEventType type, NkUiNavDir *dir) {
    size_t i;
    if (ui == NULL) {
        return false;
    }
    for (i = 0; i < ui->event_count; ++i) {
        NkUiEvent *event = &ui->events[i];
        if (event->type == type && event->down && !event->repeat) {
            if (dir != NULL) {
                *dir = event->dir;
            }
            nk_ui_consume_event(ui, i);
            return true;
        }
    }
    return false;
}

void nk_ui_label(NkUi *ui, NkUiId id, const char *text, int font, int size_px) {
    size_t length;
    if (ui == NULL || !ui->frame_open || text == NULL || size_px <= 0) {
        return;
    }
    /* Clay reads the text again when the frame ends: it is kept in the frame. */
    text = nk_ui_frame_text(ui, text);
    length = strlen(text);
    if (!nk_ui_clay_text(ui->clay, id, text, length, font, size_px, ui->text_color)) {
        ui->frame_ok = false;
    }
    nk_ui_access_drawn(ui, id, text);
}

/* Whether text lies in this frame's text storage (and so has had the display
   rules applied already). */
static bool nk_ui_in_frame_text(const NkUi *ui, const char *text) {
    const NkUiTextBlock *block;
    uintptr_t at = (uintptr_t)text;
    for (block = ui->text_blocks; block != NULL; block = block->next) {
        uintptr_t start = (uintptr_t)block->bytes;
        if (at >= start && at - start < block->used) {
            return true;
        }
    }
    return false;
}

/* `need` bytes of this frame's text storage: in the block being filled, a
   later one with room, or a new block at the end of the chain. NULL when no
   memory is left. */
static char *nk_ui_frame_bytes(NkUi *ui, size_t need) {
    NkUiTextBlock *block = ui->text_block;
    NkUiTextBlock **link = &ui->text_blocks;
    size_t capacity;
    char *out;
    while (block != NULL && block->capacity - block->used < need) {
        block = block->next;
    }
    if (block == NULL) {
        capacity = need > NK_UI_FRAME_TEXT_BYTES ? need : NK_UI_FRAME_TEXT_BYTES;
        if (capacity > SIZE_MAX - sizeof(NkUiTextBlock)) {
            return NULL;
        }
        block = (NkUiTextBlock *)malloc(sizeof(NkUiTextBlock) + capacity);
        if (block == NULL) {
            return NULL;
        }
        block->next = NULL;
        block->capacity = capacity;
        block->used = 0u;
        while (*link != NULL) {
            link = &(*link)->next;
        }
        *link = block;
    }
    ui->text_block = block;
    out = &block->bytes[block->used];
    block->used += need;
    return out;
}

const char *nk_ui_frame_text(NkUi *ui, const char *text) {
    size_t length;
    char *out;
    if (ui == NULL || !ui->frame_open || text == NULL) {
        return "";
    }
    if (nk_ui_in_frame_text(ui, text)) {
        return text;
    }
    length = strlen(text);
    out = length < SIZE_MAX ? nk_ui_frame_bytes(ui, length + 1u) : NULL;
    if (out == NULL) {
        nk_ui_fail(ui, NK_UI_ERROR_FRAME_TEXT, "FRAME_TEXT_FULL",
                   "No memory was left for the frame's text.");
        return "";
    }
    if (ui->display_text != NULL) {
        /* The rewrite never grows its input, so length + 1 bytes hold it;
           what it leaves unused goes back to the block. */
        size_t written = ui->display_text(text, out, length + 1u);
        if (written < length) {
            ui->text_block->used -= length - written;
        }
    } else {
        memcpy(out, text, length + 1u);
    }
    return out;
}

bool nk_ui_text_covers(const NkUi *ui, int font, uint32_t codepoint) {
    NkUiGlyph glyphs[4];
    NkUiGlyphBitmap bitmap;
    char utf8[4];
    size_t length;
    int count;
    int i;
    if (ui == NULL || codepoint > 0x10FFFFu) {
        return false;
    }
    if (ui->text.covers != NULL) {
        return ui->text.covers(ui->text.user, font, codepoint);
    }
    if (ui->text.shape == NULL || ui->text.raster == NULL) {
        return true;   /* a backend that only measures draws nothing to leave out */
    }
    if (codepoint < 0x80u) {
        utf8[0] = (char)codepoint;
        length = 1u;
    } else if (codepoint < 0x800u) {
        utf8[0] = (char)(0xC0u | (codepoint >> 6));
        utf8[1] = (char)(0x80u | (codepoint & 0x3Fu));
        length = 2u;
    } else if (codepoint < 0x10000u) {
        utf8[0] = (char)(0xE0u | (codepoint >> 12));
        utf8[1] = (char)(0x80u | ((codepoint >> 6) & 0x3Fu));
        utf8[2] = (char)(0x80u | (codepoint & 0x3Fu));
        length = 3u;
    } else {
        utf8[0] = (char)(0xF0u | (codepoint >> 18));
        utf8[1] = (char)(0x80u | ((codepoint >> 12) & 0x3Fu));
        utf8[2] = (char)(0x80u | ((codepoint >> 6) & 0x3Fu));
        utf8[3] = (char)(0x80u | (codepoint & 0x3Fu));
        length = 4u;
    }
    count = ui->text.shape(ui->text.user, font, 16, utf8, length, glyphs, 4);
    if (count <= 0) {
        return false;
    }
    for (i = 0; i < count && i < 4; ++i) {
        if (!ui->text.raster(ui->text.user, font, 16, glyphs[i].glyph, &bitmap)) {
            return false;
        }
    }
    return true;
}

/* A run's width in layout units as Clay lays it out: measured at its text size. `whole` is the
   text it is a part of, or NULL: after a space there, it counts as it adds to its line, which can
   be a pixel more than alone (nk_ui_clay_word_width). */
static float nk_ui_measure_part(const NkUi *ui, const NkUiTextStyle *style, const char *whole,
                                const char *text, size_t length) {
    int device_px = nk_ui_clay_device_px(style->size_px, ui->scale.density, ui->text_scale);
    NkUiTextSize size;
    float spacing;
    size_t count = 0u;
    size_t i;
    if (length == 0u || ui->text.measure == NULL || device_px < 1) {
        return 0.0f;
    }
    size = ui->text.measure(ui->text.user, style->font, device_px, text, length);
    for (i = 0; i < length; ++i) {
        if (((unsigned char)text[i] & 0xC0u) != 0x80u) ++count;
    }
    spacing = nk_ui_clay_device_spacing(nk_ui_clay_layout_spacing(style->letter_spacing),
                                        ui->scale.density, ui->text_scale);
    if (!isfinite(size.width) || size.width < 0.0f) size.width = 0.0f;
    /* Never less than alone: the first piece can go to a line of its own. */
    size.width = fmaxf(size.width, nk_ui_clay_word_px(ui->clay, style->font, device_px, whole, text,
                                                      length, size.width));
    return (size.width + (spacing > 0.0f ? spacing * (float)count : 0.0f)) /
           ui->scale.density;
}

static float nk_ui_measure_logical(const NkUi *ui, const NkUiTextStyle *style,
                                   const char *text, size_t length) {
    return nk_ui_measure_part(ui, style, NULL, text, length);
}

float nk_ui_text_scale(const NkUi *ui) {
    return ui != NULL ? ui->text_scale : 1.0f;
}

float nk_ui_density(const NkUi *ui) {
    return ui != NULL ? ui->scale.density : 1.0f;
}

NkUiBarStatus *nk_ui_bar_status(NkUi *ui) {
    return &ui->bar;
}

float nk_ui_layout_width(const NkUi *ui) {
    return ui != NULL ? ui->scale.logical_w : 0.0f;
}

float nk_ui_layout_height(const NkUi *ui) {
    return ui != NULL ? ui->scale.logical_h : 0.0f;
}

void *nk_ui_screen_cache(const NkUi *ui) {
    return ui != NULL ? ui->screen_cache : NULL;
}

void nk_ui_set_screen_cache(NkUi *ui, void *cache, void (*destroy)(void *cache)) {
    if (ui == NULL) {
        if (cache != NULL && destroy != NULL) {
            destroy(cache);
        }
        return;
    }
    if (ui->screen_cache != NULL && ui->screen_cache != cache &&
        ui->screen_cache_destroy != NULL) {
        ui->screen_cache_destroy(ui->screen_cache);
    }
    ui->screen_cache = cache;
    ui->screen_cache_destroy = cache != NULL ? destroy : NULL;
}

void *nk_ui_screen_cache_of(const NkUi *ui, void (*destroy)(void *cache)) {
    return ui != NULL && destroy != NULL && ui->screen_cache_destroy == destroy
               ? ui->screen_cache
               : NULL;
}

void nk_ui_free_screen_cache_of(NkUi *ui, void (*destroy)(void *cache)) {
    if (nk_ui_screen_cache_of(ui, destroy) != NULL) nk_ui_set_screen_cache(ui, NULL, NULL);
}

void nk_ui_report_screen_cache_error(NkUi *ui) {
    if (ui == NULL) {
        return;
    }
    nk_ui_fail(ui, NK_UI_ERROR_SCREEN_CACHE, "SCREEN_CACHE_FULL",
               "screen cache exceeded capacity or allocation failed");
}

float nk_ui_text_width(const NkUi *ui, const char *text, const NkUiTextStyle *style) {
    char shown[2048];
    if (ui == NULL || text == NULL || style == NULL || style->size_px <= 0) {
        return 0.0f;
    }
    /* As drawn: after the host's display rules. */
    if (ui->display_text != NULL) {
        (void)ui->display_text(text, shown, sizeof(shown));
        text = shown;
    }
    return nk_ui_measure_logical(ui, style, text, strlen(text));
}

float nk_ui_line_height_at(const NkUiTextStyle *style, float text_scale) {
    if (style == NULL || style->size_px <= 0) {
        return 0.0f;
    }
    return nk_ui_clay_line_height(style->line_height, style->size_px, text_scale);
}

float nk_ui_line_height(const NkUi *ui, const NkUiTextStyle *style) {
    return nk_ui_line_height_at(style, ui != NULL ? ui->text_scale : 1.0f);
}

/* A quarter of a line above and below the text: room enough that a one-line
   component never reads as clipped. Every component's design height leaves at
   least that much at 100 %, so only larger text ever changes a box. */
float nk_ui_line_box(const NkUi *ui, float height, const NkUiTextStyle *style) {
    float need;
    if (ui == NULL || style == NULL || !(ui->text_scale > 1.0f)) {
        return height;
    }
    need = ceilf(nk_ui_line_height(ui, style) * 1.5f);
    return need > height ? need : height;
}

/* Whether `cp` belongs to the letter before it: a combining accent (a Japanese voicing mark
   too), a variation selector, an emoji's skin tone, or a joiner. */
static bool nk_ui_joins_before(uint32_t cp) {
    static const struct { uint32_t first, last; } marks[] = {
        {0x0300u, 0x036Fu}, {0x1AB0u, 0x1AFFu}, {0x1DC0u, 0x1DFFu}, {0x200Du, 0x200Du},
        {0x20D0u, 0x20FFu}, {0x3099u, 0x309Au}, {0xFE00u, 0xFE0Fu}, {0xFE20u, 0xFE2Fu},
        {0xFF9Eu, 0xFF9Fu}, {0x1F3FBu, 0x1F3FFu}, {0xE0100u, 0xE01EFu},
    };
    for (size_t i = 0u; i < sizeof(marks) / sizeof(marks[0]); ++i) {
        if (cp >= marks[i].first && cp <= marks[i].last) return true;
    }
    return false;
}

/* Whether text[start, end) may be cut before the byte at `at`: never inside a UTF-8 character
   and never between a letter and what belongs to it. */
static bool nk_ui_cut_ok(const char *text, size_t start, size_t at, size_t end) {
    const char *next = text + at;
    if (at <= start || at >= end) return true;
    if (((unsigned char)text[at] & 0xC0u) == 0x80u) return false;
    if (at - start >= 3u && memcmp(text + at - 3u, "\xE2\x80\x8D", 3u) == 0) return false;
    return !nk_ui_joins_before(nk_ui_utf8_next(&next, text + end));
}

/* The end of the longest piece of text[start, end) that fits max_width where it stands, at a
   place it may be cut; `start` when not even the first letter fits. */
static size_t nk_ui_fit_end(const NkUi *ui, const NkUiTextStyle *style, const char *text,
                            size_t start, size_t end, float max_width) {
    size_t fits = start;
    size_t over = end;
    if (nk_ui_measure_part(ui, style, text, text + start, end - start) <= max_width) return end;
    for (;;) {
        size_t mid = fits + (over - fits) / 2u;
        while (mid > fits && !nk_ui_cut_ok(text, start, mid, end)) --mid;
        if (mid == fits) {
            mid = fits + 1u;
            while (mid < over && !nk_ui_cut_ok(text, start, mid, end)) ++mid;
            if (mid >= over) return fits;
        }
        if (nk_ui_measure_part(ui, style, text, text + start, mid - start) <= max_width) {
            fits = mid;
        } else {
            over = mid;
        }
    }
}

/* Where text[start, end), wider than max_width, is broken: after the last character that
   fits from start (at least one, so a box too narrow for any glyph still moves on), or after
   the last path or name separator before that which keeps at least half of those bytes. */
static size_t nk_ui_break_point(const NkUi *ui, const NkUiTextStyle *style, const char *text,
                                size_t start, size_t end, float max_width) {
    size_t fits = nk_ui_fit_end(ui, style, text, start, end, max_width);
    size_t at;
    if (fits == start) {
        fits = start + 1u;
        while (fits < end && !nk_ui_cut_ok(text, start, fits, end)) ++fits;
        return fits;
    }
    for (at = fits; at > start + 1u; --at) {
        char c = text[at - 1u];
        if (c == '/' || c == '\\' || c == '_' || c == '-' || c == '.') {
            if (2u * (at - start) >= fits - start && nk_ui_cut_ok(text, start, at, end)) return at;
            break;
        }
    }
    return fits;
}

static const char *nk_ui_wrap_run(NkUi *ui, const char *text, const NkUiTextStyle *style,
                                  float max_width, int max_lines, int *lines, bool measure) {
    static const char ellipsis[] = "\xE2\x80\xA6";
    char shown[2048];             /* a details box can carry a few install paths */
    char out[2u * sizeof(shown)]; /* each break adds one byte, after at least one character */
    const char *given = text; /* the caller's text, the only pointer returned unchanged */
    bool displayed = false;
    size_t length;
    size_t line_start = 0u; /* where the last line starts in out */
    size_t cursor = 0u;
    size_t used = 0u;
    size_t breaks = 0u; /* line breaks added inside words */
    int line = 1;
    bool truncated = false;
    bool full = false; /* the last allowed line has filled */
    if (ui == NULL || text == NULL || style == NULL || max_lines < 1 ||
        !(max_width > 0.0f)) {
        return text != NULL ? text : "";
    }
    /* Measure the text as it will be drawn: a cut made before the display rules
       ran could keep part of the profile folder they would have replaced. */
    if (ui->display_text != NULL) {
        (void)ui->display_text(text, shown, sizeof(shown));
        text = shown;
        displayed = true;
    }
    length = strlen(text);
    /* Only what the buffer holds is measured. A longer text (or one the
       display rules had to cut to fit `shown`) is cut there, on a character
       boundary, and always ends with the ellipsis. */
    if (length >= sizeof(shown) - sizeof(ellipsis)) {
        const size_t whole = length;
        length = sizeof(shown) - sizeof(ellipsis) - 1u;
        while (length > 0u && !nk_ui_cut_ok(text, 0u, length, whole)) --length;
        truncated = true;
    }
    /* Greedy word wrap, as Clay wraps, with a word wider than the box broken as
       nk_ui_text_break breaks it; stop when the last allowed line fills. */
    while (cursor < length && !full) {
        size_t word_end = cursor;
        bool wide;
        while (word_end < length && text[word_end] != ' ' && text[word_end] != '\n') ++word_end;
        memcpy(out + used, text + cursor, word_end - cursor);
        wide = nk_ui_measure_logical(ui, style, text + cursor, word_end - cursor) > max_width;
        if (used > line_start &&
            nk_ui_measure_logical(ui, style, out + line_start,
                                  used - line_start + word_end - cursor) > max_width) {
            if (line == max_lines) {
                /* A word that would fit a line of its own is left out whole. One that fits
                   no line gives this one its first letters. */
                if (wide) used += word_end - cursor;
                full = true;
                break;
            }
            /* A measured caption must break at these same words when drawn,
               even when a fractional advance rounds differently in Clay. */
            if (lines && out[used - 1] == ' ') out[used - 1] = '\n';
            ++line;
            line_start = used;
        }
        while (wide && nk_ui_measure_logical(ui, style, text + cursor, word_end - cursor) >
                           max_width) {
            size_t cut;
            if (line == max_lines) {
                full = true;
                break;
            }
            cut = nk_ui_break_point(ui, style, text, cursor, word_end, max_width);
            if (cut >= word_end) break;
            used += cut - cursor;
            out[used++] = '\n';
            ++breaks;
            ++line;
            line_start = used;
            cursor = cut;
            memcpy(out + used, text + cursor, word_end - cursor);
        }
        used += word_end - cursor;
        cursor = word_end;
        if (full || cursor >= length) break;
        if (text[cursor] == '\n') {
            if (line == max_lines) {
                full = cursor + 1u < length;
                break;
            }
            ++line;
            line_start = used + 1u;
        }
        out[used++] = text[cursor++];
    }
    if (lines) *lines = line;
    if (measure) return NULL;
    if (!truncated && !full) {
        out[used] = '\0';
        if (breaks > 0u || (lines && line > 1)) return nk_ui_frame_text(ui, out);
        /* Never `text` itself: it may point at `shown`, which dies with this call. */
        return displayed ? nk_ui_frame_text(ui, shown) : given;
    }
    /* Cut the last line back until it and the ellipsis fit. */
    {
        const size_t line_end = used;
        used = nk_ui_fit_end(ui, style, out, line_start, line_end, max_width);
        while (used > line_start) {
            size_t end = used;
            char kept[sizeof(ellipsis)];
            while (end > line_start && out[end - 1u] == ' ') --end;
            memcpy(kept, out + end, sizeof(kept));
            memcpy(out + end, ellipsis, sizeof(ellipsis));
            if (nk_ui_measure_logical(ui, style, out + line_start,
                                      end - line_start + sizeof(ellipsis) - 1u) <= max_width) {
                used = end;
                break;
            }
            memcpy(out + end, kept, sizeof(kept));
            --used;
            while (used > line_start && !nk_ui_cut_ok(out, line_start, used, line_end)) --used;
        }
    }
    memcpy(out + used, ellipsis, sizeof(ellipsis));
#ifdef NK_UI_PSEUDO_LAYOUT_TEST
    nk_ui_pseudo_clamped(text, used - breaks);
#endif
    return nk_ui_frame_text(ui, out);
}

const char *nk_ui_text_clamp(NkUi *ui, const char *text, const NkUiTextStyle *style,
                             float max_width, int max_lines) {
    return nk_ui_wrap_run(ui, text, style, max_width, max_lines, NULL, false);
}

int nk_ui_text_wrap(NkUi *ui, const char *text, const NkUiTextStyle *style,
                    float width, const char **wrapped) {
    int lines = 1;
    const char *run = nk_ui_wrap_run(ui, text, style, width, INT_MAX, &lines, !wrapped);
    if (wrapped) *wrapped = run;
    return lines;
}

const char *nk_ui_text_break(NkUi *ui, const char *text, const NkUiTextStyle *style,
                             float max_width) {
    const char *shown;
    char *out;
    size_t length;
    size_t cap;
    size_t used = 0u;
    size_t cursor = 0u;
    if (ui == NULL || !ui->frame_open || text == NULL) return "";
    shown = nk_ui_frame_text(ui, text);
    if (style == NULL || !(max_width > 0.0f) || shown[0] == '\0') return shown;
    length = strlen(shown);
    /* Each break adds one byte, and a piece holds at least one character. */
    if (length > (SIZE_MAX - 1u) / 2u) return shown;
    cap = 2u * length + 1u;
    out = NULL;
    while (cursor < length) {
        size_t word_end = cursor;
        while (word_end < length && shown[word_end] != ' ' && shown[word_end] != '\n') {
            ++word_end;
        }
        while (word_end > cursor) {
            /* The word is measured where the layout will read it, in the text broken so far. */
            const char *text_so_far = out != NULL ? out : shown;
            const size_t start = out != NULL ? used : cursor;
            const size_t end = start + (word_end - cursor);
            size_t cut;
            if (out != NULL) memcpy(out + used, shown + cursor, word_end - cursor);
            if (nk_ui_measure_part(ui, style, text_so_far, text_so_far + start, end - start) <=
                max_width) break;
            cut = nk_ui_break_point(ui, style, text_so_far, start, end, max_width);
            if (cut >= end) break;
            if (out == NULL) {
                /* The first break: copy what came before it into the frame's storage. */
                out = nk_ui_frame_bytes(ui, cap);
                if (out == NULL) {
                    nk_ui_fail(ui, NK_UI_ERROR_FRAME_TEXT, "FRAME_TEXT_FULL",
                               "No memory was left for the frame's text.");
                    return "";
                }
                memcpy(out, shown, cut);
            }
            cursor += cut - start;
            used = cut;
            out[used++] = '\n';
        }
        if (word_end < length) ++word_end; /* the space or line break after it */
        if (out != NULL) {
            memcpy(out + used, shown + cursor, word_end - cursor);
            used += word_end - cursor;
        }
        cursor = word_end;
    }
    if (out == NULL) return shown;
    out[used] = '\0';
    /* What the breaks did not take goes back to the block, as nk_ui_frame_text does. */
    ui->text_block->used -= cap - (used + 1u);
    return out;
}

/* Where the line of a path that starts at `start` ends, at most at line_end: there when it
   fits, else after its last separator that fits, else inside a word. */
static size_t nk_ui_path_cut(const NkUi *ui, const NkUiTextStyle *style, const char *shown,
                             size_t start, size_t line_end, float max_width) {
    const size_t fits = nk_ui_fit_end(ui, style, shown, start, line_end, max_width);
    size_t cut;
    size_t at;
    if (fits == line_end) return line_end;
    /* Break after the last separator that fits, unless the next line would start
       with a space. */
    for (at = fits; at > start; --at) {
        char c = shown[at - 1u];
        if ((c == '/' || c == '\\' || c == '_' || c == '-' || c == '.') && shown[at] != ' ' &&
            nk_ui_cut_ok(shown, start, at, line_end)) {
            return at;
        }
    }
    /* No separator to break at: break inside a word where neither side of the
       cut is a space, so every space stays between two drawn characters. */
    cut = fits > start ? fits : start + 1u;
    while (cut < line_end && !nk_ui_cut_ok(shown, start, cut, line_end)) ++cut;
    for (at = cut; at > start; --at) {
        if (nk_ui_cut_ok(shown, start, at, line_end) && shown[at - 1u] != ' ' &&
            shown[at] != ' ') {
            return at;
        }
    }
    return cut;
}

const char *nk_ui_text_break_path(NkUi *ui, const char *text, const NkUiTextStyle *style,
                                  float max_width) {
    const char *shown;
    char *out;
    size_t length;
    size_t cap;
    size_t used = 0u;
    size_t start = 0u;
    if (ui == NULL || !ui->frame_open || text == NULL) return "";
    shown = nk_ui_frame_text(ui, text);
    if (style == NULL || !(max_width > 0.0f) || shown[0] == '\0') return shown;
    length = strlen(shown);
    /* Each break adds one byte, so the breaks take at most one byte per input byte. */
    if (length > (SIZE_MAX - 1u) / 2u) return shown;
    cap = 2u * length + 1u;
    out = nk_ui_frame_bytes(ui, cap);
    if (out == NULL) {
        nk_ui_fail(ui, NK_UI_ERROR_FRAME_TEXT, "FRAME_TEXT_FULL",
                   "No memory was left for the frame's text.");
        return "";
    }
    while (start < length) {
        size_t line_end;
        size_t cut;
        if (shown[start] == '\n') {
            out[used++] = '\n';
            ++start;
            continue;
        }
        line_end = start;
        while (line_end < length && shown[line_end] != '\n') ++line_end;
        cut = nk_ui_path_cut(ui, style, shown, start, line_end, max_width);
        memcpy(out + used, shown + start, cut - start);
        used += cut - start;
        if (cut < line_end) out[used++] = '\n';
        start = cut;
    }
    out[used] = '\0';
    /* What the breaks did not take goes back to the block, as nk_ui_frame_text does. */
    ui->text_block->used -= cap - (used + 1u);
    return out;
}

/* How many lines nk_ui_text_break_path gives `text`, counted no further than `most` + 1. */
static int nk_ui_path_lines(const NkUi *ui, const NkUiTextStyle *style, const char *text,
                            float max_width, int most) {
    const size_t length = strlen(text);
    size_t start = 0u;
    int lines = 1;
    while (start < length && lines <= most) {
        size_t line_end = start;
        while (line_end < length && text[line_end] != '\n') ++line_end;
        start = nk_ui_path_cut(ui, style, text, start, line_end, max_width);
        if (start < length) ++lines;
        if (start == line_end) ++start;
    }
    return lines;
}

const char *nk_ui_text_clamp_path(NkUi *ui, const char *text, const NkUiTextStyle *style,
                                  float max_width, int max_lines) {
    static const char ellipsis[] = "\xE2\x80\xA6";
    const char *shown;
    char *out;
    size_t length;
    size_t head;
    size_t over;
    size_t fits;
    size_t at;
    if (ui == NULL || !ui->frame_open || text == NULL) return "";
    shown = nk_ui_frame_text(ui, text);
    if (style == NULL || !(max_width > 0.0f) || max_lines < 1 ||
        nk_ui_path_lines(ui, style, shown, max_width, max_lines) <= max_lines) {
        return nk_ui_text_break_path(ui, shown, style, max_width);
    }
    length = strlen(shown);
    out = nk_ui_frame_bytes(ui, length + sizeof(ellipsis));
    if (out == NULL) {
        nk_ui_fail(ui, NK_UI_ERROR_FRAME_TEXT, "FRAME_TEXT_FULL",
                   "No memory was left for the frame's text.");
        return "";
    }
    /* The start keeps at most a third of a line, up to a separator where there is one. */
    head = nk_ui_fit_end(ui, style, shown, 0u, length, max_width / 3.0f);
    for (at = head; at > 0u; --at) {
        if (shown[at - 1u] == '/' || shown[at - 1u] == '\\') {
            head = at;
            break;
        }
    }
    memcpy(out, shown, head);
    memcpy(out + head, ellipsis, sizeof(ellipsis));
    /* The end takes the rest: the longest one that fits, from a folder's start where that
       keeps at least half of it. */
    over = head;
    fits = length;
    for (;;) {
        size_t mid = over + (fits - over) / 2u;
        while (mid > over && !nk_ui_cut_ok(shown, 0u, mid, length)) --mid;
        if (mid == over) {
            mid = over + 1u;
            while (mid < fits && !nk_ui_cut_ok(shown, 0u, mid, length)) ++mid;
            if (mid >= fits) break;
        }
        memcpy(out + head + sizeof(ellipsis) - 1u, shown + mid, length - mid + 1u);
        if (nk_ui_path_lines(ui, style, out, max_width, max_lines) <= max_lines) {
            fits = mid;
        } else {
            over = mid;
        }
    }
    for (at = fits; at < length && 2u * (length - at) >= length - fits; ++at) {
        if (shown[at] != '/' && shown[at] != '\\') continue;
        memcpy(out + head + sizeof(ellipsis) - 1u, shown + at, length - at + 1u);
        if (nk_ui_path_lines(ui, style, out, max_width, max_lines) <= max_lines) fits = at;
        break;
    }
    memcpy(out + head + sizeof(ellipsis) - 1u, shown + fits, length - fits + 1u);
    return nk_ui_text_break_path(ui, out, style, max_width);
}

/* A list's items are joined by a middle dot between two spaces. */
static const char nk_ui_list_join[] = " \xC2\xB7 ";
#define NK_UI_LIST_RUN_BYTES 2048u /* one line as a run; a line that would be longer wraps */

/* Where the item at list[from] ends as the last of its line: after its dot when
   an item follows it, else at the end of the list. *next is where that item
   starts. */
static size_t nk_ui_list_item_end(const char *list, size_t from, size_t *next) {
    const char *join = strstr(list + from, nk_ui_list_join);
    if (join == NULL) {
        *next = from + strlen(list + from);
        return *next;
    }
    *next = (size_t)(join - list) + sizeof(nk_ui_list_join) - 1u;
    return *next - 1u;
}

/* The first `items` items of the list as a line, in bytes; *next as above. */
static size_t nk_ui_list_take(const char *list, int items, size_t *next) {
    size_t end = 0u;
    *next = 0u;
    while (items-- > 0 && list[*next] != '\0') {
        end = nk_ui_list_item_end(list, *next, next);
    }
    return end;
}

static int nk_ui_list_items(const char *list) {
    size_t next = 0u;
    int items = 0;
    while (list[next] != '\0') {
        (void)nk_ui_list_item_end(list, next, &next);
        ++items;
    }
    return items;
}

/* `length` bytes of `text` with each space a no-break space, then `tail`. False
   when out[cap] cannot hold it; out then holds the part that fit. */
static bool nk_ui_list_run(const char *text, size_t length, const char *tail, char *out,
                           size_t cap) {
    size_t tail_length = strlen(tail);
    size_t used = 0u;
    size_t i;
    for (i = 0u; i < length; ++i) {
        if (used + 2u >= cap) {
            out[used] = '\0';
            return false;
        }
        if (text[i] == ' ') {
            out[used++] = (char)0xC2;
            out[used++] = (char)0xA0;
        } else {
            out[used++] = text[i];
        }
    }
    out[used] = '\0';
    if (tail_length >= cap - used) {
        return false;
    }
    memcpy(out + used, tail, tail_length + 1u);
    return true;
}

/* The most whole items from the start of the list whose run is no wider than
   max_width: their bytes as a line (0 when not even the first fits), their
   count, and *next where the rest starts. */
static size_t nk_ui_list_fit(const NkUi *ui, const char *list, const NkUiTextStyle *style,
                             float max_width, int *items, size_t *next) {
    char run[NK_UI_LIST_RUN_BYTES];
    size_t fit = 0u;
    size_t from = 0u;
    *items = 0;
    *next = 0u;
    while (list[from] != '\0') {
        size_t after;
        size_t end = nk_ui_list_item_end(list, from, &after);
        if (!nk_ui_list_run(list, end, "", run, sizeof(run)) ||
            nk_ui_text_width(ui, run, style) > max_width) {
            break;
        }
        fit = end;
        from = *next = after;
        ++*items;
    }
    return fit;
}

const char *nk_ui_list_line(NkUi *ui, const char **rest, const NkUiTextStyle *style,
                            float max_width, bool last) {
    char run[NK_UI_LIST_RUN_BYTES];
    const char *list;
    size_t next;
    size_t fit;
    int items;
    if (ui == NULL || rest == NULL || *rest == NULL || style == NULL || !(max_width > 0.0f)) {
        return "";
    }
    list = *rest;
    fit = nk_ui_list_fit(ui, list, style, max_width, &items, &next);
    if (last && list[next] != '\0') {
        /* Items are left over: the line gives up its own from the end until
           the count of all it leaves out fits after the rest. */
        static const char prefix[] = "\xC2\xA0" NK_UI_STR(SHARED_LIST_REMAINDER_AND) "\xC2\xA0";
        static const char suffix[] = "\xC2\xA0" NK_UI_STR(SHARED_LIST_REMAINDER_MORE);
        int left = nk_ui_list_items(list + next);
        bool fits = false;
        *rest = "";
        for (;;) {
            char digits[12];
            char more[sizeof(prefix) - 1u + sizeof(digits) + sizeof(suffix)];
            size_t used = sizeof(prefix) - 1u;
            int n = 0;
            int value = left;
            do {
                digits[n++] = (char)('0' + value % 10);
                value /= 10;
            } while (value > 0 && n < (int)sizeof(digits));
            memcpy(more, prefix, sizeof(prefix) - 1u);
            while (n > 0) more[used++] = digits[--n];
            memcpy(more + used, suffix, sizeof(suffix));
            fits = nk_ui_list_run(list, fit, items > 0 ? more : more + 2, run, sizeof(run)) &&
                   nk_ui_text_width(ui, run, style) <= max_width;
            if (fits || items == 0) break;
            --items;
            ++left;
            fit = nk_ui_list_take(list, items, &next);
        }
        return nk_ui_frame_text(ui, fits ? run : nk_ui_text_clamp(ui, run, style, max_width, 1));
    }
    if (fit == 0u) {
        /* One item wider than the line: it is shortened, as any run too wide is. */
        fit = nk_ui_list_item_end(list, 0u, &next);
        (void)nk_ui_list_run(list, fit, "", run, sizeof(run));
        *rest = list + next;
        return nk_ui_frame_text(ui, nk_ui_text_clamp(ui, run, style, max_width, 1));
    }
    (void)nk_ui_list_run(list, fit, "", run, sizeof(run));
    *rest = list + next;
    return nk_ui_frame_text(ui, run);
}

int nk_ui_list_line_count(const NkUi *ui, const char *list, const NkUiTextStyle *style,
                          float max_width) {
    int lines = 0;
    if (ui == NULL || list == NULL || style == NULL || !(max_width > 0.0f)) {
        return 0;
    }
    while (list[0] != '\0') {
        size_t next;
        int items;
        if (nk_ui_list_fit(ui, list, style, max_width, &items, &next) == 0u) {
            (void)nk_ui_list_item_end(list, 0u, &next);
        }
        list += next;
        ++lines;
    }
    return lines;
}

void nk_ui_text(NkUi *ui, NkUiId id, const char *text, const NkUiTextStyle *style) {
    NkUiTextStyle resolved;
    const char *stored;
    if (ui == NULL || !ui->frame_open || text == NULL || style == NULL ||
        style->size_px <= 0) {
        return;
    }
    resolved = *style;
    if (resolved.rgba == 0u) {
        resolved.rgba = ui->text_color;
    }
    /* Text already in the frame (a clamp's or a list line's result) is used
       where it is, not copied again. */
    stored = nk_ui_frame_text(ui, text);
    if (!nk_ui_clay_text_styled(ui->clay, id, stored, strlen(stored), &resolved)) {
        ui->frame_ok = false;
    }
    nk_ui_access_drawn(ui, id, stored);
}

void nk_ui_spacer(NkUi *ui, NkUiId id, NkUiSizing width, NkUiSizing height) {
    NkUiLayout layout;
    memset(&layout, 0, sizeof(layout));
    layout.width = width;
    layout.height = height;
    if (nk_ui_begin_container(ui, id, &layout, NULL)) {
        nk_ui_end_container(ui);
    }
}

/* One band of the ring: a floating border around the open container, `expand`
   outside it, over everything else, clipped as the container is, and taking
   no pointer. Its draw commands carry the control's id. The band is the same
   Clay element on every control, so when focus moves Clay sees it change
   parent and eases it from the old control to the new one. */
static void nk_ui_ring_band(NkUi *ui, NkUiId id, uint32_t part, float expand, float width,
                            float radius, uint32_t rgba) {
    NkUiLayout layout;
    NkUiStyle style;
    NkUiFloating ring;
    memset(&layout, 0, sizeof(layout));
    layout.width = (NkUiSizing){NK_UI_SIZE_GROW, 0.0f, 0.0f, 0.0f};
    layout.height = (NkUiSizing){NK_UI_SIZE_GROW, 0.0f, 0.0f, 0.0f};
    memset(&style, 0, sizeof(style));
    style.border_rgba = rgba;
    style.border_width = width;
    style.corner_radius = radius;
    style.transition = NK_UI_TRANSITION_BOX;
    style.transition_s = (float)NK_UI_MOTION_FAST;
    memset(&ring, 0, sizeof(ring));
    ring.expand = expand;
    ring.z = NK_UI_Z_RING;
    ring.passthrough = true;
    ring.clip_to_parent = true;
    ring.draw_id = id;
    if (nk_ui_open(ui, nk_ui_child_id((NkUiId)ui->ring_generation, part), &layout, &style,
                   &ring)) {
        nk_ui_end_container(ui);
    }
}

/* A part of the focus ring in whole device px, at least one. */
static float nk_ui_ring_px(float width, float density) {
    return fmaxf(floorf(width * density + 0.5f), 1.0f);
}

/* The focus ring sits outside the element: 3 px accent, 3 px gap, radius =
   element radius + 6. The theme's ground colour fills the gap and goes 1 px
   past the accent, so whatever lies under the ring, the accent only ever
   touches that dark edge (test_focus_ring_contrast). High contrast: a 4 px
   white ring between 2 px black keylines, so it reads on any colour. Each band
   is a Clay floating element on the focused control, the container open now. */
void nk_ui_focus_ring(NkUi *ui, NkUiId id, float corner_radius) {
    float radius;
    float density;
    /* Touch moves no focus a person would follow, so the ring waits for a key or a pad. */
    if (ui == NULL || !ui->frame_open || id == 0u || id != ui->focused ||
        ui->container_depth == 0u || ui->prefs.touch) {
        return;
    }
    radius = isfinite(corner_radius) && corner_radius > 0.0f ? corner_radius : 0.0f;
    density = ui->scale.density;
    /* A control that was not on screen in the last frame (a new page) gets a
       new ring, which Clay shows at once: it does not fly in from where the
       last page left it. */
    if (nk_ui_clay_appeared(ui->clay, id)) {
        ++ui->ring_generation;
    }
    /* Each part is a whole number of device px, which the painter counts from the control's own
       drawn edges (nk_ui_clay_ring_rect). The part next to the control then never goes over the
       control's own edge, as it did at 125 % (at 110 % in high contrast), and leaves no strip of
       the page beside it. In a small window every part keeps at least one px, so a control filled
       with the accent (a primary button) never joins the ring. */
    if (ui->prefs.high_contrast_focus) {
        const float white = nk_ui_ring_px(NK_UI_FOCUS_HC_RING_WIDTH, density);
        const float black = nk_ui_ring_px(NK_UI_FOCUS_HC_KEYLINE, density);
        /* It takes up the whole NK_UI_FOCUS_RING_OUTSET that a scroll shows round a control, so
           the sum is rounded down: a px more would be cut off. The inner line is what is left. */
        const float reach = floorf((NK_UI_FOCUS_HC_KEYLINE * 2.0f + NK_UI_FOCUS_HC_RING_WIDTH) *
                                   density + 0.01f);
        const float outer = fmaxf(reach, black + white + 1.0f) / density;
        const float keyline = black / density;
        nk_ui_ring_band(ui, id, 0xF0u, outer, outer, radius + outer, 0x000000FFu);
        nk_ui_ring_band(ui, id, 0xF1u, outer - keyline, NK_UI_FOCUS_HC_RING_WIDTH,
                        radius + outer - keyline, 0xFFFFFFFFu);
    } else {
        const float accent = nk_ui_ring_px(NK_UI_FOCUS_RING_WIDTH, density);
        const float dark = nk_ui_ring_px(NK_UI_FOCUS_RING_EDGE, density);
        const float reach = nk_ui_ring_px(NK_UI_FOCUS_RING_GAP + NK_UI_FOCUS_RING_WIDTH +
                                          NK_UI_FOCUS_RING_EDGE, density);
        const float outer = fmaxf(reach, dark + accent + 1.0f) / density;
        const float edge = dark / density;
        nk_ui_ring_band(ui, id, 0xF0u, outer, outer, radius + outer, ui->theme.surface);
        nk_ui_ring_band(ui, id, 0xF1u, outer - edge, NK_UI_FOCUS_RING_WIDTH, radius + outer - edge,
                        ui->theme.focus);
    }
}

void nk_ui_last_frame_unseen(NkUi *ui) {
    if (ui != NULL) ++ui->ring_generation; /* a new ring, which Clay shows at once */
}

const NkUiTheme *nk_ui_theme(const NkUi *ui) {
    return ui != NULL ? &ui->theme : nk_ui_theme_n1();
}

void nk_ui_set_theme(NkUi *ui, const NkUiTheme *theme) {
    if (ui == NULL) return;
    ui->theme = theme != NULL ? *theme : *nk_ui_theme_n1();
}

NkUiPromptStyle nk_ui_prompt_style(const NkUi *ui) {
    return ui != NULL ? ui->prefs.prompt_style : NK_UI_PROMPT_NEUTRAL;
}

bool nk_ui_touch_input(const NkUi *ui) {
    return ui != NULL && ui->prefs.touch;
}

float nk_ui_small_height(const NkUi *ui) {
    return nk_ui_touch_input(ui) ? NK_UI_CONTROL_HEIGHT : NK_UI_CONTROL_HEIGHT_SMALL;
}

void nk_ui_prompt_tap(NkUi *ui, NkUiPromptAction action) {
    NkUiEvent event;
    if (ui == NULL) return;
    if (action == NK_UI_PROMPT_ACT_BACK) {
        ui->tapped_back = true;
        return;
    }
    memset(&event, 0, sizeof(event));
    event.down = true;
    switch (action) {
    case NK_UI_PROMPT_ACT_OPTIONS: event.type = NK_UI_EV_OPTIONS; break;
    case NK_UI_PROMPT_ACT_DETAILS: event.type = NK_UI_EV_DETAILS; break;
    case NK_UI_PROMPT_ACT_TAB_PREV: event.type = NK_UI_EV_TAB; event.dir = NK_UI_DIR_LEFT; break;
    case NK_UI_PROMPT_ACT_TAB_NEXT: event.type = NK_UI_EV_TAB; event.dir = NK_UI_DIR_RIGHT; break;
    case NK_UI_PROMPT_ACT_MENU: event.type = NK_UI_EV_MENU; break;
    default: return; /* Confirm and Move are the tapped control itself */
    }
    if (ui->tap_count < sizeof(ui->taps) / sizeof(ui->taps[0])) {
        ui->taps[ui->tap_count++] = event;
    }
}

bool nk_ui_take_prompt_back(NkUi *ui) {
    bool tapped;
    if (ui == NULL) return false;
    tapped = ui->tapped_back;
    ui->tapped_back = false;
    return tapped;
}

static NkUiCustomSlot *nk_ui_custom_slot(NkUi *ui) {
    if (ui == NULL || !ui->frame_open) {
        if (ui != NULL) ui->frame_ok = false;
        return NULL;
    }
    if (ui->custom_count >= NK_UI_CUSTOM_SLOTS) {
        nk_ui_fail(ui, NK_UI_ERROR_CUSTOM_SLOTS, "CUSTOM_SLOTS_EXCEEDED",
                   "The frame drew more pictures, shapes and prompt glyphs than its "
                   "custom slots hold.");
        return NULL;
    }
    memset(&ui->custom[ui->custom_count], 0, sizeof(ui->custom[0]));
    return &ui->custom[ui->custom_count++];
}

void nk_ui_set_prompt_images(NkUi *ui, const NkUiPromptImages *images) {
    if (ui != NULL) {
        ui->prompt_images = images;
    }
}

/* The glyph image for a style, or NULL to draw the geometry. */
static const NkUiImage *nk_ui_prompt_image_for(const NkUi *ui, NkUiPromptStyle style,
                                               NkUiPromptAction action) {
    const NkUiImage *image;
    if (ui->prompt_images == NULL || (unsigned)style >= (unsigned)NK_UI_PROMPT_STYLE_COUNT ||
        (unsigned)action >= (unsigned)NK_UI_PROMPT_ACT_COUNT) {
        return NULL;
    }
    image = &ui->prompt_images->image[style][action];
    return image->rgba_pm != NULL && image->width > 0u && image->height > 0u ? image : NULL;
}

/* How wide a glyph `height` px tall is drawn: its image at its own aspect, or
   the project-drawn form for its label. */
static float nk_ui_prompt_glyph_width(const NkUiImage *image, NkUiPromptStyle style,
                                      NkUiPromptAction action, const char *label, float height) {
    return image != NULL
        ? (float)(int)(height * (float)image->width / (float)image->height + 0.5f)
        : nk_ui_prompt_label_width(style, action, label, height);
}

float nk_ui_prompt_glyph_size(const NkUi *ui, NkUiPromptAction action, float height) {
    NkUiPromptStyle style;
    if (ui == NULL || !isfinite(height) || height <= 0.0f) {
        return 0.0f;
    }
    style = ui->prefs.prompt_style;
    if ((unsigned)style >= (unsigned)NK_UI_PROMPT_STYLE_COUNT) {
        return 0.0f;
    }
    action = nk_ui_prompt_face(style, action, ui->prefs.confirm_east);
    return nk_ui_prompt_glyph_width(nk_ui_prompt_image_for(ui, style, action), style, action,
                                    NULL, height);
}

bool nk_ui_prompt_glyph(NkUi *ui, NkUiId id, NkUiPromptAction action, float height) {
    return ui != NULL &&
           nk_ui_prompt_glyph_in(ui, id, ui->prefs.prompt_style,
                                 nk_ui_prompt_face(ui->prefs.prompt_style, action,
                                                   ui->prefs.confirm_east),
                                 NULL, height);
}

bool nk_ui_prompt_glyph_in(NkUi *ui, NkUiId id, NkUiPromptStyle style, NkUiPromptAction action,
                           const char *label, float height) {
    NkUiCustomSlot *slot;
    NkUiLayout layout;
    const NkUiImage *image = NULL;
    float width;
    if (ui == NULL || !isfinite(height) || height <= 0.0f ||
        (unsigned)style >= (unsigned)NK_UI_PROMPT_STYLE_COUNT ||
        (unsigned)action >= (unsigned)NK_UI_PROMPT_ACT_COUNT) {
        return false;
    }
    if (label != NULL) {
        /* The legend lives in frame storage until the glyph is painted. */
        label = nk_ui_frame_text(ui, label);
    } else {
        image = nk_ui_prompt_image_for(ui, style, action);
    }
    width = nk_ui_prompt_glyph_width(image, style, action, label, height);
    slot = nk_ui_custom_slot(ui);
    if (slot == NULL) {
        return false;
    }
    slot->kind = NK_UI_CUSTOM_SLOT_PROMPT;
    slot->prompt.style = style;
    slot->prompt.action = action;
    slot->prompt.label = label;
    slot->prompt.fg_rgba = ui->theme.paper;
    slot->prompt.dim_rgba = ui->theme.placeholder;
    slot->prompt.face_rgba = ui->theme.surface_high;
    slot->prompt.font = NK_UI_FONT_MONO_MEDIUM;
    slot->prompt.image = image;
    memset(&layout, 0, sizeof(layout));
    layout.width = (NkUiSizing){NK_UI_SIZE_FIXED, width, 0.0f, 0.0f};
    layout.height = (NkUiSizing){NK_UI_SIZE_FIXED, height, 0.0f, 0.0f};
    if (!nk_ui_clay_open_element(ui->clay, id, &layout, NULL, slot)) {
        ui->frame_ok = false;
        return false;
    }
    nk_ui_clay_close_container(ui->clay);
    return true;
}

/* Round the track once. Insetting a second Clay box can move just one
   edge a pixel at fractional density, and a Clay border is in logical units. */
#define NK_UI_TOGGLE_HEIGHT 26.0f
#define NK_UI_TOGGLE_KNOB 20.0f

void nk_ui_toggle_subject(NkUi *ui, NkUiId id, uint32_t subject) {
    if (ui == NULL) return;
    ui->toggle_subject_id = id;
    ui->toggle_subject = subject;
}

/* Where a switch's knob is at now_s, from 0 (Off) to 1 (On), with Clay's ease-out. */
static float nk_ui_toggle_slide_at(const NkUiToggleSlide *slide, double now_s) {
    const float end = slide->on ? 1.0f : 0.0f;
    const double t = (now_s - slide->start_s) / NK_UI_MOTION_FAST;
    double rest;
    if (!slide->sliding || !(t < 1.0)) return end;
    rest = t > 0.0 ? 1.0 - t : 1.0;
    return slide->from + (end - slide->from) * (float)(1.0 - rest * rest * rest);
}

/* Where switch `id`'s knob is drawn this frame. A switch that changes state while on screen
   slides to its new end over NK_UI_MOTION_FAST, from where its knob is (it may be in mid-slide);
   one that first appears, one that stands for something else than in the last frame
   (nk_ui_toggle_subject), and any under Reduce motion, is drawn at its end at once. */
static float nk_ui_toggle_position(NkUi *ui, NkUiId id, bool on) {
    const uint32_t subject = ui->toggle_subject_id == id ? ui->toggle_subject : 0u;
    NkUiToggleSlide *slide = NULL;
    size_t i;
    for (i = 0u; i < ui->toggle_slide_count; ++i) {
        if (ui->toggle_slides[i].id == id) {
            slide = &ui->toggle_slides[i];
            break;
        }
    }
    if (slide == NULL) {
        if (ui->toggle_slide_count == NK_UI_TOGGLE_SLIDES) {
            return on ? 1.0f : 0.0f;
        }
        slide = &ui->toggle_slides[ui->toggle_slide_count++];
        slide->id = id;
        slide->subject = subject;
        slide->on = on;
        slide->sliding = false;
    } else if (slide->subject != subject) {
        slide->subject = subject;
        slide->on = on;
        slide->sliding = false;
    } else if (slide->on != on) {
        slide->from = nk_ui_toggle_slide_at(slide, ui->now_s);
        slide->on = on;
        slide->start_s = ui->now_s;
        slide->sliding = true;
    }
    slide->seen = true;
    if (ui->prefs.reduce_motion || !((ui->now_s - slide->start_s) / NK_UI_MOTION_FAST < 1.0)) {
        slide->sliding = false;
    }
    if (slide->sliding) ui->toggle_sliding = true;
    return nk_ui_toggle_slide_at(slide, ui->now_s);
}

void nk_ui_toggle_content(NkUi *ui, NkUiId id, const char *label, bool on, bool disabled) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout group = {0};
    NkUiLayout track = {0};
    NkUiCustomSlot *slot = nk_ui_custom_slot(ui);
    if (slot == NULL) return;
    slot->kind = NK_UI_CUSTOM_SLOT_TOGGLE;
    slot->toggle_on = on;
    slot->toggle_disabled = disabled;
    slot->toggle_held = !disabled && nk_ui_pressed(ui, id);
    slot->toggle_pos = nk_ui_toggle_position(ui, id, on);
    group.direction = NK_UI_LAYOUT_ROW;
    group.width.kind = group.height.kind = NK_UI_SIZE_FIT;
    group.align_y = NK_UI_ALIGN_CENTER;
    group.gap = NK_UI_SPACE_2;
    track.width = (NkUiSizing){NK_UI_SIZE_FIXED, NK_UI_TOGGLE_WIDTH, 0.0f, 0.0f};
    track.height = (NkUiSizing){NK_UI_SIZE_FIXED, NK_UI_TOGGLE_HEIGHT, 0.0f, 0.0f};
    nk_ui_access_switch(ui, id, on);
    if (label != NULL) nk_ui_access_set(ui, id, label);
    if (!nk_ui_begin_container(ui, nk_ui_child_id(id, 6u), &group, NULL)) return;
    /* ON or OFF alone is the switch's state, which a screen reader is told as such. */
    ui->access_quiet = label == NULL;
    nk_ui_text_role(ui, id, label ? label
                                  : on ? NK_UI_STR(OVERLAY_SETTINGS_TOGGLE_ON)
                                       : NK_UI_STR(OVERLAY_SETTINGS_TOGGLE_OFF),
                    NK_UI_TYPE_LABEL_S, disabled ? theme->dim : on ? theme->paper : theme->muted);
    ui->access_quiet = false;
    if (nk_ui_clay_open_element(ui->clay, nk_ui_child_id(id, 4u), &track, NULL, slot)) {
        nk_ui_clay_close_container(ui->clay);
    } else {
        ui->frame_ok = false;
    }
    nk_ui_end_container(ui);
}

/* Each channel of a and b mixed: t 0 is a, 1 is b. */
static uint32_t nk_ui_mix_rgba(uint32_t a, uint32_t b, float t) {
    uint32_t out = 0u;
    int shift;
    if (!(t > 0.0f)) return a;
    if (!(t < 1.0f)) return b;
    for (shift = 0; shift < 32; shift += 8) {
        float ca = (float)((a >> shift) & 0xFFu);
        float cb = (float)((b >> shift) & 0xFFu);
        uint32_t c = (uint32_t)lroundf(ca + (cb - ca) * t);
        out |= (c > 255u ? 255u : c) << shift;
    }
    return out;
}

/* A held switch answers as a held primary button does: an ON track takes the pressed accent,
   and an OFF track's edge lights up in the knob's tone, until the release changes it. */
static bool nk_ui_paint_toggle(NkUi *ui, NkUiId id, NkUiRect rect, float density,
                               bool disabled, bool held, float pos) {
    const NkUiTheme *theme = &ui->theme;
    const int w = nk_ui_round_edge(NK_UI_TOGGLE_WIDTH, density);
    const int h = nk_ui_round_edge(NK_UI_TOGGLE_HEIGHT, density);
    const int d = nk_ui_round_edge(NK_UI_TOGGLE_KNOB, density);
    const int pad = (h - d) / 2;
    NkUiRect track = {(float)nk_ui_round_edge(rect.x, density),
                      (float)nk_ui_round_edge(rect.y, density), (float)w, (float)h};
    /* pos slides the knob between its two ends (nk_ui_toggle_position), and the track's, its
       edge's and the knob's colours follow it; at either end they are that state's own, and
       an ON track has no edge. */
    const float travel = (float)(w - 2 * pad - d);
    NkUiRect knob = {track.x + (float)pad + roundf(travel * pos), track.y + pad, (float)d, (float)d};
    uint32_t fill_on = held ? theme->accent_pressed : theme->accent_dark;
    uint32_t fill = disabled ? theme->line_strong
                             : nk_ui_mix_rgba(theme->line_strong, fill_on, pos);
    uint32_t dot = disabled ? theme->dim : nk_ui_mix_rgba(theme->muted, theme->ink, pos);
    if (!nk_ui_draw_add_rect(&ui->draw, track, 1.0f, NK_UI_RADIUS_PILL, fill, id)) return false;
    if (pos < 1.0f || disabled) {
        float radii[4] = {NK_UI_RADIUS_PILL, NK_UI_RADIUS_PILL, NK_UI_RADIUS_PILL, NK_UI_RADIUS_PILL};
        uint32_t edge = disabled ? theme->selected_neutral_edge_dimmed
                        : nk_ui_mix_rgba(held ? theme->muted : theme->selected_neutral_edge,
                                         fill, pos);
        if (!nk_ui_draw_add_border_corners(&ui->draw, track, 1.0f, NK_UI_BORDER_HAIRLINE,
                                            radii, edge, id)) return false;
    }
    return nk_ui_draw_add_rect(&ui->draw, knob, 1.0f, NK_UI_RADIUS_PILL, dot, nk_ui_child_id(id, 1u));
}

bool nk_ui_shapes(NkUi *ui, NkUiId id, NkUiSizing width, NkUiSizing height,
                  const NkUiShapeArt *art) {
    NkUiCustomSlot *slot;
    NkUiLayout layout;
    if (ui == NULL || art == NULL || art->shapes == NULL || art->count == 0u ||
        !(art->view_w > 0.0f) || !(art->view_h > 0.0f)) {
        return false;
    }
    slot = nk_ui_custom_slot(ui);
    if (slot == NULL) {
        return false;
    }
    slot->kind = NK_UI_CUSTOM_SLOT_SHAPES;
    slot->art = *art;
    memset(&layout, 0, sizeof(layout));
    layout.width = width;
    layout.height = height;
    if (!nk_ui_clay_open_element(ui->clay, id, &layout, NULL, slot)) {
        ui->frame_ok = false;
        return false;
    }
    nk_ui_clay_close_container(ui->clay);
    return true;
}

void nk_ui_symbol(NkUi *ui, NkUiId id, const NkUiShapeArt *art, float size, uint32_t rgba) {
    NkUiSizing side = {NK_UI_SIZE_FIXED, size, 0, 0};
    if (nk_ui_shapes(ui, id, side, side, art))
        ui->custom[ui->custom_count - 1].symbol_color = rgba;
}

/* How far picture `id` has faded in. Art that reaches a container already on
   screen in the last frame (a disc's picture read after its card was drawn)
   or that changes in place eases in over NK_UI_MOTION_SLOW; art that comes
   with its container, a new page's, is there at once, and so is any under
   Reduce motion. */
static float nk_ui_art_alpha(NkUi *ui, NkUiId id, const NkUiImageArt *art) {
    NkUiArtFade *fade = NULL;
    double t;
    size_t i;
    for (i = 0u; i < ui->art_fade_count; ++i) {
        if (ui->art_fades[i].id == id) {
            fade = &ui->art_fades[i];
            break;
        }
    }
    if (fade == NULL) {
        if (ui->art_fade_count == NK_UI_ART_FADES) {
            return 1.0f;
        }
        fade = &ui->art_fades[ui->art_fade_count++];
        memset(fade, 0, sizeof(*fade));
        fade->id = id;
        fade->cover = art->cover;
        fade->contain = art->contain;
        fade->fading = ui->container_depth > 0u &&
                       !nk_ui_clay_appeared(ui->clay, ui->container_ids[ui->container_depth - 1u]);
        fade->start_s = ui->now_s;
    } else if (fade->cover != art->cover || fade->contain != art->contain) {
        fade->cover = art->cover;
        fade->contain = art->contain;
        fade->fading = true;
        fade->start_s = ui->now_s;
    }
    fade->seen = true;
    if (!fade->fading || ui->prefs.reduce_motion) {
        return 1.0f;
    }
    t = (ui->now_s - fade->start_s) / NK_UI_MOTION_SLOW;
    if (!(t < 1.0)) {
        fade->fading = false;
        return 1.0f;
    }
    ui->art_fading = true;
    t = t > 0.0 ? 1.0 - t : 1.0;
    /* Clay's ease-out, as the other transitions use. */
    return (float)(1.0 - t * t * t);
}

bool nk_ui_image_art(NkUi *ui, NkUiId id, NkUiSizing width, NkUiSizing height,
                     const NkUiImageArt *art) {
    NkUiCustomSlot *slot;
    NkUiLayout layout;
    if (ui == NULL || art == NULL || (art->cover == NULL && art->contain == NULL)) {
        return false;
    }
    slot = nk_ui_custom_slot(ui);
    if (slot == NULL) {
        return false;
    }
    slot->kind = NK_UI_CUSTOM_SLOT_IMAGE;
    slot->grey = NULL;
    slot->image = *art;
    slot->image_alpha = nk_ui_art_alpha(ui, id, art);
    memset(&layout, 0, sizeof(layout));
    layout.width = width;
    layout.height = height;
    if (!nk_ui_clay_open_element(ui->clay, id, &layout, NULL, slot)) {
        ui->frame_ok = false;
        return false;
    }
    nk_ui_clay_close_container(ui->clay);
    return true;
}

bool nk_ui_high_contrast(const NkUi *ui) {
    return ui != NULL && ui->prefs.high_contrast_focus;
}

bool nk_ui_disc_icon(NkUi *ui, NkUiId id, float width, float height,
                     const NkUiImage *icon, const NkUiImage *grey, int percent) {
    NkUiImageArt image = {NULL, icon, 1};
    NkUiSizing w = {NK_UI_SIZE_FIXED, width, 0, 0};
    NkUiSizing h = {NK_UI_SIZE_FIXED, height, 0, 0};
    if (!nk_ui_image_art(ui, id, w, h, &image)) return false;
    NkUiCustomSlot *slot = &ui->custom[ui->custom_count - 1u];
    slot->grey = grey;
    slot->reveal = percent < 0 ? 0 : percent > 100 ? 100 : percent;
    return true;
}

static bool nk_ui_image_usable(const NkUiImage *image) {
    return image != NULL && image->rgba_pm != NULL && image->width > 0u && image->height > 0u;
}

/* The image scaled to fill (cover) or fit inside (contain) a w x h box,
   centred on (cx, cy); device pixels, rounded to whole pixels. */
static NkUiPixelRect nk_ui_image_fit(const NkUiImage *image, float cx, float cy, float w,
                                     float h, bool cover) {
    NkUiPixelRect px;
    float scale_x = w / (float)image->width;
    float scale_y = h / (float)image->height;
    float scale = cover ? (scale_x > scale_y ? scale_x : scale_y)
                        : (scale_x < scale_y ? scale_x : scale_y);
    float drawn_w = (float)image->width * scale;
    float drawn_h = (float)image->height * scale;
    px.x0 = (int)floorf(cx - drawn_w * 0.5f + 0.5f);
    px.y0 = (int)floorf(cy - drawn_h * 0.5f + 0.5f);
    px.x1 = px.x0 + (int)floorf(drawn_w + 0.5f);
    px.y1 = px.y0 + (int)floorf(drawn_h + 0.5f);
    return px;
}

/* Cover: the picture fills the element, cropped by a scissor. Contain: the
   icon fits inside contain_scale of the element, centred. */
static bool nk_ui_paint_image(NkUiDrawBuffer *draw, const NkUiImageArt *art, float alpha,
                              NkUiRect rect, float density, uint32_t id) {
    NkUiPixelRect box = nk_ui_round_rect(rect, density);
    /* White at the fade's alpha: the backends draw an image tinted by it. */
    uint32_t tint = 0xFFFFFF00u | (uint32_t)(alpha * 255.0f + 0.5f);
    float cx = (float)(box.x0 + box.x1) * 0.5f;
    float cy = (float)(box.y0 + box.y1) * 0.5f;
    float box_w = (float)(box.x1 - box.x0);
    float box_h = (float)(box.y1 - box.y0);
    if (box_w <= 0.0f || box_h <= 0.0f) {
        return true;
    }
    if (nk_ui_image_usable(art->cover)) {
        if (!nk_ui_draw_add_scissor(draw, true, box, id) ||
            !nk_ui_draw_add_image(draw, art->cover,
                                  nk_ui_image_fit(art->cover, cx, cy, box_w, box_h, true),
                                  tint, id) ||
            !nk_ui_draw_add_scissor(draw, false, box, id)) {
            return false;
        }
    }
    if (nk_ui_image_usable(art->contain)) {
        float scale = art->contain_scale > 0.0f && art->contain_scale <= 1.0f
            ? art->contain_scale : 1.0f;
        if (!nk_ui_draw_add_image(draw, art->contain,
                                  nk_ui_image_fit(art->contain, cx, cy, box_w * scale,
                                                  box_h * scale, false),
                                  tint, id)) {
            return false;
        }
    }
    return true;
}

/* The last two pictures stay: a page glides over the one before it. */
static const NkUiImage *nk_ui_scene_image(NkUi *ui, const NkUiImage *source, uint32_t paper,
                                          float aspect, NkUiSceneShade shade, float from) {
    for (unsigned i = 0; i < 2; ++i) {
        const NkUiSceneSlot *slot = &ui->scenes[i];
        if (slot->source == source->serial && slot->paper == paper && slot->aspect == aspect &&
            slot->shade == shade && slot->from == from) {
            ui->scene_last = i;
            return &slot->image;
        }
    }
    NkUiImage image;
    if (!nk_ui_image_scene(source, paper, aspect, shade, from, &image)) return NULL;
    ui->scene_last ^= 1u;
    NkUiSceneSlot *slot = &ui->scenes[ui->scene_last];
    nk_ui_image_free(&slot->image);
    *slot = (NkUiSceneSlot){image, source->serial, paper, aspect, from, shade};
    return &slot->image;
}

static void nk_ui_background_end(NkUi *ui, bool ok) {
    if (!ok) nk_ui_fail(ui, NK_UI_ERROR_DRAW, "DRAW_COMMAND_FAILED",
                        "The draw list refused the page background.");
}

void nk_ui_page_scene(NkUi *ui, NkUiId id, NkUiRect view, NkUiRect art, uint32_t paper,
                      const NkUiImage *scene, NkUiSceneShade shade) {
    if (!ui || ui->host != NK_UI_HOST_LAUNCHER || !ui->frame_open || nk_ui_high_contrast(ui) ||
        !nk_ui_image_usable(scene) || !(art.w > 0) || !(art.h > 0) || !(view.w > 0)) return;
    float d = ui->scale.density;
    float from = shade == NK_UI_SCENE_SIDE ? (art.x - view.x) / view.w : 0;
    const NkUiImage *image = nk_ui_scene_image(ui, scene, paper, art.w / art.h, shade, from);
    if (!image) return;
    NkUiPixelRect clip = nk_ui_round_rect(view, d);
    nk_ui_background_end(ui, nk_ui_draw_add_scissor(&ui->draw, true, clip, id) &&
        nk_ui_draw_add_image(&ui->draw, image, nk_ui_round_rect(art, d), 0xFFFFFFFFu, id) &&
        nk_ui_draw_add_scissor(&ui->draw, false, clip, id));
}

void nk_ui_page_background(NkUi *ui, NkUiId id, NkUiRect rect, uint32_t paper,
                           const NkUiImage *scene, bool shelf) {
    if (!ui || ui->host != NK_UI_HOST_LAUNCHER || !ui->frame_open) return;
    float d = ui->scale.density;
    if (shelf && !nk_ui_high_contrast(ui)) {
        const NkUiImage *wave = nk_ui_shelf_wave(rect.w < .96f * rect.h);
        nk_ui_background_end(ui, nk_ui_draw_add_image(&ui->draw, wave, nk_ui_round_rect(rect, d),
                                                      0xFFFFFFFFu, id));
        return;
    }
    nk_ui_background_end(ui, nk_ui_draw_add_rect(&ui->draw, rect, d, 0, paper, id));
    float width = fmaxf(.58f * rect.w, fminf(.92f * rect.w, rect.h * 480 / 272));
    nk_ui_page_scene(ui, id, rect, (NkUiRect){rect.x + rect.w - width, rect.y, width, rect.h},
                     paper, scene, NK_UI_SCENE_SIDE);
}

/* Fits the art's view box inside rect ("contain", centred) and draws its shapes
   in order. */
static bool nk_ui_paint_shapes(NkUiDrawBuffer *draw, const NkUiShapeArt *art, uint32_t color,
                               NkUiRect rect, float density, uint32_t id) {
    float scale;
    float origin_x;
    float origin_y;
    size_t i;
    if (rect.w <= 0.0f || rect.h <= 0.0f) {
        return true;
    }
    scale = rect.w / art->view_w < rect.h / art->view_h
        ? rect.w / art->view_w : rect.h / art->view_h;
    origin_x = rect.x + (rect.w - art->view_w * scale) * 0.5f - art->view_x * scale;
    origin_y = rect.y + (rect.h - art->view_h * scale) * 0.5f - art->view_y * scale;
    for (i = 0; i < art->count; ++i) {
        const NkUiShape *shape = &art->shapes[i];
        if (shape->kind == NK_UI_SHAPE_RECT) {
            NkUiRect r = {origin_x + shape->v[0] * scale, origin_y + shape->v[1] * scale,
                          shape->v[2] * scale, shape->v[3] * scale};
            if (!nk_ui_draw_add_rect(draw, r, density, shape->radius * scale,
                                     color ? color : shape->rgba, id)) {
                return false;
            }
        } else if (shape->kind == NK_UI_SHAPE_RING) {
            float r = shape->v[2] * scale;
            float radii[4] = {r, r, r, r};
            NkUiRect circle = {origin_x + shape->v[0]*scale - r,
                               origin_y + shape->v[1]*scale - r, 2*r, 2*r};
            if (!nk_ui_draw_add_border_corners(draw, circle, density, shape->v[3]*scale,
                                                radii, color ? color : shape->rgba, id))
                return false;
        } else if (shape->kind == NK_UI_SHAPE_CIRCLE) {
            float xy[64];
            unsigned k;
            float cx = (origin_x + shape->v[0] * scale) * density;
            float cy = (origin_y + shape->v[1] * scale) * density;
            float radius = shape->v[2] * scale * density;
            for (k = 0; k < 32u; ++k) {
                float angle = (float)k * 0.19634954084936207f; /* 2 pi / 32 */
                xy[k * 2u] = cx + radius * cosf(angle);
                xy[k * 2u + 1u] = cy + radius * sinf(angle);
            }
            if (!nk_ui_draw_add_convex(draw, xy, 32u, color ? color : shape->rgba, id)) {
                return false;
            }
        } else if (shape->kind == NK_UI_SHAPE_POLY && shape->count >= 3u &&
                   shape->count <= NK_UI_SHAPE_MAX_POINTS) {
            float xy[NK_UI_SHAPE_MAX_POINTS * 2u];
            unsigned k;
            for (k = 0; k < shape->count; ++k) {
                xy[k * 2u] = (origin_x + shape->v[k * 2u] * scale) * density;
                xy[k * 2u + 1u] = (origin_y + shape->v[k * 2u + 1u] * scale) * density;
            }
            if (!nk_ui_draw_add_convex(draw, xy, shape->count, color ? color : shape->rgba, id)) {
                return false;
            }
        }
    }
    return true;
}

static bool nk_ui_paint_custom(void *user, void *data, NkUiRect rect, float density,
                               uint32_t element_id) {
    NkUi *ui = (NkUi *)user;
    const NkUiCustomSlot *slot = (const NkUiCustomSlot *)data;
    if (ui == NULL || slot == NULL) {
        return true;
    }
    if (slot->kind == NK_UI_CUSTOM_SLOT_TOGGLE) {
        return nk_ui_paint_toggle(ui, element_id, rect, density, slot->toggle_disabled,
                                  slot->toggle_held, slot->toggle_disabled
                                      ? (slot->toggle_on ? 1.0f : 0.0f) : slot->toggle_pos);
    }
    if (slot->kind == NK_UI_CUSTOM_SLOT_PROMPT) {
        return nk_ui_prompt_draw(&ui->draw, &slot->prompt, rect, density, element_id);
    }
    if (slot->kind == NK_UI_CUSTOM_SLOT_SHAPES) {
        return nk_ui_paint_shapes(&ui->draw, &slot->art, slot->symbol_color, rect, density, element_id);
    }
    if (slot->kind == NK_UI_CUSTOM_SLOT_IMAGE) {
        if (slot->grey && slot->reveal < 100) {
            NkUiImageArt grey = {NULL, slot->grey, 1};
            NkUiPixelRect clip = nk_ui_round_rect(rect, density);
            clip.y0 = clip.y1 - (clip.y1 - clip.y0) * slot->reveal / 100;
            if (!nk_ui_paint_image(&ui->draw, &grey, slot->image_alpha, rect, density,
                                   element_id)) return false;
            if (clip.y0 >= clip.y1) return true;
            return nk_ui_draw_add_scissor(&ui->draw, true, clip, element_id) &&
                   nk_ui_paint_image(&ui->draw, &slot->image, slot->image_alpha,
                                     rect, density, element_id) &&
                   nk_ui_draw_add_scissor(&ui->draw, false, clip, element_id);
        }
        return nk_ui_paint_image(&ui->draw, &slot->image, slot->image_alpha, rect, density,
                                 element_id);
    }
    return true;
}

/* The waves' own clock: the frame time less the time they rested, held while they rest. */
static double nk_ui_waves_clock(const NkUi *ui) {
    double at = ui->now_s;
    if (ui->waves_clock_started && at - ui->waves_input_s > NK_UI_WAVES_REST_S) {
        at = ui->waves_input_s + NK_UI_WAVES_REST_S;
    }
    return at - ui->waves_rested_s;
}

static bool nk_ui_waves_resting(const NkUi *ui) {
    return ui->waves_clock_started && ui->now_s - ui->waves_input_s >= NK_UI_WAVES_REST_S;
}

void nk_ui_pages(NkUi *ui, bool change, NkUiPage out, NkUiPage in, NkUiRect mark_from,
                 float glide, float level) {
    if (change) {
        /* A choice can interrupt the glide into Welcome. Continue from the last picture. */
        ui->mark_from = ui->blending && ui->incoming.mark ? ui->mark_now : mark_from;
    }
    ui->blending = !ui->prefs.reduce_motion && (glide < 1 || in.x || in.y || in.alpha < 1);
    if (change && ui->blending) {
        NkUiDrawBuffer swap = ui->previous;
        ui->previous = ui->draw;
        ui->draw = swap;
    }
    ui->incoming = ui->blending ? in : (NkUiPage){0};
    ui->outgoing = out;
    ui->glide = glide;
    ui->wave_level = level;
}

bool nk_ui_waves_element(NkUi *ui, NkUiId id, NkUiRect rect, unsigned tint_index) {
    NkUiPixelRect bounds;
    if (ui == NULL || !ui->frame_open) {
        return false;
    }
    if (ui->host == NK_UI_HOST_OVERLAY) {
        return false;
    }
    if (!isfinite(rect.x) || !isfinite(rect.y) || !isfinite(rect.w) ||
        !isfinite(rect.h) || rect.w <= 0.0f || rect.h <= 0.0f) {
        return false;
    }
    if (!ui->wave_palette_ok || ui->wave_palette_tint != tint_index) {
        ui->wave_palette_ok = nk_ui_waves_palette(tint_index, &ui->wave_palette);
        ui->wave_palette_tint = tint_index;
        if (!ui->wave_palette_ok) {
            return false;
        }
    }
    bounds = nk_ui_round_rect(rect, ui->scale.density);
    if (bounds.x1 <= bounds.x0 || bounds.y1 <= bounds.y0) {
        return false;
    }
    ui->waves.active = true;
    ui->waves.rect = rect;
    ui->waves.id = id;
    /* The waves step at 30 Hz (NK_UI_MOTION_WAVE_FRAME), so a backend can keep
       the last frame for every UI redraw in between. */
    nk_ui_waves_command(ui->prefs.reduce_motion ? NK_UI_STILL_TIME_S :
                            floor(nk_ui_waves_clock(ui) / NK_UI_MOTION_WAVE_FRAME) *
                                NK_UI_MOTION_WAVE_FRAME,
                        (float)(bounds.x1 - bounds.x0), (float)(bounds.y1 - bounds.y0),
                        &ui->wave_palette, &ui->waves.command);
    ui->waves.command.level = ui->wave_level;
    ui->waves.command.cap += ui->wave_level * (ui->wave_palette.welcome_cap - ui->wave_palette.cap);
    return true;
}

/* The time a transition or fade advances by this frame: the time since the last
   frame, but only one display frame of it when nothing was moving then (that time
   was idle, waiting for input). */
static double nk_ui_transition_delta(const NkUi *ui) {
    return !ui->transitioning && ui->frame_delta_s > NK_UI_MOTION_FRAME
        ? NK_UI_MOTION_FRAME : ui->frame_delta_s;
}

bool nk_ui_backdrop(NkUi *ui, NkUiId id, NkUiRect rect, const NkUiImage *picture, bool shown) {
    float step;
    if (ui == NULL || !ui->frame_open || ui->host == NK_UI_HOST_OVERLAY) {
        return false;
    }
    if (!isfinite(rect.x) || !isfinite(rect.y) || !isfinite(rect.w) || !isfinite(rect.h) ||
        rect.w <= 0.0f || rect.h <= 0.0f || !nk_ui_image_usable(picture) ||
        ui->prefs.reduce_motion) {
        return false;
    }
    if (ui->backdrop.picture == NULL || picture->serial != ui->backdrop.serial) {
        ui->backdrop.fade = 0.0f;   /* a new picture starts from nothing */
    }
    ui->backdrop.id = id;
    ui->backdrop.picture = picture;
    ui->backdrop.serial = picture->serial;
    ui->backdrop.rect = rect;
    ui->backdrop.shown = shown;
    ui->backdrop.asked = true;
    /* As a transition does: one starting now is given one display frame of the idle
       time before it, not the whole wait for input. */
    step = (float)(nk_ui_transition_delta(ui) / NK_UI_MOTION_SLOW);
    if (!(step > 0.0f)) step = 0.0f;
    ui->backdrop.fade += shown ? step : -step;
    if (ui->backdrop.fade < 0.0f) ui->backdrop.fade = 0.0f;
    if (ui->backdrop.fade > 1.0f) ui->backdrop.fade = 1.0f;
    /* Still fading: the host draws the next frame soon (nk_ui_in_motion). */
    if (shown ? ui->backdrop.fade < 1.0f : ui->backdrop.fade > 0.0f) ui->art_fading = true;
    return ui->backdrop.fade > 0.0f || shown;
}

/* The backdrop under its scrim, eased with Clay's ease-out as the other fades are. */
static bool nk_ui_paint_backdrop(NkUi *ui) {
    float t = 1.0f - ui->backdrop.fade;
    float eased = 1.0f - t * t * t;
    float scrim;
    NkUiImageArt art;
    if (!ui->backdrop.scrim_ok || ui->backdrop.scrim_eased != eased) {
        ui->backdrop.scrim = nk_ui_backdrop_scrim(eased);
        ui->backdrop.scrim_eased = eased;
        ui->backdrop.scrim_ok = true;
    }
    scrim = ui->backdrop.scrim;
    memset(&art, 0, sizeof(art));
    art.cover = ui->backdrop.picture;
    return nk_ui_paint_image(&ui->draw, &art, eased, ui->backdrop.rect, ui->scale.density,
                             ui->backdrop.id) &&
           nk_ui_draw_add_rect(&ui->draw, ui->backdrop.rect, ui->scale.density, 0.0f,
                               (ui->theme.surface & 0xFFFFFF00u) |
                                   (uint32_t)(scrim * 255.0f + 0.999f),
                               ui->backdrop.id);
}

/* Draws a thin display-only scroll bar at the right edge of a scrolling
   container that opted in (`layout.scroll_bar = true`), right before its
   scissor closes so it overlays its own content without affecting layout,
   focus, pointer input or modal z-order. Hidden when the content fits. */
static bool nk_ui_paint_scrollbar(void *user, NkUiId id, NkUiRect viewport, float density) {
    NkUi *ui = (NkUi *)user;
    NkUiScrollState state;
    bool enabled = false;
    const float bar_w = 4.0f;
    const float inset_x = 4.0f;
    float inset_y = NK_UI_SPACE_2;
    float bar_x;
    float track_y;
    float track_h;
    float content;
    float thumb_h;
    float fraction;
    float thumb_y;
    NkUiRect track_rect;
    NkUiRect thumb_rect;
    if (ui == NULL || id == 0u) {
        return true;
    }
    for (size_t i = 0u; i < ui->scroll_count; ++i) {
        if (ui->scroll_ids[i] == id) {
            enabled = ui->scroll_bars[i];
            break;
        }
    }
    if (!enabled) {
        return true;
    }
    if (!nk_ui_clay_scroll_state(ui->clay, id, &state) || state.max_offset <= 0.5f ||
        state.viewport <= 1.0f || viewport.w < bar_w + 2.0f || viewport.h <= 1.0f) {
        return true;
    }
    if (viewport.h <= 2.0f * inset_y + 4.0f) {
        inset_y = 0.0f;
    }
    bar_x = viewport.x + viewport.w - inset_x - bar_w;
    if (bar_x < viewport.x) {
        bar_x = viewport.x;
    }
    track_y = viewport.y + inset_y;
    track_h = viewport.h - 2.0f * inset_y;
    content = state.max_offset + state.viewport;
    thumb_h = track_h * (state.viewport / content);
    if (thumb_h < 24.0f) {
        thumb_h = 24.0f;
    }
    if (thumb_h > track_h) {
        thumb_h = track_h;
    }
    fraction = state.offset / state.max_offset;
    if (fraction < 0.0f) {
        fraction = 0.0f;
    }
    if (fraction > 1.0f) {
        fraction = 1.0f;
    }
    thumb_y = track_y + (track_h - thumb_h) * fraction;
    track_rect = (NkUiRect){bar_x, track_y, bar_w, track_h};
    thumb_rect = (NkUiRect){bar_x, thumb_y, bar_w, thumb_h};
    if (!nk_ui_draw_add_rect(&ui->draw, track_rect, density, 2.0f, ui->theme.line,
                             nk_ui_child_id(id, NK_UI_SCROLLBAR_TRACK_PART))) {
        return false;
    }
    /* The neutral edge, not dim: it reads at 3:1 on the line track as well as on the page in
       every launcher theme (#5006); in N1 the two are the same colour. */
    return nk_ui_draw_add_rect(&ui->draw, thumb_rect, density, 2.0f,
                               ui->theme.selected_neutral_edge,
                               nk_ui_child_id(id, NK_UI_SCROLLBAR_THUMB_PART));
}

/* Gives control id the focus and scrolls it into view: at once, or at the release while a
   control is held down (nk_ui_focus_hold). False when this frame has not declared id yet. */
static bool nk_ui_focus_give(NkUi *ui, NkUiId id) {
    if (ui->focus_still) return nk_ui_focus_set_still(ui->focus_graph, id);
    return ui->pointer_press_id != 0u ? nk_ui_focus_hold(ui->focus_graph, id)
                                      : nk_ui_focus_set(ui->focus_graph, id);
}

const NkUiDrawList *nk_ui_end(NkUi *ui) {
    if (ui == NULL || !ui->frame_open) {
        return NULL;
    }
    if (ui->container_depth != 0u) {
        nk_ui_fail(ui, NK_UI_ERROR_OPEN_CONTAINER, "CONTAINER_LEFT_OPEN",
                   "The frame ended with a container still open.");
        while (ui->container_depth != 0u) {
            nk_ui_clay_close_container(ui->clay);
            --ui->container_depth;
            ui->text_color = ui->text_color_stack[ui->container_depth];
            ui->open_scroller = ui->scroller_stack[ui->container_depth];
        }
    }
    if (ui->waves.active) {
        NkUiPixelRect bounds = nk_ui_round_rect(ui->waves.rect, ui->scale.density);
        if (!nk_ui_draw_add_custom(&ui->draw, NK_UI_CUSTOM_WAVES,
                                   &ui->waves.command, bounds, ui->waves.id)) {
            nk_ui_fail(ui, NK_UI_ERROR_DRAW, "DRAW_COMMAND_FAILED",
                       "The draw list refused the waves.");
        }
    }
    if (ui->backdrop.asked && ui->backdrop.fade > 0.0f && !nk_ui_paint_backdrop(ui)) {
        nk_ui_fail(ui, NK_UI_ERROR_DRAW, "DRAW_COMMAND_FAILED",
                   "The draw list refused the backdrop.");
    }
    if (!ui->backdrop.asked) {
        ui->backdrop.picture = NULL;   /* a frame without it ends it */
        ui->backdrop.fade = 0.0f;
    }
    ui->backdrop.asked = false;
    /* Clay adds the frame's time to a transition from the frame it starts on.
       The time since the last frame was idle when nothing was moving then, so
       a transition starting now gets one frame of it, not the whole wait for
       input, and begins its course where it should. */
    if (!nk_ui_clay_end(ui->clay, &ui->draw, ui->scale.density,
                        (float)nk_ui_transition_delta(ui), nk_ui_paint_custom,
                        nk_ui_paint_scrollbar, ui)) {
        ui->frame_ok = false;
    }
    ui->transitioning = nk_ui_clay_transitioning(ui->clay) || ui->art_fading ||
                        ui->toggle_sliding || ui->blending;
    if (!ui->frame_ok) ui->final_count = 0u;   /* the player never sees this frame */
    /* A picture not drawn this frame starts afresh when it comes back. */
    {
        size_t kept = 0u;
        size_t i;
        for (i = 0u; i < ui->art_fade_count; ++i) {
            if (ui->art_fades[i].seen) {
                ui->art_fades[kept] = ui->art_fades[i];
                ui->art_fades[kept].seen = false;
                ++kept;
            }
        }
        ui->art_fade_count = kept;
        ui->art_fading = false;
        kept = 0u;
        for (i = 0u; i < ui->toggle_slide_count; ++i) {
            if (ui->toggle_slides[i].seen) {
                ui->toggle_slides[kept] = ui->toggle_slides[i];
                ui->toggle_slides[kept].seen = false;
                ++kept;
            }
        }
        ui->toggle_slide_count = kept;
        ui->toggle_sliding = false;
    }
    memcpy(ui->laid_ids, ui->scroll_ids, ui->scroll_count * sizeof(ui->scroll_ids[0]));
    memcpy(ui->laid_modal, ui->scroll_modal, ui->scroll_count * sizeof(ui->scroll_modal[0]));
    ui->laid_count = ui->scroll_count;
    nk_ui_focus_place(ui->focus_graph, nk_ui_clay_element_rect, nk_ui_layout_scroll, ui->clay);
    if (ui->focus_pending) {
        if (ui->focus_request == 0u) {
            /* nk_ui_focus(ui, 0): this frame's scope is entered afresh. */
            nk_ui_focus_clear(ui->focus_graph);
        } else if (nk_ui_focus_give(ui, ui->focus_request)) {
            ui->focused = ui->focus_request;
        }
        ui->focus_pending = ui->focus_still = false;
        ui->focus_request = 0u;
    }
    nk_ui_focus_end_frame(ui->focus_graph);
    ui->focused = nk_ui_focus_current(ui->focus_graph);
    ui->frame_open = false;
    ui->pointer_lifted = false;
    ui->event_count = 0;
    ui->graph_unplaced = ui->layout_pending;
    memcpy(ui->events, ui->taps, ui->tap_count * sizeof(ui->events[0]));
    ui->event_count = ui->tap_count;
    ui->taps_queued = ui->tap_count > 0u;
    ui->tap_count = 0u;
    nk_ui_restore_held_events(ui);
    if (ui->frame_ok && ui->blending) {
        NkUiRect to;
        nk_ui_draw_buffer_reset(&ui->blend);
        if (!nk_ui_draw_page(&ui->blend, &ui->draw.list, ui->incoming, ui->scale.density, true) ||
            !nk_ui_draw_page(&ui->blend, &ui->previous.list, ui->outgoing, ui->scale.density, false))
            return NULL;
        if (ui->incoming.mark && nk_ui_element_rect(ui, ui->incoming.mark, &to)) {
            float t = 1 - ui->glide;
            to.x += (ui->mark_from.x - to.x) * t;
            to.y += (ui->mark_from.y - to.y) * t;
            to.w += (ui->mark_from.w - to.w) * t;
            to.h += (ui->mark_from.h - to.h) * t;
            ui->mark_now = to;
            if (!nk_ui_paint_shapes(&ui->blend, nk_ui_art_n1_mark(), 0, to, ui->scale.density,
                                    ui->incoming.mark)) return NULL;
        }
        return &ui->blend.list;
    }
    return ui->frame_ok ? &ui->draw.list : NULL;
}

bool nk_ui_laid_out(const NkUi *ui) {
    return ui != NULL && !ui->graph_unplaced;
}

bool nk_ui_finals_ready(const NkUi *ui) {
    double after_s;
    size_t i;
    if (ui == NULL || ui->finals_full) {
        return false;
    }
    after_s = fmax(ui->now_s, ui->input_read_s);
    for (i = 0u; i < ui->final_count; ++i) {
        if (ui->finals[i].drawn &&
            !(after_s >= ui->finals[i].since_s + ui->final_wait_s)) {
            return false;
        }
    }
    return true;
}

bool nk_ui_next_wake(const NkUi *ui, double *at_s) {
    /* The waves' step rate (NK_UI_MOTION_WAVE_FRAME); 1 / (1 / 30.0) is 30.0 exactly. */
    const double rate = 1.0 / NK_UI_MOTION_WAVE_FRAME;
    double frame, at, rest_at;
    if (ui == NULL || !ui->waves.active || ui->prefs.reduce_motion || nk_ui_waves_resting(ui)) {
        return false;
    }
    if (!isfinite(nk_ui_waves_clock(ui) * rate)) {
        return false;
    }
    frame = floor(nk_ui_waves_clock(ui) * rate) + 1.0;
    if (!isfinite(frame)) {
        return false;
    }
    /* The next step on the waves' clock, but no later than their rest begins, so that the
       picture they hold is drawn. */
    at = frame / rate + ui->waves_rested_s;
    rest_at = ui->waves_input_s + NK_UI_WAVES_REST_S;
    if (at > rest_at) at = rest_at;
    if (at_s != NULL) {
        *at_s = at;
    }
    return true;
}

void nk_ui_set_frame_period(NkUi *ui, double period_s) {
    if (ui != NULL) ui->frame_period_s = isfinite(period_s) && period_s > 0.0 ? period_s : 0.0;
}

double nk_ui_frame_wait_s(const NkUi *ui, double now_s) {
    double period, wait;
    if (ui == NULL) return NK_UI_MOTION_FRAME;
    period = ui->frame_period_s > 0.0 ? ui->frame_period_s : NK_UI_MOTION_FRAME;
    wait = period - (now_s - ui->now_s);
    return !(wait > 0.0) ? 0.0 : wait < period ? wait : period;
}

double nk_ui_wait_s(const NkUi *ui, double now_s, double idle_s) {
    double wake;
    double wait = idle_s;
    if (ui == NULL || !isfinite(idle_s) || idle_s < 0.0) {
        return 0.0;
    }
    if (ui->taps_queued) {
        wait = 0.0;
    } else if (nk_ui_in_motion(ui)) {
        wait = nk_ui_frame_wait_s(ui, now_s);
    } else if (isfinite(now_s) && nk_ui_next_wake(ui, &wake)) {
        wait = wake - now_s;
    }
    return wait < 0.0 ? 0.0 : wait < idle_s ? wait : idle_s;
}

NkUiNavDir nk_ui_move_ended(const NkUi *ui) {
    return ui != NULL ? ui->move_ended : NK_UI_DIR_NONE;
}

NkUiId nk_ui_focused(const NkUi *ui) {
    return ui != NULL ? ui->focused : 0u;
}

bool nk_ui_focus_moved(const NkUi *ui) {
    return ui != NULL && ui->focus_moved;
}

bool nk_ui_press_waits(const NkUi *ui) {
    bool held;
    size_t i;
    if (ui == NULL) return false;
    held = ui->pointer_down;
    for (i = 0u; i < ui->event_count; ++i) {
        const NkUiEvent *event = &ui->events[i];
        if (event->type == NK_UI_EV_ACTIVATE && event->down && !event->repeat) return true;
        if (event->type != NK_UI_EV_POINTER) continue;
        if (held && !event->down && !event->cancelled) return true;
        held = event->down;
    }
    return false;
}

bool nk_ui_scroll_settled(const NkUi *ui) {
    return ui != NULL && !ui->scroll_moving && !nk_ui_focus_scroll_pending(ui->focus_graph);
}

bool nk_ui_floating_over(const NkUi *ui, NkUiRect rect) {
    size_t i;
    if (ui == NULL || ui->modal_declared || ui->overlays_lost) {
        return ui != NULL;
    }
    for (i = 0; i < ui->overlay_count; ++i) {
        NkUiRect over;
        if (nk_ui_clay_element_rect(ui->clay, ui->overlays[i], &over) &&
            over.x < rect.x + rect.w && rect.x < over.x + over.w &&
            over.y < rect.y + rect.h && rect.y < over.y + over.h) {
            return true;
        }
    }
    return false;
}

void nk_ui_focus_on_page(NkUi *ui, NkUiId id) {
    if (ui != NULL) nk_ui_bind_activations(ui, ui->event_count, id);
    nk_ui_focus(ui, id);
}

void nk_ui_focus_scrolled(NkUi *ui, NkUiId id) {
    if (ui != NULL && id != 0u) {
        nk_ui_bind_activations(ui, ui->event_count, id);
        ui->focused = ui->focus_request = id;
        ui->focus_pending = ui->focus_still = true;
    }
}

void nk_ui_focus(NkUi *ui, NkUiId id) {
    if (ui != NULL) {
        ui->focus_still = false;
        ui->focused = id;
        ui->focus_request = id;
        ui->focus_pending = true;
        if (id != 0u && nk_ui_focus_give(ui, id)) {
            ui->focus_pending = false;
            ui->focus_request = 0u;
        }
    }
}

void nk_ui_focus_return(NkUi *ui, NkUiId id) {
    if (ui != NULL) {
        nk_ui_focus_page_returns(ui->focus_graph);
        nk_ui_focus(ui, id);
    }
}

void nk_ui_register_button(NkUi *ui, NkUiId id, uint32_t flags) {
    nk_ui_register_button_between(ui, id, flags, 0u, 0u);
}

void nk_ui_register_button_between(NkUi *ui, NkUiId id, uint32_t flags, NkUiId up,
                                   NkUiId down) {
    NkUiFocusEntry entry;
    NkUiRect rect = {0.0f, 0.0f, 0.0f, 0.0f};
    if (ui == NULL || id == 0u || ui->focus_graph == NULL) {
        return;
    }
    nk_ui_final_register(ui, id, flags);
    if (!nk_ui_clay_element_rect(ui->clay, id, &rect)) {
        ui->layout_pending = true;
    }
    entry.id = id;
    entry.rect = rect;
    entry.flags = (flags & NK_UI_BUTTON_DISABLED) != 0u
        ? NK_UI_FOCUS_DISABLED : 0u;
    entry.flags |= flags & NK_UI_FOCUS_COLUMN_MASK;
    if ((flags & NK_UI_BUTTON_ROW) != 0u) {
        entry.flags |= NK_UI_FOCUS_ROW_MEMBER;
    }
    if ((flags & NK_UI_BUTTON_OWNS_HORIZONTAL) != 0u) {
        entry.flags |= NK_UI_FOCUS_OWNS_HORIZONTAL;
    }
    if ((flags & NK_UI_BUTTON_POINTER_ONLY) != 0u) {
        entry.flags |= NK_UI_FOCUS_POINTER_ONLY;
    }
    if ((flags & NK_UI_BUTTON_READS) != 0u) {
        entry.flags |= NK_UI_FOCUS_READS | NK_UI_FOCUS_OWNS_HORIZONTAL | NK_UI_FOCUS_NO_DEFAULT;
    }
    /* A destructive action is never the default focus (PLAYER_UI_DESIGN.md). */
    if ((flags & NK_UI_BUTTON_DANGER) != 0u) {
        entry.flags |= NK_UI_FOCUS_NO_DEFAULT;
    }
    if ((flags & NK_UI_BUTTON_NOT_DEFAULT) != 0u) {
        entry.flags |= NK_UI_FOCUS_NOT_FIRST;
    }
    /* Left and right change it, whatever a press does. */
    if ((flags & NK_UI_BUTTON_OWNS_HORIZONTAL) != 0u) {
        entry.flags |= NK_UI_FOCUS_CHANGES;
    }
    /* The page's first enabled control that may take the default is its
       default, whatever was focused before: when the screen changes and the
       old focus is gone, focus lands here (the title page's PLAY or BUILD
       PACKAGE), not on the first control drawn (a top-bar tab). */
    if ((entry.flags & NK_UI_FOCUS_DISABLED) == 0u && ui->focus_entry_count == 0u &&
        (flags & (NK_UI_BUTTON_NOT_DEFAULT | NK_UI_BUTTON_DANGER |
                  NK_UI_BUTTON_POINTER_ONLY | NK_UI_BUTTON_READS)) == 0u) {
        entry.flags |= NK_UI_FOCUS_DEFAULT;
    }
    entry.scope = NK_UI_SCOPE_ROOT;
    entry.scroller = ui->open_scroller;
    entry.up = up;
    entry.down = down;
    entry.left = 0u;
    entry.right = 0u;
    if (nk_ui_focus_register(ui->focus_graph, &entry)) {
        NkUiAccessEntry *access = nk_ui_access_new(ui, id, NK_UI_ACCESS_BUTTON);
        if (access != NULL) {
            access->enabled = access->focusable = (flags & NK_UI_BUTTON_DISABLED) == 0u;
            access->part = (flags & NK_UI_BUTTON_POINTER_ONLY) != 0u;
        }
    }
    /* Controls that may not take default focus, disabled ones included, do
       not use up the default. */
    if ((entry.flags & NK_UI_FOCUS_DEFAULT) != 0u) {
        ++ui->focus_entry_count;
    }
}

void nk_ui_focus_beside(NkUi *ui, NkUiId id, NkUiId left, NkUiId right) {
    if (ui != NULL && ui->focus_graph != NULL) {
        (void)nk_ui_focus_link_beside(ui->focus_graph, id, left, right);
    }
}

void nk_ui_focus_changes(NkUi *ui, NkUiId id) {
    if (ui != NULL && ui->focus_graph != NULL) {
        (void)nk_ui_focus_mark_changes(ui->focus_graph, id);
    }
}

void nk_ui_focus_shows(NkUi *ui, NkUiId id, NkUiId context) {
    if (ui != NULL && ui->focus_graph != NULL) {
        (void)nk_ui_focus_reveal_with(ui->focus_graph, id, context);
    }
}

bool nk_ui_button_focused(const NkUi *ui, NkUiId id) {
    return ui != NULL && ui->focused == id;
}

void nk_ui_set_layout_debug(NkUi *ui, bool enabled) {
    if (ui != NULL && !ui->frame_open) {
        nk_ui_clay_set_debug(ui->clay, enabled);
    }
}

bool nk_ui_layout_debug(const NkUi *ui) {
    return ui != NULL && nk_ui_clay_debug(ui->clay);
}

void nk_ui_scroll_to(NkUi *ui, NkUiId id, float offset) {
    if (ui != NULL) {
        nk_ui_clay_scroll_to(ui->clay, id, offset);
    }
}

bool nk_ui_scroll_state(const NkUi *ui, NkUiId id, NkUiScrollState *out) {
    return ui != NULL && nk_ui_clay_scroll_state(ui->clay, id, out);
}

bool nk_ui_element_rect(const NkUi *ui, NkUiId id, NkUiRect *out) {
    return ui != NULL && out != NULL && nk_ui_clay_element_rect(ui->clay, id, out);
}

bool nk_ui_appeared(const NkUi *ui, NkUiId id) {
    return ui != NULL && nk_ui_clay_appeared(ui->clay, id);
}

bool nk_ui_pointer_at(const NkUi *ui, float *x, float *y) {
    if (ui == NULL || x == NULL || y == NULL || !ui->pointer_hover || !ui->pointer_inside) {
        return false;
    }
    *x = ui->pointer_x;
    *y = ui->pointer_y;
    return true;
}

bool nk_ui_pointer_lift(const NkUi *ui, float *x, float *y) {
    if (ui == NULL || x == NULL || y == NULL || !ui->pointer_lifted) return false;
    *x = ui->lift_x;
    *y = ui->lift_y;
    return true;
}

bool nk_ui_scroll_in_motion(const NkUi *ui) {
    return ui != NULL && ui->scroll_moving;
}

bool nk_ui_scrolled_by_player(const NkUi *ui, NkUiId id) {
    size_t i;
    for (i = 0u; ui != NULL && id != 0u && i < ui->player_scrolled_count; ++i) {
        if (ui->player_scrolled[i] == id) return true;
    }
    return false;
}

bool nk_ui_in_motion(const NkUi *ui) {
    return ui != NULL && (ui->scroll_moving || ui->transitioning);
}

bool nk_ui_hovered(const NkUi *ui, NkUiId id) {
    return ui != NULL && id != 0u && ui->hover_id == id;
}

bool nk_ui_pointer_held(const NkUi *ui) {
    return ui != NULL && ui->pointer_down;
}

bool nk_ui_pressed(const NkUi *ui, NkUiId id) {
    return nk_ui_hovered(ui, id) && ui->pointer_down && ui->pointer_press_id == id &&
           !nk_ui_final_early(ui, id, ui->pointer_press_after_s);
}

void nk_ui_access_add(NkUi *ui, NkUiId id, const char *words) {
    size_t control = ui != NULL && ui->frame_open && words != NULL ? nk_ui_access_find(ui, id) : 0u;
    if (control != 0u) {
        const char *stored = nk_ui_frame_text(ui, words);
        ui->access[control - 1u].named = true;
        nk_ui_access_append(ui, &ui->access[control - 1u], stored);
    }
}

void nk_ui_access_set(NkUi *ui, NkUiId id, const char *words) {
    size_t control = ui != NULL && ui->frame_open && words != NULL && words[0] != '\0'
                         ? nk_ui_access_find(ui, id) : 0u;
    if (control != 0u) {
        ui->access[control - 1u].first = 0u;
        ui->access[control - 1u].last = 0u;
        nk_ui_access_add(ui, id, words);
    }
}

static void nk_ui_access_state(NkUi *ui, NkUiId id, NkUiAccessRole role, bool on) {
    size_t control = ui != NULL && ui->frame_open ? nk_ui_access_find(ui, id) : 0u;
    if (control != 0u) {
        ui->access[control - 1u].role = role;
        ui->access[control - 1u].on = on;
    }
}

void nk_ui_access_switch(NkUi *ui, NkUiId id, bool on) {
    nk_ui_access_state(ui, id, NK_UI_ACCESS_SWITCH, on);
}

void nk_ui_access_tab(NkUi *ui, NkUiId id, bool shown) {
    nk_ui_access_state(ui, id, NK_UI_ACCESS_TAB, shown);
}

void nk_ui_access_dim(NkUi *ui, NkUiId id) {
    size_t control = ui != NULL && ui->frame_open ? nk_ui_access_find(ui, id) : 0u;
    if (control != 0u) ui->access[control - 1u].enabled = false;
}

/* Item `index` as a host counts them: the parts of other controls are passed over. */
static const NkUiAccessEntry *nk_ui_access_at(const NkUi *ui, size_t index) {
    size_t i;
    if (ui == NULL || ui->frame_open) {
        return NULL;
    }
    for (i = 0u; i < ui->access_count; ++i) {
        if (!ui->access[i].part && index-- == 0u) return &ui->access[i];
    }
    return NULL;
}

size_t nk_ui_access_count(const NkUi *ui) {
    size_t count = 0u;
    size_t i;
    for (i = 0u; ui != NULL && !ui->frame_open && i < ui->access_count; ++i) {
        if (!ui->access[i].part) ++count;
    }
    return count;
}

bool nk_ui_access_item(const NkUi *ui, size_t index, NkUiAccessItem *out) {
    const NkUiAccessEntry *entry = nk_ui_access_at(ui, index);
    NkUiRect rect = {0.0f, 0.0f, 0.0f, 0.0f};
    NkUiRect cut = {0.0f, 0.0f, 0.0f, 0.0f};
    if (entry == NULL || out == NULL) {
        return false;
    }
    cut.w = ui->scale.logical_w;
    cut.h = ui->scale.logical_h;
    if (entry->scroller != 0u) {
        (void)nk_ui_clay_element_rect(ui->clay, entry->scroller, &cut);
    }
    if (nk_ui_clay_element_rect(ui->clay, entry->box, &rect)) {
        const float right = fminf(rect.x + rect.w, cut.x + cut.w);
        const float bottom = fminf(rect.y + rect.h, cut.y + cut.h);
        rect.x = fmaxf(rect.x, cut.x);
        rect.y = fmaxf(rect.y, cut.y);
        rect.w = right - rect.x;
        rect.h = bottom - rect.y;
        if (!(rect.w > 0.0f && rect.h > 0.0f)) memset(&rect, 0, sizeof(rect));
    }
    out->id = entry->id;
    out->role = entry->role;
    out->enabled = entry->enabled;
    out->focusable = entry->focusable;
    out->on = entry->on;
    out->rect = rect;
    return true;
}

size_t nk_ui_access_words(const NkUi *ui, size_t index, char *out, size_t cap) {
    const NkUiAccessEntry *entry = nk_ui_access_at(ui, index);
    size_t used = 0u;
    size_t at;
    if (out != NULL && cap > 0u) out[0] = '\0';
    for (at = entry != NULL ? entry->first : 0u; at != 0u; at = ui->access_words[at - 1u].next) {
        const char *parts[2] = {used > 0u ? ", " : "", ui->access_words[at - 1u].text};
        size_t p;
        for (p = 0u; p < 2u; ++p) {
            const char *c;
            for (c = parts[p]; *c != '\0'; ++c, ++used) {
                if (out != NULL && used + 1u < cap) out[used] = *c == '\n' ? ' ' : *c;
            }
        }
    }
    if (out != NULL && cap > 0u) {
        size_t end = used < cap ? used : cap - 1u;
        out[end] = '\0';
        if (used >= cap) {
            /* The cut may have split a character: drop its first bytes too. */
            size_t lead = end;
            while (lead > 0u && ((unsigned char)out[lead - 1u] & 0xC0u) == 0x80u) --lead;
            if (lead > 0u && (unsigned char)out[lead - 1u] >= 0xC0u) {
                const unsigned char first = (unsigned char)out[lead - 1u];
                const size_t whole = first >= 0xF0u ? 4u : first >= 0xE0u ? 3u : 2u;
                if (end - (lead - 1u) < whole) out[lead - 1u] = '\0';
            }
        }
    }
    return used;
}

bool nk_ui_access_focus(NkUi *ui, NkUiId id, bool press) {
    NkUiEvent event;
    if (ui == NULL || ui->frame_open) {
        return false;
    }
    /* Input that arrived first acts first: a move still queued would otherwise start from `id`,
       and a press still queued would be `id`'s. A graph not laid out yet has nowhere to move. */
    if (!ui->graph_unplaced) nk_ui_update_focus_from_events(ui);
    if (!nk_ui_focus_set(ui->focus_graph, id)) {
        return false;
    }
    nk_ui_focus_on_page(ui, id);
    if (press) {
        memset(&event, 0, sizeof(event));
        event.type = NK_UI_EV_ACTIVATE;
        event.down = true;
        nk_ui_push_event(ui, &event);
        ui->events[ui->event_count - 1u].target = id;   /* wherever the focus goes next */
    }
    return true;
}

size_t nk_ui_dump(const NkUi *ui, char *out, size_t cap) {
    if (ui == NULL) {
        if (cap > 0u && out != NULL) {
            out[0] = '\0';
        }
        return 0;
    }
    return nk_ui_dump_draw_list(&ui->draw.list, out, cap);
}
