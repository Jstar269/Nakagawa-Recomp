/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef NK_UI_H
#define NK_UI_H

/* Host-facing C API for Nakagawa's SDL-free UI core. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The time a still picture is drawn at: Reduce motion holds the waves here, and a
   --screenshot capture draws the whole launcher at it (#2124). */
#define NK_UI_STILL_TIME_S 37.0
/* The waves rest after this long without input and move on, from where they stopped, at the next
   input (#4027, the owner's decision of 2026-12-28). A resting launcher schedules no wave wake. */
#define NK_UI_WAVES_REST_S 30.0

typedef struct NkUi NkUi;
typedef struct NkUiTheme NkUiTheme;
typedef struct NkUiDrawList NkUiDrawList;
typedef uint32_t NkUiId;

/* ---- Element ids: one allocation scheme --------------------------------------
   An id names one element for one frame, and two elements of one frame must not
   share one: Clay lays the second out empty. Every id comes from one of three
   places, which can never collide:
   - 0x80000000 and up: nk_ui_child_id, a widget's own parts. Never by hand.
   - A screen's own ids: NK_UI_ID(screen, offset), the screen's byte from the table
     below in the top 8 bits and a 24-bit offset under it. Each screen's file makes
     its ids through one macro of its own (`#define PAD_ID(offset) NK_UI_ID(...)`),
     so a screen's ids are allocated in one place.
   - Ids that several screens, the router or tests name (PLAYER_UI_ID_* in
     player_ui_nk.h): screen 0x00.
   A run of ids made by adding to a base (a row per control, a part per row) is a
   family: the base's `<NAME>_SPAN` says how many ids it holds, and no other id may
   fall inside it. A test without a build checks the table, the ranges and the
   spans (docs/PLAYER_UI_DESIGN.md names it); the screen tests fail on any
   duplicate id Clay reports. */
#define NK_UI_ID(screen, offset) ((NkUiId)(((uint32_t)(screen) << 24) + (uint32_t)(offset)))
#define NK_UI_ID_SCREEN_SHARED 0x00u        /* PLAYER_UI_ID_*: named across screens */
#define NK_UI_ID_SCREEN_LIBRARY 0x10u
#define NK_UI_ID_SCREEN_TITLE 0x20u
#define NK_UI_ID_SCREEN_ABOUT 0x50u
#define NK_UI_ID_SCREEN_FLOW 0x60u          /* building, errors and the other one-card flows */
#define NK_UI_ID_SCREEN_WIZARD 0x61u
#define NK_UI_ID_SCREEN_DISC 0x62u          /* a disc found: the game-found card */
#define NK_UI_ID_SCREEN_SETTINGS 0x63u
#define NK_UI_ID_SCREEN_CONTROLS 0x64u
#define NK_UI_ID_SCREEN_DEVELOPER_LOG 0x65u
#define NK_UI_ID_SCREEN_DISC_VERIFY 0x66u   /* reserved: disc verification's own pages */
#define NK_UI_ID_SCREEN_WELCOME 0x67u
#define NK_UI_ID_SCREEN_OVERLAY 0x70u       /* the in-game overlay's pages (src/rt/overlay) */

typedef enum {
    NK_UI_HOST_LAUNCHER = 0,
    NK_UI_HOST_OVERLAY = 1
} NkUiHostKind;

typedef struct {
    float x;
    float y;
    float w;
    float h;
} NkUiRect;

typedef enum {
    NK_UI_SIZE_FIXED,
    NK_UI_SIZE_FIT,
    NK_UI_SIZE_GROW,
    NK_UI_SIZE_PERCENT
} NkUiSizeKind;

typedef struct {
    NkUiSizeKind kind;
    float value;
    float min;
    float max;
} NkUiSizing;

typedef enum {
    NK_UI_LAYOUT_ROW,
    NK_UI_LAYOUT_COLUMN
} NkUiLayoutDirection;

/* Where a container places its children on one axis. Zero is the start (left or
   top); any value other than CENTER or END is read as START. */
typedef enum {
    NK_UI_ALIGN_START = 0,
    NK_UI_ALIGN_CENTER,
    NK_UI_ALIGN_END
} NkUiAlign;

/* Zero-initialise layouts and styles (memset or "= {0}") before setting fields:
   the fields after padding_bottom and corner_radius were added later and default
   to zero (start alignment, no scrolling, every corner rounded). */
typedef struct {
    NkUiSizing width;
    NkUiSizing height;
    NkUiLayoutDirection direction;
    float gap;
    float padding_left;
    float padding_top;
    float padding_right;
    float padding_bottom;
    NkUiAlign align_x;
    NkUiAlign align_y;
    /* A vertical scroll container (a Clay clip container): its children are
       clipped to its bounds and scroll with the wheel, the right stick, a drag
       or touch, a control inside it taking focus, and nk_ui_scroll_to. */
    bool scroll;
    /* Draw a thin display-only scroll bar at the right edge of the container
       when its content overflows (hidden when it fits). Overlays inside the
       container's right edge without moving layout, taking focus or taking
       pointer input. */
    bool scroll_bar;
} NkUiLayout;

/* Scroll containers one frame may hold; a frame that opens more is dropped and
   reported (SCROLL_CONTAINERS_EXCEEDED). */
#define NK_UI_SCROLL_MAX 16u

/* Part indices for a scroll container's overlay scroll bar (nk_ui_child_id). */
#define NK_UI_SCROLLBAR_TRACK_PART 0xFF01u
#define NK_UI_SCROLLBAR_THUMB_PART 0xFF02u

/* A scroll container's state, in logical px: where it is now, and its last layout. */
typedef struct {
    float offset;       /* how far the content has moved up, 0 at the top */
    float max_offset;   /* the offset that shows the end of the content */
    float viewport;     /* the container's height */
} NkUiScrollState;

/* Corners that stay square even when corner_radius is set, for an art panel
   flush with the top of a rounded card. */
enum {
    NK_UI_CORNER_SQUARE_TL = 1u << 0,
    NK_UI_CORNER_SQUARE_TR = 1u << 1,
    NK_UI_CORNER_SQUARE_BR = 1u << 2,
    NK_UI_CORNER_SQUARE_BL = 1u << 3
};

/* What a container eases instead of cutting when it changes between frames
   (NkUiStyle.transition). */
enum {
    NK_UI_TRANSITION_COLOR = 1u << 0, /* its fill and border colours */
    NK_UI_TRANSITION_BOX = 1u << 1    /* its position and size */
};

typedef struct {
    uint32_t fill_rgba;
    uint32_t border_rgba;
    float border_width;
    float corner_radius;
    uint32_t square_corners; /* NK_UI_CORNER_SQUARE_* bits */
    /* NK_UI_TRANSITION_* bits, eased over transition_s seconds (an
       NK_UI_MOTION_* token) with Clay's ease-out. Reduce motion cuts them all,
       and so does 0. */
    uint32_t transition;
    float transition_s;
} NkUiStyle;

/* One run of text. rgba 0 inherits the container's text colour (paper, or ink on
   an accent fill). letter_spacing is extra logical px after every character (CSS
   letter-spacing); line_height 0 means one font size; wrap false keeps the run on
   one line. */
typedef struct {
    int font;
    int size_px;
    uint32_t rgba;
    float letter_spacing;
    float line_height;
    bool wrap;
    bool center; /* Centre each line within a wrapped run. */
} NkUiTextStyle;

typedef struct {
    float width;
    float height;
    float baseline;
} NkUiTextSize;

typedef struct {
    uint32_t glyph;
    uint32_t codepoint;
    float x;
    float y;
    float advance_x;
    float advance_y;
    /* Characters (UTF-8 code points) in the run's text before the first one this
       glyph draws. A renderer adds that many letter-spacing gaps, as layout
       reserves one after every character, the spaces and ligatures that draw
       no glyph of their own included. */
    uint32_t text_index;
} NkUiGlyph;

typedef struct {
    const uint8_t *pixels;
    int width;
    int height;
    int pitch;
    int bearing_x;
    int bearing_y;
    float advance_x;
    float advance_y;
} NkUiGlyphBitmap;

/* measure returns a width of 0 for a text it could not measure, as for one that has none.
   shape writes at most `max` glyphs to `out` and returns how many it wrote: 0 for a text that
   has none, such as spaces, and a negative number for one it could not lay out now but may later
   (no memory). Renderers draw no more than `max` whatever it returns. raster returns false for a
   glyph it could not draw, and true with no pixels for a blank one. covers is optional (NULL
   when the backend cannot say): whether `font` or a face it falls back to has a glyph of its own
   for the character, which a face's stand-in for a missing one is not. */
typedef struct {
    void *user;
    NkUiTextSize (*measure)(void *user, int font, int px, const char *s, size_t n);
    int (*shape)(void *user, int font, int px, const char *s, size_t n,
                 NkUiGlyph *out, int max);
    bool (*raster)(void *user, int font, int px, uint32_t glyph,
                   NkUiGlyphBitmap *out);
    bool (*covers)(void *user, int font, uint32_t codepoint);
} NkUiTextBackend;

/* A layout error Clay reported. Most leave the layout incomplete (an element,
   word or byte that did not fit, an internal error): those are fatal and
   nk_ui_end drops the frame. A duplicate id, a floating element without its
   parent, or a percentage over 100% still lays out a whole frame, so it is
   drawn and the error is only reported. nk_ui reports its own limits the same
   way, all fatal: FRAME_TEXT_FULL (no memory for the frame's text),
   SCROLL_CONTAINERS_EXCEEDED, CUSTOM_SLOTS_EXCEEDED, CONTAINER_LEFT_OPEN and
   DRAW_COMMAND_FAILED; and one that is not, EVENT_QUEUE_FULL (an input event
   was dropped). */
typedef struct {
    const char *kind;   /* Clay's error type without its prefix, e.g. "DUPLICATE_ID" */
    const char *text;   /* Clay's explanation: text_length bytes, not NUL-terminated */
    size_t text_length;
    bool fatal;
} NkUiLayoutError;

typedef struct {
    NkUiHostKind host;
    size_t arena_bytes; /* 0 selects Clay_MinMemorySize(). */
    const NkUiTextBackend *text;
    const NkUiTheme *theme; /* NULL selects the N1 theme, same as nk_ui_theme_n1(). */
    /* The host's display rules, applied to every string before it is measured,
       clamped or drawn: the launcher shows the profile folder as "~" so that
       screenshots carry no user name. The rewrite must never grow its input;
       it writes at most out_size bytes, NUL included. NULL draws text as given. */
    size_t (*display_text)(const char *in, char *out, size_t out_size);
    /* Receives each layout error when it starts: an error that repeats every
       frame is reported again only after a frame without it. NULL ignores
       them; a fatal one still drops its frame. */
    void (*report_error)(void *user, const NkUiLayoutError *error);
    void *report_user;
    double final_wait_s; /* 0: NK_UI_FINAL_WAIT_S. A test build gives more, so a slow machine is still early */
} NkUiConfig;

/* The only theme shipped today. The pointer is static, never NULL, and stays
   valid for the life of the process; nk_ui_create copies the colors. */
const NkUiTheme *nk_ui_theme_n1(void);

typedef struct {
    int pixel_w;
    int pixel_h;
    float display_scale;
    int ui_scale_pct;   /* 0 = automatic (follow display_scale); explicit values: 100, 125, 150, 200.
                           100 forces 1x on a high-DPI display. Anything else is treated as 100. */
    /* 90, 100, 125, 150 or 200. Anything else is treated as 100. Type only: the text
       is measured, spaced, given line heights and drawn this much larger, while
       the density, boxes, gaps and logical size follow ui_scale_pct alone. */
    int text_size_pct;
    /* The smallest layout the host's screens are designed for, in layout units
       (0 = none). A window smaller than this at the chosen density lowers the
       density, down to NK_UI_MIN_FIT_DENSITY, so the layout keeps this size and
       the whole UI is drawn smaller instead of running off the window. */
    float min_logical_w;
    float min_logical_h;
} NkUiViewport;

/* The lowest density a minimum layout size may lower the UI to. */
#define NK_UI_MIN_FIT_DENSITY 0.25f

typedef struct {
    float density;
    float logical_w;
    float logical_h;
} NkUiScale;

typedef struct {
    int x0;
    int y0;
    int x1;
    int y1;
} NkUiPixelRect;

/* Which button-prompt glyph set the prompt bar draws. Every set has a
   project-drawn geometric form; a host may also hand nk_ui Kenney's CC0 prompt
   glyphs (nk_ui_set_prompt_images), drawn instead for every set but NEUTRAL.
   Zero is the default. */
typedef enum {
    NK_UI_PROMPT_NEUTRAL = 0,       /* neutral positions; unknown pads */
    NK_UI_PROMPT_LETTERS_A_SOUTH,   /* letters, with A on the south button */
    NK_UI_PROMPT_LETTERS_A_EAST,    /* letters, with A on the east button */
    NK_UI_PROMPT_KEYCAPS,           /* keyboard keycaps */
    NK_UI_PROMPT_SHAPES,            /* cross, circle, square and triangle face buttons */
    NK_UI_PROMPT_STYLE_COUNT
} NkUiPromptStyle;

/* Held-direction repeat rate. The timings are owned by NkUiRepeatConfig
   (nk_ui_input.h); the preference only picks one. Zero is the default. */
typedef enum {
    NK_UI_REPEAT_NORMAL = 0,
    NK_UI_REPEAT_SLOW,
    NK_UI_REPEAT_FAST
} NkUiRepeatRate;

/* Detected controller family; it picks a default NkUiPromptStyle. */
typedef enum {
    NK_UI_PAD_NEUTRAL = 0,  /* unknown pads */
    NK_UI_PAD_LETTERS_A_SOUTH,
    NK_UI_PAD_LETTERS_A_EAST,
    NK_UI_PAD_KEYBOARD,
    NK_UI_PAD_SHAPES        /* a cross on the south button */
} NkUiPadFamily;

/* Direction of an NK_UI_EV_NAV event. */
typedef enum {
    NK_UI_DIR_NONE = 0,
    NK_UI_DIR_UP,
    NK_UI_DIR_DOWN,
    NK_UI_DIR_LEFT,
    NK_UI_DIR_RIGHT
} NkUiNavDir;

typedef struct {
    bool high_contrast_focus;
    bool reduce_motion;
    NkUiPromptStyle prompt_style;
    /* A pad's east button confirms and its south one goes back (nk_ui_input_set_confirm_east):
       the prompts for the two name each other's button. */
    bool confirm_east;
    NkUiRepeatRate repeat;
    /* The last press was a touch (nk_ui_input_touch_active): the prompt bar draws its
       actions as buttons to tap, with no keys or pad buttons, and no focus ring is drawn
       until a key or a pad is used again. */
    bool touch;
} NkUiPrefs;

typedef enum {
    NK_UI_EV_NAV,
    NK_UI_EV_ACTIVATE,
    NK_UI_EV_BACK,
    NK_UI_EV_OPTIONS,
    NK_UI_EV_DETAILS,
    NK_UI_EV_TAB,
    NK_UI_EV_MENU,
    NK_UI_EV_POINTER,
    NK_UI_EV_WHEEL,
    NK_UI_EV_TEXT,
    NK_UI_EV_DEVICE,
    NK_UI_EV_CYCLE, /* Tab / Shift+Tab: dir RIGHT = next, LEFT = previous in declaration order. */
    NK_UI_EV_PAGE,  /* Page Down / Up and the pad's triggers: dir RIGHT = next page, LEFT = previous. */
    NK_UI_EV_POINTER_LEAVE, /* the pointer left the window: nothing is under it */
    NK_UI_EV_EDGE,  /* Home / End: dir UP = the first item of a list, DOWN = the last. */
    NK_UI_EV_SCROLL /* The pad's right stick moved: y is its new push, down positive, -1 to 1
                       (0 at rest). It holds until the next one, scrolls without moving focus
                       and is never left for the screen. */
} NkUiEventType;

/* The x and y of NK_UI_EV_POINTER and NK_UI_EV_WHEEL events are LOGICAL UI pixels,
   the same units as layout and NkUiScale.logical_w/h, not physical window pixels.
   A host converts by dividing physical pixels by NkUiScale.density. dir is read
   for NK_UI_EV_NAV; device and pad_family for NK_UI_EV_DEVICE; codepoint for
   NK_UI_EV_TEXT. */
typedef struct {
    NkUiEventType type;
    NkUiNavDir dir;
    float x;
    float y;
    bool down;
    bool repeat;
    int device;
    NkUiPadFamily pad_family;
    uint32_t codepoint;
    /* Set by nk_ui, never by a host: the control an NK_UI_EV_ACTIVATE belongs
       to (the one focused when it was pressed, or clicked), when a later event
       of its frame moved focus. 0 means the control focused when it is taken. */
    NkUiId target;
    /* Set by nk_ui, never by a host: the press began no earlier than this, on nk_ui_begin's
       clock: when the last frame began, or nk_ui_input_read said that nothing waited. A click
       began when the button went down, not when it came up. */
    double after_s;
    bool finger;     /* the pointer leaves after release */
    bool cancelled;  /* this release cannot click */
} NkUiEvent;

enum {
    NK_UI_BUTTON_DISABLED = 1u << 0,
    NK_UI_BUTTON_PRIMARY = 1u << 1,
    NK_UI_BUTTON_DANGER = 1u << 2,
    NK_UI_BUTTON_LARGE = 1u << 3,   /* 52 px, the one main action on a screen */
    NK_UI_BUTTON_SMALL = 1u << 4,   /* inline and pager actions: nk_ui_small_height */
    NK_UI_BUTTON_GROW = 1u << 5,    /* fill the row instead of fitting the label */
    NK_UI_BUTTON_NOT_DEFAULT = 1u << 6, /* never the screen's default focus (top-bar tabs) */
    NK_UI_BUTTON_ROW = 1u << 7,         /* left/right stay in its row of buttons */
    /* Left and right change the control instead of moving focus (a segmented
       control, a slider): while it is focused they stay queued as NK_UI_EV_NAV for
       nk_ui_take_event. For nk_ui_register_button. */
    NK_UI_BUTTON_OWNS_HORIZONTAL = 1u << 8,
    /* A pointer target inside a control that takes the keys (one choice in a row of
       choices): it can be hovered and clicked, and no directional move, Tab or first
       focus lands on it. The screen moves focus back to the owning control. */
    NK_UI_BUTTON_POINTER_ONLY = 1u << 9,
    /* The button's own action is running (a refresh): drawn as a disabled one and a press on
       it does nothing, but it stays in the focus walk, so the player who pressed it still has
       the focus on it when it ends. For nk_ui_button. */
    NK_UI_BUTTON_BUSY = 1u << 10,
    /* A list to read, no button: one focus stop that up and down scroll through and leave at
       its ends (NK_UI_FOCUS_READS). Never the default focus. For nk_ui_register_button. */
    NK_UI_BUTTON_READS = 1u << 11,
    /* What it does can't be undone, moves all the user's data away or lets Nakagawa connect to the
       internet with no further question. A press counts only when it began once the button had been
       on the screen for NK_UI_FINAL_WAIT_S, whatever it came from: the second click of a
       double click on the button that opened the question can land here. An earlier press does
       nothing, and neither does one held from before. Each button has its own second, also one
       that takes another's place on the same page. */
    NK_UI_BUTTON_FINAL = 1u << 12,
    /* A choice of the welcome page: larger, with a fill of its own over the moving waves. */
    NK_UI_BUTTON_WELCOME = 1u << 13,
    /* Parallel cards in one scrolling page. Up and Down stay in their
       column or reach a shared (unmarked) row above or below the cards. */
    NK_UI_BUTTON_LEFT_COLUMN = 1u << 14,
    NK_UI_BUTTON_RIGHT_COLUMN = 1u << 15
};
#define NK_UI_FINAL_WAIT_S 1.0

/* Device scale and edge rounding are shared helpers for hosts and tests. The
   density comes from the UI scale alone; the text size is a separate factor on
   type (1.0 for anything but 90, 125 or 150). */
NkUiScale nk_ui_scale_for_viewport(const NkUiViewport *viewport);
float nk_ui_text_scale_for_viewport(const NkUiViewport *viewport);
NkUiPixelRect nk_ui_round_rect(NkUiRect rect, float density);
/* One edge at a logical position, rounded to the nearest device pixel as
   nk_ui_round_rect rounds each edge: 0 for a non-finite position or density,
   and clamped two short of the int range. */
int nk_ui_round_edge(float position, float density);

NkUi *nk_ui_create(const NkUiConfig *config);
void nk_ui_destroy(NkUi *ui);
void nk_ui_set_viewport(NkUi *ui, const NkUiViewport *viewport);
void nk_ui_set_prefs(NkUi *ui, const NkUiPrefs *prefs);
void nk_ui_push_event(NkUi *ui, const NkUiEvent *event);
/* The host has read all the input there was at now_s, on nk_ui_begin's clock: what it pushes from
   here on began later. A host that draws only when something changed calls it whenever it has
   looked for input, or NK_UI_BUTTON_FINAL would date a press by a frame long past. */
void nk_ui_input_read(NkUi *ui, double now_s);
/* Drops every queued event, the input a screen's first frame held for its laid-out graph
   included (nk_ui_end puts that back in the queue), a click still held, a finger and a right
   stick push. Called between frames. */
void nk_ui_drop_input(NkUi *ui);
/* nk_ui_drop_input for a host that stops passing events on, such as a pause menu that closes: it
   never hears the mouse button let go, so the button counts as up from here on. */
void nk_ui_stop_input(NkUi *ui);
/* A pointer press activates nothing by itself: the release does, when it lands
   on the control the press landed on and the pointer scrolled nothing between.
   A press on a list a fling still moves only stops the list. A host calls this when its screen changes,
   so the rest of a click that began on the old screen activates nothing on the
   new one, even a control with the same id in the same place. The focused control
   is then scrolled into view, as at a release. */
void nk_ui_cancel_press(NkUi *ui);
/* Another page takes the last one's place: every scroll container starts at its
   top, and the page's first focus scrolls nothing, so the page shows from its first line
   (#4817). The player's own move or press ends that; until then what lies below shows by the
   container's scroll bar. Called between frames, or in the new page's first frame before it
   is drawn. */
void nk_ui_open_page(NkUi *ui);
void nk_ui_begin(NkUi *ui, double now_s);

/* Containers use device-independent layout units and are translated by Clay.
   Returns true when the container was opened; the caller must then call
   nk_ui_end_container exactly once. Returns false, and opens nothing, when
   ui or layout is NULL, no frame is open (nk_ui_begin not called or failed),
   nesting is already 64 deep, or the layout engine refused the element. After
   a false return the caller must NOT call nk_ui_end_container, and should skip
   the container's children. nk_ui_end closes containers left open but then
   reports the frame as failed (returns NULL). */
bool nk_ui_begin_container(NkUi *ui, NkUiId id,
                           const NkUiLayout *layout, const NkUiStyle *style);
void nk_ui_end_container(NkUi *ui);

/* Widgets append to the active Clay frame. IDs must be stable across frames.
   nk_ui_button returns true only on the frame the button is activated: it is
   focused, not NK_UI_BUTTON_DISABLED, and an ACTIVATE press (not a key repeat)
   was queued; the event is consumed. It returns false otherwise, including
   when the button could not be added. */
bool nk_ui_button(NkUi *ui, NkUiId id, const char *label, uint32_t flags);
/* The same button, naming the controls an up and a down move from it land on (0: the
   nearest that way). See nk_ui_register_button_between in nk_ui_widgets.h. */
bool nk_ui_button_between(NkUi *ui, NkUiId id, const char *label, uint32_t flags, NkUiId up,
                          NkUiId down);
/* A text run in a font and size. The text is copied into the frame, so a
   temporary buffer is fine. */
void nk_ui_label(NkUi *ui, NkUiId id, const char *text, int font, int size_px);
/* A text run with an explicit style. The text is copied into the frame, so a
   temporary buffer is fine. */
void nk_ui_text(NkUi *ui, NkUiId id, const char *text, const NkUiTextStyle *style);
/* Copies text into storage that lives until the next nk_ui_begin; the storage
   grows with the frame's text. Text already in that storage is returned as it
   is. Returns "" when no frame is open, or when the storage cannot grow: that
   frame is then dropped and reported (FRAME_TEXT_FULL). */
const char *nk_ui_frame_text(NkUi *ui, const char *text);
/* Word-wraps text in `style` at max_width logical px and keeps at most
   max_lines lines, ending the last kept line with an ellipsis when text was cut.
   A word wider than max_width (a Japanese name has no spaces) is broken between
   letters, as nk_ui_text_break breaks it, so no line is wider than max_width.
   With more than one line, `style` has to wrap. Returns frame storage (or text
   itself when it already fits). Clay clips at most ten containers per layout, so
   long names are shortened, not clipped. */
const char *nk_ui_text_clamp(NkUi *ui, const char *text, const NkUiTextStyle *style,
                             float max_width, int max_lines);
/* Count lines for a short label with no line limit. With wrapped != NULL,
   also return the run with those breaks. Measuring alone needs no frame storage. */
int nk_ui_text_wrap(NkUi *ui, const char *text, const NkUiTextStyle *style,
                    float width, const char **wrapped);
/* Text for a wrapping box `max_width` logical px wide that shows it whole: a word (a run
   between spaces or line breaks) wider than the box is broken onto lines of its own, each
   piece as long as fits, after the piece's last '/', '\\', '_', '-' or '.' where that keeps at
   least half of it, else after its last character that fits (CSS's overflow-wrap:
   break-word). Words that fit are left to the layout's own word wrap, and no character is
   left out or added but the line breaks. Measured after the display rules, as the run is
   drawn. Returns frame storage, or "" when no frame is open or its text storage is full (as
   nk_ui_frame_text). */
const char *nk_ui_text_break(NkUi *ui, const char *text, const NkUiTextStyle *style,
                             float max_width);
/* A path (or another text whose words hold spaces that belong to the path) for a wrapping
   box `max_width` logical px wide that shows every character when read line by line: breaks
   only after path separators ('/', '\\', '_', '-', '.'), never at a space, so a space
   always stays inside a line between two drawn characters (the layout's word wrap drops a
   space at a line break: "Nakagawa data" would read as "Nakagawadata"). A run with no
   separator wide enough to break is broken at a character boundary that leaves no space at
   either end of a line when one exists. Existing line breaks are kept, and every line fits
   max_width. No character is left out or added but the line breaks. Measured after the
   display rules, as the run is drawn. Returns frame storage, or "" when no frame is open or
   its text storage is full (as nk_ui_frame_text). */
const char *nk_ui_text_break_path(NkUi *ui, const char *text, const NkUiTextStyle *style,
                                  float max_width);
/* The same path in at most max_lines lines: one that needs more keeps its start and as much of
   its end as fits, the file name last, with an ellipsis for what is left out between them. */
const char *nk_ui_text_clamp_path(NkUi *ui, const char *text, const NkUiTextStyle *style,
                                  float max_width, int max_lines);
/* One line of a list from *rest: text whose items are joined by " \xC2\xB7 "
   ("16x filtering \xC2\xB7 crisp keyboard"). The line is the whole items that
   fit max_width, each space a no-break space, so it is one run that is measured
   and drawn alike and never wraps; the dot after its last item stays on it while
   items follow. Without `last` it always takes one item: an item wider than the
   line ends in an ellipsis. With `last` set and items left over, the line ends
   "and N more" for the N items it leaves out, after as many items as still fit;
   the count is never cut for an item, so a line too narrow for the first item and
   the count is the count alone ("and N more", every item counted). Moves *rest past
   what the line took (to "" after a last line). Returns frame storage. */
const char *nk_ui_list_line(NkUi *ui, const char **rest, const NkUiTextStyle *style,
                            float max_width, bool last);
/* How many such lines the whole list takes at max_width; 0 for an empty list. */
int nk_ui_list_line_count(const NkUi *ui, const char *list, const NkUiTextStyle *style,
                          float max_width);
/* The text size the viewport set (1.0 at 100 %). Layout units are unchanged by
   it: only type grows, so a screen that reserves room for a run of text in
   logical px reserves it from the text's own measurements, not a constant. */
float nk_ui_text_scale(const NkUi *ui);
/* Device pixels per layout unit, including the small-window fit. */
float nk_ui_density(const NkUi *ui);
/* The width the layout has (NkUiScale.logical_w for the last viewport set). */
float nk_ui_layout_width(const NkUi *ui);
float nk_ui_layout_height(const NkUi *ui);
/* Screen-owned cache attached to a UI instance: freed automatically on
   nk_ui_destroy or when replaced with NULL. */
void *nk_ui_screen_cache(const NkUi *ui);
void nk_ui_set_screen_cache(NkUi *ui, void *cache, void (*destroy)(void *cache));
/* The screen cache when it was set with `destroy`, else NULL, and its release likewise: a
   screen reads and frees only its own cache, never another screen's (#5031). */
void *nk_ui_screen_cache_of(const NkUi *ui, void (*destroy)(void *cache));
void nk_ui_free_screen_cache_of(NkUi *ui, void (*destroy)(void *cache));
/* Report a fatal screen-cache allocation or limit failure through report_error
   and drop the current frame rather than drawing partial content. */
void nk_ui_report_screen_cache_error(NkUi *ui);
/* How wide `text` lays out in `style` on one line, in layout units, at the
   current text size and after the host's display rules. */
float nk_ui_text_width(const NkUi *ui, const char *text, const NkUiTextStyle *style);
/* Whether the text backend can draw `codepoint` in `font`: its covers answer, or, for a backend
   without one, whether the character alone shapes to glyphs that all rasterise. A host asks
   before it shows words that are not its own, to put a box where a character would be left
   out. */
bool nk_ui_text_covers(const NkUi *ui, int font, uint32_t codepoint);
/* The logical height one line of `style` lays out in at the current text size,
   or at `text_scale` (nk_ui_text_scale_for_viewport) for a host that works out a
   layout before it has a frame. */
float nk_ui_line_height(const NkUi *ui, const NkUiTextStyle *style);
float nk_ui_line_height_at(const NkUiTextStyle *style, float text_scale);
/* The height for a component designed `height` px tall around one line of
   `style` (a button, chip, badge, tab, bar or row): `height` while the line
   fits with a quarter of a line free above and below, else that much. At 100 %
   text and smaller it is always `height`. */
float nk_ui_line_box(const NkUi *ui, float height, const NkUiTextStyle *style);
/* An empty element that takes space (a spacer or a fixed gap). */
void nk_ui_spacer(NkUi *ui, NkUiId id, NkUiSizing width, NkUiSizing height);
/* Draws the focus ring around element `id` this frame, outside its bounds, with
   the ring radius following the element's own corner radius. The widgets call it
   for their focused control; a screen calls it for custom focusable containers. */
void nk_ui_focus_ring(NkUi *ui, NkUiId id, float corner_radius);
/* Consumes the first queued press of `type` (for example NK_UI_EV_TAB from the
   shoulder buttons or Q/E, NK_UI_EV_MENU, NK_UI_EV_OPTIONS) and returns true;
   dir, when not NULL, receives its direction. Screens call it for the actions
   their prompt bar names that are not a focused control's activation. */
bool nk_ui_take_event(NkUi *ui, NkUiEventType type, NkUiNavDir *dir);
/* Theme the frame was created with (a copy owned by ui). */
const NkUiTheme *nk_ui_theme(const NkUi *ui);
/* Draws the next frames with this theme (copied; NULL is N1). The launcher's colour theme
   (src/player/ui/launcher_themes.h) sets it between frames. */
void nk_ui_set_theme(NkUi *ui, const NkUiTheme *theme);
/* The prompt-glyph style in the current preferences. */
NkUiPromptStyle nk_ui_prompt_style(const NkUi *ui);
/* NkUiPrefs.touch: the last press was a touch. */
bool nk_ui_touch_input(const NkUi *ui);
/* A small control's height: 34 px for a pointer or a pad, a normal control's 44 px for a finger. */
float nk_ui_small_height(const NkUi *ui);
/* A tap on a prompt bar's Back in touch mode, once per tap, read after nk_ui_end. Hosts
   route Back outside the frame (a route stack), so the host gives it as it gives the
   system's Back. The bar's other actions reach the screen as the next frame's events,
   the ones their keys make (nk_ui_take_event). */
bool nk_ui_take_prompt_back(NkUi *ui);
/* Glyph images for the prompt bar (an NkUiPromptImages from nk_ui_input.h,
   which must outlive every frame drawn with it); NULL returns to the
   geometric glyphs. */
struct NkUiPromptImages;
void nk_ui_set_prompt_images(NkUi *ui, const struct NkUiPromptImages *images);

/* Before begin, keep the outgoing page for a slide. Only the incoming layout takes input. */
typedef struct {
    float x, y, zoom, alpha;
    NkUiId mark, divider;
} NkUiPage;
void nk_ui_pages(NkUi *ui, bool change, NkUiPage out, NkUiPage in, NkUiRect mark_from,
                 float glide, float level);

/* Launcher-only custom element. Returns true when the waves were queued for the
   frame. Returns false, and draws nothing, on an overlay host (rejected by
   design, not an error), with no open frame, with an empty or non-finite rect,
   or with an unknown tint_index. rect is in logical UI pixels. */
bool nk_ui_waves_element(NkUi *ui, NkUiId id, NkUiRect rect, unsigned tint_index);

/* Launcher-only backdrop: `picture` cover-fitted over rect (logical px), drawn over
   the waves and under the layout, beneath a scrim of the page colour that keeps
   every text colour at the contrast the waves allow (nk_ui_backdrop_scrim). While
   `shown` it fades in over NK_UI_MOTION_SLOW, and once not shown it fades out; a
   different picture starts from nothing. A frame that does not call it drops it.
   Returns true while it is drawn. Returns false, and draws nothing, on an overlay
   host, with no open frame, an unusable picture or an empty rect, and under Reduce
   motion, where the backdrop is left out altogether: it is decoration. */
struct NkUiImage;
bool nk_ui_backdrop(NkUi *ui, NkUiId id, NkUiRect rect, const struct NkUiImage *picture,
                    bool shown);
/* The scrim alpha the backdrop is drawn under at `fade` (0-1, eased): enough that a
   white picture, over waves at their brightest, stays as dark as the waves' limit
   (NK_UI_WAVES_LUMINANCE_MAX), so contrast holds through the fade too. */
float nk_ui_backdrop_scrim(float fade);

/* Finishes the frame and returns its draw list, or NULL when the frame failed.
   The list is owned by ui and is valid until the next nk_ui_begin or
   nk_ui_destroy. Render it with nk_ui_sdlr_render (backend/nk_ui_sdlr.h), or
   with nk_ui_vk_prepare outside a render pass and nk_ui_vk_render inside one
   (backend/nk_ui_vk.h); NkUiDrawList itself is defined in nk_ui_draw.h and is
   opaque to hosts that only forward it. */
const NkUiDrawList *nk_ui_end(NkUi *ui);

/* A 64-bit digest of everything a list draws: each command's kind, box, clip and colour,
   the vertices and indices, a text run's bytes, font and size, a waves command's phases
   and colours, and an image's serial and size (a new serial is taken whenever its pixels
   change). Lists with the same digest draw the same pixels at the same window size, so a
   host that draws only when something changed (the launcher, #4027) compares digests.
   0 for NULL. */
uint64_t nk_ui_draw_list_digest(const NkUiDrawList *list);
bool nk_ui_next_wake(const NkUi *ui, double *at_s);
/* The display's own frame in seconds, which a motion is drawn at; 0 (the start) is
   NK_UI_MOTION_FRAME. nk_ui_frame_wait_s is what is left of it at now_s, counted from the start
   of the last frame (nk_ui_begin's now_s), so the time spent drawing is not waited again. */
void nk_ui_set_frame_period(NkUi *ui, double period_s);
double nk_ui_frame_wait_s(const NkUi *ui, double now_s);
/* How long a host may wait for input before it draws the next frame, at most
   idle_s: the rest of the display's frame (nk_ui_frame_wait_s) while something moves
   (nk_ui_in_motion), until the waves' next step (nk_ui_next_wake) while they
   play, none while a tapped prompt waits for the next frame, else idle_s. now_s
   is on the clock the frames are drawn with. */
double nk_ui_wait_s(const NkUi *ui, double now_s, double idle_s);
/* Scroll containers. nk_ui_scroll_to moves container id so the content shows
   from `offset` down (clamped to the content), from this frame on when called
   before the container opens; a container that has not opened yet starts
   there. nk_ui_scroll_state gives where the container is now, after this
   frame's scrolling, and its content and height from the last layout (false
   before it was laid out). nk_ui_scroll_in_motion says a container moved this frame, by
   wheel, stick, drag or momentum: a host that waits for input between frames draws
   the next one soon instead. */
void nk_ui_scroll_to(NkUi *ui, NkUiId id, float offset);
bool nk_ui_scroll_state(const NkUi *ui, NkUiId id, NkUiScrollState *out);
/* Where element id is on the window in logical px by the last layout, scrolled where its
   scroll containers put it (a scroll container's own rect is the part of it that shows);
   false before it was laid out. A screen that scrolls a group into view uses it. */
bool nk_ui_element_rect(const NkUi *ui, NkUiId id, NkUiRect *out);
/* Whether container id, opened in this frame, was not laid out in the last one: a page the
   player has just come to, or come back to. */
bool nk_ui_appeared(const NkUi *ui, NkUiId id);
/* Where the pointer is, in logical px, while it points: over the window and moved, or held
   there, since the last key or pad press. False otherwise. */
bool nk_ui_pointer_at(const NkUi *ui, float *x, float *y);
/* Where a press ended in this frame, in logical px: the end of a drag. A lifted finger points
   nowhere (nk_ui_pointer_at is false), but its drag ends where it was lifted. With several
   lifts in one frame it is the first, as a drag began in an earlier frame. False when no press
   ended and when the system cancelled the touch. */
bool nk_ui_pointer_lift(const NkUi *ui, float *x, float *y);
bool nk_ui_scroll_in_motion(const NkUi *ui);
/* The player moved scroll container id in this frame's nk_ui_begin: the wheel, the right
   stick, a drag (a held pointer that has moved content more than 8 px since its press) or the
   momentum a drag leaves. Clay pulling the container back inside
   content that became shorter, nk_ui_scroll_to and focus brought into view are not the
   player's scrolling. A screen that follows new content until the player scrolls away tells
   the two apart by it. */
bool nk_ui_scrolled_by_player(const NkUi *ui, NkUiId id);
/* Something on screen is still moving: a scroll container, or a transition
   (NkUiStyle.transition) that has not reached its end. A host draws the next
   frame soon, at its display rate, instead of waiting for input. */
bool nk_ui_in_motion(const NkUi *ui);
/* Every control the last frame registered had its laid-out place, so the next
   frame runs a move, a Tab or a pointer hit at once. After a screen's first
   frame this is false, and nk_ui_begin holds such input one frame for the
   laid-out focus graph. */
bool nk_ui_laid_out(const NkUi *ui);
/* Every NK_UI_BUTTON_FINAL button drawn on the last frame would accept a press
   begun now (nk_ui_push_event dates one by the later of nk_ui_begin and
   nk_ui_input_read). False when one is still inside NK_UI_FINAL_WAIT_S, or when
   the page drew more than NK_UI_FINALS of them. */
bool nk_ui_finals_ready(const NkUi *ui);
/* Clay's layout inspector (Clay_SetDebugModeEnabled), for developer mode: a
   panel down the window's right side that lists the layout and outlines the
   element under the pointer. Clay narrows the layout by the panel's width, so
   a screen sized from the window's own width runs on under the panel. Set
   between frames. */
void nk_ui_set_layout_debug(NkUi *ui, bool enabled);
/* Whether the inspector is on. Its panel has its own close button, which turns
   it off in the frame it is clicked; a host that asks for the inspector reads
   this after nk_ui_end, so it does not turn the panel on again. */
bool nk_ui_layout_debug(const NkUi *ui);
NkUiId nk_ui_focused(const NkUi *ui);
/* Whether the input of this frame moved the focus, also when it came back to the same control. */
bool nk_ui_focus_moved(const NkUi *ui);
/* Whether a press (a key, a button, a click or a tap) waits for the next frame to act. A host that
   answers input itself draws that frame before it takes more: what Back, a shortcut or a page turn
   shows does not have the control the press was made on. */
bool nk_ui_press_waits(const NkUi *ui);
/* Whether the mouse button or a finger is down. A page that scrolls a list by itself, to show
   the row that took the focus or to settle it, waits until this is false: under a held press the
   row would leave the pointer and lose its click, and a drag would be pulled back. Focus that
   nk_ui_focus gives while a control is held down is scrolled into view at the release too. */
bool nk_ui_pointer_held(const NkUi *ui);
/* The up or down move of this frame's nk_ui_begin that found no control that way, else
   NK_UI_DIR_NONE. A card whose words scroll above its buttons scrolls by it, so the arrow keys
   and a D-pad reach them too, not only the wheel, a drag and the right stick (#6056). */
NkUiNavDir nk_ui_move_ended(const NkUi *ui);
/* Whether something floats over rect (logical px) in the last frame: it declared a modal card
   (nk_ui_begin_modal), or an overlay (nk_ui_begin_overlay) laid out over any part of rect.
   Read after nk_ui_end. */
bool nk_ui_floating_over(const NkUi *ui, NkUiRect rect);
/* Whether the last frame showed its scroll containers at rest: none moved in it
   (nk_ui_scroll_in_motion) and none waits for the next frame to bring the focus into view
   (a move, or a layout that moved the focused control). Read after nk_ui_end. */
bool nk_ui_scroll_settled(const NkUi *ui);
/* The host shows the next frame in place of the last one. The focus ring is then drawn where that one
   puts it: it does not glide there from a place nobody saw. */
void nk_ui_last_frame_unseen(NkUi *ui);
/* Focuses control id. Id 0 drops the focus, and what the active scope
   remembers, so the frame ends on the scope's default control. The control is
   brought into view, except on a page that is opening (nk_ui_open_page). */
void nk_ui_focus(NkUi *ui, NkUiId id);
/* nk_ui_focus on the page that is already shown: a press that still waits stays with the control
   that had the focus. A page that opens uses nk_ui_focus, so the press is the new page's. */
void nk_ui_focus_on_page(NkUi *ui, NkUiId id);
/* nk_ui_focus_on_page for a list that draws only the rows near the screen: the player scrolled it
   away from the row that had the focus, and a row on the screen takes it. Nothing scrolls to it. */
void nk_ui_focus_scrolled(NkUi *ui, NkUiId id);
/* Gives the presses that wait for control from[i] to control to[i], or drops them when that is 0:
   the rows of a list moved, and a press is meant for what its row showed when it was made. Called
   before the focus moves. */
void nk_ui_move_presses(NkUi *ui, const NkUiId *from, const NkUiId *to, size_t count);
/* nk_ui_focus for a page the player comes back to: the control they left it by, or the one
   they made there, is brought into view even while the page opens. */
void nk_ui_focus_return(NkUi *ui, NkUiId id);
size_t nk_ui_dump(const NkUi *ui, char *out, size_t cap);

/* ---- What a screen reader is told (#2748) -------------------------------------
   The launcher's last frame as a list, in the order it was drawn: every control that takes
   focus, and the text around them. A host gives it to the system's screen reader (the
   player's is src/player/ui/player_ui_access.c); a test reads it without one. The words come
   from the calls that draw the page. An overlay host keeps no list. */
typedef enum {
    NK_UI_ACCESS_TEXT = 0,  /* text outside any control: never focused */
    NK_UI_ACCESS_BUTTON,
    NK_UI_ACCESS_SWITCH,
    NK_UI_ACCESS_TAB
} NkUiAccessRole;

typedef struct {
    NkUiId id;
    NkUiAccessRole role;
    bool enabled;   /* it can be used now */
    bool focusable; /* a dimmed control may take focus and still not be enabled */
    bool on;        /* a switch that is on, or the tab whose page shows */
    NkUiRect rect;  /* the part its scroll container shows, in logical px (a text's is the box
                       it stands in); 0 wide and high when none of it shows */
} NkUiAccessItem;

/* A control is read with the text drawn in it, part by part. Where that is not enough (its
   name stands beside it, is cut to fit, or is a mark such as "-"), the screen gives the words
   after drawing it: set replaces them all, add puts one more part after them. Words for a
   control this frame did not register, and empty ones, are ignored. */
void nk_ui_access_set(NkUi *ui, NkUiId id, const char *words);
void nk_ui_access_add(NkUi *ui, NkUiId id, const char *words);
/* Control `id` is a switch, or a tab, in this state. nk_ui_toggle_content and
   nk_ui_section_tabs say so themselves. */
void nk_ui_access_switch(NkUi *ui, NkUiId id, bool on);
void nk_ui_access_tab(NkUi *ui, NkUiId id, bool shown);
/* Control `id` takes focus but cannot be used now: the screen dims it and ignores its press. */
void nk_ui_access_dim(NkUi *ui, NkUiId id);

/* The list, read between frames (while a frame is open it is empty). nk_ui_access_item is
   false past its end. nk_ui_access_words writes an item's parts joined by ", ", a line break
   in them as a space, cut before a whole character when cap is too small; it returns the
   length the whole text has. */
size_t nk_ui_access_count(const NkUi *ui);
bool nk_ui_access_item(const NkUi *ui, size_t index, NkUiAccessItem *out);
size_t nk_ui_access_words(const NkUi *ui, size_t index, char *out, size_t cap);
/* Focuses control `id` for a screen reader and, with `press`, activates it in the next frame,
   as its key would. False, and nothing is done, for a control that is gone or disabled. */
bool nk_ui_access_focus(NkUi *ui, NkUiId id, bool press);

#ifdef __cplusplus
}
#endif

#endif /* NK_UI_H */
