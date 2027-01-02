/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef NK_UI_FOCUS_H
#define NK_UI_FOCUS_H

/* Focus graph for the nk_ui core.

   Pure C over rectangles: no Clay, no SDL, no allocation after
   nk_ui_focus_graph_create except when the entry lists grow. Each frame the
   screen registers its focusable elements (rect = last layout, in logical UI
   pixels), then asks the graph to move. The graph keeps the focused id and one
   remembered id per scope between frames. */

#include "nk_ui.h"

/* Entry flags. */
enum {
    NK_UI_FOCUS_DISABLED = 1u << 0,   /* registered (keeps its rect) but never focusable */
    NK_UI_FOCUS_ROW_MEMBER = 1u << 1, /* left/right stay in this entry's row: a move
                                         never jumps to another row, it just fails at the end */
    NK_UI_FOCUS_DEFAULT = 1u << 2,    /* preferred first focus when its scope activates
                                         with no remembered id */
    NK_UI_FOCUS_NO_DEFAULT = 1u << 3, /* never taken as a scope's first focus (a destructive
                                         action): reached only by moving to it */
    NK_UI_FOCUS_OWNS_HORIZONTAL = 1u << 4, /* left and right change this control (a segmented
                                              control, a slider): they never move focus off it */
    NK_UI_FOCUS_POINTER_ONLY = 1u << 5,    /* a pointer target inside a control that takes the keys
                                              (one choice in a row of choices): a press focuses
                                              it, but no move, Tab or first focus lands on it */
    NK_UI_FOCUS_NOT_FIRST = 1u << 6,   /* not a DEFAULT and never the nearest stand-in for a lost
                                          control (nk_ui_focus_end_frame) */
    NK_UI_FOCUS_CHANGES = 1u << 7,     /* a press changes a setting (a switch): not a stand-in for
                                          a lost control while the scope has another */
    /* Pass the two column bits through unchanged from the widget. */
    NK_UI_FOCUS_COLUMN_MASK = NK_UI_BUTTON_LEFT_COLUMN | NK_UI_BUTTON_RIGHT_COLUMN,
    NK_UI_FOCUS_READS = 1u << 8            /* a list to read, with no control of its own and often
                                              taller than its container: up and down scroll it
                                              through before they leave it at its ends. For keys
                                              only: no pointer press and no left or right move
                                              lands on it */
};

/* Scopes stack from the bottom: root, overlay, drawer, dialog. The highest scope that
   has an enabled entry this frame is the active scope and traps focus: directional
   moves, Tab and pointer hits never reach a lower scope. */
enum {
    NK_UI_SCOPE_ROOT = 0,
    NK_UI_SCOPE_OVERLAY = 1,
    NK_UI_SCOPE_DRAWER = 2,
    NK_UI_SCOPE_DIALOG = 3,
    NK_UI_FOCUS_MAX_SCOPES = 8
};

typedef struct {
    NkUiId id;          /* nonzero, unique within a frame */
    NkUiRect rect;      /* as laid out, including the current scroll offset */
    uint32_t flags;     /* NK_UI_FOCUS_* */
    uint32_t scope;     /* NK_UI_SCOPE_*; entries at or above NK_UI_FOCUS_MAX_SCOPES are rejected */
    NkUiId scroller;    /* 0, or the id of the registered scroll container that clips this entry */
    NkUiId up;          /* 0, or the entry an up move from this one lands on, whatever is nearer:
                           the first row under a tab strip names the strip's active tab. */
    NkUiId down;        /* the same for a down move. */
    NkUiId left;        /* the same for a left move: the row beside it in a second column,
                           which a wrapped name can set a little higher or lower. */
    NkUiId right;       /* the same for a right move. Any of the four is ignored, and the move
                           is by position, when that entry is missing, disabled, pointer-only
                           or in another scope; left and right also when this entry has
                           NK_UI_FOCUS_OWNS_HORIZONTAL. */
} NkUiFocusEntry;

/* A scroll container. viewport is its visible rect; scroll_y and content_h describe
   the current vertical scroll state (scroll_y is how far the content has moved up,
   0 at the top). Horizontal scrolling uses scroll_x and content_w; nk_ui registers
   vertical scrollers only today (scroll_x 0, content_w the viewport width), so a
   request's scroll_x stays 0 there and nk_ui applies scroll_y alone. parent is the scroll
   container this one sits in (a list inside a page that scrolls), 0 for none. */
typedef struct {
    NkUiId id;
    NkUiRect viewport;
    float scroll_x;
    float scroll_y;
    float content_w;
    float content_h;
    NkUiId parent;
} NkUiFocusScroller;

/* How deep scroll containers nest for bringing a control into view. */
#define NK_UI_FOCUS_SCROLL_DEPTH 4

/* A request, produced by a focus move, to set a container's scroll offsets so the
   newly focused entry is fully visible. The host applies it to its scroll state. */
typedef struct {
    NkUiId scroller;
    float scroll_x;
    float scroll_y;
} NkUiFocusScrollRequest;

typedef struct NkUiFocusGraph NkUiFocusGraph;

NkUiFocusGraph *nk_ui_focus_graph_create(void);
void nk_ui_focus_graph_destroy(NkUiFocusGraph *graph);
/* How far around an entry a scroll that brings it into view shows too (0 at creation;
   negative or not finite is taken as 0): the host's focus ring, drawn outside the entry's
   rect, is shown whole with it. A container scrolls no further than its content. */
void nk_ui_focus_set_reveal_margin(NkUiFocusGraph *graph, float margin);

/* Clears the registered entries and scrollers. Focus and scope memory persist. */
void nk_ui_focus_begin_frame(NkUiFocusGraph *graph);
/* Registers one entry. Declaration order is the Tab order. Returns false for a NULL
   argument, a zero or duplicate id, a non-finite or negative-size rect, a scope out
   of range, or out of memory. */
bool nk_ui_focus_register(NkUiFocusGraph *graph, const NkUiFocusEntry *entry);
/* Names where a left and a right move from `id`, registered this frame, land (0: by
   position). Returns false when `id` is not registered. */
bool nk_ui_focus_link_beside(NkUiFocusGraph *graph, NkUiId id, NkUiId left, NkUiId right);
/* Says that a press on `id`, registered this frame, changes a setting (NK_UI_FOCUS_CHANGES).
   Returns false when `id` is not registered. */
bool nk_ui_focus_mark_changes(NkUiFocusGraph *graph, NkUiId id);
/* Names an element, such as the card `id` sits in, that a scroll bringing `id` into view shows
   with it: the whole context where it fits the containers around `id`, else `id` and as much
   of the context above it as fits. A pointer press (nk_ui_focus_press) shows `id` alone. The
   context's rect is read at nk_ui_focus_place. Returns false
   when `id` is not registered this frame, or the frame already names 16 contexts. */
bool nk_ui_focus_reveal_with(NkUiFocusGraph *graph, NkUiId id, NkUiId context);
bool nk_ui_focus_register_scroller(NkUiFocusGraph *graph, const NkUiFocusScroller *scroller);
/* After a layout: each entry and scroller takes the rect the layout gave it,
   and each scroller its scroll offset and content height, so moves made before
   the next frame see the screen as it was drawn. Ids the layout did not place
   keep what they were registered with. For the two layouts after focus changed, the
   focused entry is brought into view again where this layout put it: a page that
   describes its focused control changes shape with the focus, after the move was
   judged. After that, a focused entry the last layout showed whole that this one moves
   out of view in its content is brought into view again; a scroll alone moves nothing. */
void nk_ui_focus_place(NkUiFocusGraph *graph,
                       bool (*rect_of)(void *user, NkUiId id, NkUiRect *rect),
                       bool (*scroll_of)(void *user, NkUiId id, float *scroll_y,
                                         float *content_h),
                       void *user);
/* Resolves the active scope and repairs focus: remembers the focus of the scope that
   was active, enters the new one (its remembered id, else a DEFAULT entry, else its
   first enabled entry), and drops focus that no longer exists or became disabled. A
   focus dropped within the active scope moves to its stand-in as a move would, with the
   scrolls that bring it into view (nk_ui_focus_take_scroll). */
void nk_ui_focus_end_frame(NkUiFocusGraph *graph);
/* Drops the focus and what the active scope remembers, so the next
   nk_ui_focus_end_frame enters that scope afresh: its DEFAULT entry, else its
   first enabled entry. */
void nk_ui_focus_clear(NkUiFocusGraph *graph);

NkUiId nk_ui_focus_current(const NkUiFocusGraph *graph);
/* The active scope of the last completed frame, or -1 when nothing is focusable. */
int nk_ui_focus_active_scope(const NkUiFocusGraph *graph);
/* The id remembered for a scope (0 if none). */
NkUiId nk_ui_focus_remembered(const NkUiFocusGraph *graph, uint32_t scope);

/* Focuses id when it is registered, enabled and in the active scope. Does not scroll. */
bool nk_ui_focus_set(NkUiFocusGraph *graph, NkUiId id);
/* nk_ui_focus_set, and nothing scrolls to the entry. */
bool nk_ui_focus_set_still(NkUiFocusGraph *graph, NkUiId id);
/* nk_ui_focus_set for a pointer press or release on id: only id is scrolled into view, not the
   context it names, which would move id from under the pointer and lose the click. An id that
   is whole in view scrolls nothing, not even for its focus ring, and while it keeps the focus
   a layout that moves it in its content is followed, so it stays under the pointer (#4833). */
bool nk_ui_focus_press(NkUiFocusGraph *graph, NkUiId id);
/* A page opens: until the player moves the focus or presses something, its first three layouts
   scroll nothing, so the page shows from its top wherever its first focus is (#4817). */
void nk_ui_focus_open_page(NkUiFocusGraph *graph);
/* The page that opens is one the player returns to: the focus it gets back is brought into
   view, as on any page. */
void nk_ui_focus_page_returns(NkUiFocusGraph *graph);
/* Directional move within the active scope. Returns the newly focused id, or 0 when
   no move happened (nothing in that direction, or nothing focused). An entry its scroll
   container clips away whole is reached only from inside that container, which a control
   in a container nested in it is too, or as a named neighbour. A move, or Tab, to the first
   control of a container shows the container's top with it when both fit, and an up move that
   leaves a container, or finds nothing above, scrolls it to its top (#5337): what lies above
   the first control takes no focus. Any other move that finds nothing brings the focused
   control back into view. */
NkUiId nk_ui_focus_move(NkUiFocusGraph *graph, NkUiNavDir direction);
/* Tab / Shift+Tab: next or previous enabled entry of the active scope in
   declaration order, wrapping, passing over NK_UI_FOCUS_POINTER_ONLY entries. With
   nothing focused it picks the first (or last). */
NkUiId nk_ui_focus_cycle(NkUiFocusGraph *graph, bool reverse);
/* nk_ui_focus_press for a pointer that goes down on id and is still held: focuses it and scrolls
   nothing, or an id its container cuts would leave the pointer before the release. Whoever
   calls it brings id into view with nk_ui_focus_press once the pointer is let go. */
bool nk_ui_focus_hold(NkUiFocusGraph *graph, NkUiId id);

/* The scroll containers around entry id, innermost first. Returns how many were written. */
size_t nk_ui_focus_containers(const NkUiFocusGraph *graph, NkUiId id, NkUiId *out, size_t cap);

/* A scroll request produced by the last move, cycle or set, or by the layout
   after it (nk_ui_focus_place). Returns true once per request and clears it: one for each
   container that has to scroll to show the focused entry whole, the entry's own container
   first, then the containers around it. */
bool nk_ui_focus_take_scroll(NkUiFocusGraph *graph, NkUiFocusScrollRequest *request);
/* Whether such a request waits to be taken: the next layout scrolls to show the focus. */
bool nk_ui_focus_scroll_pending(const NkUiFocusGraph *graph);
/* Computes the scroll request that brings id fully into its own container's viewport
   (minimal movement). Returns false when id has no scroller or is already visible. */
bool nk_ui_focus_scroll_into_view(const NkUiFocusGraph *graph, NkUiId id,
                                  NkUiFocusScrollRequest *request);

/* True when the focused entry is enabled and has NK_UI_FOCUS_OWNS_HORIZONTAL. */
bool nk_ui_focus_owns_horizontal(const NkUiFocusGraph *graph);

/* Whether a pointer may press or hover id: it is registered, enabled and in
   the active scope. Clay finds what is under the pointer; hover never changes
   focus. */
bool nk_ui_focus_accepts_pointer(const NkUiFocusGraph *graph, NkUiId id);

/* Stateless best-candidate pick over a plain entry list, for tests and one-off use:
   the best enabled entry from the scope of `current` in `direction`, or `current`
   when there is none. A NULL list or unknown `current` returns `current`. */
NkUiId nk_ui_focus_directional(const NkUiFocusEntry *entries, size_t count,
                               NkUiId current, NkUiNavDir direction);

#endif /* NK_UI_FOCUS_H */
