/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef NK_OVERLAY_H
#define NK_OVERLAY_H

/* The in-game overlay (#1159, lane C9c): the pause menu, its settings and controls
   pages, the quit confirmation and the controller-disconnected dialog, drawn with
   nk_ui over the frozen game frame while the scheduler holds the game paused
   (SrPauseHost, src/rt/sched.c). The screens are SDL-free: the runtime host (gui.c)
   fills an NkOverlayModel, feeds translated input to the NkUi, and carries out the
   action the frame returns. docs/PLAYER_UI_DESIGN.md "In-game overlay (C9c)" is the
   visual spec. */

#include "nk_cheats.h"
#ifdef NK_PORT_API
#include "../nk_port.h"
#endif
#include "nk_input_profile.h"
#include "nk_ui.h"
#include "nk_ui_widgets.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NK_OVERLAY_OPEN_USER = 0,  /* Esc, F1 or Guide */
    NK_OVERLAY_OPEN_PAD_LOST   /* the controller in use went away */
} NkOverlayOpenReason;

/* A game may end one session and start the next between rooms (#6066). Zero lets
   an offline game pause immediately. A live session cancels any pending deadline. */
static inline bool nk_overlay_rooms_over(uint64_t *deadline_ns, bool over, uint64_t now_ns) {
    if (!over) {
        *deadline_ns = UINT64_MAX;
        return false;
    }
    if (*deadline_ns == UINT64_MAX) *deadline_ns = now_ns + 2000000000ull;
    return now_ns >= *deadline_ns;
}

typedef enum {
    NK_OVERLAY_SCREEN_MENU = 0,
    NK_OVERLAY_SCREEN_SETTINGS,
    NK_OVERLAY_SCREEN_CONTROLS,
    NK_OVERLAY_SCREEN_QUIT,
    NK_OVERLAY_SCREEN_PAD_LOST,
    NK_OVERLAY_SCREEN_VRAM,      /* developer mode only (#314) */
    NK_OVERLAY_SCREEN_PROFILE,   /* developer mode only (#314) */
    NK_OVERLAY_SCREEN_MARK,      /* mark a problem for the local problem report (#3404) */
    NK_OVERLAY_SCREEN_CHEATS,
#ifdef NK_PORT_MENU
    NK_OVERLAY_SCREEN_PORT_LIST,
    NK_OVERLAY_SCREEN_PORT,
#endif
    NK_OVERLAY_SCREEN_COUNT
} NkOverlayScreen;

typedef enum {
    NK_OVERLAY_ACT_NONE = 0,
    NK_OVERLAY_ACT_RESUME,       /* close the overlay; the game goes on */
    NK_OVERLAY_ACT_QUIT,         /* confirmed: end the run, back to the library */
    NK_OVERLAY_ACT_SET_SCALING,  /* value: the new game scaling (NK_OVERLAY_SCALING_*) */
    NK_OVERLAY_ACT_TOGGLE_CHEAT,
#ifdef NK_PORT_MENU
    NK_OVERLAY_ACT_PORT,
    NK_OVERLAY_ACT_PORT_LEFT,
    NK_OVERLAY_ACT_PORT_RIGHT,
#endif
    NK_OVERLAY_ACT_SET_HUD,      /* value: 1 shows the performance HUD, 0 hides it */
    NK_OVERLAY_ACT_SET_READOUT,  /* value: 1 shows Ace Mode's speed readout, 0 hides it */
    NK_OVERLAY_ACT_SET_FULLSCREEN, /* value: 1 makes the game window fullscreen, 0 windowed */
    NK_OVERLAY_ACT_SET_PACING,   /* value: the new frame pacing (NK_OVERLAY_PACING_*) */
    NK_OVERLAY_ACT_VRAM_VIEW,    /* the VRAM viewer's window moved: decode it again */
    NK_OVERLAY_ACT_SET_TEXDUMP,  /* value: 1 starts the texture dump, 0 stops it */
    NK_OVERLAY_ACT_SET_RENDER_SCALE, /* value: the new render scale, 1 to NK_OVERLAY_RENDER_SCALE_MAX */
    NK_OVERLAY_ACT_COPY_INVITE,
    NK_OVERLAY_ACT_MARK_PROBLEM  /* value: what went wrong (NK_OVERLAY_MARK_*) */
} NkOverlayActionKind;

typedef struct {
    NkOverlayActionKind kind;
    int value;
} NkOverlayAction;

/* Frame pacing, the launcher's Settings > Frame pacing choices: the host output cap at the
   PSP's refresh (SR_FPS_CAP=native), or no cap beyond what the game itself presents (0). */
enum {
    NK_OVERLAY_PACING_PSP = 0,
    NK_OVERLAY_PACING_UNCAPPED,
    NK_OVERLAY_PACING_COUNT
};

/* The render scales the row offers, 1x to this (ge_gpu.h, GEGPU_RENDER_SCALE_MAX). */
#define NK_OVERLAY_RENDER_SCALE_MAX 4

/* Game scaling, in the order of the runtime's SDL3VK_SCALING_* values. */
enum {
    NK_OVERLAY_SCALING_SHARP = 0,
    NK_OVERLAY_SCALING_INTEGER = 1,
    NK_OVERLAY_SCALING_SMOOTH = 2,
    NK_OVERLAY_SCALING_COUNT
};

/* What a problem mark is about, in the order of the mark page's buttons. */
enum {
    NK_OVERLAY_MARK_SOUND = 0,
    NK_OVERLAY_MARK_PICTURE,
    NK_OVERLAY_MARK_CONTROLS,
    NK_OVERLAY_MARK_OTHER,
    NK_OVERLAY_MARK_COUNT
};

/* One row of the controls page: the PSP control and what drives it. NULL or ""
   shows as an em dash (not bound). */
typedef struct {
    const char *psp;
    const char *keyboard;
    const char *controller;
} NkOverlayControlRow;

#define NK_OVERLAY_MAX_CONTROL_ROWS 16u

/* The controls page's rows with the text they point into. */
typedef struct {
    NkOverlayControlRow rows[NK_OVERLAY_MAX_CONTROL_ROWS];
    size_t count;
    char text[1536];
    size_t used;
} NkOverlayControls;

/* Describes the PSP controls from the input profile the window maps through: its
   keyboard keys (psp_keys) for the keyboard column and its pad bindings for the
   controller column, with the controller's buttons named for `family` (an
   Xbox-style pad says A, a PlayStation-style one Cross, an unknown one South
   button). A NULL profile is the window's default keyboard and leaves the
   controller column unbound. */
void nk_overlay_describe_controls(NkOverlayControls *out, const NkInputProfile *profile,
                                  NkUiPadFamily family);

/* ---- Developer pages (#314) ----------------------------------------------------------
   Offered only when the model says developer mode is on (the launcher's setting, passed to
   the runtime as SR_DEVELOPER_MODE). Both are read-only views over a paused game: the VRAM
   viewer shows guest VRAM the host decoded, the Profile page the nakagawa-perf-v1 counters
   the host formatted (src/rt/perf.h). Neither page reads guest memory or counters itself. */

/* PSP VRAM: 2 MiB at 0x04000000. */
#define NK_OVERLAY_VRAM_BASE 0x04000000u
#define NK_OVERLAY_VRAM_SIZE 0x00200000u
/* The largest window the viewer decodes (GE_VRAM_VIEW_MAX_* in src/rt/ge_shared.h). */
#define NK_OVERLAY_VRAM_MAX_SIDE 512u
#define NK_OVERLAY_VRAM_MAX_STRIDE 1024u
#define NK_OVERLAY_VRAM_STRIDE_STEP 32u
/* Formats the window can be read as: the GE's colour PSMs and DEPTH16. */
#define NK_OVERLAY_VRAM_DEPTH16 11u

typedef enum {
    NK_OVERLAY_VRAM_DISPLAY = 0,  /* the framebuffer on screen */
    NK_OVERLAY_VRAM_DRAW,         /* the GE's render target */
    NK_OVERLAY_VRAM_DEPTH,        /* the GE's depth buffer */
    NK_OVERLAY_VRAM_TEXTURE,      /* level 0 of the texture the last draw bound */
    NK_OVERLAY_VRAM_SOURCE_COUNT,
    NK_OVERLAY_VRAM_CUSTOM = NK_OVERLAY_VRAM_SOURCE_COUNT  /* a window the person moved */
} NkOverlayVramSource;

/* A window of guest memory: address, row stride and size in pixels, and the format (a GE
   colour PSM 0-3, NK_OVERLAY_VRAM_DEPTH16, or for the texture source its own PSM 0-10). */
typedef struct {
    uint32_t addr;
    uint32_t stride;
    uint32_t width;
    uint32_t height;
    uint32_t format;
} NkOverlayVramSurface;

/* A VRAM capture this run wrote (SR_VRAMDUMP): its VBLANK, and the sources the display and
   the GE state named at that present. At most NK_OVERLAY_VRAM_CAPTURES (GE_VRAM_CAPTURE_MAX
   in src/rt/ge_shared.h). */
#define NK_OVERLAY_VRAM_CAPTURES 8u
typedef struct {
    uint32_t vblank;
    NkOverlayVramSurface sources[NK_OVERLAY_VRAM_SOURCE_COUNT];
    bool present[NK_OVERLAY_VRAM_SOURCE_COUNT];
    bool texture_swizzled;
} NkOverlayVramCapture;

/* What the host knows of VRAM while the game is paused. */
typedef struct {
    NkOverlayVramSurface sources[NK_OVERLAY_VRAM_SOURCE_COUNT];
    bool present[NK_OVERLAY_VRAM_SOURCE_COUNT];  /* the GE state names that surface */
    bool texture_swizzled;
    const NkUiImage *image;   /* the window decoded; NULL when it could not be read */
    const char *note;         /* why there is no image, or a caveat; NULL for none */
    /* The captures, oldest first. With none the page has no Capture row and shows live
       VRAM only. */
    const NkOverlayVramCapture *captures;
    size_t capture_count;
} NkOverlayVram;

/* The viewer's window, kept in the overlay state while the game stays paused. */
typedef struct {
    int source;               /* NkOverlayVramSource */
    NkOverlayVramSurface view;
    bool chosen;              /* false: start from the display framebuffer */
    int capture;              /* 0: VRAM now; n: the window in captures[n - 1] */
} NkOverlayVramView;

/* Bytes per pixel of a window format (8888: 4, the rest 2). */
uint32_t nk_overlay_vram_bpp(uint32_t format);
/* Keeps a window inside the 2 MiB of VRAM: an address outside VRAM (other than its mirrors,
   which fold onto it) moves to its base, the address aligns to a pixel, an unknown format
   reads as 5650, stride, width and height stay within the viewer's limits (width at most the
   stride), and then the height, and if one row still does not fit the width, shrink until the
   last pixel is inside VRAM. Always leaves a window of at least one pixel. */
void nk_overlay_vram_clamp(NkOverlayVramSurface *view);
/* Moves the window one window-size (stride x height pixels) forward (dir > 0) or back
   (dir < 0). A step that would leave VRAM stops at its first or last whole window. */
void nk_overlay_vram_step(NkOverlayVramSurface *view, int dir);
/* "5650", "5551", "4444", "8888", "CLUT4" ... "DXT5", "DEPTH16"; "UNKNOWN" otherwise. */
const char *nk_overlay_vram_format_name(uint32_t format);

/* The Profile page: labelled rows and a bar per closed telemetry interval. */
#define NK_OVERLAY_PROFILE_HOT_BLOCKS 3u   /* rows of the most entered blocks (SR_PROFILE) */
#define NK_OVERLAY_PROFILE_ROWS (11u + NK_OVERLAY_PROFILE_HOT_BLOCKS)
#define NK_OVERLAY_PROFILE_BARS 60u
typedef enum {
    NK_OVERLAY_PROFILE_CPU = 0,   /* the PERF line's cpu_ms share of the interval */
    NK_OVERLAY_PROFILE_GE_WAIT,
    NK_OVERLAY_PROFILE_PRESENT,
    NK_OVERLAY_PROFILE_IDLE,
    NK_OVERLAY_PROFILE_PART_COUNT
} NkOverlayProfilePart;

typedef struct {
    const char *label;
    const char *value;
} NkOverlayProfileRow;

typedef struct {
    NkOverlayProfileRow rows[NK_OVERLAY_PROFILE_ROWS];
    size_t row_count;
    /* Oldest first; each part a share (0..1) of its interval's wall time. */
    float bars[NK_OVERLAY_PROFILE_BARS][NK_OVERLAY_PROFILE_PART_COUNT];
    size_t bar_count;
    const char *note;         /* a line under the rows; NULL for none */
} NkOverlayProfile;

/* What the screens show. The host fills it before every frame; the strings must
   outlive the frame. */
typedef struct {
    float logical_width;
    float logical_height;
#ifdef NK_PORT_MENU
    const NkPortPage *pages;
    unsigned page_count;
#endif
    const char *title_name;      /* the game's name; NULL or "" shows no name */
    const char *disc_id;         /* NULL or "" shows none */
    int scaling;                 /* NK_OVERLAY_SCALING_* in use */
    bool hud_on;                 /* the performance HUD is shown in game */
    bool saving;                 /* a save is in progress: quitting is refused */
    bool pad_connected;          /* a controller is connected now */
    const NkOverlayControlRow *controls;
    size_t control_count;
    size_t cheat_count;
    bool (*cheat_info)(size_t index, NkCheatInfo *out);
    bool developer;              /* developer mode: the VRAM and Profile pages are offered */
    const NkOverlayVram *vram;   /* NULL: the VRAM page says there is nothing to show */
    const NkOverlayProfile *profile;
    /* Ace Mode (src/rt/ace.h): the menu's caption ("Ace: 16x filtering \xC2\xB7 crisp keyboard",
       the mode and its parts joined by middle dots), NULL or "" in an authentic run. Too long
       for one line, it wraps between its parts onto the lines the card has room for, and counts
       the parts past them ("and N more"). And the Settings page's Speed readout row: 0 (a zeroed
       model) has no row (Ace Mode off, or its in-game UI unavailable), 1 shows it off, 2 on. */
    const char *ace_caption;
    int ace_readout;
    /* The display rows, with the readout's convention: 0 (a zeroed model) has no row, 1 shows
       it off, 2 on. Fullscreen has no row where the window cannot change mode; frame pacing
       has none when the output cap is neither choice (a developer's numeric SR_FPS_CAP), so
       the page never names a cap that is not in force. */
    int fullscreen;
    int pacing;                  /* 0: no row, else 1 + NK_OVERLAY_PACING_* in force */
    /* The render scale (ge_gpu.h, gegpu_set_render_scale), in an Enhanced or Ace run on the Vulkan
       renderer: 0 no row, else the scale in force. `render_scale_note`, when set, replaces the
       row's description: what the player can do after a refused change. `render_scale_saved`: the
       launcher keeps the choice for this game, and the description says so. */
    int render_scale;
    const char *render_scale_note;
    bool render_scale_saved;
    /* The texture dump (ge_gpu.h), with the readout's convention: 0 no row (an authentic run, or
       not the Vulkan renderer), 1 off, 2 on. `texdump_note`, when set, replaces the row's
       description: why the last start was refused. While on, the description says how many
       files the run has saved, why the dump stopped when it did (`texdump_stopped`: the
       budget, the file limit or a failed write; NULL while it goes on), and how many textures
       that change every frame it no longer saves (`texdump_changing`). */
    int texdump;
    const char *texdump_note;
    unsigned long long texdump_saved;
    unsigned long long texdump_changing;
    const char *texdump_stopped;
    /* The game goes on behind the menu, because it is in a room (#5853): the pages lay the scrim
       over the game's moving picture themselves, say that the game runs, and what needs a paused
       game (the VRAM viewer) is off, with the reason. False: the game is paused. */
    bool running;
    bool invite, invite_home;
    const char *invite_name, *invite_note;
    /* "Mark a problem here" (#3404): the menu has the entry only where a problem report can list
       the mark. After an NK_OVERLAY_ACT_MARK_PROBLEM, whether the host wrote that mark. */
    bool can_mark;
    bool mark_written;
} NkOverlayModel;

/* Which page is up and where focus returns. Zero-initialised is closed. */
typedef struct {
    bool open;
    NkOverlayScreen screen;
    size_t cheat_index;
    NkUiId restore_focus;         /* focused on the next frame, then cleared */
#ifdef NK_PORT_MENU
    unsigned port_page;
#endif
    bool turned;                  /* another page is up: the next frame shows it from its top */
    NkOverlayVramView vram;       /* the VRAM viewer's window */
    bool marked;                  /* the mark page asked for a mark and now says how it went */
} NkOverlayState;

/* Opens on the menu, or on the controller dialog for NK_OVERLAY_OPEN_PAD_LOST. */
void nk_overlay_open(NkOverlayState *state, NkOverlayOpenReason reason);
void nk_overlay_close(NkOverlayState *state);

/* Builds one overlay frame between nk_ui_begin and nk_ui_end and returns the
   action the person chose this frame, if any. A page change is handled here and
   returns NK_OVERLAY_ACT_NONE. */
NkOverlayAction nk_overlay_frame(NkUi *ui, NkOverlayState *state, const NkOverlayModel *model);

/* Labels shared by the pages and the tests. */
const char *nk_overlay_scaling_label(int scaling);

/* Element ids the host and tests address. */
#define NK_OVERLAY_ID(offset) NK_UI_ID(NK_UI_ID_SCREEN_OVERLAY, (offset))
#define NK_OVERLAY_ID_RESUME NK_OVERLAY_ID(0x000101u)
#define NK_OVERLAY_ID_SETTINGS NK_OVERLAY_ID(0x000102u)
#define NK_OVERLAY_ID_CONTROLS NK_OVERLAY_ID(0x000103u)
#define NK_OVERLAY_ID_QUIT NK_OVERLAY_ID(0x000104u)
#define NK_OVERLAY_ID_VRAM NK_OVERLAY_ID(0x000105u)          /* developer mode only */
#define NK_OVERLAY_ID_PROFILE NK_OVERLAY_ID(0x000106u)       /* developer mode only */
#define NK_OVERLAY_ID_MARK NK_OVERLAY_ID(0x000107u)          /* where a mark can be reported */
#define NK_OVERLAY_ID_CHEATS NK_OVERLAY_ID(0x000108u)        /* while the game's cheat file is loaded */
#ifdef NK_PORT_MENU
#define NK_OVERLAY_ID_PORT NK_OVERLAY_ID(0x000109u)
#define NK_OVERLAY_ID_PORT_PAGE NK_OVERLAY_ID(0x000901u)
#define NK_OVERLAY_ID_PORT_PAGE_SPAN 0x8u
#define NK_OVERLAY_ID_PORT_ROW NK_OVERLAY_ID(0x000910u)
#define NK_OVERLAY_ID_PORT_ROW_SPAN 0x10u
#define NK_OVERLAY_ID_PORT_INDEX_BACK NK_OVERLAY_ID(0x000921u)
#define NK_OVERLAY_ID_PORT_BACK NK_OVERLAY_ID(0x000920u)
NkOverlayAction nk_overlay_page_port(NkUi *ui, NkOverlayState *state, const NkOverlayModel *model);
#endif
#define NK_OVERLAY_ID_SCALING NK_OVERLAY_ID(0x000201u)      /* + 1 + NK_OVERLAY_SCALING_* per option */
#define NK_OVERLAY_ID_SCALING_SPAN 0x8u
#define NK_OVERLAY_ID_HUD NK_OVERLAY_ID(0x000210u)
#define NK_OVERLAY_ID_READOUT NK_OVERLAY_ID(0x000211u)  /* Ace Mode's speed readout */
#define NK_OVERLAY_ID_FULLSCREEN NK_OVERLAY_ID(0x000212u)
#define NK_OVERLAY_ID_TEXDUMP NK_OVERLAY_ID(0x000213u)   /* the texture dump */
#define NK_OVERLAY_ID_PACING NK_OVERLAY_ID(0x000218u)   /* + 1 + NK_OVERLAY_PACING_* per option */
#define NK_OVERLAY_ID_PACING_SPAN 0x8u
#define NK_OVERLAY_ID_SETTINGS_BACK NK_OVERLAY_ID(0x000220u)
#define NK_OVERLAY_ID_RENDER_SCALE NK_OVERLAY_ID(0x000230u)   /* + the scale, 1 up, per option */
#define NK_OVERLAY_ID_RENDER_SCALE_SPAN 0x8u
#define NK_OVERLAY_ID_CONTROLS_BACK NK_OVERLAY_ID(0x000301u)
#define NK_OVERLAY_ID_QUIT_STAY NK_OVERLAY_ID(0x000401u)
#define NK_OVERLAY_ID_QUIT_CONFIRM NK_OVERLAY_ID(0x000402u)
#define NK_OVERLAY_ID_PAD_RESUME NK_OVERLAY_ID(0x000501u)
#define NK_OVERLAY_ID_PAD_MENU NK_OVERLAY_ID(0x000502u)
#define NK_OVERLAY_ID_VRAM_SOURCE NK_OVERLAY_ID(0x000601u)
#define NK_OVERLAY_ID_VRAM_ADDRESS NK_OVERLAY_ID(0x000602u)
#define NK_OVERLAY_ID_VRAM_STRIDE NK_OVERLAY_ID(0x000603u)
#define NK_OVERLAY_ID_VRAM_FORMAT NK_OVERLAY_ID(0x000604u)
#define NK_OVERLAY_ID_VRAM_CAPTURE NK_OVERLAY_ID(0x000605u)  /* only when captures exist */
#define NK_OVERLAY_ID_VRAM_BACK NK_OVERLAY_ID(0x000610u)
#define NK_OVERLAY_ID_PROFILE_BACK NK_OVERLAY_ID(0x000701u)
#define NK_OVERLAY_ID_MARK_KIND NK_OVERLAY_ID(0x000801u)     /* + NK_OVERLAY_MARK_* */
#define NK_OVERLAY_ID_MARK_KIND_SPAN 0x8u
#define NK_OVERLAY_ID_MARK_RESUME NK_OVERLAY_ID(0x000810u)
#define NK_OVERLAY_ID_MARK_BACK NK_OVERLAY_ID(0x000811u)

/* ---- Between the overlay's own files (nk_overlay.c and the overlay_*.c pages) ---- */

NkOverlayAction nk_overlay_action(NkOverlayActionKind kind, int value);
/* The words of a paused game, or those of one that goes on behind the menu: the string `key`,
   or `key`_RUNNING. */
#define NK_OVERLAY_STR(model, key) \
    ((model)->running ? NK_UI_STR(key##_RUNNING) : NK_UI_STR(key))
/* Shows `screen` and focuses `focus` (0: the page's default) on its first frame. */
void nk_overlay_go(NkOverlayState *state, NkOverlayScreen screen, NkUiId focus);
NkUiSizing nk_overlay_grow(void);
NkUiSizing nk_overlay_fit(void);
NkUiSizing nk_overlay_fixed(float value);
NkUiLayout nk_overlay_layout(NkUiLayoutDirection direction, NkUiSizing width,
                             NkUiSizing height, float gap);
/* Opens the page frame and its card at most card_width wide; returns the card's
   inner width, or 0 when nothing was opened (then nothing must be closed). The
   card is never taller than the room between the window's top and the prompt
   bar (nk_overlay_card_room): a page taller than that scrolls inside its card
   instead of being centred past both edges and over the prompt bar. */
float nk_overlay_page_begin(NkUi *ui, const NkOverlayModel *model, float card_width);
/* The same page for a card whose buttons stay in view under what scrolls: for text or a table
   above the buttons that alone take the focus. The page opens the foot once, before its
   buttons, with nk_overlay_page_foot, and ends that container before nk_overlay_page_end. An up
   or down move that finds no button scrolls the text. */
float nk_overlay_page_begin_footed(NkUi *ui, const NkOverlayModel *model, float card_width);
bool nk_overlay_page_foot(NkUi *ui, const NkOverlayModel *model);
/* The inner width such a card of at most card_width px gets, before it is opened. */
float nk_overlay_page_width(const NkOverlayModel *model, float card_width);
/* The most height a page's card has, in logical px: the window less the prompt
   bar and the page's margins above and below the card. */
float nk_overlay_card_room(const NkOverlayModel *model);
/* Closes the card and the page, then draws the prompt bar. */
void nk_overlay_page_end(NkUi *ui, const char *hint, const NkUiPromptItem *prompts,
                         size_t count);
/* The same for a page that is read, with BACK as its only button: there is no control to move
   between, so while the card has more than it shows, up and down scroll it and the bar says so. */
void nk_overlay_page_end_read(NkUi *ui);
/* The status line over a card's title: marker, a space, then the text, in caps; cut to 159
   bytes on a whole UTF-8 sequence. A muted eyebrow without a marker is nk_ui_eyebrow. */
void nk_overlay_eyebrow(NkUi *ui, NkUiId id, const char *marker, const char *text,
                        uint32_t rgba);
/* A focusable row whose left and right belong to it (a value stepper, a toggle, a
   segmented control). nk_overlay_row_open opens it with `layout`, filled while pressed,
   focused or hovered and ringed while focused; true when opened, and the caller closes it
   with nk_ui_end_container. nk_overlay_row_input then takes this frame's change: a left or
   right while `focused` (the row's focus before it was opened), else its activation. */
typedef enum {
    NK_OVERLAY_ROW_NONE = 0,
    NK_OVERLAY_ROW_STEP,        /* a direction, in *dir */
    NK_OVERLAY_ROW_ACTIVATE
} NkOverlayRowInput;
bool nk_overlay_row_open(NkUi *ui, NkUiId id, const NkUiLayout *layout);
NkOverlayRowInput nk_overlay_row_input(NkUi *ui, NkUiId id, bool focused, NkUiNavDir *dir);

NkOverlayAction nk_overlay_page_cheats(NkUi *ui, NkOverlayState *state, const NkOverlayModel *model);
NkOverlayAction nk_overlay_page_menu(NkUi *ui, NkOverlayState *state, const NkOverlayModel *model);
NkOverlayAction nk_overlay_page_controls(NkUi *ui, NkOverlayState *state,
                                         const NkOverlayModel *model);
NkOverlayAction nk_overlay_page_settings(NkUi *ui, NkOverlayState *state,
                                         const NkOverlayModel *model);
NkOverlayAction nk_overlay_page_quit(NkUi *ui, NkOverlayState *state, const NkOverlayModel *model);
NkOverlayAction nk_overlay_page_pad_lost(NkUi *ui, NkOverlayState *state,
                                         const NkOverlayModel *model);
NkOverlayAction nk_overlay_page_mark(NkUi *ui, NkOverlayState *state, const NkOverlayModel *model);
NkOverlayAction nk_overlay_page_vram(NkUi *ui, NkOverlayState *state, const NkOverlayModel *model);
NkOverlayAction nk_overlay_page_profile(NkUi *ui, NkOverlayState *state,
                                        const NkOverlayModel *model);

#ifdef __cplusplus
}
#endif

#endif /* NK_OVERLAY_H */
