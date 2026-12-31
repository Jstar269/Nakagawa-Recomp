/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef NK_UI_WIDGETS_H
#define NK_UI_WIDGETS_H

/* The component set of the player's design system (docs/PLAYER_UI_DESIGN.md):
   buttons, game cards, status pills, badges, section headers, the top bar and
   the prompt bar, plus the vector-art element the brand mark and placeholder art
   are drawn with. Every component takes its colours and sizes from the theme
   tokens in nk_ui_theme.h; screens compose them and never pick raw colours. */

#include "nk_ui.h"
#include "nk_ui_input.h"
#include "nk_ui_theme.h"

/* ---- Core seam ------------------------------------------------------------ */
/* Focusable controls register their previous-frame Clay bounds so nk_ui can
   move focus before the next screen is built. */
void nk_ui_register_button(NkUi *ui, NkUiId id, uint32_t flags);
/* The same, naming where an up and a down move from `id` land (0: the nearest control that
   way, as usual). A full-width row beside a strip of small controls names the one it means,
   such as a tab strip's active tab, because the nearest by position may be another. A named
   control is taken even when its container has it scrolled out of view (it is then scrolled
   into view); it is ignored, and the move goes by position, only when it is missing,
   disabled, pointer-only or in another focus scope. */
void nk_ui_register_button_between(NkUi *ui, NkUiId id, uint32_t flags, NkUiId up,
                                   NkUiId down);
/* After `id` registers this frame, names where a left and a right move from it land (0: the
   nearest control that way, as usual), on the same terms as up and down above: two columns
   of rows pair a row with the one beside it even where a wrapped name sets them unevenly. */
void nk_ui_focus_beside(NkUi *ui, NkUiId id, NkUiId left, NkUiId right);
/* After `id` registers this frame, says that a press on it changes a setting: focus never goes
   to it by itself when the focused control disappears or turns off (#5914). A switch and a
   control that owns left and right say it themselves. */
void nk_ui_focus_changes(NkUi *ui, NkUiId id);
/* After `id` registers this frame, names an element around it, such as its card, that focus
   moved to `id` brings into view with it: the whole element where the window allows, else `id`
   and as much of the element above it as fits (#4521). A click shows `id` alone. */
void nk_ui_focus_shows(NkUi *ui, NkUiId id, NkUiId context);
bool nk_ui_button_focused(const NkUi *ui, NkUiId id);
/* The pointer is over control `id` and was the last input (a key or a pad button
   hides hover until the pointer moves). A control under a dialog, or a disabled
   one, is never hovered. Hover is a look only: it never moves focus. */
bool nk_ui_hovered(const NkUi *ui, NkUiId id);
/* Hovered, with the primary button held since it went down on `id`. */
bool nk_ui_pressed(const NkUi *ui, NkUiId id);
/* Opens a modal card: a container that floats centred over the one it is
   declared in, above the page (a Clay floating element), and keeps the pointer
   from what is under it. Close it with nk_ui_end_container. */
bool nk_ui_begin_modal(NkUi *ui, NkUiId id, const NkUiLayout *layout, const NkUiStyle *style);
/* Opens an overlay: a container that floats at the top left of the one it is declared in (the
   window, when no container is open), over the page, the dialogs and the focus ring at level
   z (raised above the ring when lower), and lets the pointer through to what is under it. It
   holds nothing focusable. Close it with nk_ui_end_container. */
/* A badge on its parent, clipped by the same scroll area. */
bool nk_ui_begin_decoration(NkUi *ui, NkUiId id, const NkUiLayout *layout);
bool nk_ui_begin_overlay(NkUi *ui, NkUiId id, const NkUiLayout *layout, const NkUiStyle *style,
                         int16_t z);
/* True once, on the frame an ACTIVATE press reaches the focused control `id`. */
bool nk_ui_take_activation(NkUi *ui, NkUiId id);
/* Label colour of a button with these flags. */
uint32_t nk_ui_button_text_rgba(const NkUi *ui, uint32_t flags);
/* The type role of a button's label with these flags. */
NkUiTypeRole nk_ui_button_role(uint32_t flags);
/* The layout and resting style nk_ui_button gives a button with these flags, for a
   control drawn as one that nk_ui_button cannot draw itself. */
void nk_ui_button_configuration(const NkUi *ui, uint32_t flags,
                                NkUiLayout *layout, NkUiStyle *style);

/* How wide nk_ui_button lays out a button with this label and these flags when
   it fits its label (no NK_UI_BUTTON_GROW room), at the current text size. A
   screen that gives buttons a fixed column sizes the column from it. */
float nk_ui_button_width(NkUi *ui, const char *label, uint32_t flags);

/* The label ends in the state word. Pass NULL for just ON or OFF. Rows that
   already own focus and activation add only the contents, never a second stop. */
#define NK_UI_TOGGLE_WIDTH 46.0f
float nk_ui_toggle_width(NkUi *ui, const char *label);
void nk_ui_toggle_content(NkUi *ui, NkUiId id, const char *label, bool on, bool disabled);
bool nk_ui_toggle(NkUi *ui, NkUiId id, const char *label, bool on, uint32_t flags);
bool nk_ui_toggle_between(NkUi *ui, NkUiId id, const char *label, bool on, uint32_t flags,
                          NkUiId up, NkUiId down);
/* Names what switch id stands for, just before the switch in every frame, where one id serves
   several things (a row of a paged list). When the subject changes the switch is drawn at its
   end at once: another cheat's state is not a change to slide to. */
void nk_ui_toggle_subject(NkUi *ui, NkUiId id, uint32_t subject);

/* A stable child id for the k-th part of component `id`. */
NkUiId nk_ui_child_id(NkUiId id, uint32_t k);

/* ---- Vector art ------------------------------------------------------------ */
#define NK_UI_SHAPE_MAX_POINTS 8u

typedef enum {
    NK_UI_SHAPE_RECT = 1,   /* v = x, y, w, h; radius rounds it */
    NK_UI_SHAPE_CIRCLE,     /* v = cx, cy, r */
    NK_UI_SHAPE_POLY,       /* v = count convex points, x then y */
    NK_UI_SHAPE_RING        /* v = cx, cy, r, stroke */
} NkUiShapeKind;

typedef struct {
    NkUiShapeKind kind;
    uint32_t rgba;
    float radius;
    unsigned count;
    float v[NK_UI_SHAPE_MAX_POINTS * 2u];
} NkUiShape;

/* Shapes in a view box, drawn "contain"-fitted and centred in the element. The
   shapes array must outlive the frame (static art does). */
typedef struct {
    float view_x;
    float view_y;
    float view_w;
    float view_h;
    const NkUiShape *shapes;
    size_t count;
} NkUiShapeArt;

/* One top bar per frame. The host supplies the readings and consumes the build button. */
typedef struct {
    bool has_page, dialog; /* the last page is available, this frame draws over it */
    bool compact, battery, charging, open_queue;
    bool still; /* Performance mode: no wave behind a page */
    int charge, progress; /* negative when the percentage is unknown */
    NkUiId build;
    char clock[32];
    int year, month, day;
    bool twelve_hour;
    NkUiShape ring[48], cell[5];
} NkUiBarStatus;

void nk_ui_bar_build(NkUi *ui, NkUiBarStatus *bar, const char *percent);
NkUiBarStatus *nk_ui_bar_status(NkUi *ui);

bool nk_ui_shapes(NkUi *ui, NkUiId id, NkUiSizing width, NkUiSizing height,
                  const NkUiShapeArt *art);

/* As above, with a single foreground colour for a monochrome sign. */
void nk_ui_symbol(NkUi *ui, NkUiId id, const NkUiShapeArt *art, float size, uint32_t rgba);

/* Decoded images in one element: `cover` fills it (cropped to the element),
   then `contain` is fitted inside contain_scale (0..1; 0 means 1) of it,
   centred. Either may be NULL. The images must outlive the frame's list. */
typedef struct {
    const NkUiImage *cover;
    const NkUiImage *contain;
    float contain_scale;
} NkUiImageArt;

/* Static page layers are drawn behind the normal layout. A scene is
   anchored on the right and fades into paper on the reading side. */
/* A picture over art, clipped to view, that gives way to the paper where the text lies. */
void nk_ui_page_scene(NkUi *ui, NkUiId id, NkUiRect view, NkUiRect art, uint32_t paper,
                      const NkUiImage *scene, NkUiSceneShade shade);
void nk_ui_page_background(NkUi *ui, NkUiId id, NkUiRect rect, uint32_t paper,
                           const NkUiImage *scene, bool shelf);
bool nk_ui_disc_icon(NkUi *ui, NkUiId id, float width, float height,
                     const NkUiImage *icon, const NkUiImage *grey, int percent);
bool nk_ui_high_contrast(const NkUi *ui);

/* A picture is one nk_ui custom element, not a Clay image element: it layers a
   cover picture (filling the element, cropped) under a contain picture
   (fitted whole, centred, at contain_scale), both snapped to whole device
   pixels. Clay's image element holds one picture, has no cover fit, and keeps
   an aspect ratio by deriving the height from the width only, so it could not
   draw these without the same fitting in every backend. */
bool nk_ui_image_art(NkUi *ui, NkUiId id, NkUiSizing width, NkUiSizing height,
                     const NkUiImageArt *art);

/* Project-drawn art. The N1 mark is the brand's Block & Branch; the showcase
   pictures belong to the project's own demo programs. No game or console art. */
typedef enum {
    NK_UI_ART_NONE = 0,          /* a placeholder box with a label */
    NK_UI_ART_SHOWCASE_SCENE,    /* the lit cube of the 3D showcase demo */
    NK_UI_ART_SHOWCASE_BREAKOUT  /* bricks, ball and paddle of the Breakout demo */
} NkUiArtKind;

const NkUiShapeArt *nk_ui_art_n1_mark(void);
const NkUiShapeArt *nk_ui_art_picture(NkUiArtKind kind);
/* A dark tint for a title's art panel, picked from the title's id so every
   card keeps its colour between runs. */
uint32_t nk_ui_art_tint(const char *key);

/* The app icon: the N1 mark on a rounded ink tile, `size` px square (16-256),
   written as straight-alpha RGBA bytes, `stride` bytes per row, top row first.
   tools/make_app_icon.py draws the Windows .ico with the same rules. Returns
   false, writing nothing, for a size out of range or a short stride. */
#define NK_UI_APP_ICON_MIN 16
#define NK_UI_APP_ICON_MAX 256
bool nk_ui_app_icon_rgba(int size, unsigned char *rgba, size_t stride);

/* ---- Prompt glyphs ---------------------------------------------------------- */
/* One prompt glyph in the current prompt style, `height` px tall (24 in bars): the button
   that does `action` now, NkUiPrefs.confirm_east included. */
bool nk_ui_prompt_glyph(NkUi *ui, NkUiId id, NkUiPromptAction action, float height);
/* The width nk_ui_prompt_glyph lays that glyph out at, in the current prompt style. */
float nk_ui_prompt_glyph_size(const NkUi *ui, NkUiPromptAction action, float height);
/* One glyph in `style`, whatever the current one, for a binding shown in its own
   device's set (#1299): always the button `action` stands for, CONFIRM the south one. A non-NULL `label` is drawn as given in place of the action's
   own text (a key's legend on a keycap, a pad button's name on a pill) and keeps the
   project-drawn form; without one the style's image is used when the host set one. */
bool nk_ui_prompt_glyph_in(NkUi *ui, NkUiId id, NkUiPromptStyle style, NkUiPromptAction action,
                           const char *label, float height);
/* A prompt-bar action tapped in touch mode: its key's event in the next frame, or, for
   Back, nk_ui_take_prompt_back. Confirm and Move are ignored. */
void nk_ui_prompt_tap(NkUi *ui, NkUiPromptAction action);

/* ---- Text helpers ------------------------------------------------------------ */
/* ASCII letters upper-cased into frame storage (labels and chips are caps). */
const char *nk_ui_caps(NkUi *ui, const char *text);
void nk_ui_text_role(NkUi *ui, NkUiId id, const char *text, NkUiTypeRole role,
                     uint32_t rgba);
/* An eyebrow: the small tracked caps line that names a section. */
void nk_ui_eyebrow(NkUi *ui, NkUiId id, const char *text);

/* ---- Wrapping rows ---------------------------------------------------------------- */
/* A row of controls that carries on in a new row under it when the next one would
   run past `width` (the room across, in layout units), as a line of text wraps.
   The first row is container `id` with the given layout, exactly as a plain row
   would be, so a row that fits is laid out as before; each further row is a
   sibling under it with the same layout and a child id of `id`. Call
   nk_ui_flow_item with each item's width before drawing it, and nk_ui_flow_end
   after the last. */
typedef struct {
    NkUiId id;
    NkUiLayout layout;
    float width;
    float used;      /* this row's width so far; < 0 before its first item */
    uint32_t rows;   /* rows opened */
    bool open;       /* a row is open now */
} NkUiFlowRow;

bool nk_ui_flow_begin(NkUi *ui, NkUiFlowRow *flow, NkUiId id, const NkUiLayout *row,
                      float width);
void nk_ui_flow_item(NkUi *ui, NkUiFlowRow *flow, float item_width);
void nk_ui_flow_end(NkUi *ui, NkUiFlowRow *flow);

/* ---- Containers --------------------------------------------------------------- */
/* A card: raised surface, hairline edge, tile radius. Returns true when opened;
   close it with nk_ui_end_container. */
bool nk_ui_card_begin(NkUi *ui, NkUiId id, NkUiSizing width, NkUiSizing height,
                      float gap);
/* A 1 px hairline across (horizontal) or down the parent. */
void nk_ui_divider(NkUi *ui, NkUiId id, bool horizontal);

/* ---- Chips ---------------------------------------------------------------------- */
/* Status pill: marker and word in the status colour on a raised chip. The word is
   shown in caps. marker may be NULL. */
void nk_ui_status_pill(NkUi *ui, NkUiId id, const char *marker, const char *word,
                       uint32_t rgba);
/* Plain tag chip (muted text), e.g. YOUR DISC. */
void nk_ui_tag(NkUi *ui, NkUiId id, const char *text);
/* Badge over title art: micro caps on a translucent scrim. */
void nk_ui_badge(NkUi *ui, NkUiId id, const char *text);

/* ---- Bars ------------------------------------------------------------------------- */
typedef struct {
    const char *label;
    bool active;
    NkUiId id;      /* nonzero: the tab is focusable and can be activated */
    NkUiId down;    /* nonzero: the control a Down move from the tab lands on, where the
                       nearest one below it is not the next one to a person (the first row
                       of the list under the strip; nk_ui_register_button_between) */
} NkUiSection;

/* Top bar: brand mark and wordmark, section tabs with an accent underline on the
   active one, and the input chip on the right. Returns the index of the section
   the user chose this frame (a focused tab activated, or L / R from the active
   one), or -1. */
int nk_ui_top_bar(NkUi *ui, NkUiId id, const NkUiSection *sections, size_t count,
                  const char *input_label, bool input_active);
/* A horizontal set of focusable tabs with the top bar's active underline and
   shoulder-button navigation. `height` is the tab strip's logical height. */
int nk_ui_section_tabs(NkUi *ui, NkUiId id, const NkUiSection *sections, size_t count,
                       float height);

typedef struct {
    NkUiPromptAction action;
    const char *label;
} NkUiPromptItem;

/* Prompt bar: a one-line hint on the left and glyph + label prompts on the right. In touch
   mode (NkUiPrefs.touch) every action but Confirm and Move is a button with its label
   instead, and a tap on it does what the action's key does (nk_ui_prompt_tap). */
void nk_ui_prompt_bar(NkUi *ui, NkUiId id, const char *hint,
                      const NkUiPromptItem *items, size_t count);
/* Whether `hint` fits on the prompt bar's one line beside these prompts, at the current text
   size and window. A screen whose hint would end in an ellipsis there can show it on its own
   page instead (#5002). An empty hint fits. */
bool nk_ui_prompt_bar_hint_fits(NkUi *ui, const char *hint, const NkUiPromptItem *items,
                                size_t count);

/* The input chip text for the current prompt style. */
const char *nk_ui_input_label(NkUiPromptStyle style);
/* The input chip text for the active input: TOUCH in touch mode, else the prompt
   style's (nk_ui_input_label). */
const char *nk_ui_input_chip_label(const NkUi *ui);

/* ---- Dialogs and progress ---------------------------------------------------------- */
/* A dialog card: raised surface, strong edge, dialog radius, the padding and gap
   below. Close it with nk_ui_end_container. A page that sizes its content to the
   card reads these instead of copying them. */
#define NK_UI_DIALOG_PAD_TOP 26.0f
#define NK_UI_DIALOG_PAD_RIGHT 28.0f
#define NK_UI_DIALOG_PAD_BOTTOM 22.0f
#define NK_UI_DIALOG_PAD_LEFT 28.0f
#define NK_UI_DIALOG_GAP 14.0f /* between the card's blocks */
/* In a card held to less than NK_UI_DIALOG_TIGHT_BELOW px, what a 960 x 544 window gives at a
   200 % display scale, that spacing would take a third of the room from the words and the
   buttons (#6056): it is tight there. nk_ui_dialog_space gives the spacing of a card held to
   max_height px (0: no limit). */
#define NK_UI_DIALOG_TIGHT_BELOW 260.0f
typedef struct {
    float top;    /* the padding above and below the card's content */
    float bottom;
    float gap;    /* between the card's blocks */
} NkUiDialogSpace;
NkUiDialogSpace nk_ui_dialog_space(float max_height);
bool nk_ui_dialog_begin(NkUi *ui, NkUiId id, float width);
/* The same card at most max_height px tall (0: no limit); content past that
   scrolls inside it, and a control that takes focus there scrolls into view. */
bool nk_ui_dialog_begin_scroll(NkUi *ui, NkUiId id, float width, float max_height);
/* A card whose foot stays in view (#4817): `body` holds what scrolls when the card is taller
   than max_height, and what follows nk_ui_dialog_foot, the card's buttons, keeps its whole
   height under it. The two look like one card (nk_ui_dialog_begin_scroll's) and need no last
   layout, so the first frame is right. Call nk_ui_dialog_foot once, with the same max_height,
   and end two containers. */
bool nk_ui_dialog_begin_footed(NkUi *ui, NkUiId id, NkUiId body, float width, float max_height);
bool nk_ui_dialog_foot(NkUi *ui, NkUiId id, float max_height);
/* A 6 px progress track `width` px wide: fraction 0..1 fills it in accent; a
   negative fraction is indeterminate, a sweeping segment driven by phase_s
   (pass 0 under reduced motion to hold it still). */
void nk_ui_progress_bar(NkUi *ui, NkUiId id, float width, float fraction, double phase_s);
/* Where the indeterminate segment starts, 0..travel px: it goes out and back
   every 2.4 s, slowing at both ends. A phase of 0 holds it at the start. */
float nk_ui_progress_sweep_offset(float travel, double phase_s);

/* ---- Game card ------------------------------------------------------------------- */
typedef struct {
    const char *title;
    const char *disc_id;
    const char *status_marker;
    const char *status_word;
    uint32_t status_rgba;
    const char *badge;        /* NULL: YOUR DISC */
    const char *badge_right;  /* a second badge at the art's top right (ACE); NULL: none */
    NkUiArtKind art;
    const char *art_key;      /* picks the art tint; NULL uses disc_id */
    const NkUiImage *icon;    /* the disc's ICON0.PNG, when read; NULL keeps the placeholder */
    float width;
    bool muted_title;         /* an unsupported entry */
    const char *note_badge;   /* a badge at the art's top right, before badge_right, naming a
                                 note the title's page explains; NULL: none. The card keeps
                                 its size either way. */
    float height;
    const NkUiImage *grey;
    bool needs_setup, building, list, solo;
    int percent;
    float art_height;
    NkUiShapeArt mark;
} NkUiTileSpec;

bool nk_ui_tile(NkUi *ui, NkUiId id, const NkUiTileSpec *spec);
float nk_ui_tile_body_height(float text_scale);
float nk_ui_tile_caption_height(NkUi *ui, const NkUiTileSpec *tile);

/* Title-page hero: the art panel at 480:272 with its caption row. With the
   disc's PIC1.PNG it fills the art area; with only its ICON0.PNG the icon sits
   centred; with neither, the placeholder. */
void nk_ui_hero(NkUi *ui, NkUiId id, NkUiArtKind art, const char *art_key,
                const NkUiImage *icon, const NkUiImage *picture,
                float width, const char *caption, const char *size_note);

#endif /* NK_UI_WIDGETS_H */
