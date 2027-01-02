/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/*
 * ace.h - the Enhanced and Ace play modes' runtime side (docs/ENHANCEMENT_CONTRACT.md section
 * 10). The internal name stays "ace"; the launcher calls the modes Enhanced and Ace (#2055).
 *
 * One launch variable carries the run's choice. The launcher always exports it, so an inherited
 * value can never opt a launch in:
 *
 *     SR_ACE=off
 *     SR_ACE=v1;tier=enhanced;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off
 *
 * tier (enhanced or ace) only names the run, in the badge, the pause menu and the stamps; a
 * line without it is an Enhanced run. stick, load, depth, ssaa, peak, glyphs, cull, mips, texpack
 * and shadow are the other keys a line may leave out: a missing stick, load, depth, ssaa, peak,
 * glyphs, cull, mips, texpack or shadow reads as off (section 11.2 item 2); stick has no off word,
 * its value is the game's dead zone (1..126), and a line that writes load=off, depth=off, ssaa=off,
 * peak=off, glyphs=off, cull=off, mips=off, texpack=off or shadow=off means the same as none;
 * stick=<counts>, load=fast, shadow=soft (soft shadows, 11.3.13) and cull=on need tier=ace, and
 * depth=32 (the 32-bit host depth buffer, #2051), ssaa=2|4 (supersampling, #2073), peak=limit,
 * glyphs=on (sharp game text, #2110), mips=on and texpack=on (the title's texture pack, 11.3.4) do
 * not. Every other
 * key is required in v1, in any order, each once. A key or value for a feature this build
 * does not carry is still parsed and refused. Anything else (an unknown version, key
 * or value, a duplicate, a missing key, an empty field) refuses the whole line: Ace is off for
 * the run and one "ACE_MODE: refused (<reason>)" line says why. Unset is off and says nothing.
 * pad (late or off, 11.3.9) may be left out too: a missing pad or pad=off is off, pad=late needs
 * tier=ace, and any other value refuses the line.
 * texscale (off, or the xBRZ factor 2 to 6) and smart2d (on or off) may be left out as well (10.10,
 * 11.3.3): a missing one, or texscale=off or smart2d=off, is off; neither needs tier=ace, and any
 * other value (texscale=1, texscale=7, smart2d=yes) refuses the line. files (patch or off, 11.3.15)
 * and captions (on or off, 10.28) may be left out too, and are off then; files=patch needs tier=ace.
 * lines (smooth or off, 10.29, 11.3.14) may be left out too: a missing lines or lines=off is off, and
 * lines=smooth needs tier=ace.
 *
 * Off is authentic: every Ace branch in the runtime sits behind g_ace_on, which stays 0, so the
 * Vulkan device, every sampler, the guest shaders, the presents and the observation counters
 * are today's, and nothing is printed. With Ace on, guest logic and the guest timing model are
 * unchanged; host presentation changes (and, with sas=sinc, the mixed SAS sample values; with
 * tess=2..4, the pixels of every triangle patch and the GE timing model's clocks under
 * SR_GE_TIMING=1; with mips=on, the pixels of minified textured 3D draws; with load=fast, the
 * guest timing of a title's declared loading waits; with depth=32, which surface wins where two
 * lie within one 16-bit depth step; with peak=limit, only the host's sound: the guest's SAS bytes
 * stay the PSP's; with glyphs=on at a render scale of 2 to 8, the pixels of small text sprites in
 * the frames the guest keeps; with texscale=2..6 or smart2d=on, the pixels of textured draws in
 * those frames; with lines=smooth at a render scale above 1x, the pixels of sloped lines in them; with
 * files=patch, the bytes a package puts in the disc files the guest reads), and
 * the run says so ("ACE_MODE: on (...)" at start, an exit line, and the flight recorder's
 * runtime.enhancements block).
 *
 * This unit uses the C library only, and on Windows MoveFileEx for the report's atomic replace.
 * ace-selftest links it with nothing else, so no code path here can reach a guest-visible
 * function (invariant S1). Callers pass the clock in.
 */
#ifndef SR_ACE_H
#define SR_ACE_H

#include <stddef.h>
#include <stdint.h>

/* SR_ACE value, terminator included. It also sizes the launcher's copy (src/core/nk_launch.h
   NkRuntimeConfig.ace_spec, which src/player/player_state.c checks at compile time) and the
   flight recorder's (its schema's maxLength is ACE_SPEC_MAX - 1). ace-selftest and the player's
   state test check that the longest line has room for eight more keys of its average length; a
   longer line is refused ("line too long"), never cut. */
#define ACE_SPEC_MAX 384
/* ace_feature_words with every part on, terminator included. ace-selftest turns every part on and
   fails when the words, or the launch line in ACE_SPEC_MAX, would no longer fit, or when eight
   more words of their average length would not. */
#define ACE_WORDS_MAX 640

/* Features that are part of this build. A feature that is not must be off in SR_ACE. */
#define ACE_HAS_WIDE 1          /* wide=fill: widescreen Fill (#1881), the 3D scene in wings */
#define ACE_HAS_SMOOTH 1        /* smooth=x2: one in-between per 30 Hz frame */
#define ACE_HAS_SMOOTH_MATCH 1  /* smooth=match: the monitor's rate */
#define ACE_HAS_SAS 1           /* sas=sinc: band-limited SAS voice resampling (#2054) */
#define ACE_HAS_TESS 1          /* tess=2..4: finer Bezier and spline patches (#2053) */
#define ACE_HAS_SHADOW 1        /* shadow=soft: soft edges on a title's declared blob shadows (11.3.13) */
#define ACE_HAS_CULL 1          /* cull=on: widen a title's own view-culling test to the wings (11.3.6) */
#define ACE_HAS_SSAA 1          /* ssaa=2|4: supersampling on top of render scale (#2073, 10.21) */
#define ACE_HAS_STICK 1         /* stick=<counts>: start the host stick past the game's dead zone (11.3.11) */
#define ACE_STICK_COUNTS_MAX 126 /* stick=1..126: the square dead zone, in the game's centred counts */
#define ACE_HAS_LOAD 1          /* automatic disc-load acceleration (10.15.1) and declared waits (11.3.10) */
#define ACE_HAS_DEPTH 1         /* depth=32: a 32-bit float host depth buffer (#2051, 10.20, 11.3.12) */
#define ACE_HAS_PEAK 1          /* peak=limit: SAS mixes unsaturated through a true-peak limiter (#2137, 10.22) */
#define ACE_HAS_GLYPHS 1        /* glyphs=on: sharp game text, glyphs rebuilt at the render scale (10.13, 11.3.5) */
#define ACE_HAS_MIPS 1          /* mips=on: host-built mip chains for single-level textures (11.3.8) */
#define ACE_HAS_TEXPACK 1       /* texpack=on: draw the title's texture pack, SR_TEX_REPLACE (11.3.4) */
#define ACE_HAS_PAD 1           /* pad=late: late pad sampling at a package's update boundary (11.3.9) */
#define ACE_HAS_TEXSCALE 1      /* texscale=2..6: xBRZ copies of the textures a game draws (10.10, 11.3.3) */
#define ACE_TEXSCALE_MAX 6      /* texscale's largest factor (tex_scale.h NK_TEX_SCALE_MAX) */
#define ACE_HAS_SMART2D 1       /* smart2d=on: nearest sampling for 1:1 2D draws above 1x (10.10, 11.3.3) */
#define ACE_HAS_LINES 1         /* lines=smooth: a sloped line is one strip above 1x (10.29, 11.3.14) */
#define ACE_HAS_FILES 1         /* files=patch: a package's byte ranges over disc files (11.3.15) */
#define ACE_HAS_CAPTIONS 1      /* captions=on: the user's own captions over a game's movies (10.28) */

typedef enum { ACE_WIDE_OFF = 0, ACE_WIDE_FILL = 1 } AceWide;
/* Widescreen Fill picture shape (#4966, contract 10.8): 0 adaptive (follow the window),
 * 1 = 16:9, 2 = 21:9, 3 = 32:9. Carried as optional wideshape=<shape> only when fixed. */
typedef enum {
    ACE_WIDE_SHAPE_ADAPTIVE = 0,
    ACE_WIDE_SHAPE_16_9 = 1,
    ACE_WIDE_SHAPE_21_9 = 2,
    ACE_WIDE_SHAPE_32_9 = 3
} AceWideShape;
typedef enum { ACE_SMOOTH_OFF = 0, ACE_SMOOTH_MATCH = 1, ACE_SMOOTH_X2 = 2 } AceSmooth;
/* Widescreen Fill has no effective output while Smooth motion owns the HUD mask and depth.
 * Keep this rule shared by the presenter and the player's effective-settings row. */
static inline int ace_wide_fill_blocked_by_smooth(int wide_requested, int smooth_requested) {
    return wide_requested != 0 && smooth_requested != 0;
}
/* The play mode a run is: Enhanced, or Ace (Enhanced plus the game's own package). */
typedef enum { ACE_TIER_ENHANCED = 0, ACE_TIER_ACE = 1 } AceTier;
typedef enum { ACE_SAS_OFF = 0, ACE_SAS_SINC = 1 } AceSas;
typedef enum { ACE_SHADOW_OFF = 0, ACE_SHADOW_SOFT = 1 } AceShadow;
typedef enum { ACE_LOAD_OFF = 0, ACE_LOAD_FAST = 1, ACE_LOAD_AUTO = 2 } AceLoad;

typedef struct {
    int on;          /* 0: authentic (off, unset or refused); every field below is then 0 */
    int af;          /* texture filtering: 0, 2, 4, 8 or 16 */
    int text;        /* crisp system text: the on-screen keyboard at the window's resolution */
    int readout;     /* the speed readout chip */
    int notice;      /* the launch notice chip */
    int wide;        /* AceWide */
    int smooth;      /* AceSmooth */
    int tier;        /* AceTier */
    int sas;         /* AceSas: SAS voices mix through a band-limited resampler (host-only) */
    int tess;        /* finer patches (#2053): 0 off, or the factor 2, 3 or 4 on the guest's division */
    int cull;        /* cull=on: a title's culling is widened to the wings (guest-visible, 11.3.6) */
    int stick;       /* stick=<counts>: 0 off, else the square stick dead zone the title ignores, 1..126
                        (guest-visible, 11.3.11) */
    int load;        /* AceLoad: title-declared fast waits or automatic disc-load fast-forward */
    int depth;       /* depth=32: 0 off (the PSP's 16-bit depth), else 32: the Vulkan renderer's depth
                        buffer holds unrounded depth (guest-visible, 10.20 and 11.3.12) */
    int twin;        /* full 32-bit colour: 16-bit games drawn on a host twin, no dither (host-only) */
    int ssaa;        /* ssaa=2|4: 0 off, else the supersampling factor per axis on top of render scale;
                        host presentation only (10.21) */
    int peak;        /* peak=limit: the host hears SAS mixes unsaturated, through a true-peak limiter
                        (host-only, 10.22) */
    int glyphs;      /* glyphs=on: small text sprites draw from glyphs rebuilt at the render scale
                        (guest-visible, 10.13 and 11.3.5) */
    int mips;        /* mips=on: textures the game gives one level get a host-built mip chain (11.3.8) */
    int texpack;     /* texpack=on: the Vulkan renderer draws the pack SR_TEX_REPLACE names (guest-visible,
                        11.3.4); without it no pack is read */
    int pad;         /* pad=late: each logic update starts closer to its VBLANK deadline and reads a
                        fresher pad sample (guest-visible timing, 11.3.9) */
    int shadow;      /* AceShadow: declared blob-shadow textures drawn with soft edges (guest-visible, 11.3.13) */
    int texscale;    /* texscale=2..6: 0 off, else the xBRZ factor the Vulkan renderer scales its copies of
                        guest textures by (guest-visible, 10.10 and 11.3.3) */
    int smart2d;     /* smart2d=on: a textured draw that maps one texel to one pixel samples nearest at a
                        render scale above 1x (guest-visible, 10.10 and 11.3.3) */
    int files;       /* files=patch: the build's package patches the disc files it names (guest-visible,
                        11.3.15) */
    int captions;    /* captions=on: the file SR_MOVIE_CAPTIONS names is shown over movies (host-only, 10.28) */
    int wide_shape;  /* AceWideShape (#4966): 0 adaptive (follow the window), else 16:9, 21:9 or 32:9 */
    int lines;       /* lines=smooth: a sloped line is one strip, one PSP pixel wide, at a render scale
                        above 1x (guest-visible, 10.29 and 11.3.14) */
} AceConfig;

typedef enum {
    ACE_FEATURE_AF = 0,
    ACE_FEATURE_TEXT,
    ACE_FEATURE_READOUT,
    ACE_FEATURE_NOTICE,
    ACE_FEATURE_WIDE,
    ACE_FEATURE_SMOOTH,
    ACE_FEATURE_SAS,
    ACE_FEATURE_TESS,
    ACE_FEATURE_STICK,
    ACE_FEATURE_LOAD,
    ACE_FEATURE_CULL,
    ACE_FEATURE_DEPTH,
    ACE_FEATURE_TWIN,
    ACE_FEATURE_SSAA,
    ACE_FEATURE_PEAK,
    ACE_FEATURE_GLYPHS,
    ACE_FEATURE_MIPS,
    ACE_FEATURE_TEXPACK,
    ACE_FEATURE_PAD,
    ACE_FEATURE_SHADOW,
    ACE_FEATURE_TEXSCALE,
    ACE_FEATURE_SMART2D,
    ACE_FEATURE_LINES,
    ACE_FEATURE_FILES,
    ACE_FEATURE_CAPTIONS,
    ACE_FEATURE_COUNT
} AceFeature;

/* ---- the launch line ------------------------------------------------------------------------ */

/* Parses one SR_ACE value. Returns 1 for a valid line ("off" fills an all-zero config) and 0
 * for a refusal: then *out is all zero and `why` (when given) names the first problem. NULL is
 * refused as "unset"; ace_init treats unset as off without a refusal line. */
int ace_parse(const char *spec, AceConfig *out, char *why, size_t why_cap);
/* Writes the canonical line for a config ("off" when !c->on). Returns 0 when it does not fit. */
int ace_format(const AceConfig *c, char *out, size_t cap);
/* Writes a line that gives every key of the parser's table its longest value, in the table's
   order, and returns its length (0 when it does not fit). ace_format writes the same length
   for the config it parses to: the longest line there is, whatever keys later parts add. */
size_t ace_longest_line(char *out, size_t cap);
/* Writes a line with every part on, from the parser's table alone, and returns its length (0
   when it does not fit or this build takes no such line): the longest line made one this build
   parses (smooth=match only where the build has it, tier=ace for the Ace-only keys), then each
   key at the first of on, fill, x2, sinc, 16, 4, ace and smooth the parser takes in its place. A run of
   it has the longest ace_feature_words there is, so the tests that size what a run shows turn a
   new part on with no edit. */
size_t ace_every_part_line(char *out, size_t cap);

/* ---- the run's switch ----------------------------------------------------------------------- */

extern int g_ace_on;   /* the run's switch: 1 only after a valid line with Ace on */
/* 1 once the generated startup activated a timing package (SR_EXPERIMENTAL_60HZ=1 with a
 * timing_frame_presentation package built in; sr_timing_package_activate, recomp.h), with or
 * without an Ace line (#3946). Such a run executes rewritten game logic, so, like an Ace run, it
 * is never Authentic evidence: the acceptance checkpoint (gui.c) refuses it. */
extern int g_timing_package_on;

/* Reads SR_ACE once (and SR_ACE_REPORT when on), prints the start stamp or the refusal, and
 * sets g_ace_on. SR_ACE_LOAD_AUTO=1 selects Automatic for a valid enabled line with no load key.
 * Returns g_ace_on. ace_init_spec initializes a given line without reading the environment.
 * A retired variable that is set (ace_retired_env) stops the run first: the named line and exit 1. */
int ace_init_from_env(void);
/* ---- Nakagawa Lite (#3492) ------------------------------------------------------------------ */

/* A Lite build (SR_LITE_PROFILE, `make LITE_PROFILE=1`) is one game whose settings are fixed when
 * it is built: Authentic play at native resolution, as the player's launcher exports it for an
 * Authentic launch (src/core/nk_launch.c), with no launcher to export it. The fixed settings are a
 * table of variable names and values; "" means exported empty, which every reader takes as unset,
 * and each reader takes an unset variable as the table's value.
 * ace_lite_fixed_* read the table: its size, and the name and value of entry i (NULL past the end). */
size_t ace_lite_fixed_count(void);
const char *ace_lite_fixed_name(size_t i);
const char *ace_lite_fixed_value(size_t i);
/* Sets every fixed variable to its value, in this process, before anything reads one. Each that
 * the environment set to another value is named on its own "LITE_PROFILE: <name> ignored"
 * line (never its value, which may be a private path); then one "LITE_PROFILE: on" line. Returns
 * how many inherited values it replaced, or -1 when the host refused to set one, after a
 * "LITE_PROFILE: refused" line naming it; the caller stops the run then. */
int ace_lite_profile_apply(void);

/* SR_GLYPHS (its value, NULL or "" for unset) once switched sharp game text; the launch line's glyphs
 * key replaced it. Returns 1 and writes the line that names the key to `why` when it is set, else 0. */
int ace_retired_env(const char *glyphs, char *why, size_t why_cap);
/* The same for every retired variable, by name: SR_GLYPHS, and SR_TEX_SCALE and SR_SMART_2D, which
 * once switched texture scaling and the smart 2D filter and which the line's texscale and smart2d
 * keys replaced. `value` is the variable's value (NULL or "" for unset). Returns 1 and writes the
 * line that names the key when `name` is a retired variable that is set, else 0 with `why` empty. */
int ace_retired_env_named(const char *name, const char *value, char *why, size_t why_cap);
/* How many variables are retired, and the name of the i-th (NULL past the end). */
size_t ace_retired_env_count(void);
const char *ace_retired_env_name(size_t i);
int ace_init_spec(const char *spec, const char *report_path);
/* The requested line, and what this host gave (a feature it cannot provide is off here). A host twin
 * that SR_GPU_TWIN_COLOR turned on counts as given (ace_set_twin_running). */
const AceConfig *ace_requested(void);
const AceConfig *ace_effective(void);
/* The canonical line of the run ("off" for an authentic run). */
const char *ace_spec_text(void);
/* What the run is called on screen: "Enhanced", or "Ace" for a tier=ace line. */
const char *ace_tier_name(void);
/* A feature this host cannot provide: off for the run, named once on stderr and in the report.
 * The others stay on. */
void ace_feature_unavailable(AceFeature feature, const char *reason);
/* A part's own exit stamp, which ace_finish prints before "ACE_MODE: exit": the SR_EXIT_AT_VBLANK
   path ends with _Exit and skips a renderer's shutdown, but not ace_finish. The reporter prints at
   most once per run, so the renderer's shutdown may call it too; NULL removes it. */
void ace_set_exit_report(AceFeature feature, void (*report)(void));
/* A feature that really ran: texture filtering once the GPU renderer made its pool for it, the
 * in-game UI's three once its pass is registered. At exit a feature that is on but was never
 * confirmed is reported unavailable (its renderer or presenter did not start), so the report
 * never claims what did not happen. */
void ace_confirm(AceFeature feature);
/* The longest reason ace_feature_unavailable keeps, NUL included: the stderr line and the report carry it whole. */
#define ACE_UNAVAILABLE_REASON_CAP 160u
/* The reason a cull run with matrix uses left alone reports (gui.c, contract 11.3.6). */
#define ACE_CULL_PARTIAL_REASON \
    "partial: more than 4096 widened matrices were in guest memory at once, later matrices were left alone"
/* Matrix uses the culling hook left alone (its table was full): the report's cull_untracked. */
void ace_set_cull_untracked(unsigned long n);
/* ---- movie captions (captions=on, contract section 10.28) ------------------------------------
 *
 * The user's own caption file, read once at start, gives cues for movies. A movie is known by the
 * SHA-256 of the 2048-byte PSMF header the game hands the decoder, and a cue by the numbers of the
 * decoded pictures it covers, the first being 0. The presenter draws the words over the presented
 * frame; no decoded picture and no guest byte changes. The file, UTF-8:
 *
 *     nakagawa-captions 1
 *     # a comment
 *     movie <64 lowercase hex digits>
 *     <first picture> <last picture> <words>      \n in the words starts a new line, \\ is a \
 *
 * A movie's cues come in rising order and do not overlap. Anything else refuses the whole file.
 * The decoders and the presenter call these on the one thread that runs the guest and presents. */
#define ACE_CAPTIONS_FILE_MAX (1024u * 1024u)
#define ACE_CAPTIONS_MOVIES_MAX 256u
#define ACE_CAPTIONS_CUES_MAX 8192u
#define ACE_CAPTION_WORDS_MAX 240u        /* bytes of one cue's words */
#define ACE_CAPTION_LINES_MAX 3u

/* Reads a caption file's text. Returns 1, or 0 with nothing loaded and the line and the reason in
 * `why` (never the file's words). A later call replaces the file; NULL drops it. */
int ace_captions_load(const char *text, size_t length, char *why, size_t why_cap);
/* The file SR_MOVIE_CAPTIONS names, for a run with captions=on: loads it, or names what is wrong
 * and turns the feature off for the run. Does nothing for any other run. */
void ace_captions_init(const char *path);
/* 1 while a file is loaded: the decoders hash a header only then. */
int ace_captions_on(void);
/* Decoder `owner` (its guest address) starts the movie with this header digest. */
void ace_captions_movie(uint32_t owner, const uint8_t header_sha256[32]);
/* `owner` delivered its next picture. Returns the cue that starts showing with it, counted from 1
 * over the whole file, or 0; *picture (when given) is the picture's number. */
uint32_t ace_captions_picture(uint32_t owner, uint32_t *picture);
/* `owner` is gone, or plays its movie again from the start (the next picture is number 0). */
void ace_captions_forget(uint32_t owner);
void ace_captions_rewind(uint32_t owner);
/* Save this tag with the decoded picture. A pause repeats it. A rewind invalidates it. */
uint64_t ace_captions_current(uint32_t owner);
/* The CPU or GE presenter sets the tag for this frame before the UI pass. */
extern uint64_t g_ace_frame_caption;
const char *ace_captions_words(uint64_t caption);

/* ---- soft shadows: the package's declaration (contract sections 10.23 and 11.3.13) ----------- */

/* Textures one declaration may name. */
#define ACE_SOFT_SHADOW_MAX 256u
/* Why shadow=soft is unavailable when no declaration is in force. */
#define ACE_SOFT_SHADOW_NONE_DECLARED \
    "nothing declared: this build's package carries no ace_parts.soft_shadows textures"
/* Why it is unavailable on a renderer other than the Vulkan GE one. */
#define ACE_SOFT_SHADOW_SOFTWARE \
    "the software renderer does not soften shadows; only the Vulkan GE renderer does"

typedef struct {
    uint8_t key[32];                          /* the package's HMAC key */
    uint32_t count;                           /* 0: nothing declared */
    uint8_t digest[ACE_SOFT_SHADOW_MAX][32];  /* nk_tex_soft_shadow_digest of each texture */
    uint8_t edge[ACE_SOFT_SHADOW_MAX];        /* its edge width in texels, 1 to 4 */
} AceSoftShadows;

/* The package's soft-shadow textures (ace_parts.soft_shadows.textures), which generated code
 * passes once at start, before the renderer starts: a 32-byte HMAC `key`, `count` digests and,
 * for each, its edge width in source texels (1 to 4). The data is copied. A later call replaces
 * the earlier one; count 0 declares nothing. A declaration with more than ACE_SOFT_SHADOW_MAX
 * textures, a NULL pointer or an edge outside 1..4 is refused whole (nothing is declared) and
 * one "ACE_MODE: soft shadow declaration refused (<reason>)" line says why. Until a declaration
 * arrives shadow=soft reports itself unavailable. Kept apart from SR_ACE: ace_init_spec does not
 * clear it. Returns 1 when the declaration is in force. */
int nk_ace_soft_shadows_declare(const uint8_t key[32], const uint8_t (*digests)[32], uint32_t count,
                                const uint8_t *edge_texels);
/* The declaration in force (count 0 when there is none). */
const AceSoftShadows *nk_ace_soft_shadows(void);

/* peak=limit's totals for the report (driver.c reads them from the audio backend at exit): pushes
 * that carried a SAS sum past 16 bits, the frames of those that differ from the guest's saturated
 * copy, the output frames the limiter turned down, and its lowest gain (1 when it never acted). */
void ace_set_peak_stats(uint64_t pushes_wide, uint64_t frames_wide, uint64_t frames_limited, double min_gain);

/* ---- stick dead-zone remap (stick=<counts>, contract 11.3.11) ------------------------------- */

/* The host's stick dead zone in centred counts (0..127): the larger of the two axes'
 * deadzone_inner (0..32767 of a host axis) through the host's own symmetric byte map,
 * nk_input_profile_axis_byte(deadzone_inner) - 128, which is round(deadzone_inner * 127 / 32767)
 * (7849 gives 30, 32767 gives 127). A negative value reads as 0. */
int ace_stick_host_counts(int deadzone_inner_x, int deadzone_inner_y);
/* Remaps one left-stick sample (bytes 0..255, 128 at rest) so the host's live range starts past
 * a square dead zone of game_counts (1..126) that the title ignores. host_counts is the host's
 * own dead zone (ace_stick_host_counts): 127 or more, or below 0, reads as 0; any D in 0..126
 * is used as it is, at or above game_counts too. With h = byte - 128 (clamped to -127..127) and
 * m = max(|hx|, |hy|), the target magnitude is G + (m - D) * (127 - G) / (127 - D) past D and
 * m * (G - 1) / D up to it; both axes scale by that over m, rounded to nearest, signs kept, and
 * go back to bytes through the inverse of the title's centring (x >= 1: x + 128, else x + 127).
 * A sample at rest (m == 0), an axis at rest and a game_counts out of range are left as they
 * are; m == 127 maps to 127, so full throw is unchanged. With D < G no moved axis comes out at
 * rest. With D >= G an axis can: up to D (a mouse) the target is 0 when m * (G - 1) < D (G 10, D 100,
 * m 5), and past D the minor axis of a push can scale below half a count (G 10, D 30, (31, 1));
 * such an axis becomes byte 127, which the title reads as 0 (rest, 128, reads +1), inside its dead
 * zone either way. Pure: no state, no I/O. */
void ace_stick_remap(uint8_t *lx, uint8_t *ly, int game_counts, int host_counts);
/* The run's remap of one live host sample: does nothing unless Ace is on with stick=<counts>.
 * Returns 1 when the sample was off rest and went through the curve, and keeps host_counts for
 * the report. */
int ace_stick_sample(uint8_t *lx, uint8_t *ly, int host_counts);
/* A guest sample took a stick ace_stick_sample returned 1 for. Counts it (the report's
 * samples_remapped) and confirms the feature. A route or a replay that replaces the live stick
 * leaves nothing to count, so such a run reports the remap unavailable. */
void ace_note_stick_sample(void);

/* A vblank_wait_skip site of the title's Ace load part (contract 9.8 and 11.3.10), asked by
 * nk_ace_load_skip_wait() (recomp.h, src/rt/hle_display.c) once that call would block: nonzero
 * only while load=fast is in effect, and then the site's call to sceDisplayWaitVblankStart is
 * skipped. Each nonzero return is one skipped wait, counted
 * for the report (load_waits_skipped), and confirms the part. A run that asked for load=fast and
 * never reached a site reports it unavailable at exit: the title's build has no load part, or
 * none of its declared waits ran. site and pc name the declared site (its id and the jal's
 * address) in the guard's line below.
 *
 * The pacing guard (contract 11.3.10): a load wait is skipped in a loading screen, not in every
 * logic update, so the run counts consecutive logic updates (nk_ace_load_update(), which
 * generated code calls where each one begins) in each of which at least one wait was skipped.
 * When that run reaches ACE_LOAD_PACING_UPDATES, the skipped wait paces updates, not a load: from
 * then on nothing is skipped for the rest of the run, so every declared wait runs its stock call,
 * and one "ENHANCEMENT_LOAD_PACING:" line names the site whose skip reached it. The report carries
 * the longest run seen (load_skip_max_run) and whether the guard fired (load_paced). 8 is four
 * times the longest run measured through one title's loads (2 updates, contract 11.3.10), and
 * provisional until a second title is measured. */
#define ACE_LOAD_PACING_UPDATES 8u
int nk_ace_load_fast(const char *site, uint32_t pc);
/* One logic update begins (the package's update_boundary): ends the previous update's part of
 * the guard's run. Does nothing unless load=fast is in effect. */
void nk_ace_load_update(void);
/* The waits nk_ace_load_fast() has skipped in this run. */
unsigned long long ace_load_waits_skipped(void);
/* The longest run of consecutive logic updates with a skipped wait, and whether it reached
 * ACE_LOAD_PACING_UPDATES (skipping then stopped for the rest of the run). */
unsigned ace_load_skip_max_run(void);
int ace_load_paced(void);
/* An anisotropic sampler the renderer could not make: that draw kept the plain one. */
void ace_note_af_failure(void);
/* The pause menu's live Speed readout switch (Ace on only; a readout this host cannot draw
 * stays off). */
void ace_set_readout(int on);
/* A host twin (full 32-bit colour) that is running, whatever turned it on, the launch line or
 * SR_GPU_TWIN_COLOR: the effective config and the report say so, and it counts as confirmed. A
 * twin already named unavailable stays off. */
void ace_set_twin_running(void);
/* The anisotropy the device gives, at most the requested level (0 = none). */
void ace_set_af_effective(int af, const char *reason);
/* The supersampling factor the renderer could give (ENHANCEMENT_CONTRACT.md 10.21): below the
 * request, the run records the factor and `reason` and says so in one "ACE_MODE: ssaa" line; 1 or
 * less marks supersampling unavailable with `reason`. The request itself, after a lower factor (a
 * change of render scale, #3391), ends that record. Does nothing unless ssaa was asked for. */
void ace_set_ssaa_effective(int factor, const char *reason);
/* The render scale the renderer draws at, for lines=smooth, which smooths only above 1x
 * (ENHANCEMENT_CONTRACT.md 10.29): at 1x the part is unavailable, above it on. The scale can change in
 * a run (#3391), so this may be called again. Does nothing unless lines=smooth was asked for. */
void ace_set_lines_scale(int render_scale);
/* The active features in words, joined by " \xC2\xB7 " ("16x filtering \xC2\xB7 crisp keyboard"),
 * for the pause menu caption and the launch notice. Empty with Ace off. */
size_t ace_feature_words(char *out, size_t cap);

/* ---- observation: the 30 Hz detector -------------------------------------------------------- */

/* The game's logic rate as VBLANKs per new frame. RATE_K1..K4 are 60, 30, 20 and 15 Hz. */
typedef enum {
    ACE_RATE_NONE = 0,        /* no class is stable */
    ACE_RATE_K1 = 1,
    ACE_RATE_K2 = 2,
    ACE_RATE_K3 = 3,
    ACE_RATE_K4 = 4,
    ACE_RATE_STATIC = 5,      /* no new frame for ACE_DET_STATIC_VBLANKS */
    ACE_RATE_VARIABLE = 6,    /* frames come at no one rate */
    ACE_RATE_COUNT
} AceRate;

#define ACE_DET_WINDOW 32u          /* intervals the class is judged over */
#define ACE_DET_STATIC_VBLANKS 30u  /* no new frame for this long reads STATIC */
#define ACE_DET_ENTER_VBLANKS 60u   /* a class is entered after 1.0 s of agreement */
#define ACE_DET_LEAVE_VBLANKS 30u   /* and left after 0.5 s of disagreement */

typedef struct {
    uint8_t interval[ACE_DET_WINDOW]; /* VBLANKs between consecutive new frames, ring */
    uint32_t count;                   /* intervals held, at most ACE_DET_WINDOW */
    uint32_t head;                    /* next slot to write */
    uint32_t last_new_vcount;
    int have_last;
    uint32_t last_gap;                /* VBLANKs between the two newest new frames, of any length */
    int ahead;                        /* the newest new frame runs ahead of 30 Hz (ace_det_holds) */
    AceRate candidate;                /* the window's class, while it differs from stable */
    uint32_t candidate_since;
    AceRate stable;
    int disagreeing;
    uint32_t disagree_since;
    AceRate last_rate;                /* the last stable K class, kept through STATIC */
    int ever_stable;                  /* a K class has been stable once */
} AceDetector;

void ace_det_reset(AceDetector *d);
/* The class of a full window, or NONE before it is full. Class k (1 to 4) when the intervals
 * sum to between 32k - 2 and 32k + 4 and at least 28 of them are within one VBLANK of k; that
 * holds for "28 of 32 equal k, the rest k + 1" and for a 60 Hz game whose flips sometimes
 * share a slot (0, then 2). Otherwise VARIABLE. */
AceRate ace_det_window_class(const AceDetector *d);
/* One flip at `vcount`; new_frame is nonzero when the flipped target changed since its own
 * previous flip. Returns 1 when the stable class changed. */
int ace_det_flip(AceDetector *d, uint32_t vcount, int new_frame);
/* Whether smooth motion may hold the newest new frame for the VBLANK after its flip: the stable
 * class is 30 Hz, and that frame does not run ahead of it. A frame runs ahead when it is the
 * second in a row to come less than two VBLANKs after the frame before it. One short interval
 * alone is a hitch, an early frame or the catch-up of a late one, and its frame is held like
 * any other: a title whose intervals alternate 3 and 1, or repeat 2, 1, 3, keeps an in-between
 * for every frame. The interval before is the real one, of any length: the first frame after a
 * static stretch came after a long interval, so a frame one VBLANK after it is held.
 *
 * The class itself is slow on purpose: its window absorbs a few short intervals, and it is left
 * only after ACE_DET_LEAVE_VBLANKS of disagreement. A title that leaves 30 FPS and flips on
 * consecutive VBLANKs has no VBLANK free for a held frame: held while the class still reads 30,
 * each of those frames would be replaced by the next flip before its present, and only
 * in-betweens would reach the screen (#2341). A frame that runs ahead is shown as it comes. The
 * first of those flips cannot be told from an early hitch until the next one comes, so it is
 * held and then replaced: such a title gives up two frames, the last of its 30 Hz stretch and
 * that one. This is judged frame by frame and does not move the class: the next frame that
 * comes two VBLANKs after the one before it is held again. */
int ace_det_holds(const AceDetector *d);
const char *ace_rate_name(AceRate rate);   /* "60 Hz", "30 Hz", ..., "static", "variable" */
/* The frame rate in Hz a presenter asks a display that takes a request for (#4815): the class's
 * rate on the guest's VBLANK clock (59.94, 29.97, 19.98, 14.985), except that a 30 Hz class with
 * smooth motion on shows an in-between on the VBLANK after each frame (gui_ace_vblank), so the
 * screen gets 59.94 pictures a second and that is what is asked. NONE, STATIC and VARIABLE, and
 * every title with Ace off (the detector reads NONE), get the VBLANK clock's own 59.94: the
 * most a title can show, which is what the system chose for it anyway. */
float ace_display_rate_hz(AceRate rate, int smooth);

/* ---- observation: the speed readout --------------------------------------------------------- */

/* One one-second window of observations. */
typedef struct {
    uint64_t wall_ns;          /* the window's length */
    uint32_t new_frames;       /* observed new display frames */
    uint32_t display_vblanks;  /* actual guest service episodes */
    int display_clock_valid;   /* paced, with no masked or earlier-clock episodes */
    uint64_t gpu_wait_ns;      /* host time blocked on the GPU's fences */
    int smooth;                /* Smooth motion is on for the run */
    uint32_t betweens;         /* in-betweens that reached the screen in the window */
    uint32_t shown;            /* distinct pictures that reached the screen: those, the held
                                * frames and the new frames shown as they are */
    uint32_t motion_milli;     /* the motion weights of the in-betweens measured in the window, in
                                * thousandths (ace_motion_weight_milli) */
} AceWindow;

typedef struct {
    double fps;                /* new frames per second */
    int pc_limited;            /* either limit verdict uses the warning colour */
    int gpu_limited;           /* measured GPU waits cover the display-clock shortfall */
    int speed_pct;             /* paced display progress, 0 when timing is unavailable */
    int smooth_on;             /* Smooth motion is on: the text says whether it added frames */
    double shown_fps;          /* with it on, pictures that reached the screen per second */
    double motion_fps;         /* with it on, the real pictures per second plus each in-between's
                                * motion weight: what "SMOOTH n" prints */
    char text[64];             /* "100%  30 FPS", "\xE2\x96\xB2 87%  26 FPS  DEVICE LIMITED", "\xE2\x80\x94 27 FPS" */
} AceReadoutView;

/* Judge display service against wall time, independently of the game's frame
 * cadence. A shortfall must exceed 3% and one VBLANK of sampling uncertainty.
 * Unqualified clock evidence gives FPS with no speed verdict.
 * Smooth motion still reports the real and weighted in-between pictures
 * that reached the display, or SMOOTH OFF when none did. */
void ace_readout_judge(const AceWindow *w, AceReadoutView *out);
/* Host nanoseconds beyond the time covered by the serviced display periods. */
uint64_t ace_readout_behind_ns(const AceWindow *w);

/* ---- observation feed (Ace on only; callers check g_ace_on) ---------------------------------- */

/* A draw or block transfer was recorded for the target at VRAM offset `fb`. Counted when it is
 * recorded, before the target's batches are submitted, so a flip that latches them sees it. */
void ace_note_target_draw(uint32_t fb);
/* A CPU write (a store, a movie frame, a software-raster result) reached VRAM offsets
 * [off, off + bytes): every flipped buffer it overlaps has changed. */
void ace_note_vram_write(uint32_t off, uint32_t bytes);
/* Observe one actual service episode. Earlier-clock debt leaves the
 * window's speed unqualified even if it was serviced at 1x. */
void ace_note_display_vblank(int host_paced, int normal_epoch);
/* A source edge fell under guest interrupt masking, so this window's
 * delivery count cannot supply a host-speed verdict. */
void ace_note_display_masked(void);
/* Discard a partial readout window when the guest clock stops for a pause. */
void ace_pause_readout(void);
/* Host time the scheduler's thread was blocked on a GPU fence: the GE renderer's submissions
 * (a slot reused, a drain at a CPU-visible boundary, a readback) and the presenter's frame. Read
 * only by the readout's verdict and the report; nothing guest-visible depends on it. */
void ace_note_gpu_wait(uint64_t ns);
/* Fast forward started (1) or stopped (0) (sched.c; recomp.h, sched_fast_forward_on). The
 * readout's window is a second of wall time, so time at the fast-forward speed is never judged:
 * the readout hides and no window counts towards the report. An overlapping window after
 * resume gives FPS with no speed verdict when it includes earlier-clock service. */
void ace_note_fast_forward(int on);
/* The display flipped to the `bytes`-long buffer at VRAM offset `fb` at `vcount`
 * (display_present_active, before the presenter's own slot rule). Feeds the detector and,
 * once a second of `now_ns`, the readout. Returns 1 when the flip shows a new frame: the
 * buffer was drawn or written since its own previous flip, or it is not the buffer the
 * previous flip named. */
int ace_flip(uint32_t fb, uint32_t bytes, uint32_t vcount, uint64_t now_ns);
/* The readout as last judged; 0 before the first window. */
int ace_readout_view(AceReadoutView *out);
AceRate ace_rate_stable(void);
/* Observation counters (presenter cell A3: all zero with Ace off). */
typedef struct {
    uint64_t draws, flips, new_frames, windows, gpu_wait_ns;
} AceCounters;
void ace_counters(AceCounters *out);

/* ---- the game's own rate in every mode, and the work limit from it (#5939) ------------------- */

/* The display flipped to the buffer at `fb`, with Ace on or off. A flip to another buffer than the
 * one before it is a new picture; the drawing is not watched, so a title that redraws one buffer
 * and flips to it again counts no pictures here, and its rate stays unknown. Costs a comparison a
 * flip and a sum over ACE_DET_WINDOW intervals a picture. */
void ace_note_title_flip(uint32_t fb, uint32_t vcount);
/* The class the game's new pictures come at: ace_flip's detector with Ace on, which sees the
 * drawing too, else the flips above. And how many new pictures there were. */
AceRate ace_title_rate(void);
uint64_t ace_title_pictures(void);

/* The work limit a presenter gives the system for one picture (Android's performance hint, #4578),
 * and the work it reports against it. The limit is that of 59.94, or that of the rate the screen
 * gets pictures at (ace_display_rate_hz) while that is slower and the work shows that the game
 * means it. The rate alone does not: a 60 FPS game that needs 20 ms for a picture misses every
 * second VBLANK and reads as 30 too, and with a longer limit nothing would tell the system that
 * it is late. So:
 *  - A longer limit needs ACE_WORK_LIMIT_PICTURES in a row at the class, most of them with less
 *    work than the 59.94 limit: such a game could have shown more pictures, and did not. All the
 *    work since the picture before counts, however often the title set its buffer meanwhile.
 *  - It is dropped when that has not been seen again for ACE_WORK_LIMIT_HOLD_NS. With the longer
 *    limit the system may slow the thread until the pictures no longer fit; under the short one
 *    a game that means its rate then shows it again within a second or two, and one that has
 *    since become a slow 60 FPS game does not.
 *  - A faster class, or none, takes it away at once, and then a longer one waits for the same
 *    time, so a game that goes back and forth does not send one change after another.
 *  - STATIC says nothing about the game's rate, so a still picture leaves the limit alone.
 * The work is the thread's own processor time. A 60 FPS game held back by something else, such as
 * the GPU, still reads as one that means its rate. */
#define ACE_WORK_LIMIT_HOLD_NS 30000000000ull
#define ACE_WORK_LIMIT_PICTURES 32u
typedef struct {
    int64_t ns;              /* the limit in force; 0 before the first present */
    int64_t cpu_ns;          /* the thread's processor time at the last present */
    int64_t work_ns;         /* the work not reported yet */
    int64_t picture_work_ns; /* all work since the last new picture, reported or not */
    uint64_t pictures;       /* ace_title_pictures at the last present, */
    uint64_t picture_ns;     /* and when it last changed */
    AceRate judged;          /* the class the pictures below came at */
    uint32_t seen, fitting;  /* pictures judged so far, and those within the 59.94 limit */
    int means_it;            /* the last ACE_WORK_LIMIT_PICTURES fitted */
    uint64_t means_it_ns;    /* when that was last so with the longer limit in force */
    int held;                /* a faster class took a longer limit away, at held_ns */
    uint64_t held_ns;
} AceWorkLimit;
/* One present at now_ns, after `pictures` new ones, with the thread's processor time at cpu_ns (0
 * when it cannot be read). Sets l->ns and returns the work to report against it, or 0 for none: a
 * title may hand the window the same picture again, so with a longer limit the work of such a
 * present belongs to the next new picture. A picture that stands for longer than two limits is no
 * longer being worked on: from then on each present counts for itself. */
int64_t ace_work_limit_present(AceWorkLimit *l, AceRate rate, int smooth, uint64_t pictures,
                               uint64_t now_ns, int64_t cpu_ns);

/* ---- smooth motion: which frame each present shows ------------------------------------------- */

/* A title that flips a new frame every second VBLANK leaves every other VBLANK without a present.
 * Smooth motion fills it: the flip of frame B shows the in-between of A and B, and the VBLANK
 * after it shows B, so B reaches the screen one VBLANK late and nothing is ever guessed ahead of
 * the guest. Host side only: these presents read private copies (gpu_sdl3vk/ace_smooth.h), and
 * the flip's own present still gives the capture and guest VRAM the real frame.
 *
 * x2 needs steady 30 FPS. Match display also accepts steady 60 FPS.
 * Outside those rates, show each frame and keep a copy for the next pair. */
typedef enum {
    ACE_SHOW_REAL = 0,     /* no new frame, or smooth off: this present is today's */
    ACE_SHOW_KEEP,         /* show the new frame and keep a copy */
    ACE_SHOW_BETWEEN,      /* show an in-between and hold the real frame */
    ACE_SHOW_OWED          /* a new frame while the one before it is owed: show that one, hold
                            * this one */
} AceShow;

typedef struct {
    AceShow show;          /* the flip's verdict, until its present takes it */
    int held;              /* a real frame the pass holds has not reached the screen */
    int owed;              /* its present came due and the display could not take it */
    uint32_t held_after;   /* the VCOUNT of the present that holds it */
    uint64_t flip_ns;      /* when the latest flip arrived */
    uint64_t held_ns;      /* when the in-between of the held frame was presented */
    uint64_t owed_ns;      /* the same for an owed frame the next flip's present shows */
    int owed_shown;        /* that present is on its way: its HELD note is the owed frame's */
    int reflip;            /* this flip shows the held frame again: it is the held present */
    int owed_next;         /* this OWED verdict is a re-flip's: the frame it holds is owed too */
    uint64_t frame_seq;    /* new frames flipped with smooth motion on */
    uint64_t taken_seq;    /* the newest of them whose verdict a present took */
    uint64_t owed_seq;     /* taken_seq before an OWED verdict was taken, for its present's failure */
    uint64_t untake_seq;   /* taken_seq before the latest verdict a present took, for ace_pace_untake */
    int untake_ok;         /* that take can still be undone */
    uint64_t unpaired;     /* in-betweens refused: the frame before never reached a present */
    uint64_t superseded;   /* held frames never shown: replaced by a flip before their VBLANK's
                            * present, at fast forward, or given up when a present failed and
                            * none can be tried again */
    uint64_t busy;         /* held presents the display could not take: busy, or failed and tried
                            * again by the present that takes over */
} AcePace;

void ace_pace_reset(AcePace *p);
/* A flip. The verdict stands until ace_pace_take. A flip of the unchanged frame (a title that
 * flips each frame twice) shows the held frame, so that present is the held one. A new frame
 * that arrives before the held frame's present supersedes it: smooth motion's one VBLANK of
 * delay does not fit a frame shown for one VBLANK. A flip that arrives while the held frame is
 * owed (its present came due and the display could not take it) never replaces it: the
 * verdict is OWED, the present shows the owed frame in place of an in-between, and the flip's
 * own frame is held. That holds for a new frame, and for a re-flip whose frame is newer than
 * the held one (the flips in between found the display busy, so no present took it). The
 * re-flip's present was that frame's own, so the frame it holds is owed in turn and the next
 * present shows it. So every frame whose present the display took is shown, in order, and a
 * display that takes only every second present gets the real frames. */
void ace_pace_flip(AcePace *p, int new_frame, AceRate rate, int smooth, uint64_t now_ns);
/* The flip's present: returns the verdict and clears it. An in-between is made only of two
 * consecutive frames: when the frame before this one never reached a present (the presenter's
 * slot rule dropped its flip, or the present failed), the pass holds an older frame, and an
 * in-between of the two would put whatever moved between them in the wrong place, or lose it.
 * Such a verdict becomes KEEP (the real frame is shown and kept) and is counted in `unpaired`.
 * An OWED verdict shows the held frame, which is always the pass's newest before this record,
 * however many flips the display missed; one left over after a present showed the held frame
 * becomes KEEP. */
AceShow ace_pace_take(AcePace *p);
/* The present that showed the owed frame failed after its submission, and the renderer can
 * present again: nothing reached the screen, and the pass has dropped the frame it recorded
 * (ace_smooth_unrecord). As when the display is busy, the frame stays owed and the OWED verdict
 * stands, so the present that takes over (gui_present's CPU present of the same flip) shows it;
 * failing that, the next VBLANK or the next flip. Counted in `busy`. */
void ace_pace_owed_failed(AcePace *p);
/* The present that took the latest verdict failed before its submission, so the pass's record for
 * it was undone (ace_smooth_discard) and the pass does not hold that frame: the frame is not
 * taken, and the next new frame, which would be paired with it, becomes KEEP and is counted in
 * `unpaired`, as for a frame that never reached a present. Nothing for a REAL verdict, or a
 * second time. */
void ace_pace_untake(AcePace *p);
/* The in-between went to the screen at now_ns (the presenter's clock): the frame is held for the
 * VBLANK after `vcount`. Without smooth motion the frame would have been shown then, so the
 * held present's time less this one is the delay smooth motion adds. */
void ace_pace_shown_between(AcePace *p, uint32_t vcount, uint64_t now_ns);
/* The owed frame went to the screen with the flip of the frame after it, at now_ns: that frame
 * is now the held one, for the VBLANK after `vcount`. */
void ace_pace_shown_owed(AcePace *p, uint32_t vcount, uint64_t now_ns);
/* One VBLANK. Returns 1 when the held frame is due. It stays held until a present shows it
 * (ace_pace_held_shown) or gives it up (ace_pace_held_missed). */
int ace_pace_vblank(AcePace *p, uint32_t vcount);
/* A present showed a held frame. Returns when that frame's in-between was presented. */
uint64_t ace_pace_held_shown(AcePace *p);
/* The held frame's present was due and did not show it. `retry`: the display was too busy to
 * take a frame, so the frame is owed and tried again at the next VBLANK, or shown by the next
 * flip. Otherwise the present failed or the window closed, and the frame is given up and
 * counted: a failure that repeats (a minimised window, say) must not leave an old frame waiting
 * to be shown after the newer ones. */
void ace_pace_held_missed(AcePace *p, int retry);

/* A flip while smooth motion has stepped aside (AceStep) and no frame is held: its present shows
 * the frame as it comes, as with smooth motion off, and the pass keeps no copy. The frame still
 * counts, so the first frame after the pause is not paired with one from before it
 * (ace_pace_take makes it KEEP, counted in `unpaired`). */
void ace_pace_aside(AcePace *p, int new_frame, uint64_t now_ns);

typedef enum {
    ACE_PRESENT_REAL = 0,  /* the flip's own frame */
    ACE_PRESENT_BETWEEN,   /* an in-between */
    ACE_PRESENT_HELD,      /* the held frame, one VBLANK after its flip */
    ACE_PRESENT_KINDS
} AcePresentKind;

/* Present-to-present time in 1 ms bins, the last bin open-ended. */
#define ACE_PACE_BINS 50u

typedef struct {
    uint64_t kind[ACE_PRESENT_KINDS];
    uint64_t interval[ACE_PACE_BINS];
    uint64_t interval_count;
    uint64_t interval_sum_ns;
    uint64_t hold_count;
    uint64_t hold_sum_ns;         /* flip to held present: the delay smooth motion adds */
    uint64_t hold_max_ns;
    /* The pace machine's counts (AcePace), filled in by ace_pace_stats; ace_pace_stats_add
     * leaves them alone. */
    uint64_t superseded;          /* held frames that never reached the screen */
    uint64_t busy;                /* held presents the display could not take */
    uint64_t last_ns;
} AcePaceStats;

/* The kind of the flip's present when it shows no in-between: REAL, or HELD for a re-flip. */
AcePresentKind ace_pace_flip_kind(const AcePace *p);

/* The run's verdict for the flip ace_flip just saw. */
AceShow ace_smooth_take(void);
/* The present of an in-between the show pass made reached the screen: the frame is held for the
 * VBLANK after. It counts nothing; ace_smooth_note_present counts what the swapchain accepted. */
void ace_smooth_shown_between(uint64_t now_ns);
/* The present that showed the owed frame in place of an in-between reached the screen, and the
 * show pass kept the new frame: that one is held for the VBLANK after. When that present fails
 * after its submission, the owed frame stays owed for the present that takes over
 * (ace_smooth_owed_failed); when it failed before, or the renderer can present nothing any more,
 * it is given up (ace_smooth_held_missed with retry 0). */
void ace_smooth_shown_owed(uint64_t now_ns);
/* ace_pace_owed_failed for the run. */
void ace_smooth_owed_failed(void);
/* ace_pace_untake for the run. */
void ace_smooth_untake(void);
/* 1 when the held frame is the newest one flipped, so smooth motion itself brings the newest
 * picture to the screen: at the next VBLANK, or, while the display is busy, at a later one. */
int ace_smooth_holds_newest(void);
/* One VBLANK: 1 when the held frame should be presented now. Off, it reads nothing. */
int ace_smooth_vblank(uint32_t vcount);
/* The held frame's present did not show it (ace_pace_held_missed). */
void ace_smooth_held_missed(int retry);
/* A flip's own present found the display busy. When that flip re-showed the held frame, the
 * frame is owed. */
void ace_smooth_flip_busy(void);
/* A present reached the swapchain (the presenter accepted it). A flip's present that showed no
 * in-between is passed as REAL and counted as HELD when it re-showed the held frame. This is also
 * what the readout's "SMOOTH n" counts: an in-between, a held frame, and a flip's own frame when
 * it was not shown before; a present the presenter dropped is not noted and not counted. */
void ace_smooth_note_present(AcePresentKind kind, uint64_t now_ns);
void ace_pace_stats(AcePaceStats *out);
void ace_pace_stats_add(AcePaceStats *s, AcePresentKind kind, uint64_t now_ns);

/* ---- smooth motion: stepping aside when the device cannot keep up ---------------------------- */

/* An in-between is extra work for the graphics chip, and the held present after it is one more for
 * the display. A device that has no room for them shows fewer pictures than it would without, and
 * a present that blocks holds up the thread that also makes the sound (#5721). This rule watches
 * for that and makes fewer in-betweens, at last none, then tries again after a pause.
 *
 * It is arithmetic on what it is told and reads no clock. Time is cut into slices of a quarter
 * second. A slice is slow when an eighth or more of its real frames had trouble: never shown,
 * shown more than ACE_STEP_LATE_NS after their in-between, or their in-between dropped because
 * the graphics chip was behind. It is dear when its in-betweens took the graphics chip more than
 * their share each: half of the time between two presented pictures, since the game's own
 * drawing needs the rest. Three slow or three dear slices of the newest four are too many. So a
 * steady shortage is answered in about a second, and one hitch of up to a slice, which spoils two
 * slices at most, never is.
 *
 * Each step down halves the in-betweens between two real frames, so the one of smooth=x2 becomes
 * none. The pause before the next try starts at ACE_STEP_PAUSE_NS and doubles up to
 * ACE_STEP_PAUSE_MAX_NS. It starts over once a try has lasted a minute and as long as the pause
 * before it. When the one in-between of a pair took the graphics chip longer than the two frames
 * last, no short pause helps and each new try would only cost pictures: the pause is the longest
 * one at once. */
#define ACE_STEP_SLICE_NS 250000000ull
#define ACE_STEP_SLICES 4u
#define ACE_STEP_BAD_SLICES 3u
#define ACE_STEP_MIN_FRAMES 4u          /* a slice with fewer real frames is not judged */
#define ACE_STEP_LATE_NS 25025000ull    /* one and a half VBLANKs; a held frame is due after one */
#define ACE_STEP_PAUSE_NS 10000000000ull
#define ACE_STEP_PAUSE_MAX_NS 640000000000ull
#define ACE_STEP_SETTLED_NS 60000000000ull
#define ACE_STEP_MIN_COSTS 3u           /* in-betweens of a try whose cost is known, to judge it */
typedef enum { ACE_STEP_NONE = 0, ACE_STEP_SLOW, ACE_STEP_DEAR, ACE_STEP_WHYS } AceStepWhy;

typedef struct {
    uint32_t full;          /* in-betweens between two real frames when nothing is wrong */
    uint32_t now;           /* how many may be made; 0: smooth motion has stepped aside */
    uint64_t pair_ns;       /* the time between two real frames */
    int open;               /* a slice is running */
    uint64_t slice_ns;      /* when it began */
    uint32_t frames, trouble;
    uint64_t cost_ns;
    uint32_t costs;
    uint32_t slow, dear;    /* one bit for each of the newest slices, the newest lowest */
    uint64_t pause_ns;      /* the latest pause, 0 before the first */
    uint64_t retry_ns;      /* when to try more again, while now < full */
    uint64_t since_ns;      /* when the present number was first tried */
    uint64_t try_cost_ns;   /* the graphics time of this try's in-betweens, and how many */
    uint32_t try_costs;
    int started;
    uint64_t steps[ACE_STEP_WHYS]; /* steps down, by reason */
} AceStep;

void ace_step_reset(AceStep *s, uint32_t full, uint64_t pair_ns);
/* A new real frame was flipped at now_ns; `trouble` real frames were found lost, late or without
 * their in-between since the last call. Returns the reason for a step down, ACE_STEP_NONE
 * otherwise; `now` holds the number after a step down or a new try. */
AceStepWhy ace_step_frame(AceStep *s, uint64_t now_ns, uint32_t trouble);
/* An in-between took the graphics chip `ns`. */
void ace_step_cost(AceStep *s, uint64_t ns);
/* The frames that come next say nothing about the ones before (another frame rate, a pause, fast
 * forward, a window that shows nothing): the open slice and the ones kept are dropped. The pause
 * goes on. */
void ace_step_break(AceStep *s);
/* What an in-between may take now. */
uint64_t ace_step_share_ns(const AceStep *s);

/* ---- smooth motion at the display's own rate: which picture each refresh shows (#5196) -------- */

/* The presenter also serves refreshes between guest VBLANKs.
 *
 * Real frames are numbered from 1 as they arrive. A point x runs through them by the same step at
 * each refresh: the refresh over the time between two real frames, or 1/n exactly when the display
 * is within 1% of n times the game (29.97 on 60 is 2, on 90 is 3). Nothing is predicted: an in-between
 * is named only once both of its frames have arrived, so the first frame has none. A refresh whose x
 * is within half a step of a real frame shows that frame itself, so each real frame has one refresh of
 * its own, in order; any other shows the in-between at x. When the next frame is late, the screen
 * keeps the real frame it has, and x goes on from there: the pictures then run one refresh later,
 * which also takes up a jitter of the arrivals. Once ACE_MATCH_WINDOW frames in a row have come with
 * most of a refresh to spare, or more than one whole frame waits, an in-between is left out to catch
 * up, never a real frame.
 *
 * With one in-between allowed on a 60 Hz display this is what smooth=x2 shows. */
#define ACE_MATCH_WINDOW 32u
typedef enum {
    ACE_MATCH_HOLD = 0,    /* nothing new: the screen keeps its picture */
    ACE_MATCH_REAL,        /* the real frame `frame` */
    ACE_MATCH_BETWEEN      /* between `frame` - 1 and `frame`, `at` of the way, 0 < at < 1 */
} AceMatchKind;

typedef struct {
    AceMatchKind kind;
    uint64_t frame;
    double at;
} AceMatchShow;

typedef struct {
    double step;           /* what x moves by; 1 or more: only real frames are shown */
    uint32_t every;        /* refreshes for each picture, more than 1 with fewer in-betweens */
    uint32_t tick;
    uint64_t newest;       /* the newest real frame that arrived */
    uint64_t shown;        /* the newest one shown */
    double x;
    double spare;          /* the least room before an arrival since the window began */
    uint32_t window;       /* arrivals in it */
    int skip;              /* leave out one in-between */
    uint64_t late;         /* refreshes that waited for a late frame */
    uint64_t skipped;      /* in-betweens left out to catch up */
    uint64_t lost;         /* real frames never shown: several came within one refresh */
} AceMatch;

/* Optional host work on the scheduler thread. Returns the next host deadline, or zero. */
extern uint64_t (*ace_match_pump)(uint64_t now_ns);
/* NULL enables interpolation. Otherwise show real frames and any nonempty reason. */
const char *ace_match_configure(AceMatch *m, uint64_t refresh_ns);
void ace_match_reset(AceMatch *m);
/* The most in-betweens two real frames `pair_ns` apart have room for on this display. */
uint32_t ace_match_most(uint64_t refresh_ns, uint64_t pair_ns);
/* The rates, whenever one changes. pair_ns is 0 while the title holds no steady rate: each real
 * frame is then shown as it comes. `betweens` is the most in-betweens to make between two real
 * frames (AceStep.now); 0 shows real frames alone, with no added delay. */
void ace_match_rates(AceMatch *m, uint64_t refresh_ns, uint64_t pair_ns, uint32_t betweens);
/* A real frame arrived. */
void ace_match_frame(AceMatch *m);
/* One refresh of the display. */
AceMatchShow ace_match_present(AceMatch *m);

/* The run's rule. It judges only while the scheduler paces the guest to real time and the title
 * holds 30, so a deterministic-clock run keeps every in-between whatever the host's speed. */
/* The flip's in-between was dropped: the graphics chip had not finished the presents before. */
void ace_smooth_note_dropped(void);
/* The graphics time of an in-between that reached the screen. */
void ace_smooth_note_cost(uint64_t gpu_ns);
/* The host time one present of an in-between or a held frame took from its show pass to its end:
 * recording, submission and vkQueuePresentKHR, on the thread that runs the game. */
void ace_smooth_note_present_time(uint64_t host_ns);
/* 1 once in a run, after smooth motion first stepped aside: the player is told then. */
int ace_smooth_aside_notice(void);
/* 1 while smooth motion is on and has not stepped aside. Aside, the screen gets the frames a run
 * without it shows, so what the presenter asks the system for has to be that run's too. */
int ace_smooth_makes(void);
/* After every flip's present: whether the window can show nothing now (sdl3vk_present_unseen).
 * While it can't, a frame that is not shown is no evidence about the device, so nothing is judged
 * and no try is made. */
void ace_smooth_note_unseen(int unseen);
typedef struct {
    uint64_t steps[ACE_STEP_WHYS];
    uint64_t dropped;
    uint64_t cost_count, cost_sum_ns, cost_max_ns;
    uint64_t present_count, present_sum_ns, present_max_ns;
    uint64_t aside_ns;      /* with no in-betweens, up to the newest flip */
    int aside;              /* now */
} AceStepStats;
void ace_step_stats(AceStepStats *out);

/* ---- smooth motion: what an in-between moved ------------------------------------------------- */

/* The presenter measures every in-between it makes against its two real frames
 * (gpu_sdl3vk/ace_smooth.h, AceSmoothMotion): over the pixels that differ between the two frames,
 * `sum_old` and `sum_new` are the in-between's summed distance to the old and to the new frame.
 * Its phase is sum_old / (sum_old + sum_new): 0 for a repeat of the old frame, one half when the
 * changing content sits half-way, 1 for the new frame. The weight is how much of a picture of
 * its own that makes it, in thousandths: 2 * min(sum_old, sum_new) / (sum_old + sum_new), so 0
 * at either end and 1000 at one half, and 0 when nothing differs. A plain blend of the two
 * frames also weighs 1000: the weight says the content is between the frames, not that it is
 * sharp. */
uint32_t ace_motion_weight_milli(uint32_t sum_old, uint32_t sum_new);

typedef struct {
    uint64_t measured;      /* in-betweens measured */
    uint64_t moving;        /* sampled pixels that differ between the two real frames */
    uint64_t eq_old;        /* of those, shown as the old frame */
    uint64_t eq_new;        /* of the rest, shown as the new frame */
    uint64_t sum_old;       /* summed distance of the moving pixels to the old frame */
    uint64_t sum_new;       /* and to the new frame */
    uint64_t novel;         /* pixels the two frames agree on that the in-between shows otherwise */
    uint64_t weight_milli;  /* the sum of the in-betweens' weights */
    uint64_t unread;        /* in-betweens whose measurement could not be read */
} AceMotionStats;

/* One in-between's measurement, read once its commands have finished on the GPU. Feeds the
 * readout's window and the report's `smooth_motion`. */
void ace_smooth_note_motion(uint32_t moving, uint32_t eq_old, uint32_t eq_new, uint32_t sum_old,
                            uint32_t sum_new, uint32_t novel);
/* An in-between whose measurement was gone when it came due: counted, never guessed. */
void ace_smooth_note_motion_unread(void);
void ace_motion_stats(AceMotionStats *out);

/* When a measurement may be read. The show pass records an in-between and its measurement into
 * the present's command buffer, which goes to the GPU in one numbered submission. The presenter
 * counts the submissions it has seen finished, in submission order (gpu_sdl3vk/sdl3vk.h,
 * sdl3vk_present_completed), so a measurement may be read once that count has reached its
 * submission. Pure: the presenter feeds it (gui.c) and reads what is due. */
#define ACE_MOTION_PENDING 8u
typedef struct {
    uint64_t serial[ACE_MOTION_PENDING];
    uint64_t submission[ACE_MOTION_PENDING];
    uint32_t head, count;
    uint64_t dropped;       /* serials dropped because the queue was full */
} AceMotionQueue;

void ace_motion_queue_reset(AceMotionQueue *q);
/* In-between `serial` reached the screen, its commands in `submission`. Returns 0 when the queue
 * is full; the serial is then dropped and counted. */
int ace_motion_queue_made(AceMotionQueue *q, uint64_t serial, uint64_t submission);
/* The oldest serial whose submission has finished by `completed` (the newest submission seen
 * finished), removed from the queue; 0 when none is due. */
uint64_t ace_motion_queue_due(AceMotionQueue *q, uint64_t completed);

/* What smooth motion's in-betweens read besides the pixels (gpu_sdl3vk/ace_hud.c and ace_smooth.c,
 * contract section 10.6), counted so a title where the HUD rule or the depth gate never applies
 * shows in the report instead of looking like one where it works. */
typedef struct {
    /* The boxes of through-mode draws (ace_hud.c). */
    uint64_t boxes_kept;          /* kept as HUD */
    uint64_t boxes_merged;        /* the second triangle of a quad: the same box again */
    uint64_t boxes_large;         /* a quarter of the screen or more: a backdrop */
    uint64_t boxes_target;        /* samples a render target: a post effect */
    uint64_t boxes_outside;       /* nothing on screen (off the edge, empty or not a number) */
    uint64_t boxes_full;          /* past the 1024-box or two-screen limit: that frame has no mask */
    /* What each GPU present published. */
    uint64_t frames_mask;         /* with a mask */
    uint64_t frames_overflow;     /* without one: its list went past a limit */
    uint64_t frames_depth;        /* with depth */
    uint64_t frames_depth_unwritten; /* without: no draw wrote that depth image since it was last
                                      * handed on, so it holds an older frame's depth */
    uint64_t frames_depth_none;   /* without: the target has no depth image */
    uint64_t published_unshown;   /* published, but the show pass took another image (a CPU frame,
                                   * or a present that never reached it) */
    /* The pairs an in-between was made from (ace_smooth.c). */
    uint64_t pairs;
    uint64_t pairs_mask;          /* both frames had a mask */
    uint64_t pairs_depth;         /* both frames had depth */
    uint64_t depth_refused;       /* frames whose depth image was smaller than the frame */
} AceSmoothAuxStats;

/* The renderer's latest totals, for the report and the exit line. */
void ace_smooth_aux_report(const AceSmoothAuxStats *s);

/* ---- late pad sampling (pad=late, contract 11.3.9) ------------------------------------------ */

/* A 60 FPS game logic package names the instruction where each logic update begins (section 9.5).
 * A title that reads its pad at the top of the update and then waits for the VBLANK after its
 * draw hands the display a picture built from a pad sample that is almost a whole period old by
 * the time that VBLANK comes. With pad=late the update's thread is held at the boundary until
 * shortly before the next VBLANK deadline, and the newest pad sample, which the guest has not
 * read yet, is refreshed from the host's input when the hold ends. The update computes what it
 * would have computed with that input, and the VBLANK schedule is unchanged: the hold only moves
 * the update's start later inside its own period. A late verdict alone says nothing about
 * frame loss. A VBLANK delivered before the next read can add a sample. At a test-first
 * flip wait a delivered edge can save the wait. With the counter still zero and an edge pending,
 * a permitted wait blocks until the following edge (for example, 17 ms from a VBLANK becomes
 * 33.4 ms including the wait). The refreshed sample is built as a
 * VBLANK latch of the same host input would be (hle_route.c, ctrl_host_sample: buttons, stick
 * and stick=<counts> remap). It keeps every press the sample carried (a pulse, a button down in
 * it and up in the sample before, an unread earlier sample's press still down), so a press that
 * sample delivered is never lost; a pulse the refresh consumed into a sample no guest call reads
 * goes into the next sample too. Any guest read, peek or latch call that was handed the sample
 * (hle_input.c) leaves it as it was.
 *
 * The plan decides how long to hold. An update's work is the time from the end of its hold to
 * its thread's first VBLANK wait. A flip wait ends measurement even if skipped or rejected
 * with CAN_NOT_WAIT (sr_enhancement_update_waits). The hold leaves room for the longest
 * work of the last ACE_PAD_COSTS updates, a quarter of it again and ACE_PAD_MARGIN_NS, and holds only once
 * ACE_PAD_WARM updates in a row were measured. An update whose work ends after the deadline it
 * was held for is late: holding stops for ACE_PAD_BACKOFF_UPDATES updates and the margin grows
 * by ACE_PAD_MARGIN_STEP_NS, the added part up to ACE_PAD_MARGIN_MAX_NS. An update whose
 * boundary and wait have a pause or a change of speed between them is dropped (interrupted):
 * no cost, no verdict. A boundary reached again before the
 * previous update waited for a VBLANK (a load, a title that waits some other way) leaves that
 * update unmeasured and starts the warm count again, so a title whose updates do not end in a
 * VBLANK wait is never held. Callers pass the host clock in nanoseconds and one VBLANK period on
 * it. A deadline more than one period ahead (a paced clock running ahead of the host's) is not
 * planned against: no hold, and the warm count starts again; so every hold is shorter than one
 * period. */
#define ACE_PAD_COSTS 64u
#define ACE_PAD_WARM 30u
#define ACE_PAD_MIN_HOLD_NS 1000000ull
#define ACE_PAD_MARGIN_NS 2000000ull
#define ACE_PAD_BACKOFF_UPDATES 300u
#define ACE_PAD_MARGIN_STEP_NS 1000000ull
#define ACE_PAD_MARGIN_MAX_NS 6000000ull

typedef struct {
    uint64_t cost[ACE_PAD_COSTS];    /* the work of the last updates, ns */
    uint32_t ncost, next;
    uint32_t warm;                   /* measured updates in a row */
    uint32_t backoff;                /* updates left with no hold after a late one */
    uint64_t extra_margin_ns;        /* added after late updates */
    int open;                        /* an update is between its boundary and its first wait */
    int held;                        /* that update was held */
    uint64_t release_ns;             /* when its work began */
    uint64_t deadline_ns;            /* the VBLANK deadline it had at its boundary, 0 if none */
    uint64_t updates;                /* boundaries seen */
    uint64_t measured;               /* updates whose work was measured */
    uint64_t unmeasured;             /* updates that reached the next boundary without a wait */
    uint64_t held_updates;
    uint64_t hold_ns_sum, hold_ns_max;
    uint64_t late_held;              /* held updates whose work ended after their deadline */
    uint64_t late_unheld;            /* the same for updates that were not held */
    uint64_t refreshed;              /* pad samples refreshed at the end of a hold */
    uint64_t far_deadlines;          /* boundaries whose deadline was more than a period ahead */
    uint64_t interrupted;            /* updates dropped: a pause or speed change before the wait */
} AcePadPlan;

void ace_pad_plan_reset(AcePadPlan *p);
/* At the update boundary. deadline_ns is the next VBLANK deadline on the host clock (0 when
 * VBLANKs are not paced to it) and period_ns one VBLANK period; allow is 0 when the hold may not
 * run (pad=off, the thread cannot wait here, or no refresh could follow), so the plan only
 * measures. Returns how long to hold, 0 for none, always less than period_ns. */
uint64_t ace_pad_plan_begin(AcePadPlan *p, uint64_t now_ns, uint64_t deadline_ns, uint64_t period_ns,
                            int allow);
/* The hold is over (or there was none): the update's work starts now. */
void ace_pad_plan_release(AcePadPlan *p, uint64_t now_ns);
/* The update's thread waits for a VBLANK: its work is done. Returns 1 for a miss. */
int ace_pad_plan_wait(AcePadPlan *p, uint64_t now_ns);
/* A pause or a change of speed came between the update's boundary and its wait: the update is
 * closed with no cost and no verdict, and the plan's costs, back-off and margin stay as they were. */
void ace_pad_plan_interrupt(AcePadPlan *p);
/* The run's plan (pad=late asked for: the runtime's boundary hook drives it). */
AcePadPlan *ace_pad_plan(void);

/* Input latency, the runtime's own measure: for each presented new guest frame the guest set
 * after a pad read (any read path, peeks and latches included) that no earlier measured frame was
 * charged with, the host time from the input poll behind the newest sample read to the runtime's
 * present of the frame. Every other present, a repeat of the frame already shown, pixels the CPU
 * changed in it or a new frame set with no such read, is counted in without_read and not measured:
 * the age of an older read is not the latency of that frame. A present the presenter refused is in
 * neither. Half-millisecond bins; the last bin holds everything above. */
#define ACE_LAT_BIN_NS 500000ull
#define ACE_LAT_BINS 160u
typedef struct {
    uint64_t count, sum_ns, max_ns;
    uint64_t without_read;          /* presents of a repeat or with no read since the last measured */
    uint64_t bin[ACE_LAT_BINS];
} AceLatency;
void ace_latency_reset(AceLatency *l);
void ace_latency_note(AceLatency *l, uint64_t ns);
/* The upper edge of the bin that holds the pct-th percentile, in ns (0 with no samples). */
uint64_t ace_latency_percentile_ns(const AceLatency *l, unsigned pct);
/* One presented frame's latency into the run's measure, or a present that is not measured: a
 * repeated frame, or a new one with no pad read since the last measured frame. Both count only
 * while the run's line asks for pad=late, so a run without it reports neither. */
void ace_note_input_latency(uint64_t ns);
void ace_note_frame_without_read(void);
/* 1 when Ace is on and the run's line asks for pad=late (whether or not the part later proves
 * unavailable): only then does the runtime plan, hold, refresh or measure anything for it. */
int ace_pad_requested(void);

/* ---- the per-run report -------------------------------------------------------------------- */

/* The worst case, every block present, every number at its widest and a spec of ACE_SPEC_MAX - 1
 * characters, is about 6 KB; ace_selftest's cell_report_worst checks that it fits with room for
 * eight more features of its average size. The player reads the report into a buffer of this size
 * (player_ace_last_session_line) and refuses a longer file. */
#define ACE_REPORT_MAX 16384u
/* The report's JSON for the run so far; 0 when it would not fit. */
size_t ace_report_json(char *out, size_t cap);
/* Settles the features that never ran (ace_confirm), then writes the report (SR_ACE_REPORT,
 * through a temporary file that atomically replaces the old report) and the exit stamp. An
 * empty SR_ACE_REPORT writes no file. Ace off: does nothing. Safe to call more than once. */
void ace_finish(void);
/* A callback ace_finish runs first, so a count the runtime keeps (the culling hook's untracked
 * matrices) is read after the last frame on every exit path that writes the report, the exit-at-VBLANK one
 * included.
 * It may call ace_confirm, ace_feature_unavailable and ace_set_cull_untracked; it must be safe to
 * run more than once. NULL clears it. */
void ace_set_finish_hook(void (*hook)(void));

/* ---- fast forward's keys (recomp.h, sched_fast_forward_on) ---------------------------------- */
/* The game window sets these: a hold (Tab while it is held) and a toggle (F9). They only ask;
 * the scheduler decides at each VBLANK whether this run may fast forward. */
void ace_ff_hold(int on);
void ace_ff_toggle(void);
int ace_ff_requested(void);   /* 1 while the hold or the toggle is on, and never in an online room */
/* The game joined (1) or left (0) a room in Online play or Local play (hle_network.c). In a room the
 * game runs at a PSP's speed (#5841): fast forward's keys ask for nothing, and load=fast skips no
 * wait. A toggle that is on works again once the game has left, a lost lobby included. */
void ace_online_room(int in_room);
/* What the player reads when a run with 60 FPS game logic or cheats may not go online (hle_network.c).
 * Here, so ace-ui-selftest lays out the same words the runtime shows. */
#define ACE_ONLINE_REFUSED_HEAD "Can't play online"
#define ACE_ONLINE_REFUSED_TEXT \
    "Turn off 60 FPS and cheats for this game, then start it again. Online, everyone plays the original game."

#endif /* SR_ACE_H */
