/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/*
 * ace.c - Ace Mode's launch line, stamps, 30 Hz detector, speed readout and per-run report
 * (contract in ace.h). C library only.
 */
/* setenv (ace_lite_profile_apply) is POSIX: a strict C11 compile declares it only on request. */
#if !defined(_WIN32) && defined(__STRICT_ANSI__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "ace.h"
#include "../core/nk_input_profile.h"   /* nk_input_profile_axis_byte: the host's stick byte map */
#include "../ui/nk_ui_text.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <wchar.h>
#include <windows.h>   /* the report's UTF-16 path: _wfopen, MoveFileExW, DeleteFileW */
#endif

/* ---- the launch line ------------------------------------------------------------------------ */

static void why_set(char *why, size_t cap, const char *text) {
    if (why && cap) snprintf(why, cap, "%s", text);
}

static int value_on_off(const char *v, int *out) {
    if (strcmp(v, "on") == 0) { *out = 1; return 1; }
    if (strcmp(v, "off") == 0) { *out = 0; return 1; }
    return 0;
}

/* The line's keys. Each says whether a line must carry it, so the order of the table decides
   nothing for the parser: the rows that are not required (tier, stick, load, depth, ssaa, peak,
   glyphs, cull, mips, texpack, pad, shadow, texscale, smart2d,
   files, captions and lines) are the keys a line may leave out.
   Each also names the
   longest value ace_format writes for it, so ace_longest_line builds the longest line from this table
   alone. */
typedef enum {
    ACE_KEY_AF, ACE_KEY_TEXT, ACE_KEY_READOUT, ACE_KEY_NOTICE, ACE_KEY_WIDE, ACE_KEY_SMOOTH,
    ACE_KEY_SAS, ACE_KEY_TESS, ACE_KEY_TWIN, ACE_KEY_TIER, ACE_KEY_STICK, ACE_KEY_LOAD, ACE_KEY_DEPTH,
    ACE_KEY_SSAA,
    ACE_KEY_CULL, ACE_KEY_PEAK, ACE_KEY_GLYPHS,
    ACE_KEY_MIPS, ACE_KEY_TEXPACK,
    ACE_KEY_PAD, ACE_KEY_SHADOW,
    ACE_KEY_TEXSCALE, ACE_KEY_SMART2D,
    ACE_KEY_FILES, ACE_KEY_CAPTIONS,
    ACE_KEY_WIDESHAPE, ACE_KEY_LINES, ACE_KEY_TWEAKS
} AceKey;

static const struct {
    const char *name;
    AceKey key;
    int required;
    const char *longest;
} k_ace_keys[] = {
    {"af", ACE_KEY_AF, 1, "16"},
    {"text", ACE_KEY_TEXT, 1, "off"},
    {"readout", ACE_KEY_READOUT, 1, "off"},
    {"notice", ACE_KEY_NOTICE, 1, "off"},
    {"wide", ACE_KEY_WIDE, 1, "fill"},
    {"smooth", ACE_KEY_SMOOTH, 1, "match"},
    {"sas", ACE_KEY_SAS, 1, "sinc"},
    {"tess", ACE_KEY_TESS, 1, "off"},
    {"twin", ACE_KEY_TWIN, 1, "off"},
    {"tier", ACE_KEY_TIER, 0, "enhanced"},
    {"stick", ACE_KEY_STICK, 0, "126"},
    {"load", ACE_KEY_LOAD, 0, "fast"},
    {"depth", ACE_KEY_DEPTH, 0, "32"},
    {"ssaa", ACE_KEY_SSAA, 0, "4"},
    {"peak", ACE_KEY_PEAK, 0, "limit"},
    {"glyphs", ACE_KEY_GLYPHS, 0, "on"},
    {"cull", ACE_KEY_CULL, 0, "on"},
    {"mips", ACE_KEY_MIPS, 0, "on"},
    {"texpack", ACE_KEY_TEXPACK, 0, "on"},
    {"pad", ACE_KEY_PAD, 0, "late"},
    {"shadow", ACE_KEY_SHADOW, 0, "soft"},
    {"texscale", ACE_KEY_TEXSCALE, 0, "6"},
    {"smart2d", ACE_KEY_SMART2D, 0, "on"},
    {"files", ACE_KEY_FILES, 0, "patch"},
    {"captions", ACE_KEY_CAPTIONS, 0, "on"},
    {"lines", ACE_KEY_LINES, 0, "smooth"},
    {"wideshape", ACE_KEY_WIDESHAPE, 0, "21:9"},
    {"tweaks", ACE_KEY_TWEAKS, 0, "abcdefghijklmn0,abcdefghijklmn1,abcdefghijklmn2,abcdefghijklmn3,abcdefghijklmn4,abcdefghijklmn5,abcdefghijklmn6,abcdefghijklmn7"},
};

size_t ace_longest_line(char *out, size_t cap) {
    size_t used = 0;
    int n;
    if (!out || !cap) return 0;
    n = snprintf(out, cap, "v1");
    if (n < 0 || (size_t)n >= cap) { out[0] = '\0'; return 0; }
    used = (size_t)n;
    for (size_t i = 0; i < sizeof(k_ace_keys) / sizeof(k_ace_keys[0]); i++) {
        if (!k_ace_keys[i].longest) { out[0] = '\0'; return 0; }
        n = snprintf(out + used, cap - used, ";%s=%s", k_ace_keys[i].name, k_ace_keys[i].longest);
        if (n < 0 || (size_t)n >= cap - used) { out[0] = '\0'; return 0; }
        used += (size_t)n;
    }
    return used;
}

size_t ace_every_part_line(char *out, size_t cap) {
    static const char *const k_on[] = {"on", "fill", "x2", "sinc", "16", "4", "ace", "smooth"};
    char longest[2 * ACE_SPEC_MAX], trial[2 * ACE_SPEC_MAX];
    AceConfig c;
    const char *match;
    char *tier;
    if (!out || !cap) return 0;
    out[0] = '\0';
    if (!ace_longest_line(longest, sizeof(longest))) return 0;
    match = strstr(longest, ";smooth=match");
    if (!match || strlen(longest) >= cap) return 0;
    snprintf(out, cap, "%.*s;smooth=%s%s", (int)(match - longest), longest,
             ACE_HAS_SMOOTH_MATCH ? "match" : "off", match + strlen(";smooth=match"));
    tier = strstr(out, ";tier=enhanced");
    if (tier) {
        memmove(tier + strlen(";tier=ace"), tier + strlen(";tier=enhanced"),
                strlen(tier + strlen(";tier=enhanced")) + 1u);
        memcpy(tier + strlen(";tier="), "ace", 3u);
    }
    if (!tier || ace_parse(out, &c, NULL, 0) != 1) { out[0] = '\0'; return 0; }
    for (char *key = strchr(out, ';'); key != NULL; key = strchr(key + 1, ';')) {
        char *eq = strchr(key, '=');
        const char *rest;
        if (!eq) { out[0] = '\0'; return 0; }
        rest = strchr(eq, ';');
        for (size_t v = 0; v < sizeof(k_on) / sizeof(k_on[0]); v++) {
            snprintf(trial, sizeof(trial), "%.*s%s%s", (int)(eq + 1 - out), out, k_on[v], rest ? rest : "");
            if (strlen(trial) < cap && ace_parse(trial, &c, NULL, 0) == 1) {
                snprintf(out, cap, "%s", trial);
                break;
            }
        }
    }
    return strlen(out);
}

/* stick=<counts>: a decimal 1..ACE_STICK_COUNTS_MAX with no sign and no leading zero, so the
   line's text is the one ace_format writes. */
static int value_stick_counts(const char *v, int *out) {
    int n = 0;
    if (!v[0] || v[0] == '0' || strlen(v) > 3) return 0;
    for (const char *c = v; *c; c++) {
        if (*c < '0' || *c > '9') return 0;
        n = n * 10 + (*c - '0');
    }
    if (n < 1 || n > ACE_STICK_COUNTS_MAX) return 0;
    *out = n;
    return 1;
}

static int tweak_list_has(const char *list, const char *id, size_t len) {
    while (*list) {
        size_t n = strcspn(list, ",");
        if (n == len && !memcmp(list, id, n)) return 1;
        list += n;
        if (*list) list++;
    }
    return 0;
}

static int parse_tweaks(AceConfig *c, const char *value) {
    size_t used = 0;
    for (int i = 0; i < ACE_TWEAK_MAX; i++) {
        size_t n = strcspn(value, ",");
        if (!n || n >= ACE_TWEAK_ID_CAP || *value < 'a' || *value > 'z' ||
            strspn(value, "abcdefghijklmnopqrstuvwxyz0123456789_") != n ||
            tweak_list_has(c->tweaks, value, n)) return 0;
        if (used) c->tweaks[used++] = ',';
        memcpy(c->tweaks + used, value, n);
        used += n;
        if (!value[n]) return 1;
        value += n + 1;
    }
    return 0;
}

static int ace_parse_line(const char *spec, AceConfig *out, char *why, size_t why_cap,
                          int *explicit_load) {
    enum { KEYS = (int)(sizeof(k_ace_keys) / sizeof(k_ace_keys[0])) };
    AceConfig c;
    char buf[ACE_SPEC_MAX];
    int seen[KEYS] = {0};
    memset(&c, 0, sizeof(c));
    if (out) memset(out, 0, sizeof(*out));
    if (explicit_load) *explicit_load = 0;
    if (!spec) { why_set(why, why_cap, "unset"); return 0; }
    if (strcmp(spec, "off") == 0) { why_set(why, why_cap, ""); return 1; }
    if (strlen(spec) >= sizeof(buf)) { why_set(why, why_cap, "line too long"); return 0; }
    memcpy(buf, spec, strlen(spec) + 1u);

    char *field = buf;
    int first = 1;
    for (;;) {
        char *end = strchr(field, ';');
        if (end) *end = '\0';
        if (!field[0]) { why_set(why, why_cap, "empty field"); return 0; }
        if (first) {
            if (strcmp(field, "v1") != 0) { why_set(why, why_cap, "unknown version"); return 0; }
            first = 0;
        } else {
            char *eq = strchr(field, '=');
            int k = -1;
            if (!eq || eq == field || !eq[1]) { why_set(why, why_cap, "field is not key=value"); return 0; }
            *eq = '\0';
            const char *v = eq + 1;
            for (int i = 0; i < KEYS; i++)
                if (strcmp(field, k_ace_keys[i].name) == 0) k = i;
            if (k < 0) { why_set(why, why_cap, "unknown key"); return 0; }
            if (seen[k]) { why_set(why, why_cap, "duplicate key"); return 0; }
            seen[k] = 1;
            int ok = 0;
            switch (k_ace_keys[k].key) {
            case ACE_KEY_TWEAKS: ok = parse_tweaks(&c, v); break;
            case ACE_KEY_AF:
                ok = strcmp(v, "0") == 0 || strcmp(v, "2") == 0 || strcmp(v, "4") == 0 ||
                     strcmp(v, "8") == 0 || strcmp(v, "16") == 0;
                if (ok) c.af = atoi(v);
                break;
            case ACE_KEY_TEXT: ok = value_on_off(v, &c.text); break;
            case ACE_KEY_READOUT: ok = value_on_off(v, &c.readout); break;
            case ACE_KEY_NOTICE: ok = value_on_off(v, &c.notice); break;
            case ACE_KEY_WIDE:
                if (strcmp(v, "off") == 0) { c.wide = ACE_WIDE_OFF; ok = 1; }
                else if (strcmp(v, "fill") == 0) { c.wide = ACE_WIDE_FILL; ok = 1; }
                if (ok && c.wide && !ACE_HAS_WIDE) {
                    why_set(why, why_cap, "wide is not part of this build"); return 0;
                }
                break;
            case ACE_KEY_WIDESHAPE:
                if (strcmp(v, "adaptive") == 0) { c.wide_shape = ACE_WIDE_SHAPE_ADAPTIVE; ok = 1; }
                else if (strcmp(v, "16:9") == 0) { c.wide_shape = ACE_WIDE_SHAPE_16_9; ok = 1; }
                else if (strcmp(v, "21:9") == 0) { c.wide_shape = ACE_WIDE_SHAPE_21_9; ok = 1; }
                else if (strcmp(v, "32:9") == 0) { c.wide_shape = ACE_WIDE_SHAPE_32_9; ok = 1; }
                if (ok && c.wide_shape && !ACE_HAS_WIDE) {
                    why_set(why, why_cap, "wideshape is not part of this build"); return 0;
                }
                break;
            case ACE_KEY_SHADOW:
                if (strcmp(v, "off") == 0) { c.shadow = ACE_SHADOW_OFF; ok = 1; }
                else if (strcmp(v, "soft") == 0) { c.shadow = ACE_SHADOW_SOFT; ok = 1; }
                if (ok && c.shadow && !ACE_HAS_SHADOW) {
                    why_set(why, why_cap, "shadow is not part of this build"); return 0;
                }
                break;
            case ACE_KEY_CULL:
                ok = value_on_off(v, &c.cull);
                if (ok && c.cull && !ACE_HAS_CULL) {
                    why_set(why, why_cap, "cull is not part of this build"); return 0;
                }
                break;
            case ACE_KEY_TEXPACK:
                ok = value_on_off(v, &c.texpack);
                if (ok && c.texpack && !ACE_HAS_TEXPACK) {
                    why_set(why, why_cap, "texpack is not part of this build"); return 0;
                }
                break;
            case ACE_KEY_TEXSCALE:
                /* off, or one digit from 2 to ACE_TEXSCALE_MAX: the xBRZ factor. */
                if (strcmp(v, "off") == 0) { c.texscale = 0; ok = 1; }
                else if (v[0] >= '2' && v[0] <= '0' + ACE_TEXSCALE_MAX && v[1] == '\0') {
                    c.texscale = v[0] - '0'; ok = 1;
                }
                if (ok && c.texscale && !ACE_HAS_TEXSCALE) {
                    why_set(why, why_cap, "texscale is not part of this build"); return 0;
                }
                break;
            case ACE_KEY_SMART2D:
                ok = value_on_off(v, &c.smart2d);
                if (ok && c.smart2d && !ACE_HAS_SMART2D) {
                    why_set(why, why_cap, "smart2d is not part of this build"); return 0;
                }
                break;
            case ACE_KEY_LINES:
                if (strcmp(v, "off") == 0) { c.lines = 0; ok = 1; }
                else if (strcmp(v, "smooth") == 0) { c.lines = 1; ok = 1; }
                if (ok && c.lines && !ACE_HAS_LINES) {
                    why_set(why, why_cap, "lines is not part of this build"); return 0;
                }
                break;
            case ACE_KEY_FILES:
                if (strcmp(v, "off") == 0) { c.files = 0; ok = 1; }
                else if (strcmp(v, "patch") == 0) { c.files = 1; ok = 1; }
                if (ok && c.files && !ACE_HAS_FILES) {
                    why_set(why, why_cap, "files is not part of this build"); return 0;
                }
                break;
            case ACE_KEY_CAPTIONS:
                ok = value_on_off(v, &c.captions);
                if (ok && c.captions && !ACE_HAS_CAPTIONS) {
                    why_set(why, why_cap, "captions is not part of this build"); return 0;
                }
                break;
            case ACE_KEY_STICK:
                ok = value_stick_counts(v, &c.stick);
                if (ok && !ACE_HAS_STICK) {
                    why_set(why, why_cap, "stick is not part of this build"); return 0;
                }
                break;
            case ACE_KEY_LOAD:
                if (explicit_load) *explicit_load = 1;
                if (strcmp(v, "off") == 0) { c.load = ACE_LOAD_OFF; ok = 1; }
                else if (strcmp(v, "fast") == 0) { c.load = ACE_LOAD_FAST; ok = 1; }
                else if (strcmp(v, "auto") == 0) { c.load = ACE_LOAD_AUTO; ok = 1; }
                if (ok && c.load && !ACE_HAS_LOAD) {
                    why_set(why, why_cap, "load is not part of this build"); return 0;
                }
                break;
            case ACE_KEY_DEPTH:
                if (strcmp(v, "off") == 0) { c.depth = 0; ok = 1; }
                else if (strcmp(v, "32") == 0) { c.depth = 32; ok = 1; }
                if (ok && c.depth && !ACE_HAS_DEPTH) {
                    why_set(why, why_cap, "depth is not part of this build"); return 0;
                }
                break;
            case ACE_KEY_SSAA:
                if (strcmp(v, "off") == 0) { c.ssaa = 0; ok = 1; }
                else if (strcmp(v, "2") == 0) { c.ssaa = 2; ok = 1; }
                else if (strcmp(v, "4") == 0) { c.ssaa = 4; ok = 1; }
                if (ok && c.ssaa && !ACE_HAS_SSAA) {
                    why_set(why, why_cap, "ssaa is not part of this build"); return 0;
                }
                break;
            case ACE_KEY_GLYPHS:
                ok = value_on_off(v, &c.glyphs);
                if (ok && c.glyphs && !ACE_HAS_GLYPHS) {
                    why_set(why, why_cap, "glyphs is not part of this build"); return 0;
                }
                break;
            case ACE_KEY_MIPS:
                ok = value_on_off(v, &c.mips);
                if (ok && c.mips && !ACE_HAS_MIPS) {
                    why_set(why, why_cap, "mips is not part of this build"); return 0;
                }
                break;
            case ACE_KEY_PAD:
                if (strcmp(v, "off") == 0) { c.pad = 0; ok = 1; }
                else if (strcmp(v, "late") == 0) { c.pad = 1; ok = 1; }
                if (ok && c.pad && !ACE_HAS_PAD) {
                    why_set(why, why_cap, "pad is not part of this build"); return 0;
                }
                break;
            case ACE_KEY_TIER:
                if (strcmp(v, "enhanced") == 0) { c.tier = ACE_TIER_ENHANCED; ok = 1; }
                else if (strcmp(v, "ace") == 0) { c.tier = ACE_TIER_ACE; ok = 1; }
                break;
            case ACE_KEY_SMOOTH:
                if (strcmp(v, "off") == 0) { c.smooth = ACE_SMOOTH_OFF; ok = 1; }
                else if (strcmp(v, "match") == 0) { c.smooth = ACE_SMOOTH_MATCH; ok = 1; }
                else if (strcmp(v, "x2") == 0) { c.smooth = ACE_SMOOTH_X2; ok = 1; }
                if (ok && ((c.smooth && !ACE_HAS_SMOOTH) ||
                           (c.smooth == ACE_SMOOTH_MATCH && !ACE_HAS_SMOOTH_MATCH))) {
                    why_set(why, why_cap, "this smooth mode is not part of this build"); return 0;
                }
                break;
            case ACE_KEY_SAS:
                if (strcmp(v, "off") == 0) { c.sas = ACE_SAS_OFF; ok = 1; }
                else if (strcmp(v, "sinc") == 0) { c.sas = ACE_SAS_SINC; ok = 1; }
                if (ok && c.sas && !ACE_HAS_SAS) {
                    why_set(why, why_cap, "sas is not part of this build"); return 0;
                }
                break;
            case ACE_KEY_TWIN: ok = value_on_off(v, &c.twin); break;
            case ACE_KEY_PEAK:
                if (strcmp(v, "off") == 0) { c.peak = 0; ok = 1; }
                else if (strcmp(v, "limit") == 0) { c.peak = 1; ok = 1; }
                if (ok && c.peak && !ACE_HAS_PEAK) {
                    why_set(why, why_cap, "peak is not part of this build"); return 0;
                }
                break;
            case ACE_KEY_TESS:
                if (strcmp(v, "off") == 0) { c.tess = 0; ok = 1; }
                else if (strcmp(v, "2") == 0 || strcmp(v, "3") == 0 || strcmp(v, "4") == 0) {
                    c.tess = atoi(v); ok = 1;
                }
                if (ok && c.tess && !ACE_HAS_TESS) {
                    why_set(why, why_cap, "tess is not part of this build"); return 0;
                }
                break;
            }
            if (!ok) { why_set(why, why_cap, "bad value"); return 0; }
        }
        if (!end) break;
        field = end + 1;
    }
    for (int i = 0; i < KEYS; i++)
        if (k_ace_keys[i].required && !seen[i]) { why_set(why, why_cap, "missing key"); return 0; }
    /* An Ace item (contract 11.3.6): only an Ace-tier line may turn it on. */
    if (c.cull && c.tier != ACE_TIER_ACE) { why_set(why, why_cap, "cull needs tier=ace"); return 0; }
    if (c.stick && c.tier != ACE_TIER_ACE) { why_set(why, why_cap, "stick needs tier=ace"); return 0; }
    /* An Ace item (contract 11.3.10): it changes guest timing, for one title's declared waits. */
    if (c.load == ACE_LOAD_FAST && c.tier != ACE_TIER_ACE) { why_set(why, why_cap, "load needs tier=ace"); return 0; }
    /* Late pad sampling acts at a title package's update boundary (contract 11.3.9): Ace only. */
    if (c.pad && c.tier != ACE_TIER_ACE) { why_set(why, why_cap, "pad needs tier=ace"); return 0; }
    /* An Ace item (contract 11.3.13): it needs the title's own package to declare its shadows. */
    if (c.shadow && c.tier != ACE_TIER_ACE) { why_set(why, why_cap, "shadow needs tier=ace"); return 0; }
    /* An Ace item (contract 11.3.14). */
    if (c.lines && c.tier != ACE_TIER_ACE) { why_set(why, why_cap, "lines needs tier=ace"); return 0; }
    /* An Ace item (contract 11.3.15): the title's own package holds the patches. */
    if (c.tweaks[0] && c.tier != ACE_TIER_ACE) { why_set(why, why_cap, "tweaks need tier=ace"); return 0; }
    if (c.files && c.tier != ACE_TIER_ACE) { why_set(why, why_cap, "files needs tier=ace"); return 0; }
    c.on = 1;
    if (out) *out = c;
    why_set(why, why_cap, "");
    return 1;
}

int ace_parse(const char *spec, AceConfig *out, char *why, size_t why_cap) {
    return ace_parse_line(spec, out, why, why_cap, NULL);
}

static const char *on_off(int v) { return v ? "on" : "off"; }
static const char *wide_word(int v) { return v == ACE_WIDE_FILL ? "fill" : "off"; }
static const char *wide_shape_word(int v) {
    return v == ACE_WIDE_SHAPE_16_9 ? "16:9"
         : v == ACE_WIDE_SHAPE_21_9 ? "21:9"
         : v == ACE_WIDE_SHAPE_32_9 ? "32:9"
                                    : "adaptive";
}
static const char *smooth_word(int v) {
    return v == ACE_SMOOTH_MATCH ? "match" : v == ACE_SMOOTH_X2 ? "x2" : "off";
}
static const char *tier_word(int v) { return v == ACE_TIER_ACE ? "ace" : "enhanced"; }
static const char *sas_word(int v) { return v == ACE_SAS_SINC ? "sinc" : "off"; }
static const char *tess_word(int v) { return v == 2 ? "2" : v == 3 ? "3" : v == 4 ? "4" : "off"; }
static const char *shadow_word(int v) { return v == ACE_SHADOW_SOFT ? "soft" : "off"; }

int ace_format(const AceConfig *c, char *out, size_t cap) {
    int n;
    if (!out || !cap) return 0;
    if (!c || !c->on) n = snprintf(out, cap, "off");
    else {
        n = snprintf(out, cap, "v1;tier=%s;af=%d;text=%s;readout=%s;notice=%s;wide=%s;smooth=%s;"
                               "sas=%s;tess=%s;twin=%s",
                     tier_word(c->tier), c->af, on_off(c->text), on_off(c->readout),
                     on_off(c->notice), wide_word(c->wide), smooth_word(c->smooth),
                     sas_word(c->sas), tess_word(c->tess), on_off(c->twin));
    }
    /* Written only when on, at its place in the key order (right after twin): a missing mips
       is off, so every line without it keeps its text. */
    if (n > 0 && (size_t)n < cap && c && c->on && c->mips) {
        const int m = snprintf(out + n, cap - (size_t)n, ";mips=on");
        n = m < 0 ? -1 : n + m;
    }
    /* Written only when on: a missing stick is off, so every line without it keeps its text. */
    if (n > 0 && (size_t)n < cap && c && c->on && c->stick) {
        const int m = snprintf(out + n, cap - (size_t)n, ";stick=%d", c->stick);
        n = m < 0 ? -1 : n + m;
    }
    /* Likewise load, after stick: a missing load is off. */
    if (n > 0 && (size_t)n < cap && c && c->on && c->load) {
        const int m = snprintf(out + n, cap - (size_t)n, ";load=%s",
                               c->load == ACE_LOAD_AUTO ? "auto" : "fast");
        n = m < 0 ? -1 : n + m;
    }
    /* Likewise depth, after load: a missing depth is the PSP's 16 bits. */
    if (n > 0 && (size_t)n < cap && c && c->on && c->depth) {
        const int m = snprintf(out + n, cap - (size_t)n, ";depth=%d", c->depth);
        n = m < 0 ? -1 : n + m;
    }
    /* Likewise ssaa, after load: a missing ssaa is off. */
    if (n > 0 && (size_t)n < cap && c && c->on && c->ssaa) {
        const int m = snprintf(out + n, cap - (size_t)n, ";ssaa=%d", c->ssaa);
        n = m < 0 ? -1 : n + m;
    }
    /* Likewise peak, after depth and ssaa, before cull: a missing peak is off. */
    if (n > 0 && (size_t)n < cap && c && c->on && c->peak) {
        const int m = snprintf(out + n, cap - (size_t)n, ";peak=limit");
        n = m < 0 ? -1 : n + m;
    }
    /* Likewise glyphs, after the parts above and before cull: a missing glyphs is off, so a line
       without it keeps its text (contract 10.13). */
    if (n > 0 && (size_t)n < cap && c && c->on && c->glyphs) {
        const int m = snprintf(out + n, cap - (size_t)n, ";glyphs=on");
        n = m < 0 ? -1 : n + m;
    }
    /* Likewise texpack, after peak and glyphs, before cull: a missing texpack is off. It is an
       Enhanced item, so either tier may carry it. */
    if (n > 0 && (size_t)n < cap && c && c->on && c->texpack) {
        const int m = snprintf(out + n, cap - (size_t)n, ";texpack=on");
        n = m < 0 ? -1 : n + m;
    }
    /* Likewise pad, after texpack, before cull: a missing pad is off (contract 11.3.9). */
    if (n > 0 && (size_t)n < cap && c && c->on && c->pad) {
        const int m = snprintf(out + n, cap - (size_t)n, ";pad=late");
        n = m < 0 ? -1 : n + m;
    }
    /* Likewise shadow, after pad, before cull: a missing shadow is off (contract 11.3.13). */
    if (n > 0 && (size_t)n < cap && c && c->on && c->shadow) {
        const int m = snprintf(out + n, cap - (size_t)n, ";shadow=%s", shadow_word(c->shadow));
        n = m < 0 ? -1 : n + m;
    }
    /* Likewise texscale and smart2d, after shadow, before cull: a missing one is off, so every line
       without them keeps its text (contract 10.10). They are Enhanced items: either tier carries them. */
    if (n > 0 && (size_t)n < cap && c && c->on && c->texscale >= 2 && c->texscale <= ACE_TEXSCALE_MAX) {
        const int m = snprintf(out + n, cap - (size_t)n, ";texscale=%d", c->texscale);
        n = m < 0 ? -1 : n + m;
    }
    if (n > 0 && (size_t)n < cap && c && c->on && c->smart2d) {
        const int m = snprintf(out + n, cap - (size_t)n, ";smart2d=on");
        n = m < 0 ? -1 : n + m;
    }
    /* Likewise files (contract 11.3.15) and captions (10.28), after smart2d. */
    if (n > 0 && (size_t)n < cap && c && c->on && c->files) {
        const int m = snprintf(out + n, cap - (size_t)n, ";files=patch");
        n = m < 0 ? -1 : n + m;
    }
    if (n > 0 && (size_t)n < cap && c && c->on && c->captions) {
        const int m = snprintf(out + n, cap - (size_t)n, ";captions=on");
        n = m < 0 ? -1 : n + m;
    }
    /* Picture shape for Widescreen Fill (#4966, contract 10.8): written only when a fixed shape
       is chosen, so Adaptive keeps the line byte-identical. */
    if (n > 0 && (size_t)n < cap && c && c->on &&
        c->wide_shape >= ACE_WIDE_SHAPE_16_9 && c->wide_shape <= ACE_WIDE_SHAPE_32_9) {
        const int m = snprintf(out + n, cap - (size_t)n, ";wideshape=%s",
                               wide_shape_word(c->wide_shape));
        n = m < 0 ? -1 : n + m;
    }
    /* The same for lines, before cull (contract 11.3.14). */
    if (n > 0 && (size_t)n < cap && c && c->on && c->lines) {
        const int m = snprintf(out + n, cap - (size_t)n, ";lines=smooth");
        n = m < 0 ? -1 : n + m;
    }
    if (n > 0 && (size_t)n < cap && c && c->on && c->tier == ACE_TIER_ACE && c->tweaks[0]) {
        const int m = snprintf(out + n, cap - (size_t)n, ";tweaks=%s", c->tweaks);
        n = m < 0 ? -1 : n + m;
    }
    /* The same for cull, which stays last: written only when on. */
    if (n > 0 && (size_t)n < cap && c && c->on && c->cull) {
        const int m = snprintf(out + n, cap - (size_t)n, ";cull=on");
        n = m < 0 ? -1 : n + m;
    }
    if (n < 0 || (size_t)n >= cap) { out[0] = '\0'; return 0; }
    return 1;
}

/* ---- the run's switch ----------------------------------------------------------------------- */

int g_ace_on;
int g_timing_package_on;

static AceConfig s_req, s_eff;
static char s_spec[ACE_SPEC_MAX] = "off";
static char s_report_path[1024];
static char s_unavailable[ACE_FEATURE_COUNT][ACE_UNAVAILABLE_REASON_CAP];
/* The partial cull reason must fit its buffer whole (a C99 check: ace_selftest builds with -Wpedantic). */
typedef char ace_cull_reason_fits[sizeof(ACE_CULL_PARTIAL_REASON) <= ACE_UNAVAILABLE_REASON_CAP ? 1 : -1];
static int s_af_device;          /* the device's level when lower than the request, else 0 */
static int s_ssaa_limited;       /* the factor the renderer gave when lower than the request, else 0 */
static char s_ssaa_why[128];     /* ...and why */
static int s_confirmed[ACE_FEATURE_COUNT];
static void (*s_exit_report[ACE_FEATURE_COUNT])(void);
static uint64_t s_af_failures;
static unsigned long s_cull_untracked;
static AceSoftShadows s_soft;    /* the package's declaration; not part of SR_ACE, never reset by it */
static unsigned long long s_stick_samples;   /* guest samples that took a remapped stick */
static int s_stick_host;                     /* the host dead zone it used last, in centred counts */
static unsigned long long s_load_skipped;
static unsigned s_load_run;          /* consecutive logic updates with a skip, this one included */
static unsigned s_load_run_max;
static int s_load_update_skipped;    /* a wait was skipped since the last update began */
static int s_load_paced;             /* the guard fired: nothing is skipped for the rest of the run */
static uint64_t s_peak_pushes, s_peak_frames_wide, s_peak_frames_limited;   /* peak=limit's totals */
static double s_peak_min_gain = 1.0;
static AcePadPlan s_pad_plan;
static AceLatency s_latency;

/* One row per AceFeature, in its order (ace.h); the count is checked, the order by ace-selftest. */
static const char *const k_feature_key[] = {
    "af", "text", "readout", "notice", "wide", "smooth", "sas", "tess", "stick", "load", "cull",
    "depth", "twin", "ssaa", "peak", "glyphs", "mips", "texpack",
    "pad", "shadow", "texscale", "smart2d", "lines", "files", "captions"
};
typedef char ace_feature_keys_complete[sizeof(k_feature_key) / sizeof(k_feature_key[0]) == ACE_FEATURE_COUNT
                                       ? 1 : -1];

/* The run's observation state. */
static AceDetector s_det;
static AceReadoutView s_view;
static int s_have_view;
static AceCounters s_counters;
static uint64_t s_win_start_ns;
static int s_win_started;
static uint32_t s_win_frames, s_win_betweens, s_win_shown, s_win_motion_milli;
static uint32_t s_win_display_vblanks;
static int s_display_host_paced, s_win_display_unqualified;
static uint64_t s_shown_seq;   /* AcePace.frame_seq of the newest real frame that reached the screen */
static uint64_t s_win_gpu_wait_ns;   /* ace_note_gpu_wait in the window */

/* A readout window starts at now_ns with nothing counted: every per-window counter is here. */
static void win_reset(uint64_t now_ns) {
    s_win_start_ns = now_ns;
    s_win_frames = 0; s_win_betweens = 0; s_win_shown = 0;
    s_win_display_vblanks = 0;
    s_win_display_unqualified = 0;
    s_win_motion_milli = 0; s_win_gpu_wait_ns = 0;
}
/* ace_note_title_flip, in every mode. */
static struct {
    AceDetector det;
    uint64_t pictures;
    uint32_t fb;
    int have_fb;
} s_title;
static uint32_t s_last_flip_vcount, s_last_flip_fb;
static int s_have_flip;
static uint64_t s_rate_vblanks[ACE_RATE_COUNT];
static uint64_t s_limited_ns;       /* wall time of the windows judged DEVICE LIMITED or GPU LIMITED */
static uint64_t s_gpu_limited_ns;   /* of that, GPU LIMITED */
static int s_ff_running;   /* ace_note_fast_forward: set by the scheduler, not by a run reset */
static int s_online_room;   /* ace_online_room: set by the network code, not by a run reset */
uint64_t (*ace_match_pump)(uint64_t now_ns);
static AcePace s_pace;
static AcePaceStats s_pace_stats;
static uint32_t s_pace_vcount;
static AceSmoothAuxStats s_aux_stats;
static AceMotionStats s_motion;
static int s_have_aux_stats;
static AceStep s_step;
static AceStepStats s_step_stats;
static uint32_t s_step_trouble;    /* late or without an in-between since the last new frame */
static uint64_t s_step_shown;      /* real frames that reached the screen */
static uint64_t s_step_lost;       /* and those that never did, as last counted */
static int s_step_unseen;          /* the window showed nothing at the newest flip's present */
static int s_step_notice;          /* 1: the player is to be told, 2: they were */
static uint64_t s_first_flip_ns, s_step_aside_from;
/* The first steps down, for the report: when, why, what was left and the pause before a try. */
#define ACE_STEP_EVENTS 8u
static struct { uint64_t at_ns, pause_ns; AceStepWhy why; uint32_t left; } s_step_event[ACE_STEP_EVENTS];
static uint32_t s_step_events;

#define ACE_VBLANK_NS 16683333ull   /* one VBLANK at 60000/1001 Hz */

#define ACE_TARGETS 8
typedef struct { uint32_t fb, bytes, draws, seen, touched; int used; } AceTarget;
static AceTarget s_targets[ACE_TARGETS];
static uint32_t s_target_clock;

static void observation_reset(void) {
    ace_det_reset(&s_det);
    memset(&s_title, 0, sizeof(s_title));
    s_display_host_paced = 0;
    memset(&s_view, 0, sizeof(s_view));
    s_have_view = 0;
    memset(&s_counters, 0, sizeof(s_counters));
    s_win_started = 0;
    win_reset(0);
    memset(&s_motion, 0, sizeof(s_motion));
    s_shown_seq = 0;
    s_last_flip_vcount = s_last_flip_fb = 0; s_have_flip = 0;
    memset(s_rate_vblanks, 0, sizeof(s_rate_vblanks));
    s_limited_ns = 0;
    s_gpu_limited_ns = 0;
    ace_match_pump = NULL;
    ace_pace_reset(&s_pace);
    memset(&s_pace_stats, 0, sizeof(s_pace_stats));
    s_pace_vcount = 0;
    memset(&s_aux_stats, 0, sizeof(s_aux_stats));
    s_have_aux_stats = 0;
    ace_step_reset(&s_step, 1u, 2u * ACE_VBLANK_NS);
    memset(&s_step_stats, 0, sizeof(s_step_stats));
    s_step_trouble = 0;
    s_step_shown = s_step_lost = 0;
    s_step_unseen = 0;
    s_step_notice = 0;
    s_first_flip_ns = s_step_aside_from = 0;
    s_step_events = 0;
    memset(s_targets, 0, sizeof(s_targets));
    s_target_clock = 0;
}

static void captions_drop(void);

static int s_tweaks_checked;

int ace_start_tweaks(const char *const *declared) {
    s_tweaks_checked = 0;
    const char *p = s_req.tweaks;
    while (*p) {
        size_t n = strcspn(p, ",");
        int found = 0;
        for (int i = 0; declared && i < ACE_TWEAK_MAX && declared[i]; i++)
            if (!strncmp(declared[i], p, n) && !declared[i][n]) found = 1;
        if (!found) {
            fprintf(stderr, "ACE_MODE: this build does not declare switch %.*s\n", (int)n, p);
            return 0;
        }
        p += n;
        if (*p) p++;
    }
    s_tweaks_checked = 1;
    return 1;
}

int ace_tweak_on(const char *id) {
    if (!g_ace_on || !s_tweaks_checked || !id) return 0;
    size_t n = 0;
    while (n < ACE_TWEAK_ID_CAP && id[n]) n++;
    return n && n < ACE_TWEAK_ID_CAP && tweak_list_has(s_req.tweaks, id, n);
}

static int ace_init_line(const char *spec, const char *report_path, int automatic_load) {
    char why[64];
    int explicit_load;
    g_ace_on = 0;
    s_tweaks_checked = 0;
    captions_drop();
    memset(&s_req, 0, sizeof(s_req));
    memset(&s_eff, 0, sizeof(s_eff));
    memset(s_unavailable, 0, sizeof(s_unavailable));
    memset(s_confirmed, 0, sizeof(s_confirmed));
    memset(s_exit_report, 0, sizeof(s_exit_report));
    s_af_failures = 0;
    s_cull_untracked = 0;
    s_stick_samples = 0;
    s_stick_host = 0;
    s_load_skipped = 0;
    s_load_run = 0;
    s_load_run_max = 0;
    s_load_update_skipped = 0;
    s_load_paced = 0;
    s_peak_pushes = s_peak_frames_wide = s_peak_frames_limited = 0;
    s_peak_min_gain = 1.0;
    ace_pad_plan_reset(&s_pad_plan);
    ace_latency_reset(&s_latency);
    s_af_device = 0;
    s_ssaa_limited = 0;
    s_ssaa_why[0] = '\0';
    s_report_path[0] = '\0';
    snprintf(s_spec, sizeof(s_spec), "off");
    observation_reset();
    if (!spec) return 0;                       /* unset: off, silently */
    if (!ace_parse_line(spec, &s_req, why, sizeof(why), &explicit_load)) {
        fprintf(stderr, "ACE_MODE: refused (%s)\n", why);
        return 0;
    }
    if (!s_req.on) return 0;                   /* "off": authentic, silently */
    if (ACE_HAS_LOAD && automatic_load && !explicit_load) s_req.load = ACE_LOAD_AUTO;
    s_eff = s_req;
    (void)ace_format(&s_req, s_spec, sizeof(s_spec));
    if (report_path && report_path[0]) {
        int n = snprintf(s_report_path, sizeof(s_report_path), "%s", report_path);
        if (n < 0 || (size_t)n >= sizeof(s_report_path)) {
            /* Cut short it would name another file: none is written. */
            s_report_path[0] = '\0';
            fprintf(stderr, "ACE_MODE: report path too long (more than %u bytes): no report is written\n",
                    (unsigned)(sizeof(s_report_path) - 1u));
        }
    }
    g_ace_on = 1;
    /* The canonical line's keys and values, the optional ones included, so the stamp alone names
       every part the run asked for. */
    fputs("ACE_MODE: on (tier=", stderr);
    for (const char *p = s_spec + strlen("v1;tier="); *p; p++) {
        if (*p == ';') fputs(", ", stderr);
        else fputc(*p, stderr);
    }
    fputs(")\n", stderr);
    if (s_req.stick)
        fprintf(stderr, "ACE_MODE: stick remap %d (the host stick starts past the game's square dead "
                        "zone of %d counts; the game reads changed stick values)\n",
                s_req.stick, s_req.stick);
    if (s_req.load == ACE_LOAD_FAST)
        fprintf(stderr, "ACE_MODE: load fast (a title's declared loading waits return at once; "
                        "guest timing changes)\n");
    if (s_req.load == ACE_LOAD_AUTO)
        fprintf(stderr, "ACE_MODE: load auto (automatic fast-forward during detected disc loads)\n");
    if (s_req.depth)
        fprintf(stderr, "ACE_MODE: depth %d (the host depth buffer keeps unrounded depth, so surfaces "
                        "within one 16-bit step of each other can draw in a different order; guest "
                        "depth reads stay 16-bit)\n", s_req.depth);
    if (s_req.ssaa)
        fprintf(stderr, "ACE_MODE: ssaa %d (the host twin renders at %d times the render scale per axis and "
                        "the presenter shows its box-filtered average; guest VRAM and every readback are "
                        "unchanged)\n", s_req.ssaa, s_req.ssaa);
    if (s_req.glyphs)
        fprintf(stderr, "ACE_MODE: glyphs on (small text sprites draw from glyphs rebuilt at the render "
                        "scale; the frames the game keeps in VRAM change where they do)\n");
    if (s_req.shadow)
        fprintf(stderr, "ACE_MODE: shadow soft (declared shadow textures are drawn with soft edges; "
                        "the committed frame changes)\n");
    if (s_req.cull) fprintf(stderr, "ACE_MODE: cull on (a title's own culling is widened to the wings)\n");
    if (s_req.texpack)
        fprintf(stderr, "ACE_MODE: texpack on (the title's texture pack replaces the textures it lists)\n");
    if (s_req.peak)
        fprintf(stderr, "ACE_MODE: peak limit (the host hears SAS mixes unsaturated, through a true-peak "
                        "limiter; the guest's SAS bytes are unchanged)\n");
    if (s_req.mips) fprintf(stderr, "ACE_MODE: mips on (textures with one level get host-built mip chains)\n");
    if (s_req.pad)
        fprintf(stderr, "ACE_MODE: pad late (each logic update starts closer to its VBLANK deadline "
                        "and reads a fresher pad sample)\n");
    if (s_req.texscale)
        fprintf(stderr, "ACE_MODE: texscale %d (textures are drawn from xBRZ copies %d times their size; "
                        "the frames the game keeps in VRAM change where they are drawn)\n",
                s_req.texscale, s_req.texscale);
    if (s_req.smart2d)
        fprintf(stderr, "ACE_MODE: smart2d on (2D draws that map one texel to one pixel sample nearest "
                        "above 1x; the frames the game keeps in VRAM change where they do)\n");
    if (s_req.lines)
        fprintf(stderr, "ACE_MODE: lines smooth (above 1x a sloped line is one strip, one PSP pixel wide; "
                        "the frames the game keeps in VRAM change where one is drawn)\n");
    if (s_req.files)
        fprintf(stderr, "ACE_MODE: files patch (the game reads the package's bytes in the disc files it "
                        "names)\n");
    if (s_req.captions)
        fprintf(stderr, "ACE_MODE: captions on (your caption file is shown over the game's movies)\n");
    return 1;
}

int ace_init_spec(const char *spec, const char *report_path) {
    return ace_init_line(spec, report_path, 0);
}

/* The variables a launch-line key replaced: what each switched, the key that does it now, an
   example of the key on a line, and the contract section that describes it. The launcher exports
   each of them empty for a game it starts (src/core/nk_launch.c), so only a runtime started by
   hand can be stopped by one; a name added here is added there. */
static const struct {
    const char *name, *what, *key, *example, *section;
} k_ace_retired_env[] = {
    {"SR_GLYPHS", "sharp game text", "glyphs=on", "glyphs=on", "10.13"},
    {"SR_TEX_SCALE", "texture scaling", "texscale=2..6", "texscale=4", "10.10"},
    {"SR_SMART_2D", "the smart 2D filter", "smart2d=on", "smart2d=on", "10.10"},
};

size_t ace_retired_env_count(void) { return sizeof(k_ace_retired_env) / sizeof(k_ace_retired_env[0]); }

const char *ace_retired_env_name(size_t i) {
    return i < ace_retired_env_count() ? k_ace_retired_env[i].name : NULL;
}

int ace_retired_env_named(const char *name, const char *value, char *why, size_t why_cap) {
    why_set(why, why_cap, "");
    if (!name || !value || !value[0]) return 0;
    for (size_t i = 0; i < ace_retired_env_count(); i++) {
        if (strcmp(name, k_ace_retired_env[i].name) != 0) continue;
        if (why && why_cap)
            snprintf(why, why_cap, "%s: retired, and set to '%.16s%s'; %s is the launch line's "
                                   "%s key (SR_ACE=v1;...;%s, contract section %s); unset %s",
                     k_ace_retired_env[i].name, value, strlen(value) > 16 ? "..." : "",
                     k_ace_retired_env[i].what, k_ace_retired_env[i].key, k_ace_retired_env[i].example,
                     k_ace_retired_env[i].section, k_ace_retired_env[i].name);
        return 1;
    }
    return 0;
}

int ace_retired_env(const char *glyphs, char *why, size_t why_cap) {
    return ace_retired_env_named("SR_GLYPHS", glyphs, why, why_cap);
}

/* Nakagawa Lite's fixed settings (ace.h). Each is what src/core/nk_launch.c exports, or removes, for
   an Authentic launch at native resolution and native frame rate, offline, with no cheats and no
   developer tools; SR_GPU_SCALE is cleared as well, as the runtime reads it before
   SR_RESOLUTION_SCALE. A test fails on a variable the launcher writes that is neither here nor on
   its named list of those a Lite build leaves alone (docs/ENHANCEMENT_CONTRACT.md, 10.1). */
static const struct { const char *name, *value; } k_ace_lite_fixed[] = {
    {"SR_ACE", "off"},                 /* Authentic: no Enhanced or Ace part (10.1) */
    {"SR_ACE_LOAD_AUTO", "0"},
    {"SR_ACE_REPORT", ""},
    {"SR_EXPERIMENTAL_60HZ", "0"},     /* no 60 FPS game logic package (9.4) */
    {"SR_PRESENT_UPSCALE", "off"},     /* no presentation upscaler (10.1) */
    {"SR_MOVIE_UPSCALE", "off"},
    {"SR_HDR", "off"},                 /* the window is SDR (10.27) */
    {"SR_LOW_LATENCY", "off"},         /* every presented frame is shown in turn (10.26) */
    {"SR_GPU_GE", "1"},                /* the GPU GE, which every launch asks for (gui.c) */
    {"SR_GPU_SCALE", ""},              /* native resolution: SR_GPU_SCALE is read first */
    {"SR_RESOLUTION_SCALE", "1"},
    {"SR_FPS_CAP", "native"},          /* the guest's own frame rate */
    {"SR_NOVBPACE", ""},               /* paced: a normal launch removes the turbo switch (#643) */
    {"SR_MUSIC_DUMP", ""},
    {"SR_MUSIC_PACK", ""},
    {"SR_TEX_DUMP", ""},
    {"SR_TEX_REPLACE", ""},
    {"SR_GLYPHS", ""},                 /* the retired part switches (k_ace_retired_env) */
    {"SR_TEX_SCALE", ""},
    {"SR_SMART_2D", ""},
    {"SR_ADHOC_ENABLED", "0"},         /* offline: no online play */
    {"SR_CHEATS", "0"},
    {"SR_MODS", ""},                   /* no mod folder on this device yet (iso_mods.c) */
    {"SR_DEVELOPER_MODE", "0"},
};

size_t ace_lite_fixed_count(void) { return sizeof(k_ace_lite_fixed) / sizeof(k_ace_lite_fixed[0]); }

const char *ace_lite_fixed_name(size_t i) {
    return i < ace_lite_fixed_count() ? k_ace_lite_fixed[i].name : NULL;
}

const char *ace_lite_fixed_value(size_t i) {
    return i < ace_lite_fixed_count() ? k_ace_lite_fixed[i].value : NULL;
}

static int ace_lite_setenv(const char *name, const char *value) {
#if defined(_WIN32)
    /* An empty value removes the variable, which every reader takes as unset, as it takes "". */
    return _putenv_s(name, value) == 0;
#else
    return setenv(name, value, 1) == 0;
#endif
}

int ace_lite_profile_apply(void) {
    int replaced = 0;
    for (size_t i = 0; i < ace_lite_fixed_count(); i++) {
        const char *name = k_ace_lite_fixed[i].name, *value = k_ace_lite_fixed[i].value;
        const char *had = getenv(name);
        /* Each reader takes unset as this table's value (Authentic, native, off), so only a value
           the environment set, and set otherwise, is replaced and named. */
        if (had && had[0] && strcmp(had, value) != 0) {
            fprintf(stderr, "LITE_PROFILE: %s ignored: this build fixes it to '%s'\n", name, value);
            replaced++;
        }
        if (!ace_lite_setenv(name, value)) {
            fprintf(stderr, "LITE_PROFILE: refused: the host would not set %s\n", name);
            fflush(stderr);
            return -1;
        }
    }
    fprintf(stderr, "LITE_PROFILE: on (%lu settings fixed at build time, %d inherited value%s replaced)\n",
            (unsigned long)ace_lite_fixed_count(), replaced, replaced == 1 ? "" : "s");
    fflush(stderr);
    return replaced;
}

#if defined(_WIN32)
/* Whether the launch line turns Enhanced or Ace on. Says nothing: ace_init_line names a refusal. */
static int ace_line_is_on(const char *spec) {
    AceConfig c;
    char why[64];
    return spec && ace_parse_line(spec, &c, why, sizeof(why), NULL) && c.on;
}
#endif

int ace_init_from_env(void) {
    char why[256];
    /* A variable that used to switch a part on refuses the run rather than doing nothing without a word,
       as an invalid SR_NOVBPACE or SR_DETERMINISTIC_CLOCK does (sched.c). */
    for (size_t i = 0; i < ace_retired_env_count(); i++) {
        if (ace_retired_env_named(k_ace_retired_env[i].name, getenv(k_ace_retired_env[i].name), why,
                                  sizeof(why))) {
            fprintf(stderr, "%s\n", why);
            fflush(stderr);
            exit(1);
        }
    }
    /* The launcher sends Automatic separately for runtimes that know only
       load=off and load=fast. The explicit load key on a direct line wins. */
    const char *load_auto = getenv("SR_ACE_LOAD_AUTO");
    const int automatic_load = load_auto && strcmp(load_auto, "1") == 0;
#if defined(_WIN32)
    /* The report's path is UTF-8 and may name a folder outside the ANSI code page (the player's
       user-data root under the user's profile): the wide environment carries it whole, where the
       narrow getenv gives code-page bytes with '?' for the rest. A run that writes no report (an
       Authentic one, or a refused line) does not read it, so it has nothing to say about it. */
    char *report = NULL;
    const char *spec = getenv("SR_ACE");
    DWORD wn = ace_line_is_on(spec) ? GetEnvironmentVariableW(L"SR_ACE_REPORT", NULL, 0) : 0;
    if (wn > 0) {
        wchar_t *w = (wchar_t *)malloc((size_t)wn * sizeof(wchar_t));
        DWORD got = w ? GetEnvironmentVariableW(L"SR_ACE_REPORT", w, wn) : 0;
        int un = got > 0 && got < wn
                     ? WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, -1, NULL, 0, NULL, NULL) : 0;
        report = un > 0 ? (char *)malloc((size_t)un) : NULL;
        if (report && WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, -1, report, un, NULL, NULL) != un) {
            free(report);
            report = NULL;
        }
        free(w);
        if (!report && got > 0)
            fprintf(stderr, "ACE_MODE: SR_ACE_REPORT is not valid UTF-16: no report is written\n");
    }
    int on = ace_init_line(spec, report, automatic_load);
    free(report);
    return on;
#else
    return ace_init_line(getenv("SR_ACE"), getenv("SR_ACE_REPORT"), automatic_load);
#endif
}

const AceConfig *ace_requested(void) { return &s_req; }
const AceConfig *ace_effective(void) { return &s_eff; }
const char *ace_spec_text(void) { return s_spec; }
const char *ace_tier_name(void) {
    return s_req.tier == ACE_TIER_ACE ? NK_UI_STR(RUNTIME_TIER_ACE) : NK_UI_STR(RUNTIME_TIER_ENHANCED);
}

void ace_feature_unavailable(AceFeature feature, const char *reason) {
    if (!g_ace_on || (unsigned)feature >= ACE_FEATURE_COUNT) return;
    if (s_unavailable[feature][0]) return;     /* named once */
    snprintf(s_unavailable[feature], sizeof(s_unavailable[feature]), "%s",
             reason && reason[0] ? reason : "not available on this device");
    switch (feature) {
    case ACE_FEATURE_AF: s_eff.af = 0; break;
    case ACE_FEATURE_TEXT: s_eff.text = 0; break;
    case ACE_FEATURE_READOUT: s_eff.readout = 0; break;
    case ACE_FEATURE_NOTICE: s_eff.notice = 0; break;
    case ACE_FEATURE_WIDE: s_eff.wide = 0; s_eff.wide_shape = 0; break;
    case ACE_FEATURE_SMOOTH: s_eff.smooth = 0; break;
    case ACE_FEATURE_STICK: s_eff.stick = 0; break;
    case ACE_FEATURE_MIPS: s_eff.mips = 0; break;
    case ACE_FEATURE_SHADOW: s_eff.shadow = 0; break;
    case ACE_FEATURE_SAS: s_eff.sas = 0; break;
    case ACE_FEATURE_TESS: s_eff.tess = 0; break;
    case ACE_FEATURE_LOAD: s_eff.load = 0; break;
    case ACE_FEATURE_CULL: s_eff.cull = 0; break;
    case ACE_FEATURE_TEXPACK: s_eff.texpack = 0; break;
    case ACE_FEATURE_DEPTH: s_eff.depth = 0; break;
    case ACE_FEATURE_TWIN: s_eff.twin = 0; break;
    case ACE_FEATURE_SSAA: s_eff.ssaa = 0; break;
    case ACE_FEATURE_PEAK: s_eff.peak = 0; break;
    case ACE_FEATURE_GLYPHS: s_eff.glyphs = 0; break;
    case ACE_FEATURE_PAD: s_eff.pad = 0; break;
    case ACE_FEATURE_TEXSCALE: s_eff.texscale = 0; break;
    case ACE_FEATURE_SMART2D: s_eff.smart2d = 0; break;
    case ACE_FEATURE_LINES: s_eff.lines = 0; break;
    case ACE_FEATURE_FILES: s_eff.files = 0; break;
    case ACE_FEATURE_CAPTIONS: s_eff.captions = 0; break;
    default: break;
    }
    fprintf(stderr, "ACE_MODE: %s unavailable (%s)\n", k_feature_key[feature], s_unavailable[feature]);
}

/* ---- movie captions (contract section 10.28) -------------------------------------------------- */

typedef struct { uint32_t first, last, words; } AceCue;          /* words: offset in s_cap_text */
typedef struct { uint8_t digest[32]; uint32_t cue, count; } AceCueMovie;
typedef struct { uint32_t owner, movie, next, run, cue; } AceCuePlay; /* movie and cue count from 1 */

static AceCue *s_cap_cues;
static AceCueMovie *s_cap_movies;
static char *s_cap_text;
static uint32_t s_cap_movie_count;
static AceCuePlay s_cap_play[8];
static uint32_t s_cap_run;   /* A restart invalidates even pictures already drawn to a target. */
uint64_t g_ace_frame_caption;

static void captions_drop(void) {
    free(s_cap_cues);
    free(s_cap_movies);
    free(s_cap_text);
    s_cap_cues = NULL;
    s_cap_movies = NULL;
    s_cap_text = NULL;
    s_cap_movie_count = 0u;
    memset(s_cap_play, 0, sizeof(s_cap_play));
    g_ace_frame_caption = 0;
}

int ace_captions_on(void) { return s_cap_movie_count != 0u; }

/* The bytes of one well-formed UTF-8 character at p (n left), or 0. */
static size_t caption_utf8(const unsigned char *p, size_t n) {
    static const uint32_t least[5] = {0, 0, 0x80, 0x800, 0x10000};
    const size_t len = p[0] < 0x80u ? 1u : p[0] >= 0xc2u && p[0] < 0xe0u ? 2u
                     : p[0] >= 0xe0u && p[0] < 0xf0u ? 3u : p[0] >= 0xf0u && p[0] < 0xf5u ? 4u : 0u;
    uint32_t c = len > 1u ? p[0] & (0x7fu >> len) : p[0];
    if (!len || len > n) return 0u;
    for (size_t i = 1; i < len; i++) {
        if ((p[i] & 0xc0u) != 0x80u) return 0u;
        c = (c << 6) | (p[i] & 0x3fu);
    }
    return c < least[len] || c > 0x10ffffu || (c >= 0xd800u && c < 0xe000u) ? 0u : len;
}

/* A decimal picture number and the one space after it. */
static int caption_number(const char **p, const char *end, uint32_t *out) {
    uint32_t v = 0;
    const char *s = *p;
    for (; s < end && *s >= '0' && *s <= '9'; s++) {
        if (v > 99999999u) return 0;
        v = v * 10u + (uint32_t)(*s - '0');
    }
    if (s == *p || s >= end || *s != ' ') return 0;
    *out = v;
    *p = s + 1;
    return 1;
}

/* A cue's words, unescaped into out; NULL when they are good, else what is wrong. */
static const char *caption_words(const char *p, const char *end, char *out, uint32_t *used) {
    uint32_t n = 0, lines = 1;
    int filled = 0;
    while (p < end) {
        const size_t len = caption_utf8((const unsigned char *)p, (size_t)(end - p));
        char c = *p;
        if (!len) return "the words are not UTF-8";
        if ((unsigned char)c < 0x20u || c == 0x7f) return "a control character in the words";
        if (c == '\\') {
            if (p + 1 >= end || (p[1] != 'n' && p[1] != '\\')) return "a \\ is followed by n or \\ only";
            if (p[1] == 'n') {
                if (!filled) return "an empty line in the words";
                if (++lines > ACE_CAPTION_LINES_MAX) return "more than 3 lines of words";
                c = '\n';
                filled = 0;
            }
            p += 2;
            if (n + 1u > ACE_CAPTION_WORDS_MAX) return "the words are too long";
            out[n++] = c;
            if (c != '\n') filled = 1;
            continue;
        }
        if (n + len > ACE_CAPTION_WORDS_MAX) return "the words are too long";
        memcpy(out + n, p, len);
        n += (uint32_t)len;
        p += len;
        if (c != ' ') filled = 1;
    }
    if (!filled) return n ? "an empty line in the words" : "a cue without words";
    out[n++] = '\0';
    *used = n;
    return NULL;
}

/* One line of the file; what is wrong with it, or NULL. */
static const char *caption_line(const char *p, const char *end, uint32_t *cues, uint32_t *text) {
    AceCueMovie *movie = s_cap_movie_count ? &s_cap_movies[s_cap_movie_count - 1u] : NULL;
    if (p == end || *p == '#') return NULL;
    if (end - p >= 6 && memcmp(p, "movie ", 6) == 0) {
        AceCueMovie next = {{0}, *cues, 0u};
        p += 6;
        if (movie && !movie->count) return "the movie before it has no cues";
        if (end - p != 64) return "a movie is named by 64 lowercase hex digits";
        for (int i = 0; i < 64; i++) {
            const char c = p[i];
            const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
            if (d < 0) return "a movie is named by 64 lowercase hex digits";
            next.digest[i / 2] = (uint8_t)(next.digest[i / 2] << 4 | d);
        }
        for (uint32_t i = 0; i < s_cap_movie_count; i++)
            if (memcmp(s_cap_movies[i].digest, next.digest, 32) == 0) return "the movie is named twice";
        if (s_cap_movie_count == ACE_CAPTIONS_MOVIES_MAX) return "too many movies";
        s_cap_movies[s_cap_movie_count++] = next;
        return NULL;
    }
    if (!movie) return "a cue before the first movie line";
    if (*cues == ACE_CAPTIONS_CUES_MAX) return "too many cues";
    AceCue cue = {0u, 0u, *text};
    if (!caption_number(&p, end, &cue.first) || !caption_number(&p, end, &cue.last))
        return "a cue is <first picture> <last picture> <words>";
    if (cue.last < cue.first) return "the last picture comes before the first";
    if (movie->count && cue.first <= s_cap_cues[*cues - 1u].last)
        return "a cue starts before the one above it ends";
    uint32_t used = 0;
    const char *bad = caption_words(p, end, s_cap_text + *text, &used);
    if (bad) return bad;
    *text += used;
    s_cap_cues[(*cues)++] = cue;
    movie->count++;
    return NULL;
}

int ace_captions_load(const char *text, size_t length, char *why, size_t why_cap) {
    static const char head[] = "nakagawa-captions 1";
    uint32_t cues = 0, used = 0;
    unsigned line = 0;
    const char *bad = NULL;
    captions_drop();
    why_set(why, why_cap, "");
    if (!text) return 0;
    if (length > ACE_CAPTIONS_FILE_MAX) { why_set(why, why_cap, "the file is larger than 1 MiB"); return 0; }
    /* A cue's words never take more room than its line, the terminator in place of the numbers. */
    s_cap_text = (char *)malloc(length + ACE_CAPTION_WORDS_MAX + 1u);
    s_cap_cues = (AceCue *)malloc(ACE_CAPTIONS_CUES_MAX * sizeof(*s_cap_cues));
    s_cap_movies = (AceCueMovie *)malloc(ACE_CAPTIONS_MOVIES_MAX * sizeof(*s_cap_movies));
    if (!s_cap_text || !s_cap_cues || !s_cap_movies) {
        captions_drop();
        why_set(why, why_cap, "out of memory");
        return 0;
    }
    if (length >= 3 && memcmp(text, "\xef\xbb\xbf", 3) == 0) { text += 3; length -= 3; }
    const char *const stop = text + length;
    for (const char *p = text; !bad && (p < stop || !line);) {
        const char *next = p < stop ? (const char *)memchr(p, '\n', (size_t)(stop - p)) : NULL;
        const char *end = next ? next : stop;
        const char *after = next ? next + 1 : stop;
        if (end > p && end[-1] == '\r') end--;
        if (++line == 1u) {
            if ((size_t)(end - p) != sizeof(head) - 1u || memcmp(p, head, sizeof(head) - 1u) != 0)
                bad = "the first line must be: nakagawa-captions 1";
        } else {
            bad = caption_line(p, end, &cues, &used);
        }
        p = after;
    }
    if (!bad && !s_cap_movie_count) bad = "the file names no movie";
    if (!bad && !s_cap_movies[s_cap_movie_count - 1u].count) bad = "the last movie has no cues";
    if (bad) {
        if (why && why_cap) snprintf(why, why_cap, "line %u: %s", line, bad);
        captions_drop();
        return 0;
    }
    return 1;
}

/* The caption file, by its UTF-8 path as the report's is. */
static FILE *captions_open(const char *path) {
#ifdef _WIN32
    wchar_t wide[1024];
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, 1024) > 0
               ? _wfopen(wide, L"rb") : NULL;
#else
    return fopen(path, "rb");
#endif
}

void ace_captions_init(const char *path) {
    char why[128] = "", reason[ACE_UNAVAILABLE_REASON_CAP];
    char *text = NULL;
    size_t length = 0;
    FILE *f;
    if (!g_ace_on || !s_eff.captions) return;
    if (!path || !path[0]) {
        ace_feature_unavailable(ACE_FEATURE_CAPTIONS, "SR_MOVIE_CAPTIONS names no caption file");
        return;
    }
    f = captions_open(path);
    text = f ? (char *)malloc(ACE_CAPTIONS_FILE_MAX + 1u) : NULL;
    if (text) length = fread(text, 1, ACE_CAPTIONS_FILE_MAX + 1u, f);
    if (!text || ferror(f)) snprintf(why, sizeof(why), "it could not be read");
    else (void)ace_captions_load(text, length, why, sizeof(why));
    if (f) fclose(f);
    free(text);
    if (!ace_captions_on()) {
        snprintf(reason, sizeof(reason), "the caption file was refused: %s", why);
        ace_feature_unavailable(ACE_FEATURE_CAPTIONS, reason);
        return;
    }
    fprintf(stderr, "MOVIE_CAPTIONS: loaded (%u movies)\n", (unsigned)s_cap_movie_count);
}

static AceCuePlay *captions_play(uint32_t owner) {
    for (size_t i = 0; i < sizeof(s_cap_play) / sizeof(s_cap_play[0]); i++)
        if (s_cap_play[i].movie && s_cap_play[i].owner == owner) return &s_cap_play[i];
    return NULL;
}

uint64_t ace_captions_current(uint32_t owner) {
    const AceCuePlay *play = ace_captions_on() ? captions_play(owner) : NULL;
    return play && play->cue ? ((uint64_t)play->run << 32) | play->cue : 0;
}

void ace_captions_movie(uint32_t owner, const uint8_t header_sha256[32]) {
    if (!ace_captions_on()) return;
    ace_captions_forget(owner);
    uint32_t found = 0;
    for (uint32_t i = 0; i < s_cap_movie_count && !found; i++)
        if (memcmp(s_cap_movies[i].digest, header_sha256, 32) == 0) found = i + 1u;
    char hex[65];
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", header_sha256[i]);
    fprintf(stderr, "MOVIE_CAPTIONS: movie %s starts (%u cues)\n", hex,
            found ? (unsigned)s_cap_movies[found - 1u].count : 0u);
    if (!found) return;
    for (size_t i = 0; i < sizeof(s_cap_play) / sizeof(s_cap_play[0]); i++)
        if (!s_cap_play[i].movie) {
            s_cap_play[i] = (AceCuePlay){owner, found, 0u, ++s_cap_run, 0u};
            return;
        }
    fprintf(stderr, "MOVIE_CAPTIONS: too many movies are open at once; this one has no captions\n");
}

uint32_t ace_captions_picture(uint32_t owner, uint32_t *picture) {
    AceCuePlay *play = ace_captions_on() ? captions_play(owner) : NULL;
    if (picture) *picture = play ? play->next : 0u;
    if (!play) return 0u;
    const AceCueMovie *movie = &s_cap_movies[play->movie - 1u];
    const uint32_t at = play->next, before = play->cue;
    uint32_t lo = 0, hi = movie->count, cue = 0;
    if (play->next != UINT32_MAX) play->next++;
    while (lo < hi) {                       /* the first cue that ends at `at` or later */
        const uint32_t mid = lo + (hi - lo) / 2u;
        if (s_cap_cues[movie->cue + mid].last >= at) hi = mid;
        else lo = mid + 1u;
    }
    if (lo < movie->count && s_cap_cues[movie->cue + lo].first <= at) cue = movie->cue + lo + 1u;
    play->cue = cue;
    return cue && cue != before ? cue : 0u;
}

void ace_captions_rewind(uint32_t owner) {
    AceCuePlay *play = captions_play(owner);
    if (!play) return;
    play->next = 0u;
    play->run = ++s_cap_run;
    play->cue = 0;
}

void ace_captions_forget(uint32_t owner) {
    AceCuePlay *play = captions_play(owner);
    if (!play) return;
    play->movie = 0u;
}

const char *ace_captions_words(uint64_t caption) {
    const uint32_t cue = (uint32_t)caption;
    if (!cue) return NULL;
    for (size_t i = 0; i < sizeof(s_cap_play) / sizeof(s_cap_play[0]); i++) {
        const AceCuePlay *play = &s_cap_play[i];
        if (!play->movie || play->run != caption >> 32) continue;
        const AceCueMovie *movie = &s_cap_movies[play->movie - 1u];
        if (cue - 1u - movie->cue >= movie->count) return NULL;
        ace_confirm(ACE_FEATURE_CAPTIONS);
        return s_cap_text + s_cap_cues[cue - 1u].words;
    }
    return NULL;
}

int nk_ace_soft_shadows_declare(const uint8_t key[32], const uint8_t (*digests)[32], uint32_t count,
                                const uint8_t *edge_texels) {
    const char *why = NULL;
    if (!key) why = "no key";
    else if (count > ACE_SOFT_SHADOW_MAX) why = "more than 256 textures";
    else if (count && (!digests || !edge_texels)) why = "no digests or edge widths";
    for (uint32_t i = 0; !why && i < count; i++)
        if (edge_texels[i] < 1u || edge_texels[i] > 4u) why = "an edge width outside 1 to 4 texels";
    memset(&s_soft, 0, sizeof(s_soft));
    if (why) {
        fprintf(stderr, "ACE_MODE: soft shadow declaration refused (%s)\n", why);
        return 0;
    }
    memcpy(s_soft.key, key, sizeof(s_soft.key));
    if (count) {
        memcpy(s_soft.digest, digests, (size_t)count * sizeof(s_soft.digest[0]));
        memcpy(s_soft.edge, edge_texels, count);
    }
    s_soft.count = count;
    return 1;
}

const AceSoftShadows *nk_ace_soft_shadows(void) { return &s_soft; }

void ace_set_cull_untracked(unsigned long n) {
    if (g_ace_on) s_cull_untracked = n;
}

void ace_set_peak_stats(uint64_t pushes_wide, uint64_t frames_wide, uint64_t frames_limited, double min_gain) {
    if (!g_ace_on) return;
    s_peak_pushes = pushes_wide;
    s_peak_frames_wide = frames_wide;
    s_peak_frames_limited = frames_limited;
    s_peak_min_gain = min_gain > 0.0 && min_gain < 1.0 ? min_gain : 1.0;
}

/* ---- stick dead-zone remap ------------------------------------------------------------------ */

int ace_stick_host_counts(int deadzone_inner_x, int deadzone_inner_y) {
    const int d = deadzone_inner_x > deadzone_inner_y ? deadzone_inner_x : deadzone_inner_y;
    if (d <= 0) return 0;
    /* The host's own byte map, the one its sticks go through: the counts from rest it gives
       the dead zone's edge. */
    return (int)nk_input_profile_axis_byte(d) - 128;
}

/* A host byte as a signed offset from rest (128), at most 127 either way. */
static int stick_offset(uint8_t b) {
    const int h = (int)b - 128;
    return h < -127 ? -127 : h;
}

/* The inverse of the title's centring x = b - (b > 128) - 127. */
static uint8_t stick_game_byte(int x) {
    return (uint8_t)(x >= 1 ? x + 128 : x + 127);
}

/* One axis scaled by num/den, rounded to nearest, its sign kept, as a byte. An axis at rest
   keeps its byte. */
static uint8_t stick_scale_axis(uint8_t b, int h, int num, int den) {
    if (h == 0) return b;
    const int a = h < 0 ? -h : h;
    int s = (2 * a * num + den) / (2 * den);
    if (s > 127) s = 127;
    return stick_game_byte(h < 0 ? -s : s);
}

void ace_stick_remap(uint8_t *lx, uint8_t *ly, int game_counts, int host_counts) {
    const int g = game_counts;
    int d = host_counts;
    if (!lx || !ly || g < 1 || g > ACE_STICK_COUNTS_MAX) return;
    if (d < 0 || d >= 127) d = 0;
    const int hx = stick_offset(*lx), hy = stick_offset(*ly);
    const int ax = hx < 0 ? -hx : hx, ay = hy < 0 ? -hy : hy;
    const int m = ax > ay ? ax : ay;
    if (m == 0) return;
    /* Past the host's dead zone the host's live range maps onto the game's, G..127; up to it
       (a source with a smaller dead zone than the host's, such as a mouse) it stays below G.
       Both hold for any D in 0..126, larger than G or not: 127 - D is at least 1, and the
       second branch runs only with D >= 1. */
    int target = m > d ? g + (m - d) * (127 - g) / (127 - d) : m * (g - 1) / d;
    if (target > 127) target = 127;
    *lx = stick_scale_axis(*lx, hx, target, m);
    *ly = stick_scale_axis(*ly, hy, target, m);
}

int ace_stick_sample(uint8_t *lx, uint8_t *ly, int host_counts) {
    if (!g_ace_on || !s_eff.stick || !lx || !ly) return 0;
    int d = host_counts;
    if (d < 0 || d >= 127) d = 0;
    s_stick_host = d;
    if (*lx == 128u && *ly == 128u) return 0;
    ace_stick_remap(lx, ly, s_eff.stick, d);
    return 1;
}

void ace_note_stick_sample(void) {
    if (!g_ace_on || !s_eff.stick) return;
    s_stick_samples++;
    s_confirmed[ACE_FEATURE_STICK] = 1;
}

int nk_ace_load_fast(const char *site, uint32_t pc) {
    if (!g_ace_on || s_eff.load != ACE_LOAD_FAST) return 0;
    s_confirmed[ACE_FEATURE_LOAD] = 1;   /* a declared wait was reached with the part on */
    if (s_load_paced || s_online_room) return 0; /* the guard fired, or in a room: the stock call runs */
    if (!s_load_update_skipped) {
        s_load_update_skipped = 1;
        if (++s_load_run > s_load_run_max) s_load_run_max = s_load_run;
    }
    s_load_skipped++;
    if (s_load_run >= ACE_LOAD_PACING_UPDATES) {
        s_load_paced = 1;
        fprintf(stderr, "ENHANCEMENT_LOAD_PACING: site %s at 0x%08x was skipped in %u logic updates in a row, "
                        "so it paces logic updates, not a load; every load wait runs as stock for the rest "
                        "of the run\n", site ? site : "?", (unsigned)pc, s_load_run);
    }
    return 1;
}

void nk_ace_load_update(void) {
    if (!g_ace_on || s_eff.load != ACE_LOAD_FAST || s_load_paced) return;
    if (!s_load_update_skipped) s_load_run = 0;   /* the update that ended skipped nothing */
    s_load_update_skipped = 0;
}

unsigned long long ace_load_waits_skipped(void) { return s_load_skipped; }
unsigned ace_load_skip_max_run(void) { return s_load_run_max; }
int ace_load_paced(void) { return s_load_paced; }

void ace_confirm(AceFeature feature) {
    if (g_ace_on && (unsigned)feature < ACE_FEATURE_COUNT) s_confirmed[feature] = 1;
}

void ace_note_af_failure(void) {
    if (g_ace_on) s_af_failures++;
}

void ace_set_readout(int on) {
    if (!g_ace_on || s_unavailable[ACE_FEATURE_READOUT][0]) return;
    s_eff.readout = on ? 1 : 0;
}

void ace_set_twin_running(void) {
    if (!g_ace_on || s_unavailable[ACE_FEATURE_TWIN][0]) return;
    s_eff.twin = 1;
    s_confirmed[ACE_FEATURE_TWIN] = 1;
}

void ace_set_af_effective(int af, const char *reason) {
    if (!g_ace_on || !s_req.af) return;
    if (af <= 0) { ace_feature_unavailable(ACE_FEATURE_AF, reason); return; }
    if (af < s_req.af) {
        s_eff.af = af;
        s_af_device = af;
        fprintf(stderr, "ACE_MODE: af %d (the device's most)\n", af);
    }
}

void ace_set_ssaa_effective(int factor, const char *reason) {
    if (!g_ace_on || !s_req.ssaa) return;
    if (factor <= 1) { ace_feature_unavailable(ACE_FEATURE_SSAA, reason); return; }
    if (factor < s_req.ssaa) {
        s_eff.ssaa = factor;
        s_ssaa_limited = factor;
        snprintf(s_ssaa_why, sizeof(s_ssaa_why), "%s", reason ? reason : "");
        fprintf(stderr, "ACE_MODE: ssaa %d (asked for %d: %s)\n", factor, s_req.ssaa, s_ssaa_why);
    } else if (s_ssaa_limited && !s_unavailable[ACE_FEATURE_SSAA][0]) {
        /* A later render scale (gegpu_set_render_scale) has room for what the line asked. */
        s_eff.ssaa = s_req.ssaa;
        s_ssaa_limited = 0;
        s_ssaa_why[0] = '\0';
        fprintf(stderr, "ACE_MODE: ssaa %d (as asked, at this render scale)\n", s_req.ssaa);
    }
}

void ace_set_lines_scale(int render_scale) {
    if (!g_ace_on || !s_req.lines) return;
    if (render_scale < 2) {
        ace_feature_unavailable(ACE_FEATURE_LINES, s_confirmed[ACE_FEATURE_LINES]
            ? "the render scale was changed to 1x" : "the render scale is 1x");
        return;
    }
    if (s_unavailable[ACE_FEATURE_LINES][0]) {
        s_unavailable[ACE_FEATURE_LINES][0] = '\0';
        s_eff.lines = s_req.lines;
        fprintf(stderr, "ACE_MODE: lines smooth (as asked, at this render scale)\n");
    }
    s_confirmed[ACE_FEATURE_LINES] = 1;
}

static size_t words_add(char *out, size_t cap, size_t used, const char *word) {
    int n = snprintf(out + used, used < cap ? cap - used : 0, "%s%s",
                     used ? " \xC2\xB7 " : "", word);
    if (n < 0 || used + (size_t)n >= cap) {
        /* snprintf wrote the part that fit: end the text where it was, so a word drops whole. */
        if (used < cap) out[used] = '\0';
        return used;
    }
    return used + (size_t)n;
}

size_t ace_feature_words(char *out, size_t cap) {
    size_t used = 0;
    char af[32];
    if (!out || !cap) return 0;
    out[0] = '\0';
    if (!g_ace_on) return 0;
    if (s_eff.af) {
        snprintf(af, sizeof(af), NK_UI_STR(RUNTIME_PART_FILTERING), s_eff.af);
        used = words_add(out, cap, used, af);
    }
    if (s_eff.text) used = words_add(out, cap, used, NK_UI_STR(RUNTIME_PART_KEYBOARD));
    if (s_eff.wide) used = words_add(out, cap, used, NK_UI_STR(RUNTIME_PART_ULTRAWIDE));
    if (s_eff.stick) used = words_add(out, cap, used, NK_UI_STR(RUNTIME_PART_STICK));
    if (s_eff.load == ACE_LOAD_FAST) used = words_add(out, cap, used, NK_UI_STR(RUNTIME_PART_LOADS_SHORT));
    if (s_eff.load == ACE_LOAD_AUTO) used = words_add(out, cap, used, NK_UI_STR(RUNTIME_PART_LOADS_AUTO));
    if (s_eff.mips) used = words_add(out, cap, used, NK_UI_STR(RUNTIME_PART_MIPS));
    if (s_eff.pad) used = words_add(out, cap, used, NK_UI_STR(RUNTIME_PART_PAD));
    if (s_eff.cull) used = words_add(out, cap, used, NK_UI_STR(RUNTIME_PART_CULLING));
    if (s_eff.texpack) used = words_add(out, cap, used, NK_UI_STR(RUNTIME_PART_TEXTURE_PACK));
    if (s_eff.texscale) {
        char xs[32];
        snprintf(xs, sizeof(xs), NK_UI_STR(RUNTIME_PART_TEXTURE_SCALING), s_eff.texscale);
        used = words_add(out, cap, used, xs);
    }
    if (s_eff.smart2d) used = words_add(out, cap, used, NK_UI_STR(RUNTIME_PART_SMART_2D));
    if (s_eff.lines) used = words_add(out, cap, used, NK_UI_STR(RUNTIME_PART_SMOOTH_LINES));
    if (s_eff.files) used = words_add(out, cap, used, NK_UI_STR(RUNTIME_PART_GAME_FILES));
    if (s_eff.captions) used = words_add(out, cap, used, NK_UI_STR(RUNTIME_PART_MOVIE_CAPTIONS));
    if (s_eff.shadow) used = words_add(out, cap, used, NK_UI_STR(RUNTIME_PART_SHADOWS));
    if (s_eff.depth) used = words_add(out, cap, used, NK_UI_STR(RUNTIME_PART_DEPTH));
    if (s_eff.ssaa) used = words_add(out, cap, used, s_eff.ssaa == 4 ? NK_UI_STR(RUNTIME_PART_SUPERSAMPLING_4X)
                                                                     : NK_UI_STR(RUNTIME_PART_SUPERSAMPLING_2X));
    if (s_eff.smooth) used = words_add(out, cap, used, NK_UI_STR(RUNTIME_PART_SMOOTH));
    if (s_eff.sas) used = words_add(out, cap, used, NK_UI_STR(RUNTIME_PART_PITCHED_SOUND));
    if (s_eff.peak) used = words_add(out, cap, used, NK_UI_STR(RUNTIME_PART_UNCLIPPED_SOUND));
    if (s_eff.tess) {
        char tess[32];
        snprintf(tess, sizeof(tess), NK_UI_STR(RUNTIME_PART_PATCHES), s_eff.tess);
        used = words_add(out, cap, used, tess);
    }
    if (s_eff.twin) used = words_add(out, cap, used, NK_UI_STR(RUNTIME_PART_COLOR));
    if (s_eff.readout) used = words_add(out, cap, used, NK_UI_STR(RUNTIME_PART_READOUT));
    /* Last: a caption too short for every word drops this one, not a word that was there before it (#2110). */
    if (s_eff.glyphs) used = words_add(out, cap, used, NK_UI_STR(RUNTIME_PART_GLYPHS));
    return used;
}

/* ---- the 30 Hz detector --------------------------------------------------------------------- */

void ace_det_reset(AceDetector *d) {
    if (d) memset(d, 0, sizeof(*d));
}

AceRate ace_det_window_class(const AceDetector *d) {
    if (!d || d->count < ACE_DET_WINDOW) return ACE_RATE_NONE;
    uint32_t sum = 0;
    for (uint32_t i = 0; i < ACE_DET_WINDOW; i++) sum += d->interval[i];
    for (uint32_t k = 1; k <= 4; k++) {
        uint32_t lo = ACE_DET_WINDOW * k - 2u, hi = ACE_DET_WINDOW * k + 4u, close_by = 0;
        if (sum < lo || sum > hi) continue;
        for (uint32_t i = 0; i < ACE_DET_WINDOW; i++) {
            uint32_t v = d->interval[i];
            if (v + 1u >= k && v <= k + 1u) close_by++;
        }
        if (close_by >= ACE_DET_WINDOW - 4u) return (AceRate)k;
    }
    return ACE_RATE_VARIABLE;
}

/* The 60 Hz VBLANK clock is 60000/1001 (sched.c): a class's rate is that over its VBLANK count. */
float ace_display_rate_hz(AceRate rate, int smooth) {
    switch (rate) {
    case ACE_RATE_K2: return smooth ? 60000.0f / 1001.0f : 30000.0f / 1001.0f;
    case ACE_RATE_K3: return 20000.0f / 1001.0f;
    case ACE_RATE_K4: return 15000.0f / 1001.0f;
    default: return 60000.0f / 1001.0f;
    }
}

const char *ace_rate_name(AceRate rate) {
    switch (rate) {
    case ACE_RATE_K1: return "60 Hz";
    case ACE_RATE_K2: return "30 Hz";
    case ACE_RATE_K3: return "20 Hz";
    case ACE_RATE_K4: return "15 Hz";
    case ACE_RATE_STATIC: return "static";
    case ACE_RATE_VARIABLE: return "variable";
    default: return "none";
    }
}

/* Moves the stable class toward `raw` under the hysteresis rule. Returns 1 when it changed. */
static int det_settle(AceDetector *d, AceRate raw, uint32_t vcount) {
    AceRate before = d->stable;
    if (raw == ACE_RATE_NONE) return 0;        /* window not full yet: nothing to judge */
    /* STATIC keeps the last class: frames that resume at that rate return to it at once. */
    if (d->stable == ACE_RATE_STATIC && raw == d->last_rate) {
        d->stable = raw;
        d->candidate = ACE_RATE_NONE;
        d->disagreeing = 0;
        return 1;
    }
    if (raw == d->stable) {
        d->disagreeing = 0;
        d->candidate = ACE_RATE_NONE;
        return 0;
    }
    /* STATIC is already ACE_DET_STATIC_VBLANKS of evidence: entered at once. */
    if (raw == ACE_RATE_STATIC) {
        d->stable = raw;
        d->candidate = ACE_RATE_NONE;
        d->disagreeing = 0;
        return 1;
    }
    if (raw != d->candidate) {
        d->candidate = raw;
        d->candidate_since = vcount;
    }
    if (d->stable != ACE_RATE_NONE) {
        if (!d->disagreeing) {
            d->disagreeing = 1;
            d->disagree_since = vcount;
        }
        if (vcount - d->disagree_since >= ACE_DET_LEAVE_VBLANKS) {
            d->stable = ACE_RATE_NONE;
            d->disagreeing = 0;
        }
    }
    /* Any other class needs 1.0 s of agreement. */
    if (d->stable == ACE_RATE_NONE && vcount - d->candidate_since >= ACE_DET_ENTER_VBLANKS) {
        d->stable = raw;
        d->candidate = ACE_RATE_NONE;
        d->disagreeing = 0;
    }
    if (d->stable >= ACE_RATE_K1 && d->stable <= ACE_RATE_K4) {
        d->last_rate = d->stable;
        d->ever_stable = 1;
    }
    return d->stable != before;
}

int ace_det_flip(AceDetector *d, uint32_t vcount, int new_frame) {
    if (!d) return 0;
    if (!new_frame) {
        if (d->have_last && vcount - d->last_new_vcount >= ACE_DET_STATIC_VBLANKS)
            return det_settle(d, ACE_RATE_STATIC, vcount);
        return 0;
    }
    if (d->have_last) {
        uint32_t gap = vcount - d->last_new_vcount;
        /* Ahead of 30 Hz: the second frame in a row to come less than two VBLANKs after the
         * frame before it. One short interval alone is a hitch, an early frame or the catch-up
         * of a late one, and its frame is held; whether it starts a faster pace shows only at
         * the next flip. */
        d->ahead = gap < 2u && d->last_gap < 2u;
        d->last_gap = gap;
        /* A gap of a static stretch or longer is not a frame interval: the window keeps the
         * rate the game had, and frames that resume are judged from here. */
        if (gap < ACE_DET_STATIC_VBLANKS) {
            d->interval[d->head] = (uint8_t)gap;
            d->head = (d->head + 1u) % ACE_DET_WINDOW;
            if (d->count < ACE_DET_WINDOW) d->count++;
        }
    }
    d->have_last = 1;
    d->last_new_vcount = vcount;
    return det_settle(d, ace_det_window_class(d), vcount);
}

int ace_det_holds(const AceDetector *d) {
    return d && d->stable == ACE_RATE_K2 && !d->ahead;
}

/* ---- the speed readout ---------------------------------------------------------------------- */

#define ACE_VBLANK_HZ (60000.0 / 1001.0)

/* 60000/1001 Hz, or 1001000000 nanoseconds per 60 source periods. */
#define ACE_DISPLAY_60_NS 1001000000ull

uint64_t ace_readout_behind_ns(const AceWindow *w) {
    if (!w || !w->display_clock_valid) return 0;
    uint64_t covered = (uint64_t)w->display_vblanks * ACE_DISPLAY_60_NS / 60u;
    return w->wall_ns > covered ? w->wall_ns - covered : 0u;
}


void ace_readout_judge(const AceWindow *w, AceReadoutView *out) {
    AceReadoutView v;
    memset(&v, 0, sizeof(v));
    if (!w || !out) return;
    double secs = w->wall_ns ? (double)w->wall_ns / 1e9 : 1.0;
    v.fps = (double)w->new_frames / secs;
    int fps_shown = (int)(v.fps + 0.5);
    if (!w->display_clock_valid || !w->wall_ns) {
        snprintf(v.text, sizeof(v.text), NK_UI_STR(RUNTIME_READOUT_NO_SPEED), fps_shown);
    } else {
        uint64_t behind = ace_readout_behind_ns(w);
        /* The flips at the two ends need not fall exactly on source edges. */
        v.pc_limited = behind > (ACE_DISPLAY_60_NS + 59u) / 60u &&
                       (double)behind > 0.03 * (double)w->wall_ns;
        v.gpu_limited = v.pc_limited && w->gpu_wait_ns >= behind;
        if (v.pc_limited) {
            v.speed_pct = (int)(100.0 * (double)(w->wall_ns - behind) / (double)w->wall_ns);
            const char *limit = v.gpu_limited ? NK_UI_STR(RUNTIME_READOUT_GPU_LIMITED)
                                              : NK_UI_STR(RUNTIME_READOUT_DEVICE_LIMITED);
            snprintf(v.text, sizeof(v.text), NK_UI_STR(RUNTIME_READOUT_LIMITED),
                     v.speed_pct, fps_shown, limit);
        } else {
            v.speed_pct = 100;
            snprintf(v.text, sizeof(v.text), NK_UI_STR(RUNTIME_READOUT_FULL), fps_shown);
        }
    }
    if (w->smooth) {
        v.smooth_on = 1;
        v.shown_fps = (double)w->shown / secs;
        /* What moved: the real pictures, and each in-between by its measured weight. */
        uint32_t real = w->shown >= w->betweens ? w->shown - w->betweens : 0u;
        /* A measurement is read a few presents after its in-between, so it can land in the next
         * window; no window is credited with more motion than the in-betweens it showed. */
        uint64_t motion_milli = w->motion_milli;
        if (motion_milli > 1000ull * w->betweens) motion_milli = 1000ull * w->betweens;
        v.motion_fps = ((double)real + (double)motion_milli / 1000.0) / secs;
        size_t len = strlen(v.text);
        if (w->betweens)
            snprintf(v.text + len, sizeof(v.text) - len, NK_UI_STR(RUNTIME_READOUT_SMOOTH),
                     (int)(v.motion_fps + 0.5));
        else
            snprintf(v.text + len, sizeof(v.text) - len, NK_UI_STR(RUNTIME_READOUT_SMOOTH_OFF));
    }
    *out = v;
}

/* ---- observation feed ----------------------------------------------------------------------- */

static AceTarget *target_slot(uint32_t fb, int create) {
    AceTarget *free_slot = NULL, *oldest = &s_targets[0];
    for (int i = 0; i < ACE_TARGETS; i++) {
        AceTarget *t = &s_targets[i];
        if (t->used && t->fb == fb) return t;
        if (!t->used && !free_slot) free_slot = t;
        if (t->touched < oldest->touched) oldest = t;
    }
    if (!create) return NULL;
    AceTarget *t = free_slot ? free_slot : oldest;
    memset(t, 0, sizeof(*t));
    t->used = 1;
    t->fb = fb;
    return t;
}

/* The slot for `fb`, marked as the most recently used: eviction takes the oldest. */
static AceTarget *target_touch(uint32_t fb) {
    AceTarget *t = target_slot(fb, 1);
    t->touched = ++s_target_clock;
    return t;
}

void ace_note_target_draw(uint32_t fb) {
    if (!g_ace_on) return;
    AceTarget *t = target_touch(fb);
    t->draws++;
    s_counters.draws++;
}

void ace_note_vram_write(uint32_t off, uint32_t bytes) {
    if (!g_ace_on || !bytes) return;
    uint64_t lo = off, hi = (uint64_t)off + bytes;
    for (int i = 0; i < ACE_TARGETS; i++) {
        AceTarget *t = &s_targets[i];
        if (!t->used || !t->bytes) continue;
        if (lo < (uint64_t)t->fb + t->bytes && t->fb < hi) {
            t->draws++;
            s_counters.draws++;
        }
    }
}

void ace_pause_readout(void) {
    if (!g_ace_on) return;
    ace_step_break(&s_step);
    if (s_eff.smooth == ACE_SMOOTH_MATCH) {
        ace_match_pump = NULL;
        ace_pace_held_missed(&s_pace, 0);
        ace_pace_untake(&s_pace);
    }
    s_have_view = 0;
    s_win_started = 0;
}

void ace_note_display_vblank(int host_paced, int normal_epoch) {
    if (!g_ace_on || s_ff_running) return;
    if (s_display_host_paced != host_paced) {
        s_display_host_paced = host_paced;
        ace_pause_readout();
    }
    if (!normal_epoch) s_win_display_unqualified = 1;
    else if (host_paced && s_win_display_vblanks < UINT32_MAX) s_win_display_vblanks++;
}

void ace_note_display_masked(void) {
    if (g_ace_on) s_win_display_unqualified = 1;
}

void ace_note_gpu_wait(uint64_t ns) {
    if (!g_ace_on) return;
    s_win_gpu_wait_ns += ns;
    s_counters.gpu_wait_ns += ns;
}

void ace_note_fast_forward(int on) {
    if (!g_ace_on) return;
    s_ff_running = on != 0;
    ace_pause_readout();   /* the first flip at normal speed starts a new window */
}

/* Whether smooth motion has stepped aside, judged at each new frame before its flip counts. */
static int step_flip(int new_frame, int hold, uint64_t now_ns) {
    if (!s_eff.smooth) return 0;
    if (!s_first_flip_ns) s_first_flip_ns = now_ns;
    if (new_frame) {
        /* Every frame flipped before this one was shown, is held for a present to come, or lost. */
        const uint64_t known = s_step_shown + (s_pace.held ? 1u : 0u);
        const uint64_t lost = s_pace.frame_seq > known ? s_pace.frame_seq - known : 0u;
        uint32_t trouble = s_step_trouble;
        if (lost > s_step_lost) trouble += (uint32_t)(lost - s_step_lost);
        s_step_lost = lost;
        s_step_trouble = 0;
        if (!hold || !s_display_host_paced || s_step_unseen) {
            ace_step_break(&s_step);
        } else {
            const uint32_t before = s_step.now;
            const AceStepWhy why = ace_step_frame(&s_step, now_ns, trouble);
            if (why != ACE_STEP_NONE) {
                const char *word = why == ACE_STEP_DEAR ? "the in-between frames cost the graphics chip too much"
                                                        : "real frames came late or not at all";
                if (s_step_events < ACE_STEP_EVENTS) {
                    s_step_event[s_step_events].at_ns = now_ns - s_first_flip_ns;
                    s_step_event[s_step_events].pause_ns = s_step.pause_ns;
                    s_step_event[s_step_events].why = why;
                    s_step_event[s_step_events].left = s_step.now;
                    s_step_events++;
                }
                fprintf(stderr, "ACE_SMOOTH: %s (%s); tries again in %llu s\n",
                        s_step.now ? "makes fewer in-between frames" : "steps aside", word,
                        (unsigned long long)(s_step.pause_ns / 1000000000ull));
                if (!s_step.now) {
                    s_step_aside_from = now_ns;
                    if (!s_step_notice) s_step_notice = 1;
                }
            } else if (!before && s_step.now) {
                s_step_stats.aside_ns += now_ns - s_step_aside_from;
                fprintf(stderr, "ACE_SMOOTH: tries again\n");
            }
        }
    }
    if (s_step.now) return 0;
    s_step_stats.aside_ns += now_ns - s_step_aside_from;
    s_step_aside_from = now_ns;
    return s_display_host_paced;
}

static int match_safe(void) {
    return s_display_host_paced && !s_ff_running && !g_timing_package_on &&
           (s_det.stable == ACE_RATE_K1 || ace_det_holds(&s_det)) &&
           s_det.last_gap == (uint32_t)s_det.stable;
}

const char *ace_match_configure(AceMatch *m, uint64_t refresh_ns) {
    if (g_timing_package_on) return NK_UI_STR(RUNTIME_SMOOTH_LOGIC);
    if (s_ff_running) return "";
    if (!refresh_ns) return NK_UI_STR(RUNTIME_SMOOTH_UNKNOWN);
    if (!match_safe()) return s_det.stable == ACE_RATE_NONE ? "" : NK_UI_STR(RUNTIME_SMOOTH_STEADY);
    const uint64_t pair = ACE_VBLANK_NS * s_det.stable;
    const uint32_t full = ace_match_most(refresh_ns, pair);
    if (!full) return NK_UI_STR(RUNTIME_SMOOTH_FASTER);
    if (s_step.full != full || s_step.pair_ns != pair) {
        ace_step_break(&s_step);
        if (s_step.now == s_step.full || s_step.now > full) s_step.now = full;
        s_step.full = full;
        s_step.pair_ns = pair;
    }
    ace_match_rates(m, refresh_ns, pair, s_step.now);
    return NULL;
}

int ace_flip(uint32_t fb, uint32_t bytes, uint32_t vcount, uint64_t now_ns) {
    if (!g_ace_on) return 0;
    AceTarget *t = target_touch(fb);
    t->bytes = bytes;
    /* "seen" holds the draw count at the target's previous flip; the high bit marks a target
     * flipped at least once, so its first flip is new. */
    int new_frame = (t->draws & 0x7FFFFFFFu) != (t->seen & 0x7FFFFFFFu) ||
                    !(t->seen & 0x80000000u) || (s_have_flip && fb != s_last_flip_fb);
    t->seen = (t->draws & 0x7FFFFFFFu) | 0x80000000u;
    if (s_have_flip) s_rate_vblanks[s_det.stable] += (uint64_t)(vcount - s_last_flip_vcount);
    s_last_flip_vcount = vcount;
    s_last_flip_fb = fb;
    s_have_flip = 1;
    s_counters.flips++;
    if (new_frame) { s_counters.new_frames++; s_win_frames++; }
    if (ace_det_flip(&s_det, vcount, new_frame))
        fprintf(stderr, "ACE_RATE: %s\n", ace_rate_name(s_det.stable));
    s_pace_vcount = vcount;
    /* Fast forward makes no in-betweens: each new frame is shown and kept, as at every rate but
     * 30, so the first in-between after it pairs two frames shown one after the other. A frame
     * still held (or owed to a busy display) when fast forward starts is superseded by the first
     * new frame: an OWED verdict would hold that new frame for a VBLANK, and with the display
     * busy each frame after it would be owed in turn for the whole of fast forward. */
    if (s_ff_running && new_frame && s_pace.held) {
        s_pace.superseded++;
        s_pace.held = 0;
        s_pace.owed = 0;
    }
    /* x2 needs a spare VBLANK. Match display can also hold a 60 FPS frame. */
    const int match = s_eff.smooth == ACE_SMOOTH_MATCH;
    const int hold = match ? match_safe() : !s_ff_running && !g_timing_package_on && ace_det_holds(&s_det);
    /* An early arrival uses its present for the older real picture. */
    if (match && new_frame && s_pace.held) s_pace.owed = 1;
    /* Stepped aside, each frame is shown as it comes. A frame still held or owed is shown first,
     * through the pace as always: a real frame is never dropped for stepping aside. */
    const int aside = step_flip(new_frame, hold, now_ns);
    if (aside && !s_pace.held) ace_pace_aside(&s_pace, new_frame, now_ns);
    else ace_pace_flip(&s_pace, new_frame, hold && !aside ? s_det.stable : ACE_RATE_NONE, s_eff.smooth, now_ns);
    if (s_ff_running) {
        /* Fast forward: no window is judged (ace_note_fast_forward). */
    } else if (!s_win_started) {
        s_win_started = 1;
        win_reset(now_ns);
    } else if (now_ns - s_win_start_ns >= 1000000000ull) {
        AceWindow w;
        w.wall_ns = now_ns - s_win_start_ns;
        w.new_frames = s_win_frames;
        w.display_vblanks = s_win_display_vblanks;
        w.display_clock_valid = s_display_host_paced && !s_win_display_unqualified;
        w.gpu_wait_ns = s_win_gpu_wait_ns;
        w.smooth = s_req.smooth != 0;  /* asked for: off for the run (no GPU) still says so */
        w.betweens = s_win_betweens;
        w.shown = s_win_shown;
        w.motion_milli = s_win_motion_milli;
        ace_readout_judge(&w, &s_view);
        s_have_view = 1;
        s_counters.windows++;
        if (s_view.pc_limited) s_limited_ns += w.wall_ns;
        if (s_view.gpu_limited) s_gpu_limited_ns += w.wall_ns;
        win_reset(now_ns);
    }
    return new_frame;
}

int ace_readout_view(AceReadoutView *out) {
    if (!g_ace_on || !s_have_view) return 0;
    if (out) *out = s_view;
    return 1;
}

AceRate ace_rate_stable(void) { return g_ace_on ? s_det.stable : ACE_RATE_NONE; }

void ace_note_title_flip(uint32_t fb, uint32_t vcount) {
    const int new_picture = !s_title.have_fb || fb != s_title.fb;
    s_title.have_fb = 1;
    s_title.fb = fb;
    s_title.pictures += (uint64_t)new_picture;
    (void)ace_det_flip(&s_title.det, vcount, new_picture);
}

AceRate ace_title_rate(void) { return g_ace_on ? s_det.stable : s_title.det.stable; }

uint64_t ace_title_pictures(void) { return g_ace_on ? s_counters.new_frames : s_title.pictures; }

static int64_t rate_period_ns(AceRate rate, int smooth) {
    return (int64_t)(1.0e9 / (double)ace_display_rate_hz(rate, smooth));
}

/* Counts one new picture of `work` ns towards the longer limit (ace.h). */
static void work_limit_judge(AceWorkLimit *l, int64_t work, uint64_t now_ns) {
    l->seen++;
    l->fitting += work > 0 && work < rate_period_ns(ACE_RATE_K1, 0);
    if (l->seen < ACE_WORK_LIMIT_PICTURES) return;
    l->means_it = l->fitting > ACE_WORK_LIMIT_PICTURES / 2u;
    if (l->means_it) l->means_it_ns = now_ns;
    l->seen = l->fitting = 0;
}

int64_t ace_work_limit_present(AceWorkLimit *l, AceRate rate, int smooth, uint64_t pictures,
                               uint64_t now_ns, int64_t cpu_ns) {
    const int64_t shortest = rate_period_ns(ACE_RATE_K1, 0), want = rate_period_ns(rate, smooth);
    const int64_t since = l->cpu_ns > 0 && cpu_ns > l->cpu_ns ? cpu_ns - l->cpu_ns : 0;
    const int new_picture = pictures != l->pictures;
    if (!l->ns) {
        l->ns = shortest;
        l->picture_ns = now_ns;
    }
    if (cpu_ns > 0) l->cpu_ns = cpu_ns;
    l->pictures = pictures;
    l->work_ns += since;
    l->picture_work_ns += since;
    int64_t work = l->work_ns;
    int due = new_picture;
    if (new_picture) {
        l->picture_ns = now_ns;
        l->work_ns = 0;
    } else if (now_ns - l->picture_ns >= 2u * (uint64_t)l->ns) {
        work = since;
        l->work_ns = 0;
        due = 1;
    }
    if (rate != ACE_RATE_STATIC) {
        if (rate != l->judged || want <= shortest) {
            l->judged = rate;
            l->seen = l->fitting = 0;
            l->means_it = 0;
        } else if (new_picture) {
            work_limit_judge(l, l->picture_work_ns, now_ns);
        }
        if (want < l->ns) {
            l->ns = want;
            l->held = 1;
            l->held_ns = now_ns;
        } else if (want > l->ns && l->means_it &&
                   (!l->held || now_ns - l->held_ns >= ACE_WORK_LIMIT_HOLD_NS)) {
            l->ns = want;
            l->means_it_ns = now_ns;
        }
    }
    if (new_picture) l->picture_work_ns = 0;
    if (l->ns > shortest && now_ns - l->means_it_ns >= ACE_WORK_LIMIT_HOLD_NS) {
        l->ns = shortest;
        l->means_it = 0;
    }
    if (l->ns <= shortest) return since;   /* every present is due */
    return due ? work : 0;
}

void ace_counters(AceCounters *out) {
    if (out) *out = s_counters;
}

/* ---- smooth motion: which frame each present shows ------------------------------------------- */

void ace_pace_reset(AcePace *p) {
    if (p) memset(p, 0, sizeof(*p));
}

void ace_pace_flip(AcePace *p, int new_frame, AceRate rate, int smooth, uint64_t now_ns) {
    p->flip_ns = now_ns;
    if (smooth && new_frame) p->frame_seq++;
    /* An owed frame is shown before anything newer, never replaced (ace.h). */
    const int owed = smooth && p->held && p->owed;
    if (!new_frame) {
        /* The frame on the screen's buffer is shown again. It is the held frame only when the
         * pass kept the newest frame flipped. After flips whose presents were dropped it is a
         * newer real frame, and this present is that frame's first: it shows an owed frame and
         * holds the newer one, owed in turn, or replaces a held frame not yet due. Otherwise the
         * held frame stays held until a present shows it. */
        if (p->held && p->taken_seq != p->frame_seq) {
            p->reflip = 0;
            if (owed) {
                p->show = ACE_SHOW_OWED;
                p->owed_next = 1;
                return;
            }
            p->superseded++;
            p->held = 0;
            p->owed = 0;
        }
        p->reflip = p->held;
        p->show = ACE_SHOW_REAL;
        return;
    }
    p->reflip = 0;
    if (owed) {
        p->show = ACE_SHOW_OWED;
        p->owed_next = 0;
        return;
    }
    if (p->held) {
        p->superseded++;
        p->held = 0;
        p->owed = 0;
    }
    if (!smooth) p->show = ACE_SHOW_REAL;
    else p->show = rate == ACE_RATE_K2 || (smooth == ACE_SMOOTH_MATCH && rate == ACE_RATE_K1)
                 ? ACE_SHOW_BETWEEN : ACE_SHOW_KEEP;
}

void ace_pace_aside(AcePace *p, int new_frame, uint64_t now_ns) {
    p->flip_ns = now_ns;
    if (new_frame) p->frame_seq++;
    p->reflip = 0;
    p->show = ACE_SHOW_REAL;
}

AceShow ace_pace_take(AcePace *p) {
    AceShow show = p->show;
    p->show = ACE_SHOW_REAL;
    p->untake_ok = 0;
    if (show == ACE_SHOW_REAL) return show;
    int consecutive = p->taken_seq + 1u == p->frame_seq;
    if (show == ACE_SHOW_BETWEEN && !consecutive) {
        show = ACE_SHOW_KEEP;
        p->unpaired++;
    } else if (show == ACE_SHOW_OWED && !p->held) {
        /* A verdict no present took before a VBLANK showed the held frame: nothing is owed. */
        show = ACE_SHOW_KEEP;
    }
    if (show == ACE_SHOW_OWED) p->owed_seq = p->taken_seq;
    p->untake_seq = p->taken_seq;
    p->untake_ok = 1;
    p->taken_seq = p->frame_seq;
    return show;
}

void ace_pace_untake(AcePace *p) {
    if (!p->untake_ok) return;
    p->untake_ok = 0;
    p->taken_seq = p->untake_seq;
}

void ace_pace_owed_failed(AcePace *p) {
    if (!p->held) return;
    p->show = ACE_SHOW_OWED;
    p->taken_seq = p->owed_seq;
    p->owed = 1;
    p->busy++;
}

void ace_pace_shown_between(AcePace *p, uint32_t vcount, uint64_t now_ns) {
    p->held = 1;
    p->owed = 0;
    p->held_after = vcount;
    p->held_ns = now_ns;
}

void ace_pace_shown_owed(AcePace *p, uint32_t vcount, uint64_t now_ns) {
    p->owed_ns = p->held_ns;
    p->owed_shown = 1;
    p->held = 1;
    /* Shown by a re-flip of the frame now held, whose own present that was: it is owed. */
    p->owed = p->owed_next;
    p->owed_next = 0;
    p->held_after = vcount;
    p->held_ns = now_ns;
}

AcePresentKind ace_pace_flip_kind(const AcePace *p) {
    return p->reflip ? ACE_PRESENT_HELD : ACE_PRESENT_REAL;
}

int ace_pace_vblank(AcePace *p, uint32_t vcount) {
    return p->held && vcount != p->held_after;
}

uint64_t ace_pace_held_shown(AcePace *p) {
    if (p->owed_shown) {
        /* The owed frame, shown by the flip of the frame after it: that one stays held. */
        p->owed_shown = 0;
        return p->owed_ns;
    }
    p->held = 0;
    p->owed = 0;
    return p->held_ns;
}

void ace_pace_held_missed(AcePace *p, int retry) {
    if (!p->held) return;
    if (retry) {
        p->owed = 1;
        p->busy++;
    } else {
        p->superseded++;
        p->held = 0;
        p->owed = 0;
    }
}

AceShow ace_smooth_take(void) {
    return g_ace_on ? ace_pace_take(&s_pace) : ACE_SHOW_REAL;
}

void ace_smooth_shown_between(uint64_t now_ns) {
    if (!g_ace_on) return;
    ace_pace_shown_between(&s_pace, s_pace_vcount, now_ns);
}

void ace_smooth_shown_owed(uint64_t now_ns) {
    if (!g_ace_on) return;
    ace_pace_shown_owed(&s_pace, s_pace_vcount, now_ns);
}

void ace_smooth_owed_failed(void) {
    if (g_ace_on) ace_pace_owed_failed(&s_pace);
}

void ace_smooth_untake(void) {
    if (g_ace_on) ace_pace_untake(&s_pace);
}

int ace_smooth_holds_newest(void) {
    return g_ace_on && s_pace.held && s_pace.taken_seq == s_pace.frame_seq;
}

int ace_smooth_vblank(uint32_t vcount) {
    return g_ace_on && s_eff.smooth != ACE_SMOOTH_MATCH && ace_pace_vblank(&s_pace, vcount);
}

void ace_smooth_held_missed(int retry) {
    if (g_ace_on) ace_pace_held_missed(&s_pace, retry);
}

void ace_smooth_flip_busy(void) {
    if (!g_ace_on || !s_pace.reflip) return;
    s_pace.reflip = 0;
    ace_pace_held_missed(&s_pace, 1);
}

void ace_pace_stats_add(AcePaceStats *s, AcePresentKind kind, uint64_t now_ns) {
    if ((unsigned)kind >= ACE_PRESENT_KINDS) return;
    s->kind[kind]++;
    if (s->last_ns && now_ns > s->last_ns) {
        uint64_t ns = now_ns - s->last_ns;
        uint64_t bin = ns / 1000000u;
        s->interval[bin < ACE_PACE_BINS ? bin : ACE_PACE_BINS - 1u]++;
        s->interval_count++;
        s->interval_sum_ns += ns;
    }
    s->last_ns = now_ns;
}

void ace_smooth_note_present(AcePresentKind kind, uint64_t now_ns) {
    if (!g_ace_on) return;
    if (kind == ACE_PRESENT_REAL) {
        kind = ace_pace_flip_kind(&s_pace);
        s_pace.reflip = 0;
    }
    ace_pace_stats_add(&s_pace_stats, kind, now_ns);
    /* The window's pictures that reached the screen: every in-between, the held frame the first
     * time it shows, and a flip's own frame unless it is one already shown. */
    if (kind == ACE_PRESENT_BETWEEN) {
        s_win_betweens++;
        s_win_shown++;
    } else if (kind == ACE_PRESENT_HELD || s_pace.frame_seq != s_shown_seq) {
        s_win_shown++;
        s_step_shown++;
        s_shown_seq = s_pace.frame_seq;
    }
    uint64_t held_since = kind == ACE_PRESENT_HELD ? ace_pace_held_shown(&s_pace) : 0u;
    if (kind == ACE_PRESENT_HELD && now_ns > held_since) {
        uint64_t ns = now_ns - held_since;
        s_pace_stats.hold_count++;
        s_pace_stats.hold_sum_ns += ns;
        if (ns > s_pace_stats.hold_max_ns) s_pace_stats.hold_max_ns = ns;
        if (ns > (s_eff.smooth == ACE_SMOOTH_MATCH ? s_step.pair_ns : ACE_STEP_LATE_NS)) s_step_trouble++;
    }
}

void ace_pace_stats(AcePaceStats *out) {
    if (!out) return;
    *out = s_pace_stats;
    out->superseded = s_pace.superseded;
    out->busy = s_pace.busy;
}

/* ---- smooth motion: stepping aside ----------------------------------------------------------- */

void ace_step_reset(AceStep *s, uint32_t full, uint64_t pair_ns) {
    if (!s) return;
    memset(s, 0, sizeof(*s));
    s->full = s->now = full;
    s->pair_ns = pair_ns;
}

uint64_t ace_step_share_ns(const AceStep *s) {
    return s->pair_ns / ((uint64_t)s->now + 1u) / 2u;
}

void ace_step_break(AceStep *s) {
    s->open = 0;
    s->slow = s->dear = 0;
}

static void step_slice_open(AceStep *s, uint64_t now_ns) {
    s->open = 1;
    s->slice_ns = now_ns;
    s->frames = s->trouble = s->costs = 0;
    s->cost_ns = 0;
}

static int step_too_many(uint32_t slices) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < ACE_STEP_SLICES; i++) n += (slices >> i) & 1u;
    return n >= ACE_STEP_BAD_SLICES;
}

static AceStepWhy step_down(AceStep *s, AceStepWhy why, uint64_t now_ns) {
    const uint64_t lasted = now_ns - s->since_ns;
    if (lasted >= ACE_STEP_SETTLED_NS && lasted >= s->pause_ns) s->pause_ns = 0;
    s->pause_ns = s->pause_ns ? s->pause_ns * 2u : ACE_STEP_PAUSE_NS;
    if (s->pause_ns > ACE_STEP_PAUSE_MAX_NS) s->pause_ns = ACE_STEP_PAUSE_MAX_NS;
    s->now /= 2u;
    s->retry_ns = now_ns + s->pause_ns;
    s->since_ns = now_ns;
    s->steps[why]++;
    ace_step_break(s);
    return why;
}

AceStepWhy ace_step_frame(AceStep *s, uint64_t now_ns, uint32_t trouble) {
    if (!s->started) {
        s->started = 1;
        s->since_ns = now_ns;
    }
    if (s->now < s->full && now_ns >= s->retry_ns) {
        s->now = !s->now ? 1u : s->now * 2u < s->full ? s->now * 2u : s->full;
        s->since_ns = now_ns;
        s->retry_ns = now_ns + s->pause_ns;
        ace_step_break(s);
        return ACE_STEP_NONE;
    }
    if (!s->now) return ACE_STEP_NONE;
    if (!s->open) {
        step_slice_open(s, now_ns);
        return ACE_STEP_NONE;
    }
    /* What is told now is about the frames before this one, so the slice closes after it. */
    s->frames++;
    s->trouble += trouble;
    if (now_ns - s->slice_ns < ACE_STEP_SLICE_NS) return ACE_STEP_NONE;
    if (s->frames < ACE_STEP_MIN_FRAMES) {
        ace_step_break(s);           /* the game itself stood still: nothing to judge */
        step_slice_open(s, now_ns);
        return ACE_STEP_NONE;
    }
    s->slow = s->slow << 1 | (s->trouble && s->trouble * 8u >= s->frames);
    s->dear = s->dear << 1 | (s->costs && s->cost_ns / s->costs > ace_step_share_ns(s));
    step_slice_open(s, now_ns);
    if (step_too_many(s->slow)) return step_down(s, ACE_STEP_SLOW, now_ns);
    if (step_too_many(s->dear)) return step_down(s, ACE_STEP_DEAR, now_ns);
    return ACE_STEP_NONE;
}

void ace_step_cost(AceStep *s, uint64_t ns) {
    if (!s->open) return;
    s->cost_ns += ns;
    s->costs++;
}

/* ---- smooth motion at the display's own rate -------------------------------------------------- */

void ace_match_reset(AceMatch *m) {
    if (!m) return;
    memset(m, 0, sizeof(*m));
    m->step = 1.0;
    m->every = 1u;
}

/* The refreshes in one pair, `n` exactly when within 1% of it: a 59.94 Hz title and a 60 Hz display
 * are not two different rates, and the phase between them is caught up now and then. */
static double match_refreshes(uint64_t refresh_ns, uint64_t pair_ns) {
    if (!refresh_ns || !pair_ns) return 1.0;
    const double r = (double)pair_ns / (double)refresh_ns;
    const double n = (double)(uint64_t)(r + 0.5);
    return n >= 1.0 && r > n * 0.99 && r < n * 1.01 ? n : r;
}

static uint32_t match_ceil(double v) {
    const uint32_t n = (uint32_t)v;
    return (double)n < v ? n + 1u : n;
}

uint32_t ace_match_most(uint64_t refresh_ns, uint64_t pair_ns) {
    const double r = match_refreshes(refresh_ns, pair_ns);
    return r <= 1.0 ? 0u : match_ceil(r) - 1u;
}

static void match_window(AceMatch *m) {
    m->window = 0;
    m->spare = 2.0;
}

void ace_match_rates(AceMatch *m, uint64_t refresh_ns, uint64_t pair_ns, uint32_t betweens) {
    const double r = match_refreshes(refresh_ns, pair_ns);
    /* With fewer in-betweens than the display has room for, each picture stays for `every`
     * refreshes: a display that many times slower. */
    const uint32_t every = betweens && r > 1.0 ? match_ceil(r / ((double)betweens + 1.0)) : 1u;
    const double step = betweens && r > 1.0 ? (double)every / r : 1.0;
    if (step == m->step && every == m->every) return;
    m->step = step;
    m->every = every;
    m->tick = 0;
    m->skip = 0;
    match_window(m);
    if (m->x < (double)m->shown) m->x = (double)m->shown;   /* it was shown a little early */
}

void ace_match_frame(AceMatch *m) {
    /* The room this arrival left: how far the newest frame is ahead of x just before it. */
    const double room = (double)m->newest - m->x;
    m->newest++;
    if (room < m->spare) m->spare = room;
    if (++m->window < ACE_MATCH_WINDOW) return;
    /* Half a step would do, but would leave no room at all, and the next arrival could be late. */
    if (m->spare >= m->step * 0.75) m->skip = 1;
    match_window(m);
}

static AceMatchShow match_real(AceMatch *m, uint64_t frame, double x) {
    AceMatchShow s = { ACE_MATCH_REAL, frame, 1.0 };
    m->lost += frame - m->shown - 1u;
    m->shown = frame;
    m->x = x;
    return s;
}

AceMatchShow ace_match_present(AceMatch *m) {
    AceMatchShow s = { ACE_MATCH_HOLD, 0u, 0.0 };
    const double newest = (double)m->newest, half = m->step * 0.5;
    if (m->step >= 1.0) return m->newest > m->shown ? match_real(m, m->newest, newest) : s;
    if (m->tick) {                       /* this picture has more refreshes */
        m->tick--;
        return s;
    }
    const double due = (double)(m->shown + 1u);   /* the next real frame to show */
    /* Halfway to `due`, give or take a rounding error, is an in-between still: `due` is shown a refresh
     * later, half a step past it. Shown at once, it would leave the refresh after it halfway to a
     * frame that has not arrived. */
    const double tie = m->step * 1e-6, near_due = due - half + tie;
    double x = m->x + m->step;
    if (m->shown && x <= (double)m->shown + half + tie) {   /* the first frame stays until x is past it */
        m->tick = m->every - 1u;
        m->x = x;
        return s;
    }
    if (m->newest == m->shown) {         /* the next frame is not here: asked again at the next refresh */
        if (m->newest) m->late++;
        return s;
    }
    if (x > due + half + tie) x = due;   /* a longer step after a change of rate */
    if (newest - x >= 2.0) {             /* far behind: more frames came than can be kept */
        m->tick = m->every - 1u;
        return match_real(m, m->newest, newest);
    }
    if ((m->skip || newest - x > 1.0 + half) && x < near_due) {
        x += m->step;
        m->skip = 0;
        m->skipped++;
    }
    m->tick = m->every - 1u;
    /* The first frame has none before it to make an in-between of, so it is shown at once. */
    if (x >= near_due || !m->shown) return match_real(m, m->shown + 1u, x);
    m->x = x;
    s.kind = ACE_MATCH_BETWEEN;
    s.frame = m->shown + 1u;
    s.at = x - (double)m->shown;
    return s;
}

void ace_smooth_note_dropped(void) {
    if (!g_ace_on) return;
    s_step_stats.dropped++;
    s_step_trouble++;
}

void ace_smooth_note_unseen(int unseen) {
    if (g_ace_on) s_step_unseen = unseen;
}

void ace_smooth_note_cost(uint64_t gpu_ns) {
    if (!g_ace_on) return;
    s_step_stats.cost_count++;
    s_step_stats.cost_sum_ns += gpu_ns;
    if (gpu_ns > s_step_stats.cost_max_ns) s_step_stats.cost_max_ns = gpu_ns;
    ace_step_cost(&s_step, gpu_ns);
}

void ace_smooth_note_present_time(uint64_t host_ns) {
    if (!g_ace_on) return;
    s_step_stats.present_count++;
    s_step_stats.present_sum_ns += host_ns;
    if (host_ns > s_step_stats.present_max_ns) s_step_stats.present_max_ns = host_ns;
}

int ace_smooth_aside_notice(void) {
    if (!g_ace_on || s_step_notice != 1) return 0;
    s_step_notice = 2;
    return 1;
}

void ace_step_stats(AceStepStats *out) {
    if (!out) return;
    *out = s_step_stats;
    memcpy(out->steps, s_step.steps, sizeof(out->steps));
    out->aside = !s_step.now;
}

/* ---- smooth motion: what an in-between moved ------------------------------------------------- */

uint32_t ace_motion_weight_milli(uint32_t sum_old, uint32_t sum_new) {
    uint64_t total = (uint64_t)sum_old + (uint64_t)sum_new;
    uint64_t least = sum_old < sum_new ? sum_old : sum_new;
    if (!total) return 0u;
    return (uint32_t)((2000u * least + total / 2u) / total);
}

void ace_smooth_note_motion(uint32_t moving, uint32_t eq_old, uint32_t eq_new, uint32_t sum_old,
                            uint32_t sum_new, uint32_t novel) {
    if (!g_ace_on) return;
    uint32_t weight = ace_motion_weight_milli(sum_old, sum_new);
    s_motion.measured++;
    s_motion.moving += moving;
    s_motion.eq_old += eq_old;
    s_motion.eq_new += eq_new;
    s_motion.sum_old += sum_old;
    s_motion.sum_new += sum_new;
    s_motion.novel += novel;
    s_motion.weight_milli += weight;
    s_win_motion_milli += weight;
}

void ace_smooth_note_motion_unread(void) {
    if (g_ace_on) s_motion.unread++;
}

void ace_motion_stats(AceMotionStats *out) {
    if (out) *out = s_motion;
}

void ace_motion_queue_reset(AceMotionQueue *q) {
    if (q) memset(q, 0, sizeof(*q));
}

int ace_motion_queue_made(AceMotionQueue *q, uint64_t serial, uint64_t submission) {
    if (q->count == ACE_MOTION_PENDING) {
        q->dropped++;
        return 0;
    }
    uint32_t at = (q->head + q->count) % ACE_MOTION_PENDING;
    q->serial[at] = serial;
    q->submission[at] = submission;
    q->count++;
    return 1;
}

uint64_t ace_motion_queue_due(AceMotionQueue *q, uint64_t completed) {
    /* Submissions finish in order, so the oldest entry is the first that can be due. */
    if (!q->count || completed < q->submission[q->head]) return 0u;
    uint64_t serial = q->serial[q->head];
    q->head = (q->head + 1u) % ACE_MOTION_PENDING;
    q->count--;
    return serial;
}

/* ---- the per-run report -------------------------------------------------------------------- */

static AceRate dominant_rate(void) {
    AceRate best = ACE_RATE_NONE;
    uint64_t most = 0;
    for (int r = ACE_RATE_K1; r < ACE_RATE_COUNT; r++) {
        if (s_rate_vblanks[r] > most) { most = s_rate_vblanks[r]; best = (AceRate)r; }
    }
    return best;
}

void ace_smooth_aux_report(const AceSmoothAuxStats *s) {
    if (!s) return;
    s_aux_stats = *s;
    s_have_aux_stats = 1;
}

static uint64_t aux_dropped(const AceSmoothAuxStats *a) {
    return a->boxes_large + a->boxes_target + a->boxes_outside + a->boxes_full;
}

/* ---- late pad sampling --------------------------------------------------------------------- */

void ace_pad_plan_reset(AcePadPlan *p) {
    if (p) memset(p, 0, sizeof(*p));
}

uint64_t ace_pad_plan_begin(AcePadPlan *p, uint64_t now_ns, uint64_t deadline_ns, uint64_t period_ns,
                            int allow) {
    if (!p) return 0;
    if (p->open) {             /* the previous update never waited for a VBLANK */
        p->unmeasured++;
        p->warm = 0;
    }
    p->updates++;
    p->open = 1;
    p->held = 0;
    p->release_ns = now_ns;
    p->deadline_ns = deadline_ns;
    /* A deadline more than one period ahead is not the next VBLANK on this clock (with no
     * period known, every deadline counts as one): no hold, the update is not judged late
     * against it, and the plan warms up again before it holds. */
    const int too_far = deadline_ns && deadline_ns > now_ns && (!period_ns || deadline_ns - now_ns > period_ns);
    if (too_far) {
        p->far_deadlines++;
        p->warm = 0;
        p->deadline_ns = 0;
    }
    if (p->backoff) {
        p->backoff--;
        return 0;
    }
    if (too_far || !allow || !deadline_ns || p->warm < ACE_PAD_WARM || !p->ncost) return 0;
    uint64_t work = 0;
    for (uint32_t i = 0; i < p->ncost; i++)
        if (p->cost[i] > work) work = p->cost[i];
    const uint64_t reserve = work + work / 4u + ACE_PAD_MARGIN_NS + p->extra_margin_ns;
    if (deadline_ns <= now_ns || deadline_ns - now_ns <= reserve + ACE_PAD_MIN_HOLD_NS) return 0;
    /* The deadline is at most one period ahead here, so every hold is shorter than a period. */
    const uint64_t hold = deadline_ns - now_ns - reserve;
    p->held = 1;
    p->held_updates++;
    p->hold_ns_sum += hold;
    if (hold > p->hold_ns_max) p->hold_ns_max = hold;
    return hold;
}

void ace_pad_plan_release(AcePadPlan *p, uint64_t now_ns) {
    if (p && p->open) p->release_ns = now_ns;
}

int ace_pad_plan_wait(AcePadPlan *p, uint64_t now_ns) {
    if (!p || !p->open) return 0;
    p->open = 0;
    p->measured++;
    p->cost[p->next] = now_ns > p->release_ns ? now_ns - p->release_ns : 0u;
    p->next = (p->next + 1u) % ACE_PAD_COSTS;
    if (p->ncost < ACE_PAD_COSTS) p->ncost++;
    if (p->warm < ACE_PAD_WARM) p->warm++;
    const int late = p->deadline_ns && now_ns > p->deadline_ns;
    if (!late) return 0;
    if (!p->held) {
        p->late_unheld++;
        return 0;
    }
    p->late_held++;
    p->backoff = ACE_PAD_BACKOFF_UPDATES;
    p->extra_margin_ns += ACE_PAD_MARGIN_STEP_NS;
    if (p->extra_margin_ns > ACE_PAD_MARGIN_MAX_NS) p->extra_margin_ns = ACE_PAD_MARGIN_MAX_NS;
    return 1;
}

void ace_pad_plan_interrupt(AcePadPlan *p) {
    if (!p || !p->open) return;
    p->open = 0;
    p->interrupted++;
}

AcePadPlan *ace_pad_plan(void) { return &s_pad_plan; }

void ace_latency_reset(AceLatency *l) {
    if (l) memset(l, 0, sizeof(*l));
}

void ace_latency_note(AceLatency *l, uint64_t ns) {
    if (!l) return;
    uint64_t b = ns / ACE_LAT_BIN_NS;
    if (b >= ACE_LAT_BINS) b = ACE_LAT_BINS - 1u;
    l->bin[b]++;
    l->count++;
    l->sum_ns += ns;
    if (ns > l->max_ns) l->max_ns = ns;
}

uint64_t ace_latency_percentile_ns(const AceLatency *l, unsigned pct) {
    if (!l || !l->count) return 0;
    if (pct > 100u) pct = 100u;
    /* The upper edge of the first bin by which at least pct percent of the frames are counted. */
    const uint64_t want = (l->count * pct + 99u) / 100u;
    uint64_t seen = 0;
    for (uint32_t b = 0; b < ACE_LAT_BINS; b++) {
        seen += l->bin[b];
        if (seen && seen >= want) return (uint64_t)(b + 1u) * ACE_LAT_BIN_NS;
    }
    return (uint64_t)ACE_LAT_BINS * ACE_LAT_BIN_NS;
}

int ace_pad_requested(void) { return g_ace_on && s_req.pad; }

void ace_note_input_latency(uint64_t ns) {
    if (ace_pad_requested()) ace_latency_note(&s_latency, ns);
}

void ace_note_frame_without_read(void) {
    if (ace_pad_requested()) s_latency.without_read++;
}

static unsigned long long whole_seconds(uint64_t ns) {
    return (unsigned long long)(ns / 1000000000ull + (ns % 1000000000ull >= 500000000ull));
}

size_t ace_report_json(char *out, size_t cap) {
    size_t used = 0;
    int n;
#define ACE_PUT(...) do { \
        n = snprintf(out + used, used < cap ? cap - used : 0, __VA_ARGS__); \
        if (n < 0 || used + (size_t)n >= cap) { if (cap) out[0] = '\0'; return 0; } \
        used += (size_t)n; \
    } while (0)
    if (!out || !cap) return 0;
    ACE_PUT("{\n  \"schema\": 1,\n  \"spec\": \"%s\",\n", s_spec);
    ACE_PUT("  \"effective\": {\"af\": %d, \"text\": %s, \"readout\": %s, \"notice\": %s, "
            "\"wide\": \"%s\", \"smooth\": \"%s\", \"sas\": \"%s\", \"tess\": \"%s\", "
            "\"twin\": %s},\n",
            s_eff.af, s_eff.text ? "true" : "false", s_eff.readout ? "true" : "false",
            s_eff.notice ? "true" : "false", wide_word(s_eff.wide), smooth_word(s_eff.smooth),
            sas_word(s_eff.sas), tess_word(s_eff.tess), s_eff.twin ? "true" : "false");
    if (s_req.stick) ACE_PUT("  \"stick\": {\"counts\": %d, \"host_dead_zone\": %d, "
                             "\"samples_remapped\": %llu},\n",
                             s_req.stick, s_stick_host, s_stick_samples);
    if (s_req.load == ACE_LOAD_FAST) ACE_PUT("  \"load\": %s,\n  \"load_waits_skipped\": %llu,\n  \"load_skip_max_run\": %u,\n"
                            "  \"load_paced\": %s,\n",
                            s_eff.load ? "true" : "false", s_load_skipped, s_load_run_max,
                            s_load_paced ? "true" : "false");
    if (s_req.load == ACE_LOAD_AUTO)
        ACE_PUT("  \"load_auto\": %s,\n", s_eff.load == ACE_LOAD_AUTO ? "true" : "false");
    if (s_req.depth) ACE_PUT("  \"depth\": %d,\n", s_eff.depth ? s_eff.depth : 16);
    if (s_req.ssaa) ACE_PUT("  \"ssaa\": %d,\n", s_eff.ssaa ? s_eff.ssaa : 1);
    if (s_ssaa_limited) ACE_PUT("  \"ssaa_requested\": %d,\n", s_req.ssaa);
    if (s_req.glyphs) ACE_PUT("  \"glyphs\": %s,\n", s_eff.glyphs ? "true" : "false");
    if (s_req.mips) ACE_PUT("  \"mips\": %s,\n", s_eff.mips ? "true" : "false");
    if (s_req.shadow) ACE_PUT("  \"shadow\": \"%s\",\n  \"shadow_declared\": %u,\n",
                              shadow_word(s_eff.shadow), (unsigned)s_soft.count);
    if (s_req.cull) ACE_PUT("  \"cull\": %s,\n  \"cull_untracked\": %lu,\n",
                            s_eff.cull ? "true" : "false", s_cull_untracked);
    if (s_req.texpack) ACE_PUT("  \"texpack\": %s,\n", s_eff.texpack ? "true" : "false");
    /* 0 when the renderer could not give it; the request is in "spec". */
    if (s_req.texscale) ACE_PUT("  \"texscale\": %d,\n", s_eff.texscale);
    if (s_req.smart2d) ACE_PUT("  \"smart2d\": %s,\n", s_eff.smart2d ? "true" : "false");
    if (s_req.lines) ACE_PUT("  \"lines\": \"%s\",\n", s_eff.lines ? "smooth" : "off");
    if (s_req.files) ACE_PUT("  \"files\": %s,\n", s_eff.files ? "true" : "false");
    if (s_req.captions) ACE_PUT("  \"captions\": %s,\n", s_eff.captions ? "true" : "false");
    if (s_req.peak) ACE_PUT("  \"peak\": {\"on\": %s, \"pushes_wide\": %llu, \"frames_wide\": %llu, "
                            "\"frames_limited\": %llu, \"min_gain\": %.4f},\n",
                            s_eff.peak ? "true" : "false", (unsigned long long)s_peak_pushes,
                            (unsigned long long)s_peak_frames_wide,
                            (unsigned long long)s_peak_frames_limited,
                            s_peak_min_gain);
    /* Late pad sampling's plan and its latency measure: only a line that asks for pad=late runs
       them, so a report without it keeps its bytes (contract 11.3.9). */
    if (s_req.pad) {
        const AcePadPlan *pp = &s_pad_plan;
        ACE_PUT("  \"pad\": {\"late\": %s, \"updates\": %llu, \"measured\": %llu, \"unmeasured\": %llu, "
                "\"held\": %llu, \"hold_mean_ms\": %.2f, \"hold_max_ms\": %.2f, \"late_held\": %llu, "
                "\"late_unheld\": %llu, \"refreshed\": %llu, \"far_deadline\": %llu, \"interrupted\": %llu},\n",
                s_eff.pad ? "true" : "false", (unsigned long long)pp->updates,
                (unsigned long long)pp->measured, (unsigned long long)pp->unmeasured,
                (unsigned long long)pp->held_updates,
                pp->held_updates ? (double)pp->hold_ns_sum / (double)pp->held_updates / 1e6 : 0.0,
                (double)pp->hold_ns_max / 1e6, (unsigned long long)pp->late_held,
                (unsigned long long)pp->late_unheld, (unsigned long long)pp->refreshed,
                (unsigned long long)pp->far_deadlines, (unsigned long long)pp->interrupted);
    }
    if (s_req.pad && (s_latency.count || s_latency.without_read))
        ACE_PUT("  \"input_latency_ms\": {\"frames\": %llu, \"frames_without_read\": %llu, \"mean\": %.2f, "
                "\"p50\": %.1f, \"p95\": %.1f, \"p99\": %.1f, \"max\": %.2f},\n",
                (unsigned long long)s_latency.count, (unsigned long long)s_latency.without_read,
                s_latency.count ? (double)s_latency.sum_ns / (double)s_latency.count / 1e6 : 0.0,
                (double)ace_latency_percentile_ns(&s_latency, 50) / 1e6,
                (double)ace_latency_percentile_ns(&s_latency, 95) / 1e6,
                (double)ace_latency_percentile_ns(&s_latency, 99) / 1e6, (double)s_latency.max_ns / 1e6);
    ACE_PUT("  \"unavailable\": {");
    int first = 1;
    for (int f = 0; f < ACE_FEATURE_COUNT; f++) {
        if (!s_unavailable[f][0]) continue;
        /* Reasons are runtime-authored words; quotes and backslashes are dropped. */
        char clean[ACE_UNAVAILABLE_REASON_CAP];
        size_t j = 0;
        for (size_t i = 0; s_unavailable[f][i] && j + 1 < sizeof(clean); i++) {
            char ch = s_unavailable[f][i];
            if (ch != '"' && ch != '\\' && (unsigned char)ch >= 0x20) clean[j++] = ch;
        }
        clean[j] = '\0';
        ACE_PUT("%s\"%s\": \"%s\"", first ? "" : ", ", k_feature_key[f], clean);
        first = 0;
    }
    ACE_PUT("},\n");
    if (s_af_device) ACE_PUT("  \"af_device_max\": %d,\n", s_af_device);
    if (s_af_failures) ACE_PUT("  \"af_sampler_failures\": %llu,\n", (unsigned long long)s_af_failures);
    ACE_PUT("  \"rate\": {\"dominant\": \"%s\", \"seconds\": {", ace_rate_name(dominant_rate()));
    first = 1;
    for (int r = ACE_RATE_K1; r < ACE_RATE_COUNT; r++) {
        if (!s_rate_vblanks[r]) continue;
        ACE_PUT("%s\"%s\": %.1f", first ? "" : ", ", ace_rate_name((AceRate)r),
                (double)s_rate_vblanks[r] / ACE_VBLANK_HZ);
        first = 0;
    }
    ACE_PUT("}},\n");
    ACE_PUT("  \"frames\": {\"flips\": %llu, \"new\": %llu},\n",
            (unsigned long long)s_counters.flips, (unsigned long long)s_counters.new_frames);
    if (s_req.smooth) {
        const AcePaceStats *ps = &s_pace_stats;
        ACE_PUT("  \"presents\": {\"real\": %llu, \"between\": %llu, \"held\": %llu, "
                "\"superseded\": %llu, \"unpaired\": %llu, \"busy\": %llu},\n",
                (unsigned long long)ps->kind[ACE_PRESENT_REAL],
                (unsigned long long)ps->kind[ACE_PRESENT_BETWEEN],
                (unsigned long long)ps->kind[ACE_PRESENT_HELD],
                (unsigned long long)s_pace.superseded, (unsigned long long)s_pace.unpaired,
                (unsigned long long)s_pace.busy);
        ACE_PUT("  \"added_delay_ms\": {\"mean\": %.2f, \"max\": %.2f},\n",
                ps->hold_count ? (double)ps->hold_sum_ns / (double)ps->hold_count / 1e6 : 0.0,
                (double)ps->hold_max_ns / 1e6);
    }
    AceStepStats step;
    ace_step_stats(&step);
    if (s_req.smooth && (s_motion.measured || s_motion.unread || step.dropped || step.present_count ||
                         s_step_events)) {
        const AceMotionStats *m = &s_motion;
        uint64_t sums = m->sum_old + m->sum_new;
        ACE_PUT("  \"smooth_motion\": {\"measured\": %llu, \"unread\": %llu, \"moving_px\": %llu, "
                "\"old_px\": %llu, \"new_px\": %llu, \"novel_px\": %llu, \"phase\": %.3f, "
                "\"weight\": %.3f",
                (unsigned long long)m->measured, (unsigned long long)m->unread,
                (unsigned long long)m->moving, (unsigned long long)m->eq_old,
                (unsigned long long)m->eq_new, (unsigned long long)m->novel,
                sums ? (double)m->sum_old / (double)sums : 0.0,
                m->measured ? (double)m->weight_milli / 1000.0 / (double)m->measured : 0.0);
        /* The graphics time of an in-between; a device without timestamps has none. */
        if (step.cost_count)
            ACE_PUT(",\n    \"gpu_ms\": {\"count\": %llu, \"mean\": %.2f, \"max\": %.2f}",
                    (unsigned long long)step.cost_count,
                    (double)step.cost_sum_ns / (double)step.cost_count / 1e6, (double)step.cost_max_ns / 1e6);
        ACE_PUT(",\n    \"present_ms\": {\"count\": %llu, \"mean\": %.2f, \"max\": %.2f}, \"dropped\": %llu,\n",
                (unsigned long long)step.present_count,
                step.present_count ? (double)step.present_sum_ns / (double)step.present_count / 1e6 : 0.0,
                (double)step.present_max_ns / 1e6, (unsigned long long)step.dropped);
        ACE_PUT("    \"stepped_aside\": {\"slow\": %llu, \"cost\": %llu, \"seconds\": %.1f, \"first\": [",
                (unsigned long long)step.steps[ACE_STEP_SLOW], (unsigned long long)step.steps[ACE_STEP_DEAR],
                (double)step.aside_ns / 1e9);
        for (uint32_t i = 0; i < s_step_events; i++)
            ACE_PUT("%s{\"at_s\": %.1f, \"why\": \"%s\", \"left\": %u, \"pause_s\": %.0f}", i ? ", " : "",
                    (double)s_step_event[i].at_ns / 1e9, s_step_event[i].why == ACE_STEP_DEAR ? "cost" : "slow",
                    (unsigned)s_step_event[i].left, (double)s_step_event[i].pause_ns / 1e9);
        ACE_PUT("]}},\n");
    }
    if (s_req.smooth && s_have_aux_stats) {
        const AceSmoothAuxStats *a = &s_aux_stats;
        ACE_PUT("  \"smooth_aux\": {\"pairs\": %llu, \"pairs_mask\": %llu, \"pairs_depth\": %llu, "
                "\"depth_refused\": %llu,\n",
                (unsigned long long)a->pairs, (unsigned long long)a->pairs_mask,
                (unsigned long long)a->pairs_depth, (unsigned long long)a->depth_refused);
        ACE_PUT("    \"boxes\": {\"kept\": %llu, \"merged\": %llu, \"large\": %llu, \"target\": %llu, "
                "\"outside\": %llu, \"full\": %llu},\n",
                (unsigned long long)a->boxes_kept, (unsigned long long)a->boxes_merged,
                (unsigned long long)a->boxes_large, (unsigned long long)a->boxes_target,
                (unsigned long long)a->boxes_outside, (unsigned long long)a->boxes_full);
        ACE_PUT("    \"frames\": {\"mask\": %llu, \"overflow\": %llu, \"depth\": %llu, "
                "\"depth_unwritten\": %llu, \"depth_none\": %llu, \"unshown\": %llu}},\n",
                (unsigned long long)a->frames_mask, (unsigned long long)a->frames_overflow,
                (unsigned long long)a->frames_depth, (unsigned long long)a->frames_depth_unwritten,
                (unsigned long long)a->frames_depth_none, (unsigned long long)a->published_unshown);
    }
    if (s_pace_stats.interval_count) {
        const AcePaceStats *ps = &s_pace_stats;
        ACE_PUT("  \"present_interval_ms\": {\"count\": %llu, \"mean\": %.2f, \"bins\": [",
                (unsigned long long)ps->interval_count,
                (double)ps->interval_sum_ns / (double)ps->interval_count / 1e6);
        for (uint32_t i = 0; i < ACE_PACE_BINS; i++)
            ACE_PUT("%s%llu", i ? ", " : "", (unsigned long long)ps->interval[i]);
        ACE_PUT("]},\n");
    }
    /* The wall time of the windows the readout marked, to the nearest second; pc_limited_seconds
       includes the GPU LIMITED ones. */
    ACE_PUT("  \"gpu_limited_seconds\": %llu,\n", whole_seconds(s_gpu_limited_ns));
    ACE_PUT("  \"pc_limited_seconds\": %llu\n}\n", whole_seconds(s_limited_ns));
#undef ACE_PUT
    return used;
}

void ace_set_exit_report(AceFeature feature, void (*report)(void)) {
    if ((int)feature >= 0 && feature < ACE_FEATURE_COUNT) s_exit_report[feature] = report;
}

static void (*s_finish_hook)(void);
void ace_set_finish_hook(void (*hook)(void)) { s_finish_hook = hook; }

void ace_finish(void) {
    char json[ACE_REPORT_MAX];
    if (!g_ace_on) return;
    if (s_finish_hook) s_finish_hook();   /* before the never-ran settle below */
    for (int f = 0; f < ACE_FEATURE_COUNT; f++)
        if (s_exit_report[f]) s_exit_report[f]();
    /* A feature that is on but never ran: its renderer or presenter did not start. */
    /* Both in AceFeature order, one row each (checked below): a missing row would read as 0. */
    static const int has[] = { 1, 1, 1, 1, ACE_HAS_WIDE, ACE_HAS_SMOOTH, ACE_HAS_SAS, ACE_HAS_TESS,
                               ACE_HAS_STICK, ACE_HAS_LOAD, ACE_HAS_CULL,
                               ACE_HAS_DEPTH, 1, ACE_HAS_SSAA, ACE_HAS_PEAK, ACE_HAS_GLYPHS,
                               ACE_HAS_MIPS, ACE_HAS_TEXPACK,
                               ACE_HAS_PAD, ACE_HAS_SHADOW,
                               ACE_HAS_TEXSCALE, ACE_HAS_SMART2D, ACE_HAS_LINES,
                               ACE_HAS_FILES, ACE_HAS_CAPTIONS };
    const int on[] = { s_eff.af > 0, s_eff.text, s_eff.readout, s_eff.notice,
                       s_eff.wide, s_eff.smooth, s_eff.sas, s_eff.tess, s_eff.stick,
                       s_eff.load, s_eff.cull, s_eff.depth, s_eff.twin, s_eff.ssaa,
                       s_eff.peak, s_eff.glyphs, s_eff.mips, s_eff.texpack,
                       s_eff.pad, s_eff.shadow, s_eff.texscale, s_eff.smart2d, s_eff.lines,
                       s_eff.files, s_eff.captions };
    (void)sizeof(char[sizeof(has) / sizeof(has[0]) == ACE_FEATURE_COUNT ? 1 : -1]);   /* a compile-time check */
    (void)sizeof(char[sizeof(on) / sizeof(on[0]) == ACE_FEATURE_COUNT ? 1 : -1]);
    for (int f = 0; f < ACE_FEATURE_COUNT; f++) {
        if (has[f] && on[f] && !s_confirmed[f])
            ace_feature_unavailable((AceFeature)f, f == ACE_FEATURE_CULL
                ? "did not run: this title has no culling package in its build, or Widescreen is off"
                : f == ACE_FEATURE_STICK
                ? "did not run: no live stick sample left its rest position in analog mode"
                : f == ACE_FEATURE_LOAD
                ? (s_req.load == ACE_LOAD_AUTO ? "did not run: no eligible silent disc load was detected"
                    : "did not run: this title's build declares no load part, or none of its waits was reached")
                : f == ACE_FEATURE_PEAK
                ? "did not run: this build has no SAS mixer or no host audio backend"
                : f == ACE_FEATURE_TEXPACK ? "did not run: only the Vulkan renderer draws texture packs"
                : f == ACE_FEATURE_TEXSCALE ? "did not run: only the Vulkan renderer scales textures"
                : f == ACE_FEATURE_SMART2D ? "did not run: only the Vulkan renderer has the smart 2D filter"
                : f == ACE_FEATURE_LINES ? "did not run: only the Vulkan renderer smooths lines"
                : f == ACE_FEATURE_FILES ? "did not run: this build's package patches no disc files"
                : f == ACE_FEATURE_CAPTIONS ? "did not run: no movie the caption file names was played, or no window could draw it"
                : f == ACE_FEATURE_PAD
                ? "did not run: no update boundary ran (no 60 FPS game logic package, or it is off)"
                : f == ACE_FEATURE_SHADOW
                ? (s_soft.count ? "did not run: no declared shadow texture was drawn by the Vulkan GE renderer"
                                : ACE_SOFT_SHADOW_NONE_DECLARED)
                : "did not run: its renderer or presenter did not start");
    }
    size_t len = ace_report_json(json, sizeof(json));
    fprintf(stderr, "ACE_MODE: exit (%s; rate %s)\n", s_spec, ace_rate_name(dominant_rate()));
    if (s_req.load == ACE_LOAD_FAST)
        fprintf(stderr, "ACE_MODE: load waits skipped %llu (longest run %u logic updates; %s)\n",
                            s_load_skipped, s_load_run_max,
                            s_load_paced ? "paced updates, skipping stopped" : "no pacing seen");
    if (s_req.pad && (s_latency.count || s_latency.without_read))
        fprintf(stderr, "ACE_MODE: input latency (%llu frames: mean %.2f ms, p50 %.1f ms, p95 %.1f ms, "
                        "max %.2f ms; %llu presents repeating a frame or with no new pad read)\n",
                (unsigned long long)s_latency.count,
                s_latency.count ? (double)s_latency.sum_ns / (double)s_latency.count / 1e6 : 0.0,
                (double)ace_latency_percentile_ns(&s_latency, 50) / 1e6,
                (double)ace_latency_percentile_ns(&s_latency, 95) / 1e6, (double)s_latency.max_ns / 1e6,
                (unsigned long long)s_latency.without_read);
    if (s_req.pad)
        fprintf(stderr, "ACE_MODE: pad %s (%llu updates: %llu held, mean hold %.2f ms; %llu unmeasured, "
                        "%llu interrupted; "
                        "late after a hold %llu, late without one %llu; %llu samples refreshed)\n",
                s_eff.pad ? "late" : "off", (unsigned long long)s_pad_plan.updates,
                (unsigned long long)s_pad_plan.held_updates,
                s_pad_plan.held_updates ? (double)s_pad_plan.hold_ns_sum / (double)s_pad_plan.held_updates / 1e6
                                        : 0.0,
                (unsigned long long)s_pad_plan.unmeasured, (unsigned long long)s_pad_plan.interrupted,
                (unsigned long long)s_pad_plan.late_held,
                (unsigned long long)s_pad_plan.late_unheld, (unsigned long long)s_pad_plan.refreshed);
    if (s_req.smooth && s_have_aux_stats) {
        const AceSmoothAuxStats *a = &s_aux_stats;
        /* Every count of the report's smooth_aux block; "dropped" is the sum of the four after it. */
        fprintf(stderr, "ACE_MODE: smooth inputs (pairs %llu: HUD mask %llu, depth %llu; depth copies refused "
                        "%llu; HUD boxes kept %llu, merged %llu, dropped %llu: %llu large, %llu sampling a "
                        "target, %llu off screen, %llu past the limit; frames with a mask %llu, past the mask "
                        "limit %llu, with depth %llu, with unwritten depth %llu, with no depth buffer %llu; "
                        "inputs not shown %llu)\n",
                (unsigned long long)a->pairs, (unsigned long long)a->pairs_mask,
                (unsigned long long)a->pairs_depth, (unsigned long long)a->depth_refused,
                (unsigned long long)a->boxes_kept, (unsigned long long)a->boxes_merged,
                (unsigned long long)aux_dropped(a), (unsigned long long)a->boxes_large,
                (unsigned long long)a->boxes_target, (unsigned long long)a->boxes_outside,
                (unsigned long long)a->boxes_full, (unsigned long long)a->frames_mask,
                (unsigned long long)a->frames_overflow, (unsigned long long)a->frames_depth,
                (unsigned long long)a->frames_depth_unwritten, (unsigned long long)a->frames_depth_none,
                (unsigned long long)a->published_unshown);
    }
    if (!s_report_path[0]) return;
    if (!len) {
        fprintf(stderr, "ACE_MODE: report not written (longer than ACE_REPORT_MAX, %u bytes)\n",
                (unsigned)ACE_REPORT_MAX);
        return;
    }
    char tmp[sizeof(s_report_path) + 8];
    snprintf(tmp, sizeof(tmp), "%s.tmp", s_report_path);
    /* The path is UTF-8. Windows opens, replaces and removes it as UTF-16, as nk_fopen_utf8 and
     * nk_rename_utf8 do (nk_platform.h; ace.c links none of the platform layer): the narrow calls
     * read the bytes in the ANSI code page and miss a folder named outside it. */
#if defined(_WIN32)
    wchar_t wtmp[sizeof(tmp)], wpath[sizeof(s_report_path)];
    int wide = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, tmp, -1, wtmp,
                                   (int)(sizeof(wtmp) / sizeof(wtmp[0]))) > 0 &&
               MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s_report_path, -1, wpath,
                                   (int)(sizeof(wpath) / sizeof(wpath[0]))) > 0;
    FILE *f = wide ? _wfopen(wtmp, L"wb") : NULL;
#else
    FILE *f = fopen(tmp, "wb");
#endif
    if (!f) {
        fprintf(stderr, "ACE_MODE: report not written (%s)\n", "cannot create the file");
        return;
    }
    int ok = fwrite(json, 1, len, f) == len;
    ok = fclose(f) == 0 && ok;
    /* The new report replaces the old one in one step, so a crash or a failure leaves the old
     * report whole. rename() replaces atomically on POSIX; on Windows it refuses an existing
     * target, and MoveFileEx replaces it. */
    if (ok) {
#if defined(_WIN32)
        ok = MoveFileExW(wtmp, wpath, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
        ok = rename(tmp, s_report_path) == 0;
#endif
    }
    if (!ok) {
#if defined(_WIN32)
        (void)DeleteFileW(wtmp);
#else
        (void)remove(tmp);
#endif
        fprintf(stderr, "ACE_MODE: report not written (%s)\n", "write failed");
    }
}

/* ---- fast forward's keys (ace.h) ----------------------------------------------------------- */
/* Set by the presenter's event pump and read by the scheduler's VBLANK, both on the thread that
 * runs the guest, so plain flags are enough. */
static int s_ff_hold;
static int s_ff_toggle;

void ace_ff_hold(int on) { s_ff_hold = on != 0; }
void ace_ff_toggle(void) { s_ff_toggle = !s_ff_toggle; }
int ace_ff_requested(void) { return !s_online_room && (s_ff_hold || s_ff_toggle); }

void ace_online_room(int in_room) {
    in_room = in_room != 0;
    if (in_room == s_online_room) return;
    s_online_room = in_room;
    if (g_ace_on)
        fprintf(stderr, "ACE_MODE: %s\n", in_room ? "in an online room: no fast forward and no skipped load waits"
                                                  : "left the online room: fast forward and fast loads work again");
}
