/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/*
 * ace_selftest.c - Ace Mode's CPU-only cells (ace.h): the launch line fails closed (C1), the
 * 30 Hz detector (C4), the speed readout (C5), the per-run report, and the off run's silence.
 *
 * Built from ace.c and this file alone, with nothing else of the runtime: a reference from
 * ace.c to any runtime function fails the link, which is invariant S1's link test for ace.c.
 */
/* glibc hides setenv under strict C99 unless a POSIX feature level is selected before any system
 * header is included (the --retired-env mode below sets SR_GLYPHS, SR_TEX_SCALE or SR_SMART_2D). */
#ifndef _WIN32
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif
#include "ace.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <wchar.h>
#include <windows.h>   /* the report path cells open UTF-8 paths as UTF-16 */
#include <io.h>
#else
#include <unistd.h>    /* dup, dup2: capture_stderr */
#endif

static int s_fail;

#define CHECK(cond, ...) do { \
        if (!(cond)) { s_fail++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
                       fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } \
    } while (0)

static const char *const k_good =
    "v1;tier=enhanced;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off";
/* Forty characters, to build lines longer than ACE_SPEC_MAX. */
#define ACE_TEST_X40 "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"

/* What `run` prints to stderr, at most cap - 1 bytes of it; -1 when stderr could not be captured. */
#if defined(_WIN32)
#define dup _dup
#define dup2 _dup2
#define close _close
#define fileno _fileno
#endif
static int capture_stderr(void (*run)(void), char *out, size_t cap) {
    FILE *file = tmpfile();
    out[0] = '\0';
    if (!file) return -1;
    fflush(stderr);
    const int saved = dup(fileno(stderr));
    const int moved = saved >= 0 && dup2(fileno(file), fileno(stderr)) >= 0;
    if (moved) {
        run();
        fflush(stderr);
        (void)dup2(saved, fileno(stderr));
    }
    if (saved >= 0) (void)close(saved);
    rewind(file);
    const size_t got = moved ? fread(out, 1, cap - 1u, file) : 0u;
    out[got] = '\0';
    (void)fclose(file);
    return moved ? (int)got : -1;
}

/* The line of `text` that starts with `head`, copied to `line` without its end; 0 when none does. */
static int find_line(const char *text, const char *head, char *line, size_t cap) {
    for (const char *at = text; at && *at; at = strchr(at, '\n') ? strchr(at, '\n') + 1 : NULL) {
        if (strncmp(at, head, strlen(head)) != 0) continue;
        snprintf(line, cap, "%.*s", (int)strcspn(at, "\r\n"), at);
        return 1;
    }
    return 0;
}

/* ---- C1: the launch line ------------------------------------------------------------------- */

static void cell_parse(void) {
    AceConfig c;
    char why[64];
    CHECK(ace_parse(k_good, &c, why, sizeof(why)) == 1, "the canonical line parses (%s)", why);
    CHECK(c.on == 1 && c.af == 16 && c.text == 1 && c.readout == 0 && c.notice == 1 &&
          c.wide == 0 && c.smooth == 0 && c.sas == ACE_SAS_OFF && c.twin == 0,
          "fields of the canonical line");
    CHECK(ace_parse("v1;twin=on;tess=off;sas=off;smooth=off;wide=off;notice=off;readout=on;text=off;af=0",
                    &c, why, sizeof(why)) == 1 && c.on && c.af == 0 && c.readout == 1 && c.twin == 1,
          "keys in any order");
    CHECK(ace_parse("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=match;sas=off;tess=off;twin=off",
                    &c, why, sizeof(why)) && c.smooth == ACE_SMOOTH_MATCH, "display rate (%s)", why);
    CHECK(ace_parse("off", &c, why, sizeof(why)) == 1 && c.on == 0, "off is valid and off");
    /* #2055: tier names the run (Enhanced or Ace); a line without it is an Enhanced run. */
    CHECK(ace_parse("v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off", &c, why,
                    sizeof(why)) == 1 && c.on && c.tier == ACE_TIER_ENHANCED,
          "a line without tier is an Enhanced run");
    CHECK(ace_parse("v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off;tier=ace",
                    &c, why, sizeof(why)) == 1 && c.on && c.tier == ACE_TIER_ACE,
          "tier=ace names an Ace run");
    /* cull (contract 11.3.6): optional, a missing key and cull=off are both off, cull=on needs an Ace
       line, and a line without it formats as before. */
    {
        static const char base[] = "v1;af=16;text=on;readout=off;notice=on;wide=fill;smooth=off;sas=off;tess=off;twin=off";
        char spec[ACE_SPEC_MAX], out[ACE_SPEC_MAX];
        CHECK(ace_parse(base, &c, why, sizeof(why)) == 1 && c.cull == 0, "a missing cull is off");
        snprintf(spec, sizeof(spec), "%s;tier=ace;cull=off", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.cull == 0 && c.tier == ACE_TIER_ACE,
              "cull=off is off");
        snprintf(spec, sizeof(spec), "%s;tier=ace;cull=on", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.on && c.cull == 1, "cull=on in an Ace line");
        CHECK(ace_format(&c, out, sizeof(out)) && strcmp(out + strlen(out) - 8, ";cull=on") == 0 &&
              strstr(out, "tier=ace;") == out + 3, "an Ace line with cull=on formats with the key last (%s)", out);
        c.cull = 0;
        CHECK(ace_format(&c, out, sizeof(out)) && strstr(out, "cull") == NULL, "off writes no cull key (%s)", out);
        snprintf(spec, sizeof(spec), "%s;cull=on", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "cull needs tier=ace") == 0 &&
              c.on == 0 && c.cull == 0, "cull=on without tier=ace is refused (%s)", why);
        snprintf(spec, sizeof(spec), "%s;tier=ace;cull=fill", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "bad value") == 0, "cull=fill is a bad value");
        snprintf(spec, sizeof(spec), "%s;tier=ace;cull=on;cull=off", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "duplicate key") == 0, "a duplicate cull");
    }
    /* texpack (contract 11.3.4): optional like cull, a missing key and texpack=off are both off, and
       an Enhanced line may carry it (it is an Enhanced item, not Ace-only). */
    {
        static const char base[] = "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off";
        char spec[ACE_SPEC_MAX], out[ACE_SPEC_MAX];
        CHECK(ace_parse(base, &c, why, sizeof(why)) == 1 && c.texpack == 0, "a missing texpack is off");
        snprintf(spec, sizeof(spec), "%s;texpack=off", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.on && c.texpack == 0, "texpack=off is off");
        snprintf(spec, sizeof(spec), "%s;texpack=on", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.on && c.texpack == 1 &&
              c.tier == ACE_TIER_ENHANCED, "texpack=on in an Enhanced line");
        CHECK(ace_format(&c, out, sizeof(out)) && strcmp(out + strlen(out) - 11, ";texpack=on") == 0,
              "texpack=on formats with the key last in a line without cull (%s)", out);
        c.texpack = 0;
        CHECK(ace_format(&c, out, sizeof(out)) && strstr(out, "texpack") == NULL,
              "off writes no texpack key (%s)", out);
        /* The project's one key order: texpack after peak, cull last, whatever order a line uses. */
        snprintf(spec, sizeof(spec), "%s;tier=ace;cull=on;texpack=on;peak=limit", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.cull == 1 && c.texpack == 1 &&
              ace_format(&c, out, sizeof(out)) &&
              strcmp(out + strlen(out) - 30, ";peak=limit;texpack=on;cull=on") == 0,
              "peak, texpack and cull format in that order, cull last (%s)", out);
        snprintf(spec, sizeof(spec), "%s;texpack=yes", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "bad value") == 0 && c.on == 0,
              "texpack=yes is a bad value");
        snprintf(spec, sizeof(spec), "%s;texpack=on;texpack=on", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "duplicate key") == 0,
              "a duplicate texpack");
        snprintf(spec, sizeof(spec), "%s;texpack=C:/packs", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0, "a folder is never a texpack value");
    }
    /* peak (contract 10.22, #2137): optional, a missing key and peak=off are both off, peak=limit is
       an Enhanced part (no tier=ace), it formats after the other optional keys and before cull, and a
       line without it formats as before. */
    {
        static const char base[] = "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=sinc;tess=off;twin=off";
        char spec[ACE_SPEC_MAX], out[ACE_SPEC_MAX];
        CHECK(ace_parse(base, &c, why, sizeof(why)) == 1 && c.peak == 0, "a missing peak is off");
        snprintf(spec, sizeof(spec), "%s;peak=off", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.on && c.peak == 0, "peak=off is off");
        CHECK(ace_format(&c, out, sizeof(out)) && strstr(out, "peak") == NULL, "off writes no peak key (%s)", out);
        snprintf(spec, sizeof(spec), "%s;peak=limit", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.on && c.peak == 1 && c.tier == ACE_TIER_ENHANCED,
              "peak=limit in an Enhanced line (%s)", why);
        CHECK(ace_format(&c, out, sizeof(out)) &&
              strcmp(out, "v1;tier=enhanced;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;"
                          "sas=sinc;tess=off;twin=off;peak=limit") == 0,
              "peak=limit formats after the fixed keys (%s)", out);
        AceConfig back;
        CHECK(ace_parse(out, &back, why, sizeof(why)) == 1 && memcmp(&c, &back, sizeof(c)) == 0,
              "peak=limit round trips (%s)", out);
        snprintf(spec, sizeof(spec), "v1;peak=limit;tier=ace;af=0;text=off;readout=off;notice=off;wide=off;"
                                     "smooth=off;sas=off;tess=off;twin=off;cull=on");
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.peak == 1 && c.cull == 1 &&
              ace_format(&c, out, sizeof(out)) &&
              strcmp(out + strlen(out) - 19, ";peak=limit;cull=on") == 0,
              "peak=limit anywhere in an Ace line formats just before cull, cull still last (%s)", out);
        static const char *const bad[] = { "on", "Limit", "soft", "1", "limited" };
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            snprintf(spec, sizeof(spec), "%s;peak=%s", base, bad[i]);
            CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "bad value") == 0 && c.on == 0,
                  "peak=%s is a bad value (%s)", bad[i], why);
        }
        snprintf(spec, sizeof(spec), "%s;peak=limit;peak=off", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "duplicate key") == 0, "a duplicate peak");
    }
    /* stick (contract 11.3.11): optional, a missing key is off, its value is the game's dead zone
       (1..126) in canonical decimal, it needs an Ace line, and a line without it formats as before. */
    {
        static const char base[] = "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off";
        char spec[ACE_SPEC_MAX], out[ACE_SPEC_MAX];
        CHECK(ace_parse(base, &c, why, sizeof(why)) == 1 && c.stick == 0, "a missing stick is off");
        snprintf(spec, sizeof(spec), "%s;tier=ace;stick=64", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.on && c.stick == 64 && c.tier == ACE_TIER_ACE,
              "stick=64 in an Ace line (%s)", why);
        CHECK(ace_format(&c, out, sizeof(out)) && strcmp(out + strlen(out) - 9, ";stick=64") == 0,
              "an Ace line with stick=64 formats with the key last (%s)", out);
        {
            AceConfig back;
            CHECK(ace_parse(out, &back, why, sizeof(why)) == 1 && back.stick == 64 &&
                  memcmp(&back, &c, sizeof(c)) == 0, "the stick line round-trips (%s)", out);
        }
        c.cull = 1;
        CHECK(ace_format(&c, out, sizeof(out)) && strcmp(out + strlen(out) - 17, ";stick=64;cull=on") == 0,
              "cull follows stick (%s)", out);
        c.cull = 0;
        c.stick = 0;
        CHECK(ace_format(&c, out, sizeof(out)) && strstr(out, "stick") == NULL, "off writes no stick key (%s)", out);
        snprintf(spec, sizeof(spec), "%s;tier=ace;stick=1", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.stick == 1, "stick=1 is the smallest");
        snprintf(spec, sizeof(spec), "%s;tier=ace;stick=126", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.stick == 126, "stick=126 is the largest");
        snprintf(spec, sizeof(spec), "%s;stick=64", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "stick needs tier=ace") == 0 &&
              c.on == 0 && c.stick == 0, "stick=64 without tier=ace is refused (%s)", why);
        snprintf(spec, sizeof(spec), "%s;tier=enhanced;stick=64", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "stick needs tier=ace") == 0,
              "stick=64 in an Enhanced line is refused (%s)", why);
        static const char *const bad[] = {"0", "127", "255", "-1", "+64", "064", "6x", "x", "on", "off",
                                          "64.0", " 64", "1000"};
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            snprintf(spec, sizeof(spec), "%s;tier=ace;stick=%s", base, bad[i]);
            CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "bad value") == 0 && c.stick == 0,
                  "stick=%s is a bad value (%s)", bad[i], why);
        }
        snprintf(spec, sizeof(spec), "%s;tier=ace;stick=64;stick=32", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "duplicate key") == 0, "a duplicate stick");
    }
    /* An absent load slot formats as before. The title's fast waits need Ace,
       while automatic disc-load fast-forward is available in either tier. */
    {
        static const char base[] = "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off";
        char spec[ACE_SPEC_MAX], out[ACE_SPEC_MAX];
        CHECK(ace_parse(base, &c, why, sizeof(why)) == 1 && c.load == 0, "a missing load is off");
        snprintf(spec, sizeof(spec), "%s;tier=ace;load=off", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.load == 0 && c.tier == ACE_TIER_ACE,
              "load=off is off");
        snprintf(spec, sizeof(spec), "%s;tier=ace;load=fast", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.on && c.load == 1, "load=fast in an Ace line");
        CHECK(ace_format(&c, out, sizeof(out)) && strcmp(out + strlen(out) - 10, ";load=fast") == 0 &&
              strstr(out, "tier=ace;") == out + 3, "an Ace line with load=fast formats with the key last (%s)", out);
        c.cull = 1;
        CHECK(ace_format(&c, out, sizeof(out)) && strcmp(out + strlen(out) - 18, ";load=fast;cull=on") == 0,
              "load then cull, which stays last (%s)", out);
        c.cull = 0;
        c.load = 0;
        CHECK(ace_format(&c, out, sizeof(out)) && strstr(out, "load") == NULL, "off writes no load key (%s)", out);
        snprintf(spec, sizeof(spec), "%s;load=fast", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "load needs tier=ace") == 0 &&
              c.on == 0 && c.load == 0, "load=fast without tier=ace is refused (%s)", why);
        snprintf(spec, sizeof(spec), "%s;tier=enhanced;load=fast", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "load needs tier=ace") == 0,
              "load=fast in an Enhanced line is refused (%s)", why);
        static const char *const tiers[] = { "enhanced", "ace" };
        for (size_t i = 0; i < sizeof(tiers) / sizeof(tiers[0]); i++) {
            snprintf(spec, sizeof(spec), "%s;tier=%s;load=auto", base, tiers[i]);
            CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.on && c.load == 2,
                  "load=auto is the shared third load value in tier=%s (%s)", tiers[i], why);
            CHECK(ace_format(&c, out, sizeof(out)) && strstr(out, ";load=auto") != NULL,
                  "load=auto round-trips in tier=%s (%s)", tiers[i], out);
        }
        static const char *const bad[] = { "on", "1", "x2", "faster", "FAST" };
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            snprintf(spec, sizeof(spec), "%s;tier=ace;load=%s", base, bad[i]);
            CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "bad value") == 0 && c.on == 0,
                  "load=%s is a bad value (%s)", bad[i], why);
        }
        snprintf(spec, sizeof(spec), "%s;tier=ace;load=fast;load=off", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "duplicate key") == 0, "a duplicate load");
    }
    /* depth (contract 10.20, 11.3.12): optional; depth=32 is an Enhanced part (no tier=ace needed),
       depth=off and a missing key are the PSP's 16 bits, any other value is refused, and it is
       written after load and before cull, only when on. */
    {
        static const char base[] = "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off";
        char spec[ACE_SPEC_MAX], out[ACE_SPEC_MAX];
        CHECK(ace_parse(base, &c, why, sizeof(why)) == 1 && c.depth == 0, "a missing depth is 16-bit");
        snprintf(spec, sizeof(spec), "%s;depth=off", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.on && c.depth == 0, "depth=off is 16-bit");
        snprintf(spec, sizeof(spec), "%s;depth=32", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.on && c.depth == 32 && c.tier == ACE_TIER_ENHANCED,
              "depth=32 in an Enhanced line");
        CHECK(ace_format(&c, out, sizeof(out)) && strcmp(out + strlen(out) - 9, ";depth=32") == 0,
              "a line with depth=32 formats with the key last (%s)", out);
        c.tier = ACE_TIER_ACE;
        c.load = 1;
        c.cull = 1;
        CHECK(ace_format(&c, out, sizeof(out)) && strcmp(out + strlen(out) - 27, ";load=fast;depth=32;cull=on") == 0,
              "load, then depth, then cull, which stays last (%s)", out);
        CHECK(ace_parse(out, &c, why, sizeof(why)) == 1 && c.depth == 32 && c.load == 1 && c.cull == 1,
              "the formatted line parses back (%s)", why);
        c.depth = 0;
        CHECK(ace_format(&c, out, sizeof(out)) && strstr(out, "depth") == NULL, "off writes no depth key (%s)", out);
        snprintf(spec, sizeof(spec), "%s;tier=ace;depth=32", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.depth == 32 && c.tier == ACE_TIER_ACE,
              "depth=32 in an Ace line");
        static const char *const bad[] = { "16", "24", "on", "1", "32f", "D32", "" };
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            snprintf(spec, sizeof(spec), "%s;depth=%s", base, bad[i]);
            CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && c.on == 0 && c.depth == 0,
                  "depth=%s is refused (%s)", bad[i], why);
        }
        snprintf(spec, sizeof(spec), "%s;depth=32;depth=off", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "duplicate key") == 0, "a duplicate depth");
    }
    /* ssaa (contract 10.21): optional; ssaa=2 and ssaa=4 are an Enhanced part (no tier=ace needed),
       ssaa=off and a missing key are off, any other value is refused, and it is written after load
       and before cull, only when on. */
    {
        static const char base[] = "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off";
        char spec[ACE_SPEC_MAX], out[ACE_SPEC_MAX];
        CHECK(ace_parse(base, &c, why, sizeof(why)) == 1 && c.ssaa == 0, "a missing ssaa is off");
        snprintf(spec, sizeof(spec), "%s;ssaa=off", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.on && c.ssaa == 0, "ssaa=off is off");
        snprintf(spec, sizeof(spec), "%s;ssaa=2", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.on && c.ssaa == 2 && c.tier == ACE_TIER_ENHANCED,
              "ssaa=2 in an Enhanced line");
        snprintf(spec, sizeof(spec), "%s;ssaa=4", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.on && c.ssaa == 4, "ssaa=4 in an Enhanced line");
        CHECK(ace_format(&c, out, sizeof(out)) && strcmp(out + strlen(out) - 7, ";ssaa=4") == 0,
              "a line with ssaa=4 formats with the key last (%s)", out);
        c.tier = ACE_TIER_ACE;
        c.load = 1;
        c.cull = 1;
        CHECK(ace_format(&c, out, sizeof(out)) && strcmp(out + strlen(out) - 25, ";load=fast;ssaa=4;cull=on") == 0,
              "load, then ssaa, then cull, which stays last (%s)", out);
        c.depth = 32;
        CHECK(ace_format(&c, out, sizeof(out)) &&
                  strcmp(out + strlen(out) - 34, ";load=fast;depth=32;ssaa=4;cull=on") == 0,
              "load, depth, ssaa, then cull (%s)", out);
        CHECK(ace_parse(out, &c, why, sizeof(why)) == 1 && c.depth == 32 && c.ssaa == 4,
              "a line with depth and ssaa parses back (%s)", why);
        c.depth = 0;
        CHECK(ace_format(&c, out, sizeof(out)) && strstr(out, "depth") == NULL &&
                  ace_parse(out, &c, why, sizeof(why)) == 1 && c.depth == 0 && c.ssaa == 4 && c.load == 1 &&
                  c.cull == 1,
              "without depth, the formatted line parses back (%s; %s)", out, why);
        c.ssaa = 0;
        CHECK(ace_format(&c, out, sizeof(out)) && strstr(out, "ssaa") == NULL, "off writes no ssaa key (%s)", out);
        static const char *const bad[] = { "1", "3", "8", "on", "2x", "4 ", "", "OFF" };
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            snprintf(spec, sizeof(spec), "%s;ssaa=%s", base, bad[i]);
            CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && c.on == 0 && c.ssaa == 0,
                  "ssaa=%s is refused (%s)", bad[i], why);
        }
        snprintf(spec, sizeof(spec), "%s;ssaa=2;ssaa=off", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "duplicate key") == 0, "a duplicate ssaa");
    }
    /* glyphs (contract 10.13, 11.3.5): optional like load and cull, and an Enhanced part, so glyphs=on needs
       no tier=ace; off and a missing key are the same line byte for byte, so a line without the key, the
       stamps and the report keep their text. */
    {
        static const char base[] = "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off";
        char spec[ACE_SPEC_MAX], out[ACE_SPEC_MAX], plain[ACE_SPEC_MAX];
        CHECK(ace_parse(base, &c, why, sizeof(why)) == 1 && c.glyphs == 0 && ace_format(&c, plain, sizeof(plain)),
              "a missing glyphs is off");
        snprintf(spec, sizeof(spec), "%s;glyphs=off", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.on && c.glyphs == 0 &&
                  ace_format(&c, out, sizeof(out)) && strcmp(out, plain) == 0,
              "glyphs=off formats as the line without the key ('%s' against '%s')", out, plain);
        snprintf(spec, sizeof(spec), "%s;glyphs=on", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.on && c.glyphs == 1 && c.tier == ACE_TIER_ENHANCED,
              "glyphs=on in an Enhanced line (%s)", why);
        CHECK(ace_format(&c, out, sizeof(out)) && strcmp(out + strlen(out) - 10, ";glyphs=on") == 0 &&
                  strncmp(out, plain, strlen(plain)) == 0,
              "glyphs=on formats as the plain line with the key last (%s)", out);
        c.tier = ACE_TIER_ACE;
        c.load = 1;
        c.cull = 1;
        CHECK(ace_format(&c, out, sizeof(out)) && strcmp(out + strlen(out) - 28, ";load=fast;glyphs=on;cull=on") == 0,
              "glyphs after load and before cull, which stays last (%s)", out);
        CHECK(ace_parse(out, &c, why, sizeof(why)) == 1 && c.glyphs == 1 && c.load == 1 && c.cull == 1,
              "the canonical line parses back (%s)", why);
        c.depth = 32;
        c.ssaa = 4;
        CHECK(ace_format(&c, out, sizeof(out)) &&
                  strcmp(out + strlen(out) - 44, ";load=fast;depth=32;ssaa=4;glyphs=on;cull=on") == 0,
              "load, depth, ssaa, glyphs, then cull (%s)", out);
        CHECK(ace_parse(out, &c, why, sizeof(why)) == 1 && c.glyphs == 1 && c.depth == 32 && c.ssaa == 4,
              "a line with depth, ssaa and glyphs parses back (%s)", why);
        c.peak = 1;
        CHECK(ace_format(&c, out, sizeof(out)) &&
                  strcmp(out + strlen(out) - 55, ";load=fast;depth=32;ssaa=4;peak=limit;glyphs=on;cull=on") == 0,
              "load, depth, ssaa, peak, glyphs, then cull (%s)", out);
        CHECK(ace_parse(out, &c, why, sizeof(why)) == 1 && c.glyphs == 1 && c.peak == 1,
              "a line with peak and glyphs parses back (%s)", why);
        static const char *const bad[] = { "1", "yes", "ON", "fill", "2" };
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            snprintf(spec, sizeof(spec), "%s;glyphs=%s", base, bad[i]);
            CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "bad value") == 0 && c.on == 0,
                  "glyphs=%s is a bad value (%s)", bad[i], why);
        }
        snprintf(spec, sizeof(spec), "%s;glyphs=on;glyphs=off", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "duplicate key") == 0, "a duplicate glyphs");
    }
    /* SR_GLYPHS, retired by the glyphs key: set to anything, the run refuses to start and names the key
       (ace_init_from_env exits with this line); unset or empty, nothing. */
    {
        static const char *const set[] = { "on", "off", "1", "maybe" };
        char line[256];
        CHECK(ace_retired_env(NULL, line, sizeof(line)) == 0 && line[0] == '\0', "SR_GLYPHS unset passes");
        CHECK(ace_retired_env("", line, sizeof(line)) == 0, "SR_GLYPHS empty passes");
        for (size_t i = 0; i < sizeof(set) / sizeof(set[0]); i++) {
            char quoted[32];
            snprintf(quoted, sizeof(quoted), "'%s'", set[i]);   /* the value itself, not the key's "on" */
            CHECK(ace_retired_env(set[i], line, sizeof(line)) == 1 && strncmp(line, "SR_GLYPHS: retired", 18) == 0 &&
                      strstr(line, "glyphs=on") != NULL && strstr(line, quoted) != NULL,
                  "SR_GLYPHS=%s refuses the run and names glyphs=on: '%s'", set[i], line);
        }
        CHECK(ace_retired_env("a-value-much-longer-than-sixteen", line, sizeof(line)) == 1 &&
                  strstr(line, "'a-value-much-lon...'") != NULL, "a long value is cut: '%s'", line);
    }
    /* mips (contract 10.16, 11.3.8): optional like cull, in an Enhanced or an Ace line; a missing key
       and mips=off are both off, a line without it formats as before, and mips=on is written right
       after twin, before the other optional keys. */
    {
        static const char base[] = "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off";
        static const char tail[] = ";twin=off;mips=on;stick=64;load=fast;depth=32;ssaa=4;peak=limit;glyphs=on;cull=on";
        char spec[ACE_SPEC_MAX], out[ACE_SPEC_MAX];
        CHECK(ace_parse(base, &c, why, sizeof(why)) == 1 && c.mips == 0, "a missing mips is off");
        CHECK(ace_format(&c, out, sizeof(out)) && strcmp(out, "v1;tier=enhanced;af=16;text=on;readout=off;notice=on;"
              "wide=off;smooth=off;sas=off;tess=off;twin=off") == 0, "a line without mips formats as before (%s)", out);
        snprintf(spec, sizeof(spec), "%s;mips=off", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.on && c.mips == 0, "mips=off is off");
        snprintf(spec, sizeof(spec), "%s;mips=on", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.on && c.mips == 1 && c.tier == ACE_TIER_ENHANCED,
              "mips=on in an Enhanced line");
        CHECK(ace_format(&c, out, sizeof(out)) && strcmp(out + strlen(out) - 17, ";twin=off;mips=on") == 0,
              "mips=on formats right after twin (%s)", out);
        snprintf(spec, sizeof(spec), "%s;tier=ace;cull=on;depth=32;ssaa=4;peak=limit;glyphs=on;load=fast;stick=64;mips=on", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.cull == 1 && c.mips == 1 && c.stick == 64 && c.ssaa == 4 && c.peak == 1 && c.glyphs == 1 &&
              ace_format(&c, out, sizeof(out)) && strlen(out) > sizeof(tail) &&
              strcmp(out + strlen(out) - (sizeof(tail) - 1u), tail) == 0,
              "mips goes after twin and before stick, load, depth, ssaa, peak, glyphs and cull (%s)", out);
        {
            AceConfig back;
            CHECK(ace_parse(out, &back, why, sizeof(why)) == 1 && memcmp(&back, &c, sizeof(c)) == 0,
                  "the line with every optional key round-trips (%s)", out);
        }
        /* The same line with texpack=on as well (contract 11.3.4): texpack goes after peak and glyphs,
           before cull, which stays last. */
        {
            static const char tail_texpack[] =
                ";twin=off;mips=on;stick=64;load=fast;depth=32;ssaa=4;peak=limit;glyphs=on;texpack=on;cull=on";
            AceConfig back;
            snprintf(spec, sizeof(spec), "%s;texpack=on;tier=ace;cull=on;depth=32;ssaa=4;peak=limit;glyphs=on;"
                                         "load=fast;stick=64;mips=on", base);
            CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.texpack == 1 && c.glyphs == 1 && c.mips == 1 &&
                      ace_format(&c, out, sizeof(out)) && strlen(out) > sizeof(tail_texpack) &&
                      strcmp(out + strlen(out) - (sizeof(tail_texpack) - 1u), tail_texpack) == 0,
                  "texpack goes after peak and glyphs and before cull (%s)", out);
            CHECK(ace_parse(out, &back, why, sizeof(why)) == 1 && memcmp(&back, &c, sizeof(c)) == 0,
                  "the line with every optional key and texpack round-trips (%s)", out);
        }
        snprintf(spec, sizeof(spec), "%s;mips=2", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "bad value") == 0 && c.on == 0,
              "mips=2 is a bad value");
        snprintf(spec, sizeof(spec), "%s;mips=on;mips=on", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "duplicate key") == 0, "a duplicate mips");
    /* pad (contract 11.3.9): optional like cull; a missing key and pad=off are off, pad=late needs an
     * Ace line, any other value refuses the line, and the canonical line writes the key only when it
     * is on, after texpack and before cull. */
    {
        static const char base[] = "v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off";
        char spec[ACE_SPEC_MAX], out[ACE_SPEC_MAX];
        CHECK(ace_parse(base, &c, why, sizeof(why)) == 1 && c.pad == 0, "a missing pad is off");
        snprintf(spec, sizeof(spec), "%s;tier=ace;pad=off", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.pad == 0, "pad=off is off");
        CHECK(ace_format(&c, out, sizeof(out)) && strstr(out, "pad") == NULL, "pad=off writes no pad key (%s)", out);
        snprintf(spec, sizeof(spec), "%s;tier=ace;pad=late", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.on && c.pad == 1, "pad=late in an Ace line");
        CHECK(ace_format(&c, out, sizeof(out)) && strcmp(out + strlen(out) - 9, ";pad=late") == 0,
              "an Ace line with pad=late formats with the key last in a line without cull (%s)", out);
        c.pad = 0;
        CHECK(ace_format(&c, out, sizeof(out)) && strstr(out, "pad") == NULL, "off writes no pad key (%s)", out);
        snprintf(spec, sizeof(spec), "%s;pad=late", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "pad needs tier=ace") == 0 &&
              c.on == 0 && c.pad == 0, "pad=late without tier=ace is refused (%s)", why);
        static const char *const bad[] = {"on", "early", "LATE", "late ", "1", ""};
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            snprintf(spec, sizeof(spec), "%s;tier=ace;pad=%s", base, bad[i]);
            CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && why[0] != '\0' && c.on == 0 && c.pad == 0,
                  "pad=%s refuses the line (%s)", bad[i], why);
        }
        snprintf(spec, sizeof(spec), "%s;tier=ace;pad=late;pad=off", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "duplicate key") == 0, "a duplicate pad");
        /* The project's one key order: texpack, then pad, then cull last, whatever order a line uses. */
        snprintf(spec, sizeof(spec), "%s;tier=ace;cull=on;pad=late;texpack=on", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.cull && c.pad && c.texpack &&
              ace_format(&c, out, sizeof(out)) &&
              strcmp(out + strlen(out) - 28, ";texpack=on;pad=late;cull=on") == 0,
              "texpack, pad and cull format in that order, cull last (%s)", out);
    }
    }
    /* shadow (contract 11.3.13): optional like cull; shadow=off and a missing key are off, shadow=soft
       needs an Ace line, any other value is refused, and a line without it formats as before. */
    {
        static const char base[] = "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off";
        char spec[ACE_SPEC_MAX], out[ACE_SPEC_MAX];
        CHECK(ace_parse(base, &c, why, sizeof(why)) == 1 && c.shadow == ACE_SHADOW_OFF, "a missing shadow is off");
        snprintf(spec, sizeof(spec), "%s;tier=ace;shadow=off", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.shadow == ACE_SHADOW_OFF, "shadow=off is off");
        CHECK(ace_format(&c, out, sizeof(out)) && strstr(out, "shadow") == NULL, "off writes no shadow key (%s)", out);
        snprintf(spec, sizeof(spec), "%s;shadow=soft;tier=ace", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.on && c.shadow == ACE_SHADOW_SOFT,
              "shadow=soft in an Ace line, in any order (%s)", why);
        CHECK(ace_format(&c, out, sizeof(out)) && strcmp(out + strlen(out) - 12, ";shadow=soft") == 0,
              "an Ace line with shadow=soft formats with the key last (%s)", out);
        c.cull = 1;
        CHECK(ace_format(&c, out, sizeof(out)) && strcmp(out + strlen(out) - 20, ";shadow=soft;cull=on") == 0,
              "shadow comes just before cull, which stays last (%s)", out);
        c.cull = 0;
        snprintf(spec, sizeof(spec), "%s;shadow=soft", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "shadow needs tier=ace") == 0 &&
              c.on == 0 && c.shadow == 0, "shadow=soft without tier=ace is refused (%s)", why);
        snprintf(spec, sizeof(spec), "%s;tier=enhanced;shadow=soft", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "shadow needs tier=ace") == 0,
              "shadow=soft with tier=enhanced is refused (%s)", why);
        static const char *const bad[] = { "on", "hard", "1", "Soft", "soft " };
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            snprintf(spec, sizeof(spec), "%s;tier=ace;shadow=%s", base, bad[i]);
            CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "bad value") == 0,
                  "shadow=%s is a bad value (%s)", bad[i], why);
        }
        snprintf(spec, sizeof(spec), "%s;tier=ace;shadow=soft;shadow=off", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "duplicate key") == 0, "a duplicate shadow");
        /* The project's one key order: texpack, pad, shadow, cull last, whatever order a line uses. */
        snprintf(spec, sizeof(spec), "%s;cull=on;shadow=soft;pad=late;tier=ace;texpack=on", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.shadow == ACE_SHADOW_SOFT && c.texpack == 1 &&
              c.pad == 1 && c.cull == 1 && ace_format(&c, out, sizeof(out)) &&
              strcmp(out + strlen(out) - 40, ";texpack=on;pad=late;shadow=soft;cull=on") == 0,
              "texpack, pad, shadow and cull format in that order, cull last (%s)", out);
        {
            AceConfig back;
            CHECK(ace_parse(out, &back, why, sizeof(why)) == 1 && memcmp(&back, &c, sizeof(c)) == 0,
                  "the line with shadow, texpack and cull round-trips (%s)", out);
        }
    }
    /* lines (contract 11.3.14): optional like shadow; lines=off and a missing key are off, lines=smooth
       needs an Ace line, any other value is refused, and a line without it formats as before. */
    {
        static const char base[] = "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off";
        char spec[ACE_SPEC_MAX], out[ACE_SPEC_MAX];
        AceConfig back;
        CHECK(ace_parse(base, &c, why, sizeof(why)) == 1 && c.lines == 0, "a missing lines is off");
        snprintf(spec, sizeof(spec), "%s;tier=ace;lines=off", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.lines == 0, "lines=off is off");
        CHECK(ace_format(&c, out, sizeof(out)) && strstr(out, "lines") == NULL, "off writes no lines key (%s)", out);
        snprintf(spec, sizeof(spec), "%s;cull=on;lines=smooth;tier=ace;smart2d=on", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.on && c.lines == 1,
              "lines=smooth in an Ace line, in any order (%s)", why);
        CHECK(ace_format(&c, out, sizeof(out)) &&
              strcmp(out + strlen(out) - 32, ";smart2d=on;lines=smooth;cull=on") == 0,
              "smart2d, lines and cull format in that order, cull last (%s)", out);
        CHECK(ace_parse(out, &back, why, sizeof(why)) == 1 && memcmp(&back, &c, sizeof(c)) == 0,
              "the line with lines=smooth round-trips (%s)", out);
        static const char *const tier[] = { "", ";tier=enhanced" };
        for (size_t i = 0; i < 2; i++) {
            snprintf(spec, sizeof(spec), "%s%s;lines=smooth", base, tier[i]);
            CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "lines needs tier=ace") == 0 &&
                  c.on == 0 && c.lines == 0, "lines=smooth outside an Ace line is refused (%s)", why);
        }
        static const char *const bad[] = { "on", "1", "Smooth", "smooth " };
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            snprintf(spec, sizeof(spec), "%s;tier=ace;lines=%s", base, bad[i]);
            CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "bad value") == 0,
                  "lines=%s is a bad value (%s)", bad[i], why);
        }
    }
    /* light (contract 10.30 and 11.3.17): optional, in an Enhanced or an Ace line; light=off and a missing key
       are off, light=pixel turns it on, any other value refuses the line, and it is written after lines and
       before cull. */
    {
        static const char base[] = "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off";
        char spec[ACE_SPEC_MAX], out[ACE_SPEC_MAX];
        AceConfig back;
        static const char *const bad[] = {"light=on", "light=1", "light=Pixel", "light=rays"};
        CHECK(ace_parse(base, &c, why, sizeof(why)) == 1 && c.light == 0, "a missing light is off");
        snprintf(spec, sizeof(spec), "%s;light=off", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.light == 0 && ace_format(&c, out, sizeof(out)) &&
                  strstr(out, "light") == NULL, "light=off is off and is not written (%s)", why);
        snprintf(spec, sizeof(spec), "%s;light=pixel", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.light == 1 && c.tier == ACE_TIER_ENHANCED,
              "light=pixel in an Enhanced line (%s)", why);
        snprintf(spec, sizeof(spec), "%s;cull=on;light=pixel;lines=smooth;tier=ace", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.light == 1 && ace_format(&c, out, sizeof(out)) &&
                  strcmp(out + strlen(out) - 33, ";lines=smooth;light=pixel;cull=on") == 0,
              "lines, light and cull format in that order (%s)", out);
        CHECK(ace_parse(out, &back, why, sizeof(why)) == 1 && memcmp(&back, &c, sizeof(c)) == 0,
              "the line with light=pixel round-trips (%s)", out);
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            snprintf(spec, sizeof(spec), "%s;%s", base, bad[i]);
            CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "bad value") == 0 && c.on == 0,
                  "%s refuses the line (%s)", bad[i], why);
        }
    }
    /* files (contract 11.3.15, Ace only) and captions (10.28, either tier): optional, off when left
       out, and written after smart2d and before cull. */
    {
        static const char base[] = "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off";
        char spec[ACE_SPEC_MAX], out[ACE_SPEC_MAX];
        static const char *const bad[] = {"files=on", "files=", "captions=patch", "captions="};
        CHECK(ace_parse(base, &c, why, sizeof(why)) == 1 && c.files == 0 && c.captions == 0,
              "a missing files and a missing captions are off");
        snprintf(spec, sizeof(spec), "%s;files=off;captions=off", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.files == 0 && c.captions == 0 &&
                  ace_format(&c, out, sizeof(out)) && !strstr(out, "files") && !strstr(out, "captions"),
              "files=off and captions=off are off and not written (%s)", why);
        snprintf(spec, sizeof(spec), "%s;captions=on", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.captions == 1 && c.tier == ACE_TIER_ENHANCED,
              "captions=on in an Enhanced line (%s)", why);
        snprintf(spec, sizeof(spec), "%s;files=patch", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "files needs tier=ace") == 0 &&
                  c.on == 0, "files=patch is refused without tier=ace (%s)", why);
        snprintf(spec, sizeof(spec), "%s;cull=on;captions=on;files=patch;smart2d=on;tier=ace", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.files == 1 && ace_format(&c, out, sizeof(out)) &&
                  strstr(out, ";smart2d=on;files=patch;captions=on;cull=on") != NULL,
              "smart2d, files, captions and cull format in that order (%s)", out);
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            snprintf(spec, sizeof(spec), "%s;tier=ace;%s", base, bad[i]);
            CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && c.on == 0, "%s refuses the line", bad[i]);
        }
    }
    /* texscale and smart2d (contract 10.10, 11.3.3): optional like texpack, in an Enhanced or an Ace
       line; a missing key and its off word are both off, a line without them formats as before, and
       any value outside off, 2..6 (texscale) or on, off (smart2d) refuses the line. */
    {
        static const char base[] = "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off";
        char spec[ACE_SPEC_MAX], out[ACE_SPEC_MAX];
        CHECK(ace_parse(base, &c, why, sizeof(why)) == 1 && c.texscale == 0 && c.smart2d == 0,
              "a missing texscale and a missing smart2d are off");
        CHECK(ace_format(&c, out, sizeof(out)) && strcmp(out, "v1;tier=enhanced;af=16;text=on;readout=off;"
                  "notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off") == 0,
              "a line without the two keys formats as it did before them (%s)", out);
        snprintf(spec, sizeof(spec), "%s;texscale=off;smart2d=off", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.on && c.texscale == 0 && c.smart2d == 0,
              "texscale=off and smart2d=off are off (%s)", why);
        CHECK(ace_format(&c, out, sizeof(out)) && strstr(out, "texscale") == NULL && strstr(out, "smart2d") == NULL,
              "off writes neither key (%s)", out);
        for (int f = 2; f <= ACE_TEXSCALE_MAX; f++) {
            char tail[32];
            snprintf(spec, sizeof(spec), "%s;texscale=%d", base, f);
            snprintf(tail, sizeof(tail), ";texscale=%d", f);
            CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.on && c.texscale == f && c.smart2d == 0 &&
                      c.tier == ACE_TIER_ENHANCED, "texscale=%d in an Enhanced line (%s)", f, why);
            CHECK(ace_format(&c, out, sizeof(out)) && strlen(out) > strlen(tail) &&
                      strcmp(out + strlen(out) - strlen(tail), tail) == 0,
                  "texscale=%d formats with the key last in a line without cull (%s)", f, out);
        }
        snprintf(spec, sizeof(spec), "%s;smart2d=on", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.on && c.smart2d == 1 && c.texscale == 0 &&
                  c.tier == ACE_TIER_ENHANCED, "smart2d=on alone in an Enhanced line (%s)", why);
        CHECK(ace_format(&c, out, sizeof(out)) && strcmp(out + strlen(out) - 11, ";smart2d=on") == 0,
              "smart2d=on formats with the key last (%s)", out);
        snprintf(spec, sizeof(spec), "%s;tier=ace;smart2d=on;texscale=4", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.texscale == 4 && c.smart2d == 1 &&
                  c.tier == ACE_TIER_ACE, "both keys in an Ace line, in any order (%s)", why);
        {
            static const char *const bad_scale[] = { "1", "7", "0", "on", "x2", "44", "4x", " 4", "2.0", "-2", "Off" };
            static const char *const bad_smart[] = { "yes", "1", "2", "On", "on ", "nearest" };
            for (size_t i = 0; i < sizeof(bad_scale) / sizeof(bad_scale[0]); i++) {
                snprintf(spec, sizeof(spec), "%s;texscale=%s", base, bad_scale[i]);
                CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "bad value") == 0 &&
                          c.on == 0 && c.texscale == 0, "texscale=%s is a bad value (%s)", bad_scale[i], why);
            }
            for (size_t i = 0; i < sizeof(bad_smart) / sizeof(bad_smart[0]); i++) {
                snprintf(spec, sizeof(spec), "%s;smart2d=%s", base, bad_smart[i]);
                CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "bad value") == 0 &&
                          c.on == 0 && c.smart2d == 0, "smart2d=%s is a bad value (%s)", bad_smart[i], why);
            }
        }
        snprintf(spec, sizeof(spec), "%s;texscale=", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0, "texscale with no value is refused");
        snprintf(spec, sizeof(spec), "%s;texscale=2;texscale=off", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "duplicate key") == 0, "a duplicate texscale");
        snprintf(spec, sizeof(spec), "%s;smart2d=on;smart2d=on", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 0 && strcmp(why, "duplicate key") == 0, "a duplicate smart2d");
        /* The project's one key order: shadow, texscale, smart2d, cull last, whatever order a line uses. */
        snprintf(spec, sizeof(spec), "%s;cull=on;smart2d=on;texscale=6;shadow=soft;tier=ace;texpack=on", base);
        CHECK(ace_parse(spec, &c, why, sizeof(why)) == 1 && c.texscale == 6 && c.smart2d == 1 && c.cull == 1 &&
                  ace_format(&c, out, sizeof(out)) &&
                  strcmp(out + strlen(out) - 53, ";texpack=on;shadow=soft;texscale=6;smart2d=on;cull=on") == 0,
              "texpack, shadow, texscale, smart2d and cull format in that order, cull last (%s)", out);
        {
            AceConfig back;
            CHECK(ace_parse(out, &back, why, sizeof(why)) == 1 && memcmp(&back, &c, sizeof(c)) == 0,
                  "the line with texscale, smart2d and cull round-trips (%s)", out);
        }
    }
    /* SR_TEX_SCALE and SR_SMART_2D, retired by those keys: set to anything, "off" included, the run
       refuses to start and names the key; unset or empty, nothing; and a name that was never a
       switch is not refused. */
    {
        static const char *const set[] = { "4", "off", "on", "2" };
        char line[256];
        CHECK(ace_retired_env_count() == 3u && strcmp(ace_retired_env_name(0), "SR_GLYPHS") == 0 &&
                  strcmp(ace_retired_env_name(1), "SR_TEX_SCALE") == 0 &&
                  strcmp(ace_retired_env_name(2), "SR_SMART_2D") == 0 && ace_retired_env_name(3) == NULL,
              "the retired variables are SR_GLYPHS, SR_TEX_SCALE and SR_SMART_2D");
        CHECK(ace_retired_env_named("SR_TEX_SCALE", NULL, line, sizeof(line)) == 0 && line[0] == '\0' &&
                  ace_retired_env_named("SR_TEX_SCALE", "", line, sizeof(line)) == 0 &&
                  ace_retired_env_named("SR_SMART_2D", NULL, line, sizeof(line)) == 0 &&
                  ace_retired_env_named("SR_SMART_2D", "", line, sizeof(line)) == 0,
              "SR_TEX_SCALE and SR_SMART_2D unset or empty pass");
        for (size_t i = 0; i < sizeof(set) / sizeof(set[0]); i++) {
            char quoted[32];
            snprintf(quoted, sizeof(quoted), "'%s'", set[i]);
            CHECK(ace_retired_env_named("SR_TEX_SCALE", set[i], line, sizeof(line)) == 1 &&
                      strncmp(line, "SR_TEX_SCALE: retired", 21) == 0 && strstr(line, "texscale=2..6") != NULL &&
                      strstr(line, quoted) != NULL && strstr(line, "unset SR_TEX_SCALE") != NULL,
                  "SR_TEX_SCALE=%s refuses the run and names the texscale key: '%s'", set[i], line);
            CHECK(ace_retired_env_named("SR_SMART_2D", set[i], line, sizeof(line)) == 1 &&
                      strncmp(line, "SR_SMART_2D: retired", 20) == 0 && strstr(line, "smart2d=on") != NULL &&
                      strstr(line, quoted) != NULL && strstr(line, "unset SR_SMART_2D") != NULL,
                  "SR_SMART_2D=%s refuses the run and names the smart2d key: '%s'", set[i], line);
        }
        CHECK(ace_retired_env_named("SR_TEX_SCALE_BUDGET_MB", "512", line, sizeof(line)) == 0 && line[0] == '\0' &&
                  ace_retired_env_named("SR_TEX_REPLACE", "x", line, sizeof(line)) == 0 &&
                  ace_retired_env_named(NULL, "x", line, sizeof(line)) == 0,
              "a variable that is still read is not retired");
        CHECK(ace_retired_env_named("SR_GLYPHS", "on", line, sizeof(line)) == 1 &&
                  strcmp(line, "SR_GLYPHS: retired, and set to 'on'; sharp game text is the launch line's "
                               "glyphs=on key (SR_ACE=v1;...;glyphs=on, contract section 10.13); unset SR_GLYPHS") == 0,
              "SR_GLYPHS keeps its line: '%s'", line);
    }
    /* Every key but tier is required, whatever its place: leaving out any one of them refuses
       the line, leaving out tier does not (src/rt/ace.c names the required keys one by one). */
    {
        static const char *const fields[] = { "tier=ace", "af=16", "text=on", "readout=off",
                                              "notice=on", "wide=off", "smooth=off",
                                              "sas=off", "tess=off", "twin=off" };
        enum { FIELDS = (int)(sizeof(fields) / sizeof(fields[0])) };
        for (int skip = 0; skip < FIELDS; skip++) {
            char spec[ACE_SPEC_MAX] = "v1";
            for (int i = 0; i < FIELDS; i++) {
                if (i == skip) continue;
                strncat(spec, ";", sizeof(spec) - strlen(spec) - 1u);
                strncat(spec, fields[i], sizeof(spec) - strlen(spec) - 1u);
            }
            int ok = ace_parse(spec, &c, why, sizeof(why));
            if (skip == 0) {
                CHECK(ok == 1 && c.on && c.tier == ACE_TIER_ENHANCED,
                      "a line without tier parses as Enhanced (%s)", why);
            } else {
                CHECK(ok == 0 && strcmp(why, "missing key") == 0,
                      "a line without %s is refused as a missing key ('%s')", fields[skip], why);
            }
        }
    }

    static const struct { const char *spec; const char *why; } refused[] = {
        { NULL, "unset" },
        { "", "empty field" },
        { "on", "unknown version" },
        { "v2;af=16;text=on;readout=off;notice=on;wide=off;smooth=off", "unknown version" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;boost=on", "unknown key" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;af=8", "duplicate key" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=off", "missing key" },
        { "v1;af=3;text=on;readout=off;notice=on;wide=off;smooth=off", "bad value" },
        { "v1;af=16;text=yes;readout=off;notice=on;wide=off;smooth=off", "bad value" },
        { "v1;af=16;text=On;readout=off;notice=on;wide=off;smooth=off", "bad value" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;", "empty field" },
        { "v1;;af=16;text=on;readout=off;notice=on;wide=off;smooth=off", "empty field" },
        { "v1;af;text=on;readout=off;notice=on;wide=off;smooth=off", "field is not key=value" },
        { "v1;af=;text=on;readout=off;notice=on;wide=off;smooth=off", "field is not key=value" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=Fill;smooth=off;sas=off;tess=off;twin=off", "bad value" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=stretch;smooth=off;sas=off;tess=off;twin=off", "bad value" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=match;smooth=x2", "duplicate key" },
        { "v1;tier=boost;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off", "bad value" },
        { "v1;tier=ace;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off;tier=ace",
          "duplicate key" },
        { "v1;tier=ace;af=16;text=on;readout=off;notice=on;smooth=off;sas=off;tess=off;twin=off", "missing key" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;" ACE_TEST_X40
          ACE_TEST_X40 ACE_TEST_X40 ACE_TEST_X40 ACE_TEST_X40 ACE_TEST_X40 ACE_TEST_X40 ACE_TEST_X40,
          "line too long" },
        /* sas (#2054): required like every key, off or sinc, and nothing else. */
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off", "missing key" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=on", "bad value" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=Sinc", "bad value" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=linear", "bad value" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;sas=sinc", "duplicate key" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=", "field is not key=value" },
        /* tess (#2053): required like every key, off or the factor 2, 3 or 4, and nothing else. */
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off", "missing key" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=1", "bad value" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=5", "bad value" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=on", "bad value" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=22", "bad value" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=-2", "bad value" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;tess=2", "duplicate key" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=", "field is not key=value" },
        /* twin (#2050): required like every key, on or off, and nothing else. */
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off", "missing key" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=maybe", "bad value" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=On", "bad value" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=native", "bad value" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off;twin=on",
          "duplicate key" },
        { "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=",
          "field is not key=value" },
    };
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        memset(&c, 0x5A, sizeof(c));
        int ok = ace_parse(refused[i].spec, &c, why, sizeof(why));
        CHECK(ok == 0, "refused[%zu] parsed", i);
        CHECK(c.on == 0 && c.af == 0 && c.text == 0 && c.notice == 0, "refused[%zu] left fields set", i);
        CHECK(strcmp(why, refused[i].why) == 0, "refused[%zu]: reason '%s', expected '%s'", i, why,
              refused[i].why);
    }

    /* format and parse agree */
    char line[ACE_SPEC_MAX];
    AceConfig a = { 1, 4, 0, 1, 0, 0, 0, ACE_TIER_ENHANCED, ACE_SAS_OFF, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 }, b;
    CHECK(ace_format(&a, line, sizeof(line)) && ace_parse(line, &b, NULL, 0) &&
          memcmp(&a, &b, sizeof(a)) == 0, "format round trip (%s)", line);
    CHECK(ace_format(&a, line, 8) == 0 && line[0] == '\0', "format refuses a short buffer");
    a.tier = ACE_TIER_ACE;
    CHECK(ace_format(&a, line, sizeof(line)) && strncmp(line, "v1;tier=ace;", 12) == 0 &&
          ace_parse(line, &b, NULL, 0) && memcmp(&a, &b, sizeof(a)) == 0,
          "an Ace line round trips (%s)", line);
    a.tier = ACE_TIER_ENHANCED;
    a.sas = ACE_SAS_SINC;
    CHECK(ace_format(&a, line, sizeof(line)) &&
          strcmp(line, "v1;tier=enhanced;af=4;text=off;readout=on;notice=off;wide=off;smooth=off;"
                       "sas=sinc;tess=off;twin=off") == 0 &&
          ace_parse(line, &b, NULL, 0) && b.sas == ACE_SAS_SINC && memcmp(&a, &b, sizeof(a)) == 0,
          "sas=sinc round trip (%s)", line);
    CHECK(ace_parse("v1;sas=sinc;tess=off;twin=off;af=0;text=off;readout=off;notice=off;wide=off;smooth=off", &b, why,
                    sizeof(why)) == 1 && b.on && b.sas == ACE_SAS_SINC && b.af == 0,
          "sas=sinc alone is a valid line (%s)", why);
    /* tess=2..4 (#2053): each factor round trips, and a line carrying it is canonical. */
    a.sas = ACE_SAS_OFF;
    for (int f = 2; f <= 4; f++) {
        char want[ACE_SPEC_MAX];
        a.tess = f;
        snprintf(want, sizeof(want), "v1;tier=enhanced;af=4;text=off;readout=on;notice=off;wide=off;"
                                     "smooth=off;sas=off;tess=%d;twin=off", f);
        CHECK(ace_format(&a, line, sizeof(line)) && strcmp(line, want) == 0 &&
              ace_parse(line, &b, NULL, 0) && b.tess == f && memcmp(&a, &b, sizeof(a)) == 0,
              "tess=%d round trip (%s)", f, line);
    }
    a.tess = 0;
    /* twin=on (#2050) is the line's last key, and formats and parses back. */
    a.twin = 1;
    CHECK(ace_format(&a, line, sizeof(line)) &&
          strcmp(line, "v1;tier=enhanced;af=4;text=off;readout=on;notice=off;wide=off;smooth=off;"
                       "sas=off;tess=off;twin=on") == 0 &&
          ace_parse(line, &b, NULL, 0) && b.twin == 1 && memcmp(&a, &b, sizeof(a)) == 0,
          "twin=on round trip (%s)", line);
    CHECK(ace_parse("v1;twin=on;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;"
                    "tess=off",
                    &b, why, sizeof(why)) == 1 && b.on && b.twin == 1 && b.af == 0,
          "twin=on alone is a valid line (%s)", why);
    /* The longest line ace_format writes fits in ACE_SPEC_MAX, the buffer the flight
     * recorder keeps it in; the parser refuses a line of ACE_SPEC_MAX characters for its
     * length and reads one of ACE_SPEC_MAX - 1 (the bundle schema's maxLength) on. */
    /* The longest line comes from the parser's key table (each key at its longest value), so a
     * part that adds a key moves it without an edit here. The config below gives each field its
     * longest word; a field it leaves out is 0, whose word ("off") a new key's table row names
     * unless it has a longer one, and then the two lengths differ here. (The parser refuses
     * smooth=match in a build without it, so the config is not parsed from the line.) */
    {
        const AceConfig l = { .on = 1, .af = 16, .wide = ACE_WIDE_FILL,
                              .wide_shape = ACE_WIDE_SHAPE_21_9,
                              .smooth = ACE_SMOOTH_MATCH, .tier = ACE_TIER_ENHANCED,
                              .sas = ACE_SAS_SINC, .cull = 1, .stick = ACE_STICK_COUNTS_MAX,
                              .load = 1, .depth = 32, .ssaa = 4, .peak = 1, .glyphs = 1, .mips = 1,
                              .texpack = 1, .pad = 1, .shadow = ACE_SHADOW_SOFT,
                              .texscale = ACE_TEXSCALE_MAX, .smart2d = 1, .lines = 1, .light = 1,
                              .files = 1, .captions = 1 };
        char longest[512];
        const size_t longest_len = ace_longest_line(longest, sizeof(longest));
        char edge[ACE_SPEC_MAX + 1];
        CHECK(longest_len > 0 && ace_format(&l, line, sizeof(line)) &&
              strlen(line) == longest_len,
              "ace_format writes the key table's longest line at its length (%s; %s, %zu)", line,
              longest, longest_len);
        CHECK(longest_len < ACE_SPEC_MAX, "the longest line (%zu characters) fits in ACE_SPEC_MAX",
              longest_len);
        CHECK(ace_format(&l, line, longest_len) == 0,
              "a buffer one short of the longest line is refused");
        CHECK(longest_len + 5 < ACE_SPEC_MAX, "a later key still has room after the longest line");
        if (longest_len + 5 >= ACE_SPEC_MAX) return;
        memset(edge, 'a', sizeof(edge));
        memcpy(edge, longest, longest_len);
        memcpy(edge + longest_len, ";s2d=", 5);
        edge[ACE_SPEC_MAX] = '\0';
        why[0] = '\0';
        CHECK(ace_parse(edge, &b, why, sizeof(why)) == 0 && strcmp(why, "line too long") == 0,
              "a line of ACE_SPEC_MAX characters is refused for its length (%s)", why);
        edge[ACE_SPEC_MAX - 1] = '\0';
        why[0] = '\0';
        CHECK(ace_parse(edge, &b, why, sizeof(why)) == 0 && strcmp(why, "line too long") != 0,
              "a line of ACE_SPEC_MAX - 1 characters passes the length check (%s)", why);
    }
    a.on = 0;
    CHECK(ace_format(&a, line, sizeof(line)) && strcmp(line, "off") == 0, "off formats as off");

    /* The longest line the key table formats fits ACE_SPEC_MAX, the size of SR_ACE's value and of the
       flight recorder's copy (flight_recorder.c s_flight_ace): each key at its longest value, in an
       Ace line, which every key may carry, among the values this build accepts. A new key adds its
       values here. */
    {
        AceConfig w;
        char big[512];
        memset(&w, 0, sizeof(w));
        w.on = 1;
        w.tier = ACE_TIER_ACE;
#define ACE_WIDEST(field, ...)                                                                          \
        do {                                                                                            \
            static const int vals[] = { __VA_ARGS__ };                                                  \
            int best = vals[0];                                                                         \
            size_t best_len = 0;                                                                        \
            for (size_t k = 0; k < sizeof(vals) / sizeof(vals[0]); k++) {                               \
                w.field = vals[k];                                                                      \
                AceConfig rt;   /* only values this build parses (smooth=match is off in some) */       \
                if (ace_format(&w, big, sizeof(big)) && strlen(big) > best_len &&                       \
                    ace_parse(big, &rt, why, sizeof(why)) == 1) {                                       \
                    best_len = strlen(big);                                                             \
                    best = vals[k];                                                                     \
                }                                                                                       \
            }                                                                                           \
            w.field = best;                                                                             \
        } while (0)
        ACE_WIDEST(af, 0, 2, 4, 8, 16);
        ACE_WIDEST(text, 0, 1);
        ACE_WIDEST(readout, 0, 1);
        ACE_WIDEST(notice, 0, 1);
        ACE_WIDEST(wide, ACE_WIDE_OFF, ACE_WIDE_FILL);
        ACE_WIDEST(wide_shape, ACE_WIDE_SHAPE_ADAPTIVE, ACE_WIDE_SHAPE_16_9,
                   ACE_WIDE_SHAPE_21_9, ACE_WIDE_SHAPE_32_9);
        ACE_WIDEST(smooth, ACE_SMOOTH_OFF, ACE_SMOOTH_MATCH, ACE_SMOOTH_X2);
        ACE_WIDEST(sas, ACE_SAS_OFF, ACE_SAS_SINC);
        ACE_WIDEST(tess, 0, 2, 3, 4);
        ACE_WIDEST(stick, 0, 1, ACE_STICK_COUNTS_MAX);
        ACE_WIDEST(load, 0, 1);
        ACE_WIDEST(depth, 0, 32);
        ACE_WIDEST(ssaa, 0, 2, 4);
        ACE_WIDEST(peak, 0, 1);
        ACE_WIDEST(glyphs, 0, 1);
        ACE_WIDEST(cull, 0, 1);
        ACE_WIDEST(mips, 0, 1);
        ACE_WIDEST(texpack, 0, 1);
        ACE_WIDEST(texscale, 0, 2, 3, 4, 5, 6);
        ACE_WIDEST(smart2d, 0, 1);
        ACE_WIDEST(lines, 0, 1);
        ACE_WIDEST(light, 0, 1);
        ACE_WIDEST(files, 0, 1);
        ACE_WIDEST(captions, 0, 1);
#undef ACE_WIDEST
        AceConfig back;
        const int formatted = ace_format(&w, big, sizeof(big));
        CHECK(formatted && strlen(big) < ACE_SPEC_MAX && ace_parse(big, &back, why, sizeof(why)) == 1 &&
                  memcmp(&w, &back, sizeof(w)) == 0,
              "the longest line (%zu characters: %s) fits ACE_SPEC_MAX %u and parses back (%s)",
              formatted ? strlen(big) : (size_t)0, big, (unsigned)ACE_SPEC_MAX, why);
    }
    /* Picture shape (#4966): wideshape=adaptive|16:9|21:9|32:9, strict refusal on unknown values. */
    {
        AceConfig sc;
        char sline[ACE_SPEC_MAX], swhy[64];
        const char *base = "v1;tier=enhanced;af=16;text=on;readout=off;notice=on;wide=fill;"
                           "smooth=off;sas=off;tess=off;twin=off";
        CHECK(ace_parse(base, &sc, swhy, sizeof(swhy)) == 1 &&
              sc.wide_shape == ACE_WIDE_SHAPE_ADAPTIVE,
              "missing wideshape reads as Adaptive");
        CHECK(ace_format(&sc, sline, sizeof(sline)) && strcmp(sline, base) == 0,
              "Adaptive wideshape keeps default launch line byte-identical");
        static const struct { const char *word; int val; } shapes[] = {
            { "adaptive", ACE_WIDE_SHAPE_ADAPTIVE },
            { "16:9", ACE_WIDE_SHAPE_16_9 },
            { "21:9", ACE_WIDE_SHAPE_21_9 },
            { "32:9", ACE_WIDE_SHAPE_32_9 }
        };
        for (size_t i = 0; i < sizeof(shapes) / sizeof(shapes[0]); i++) {
            char spec[ACE_SPEC_MAX];
            int n = snprintf(spec, sizeof(spec), "%s;wideshape=%s", base, shapes[i].word);
            CHECK(n > 0 && (size_t)n < sizeof(spec) &&
                  ace_parse(spec, &sc, swhy, sizeof(swhy)) == 1 &&
                  sc.wide_shape == shapes[i].val,
                  "wideshape=%s parses to %d (%s)", shapes[i].word, shapes[i].val, swhy);
            CHECK(ace_format(&sc, sline, sizeof(sline)) == 1, "wideshape formats");
            if (shapes[i].val == ACE_WIDE_SHAPE_ADAPTIVE) {
                CHECK(strstr(sline, "wideshape=") == NULL, "Adaptive omits wideshape on format");
            } else {
                CHECK(strstr(sline, shapes[i].word) != NULL, "fixed wideshape formats its word");
            }
        }
        char bad[ACE_SPEC_MAX];
        int bn = snprintf(bad, sizeof(bad), "%s;wideshape=4:3", base);
        CHECK(bn > 0 && (size_t)bn < sizeof(bad) &&
              ace_parse(bad, &sc, swhy, sizeof(swhy)) == 0 && strcmp(swhy, "bad value") == 0,
              "unknown wideshape=4:3 is refused (%s)", swhy);
    }
}

/* ---- the run's switch and its silence ------------------------------------------------------- */

/* One declared load wait, as generated code names it to nk_ace_load_skip_wait(). */
static int load_fast(void) { return nk_ace_load_fast("SYNTH_LOAD_WAIT", 0x08804010u); }
static int s_hook_ran;
static void test_finish_hook(void) {
    s_hook_ran++;
    ace_set_cull_untracked(3);
    ace_feature_unavailable(ACE_FEATURE_CULL, "partial: finish");
}

/* The "ACE_MODE: on (...)" line alone names every part the run asked for, the optional keys with the
 * values of the canonical line (#3667); a line without them reads as it always did. */
static const char *s_stamp_spec;
static void stamp_run(void) { (void)ace_init_spec(s_stamp_spec, NULL); }

static void cell_primary_stamp_names_optional_keys(void) {
    static char out[8192], line[1024];
    s_stamp_spec = k_good;
    CHECK(capture_stderr(stamp_run, out, sizeof(out)) > 0 && find_line(out, "ACE_MODE: on (", line, sizeof(line)) &&
              strcmp(line, "ACE_MODE: on (tier=enhanced, af=16, text=on, readout=off, notice=on, wide=off, "
                           "smooth=off, sas=off, tess=off, twin=off)") == 0,
          "stamp: a line without optional keys keeps its words:\n%s", out);
    s_stamp_spec = "v1;tier=ace;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off;"
                   "pad=late;stick=64;mips=on";
    CHECK(capture_stderr(stamp_run, out, sizeof(out)) > 0 && find_line(out, "ACE_MODE: on (", line, sizeof(line)) &&
              strcmp(line, "ACE_MODE: on (tier=ace, af=16, text=on, readout=off, notice=on, wide=off, smooth=off, "
                           "sas=off, tess=off, twin=off, mips=on, stick=64, pad=late)") == 0,
          "stamp: the optional keys are on the line:\n%s", out);
    CHECK(strstr(out, "ACE_MODE: stick remap 64 (") && strstr(out, "ACE_MODE: pad late (") &&
              strstr(out, "ACE_MODE: mips on ("), "stamp: each part still has its own line:\n%s", out);
}

static void cell_switch(void) {
    AceCounters n;
    CHECK(ace_init_spec(NULL, NULL) == 0 && g_ace_on == 0, "unset is off");
    CHECK(ace_init_spec("off", NULL) == 0 && g_ace_on == 0, "off is off");
    CHECK(strcmp(ace_spec_text(), "off") == 0, "off run's line");
    /* A3's counter part: with Ace off the feed does nothing. */
    ace_note_target_draw(0x44000u);
    ace_note_display_vblank(1, 1);
    ace_note_display_masked();
    CHECK(ace_flip(0x44000u, 0x22000u, 1u, 1000u) == 0, "an off flip reports nothing");
    ace_counters(&n);
    CHECK(!n.draws && !n.flips && !n.new_frames && !n.windows,
          "off counters stay zero");
    char words[128];
    CHECK(ace_feature_words(words, sizeof(words)) == 0 && words[0] == '\0', "no words with Ace off");
    ace_feature_unavailable(ACE_FEATURE_AF, "test");
    CHECK(ace_effective()->af == 0 && ace_requested()->on == 0, "off ignores capability calls");

    CHECK(ace_init_spec("v1;af=16;text=on;readout=on;notice=on;wide=off;smooth=off;bad", NULL) == 0 &&
          g_ace_on == 0, "a refused line is off");
    CHECK(ace_init_spec(k_good, NULL) == 1 && g_ace_on == 1, "the canonical line is on");
    CHECK(strcmp(ace_spec_text(), k_good) == 0, "the run's line is canonical");
    CHECK(strcmp(ace_tier_name(), "Enhanced") == 0, "an Enhanced run is called Enhanced");
    CHECK(ace_init_spec("v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;"
                        "tess=off;twin=off;tier=ace", NULL) == 1 &&
          strcmp(ace_tier_name(), "Ace") == 0 &&
          strcmp(ace_spec_text(),
                 "v1;tier=ace;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off") == 0,
          "an Ace run is called Ace, and its line is canonical");
    {
        /* The longest line the key table allows, every key at its longest value, parses and fits
           ACE_SPEC_MAX (and so the flight recorder's ace field): a key added without room, or
           without a longest value, fails here. */
        char longest[2 * ACE_SPEC_MAX], lspec[ACE_SPEC_MAX], lwhy[64];
        AceConfig lc;
        const size_t n = ace_longest_line(longest, sizeof(longest));
        CHECK(n > 0u && n == strlen(longest), "the longest line is computed from every key (%s)", longest);
        CHECK(n < (size_t)ACE_SPEC_MAX, "the longest line (%u characters) fits ACE_SPEC_MAX (%d)",
              (unsigned)n, ACE_SPEC_MAX);
        const char *match = strstr(longest, ";smooth=match");
        CHECK(match != NULL, "the longest line carries smooth=match (%s)", longest);
        if (match && n < (size_t)ACE_SPEC_MAX) {
            snprintf(lspec, sizeof(lspec), "%.*s;smooth=%s%s", (int)(match - longest), longest,
                     ACE_HAS_SMOOTH_MATCH ? "match" : "off", match + strlen(";smooth=match"));
            /* and with tier=ace, which the Ace-only keys (stick, load, cull) need. */
            char *tier = strstr(lspec, ";tier=enhanced");
            CHECK(tier != NULL, "the longest line carries tier=enhanced (%s)", lspec);
            if (tier) {
                memmove(tier + strlen(";tier=ace"), tier + strlen(";tier=enhanced"),
                        strlen(tier + strlen(";tier=enhanced")) + 1u);
                memcpy(tier + strlen(";tier="), "ace", 3u);
            }
            CHECK(ace_parse(lspec, &lc, lwhy, sizeof(lwhy)) == 1 && lc.on,
                  "each key's longest value is one the parser takes (%s: %s)", lspec, lwhy);
            /* Every part on: each key of that line takes the first of these values the parser
               accepts in its place, so a new part is turned on with no edit here, and the run's
               words must fit ACE_WORDS_MAX. */
            static const char *const k_on[] = {"on", "fill", "x2", "sinc", "16", "4", "ace"};
            char every[ACE_SPEC_MAX], trial[ACE_SPEC_MAX];
            snprintf(every, sizeof(every), "%s", lspec);
            for (char *key = strchr(every, ';'); key != NULL; key = strchr(key + 1, ';')) {
                char *eq = strchr(key, '=');
                if (eq == NULL) break;
                const char *rest = strchr(eq, ';');
                for (size_t v = 0; v < sizeof(k_on) / sizeof(k_on[0]); v++) {
                    snprintf(trial, sizeof(trial), "%.*s%s%s", (int)(eq + 1 - every), every, k_on[v],
                             rest ? rest : "");
                    if (ace_parse(trial, &lc, NULL, 0) == 1) {
                        snprintf(every, sizeof(every), "%s", trial);
                        break;
                    }
                }
            }
            char all[1024], fit[ACE_WORDS_MAX];
            CHECK(ace_init_spec(every, NULL) == 1 && ace_requested()->mips && ace_requested()->cull,
                  "every part on is a valid line (%s)", every);
            const size_t n_all = ace_feature_words(all, sizeof(all));
            CHECK(n_all > 0 && ace_feature_words(fit, sizeof(fit)) == n_all && strcmp(fit, all) == 0,
                  "every part's words fit ACE_WORDS_MAX (%zu bytes: '%s')", n_all + 1u, all);
        }
    }
    CHECK(ace_init_spec(k_good, NULL) == 1 && strcmp(ace_tier_name(), "Enhanced") == 0,
          "the next Enhanced run is called Enhanced again");
    CHECK(ace_feature_words(words, sizeof(words)) > 0 &&
          strcmp(words, "16x filtering \xC2\xB7 crisp keyboard") == 0, "feature words: '%s'", words);
    ace_set_af_effective(8, NULL);
    CHECK(ace_effective()->af == 8 && ace_requested()->af == 16, "the device clamps filtering");
    ace_feature_unavailable(ACE_FEATURE_TEXT, "no window");
    ace_feature_unavailable(ACE_FEATURE_TEXT, "named once");
    CHECK(ace_effective()->text == 0 && ace_effective()->notice == 1, "one feature off, the rest on");
    ace_set_af_effective(0, "no samplerAnisotropy");
    CHECK(ace_effective()->af == 0, "no anisotropy turns filtering off");
    ace_set_readout(1);
    CHECK(ace_effective()->readout == 1, "the pause menu turns the readout on");
    ace_set_readout(0);
    CHECK(ace_effective()->readout == 0, "and off");
    ace_feature_unavailable(ACE_FEATURE_READOUT, "no window");
    ace_set_readout(1);
    CHECK(ace_effective()->readout == 0, "a readout this host cannot draw stays off");

    /* wide=fill (#1881): part of this build, named in the words and the stamp's line; off with
       its feature (the presenter turns it off while smooth motion is on, gui.c). */
    CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=fill;smooth=off;sas=off;tess=off;twin=off", NULL) == 1 &&
          ace_effective()->wide == ACE_WIDE_FILL, "wide=fill turns Ace on with Fill");
    CHECK(strcmp(ace_spec_text(), "v1;tier=enhanced;af=0;text=off;readout=off;notice=off;wide=fill;"
                                  "smooth=off;sas=off;tess=off;twin=off") == 0,
          "the Fill run's line keeps wide=fill: '%s'", ace_spec_text());
    CHECK(ace_feature_words(words, sizeof(words)) > 0 && strcmp(words, "ultrawide") == 0,
          "wide feature words: '%s'", words);
    ace_feature_unavailable(ACE_FEATURE_WIDE, "test");
    CHECK(ace_effective()->wide == ACE_WIDE_OFF && ace_requested()->wide == ACE_WIDE_FILL,
          "an unavailable Fill is off for the run");

    /* sas=sinc: named in the words, the stamp's line and the report; off with its feature. */
    CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=sinc;tess=off;twin=off", NULL) == 1 &&
          ace_effective()->sas == ACE_SAS_SINC, "sas=sinc turns Ace on");
    CHECK(ace_feature_words(words, sizeof(words)) > 0 && strcmp(words, "clean pitched sound") == 0,
          "sas feature words: '%s'", words);
    char json[ACE_REPORT_MAX];
    CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"sas\": \"sinc\"") != NULL,
          "the report names sas=sinc:\n%s", json);
    ace_feature_unavailable(ACE_FEATURE_SAS, "test");
    CHECK(ace_effective()->sas == ACE_SAS_OFF && ace_requested()->sas == ACE_SAS_SINC,
          "an unavailable sas is off for the run");
    CHECK(ace_init_spec(k_good, NULL) == 1 && ace_effective()->sas == ACE_SAS_OFF, "sas=off is off");
    /* cull: the report counts the matrices the hook left alone once its table was full, and a run with
     * any is partial (cull unavailable), never a complete one (contract 11.3.6). */
    CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=fill;smooth=off;sas=off;tess=off;twin=off;tier=ace;"
                        "cull=on", NULL) == 1 && ace_effective()->cull == 1, "cull=on with tier=ace turns cull on");
    ace_set_cull_untracked(7);
    CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"cull\": true") != NULL &&
          strstr(json, "\"cull_untracked\": 7") != NULL, "the report counts untracked matrices:\n%s", json);
    ace_feature_unavailable(ACE_FEATURE_CULL, "partial: test");
    CHECK(ace_effective()->cull == 0 && ace_requested()->cull == 1 &&
          ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"cull\": false") != NULL &&
          strstr(json, "partial: test") != NULL, "a partial cull run is reported unavailable:\n%s", json);
    /* The partial reason the player passes reaches the report whole (#2302). */
    CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=fill;smooth=off;sas=off;tess=off;twin=off;tier=ace;"
                        "cull=on", NULL) == 1, "cull=on again");
    ace_set_cull_untracked(1);
    ace_feature_unavailable(ACE_FEATURE_CULL, ACE_CULL_PARTIAL_REASON);
    CHECK(ace_report_json(json, sizeof(json)) > 0 &&
              strstr(json, "later matrices were left alone\"") != NULL,
          "the partial cull reason reaches the report whole:\n%s", json);
    /* texpack: named in the words and the report; a refused pack is unavailable, never quietly on. */
    CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;"
                        "texpack=on", NULL) == 1 && ace_effective()->texpack == 1, "texpack=on turns texpack on");
    CHECK(ace_feature_words(words, sizeof(words)) > 0 && strcmp(words, "texture pack") == 0,
          "texpack feature words: '%s'", words);
    CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"texpack\": true") != NULL,
          "the report names texpack:\n%s", json);
    ace_feature_unavailable(ACE_FEATURE_TEXPACK, "the texture pack was refused");
    CHECK(ace_effective()->texpack == 0 && ace_requested()->texpack == 1 &&
          ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"texpack\": false") != NULL &&
          strstr(json, "the texture pack was refused") != NULL,
          "a refused pack is reported unavailable:\n%s", json);
    CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off",
                        NULL) == 1 &&
          ace_report_json(json, sizeof(json)) > 0 && strstr(json, "texpack") == NULL,
          "a run without texpack does not name it:\n%s", json);
    /* texscale and smart2d (contract 11.3.3): named in the words and the report with what the run got;
     * a request the renderer refuses is unavailable, never quietly on; and one no renderer confirmed
     * is reported at exit as a part that did not run. */
    CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;"
                        "texscale=4;smart2d=on", NULL) == 1 && ace_effective()->texscale == 4 &&
              ace_effective()->smart2d == 1 && ace_requested()->texscale == 4 && ace_requested()->smart2d == 1,
          "texscale=4;smart2d=on turns both on at the line's values");
    CHECK(strcmp(ace_spec_text(), "v1;tier=enhanced;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;"
                                  "sas=off;tess=off;twin=off;texscale=4;smart2d=on") == 0,
          "the run's canonical line carries both keys: '%s'", ace_spec_text());
    CHECK(ace_feature_words(words, sizeof(words)) > 0 &&
              strcmp(words, "4x texture scaling \xC2\xB7 smart 2D filter") == 0,
          "texscale and smart2d feature words: '%s'", words);
    CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"texscale\": 4,") != NULL &&
              strstr(json, "\"smart2d\": true") != NULL, "the report names texscale and smart2d:\n%s", json);
    ace_feature_unavailable(ACE_FEATURE_TEXSCALE, "SR_TEX_SCALE_BUDGET_MB takes 1 to 8192");
    CHECK(ace_effective()->texscale == 0 && ace_requested()->texscale == 4 && ace_effective()->smart2d == 1 &&
              ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"texscale\": 0,") != NULL &&
              strstr(json, "\"smart2d\": true") != NULL &&
              strstr(json, "\"texscale\": \"SR_TEX_SCALE_BUDGET_MB takes 1 to 8192\"") != NULL,
          "a refused texscale is reported unavailable and leaves smart2d as it was:\n%s", json);
    CHECK(ace_feature_words(words, sizeof(words)) > 0 && strcmp(words, "smart 2D filter") == 0,
          "an unavailable texscale leaves the words: '%s'", words);
    ace_feature_unavailable(ACE_FEATURE_SMART2D, "test");
    CHECK(ace_effective()->smart2d == 0 && ace_requested()->smart2d == 1 &&
              ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"smart2d\": false") != NULL,
          "an unavailable smart2d is off for the run:\n%s", json);
    CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;"
                        "texscale=2;smart2d=on", "") == 1, "texscale=2;smart2d=on again");
    ace_confirm(ACE_FEATURE_TEXSCALE);
    ace_finish();   /* texscale ran; smart2d was never confirmed: no renderer took it */
    CHECK(ace_effective()->texscale == 2 && ace_effective()->smart2d == 0 &&
              ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"texscale\": 2,") != NULL &&
              strstr(json, "\"smart2d\": false") != NULL &&
              strstr(json, "did not run: only the Vulkan renderer has the smart 2D filter") != NULL &&
              strstr(json, "only the Vulkan renderer scales textures") == NULL,
          "a confirmed texscale stays on and an unconfirmed smart2d is reported as not run:\n%s", json);
    CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;"
                        "texscale=3", "") == 1, "texscale=3 alone");
    ace_finish();
    CHECK(ace_effective()->texscale == 0 && ace_report_json(json, sizeof(json)) > 0 &&
              strstr(json, "did not run: only the Vulkan renderer scales textures") != NULL &&
              strstr(json, "smart2d") == NULL,
          "an unconfirmed texscale is reported as not run, and smart2d is not named:\n%s", json);
    CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off",
                        NULL) == 1 &&
          ace_report_json(json, sizeof(json)) > 0 && strstr(json, "texscale") == NULL &&
          strstr(json, "smart2d") == NULL && ace_effective()->texscale == 0 && ace_effective()->smart2d == 0,
          "a run without the keys names neither:\n%s", json);
    CHECK(ace_init_spec("off", NULL) == 0 && ace_effective()->texscale == 0 && ace_effective()->smart2d == 0 &&
              ace_requested()->texscale == 0 && ace_requested()->smart2d == 0,
          "an authentic run has both off");
    /* The finish hook runs before the report, so a table that fills after the last present still reads
     * partial (the exit-at-VBLANK path never goes through the presenter again). "Runs first" is
     * testable because only a feature's first unavailable reason is kept: a hook run after the
     * never-ran settle would find cull already marked, and "partial: finish" would be missing. */
    CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=fill;smooth=off;sas=off;tess=off;twin=off;tier=ace;"
                        "cull=on", NULL) == 1 && ace_effective()->cull == 1, "cull=on again for the finish hook");
    s_hook_ran = 0;
    ace_set_finish_hook(test_finish_hook);
    ace_finish();
    CHECK(s_hook_ran >= 1 && ace_effective()->cull == 0 &&
          ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"cull_untracked\": 3") != NULL &&
          strstr(json, "partial: finish") != NULL, "ace_finish runs the hook first:\n%s", json);
    ace_set_finish_hook(NULL);

    /* depth=32 (contract 10.20): the stamp's line and the report carry it; a device without the
       format (ge_gpu.c) makes it unavailable, and the report says 16. */
    CHECK(ace_init_spec(k_good, NULL) == 1 && ace_effective()->depth == 0 &&
          ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"depth\"") == NULL,
          "a run without depth reports none:\n%s", json);
    CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;depth=32",
                        NULL) == 1 && ace_effective()->depth == 32, "depth=32 in an Enhanced line turns it on");
    CHECK(strcmp(ace_spec_text(), "v1;tier=enhanced;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;"
                                  "sas=off;tess=off;twin=off;depth=32") == 0,
          "the stamp's line carries depth=32: '%s'", ace_spec_text());
    CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"depth\": 32") != NULL,
          "the report carries depth 32:\n%s", json);
    CHECK(ace_feature_words(json, sizeof(json)) > 0 && strstr(json, "32-bit depth") != NULL,
          "the badge words name 32-bit depth: '%s'", json);
    ace_feature_unavailable(ACE_FEATURE_DEPTH, "no D32: test");
    CHECK(ace_effective()->depth == 0 && ace_requested()->depth == 32 &&
          ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"depth\": 16") != NULL &&
          strstr(json, "no D32: test") != NULL, "a device without D32 reports depth 16:\n%s", json);

    /* ssaa (contract 10.21): the stamp's line, the report and the words carry it; the renderer's size
       check (ge_gpu.c) can lower it, which the report records with the request, or make it
       unavailable, which reports 1. */
    CHECK(ace_init_spec(k_good, NULL) == 1 && ace_effective()->ssaa == 0 &&
          ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"ssaa\"") == NULL,
          "a run without ssaa reports none:\n%s", json);
    CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;ssaa=4",
                        NULL) == 1 && ace_effective()->ssaa == 4, "ssaa=4 in an Enhanced line turns it on");
    CHECK(strcmp(ace_spec_text(), "v1;tier=enhanced;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;"
                                  "sas=off;tess=off;twin=off;ssaa=4") == 0,
          "the stamp's line carries ssaa=4: '%s'", ace_spec_text());
    CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"ssaa\": 4") != NULL &&
          strstr(json, "ssaa_requested") == NULL, "the report carries ssaa 4:\n%s", json);
    CHECK(ace_feature_words(json, sizeof(json)) > 0 && strstr(json, "4x supersampling") != NULL,
          "the badge words name 4x supersampling: '%s'", json);
    ace_set_ssaa_effective(4, "");
    CHECK(ace_effective()->ssaa == 4, "the full factor leaves it as asked");
    ace_set_ssaa_effective(2, "too big: test");
    CHECK(ace_effective()->ssaa == 2 && ace_requested()->ssaa == 4 &&
          ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"ssaa\": 2") != NULL &&
          strstr(json, "\"ssaa_requested\": 4") != NULL, "a lowered factor reports 2 of 4:\n%s", json);
    CHECK(ace_feature_words(json, sizeof(json)) > 0 && strstr(json, "2x supersampling") != NULL,
          "the badge words follow the lowered factor: '%s'", json);
    ace_set_ssaa_effective(4, "");   /* a lower render scale has room again (#3391) */
    CHECK(ace_effective()->ssaa == 4 && ace_report_json(json, sizeof(json)) > 0 &&
          strstr(json, "\"ssaa\": 4") != NULL && strstr(json, "ssaa_requested") == NULL &&
          strstr(json, "too big: test") == NULL, "the full factor given again reports 4 as asked:\n%s", json);
    ace_set_ssaa_effective(1, "nothing fits: test");
    CHECK(ace_effective()->ssaa == 0 && ace_report_json(json, sizeof(json)) > 0 &&
          strstr(json, "\"ssaa\": 1") != NULL && strstr(json, "nothing fits: test") != NULL,
          "an unavailable ssaa reports 1 and why:\n%s", json);
    ace_set_ssaa_effective(4, "");
    CHECK(ace_effective()->ssaa == 0, "an unavailable ssaa stays off for the run");
    CHECK(ace_init_spec(k_good, NULL) == 1, "back to the plain line");
    ace_set_ssaa_effective(1, "not asked: test");
    CHECK(ace_effective()->ssaa == 0 && ace_report_json(json, sizeof(json)) > 0 &&
          strstr(json, "not asked: test") == NULL, "a run that did not ask is untouched:\n%s", json);

    /* glyphs=on (contract 10.13): the renderer confirms the part when it starts at a render scale of 2 to 4
       and names it unavailable otherwise; a run without the key says nothing of it. */
    CHECK(ace_init_spec(k_good, NULL) == 1 && ace_effective()->glyphs == 0 &&
          ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"glyphs\"") == NULL &&
          strstr(ace_spec_text(), "glyphs") == NULL, "a run without glyphs reports none:\n%s", json);
    CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;glyphs=on",
                        NULL) == 1 && ace_effective()->glyphs == 1, "glyphs=on in an Enhanced run turns it on");
    CHECK(strcmp(ace_spec_text(), "v1;tier=enhanced;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;"
                                  "sas=off;tess=off;twin=off;glyphs=on") == 0,
          "the stamp's line carries glyphs=on: '%s'", ace_spec_text());
    CHECK(ace_feature_words(words, sizeof(words)) > 0 && strcmp(words, "sharp game text") == 0,
          "glyphs feature words: '%s'", words);
    ace_confirm(ACE_FEATURE_GLYPHS);
    ace_finish();   /* the renderer started it: stays on */
    CHECK(ace_effective()->glyphs == 1 && ace_report_json(json, sizeof(json)) > 0 &&
          strstr(json, "\"glyphs\": true") != NULL && strstr(json, "\"unavailable\": {}") != NULL,
          "a confirmed glyphs run is on:\n%s", json);
    CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;glyphs=on",
                        NULL) == 1, "a second glyphs run");
    ace_feature_unavailable(ACE_FEATURE_GLYPHS, "render scale 1 leaves nothing to sharpen; it takes 2 to 4");
    CHECK(ace_effective()->glyphs == 0 && ace_requested()->glyphs == 1 && ace_report_json(json, sizeof(json)) > 0 &&
          strstr(json, "\"glyphs\": false") != NULL &&
          strstr(json, "\"glyphs\": \"render scale 1 leaves nothing to sharpen") != NULL,
          "glyphs at render scale 1 is reported unavailable:\n%s", json);
    CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;glyphs=on",
                        NULL) == 1, "a third glyphs run");
    ace_finish();   /* no renderer started it (the software GE) */
    CHECK(ace_effective()->glyphs == 0 && ace_report_json(json, sizeof(json)) > 0 &&
          strstr(json, "\"glyphs\": \"did not run: its renderer or presenter did not start\"") != NULL,
          "a glyphs run with no renderer reports it unavailable:\n%s", json);

    /* load=fast (contract 11.3.10): the switch nk_ace_load_skip_wait() asks at a declared wait that
       would block (src/rt/hle_display.c, tested in hle-thread-selftest). Off, and in an
       Enhanced or authentic run, it never skips; on, each call skips one wait, counted in the
       report, and a run that never reached a wait reports the part unavailable at exit. */
    CHECK(ace_init_spec("off", NULL) == 0 && load_fast() == 0, "an authentic run skips no wait");
    CHECK(ace_init_spec(k_good, NULL) == 1 && ace_effective()->load == 0 && load_fast() == 0 &&
          ace_load_waits_skipped() == 0, "an Enhanced run without load skips no wait");
    CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"load") == NULL,
          "a run without load reports none:\n%s", json);
    CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;tier=ace;"
                        "load=fast", NULL) == 1 && ace_effective()->load == 1, "load=fast with tier=ace turns load on");
    CHECK(strcmp(ace_spec_text(), "v1;tier=ace;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;"
                                  "sas=off;tess=off;twin=off;load=fast") == 0,
          "the stamp's line carries load=fast: '%s'", ace_spec_text());
    CHECK(ace_feature_words(words, sizeof(words)) > 0 && strcmp(words, "short loads") == 0,
          "load feature words: '%s'", words);
    CHECK(load_fast() == 1 && load_fast() == 1 && load_fast() == 1 &&
          ace_load_waits_skipped() == 3, "each call skips one wait and is counted");
    ace_online_room(1);
    CHECK(load_fast() == 0 && ace_load_waits_skipped() == 3u, "in an online room every load wait runs (#5841)");
    ace_online_room(0);
    CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"load\": true") != NULL &&
          strstr(json, "\"load_waits_skipped\": 3") != NULL, "the report counts skipped waits:\n%s", json);
    ace_finish();   /* reached: confirmed, stays on */
    CHECK(ace_effective()->load == 1 && ace_report_json(json, sizeof(json)) > 0 &&
          strstr(json, "\"unavailable\": {}") != NULL, "a load run that skipped waits is not unavailable:\n%s", json);
    ace_feature_unavailable(ACE_FEATURE_LOAD, "test");
    CHECK(ace_effective()->load == 0 && ace_requested()->load == 1 && load_fast() == 0 &&
          ace_load_waits_skipped() == 3, "an unavailable load skips no more waits");
    CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;tier=ace;"
                        "load=fast", NULL) == 1 && ace_load_waits_skipped() == 0, "a new run counts from 0");
    ace_finish();   /* never reached: no load part in this build, or no declared wait ran */
    CHECK(ace_effective()->load == 0 && ace_report_json(json, sizeof(json)) > 0 &&
          strstr(json, "\"load\": false") != NULL && strstr(json, "\"load_waits_skipped\": 0") != NULL &&
          strstr(json, "\"load\": \"did not run: this title's build declares no load part") != NULL,
          "a load run that reached no wait reports it unavailable:\n%s", json);

    /* The pacing guard (contract 11.3.10): nk_ace_load_update() marks where each logic update
       begins. A load tail skips waits in a few updates in a row and then none; a wait that paces
       updates is skipped in every one, and once that run reaches ACE_LOAD_PACING_UPDATES nothing
       more is skipped or counted for the rest of the run. */
    {
        const unsigned k = ACE_LOAD_PACING_UPDATES;
        CHECK(k >= 2u, "the threshold leaves room for a load tail");
        CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;"
                            "tier=ace;load=fast", NULL) == 1 && ace_load_skip_max_run() == 0 && !ace_load_paced(),
              "a new run starts with no run and the guard unfired");
        for (unsigned u = 0; u < 3u; u++) {
            nk_ace_load_update();
            CHECK(load_fast() == 1 && load_fast() == 1 && load_fast() == 1,
                  "load tail: update %u skips its three waits", u);
        }
        for (unsigned u = 0; u < 4u * k; u++) nk_ace_load_update();
        CHECK(ace_load_skip_max_run() == 3u && !ace_load_paced() && ace_load_waits_skipped() == 9u,
              "load tail: three updates with skips, then none: run %u, paced %d",
              ace_load_skip_max_run(), ace_load_paced());
        for (unsigned u = 0; u + 1u < k; u++) {
            nk_ace_load_update();
            CHECK(load_fast() == 1, "a run one short of the threshold skips its waits (update %u)", u);
        }
        nk_ace_load_update();
        nk_ace_load_update();
        CHECK(ace_load_skip_max_run() == k - 1u && !ace_load_paced(),
              "a run one update short of the threshold does not fire the guard: run %u", ace_load_skip_max_run());
        const unsigned long long before = ace_load_waits_skipped();
        for (unsigned u = 0; u < k; u++) {
            nk_ace_load_update();
            CHECK(load_fast() == 1, "pacing: update %u still skips before the run reaches the threshold", u);
        }
        CHECK(ace_load_paced() && ace_load_skip_max_run() == k && ace_load_waits_skipped() == before + k,
              "pacing: a skip in each of %u updates in a row fires the guard: run %u, paced %d",
              k, ace_load_skip_max_run(), ace_load_paced());
        for (unsigned u = 0; u < k; u++) {
            nk_ace_load_update();
            CHECK(load_fast() == 0, "after the guard fired the stock call runs (update %u)", u);
        }
        CHECK(ace_load_waits_skipped() == before + k && ace_load_skip_max_run() == k,
              "after the guard fired nothing more is skipped or counted");
        CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"load\": true") != NULL &&
              strstr(json, "\"load_paced\": true") != NULL,
              "the report says the guard fired:\n%s", json);
        char want[48];
        snprintf(want, sizeof(want), "\"load_skip_max_run\": %u,", k);
        CHECK(strstr(json, want) != NULL, "the report carries the longest run (%s):\n%s", want, json);
        CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;"
                            "tier=ace;load=fast", NULL) == 1 && !ace_load_paced() && ace_load_skip_max_run() == 0 &&
              load_fast() == 1, "a new run clears the guard");
        CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"load_skip_max_run\": 1,") != NULL &&
              strstr(json, "\"load_paced\": false") != NULL, "an unfired guard is reported:\n%s", json);
    }

    /* pad=late (contract 11.3.9): stamped, reported with the plan's counts, and a run whose boundary
     * never ran reports it unavailable instead of claiming it. */
    CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;"
                        "tier=ace;pad=late", NULL) == 1 && ace_effective()->pad == 1 && ace_pad_requested(),
          "pad=late turns pad on");
    CHECK(strcmp(ace_spec_text(), "v1;tier=ace;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;"
                                  "sas=off;tess=off;twin=off;pad=late") == 0,
          "the stamp's line carries pad=late: '%s'", ace_spec_text());
    ace_pad_plan()->updates = 5;
    ace_pad_plan()->held_updates = 4;
    ace_pad_plan()->hold_ns_sum = 4u * 8000000u;
    ace_pad_plan()->far_deadlines = 2;
    ace_pad_plan()->interrupted = 3;
    ace_note_input_latency(12000000u);
    ace_note_frame_without_read();
    ace_note_frame_without_read();
    CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"pad\": {\"late\": true, \"updates\": 5") &&
          strstr(json, "\"held\": 4, \"hold_mean_ms\": 8.00") &&
          strstr(json, "\"far_deadline\": 2, \"interrupted\": 3}") &&
          strstr(json, "\"input_latency_ms\": {\"frames\": 1, \"frames_without_read\": 2, \"mean\": 12.00, "
                       "\"p50\": 12.5"),
          "the report carries the pad plan and the latency, frames with no read counted apart:\n%s", json);
    /* Only frames with no read: counted, nothing measured. */
    CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;"
                        "tier=ace;pad=late", NULL) == 1, "pad=late again");
    ace_note_frame_without_read();
    CHECK(ace_report_json(json, sizeof(json)) > 0 &&
          strstr(json, "\"input_latency_ms\": {\"frames\": 0, \"frames_without_read\": 1, \"mean\": 0.00, "),
          "a run whose frames all lacked a read reports no measure:\n%s", json);
    /* With cull too: the words name pad before cull, and the report carries both. */
    CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=fill;smooth=off;sas=off;tess=off;twin=off;"
                        "tier=ace;cull=on;pad=late", NULL) == 1 && ace_effective()->pad == 1 &&
              ace_effective()->cull == 1,
          "pad=late with cull=on");
    {
        char pad_words[256];
        CHECK(ace_feature_words(pad_words, sizeof(pad_words)) > 0 && strstr(pad_words, "late pad sampling") &&
                  strstr(pad_words, "wider culling") &&
                  strstr(pad_words, "late pad sampling") < strstr(pad_words, "wider culling"),
              "the words name pad before cull (%s)", pad_words);
        CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"pad\": {") && strstr(json, "\"cull\": "),
              "the report has pad and cull:\n%s", json);
    }
    CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;"
                        "tier=ace;pad=late", NULL) == 1 && ace_pad_plan()->updates == 0, "a new run starts a new plan");
    ace_finish();
    CHECK(ace_effective()->pad == 0 && ace_requested()->pad == 1 &&
          ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"pad\": \"did not run: no update boundary") != NULL,
          "a pad run with no boundary is reported unavailable:\n%s", json);
    /* Off means off: an Ace line without the key and one with pad=off are the same run, stamped with
       the same line, and the latency hooks the display and input paths call change nothing in its
       report, which names neither the part nor the measure. An authentic run has no report. */
    {
        static char before[ACE_REPORT_MAX];
        static const char *const off_lines[] = {
            "v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;tier=ace",
            "v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;tier=ace;pad=off",
            "v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off",
        };
        for (size_t i = 0; i < sizeof(off_lines) / sizeof(off_lines[0]); i++) {
            CHECK(ace_init_spec(off_lines[i], NULL) == 1 && ace_effective()->pad == 0 && ace_requested()->pad == 0 &&
                      !ace_pad_requested() && strstr(ace_spec_text(), "pad") == NULL,
                  "'%s' has no late pad sampling (%s)", off_lines[i], ace_spec_text());
            const size_t n0 = ace_report_json(before, sizeof(before));
            ace_note_input_latency(12000000u);
            ace_note_frame_without_read();
            const size_t n1 = ace_report_json(json, sizeof(json));
            CHECK(n0 > 0 && n1 == n0 && memcmp(before, json, n0) == 0 && strstr(json, "\"pad\"") == NULL &&
                      strstr(json, "input_latency") == NULL,
                  "'%s': the latency hooks leave the report's bytes as they were:\n%s", off_lines[i], json);
            ace_finish();
            CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"pad\"") == NULL,
                  "'%s': the exit names no pad part:\n%s", off_lines[i], json);
        }
        char missing[ACE_SPEC_MAX];
        CHECK(ace_init_spec(off_lines[0], NULL) == 1, "the line without pad again");
        snprintf(missing, sizeof(missing), "%s", ace_spec_text());
        CHECK(ace_init_spec(off_lines[1], NULL) == 1 && strcmp(ace_spec_text(), missing) == 0,
              "pad=off is stamped as the line without the key ('%s', '%s')", ace_spec_text(), missing);
        CHECK(ace_init_spec("off", NULL) == 0 && !ace_pad_requested(), "an authentic run has no late pad sampling");
    }
    CHECK(ace_init_spec(k_good, NULL) == 1 && ace_effective()->pad == 0 &&
          ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"pad\"") == NULL &&
          strstr(json, "input_latency") == NULL, "an Enhanced run without either says nothing of them");
    /* lines=smooth (contract 11.3.14): named in the words and the report; a run whose renderer never
       took it says so at exit. */
    {
        static const char lines_line[] =
            "v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;tier=ace;"
            "lines=smooth";
        CHECK(ace_init_spec(lines_line, "") == 1 && ace_effective()->lines == 1 &&
              ace_feature_words(words, sizeof(words)) > 0 && strcmp(words, "smooth lines") == 0,
              "lines=smooth turns it on and is named: '%s'", words);
        ace_confirm(ACE_FEATURE_LINES);
        ace_finish();
        CHECK(ace_effective()->lines == 1 && ace_report_json(json, sizeof(json)) > 0 &&
              strstr(json, "\"lines\": \"smooth\"") != NULL, "a confirmed lines=smooth stays on:\n%s", json);
        /* The render scale can change while the game runs (contract 10.25): at 1x nothing is smoothed and
           the run says so; above it the part is on, and named, again. */
        CHECK(ace_init_spec(lines_line, "") == 1, "lines=smooth in a run that starts at 1x");
        ace_set_lines_scale(1);
        CHECK(ace_effective()->lines == 0 && ace_feature_words(words, sizeof(words)) == 0 &&
              ace_report_json(json, sizeof(json)) > 0 && strstr(json, "the render scale is 1x") != NULL,
              "at 1x it is off and not named ('%s'):\n%s", words, json);
        ace_set_lines_scale(2);
        CHECK(ace_effective()->lines == 1 && ace_feature_words(words, sizeof(words)) > 0 &&
              strcmp(words, "smooth lines") == 0 && ace_report_json(json, sizeof(json)) > 0 &&
              strstr(json, "\"lines\": \"smooth\"") != NULL && strstr(json, "the render scale is 1x") == NULL,
              "a change to 2x turns it on and names it ('%s'):\n%s", words, json);
        ace_set_lines_scale(1);
        ace_finish();
        CHECK(ace_effective()->lines == 0 && ace_report_json(json, sizeof(json)) > 0 &&
              strstr(json, "the render scale was changed to 1x") != NULL,
              "a run that ends at 1x says that it was above it before:\n%s", json);
        CHECK(ace_init_spec(k_good, "") == 1, "a run without the part");
        ace_set_lines_scale(2);
        ace_set_lines_scale(1);
        CHECK(ace_effective()->lines == 0 && ace_report_json(json, sizeof(json)) > 0 && strstr(json, "render scale") == NULL,
              "a change of scale turns on and names nothing that was not asked for:\n%s", json);
        CHECK(ace_init_spec(lines_line, "") == 1, "lines=smooth again");
        ace_finish();
        CHECK(ace_effective()->lines == 0 && ace_report_json(json, sizeof(json)) > 0 &&
              strstr(json, "\"lines\": \"off\"") != NULL && strstr(json, "only the Vulkan renderer smooths lines") != NULL,
              "an unconfirmed lines=smooth is reported as not run:\n%s", json);
        CHECK(ace_init_spec(k_good, "") == 1 && ace_report_json(json, sizeof(json)) > 0 &&
              strstr(json, "\"lines\"") == NULL, "a run without it says nothing of it:\n%s", json);
    }
    /* light=pixel (contract 10.30 and 11.3.17): named in the words and the report; a renderer that cannot, and a
       run whose renderer never took it, say so. */
    {
        static const char light_line[] =
            "v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;light=pixel";
        CHECK(ace_init_spec(light_line, "") == 1 && ace_effective()->light == 1 &&
              ace_feature_words(words, sizeof(words)) > 0 && strcmp(words, "smooth light") == 0,
              "light=pixel turns it on and is named: '%s'", words);
        ace_confirm(ACE_FEATURE_LIGHT);
        ace_finish();
        CHECK(ace_effective()->light == 1 && ace_report_json(json, sizeof(json)) > 0 &&
              strstr(json, "\"light\": \"pixel\"") != NULL, "a confirmed light=pixel stays on:\n%s", json);
        CHECK(ace_init_spec(light_line, "") == 1, "light=pixel again");
        ace_feature_unavailable(ACE_FEATURE_LIGHT, "the test's reason");
        CHECK(ace_effective()->light == 0 && ace_requested()->light == 1 && ace_report_json(json, sizeof(json)) > 0 &&
              strstr(json, "\"light\": \"off\"") != NULL && strstr(json, "the test's reason") != NULL,
              "a light=pixel the renderer cannot run is off and says why:\n%s", json);
        CHECK(ace_init_spec(light_line, "") == 1, "light=pixel once more");
        ace_finish();
        CHECK(ace_effective()->light == 0 && ace_report_json(json, sizeof(json)) > 0 &&
              strstr(json, "\"light\": \"off\"") != NULL &&
              strstr(json, "only the Vulkan renderer lights every pixel") != NULL,
              "an unconfirmed light=pixel is reported as not run:\n%s", json);
        CHECK(ace_init_spec(k_good, "") == 1 && ace_report_json(json, sizeof(json)) > 0 &&
              strstr(json, "\"light\"") == NULL, "a run without it says nothing of it:\n%s", json);
    }
    /* shadow=soft (contract 11.3.13): named in the words and the report; a declaration is kept apart
       from the line and checked whole; with nothing declared, or nothing drawn, ace_finish reports it
       unavailable with the reason; a renderer that does not soften names its own. */
    {
        static const char shadow_line[] =
            "v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;tier=ace;"
            "shadow=soft";
        uint8_t key[32], digests[2][32], edges[2] = { 2, 4 };
        for (int i = 0; i < 32; i++) { key[i] = (uint8_t)(0xA0 + i); digests[0][i] = (uint8_t)i; digests[1][i] = (uint8_t)(255 - i); }
        CHECK(nk_ace_soft_shadows_declare(key, NULL, 0, NULL) == 1 && nk_ace_soft_shadows()->count == 0,
              "count 0 declares nothing");
        CHECK(ace_init_spec(shadow_line, "") == 1 && ace_effective()->shadow == ACE_SHADOW_SOFT,
              "shadow=soft with tier=ace turns it on");
        CHECK(ace_feature_words(words, sizeof(words)) > 0 && strcmp(words, "soft shadows") == 0,
              "shadow feature words: '%s'", words);
        CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"shadow\": \"soft\"") != NULL &&
              strstr(json, "\"shadow_declared\": 0") != NULL, "the report names shadow=soft:\n%s", json);
        ace_finish();
        CHECK(ace_effective()->shadow == ACE_SHADOW_OFF && ace_report_json(json, sizeof(json)) > 0 &&
              strstr(json, "\"shadow\": \"off\"") != NULL && strstr(json, ACE_SOFT_SHADOW_NONE_DECLARED) != NULL,
              "with nothing declared shadow=soft is unavailable and says so:\n%s", json);
        /* A declaration is refused whole: an edge outside 1..4, too many textures, a NULL. */
        uint8_t bad_edges[2] = { 2, 5 };
        CHECK(nk_ace_soft_shadows_declare(key, (const uint8_t (*)[32])digests, 2, bad_edges) == 0 &&
              nk_ace_soft_shadows()->count == 0, "an edge of 5 refuses the declaration");
        bad_edges[1] = 0;
        CHECK(nk_ace_soft_shadows_declare(key, (const uint8_t (*)[32])digests, 2, bad_edges) == 0,
              "an edge of 0 refuses the declaration");
        CHECK(nk_ace_soft_shadows_declare(key, (const uint8_t (*)[32])digests, ACE_SOFT_SHADOW_MAX + 1u, edges) == 0,
              "more than ACE_SOFT_SHADOW_MAX textures refuse the declaration");
        CHECK(nk_ace_soft_shadows_declare(NULL, (const uint8_t (*)[32])digests, 2, edges) == 0 &&
              nk_ace_soft_shadows_declare(key, NULL, 2, edges) == 0, "a NULL key or digest list is refused");
        CHECK(nk_ace_soft_shadows_declare(key, (const uint8_t (*)[32])digests, 2, edges) == 1, "a good declaration");
        const AceSoftShadows *d = nk_ace_soft_shadows();
        CHECK(d->count == 2 && memcmp(d->key, key, 32) == 0 && memcmp(d->digest[1], digests[1], 32) == 0 &&
              d->edge[0] == 2 && d->edge[1] == 4, "the declaration is copied as given");
        key[0] = 0; digests[1][0] = 0;
        CHECK(d->key[0] == 0xA0 && d->digest[1][0] == 255, "the declaration is a copy, not the caller's arrays");
        /* ace_init_spec keeps it: generated code declares at start, whatever the order. */
        CHECK(ace_init_spec(shadow_line, "") == 1 && nk_ace_soft_shadows()->count == 2 &&
              ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"shadow_declared\": 2") != NULL,
              "the declaration survives a new launch line:\n%s", json);
        ace_finish();   /* declared, but no softened copy was drawn: never confirmed */
        CHECK(ace_effective()->shadow == ACE_SHADOW_OFF && ace_report_json(json, sizeof(json)) > 0 &&
              strstr(json, "no declared shadow texture was drawn") != NULL,
              "a declared run that drew none is reported unavailable:\n%s", json);
        CHECK(ace_init_spec(shadow_line, "") == 1, "shadow=soft again");
        ace_confirm(ACE_FEATURE_SHADOW);
        ace_finish();
        CHECK(ace_effective()->shadow == ACE_SHADOW_SOFT && ace_report_json(json, sizeof(json)) > 0 &&
              strstr(json, "\"shadow\": \"soft\"") != NULL, "a confirmed shadow=soft stays on:\n%s", json);
        CHECK(ace_init_spec(shadow_line, "") == 1, "shadow=soft once more");
        ace_feature_unavailable(ACE_FEATURE_SHADOW, ACE_SOFT_SHADOW_SOFTWARE);
        CHECK(ace_effective()->shadow == ACE_SHADOW_OFF && ace_requested()->shadow == ACE_SHADOW_SOFT &&
              ace_report_json(json, sizeof(json)) > 0 && strstr(json, "software renderer does not soften") != NULL,
              "the software renderer's reason is reported:\n%s", json);
        CHECK(ace_init_spec(k_good, NULL) == 1 && ace_effective()->shadow == ACE_SHADOW_OFF &&
              ace_report_json(json, sizeof(json)) > 0 && strstr(json, "shadow") == NULL,
              "a line without shadow is off and the report does not name it");
        (void)nk_ace_soft_shadows_declare(key, NULL, 0, NULL);
    }

    /* tess=4 (#2053): named in the words, the stamp's line and the report; off with its feature;
       off in the canonical line and in an authentic run. */
    CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=4;twin=off", NULL) == 1 &&
          ace_effective()->tess == 4, "tess=4 turns Ace on");
    CHECK(ace_feature_words(words, sizeof(words)) > 0 && strcmp(words, "4x patches") == 0,
          "tess feature words: '%s'", words);
    CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"tess\": \"4\"") != NULL,
          "the report names tess=4:\n%s", json);
    ace_feature_unavailable(ACE_FEATURE_TESS, "test");
    CHECK(ace_effective()->tess == 0 && ace_requested()->tess == 4,
          "an unavailable tess is off for the run");
    CHECK(ace_init_spec(k_good, NULL) == 1 && ace_effective()->tess == 0, "tess=off is off");
    CHECK(ace_init_spec("off", NULL) == 0 && ace_effective()->tess == 0, "an authentic run has no tess");

    /* twin=on (#2050): named in the words, the stamp's line and the report; off with its feature. */
    CHECK(ace_init_spec("v1;tier=ace;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;"
                        "tess=off;twin=on", NULL) == 1 && ace_effective()->twin == 1, "twin=on turns Ace on");
    CHECK(strcmp(ace_spec_text(), "v1;tier=ace;af=0;text=off;readout=off;notice=off;wide=off;"
                                  "smooth=off;sas=off;tess=off;twin=on") == 0,
          "the run's line carries twin=on: '%s'", ace_spec_text());
    CHECK(ace_feature_words(words, sizeof(words)) > 0 && strcmp(words, "full 32-bit color") == 0,
          "twin feature words: '%s'", words);
    CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"twin\": true") != NULL &&
          strstr(json, "twin=on\"") != NULL, "the report names twin=on:\n%s", json);
    ace_feature_unavailable(ACE_FEATURE_TWIN, "test");
    CHECK(ace_effective()->twin == 0 && ace_requested()->twin == 1 &&
          ace_effective()->sas == ACE_SAS_OFF, "an unavailable twin is off for the run only");
    CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"twin\": false") != NULL &&
          strstr(json, "\"unavailable\": {\"twin\": \"test\"}") != NULL,
          "the report names the unavailable twin:\n%s", json);
    CHECK(ace_init_spec(k_good, NULL) == 1 && ace_effective()->twin == 0, "twin=off is off");
    CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"twin\": false") != NULL,
          "the report names twin=off:\n%s", json);
}

/* ---- stick dead-zone remap (contract 11.3.11) ------------------------------------------------ */

/* The title's centring of one stick byte (its own coordinates, -127..127). */
static int game_x(uint8_t b) { return (int)b - (b > 128 ? 1 : 0) - 127; }
static int iabs(int v) { return v < 0 ? -v : v; }

/* x / y = hx / hy within each axis's rounding to nearest: x = hx * t / m + ex with |ex| <= 1/2,
   and the same for y, so |x * hy - y * hx| = |ex * hy - ey * hx| <= (|hx| + |hy|) / 2. */
static int stick_direction_kept(int hx, int hy, int x, int y) {
    const long cross = (long)x * hy - (long)y * hx;
    return 2L * (cross < 0 ? -cross : cross) <= (long)(iabs(hx) + iabs(hy));
}

/* The game's magnitude for a host push of m counts along +x (byte 128 + m), y at rest. */
static int remap_x(int m, int g, int d) {
    uint8_t lx = (uint8_t)(128 + m), ly = 128u;
    ace_stick_remap(&lx, &ly, g, d);
    return iabs(game_x(lx));
}

static void cell_stick_curve(void) {
    /* Rest is untouched, for any G and D. */
    for (int d = 0; d <= 63; d++) {
        uint8_t lx = 128u, ly = 128u;
        ace_stick_remap(&lx, &ly, 64, d);
        CHECK(lx == 128u && ly == 128u, "rest stays 128,128 with D=%d", d);
    }
    /* Full throw and the keyboard's edges are unchanged. */
    {
        static const uint8_t edges[][2] = {{255, 128}, {0, 128}, {128, 255}, {128, 0},
                                           {255, 255}, {0, 0}, {255, 0}, {0, 255}};
        for (size_t i = 0; i < sizeof(edges) / sizeof(edges[0]); i++) {
            for (int d = 0; d <= 63; d += 30) {
                uint8_t lx = edges[i][0], ly = edges[i][1];
                ace_stick_remap(&lx, &ly, 64, d);
                CHECK(lx == edges[i][0] && ly == edges[i][1], "edge %u,%u with D=%d became %u,%u",
                      edges[i][0], edges[i][1], d, lx, ly);
            }
        }
    }
    /* G=64, D=30: a push just past D is the game's dead-zone edge (scale 0), the scale rises
       monotonically, and it is (m - D) / (127 - D) within one count. */
    {
        const int g = 64, d = 30;
        CHECK(remap_x(d + 1, g, d) == 64, "a push just past D gives 64, got %d", remap_x(d + 1, g, d));
        CHECK(remap_x(127, g, d) == 127, "full throw gives 127");
        int prev = -1;
        for (int m = 1; m <= 127; m++) {
            const int out = remap_x(m, g, d);
            CHECK(out >= prev, "the curve falls at m=%d (%d after %d)", m, out, prev);
            prev = out;
            CHECK((out >= 64) == (m > d), "m=%d: game magnitude %d is %s the game's dead zone", m, out,
                  m > d ? "inside" : "outside");
            if (m > d) {
                /* (out - 64) / 63 against (m - D) / (127 - D), in counts of 63. */
                const int want_x97 = 63 * (m - d);           /* x (127 - D) = 97 */
                const int got_x97 = (out - 64) * (127 - d);
                CHECK(iabs(got_x97 - want_x97) <= (127 - d), "m=%d: game scale %d/63, want %d/97", m,
                      out - 64, m - d);
            }
        }
    }
    /* Direction is kept, every quadrant inverts the game's centring exactly, and the game sees
       a push past its dead zone exactly when the host's push is past D. */
    {
        const int g = 64;
        static const int ds[] = {0, 30, 63, 100};
        for (size_t k = 0; k < sizeof(ds) / sizeof(ds[0]); k++) {
            const int d = ds[k];
            for (int hx = -127; hx <= 127; hx += 3) {
                for (int hy = -127; hy <= 127; hy += 5) {
                    const int m = iabs(hx) > iabs(hy) ? iabs(hx) : iabs(hy);
                    if (m == 0) continue;
                    uint8_t lx = (uint8_t)(128 + hx), ly = (uint8_t)(128 + hy);
                    ace_stick_remap(&lx, &ly, g, d);
                    const int x = hx == 0 ? 0 : game_x(lx), y = hy == 0 ? 0 : game_x(ly);
                    const int mx = iabs(x) > iabs(y) ? iabs(x) : iabs(y);
                    CHECK((mx >= 64) == (m > d), "D=%d %d,%d: game magnitude %d", d, hx, hy, mx);
                    CHECK((hx < 0 ? x <= 0 : x >= 0) && (hy < 0 ? y <= 0 : y >= 0),
                          "D=%d %d,%d: a sign flipped (%d,%d)", d, hx, hy, x, y);
                    CHECK(stick_direction_kept(hx, hy, x, y), "D=%d %d,%d: direction %d,%d", d, hx, hy, x, y);
                    /* A remapped axis goes back through the exact inverse of the centring. */
                    if (hx != 0) CHECK(lx == (uint8_t)(x >= 1 ? x + 128 : x + 127), "lx inverse %d", x);
                    if (hy != 0) CHECK(ly == (uint8_t)(y >= 1 ? y + 128 : y + 127), "ly inverse %d", y);
                    if (hx == 0) CHECK(lx == 128u, "an axis at rest keeps its byte");
                }
            }
            /* The sweep's odd steps never rest an axis: a push along one axis alone leaves the
             * other's byte at 128, on either axis. */
            for (int h = -127; h <= 127; h++) {
                if (h == 0) continue;
                uint8_t lx = (uint8_t)(128 + h), ly = 128u;
                ace_stick_remap(&lx, &ly, g, d);
                CHECK(ly == 128u, "D=%d %d,0: the resting Y axis's byte became %u", d, h, ly);
                lx = 128u;
                ly = (uint8_t)(128 + h);
                ace_stick_remap(&lx, &ly, g, d);
                CHECK(lx == 128u, "D=%d 0,%d: the resting X axis's byte became %u", d, h, lx);
            }
        }
    }
    /* The negative side: byte 0 is -127 (unchanged), and a push of -(D+1) is the game's -64. */
    {
        uint8_t lx = (uint8_t)(128 - 31), ly = 128u;
        ace_stick_remap(&lx, &ly, 64, 30);
        CHECK(game_x(lx) == -64 && lx == 63u, "a push of -31 past D=30 is the game's -64 (byte %u)", lx);
        lx = 1u;                           /* h = -127 */
        ace_stick_remap(&lx, &ly, 64, 30);
        CHECK(lx == 0u, "h=-127 is the game's -127 (byte %u)", lx);
    }
    /* D clamps: below 0 or 127 and above reads as 0; G out of range does nothing. */
    CHECK(remap_x(1, 64, 0) == 64 && remap_x(1, 64, -5) == 64 && remap_x(1, 64, 127) == 64,
          "D=0, D<0 and D>=127 start the game's live range at the first count");
    CHECK(remap_x(63, 64, 63) == 63 && remap_x(64, 64, 63) == 64, "D=G-1: the first live count is G");
    {
        uint8_t lx = 150u, ly = 100u;
        ace_stick_remap(&lx, &ly, 0, 30);
        ace_stick_remap(&lx, &ly, 127, 30);
        CHECK(lx == 150u && ly == 100u, "a dead zone outside 1..126 leaves the sample as it is");
    }
    /* The host's dead zone in centred counts: the default profile's 7849 is 30. */
    CHECK(ace_stick_host_counts(7849, 7849) == 30, "7849 is 30 counts");
    CHECK(ace_stick_host_counts(0, 7849) == 30 && ace_stick_host_counts(7849, 0) == 30, "the larger axis");
    CHECK(ace_stick_host_counts(0, 0) == 0 && ace_stick_host_counts(-1, -9) == 0, "none is 0");
    CHECK(ace_stick_host_counts(32767, 0) == 127, "a full dead zone is 127 (which the remap reads as 0)");
    /* Through the host's symmetric byte map (audit F-4b9e3c3e): round(d * 127 / 32767), the
       counts from rest the host gives the dead zone's edge on either side. The truncating map
       gave 0 for 130 and 63 for 16384. */
    CHECK(ace_stick_host_counts(129, 0) == 0 && ace_stick_host_counts(130, 0) == 1, "130 is 1 count");
    CHECK(ace_stick_host_counts(16384, 0) == 64, "16384 is 64 counts");
    {
        int bad = -1;
        for (int d = 1; d <= 32767 && bad < 0; d++)
            if (ace_stick_host_counts(d, 0) != (int)(d * 127.0 / 32767.0 + 0.5)) bad = d;
        if (bad >= 0) fprintf(stderr, "ace_stick_host_counts(%d) = %d\n", bad, ace_stick_host_counts(bad, 0));
        CHECK(bad < 0, "every dead zone is round(d * 127 / 32767) counts");
    }
}

/* A host dead zone at or above the game's (a large user dead zone, or a title with a small one)
   is used as it is: up to D the game reads below G, past D at G or more, the curve is monotonic
   and has no gap wider than its own slope at D. */
static void cell_stick_host_dead_zone_at_or_above_g(void) {
    static const int cases[][2] = {{10, 30}, {64, 100}, {64, 64}};
    for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        const int g = cases[k][0], d = cases[k][1];
        int prev = -1;
        for (int m = 1; m <= 127; m++) {   /* m = 0 is rest, byte 128, which the title reads as +1 */
            const int out = remap_x(m, g, d);
            CHECK(out >= prev, "G=%d D=%d: the curve falls at m=%d (%d after %d)", g, d, m, out, prev);
            CHECK((out >= g) == (m > d), "G=%d D=%d m=%d: game magnitude %d is %s the game's dead zone",
                  g, d, m, out, m > d ? "inside" : "outside");
            prev = out;
        }
        /* Continuity at the edge: D is the game's G - 1, D + 1 its G plus at most one slope step. */
        const int step = (127 - g + (127 - d) - 1) / (127 - d);     /* ceil((127 - G) / (127 - D)) */
        CHECK(remap_x(d, g, d) == g - 1, "G=%d D=%d: m=D gives G-1, got %d", g, d, remap_x(d, g, d));
        CHECK(remap_x(d + 1, g, d) >= g && remap_x(d + 1, g, d) <= g + step,
              "G=%d D=%d: m=D+1 gives %d, want %d..%d", g, d, remap_x(d + 1, g, d), g, g + step);
        CHECK(remap_x(127, g, d) == 127, "G=%d D=%d: full throw stays 127", g, d);
    }
    /* The review's two cases, by value. */
    CHECK(remap_x(30, 10, 30) == 9 && remap_x(31, 10, 30) == 11, "G=10 D=30: 30 -> 9, 31 -> 11");
    CHECK(remap_x(100, 64, 100) == 63 && remap_x(101, 64, 100) == 66, "G=64 D=100: 100 -> 63, 101 -> 66");
    /* The run's remap keeps such a D as it is, for the report too. */
    {
        char json[ACE_REPORT_MAX];
        uint8_t lx = (uint8_t)(128 + 101), ly = 128u;
        CHECK(ace_init_spec("v1;tier=ace;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;"
                            "tess=off;twin=off;stick=64", NULL) == 1, "stick=64 for a large host dead zone");
        ace_stick_sample(&lx, &ly, 100);
        CHECK(game_x(lx) == 66 && ly == 128u, "a live push of 101 past D=100 is the game's 66 (%u)", lx);
        CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"host_dead_zone\": 100") != NULL,
              "the report keeps D=100:\n%s", json);
        (void)ace_init_spec("off", NULL);
    }
}

/* A round host stick (a gamepad's circular gate): points on rays at every 15 degrees, radius 0 to
   127. The direction is kept at every point, and the game's magnitude max(|x|, |y|), which sets
   its movement scale, never falls as the radius grows. A Chebyshev remap pushes the circle
   outward: the host's full diagonal (90, 90) reaches the game as (102, 102), a scale of 38/63.
   Each axis also depends on the other: y held at 40 reads 70 with x at 40 and 40 with x at 127. */
/* cos(15 * step degrees) in thousandths, from a table: the test links no maths library. */
static int stick_cos15(int step) {
    static const int q[7] = {1000, 966, 866, 707, 500, 259, 0};   /* 0..90 degrees */
    step = ((step % 24) + 24) % 24;
    if (step <= 6) return q[step];
    if (step <= 12) return -q[12 - step];
    if (step <= 18) return -q[step - 12];
    return q[24 - step];
}
static int stick_round_milli(int v) { return v >= 0 ? (v + 500) / 1000 : -((-v + 500) / 1000); }

static void cell_stick_round_host(void) {
    static const int ds[] = {0, 30, 100};
    for (size_t k = 0; k < sizeof(ds) / sizeof(ds[0]); k++) {
        const int g = 64, d = ds[k];
        for (int step = 0; step < 24; step++) {
            const int deg = step * 15;
            const int c = stick_cos15(step), sn = stick_cos15(step + 18);   /* sin = cos(deg - 90) */
            int prev = -1;
            for (int r = 0; r <= 127; r++) {
                const int hx = stick_round_milli(r * c), hy = stick_round_milli(r * sn);
                uint8_t lx = (uint8_t)(128 + hx), ly = (uint8_t)(128 + hy);
                ace_stick_remap(&lx, &ly, g, d);
                const int x = hx == 0 ? 0 : game_x(lx), y = hy == 0 ? 0 : game_x(ly);
                const int mx = iabs(x) > iabs(y) ? iabs(x) : iabs(y);
                CHECK(stick_direction_kept(hx, hy, x, y), "D=%d %d deg r=%d: %d,%d became %d,%d", d, deg, r,
                      hx, hy, x, y);
                CHECK(mx >= prev, "D=%d %d deg: the game's magnitude falls at r=%d (%d after %d)", d, deg, r,
                      mx, prev);
                /* The 0, 90, 180 and 270 degree rays rest one axis: its byte stays 128. */
                if (hx == 0) CHECK(lx == 128u, "D=%d %d deg r=%d: the resting X byte became %u", d, deg, r, lx);
                if (hy == 0) CHECK(ly == 128u, "D=%d %d deg r=%d: the resting Y byte became %u", d, deg, r, ly);
                prev = mx;
            }
        }
    }
    {
        uint8_t lx = (uint8_t)(128 + 90), ly = (uint8_t)(128 + 90);
        ace_stick_remap(&lx, &ly, 64, 30);
        CHECK(game_x(lx) == 102 && game_x(ly) == 102, "the host diagonal 90,90 is the game's 102,102 (%d,%d)",
              game_x(lx), game_x(ly));
        lx = (uint8_t)(128 + 40); ly = (uint8_t)(128 + 40);
        ace_stick_remap(&lx, &ly, 64, 30);
        CHECK(game_x(ly) == 70, "y=40 with x=40 is the game's 70 (%d)", game_x(ly));
        lx = 255u; ly = (uint8_t)(128 + 40);
        ace_stick_remap(&lx, &ly, 64, 30);
        CHECK(game_x(ly) == 40, "y=40 with x=127 is the game's 40 (%d)", game_x(ly));
    }
}

/* A live sample the guest takes: the runtime counts it when the pad ring does (hle_input.c). */
static void stick_sample(uint8_t *lx, uint8_t *ly, int host_counts) {
    if (ace_stick_sample(lx, ly, host_counts)) ace_note_stick_sample();
}

/* The run's remap: off unless the line asked for it; it counts, confirms and reports. */
static void cell_stick_run(void) {
    char json[ACE_REPORT_MAX];
    uint8_t lx = 160u, ly = 128u;
    CHECK(ace_init_spec("off", NULL) == 0, "an authentic run");
    stick_sample(&lx, &ly, 30);
    CHECK(lx == 160u && ly == 128u, "an authentic run leaves the stick as it is");
    CHECK(ace_init_spec(k_good, NULL) == 1 && ace_effective()->stick == 0, "an Enhanced run has no stick");
    stick_sample(&lx, &ly, 30);
    CHECK(lx == 160u && ly == 128u, "a run without stick leaves the stick as it is");
    CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"stick\"") == NULL,
          "a run without stick reports none:\n%s", json);

    CHECK(ace_init_spec("v1;tier=ace;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;"
                        "stick=64", NULL) == 1 && ace_effective()->stick == 64, "stick=64 turns the remap on");
    CHECK(strstr(ace_spec_text(), ";stick=64") != NULL, "the run's line carries the key (%s)", ace_spec_text());
    lx = 128u; ly = 128u;
    stick_sample(&lx, &ly, 30);
    CHECK(lx == 128u && ly == 128u, "rest is not remapped");
    CHECK(ace_report_json(json, sizeof(json)) > 0 &&
          strstr(json, "\"stick\": {\"counts\": 64, \"host_dead_zone\": 30, \"samples_remapped\": 0}") != NULL,
          "the report names the remap before any sample:\n%s", json);
    lx = (uint8_t)(128 + 31);
    CHECK(ace_stick_sample(&lx, &ly, 30) == 1 && ace_report_json(json, sizeof(json)) > 0 &&
          strstr(json, "\"samples_remapped\": 0") != NULL, "a remapped sample no guest took is not counted:\n%s", json);
    lx = (uint8_t)(128 + 31);
    stick_sample(&lx, &ly, 30);
    CHECK(game_x(lx) == 64 && ly == 128u, "a live push just past the host's dead zone is the game's 64 (%u)", lx);
    lx = 255u;
    stick_sample(&lx, &ly, 30);
    CHECK(lx == 255u, "full throw stays full throw");
    CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"samples_remapped\": 2") != NULL,
          "the report counts remapped samples:\n%s", json);
    CHECK(ace_feature_words(json, sizeof(json)) > 0 && strcmp(json, "stick remap") == 0, "stick words: '%s'", json);
    ace_finish();
    CHECK(ace_effective()->stick == 64 && ace_report_json(json, sizeof(json)) > 0 &&
          strstr(json, "\"unavailable\": {}") != NULL, "a run that remapped is confirmed:\n%s", json);

    /* A run whose stick never left rest reports the remap unavailable at its end. */
    CHECK(ace_init_spec("v1;tier=ace;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;"
                        "stick=64", NULL) == 1, "stick=64 again");
    lx = 128u; ly = 128u;
    stick_sample(&lx, &ly, 30);
    ace_finish();
    CHECK(ace_effective()->stick == 0 && ace_requested()->stick == 64 && ace_report_json(json, sizeof(json)) > 0 &&
          strstr(json, "\"stick\": \"did not run") != NULL, "an unused remap is unavailable:\n%s", json);
    (void)ace_init_spec("off", NULL);
}

/* ---- C4: the 30 Hz detector ----------------------------------------------------------------- */

/* Feeds new frames at the given intervals (cycled) for `vblanks` VBLANKs; returns the class. */
static AceRate det_run(AceDetector *d, uint32_t *vc, const uint8_t *gaps, size_t ngaps,
                       uint32_t vblanks) {
    uint32_t end = *vc + vblanks;
    size_t i = 0;
    while (*vc < end) {
        *vc += gaps[i % ngaps];
        (void)ace_det_flip(d, *vc, 1);
        i++;
    }
    return d->stable;
}

/* The frame rate a presenter asks the display for (#4815): each stable class on the 59.94 Hz VBLANK
 * clock, and the clock's own rate for every state with no class. */
static int rate_near(double a, double b) { return (a > b ? a - b : b - a) < 1e-3; }

static void cell_display_rate(void) {
    const double clock = 60000.0 / 1001.0;
    CHECK(rate_near(ace_display_rate_hz(ACE_RATE_K1, 0), clock), "60 Hz class asks 59.94: %f",
          (double)ace_display_rate_hz(ACE_RATE_K1, 0));
    CHECK(rate_near(ace_display_rate_hz(ACE_RATE_K2, 0), clock / 2.0), "30 Hz class asks 29.97: %f",
          (double)ace_display_rate_hz(ACE_RATE_K2, 0));
    CHECK(rate_near(ace_display_rate_hz(ACE_RATE_K3, 0), clock / 3.0), "20 Hz class asks 19.98: %f",
          (double)ace_display_rate_hz(ACE_RATE_K3, 0));
    CHECK(rate_near(ace_display_rate_hz(ACE_RATE_K4, 0), clock / 4.0), "15 Hz class asks 14.985: %f",
          (double)ace_display_rate_hz(ACE_RATE_K4, 0));
    /* Smooth motion shows an in-between on the VBLANK after each 30 Hz frame: 59.94 pictures. */
    CHECK(rate_near(ace_display_rate_hz(ACE_RATE_K2, 1), clock), "30 Hz with smooth motion asks 59.94: %f",
          (double)ace_display_rate_hz(ACE_RATE_K2, 1));
    CHECK(rate_near(ace_display_rate_hz(ACE_RATE_K3, 1), clock / 3.0) &&
              rate_near(ace_display_rate_hz(ACE_RATE_K1, 1), clock),
          "smooth motion changes no class but 30 Hz");
    /* #5089: smooth motion makes in-betweens for 30 Hz only, so a 15 Hz class still shows 14.985
     * pictures a second with it on. */
    CHECK(rate_near(ace_display_rate_hz(ACE_RATE_K4, 1), clock / 4.0),
          "15 Hz with smooth motion asks 14.985: %f", (double)ace_display_rate_hz(ACE_RATE_K4, 1));
    const AceRate none[] = { ACE_RATE_NONE, ACE_RATE_STATIC, ACE_RATE_VARIABLE };
    for (unsigned i = 0; i < sizeof none / sizeof none[0]; i++)
        for (int smooth = 0; smooth <= 1; smooth++)
            CHECK(rate_near(ace_display_rate_hz(none[i], smooth), clock),
                  "%s (smooth motion %s) asks the clock's 59.94: %f", ace_rate_name(none[i]),
                  smooth ? "on" : "off", (double)ace_display_rate_hz(none[i], smooth));
}

/* The work limit for one picture (#5939), fed as the display feeds it with Ace off: a 60 Hz VBLANK
 * clock, a flip to the other of two buffers every `every` VBLANKs, each with work_ms of the
 * thread's time before it, and with `again` the same buffer set once more in the VBLANK after. */
typedef struct {
    AceWorkLimit limit;
    uint32_t vc, fb;
    uint64_t ns;
    int64_t cpu;
    double work_ms;
    unsigned changes, reports, late, presents, held_short;
    int64_t reported;
} WorkRun;

static void work_present(WorkRun *r) {
    ace_note_title_flip(0x04000000u + r->fb, r->vc);
    const int64_t before = r->limit.ns;
    const int64_t work = ace_work_limit_present(&r->limit, ace_title_rate(), 0, ace_title_pictures(), r->ns, r->cpu);
    r->changes += before != 0 && r->limit.ns != before;
    r->reports += work > 0;
    r->reported += work;
    r->late += work > r->limit.ns;
    r->presents++;
    r->held_short += r->limit.ns < 17000000;
}

static double work_run(WorkRun *r, uint32_t every, int again, uint32_t vblanks) {
    const uint32_t end = r->vc + vblanks;
    for (uint32_t i = 0; r->vc < end; r->vc++, i++, r->ns += 16683333u) {
        const int flip = i % every == 0;
        if (!flip && !(again && i % every == 1u)) continue;
        if (flip) {
            r->fb ^= 0x44000u;
            r->cpu += (int64_t)(r->work_ms * 1e6);
        }
        work_present(r);
    }
    return (double)r->limit.ns / 1e6;
}

/* A buffer set at every VBLANK, a new picture every `every` of them. The thread starts on a picture
 * at the flip before it and works on it without a pause, or a part of it in each VBLANK. */
static double work_each_vblank(WorkRun *r, uint32_t every, int in_parts, uint32_t vblanks) {
    const int64_t picture = (int64_t)(r->work_ms * 1e6);
    int64_t left = 0;
    for (uint32_t i = 0; i < vblanks; i++, r->vc++, r->ns += 16683333u) {
        const int64_t most = in_parts ? picture / (int64_t)every : 16683333, part = left < most ? left : most;
        r->cpu += part;
        left -= part;
        if (i % every == 0) {
            r->fb ^= 0x44000u;
            left = picture;
        }
        work_present(r);
    }
    return (double)r->limit.ns / 1e6;
}

/* The same picture set again at each of `vblanks`, with `ms` of work each time. */
static void work_still(WorkRun *r, uint32_t vblanks, double ms) {
    for (const uint32_t end = r->vc + vblanks; r->vc < end; r->vc++, r->ns += 16683333u) {
        r->cpu += (int64_t)(ms * 1e6);
        work_present(r);
    }
}

/* A run from its start, with Ace off, of a title that needs work_ms for a picture. */
static WorkRun work_start(double work_ms) {
    WorkRun r;
    (void)ace_init_spec("off", NULL);
    memset(&r, 0, sizeof(r));
    r.cpu = 1000000;
    r.work_ms = work_ms;
    return r;
}

static int limit_near(double ms, double want) { return ms > want - 0.02 && ms < want + 0.02; }

static void cell_work_limit(void) {
    WorkRun r = work_start(10.0);
    CHECK(ace_title_rate() == ACE_RATE_NONE && ace_rate_stable() == ACE_RATE_NONE, "a run starts with no rate");
    /* 30 pictures a second, each set twice: today's limit until the rate is steady, then 33.4 ms,
     * and one report a picture, not one a present. */
    CHECK(limit_near(work_run(&r, 2, 1, 40), 16.68), "before the rate is known: %.2f ms", (double)r.limit.ns / 1e6);
    CHECK(limit_near(work_run(&r, 2, 1, 200), 33.37), "30 pictures a second: %.2f ms", (double)r.limit.ns / 1e6);
    CHECK(!g_ace_on && ace_title_rate() == ACE_RATE_K2, "the rate with Ace off: %s", ace_rate_name(ace_title_rate()));
    CHECK(ace_rate_stable() == ACE_RATE_NONE, "Ace's own detector watched an authentic run");
    r.reports = 0;
    (void)work_run(&r, 2, 1, 200);
    CHECK(r.reports == 100u, "100 pictures presented twice each gave %u reports", r.reports);
    /* A menu at 60 has its own limit within a second, and the game's comes back once. */
    r.changes = 0;
    CHECK(limit_near(work_run(&r, 1, 0, 60), 16.68), "a menu at 60: %.2f ms", (double)r.limit.ns / 1e6);
    CHECK(limit_near(work_run(&r, 2, 0, 300), 16.68), "back at 30 a moment later: %.2f ms", (double)r.limit.ns / 1e6);
    CHECK(limit_near(work_run(&r, 2, 0, 1800), 33.37), "and half a minute later: %.2f ms", (double)r.limit.ns / 1e6);
    CHECK(r.changes == 2u, "one menu changed the limit %u times", r.changes);
    /* Three seconds of each for five minutes: at most four changes in any minute. */
    unsigned most = 0;
    for (int minute = 0; minute < 5; minute++) {
        r.changes = 0;
        for (int i = 0; i < 10; i++) {
            (void)work_run(&r, 2, 0, 180);
            (void)work_run(&r, 1, 0, 180);
        }
        if (r.changes > most) most = r.changes;
    }
    CHECK(most >= 1u && most <= 4u, "a game that goes back and forth changed the limit %u times a minute", most);
    /* A new run knows nothing of the title before it. */
    r = work_start(5.0);
    CHECK(ace_title_rate() == ACE_RATE_NONE && ace_title_pictures() == 0u, "a second run starts at %s with %u pictures",
          ace_rate_name(ace_title_rate()), (unsigned)ace_title_pictures());
    /* 60 pictures a second from the start, and a title that sets one buffer again and again. */
    CHECK(limit_near(work_run(&r, 1, 0, 400), 16.68) && r.changes == 0u && r.reports == 399u,
          "60 pictures a second: %.2f ms, %u changes, %u reports", (double)r.limit.ns / 1e6, r.changes, r.reports);
    r = work_start(5.0);
    work_still(&r, 400, 5.0);
    CHECK(limit_near((double)r.limit.ns / 1e6, 16.68) && r.reports == 399u, "one buffer: %.2f ms, %u reports",
          (double)r.limit.ns / 1e6, r.reports);
    /* Smooth motion shows an in-between for each picture at 30, so each present is one. */
    memset(&r.limit, 0, sizeof(r.limit));
    unsigned smooth_reports = 0;
    for (uint32_t i = 0; i < 400; i++)
        smooth_reports += ace_work_limit_present(&r.limit, ACE_RATE_K2, 1, i / 2u, i * 16683333ull,
                                                 1 + (int64_t)i * 4000000) > 0;
    CHECK(limit_near((double)r.limit.ns / 1e6, 16.68) && smooth_reports == 399u,
          "smooth motion at 30: %.2f ms, %u reports", (double)r.limit.ns / 1e6, smooth_reports);
    /* The pictures judged at one class say nothing about the next. */
    memset(&r.limit, 0, sizeof(r.limit));
    for (uint32_t i = 0; i < 53u; i++) {
        (void)ace_work_limit_present(&r.limit, i < 20u ? ACE_RATE_K2 : ACE_RATE_K3, 0, i + 1u, i * 33366667ull,
                                     1 + (int64_t)i * 4000000);
        CHECK(limit_near((double)r.limit.ns / 1e6, i < 52u ? 16.68 : 50.05), "picture %u of two classes: %.2f ms", i,
              (double)r.limit.ns / 1e6);
    }
    /* A thread whose processor time cannot be read has shown nothing. */
    r = work_start(0.0);
    r.cpu = 0;
    CHECK(limit_near(work_run(&r, 2, 1, 600), 16.68) && r.reports == 0u, "no processor time: %.2f ms, %u reports",
          (double)r.limit.ns / 1e6, r.reports);
    /* With Ace on the rate is its detector's, which sees one buffer drawn anew. */
    (void)ace_init_spec(k_good, NULL);
    for (uint32_t vc = 1; vc <= 400; vc++) {
        if (vc % 2 == 0) ace_note_target_draw(0u);
        ace_note_title_flip(0x04000000u, vc);
        (void)ace_flip(0u, 0x22000u, vc, vc * 16683333ull);
    }
    CHECK(ace_title_rate() == ACE_RATE_K2 && ace_title_pictures() == 201u, "Ace on, one buffer at 30: %s, %u pictures",
          ace_rate_name(ace_title_rate()), (unsigned)ace_title_pictures());
    (void)ace_init_spec("off", NULL);
}

/* What a flip count cannot tell apart: a 60 FPS game that needs 20 or 36 ms for a picture reads as
 * 30 or 20, and it is late. Its limit stays, so the system hears of it. */
static void cell_work_limit_slow_game(void) {
    static const struct { double ms; uint32_t every; AceRate rate; } slow[] = {
        {20.0, 2, ACE_RATE_K2}, {36.0, 3, ACE_RATE_K3}};
    for (size_t i = 0; i < sizeof(slow) / sizeof(slow[0]); i++) {
        WorkRun r = work_start(slow[i].ms);
        (void)work_run(&r, slow[i].every, 0, 3600);
        CHECK(ace_title_rate() == slow[i].rate, "%.0f ms a picture reads %s", slow[i].ms, ace_rate_name(ace_title_rate()));
        CHECK(r.changes == 0u && limit_near((double)r.limit.ns / 1e6, 16.68) && r.late == r.reports && r.late > 1000u,
              "a 60 FPS game with %.0f ms a picture: limit %.2f ms, %u changes, %u of %u reports late", slow[i].ms,
              (double)r.limit.ns / 1e6, r.changes, r.late, r.reports);
    }
    /* The same when the game sets its buffer at every VBLANK: a picture is judged by all of its
     * work, also when it takes longer than two of the short limits. */
    static const struct { double ms; uint32_t every; AceRate rate; } each[] = {
        {20.0, 2, ACE_RATE_K2}, {36.0, 3, ACE_RATE_K3}, {52.0, 4, ACE_RATE_K4}};
    for (size_t i = 0; i < 2u * sizeof(each) / sizeof(each[0]); i++) {
        const size_t c = i / 2u;
        WorkRun s = work_start(each[c].ms);
        (void)work_each_vblank(&s, each[c].every, (int)(i % 2u), 7200);
        CHECK(ace_title_rate() == each[c].rate, "%.0f ms, set at every VBLANK, reads %s", each[c].ms,
              ace_rate_name(ace_title_rate()));
        CHECK(s.changes == 0u && limit_near((double)s.limit.ns / 1e6, 16.68),
              "%.0f ms a picture %s, set at every VBLANK: limit %.2f ms, %u changes", each[c].ms,
              i % 2u ? "in parts" : "at a stretch", (double)s.limit.ns / 1e6, s.changes);
    }
    /* A 30 FPS game that does so has its longer limit, and one report a picture with all its work. */
    WorkRun parts = work_start(12.0);
    CHECK(limit_near(work_each_vblank(&parts, 2, 1, 600), 33.37), "6 and 6 ms a picture: %.2f ms",
          (double)parts.limit.ns / 1e6);
    /* The first of these 100 flips ends a picture of which only the second part ran. */
    parts.reports = 0;
    parts.reported = 0;
    (void)work_each_vblank(&parts, 2, 1, 200);
    CHECK(parts.reports == 100u && parts.reported == 6000000ll + 99 * 12000000ll, "100 pictures of 6 and 6 ms: %u reports, %.1f ms",
          parts.reports, (double)parts.reported / 1e6);
    /* A 30 FPS scene first, then 60 FPS play on a thread that has been slowed: it never reaches
     * 60, and still has its short limit back within about half a minute, for good. */
    WorkRun r = work_start(10.0);
    CHECK(limit_near(work_run(&r, 2, 0, 600), 33.37), "the scene at 30: %.2f ms", (double)r.limit.ns / 1e6);
    r.work_ms = 20.0;
    CHECK(limit_near(work_run(&r, 2, 0, 1900), 16.68), "slow play after it: %.2f ms", (double)r.limit.ns / 1e6);
    r.changes = 0;
    (void)work_run(&r, 2, 0, 3600);
    CHECK(r.changes == 0u, "a minute later the limit had changed %u times", r.changes);
    /* A game that means 30, on a thread the longer limit slows to 25 ms a picture and the short
     * one speeds up to 12: the longer limit is asked for again now and then, and mostly holds. */
    r = work_start(12.0);
    (void)work_run(&r, 2, 0, 600);
    r.changes = r.presents = r.held_short = 0;
    for (int i = 0; i < 18000; i++) {
        r.work_ms = r.limit.ns > 17000000 ? 25.0 : 12.0;
        (void)work_run(&r, 2, 0, 2);
    }
    CHECK(r.changes >= 2u && r.changes <= 40u && r.held_short * 20u < r.presents,
          "a slowed 30 FPS game: %u changes in ten minutes, the short limit at %u of %u presents", r.changes,
          r.held_short, r.presents);
}

/* A picture that stands still says nothing about the game's rate. */
static void cell_work_limit_still(void) {
    for (int gap = 10; gap <= 40; gap += 10) {
        WorkRun r = work_start(10.0);
        (void)work_run(&r, 2, 1, 600);
        CHECK(limit_near((double)r.limit.ns / 1e6, 33.37), "before the still picture: %.2f ms", (double)r.limit.ns / 1e6);
        r.changes = r.late = 0;
        for (int s = 0; s < 600; s += gap) {
            work_still(&r, 36, 5.0);
            CHECK(ace_title_rate() == ACE_RATE_STATIC, "a picture that stands 0.6 s reads %s", ace_rate_name(ace_title_rate()));
            (void)work_run(&r, 2, 1, (uint32_t)gap * 60u - 36u);
        }
        CHECK(r.changes == 0u && r.late == 0u, "one still picture every %d s: %u changes, %u late reports", gap,
              r.changes, r.late);
    }
    /* One that stands for good, which a title that turns to redrawing one buffer looks like. */
    WorkRun r = work_start(10.0);
    (void)work_run(&r, 2, 1, 600);
    r.reports = 0;
    work_still(&r, 120, 5.0);
    CHECK(r.reports >= 115u, "a still picture gave %u reports in 120 presents", r.reports);
    work_still(&r, 1800, 5.0);
    CHECK(limit_near((double)r.limit.ns / 1e6, 16.68), "one picture for half a minute: %.2f ms", (double)r.limit.ns / 1e6);
    CHECK(limit_near(work_run(&r, 2, 1, 4), 16.68), "the game goes on, not yet judged: %.2f ms", (double)r.limit.ns / 1e6);
    CHECK(limit_near(work_run(&r, 2, 1, 126), 33.37), "and the game goes on: %.2f ms", (double)r.limit.ns / 1e6);
}

static void cell_detector(void) {
    AceDetector d;
    uint32_t vc = 1000;
    static const uint8_t k1[] = {1}, k2[] = {2}, k3[] = {3}, k4[] = {4};
    struct { const uint8_t *g; size_t n; AceRate want; } rates[] = {
        { k1, 1, ACE_RATE_K1 }, { k2, 1, ACE_RATE_K2 }, { k3, 1, ACE_RATE_K3 }, { k4, 1, ACE_RATE_K4 },
    };
    for (size_t r = 0; r < sizeof(rates) / sizeof(rates[0]); r++) {
        ace_det_reset(&d);
        vc = 1000;
        CHECK(det_run(&d, &vc, rates[r].g, rates[r].n, 400) == rates[r].want,
              "steady %s reads %s", ace_rate_name(rates[r].want), ace_rate_name(d.stable));
    }

    /* Entry timing: no class before the window is full and 1.0 s has agreed. */
    ace_det_reset(&d);
    vc = 1000;
    uint32_t first_stable = 0;
    for (int i = 0; i < 200 && !first_stable; i++) {
        vc += 2;
        (void)ace_det_flip(&d, vc, 1);
        if (d.stable == ACE_RATE_K2) first_stable = vc;
    }
    /* The window fills after 33 frames (vcount 1066); the class then needs 60 VBLANKs. */
    CHECK(first_stable >= 1066u + ACE_DET_ENTER_VBLANKS && first_stable <= 1066u + ACE_DET_ENTER_VBLANKS + 2u,
          "30 Hz entered at vcount %u", first_stable);

    /* A dropped frame now and then (28 of 32 equal 2, the rest 3) stays 30 Hz. */
    {
        static const uint8_t drops[] = {2,2,2,2,2,2,2,3};
        ace_det_reset(&d);
        vc = 1000;
        CHECK(det_run(&d, &vc, drops, sizeof(drops), 600) == ACE_RATE_K2, "30 Hz with drops: %s",
              ace_rate_name(d.stable));
    }
    /* Two flips in one slot (0) and then a gap of 2: a jittery 60 Hz game, not 30. */
    {
        static const uint8_t jitter[] = {1,1,1,1,1,1,1,0,2,1,1,1,1,1,1,1};
        ace_det_reset(&d);
        vc = 1000;
        CHECK(det_run(&d, &vc, jitter, sizeof(jitter), 600) == ACE_RATE_K1,
              "two flips per slot read 60 Hz: %s", ace_rate_name(d.stable));
    }
    /* 1, 2, 1, 2: no one rate. */
    {
        static const uint8_t alt[] = {1,2};
        ace_det_reset(&d);
        vc = 1000;
        CHECK(det_run(&d, &vc, alt, sizeof(alt), 600) == ACE_RATE_VARIABLE, "1,2 alternating: %s",
              ace_rate_name(d.stable));
    }
    /* Exit timing: 30 Hz, then 60 Hz. The class is left 0.5 s into the disagreement and 60 Hz
     * entered once it has agreed for 1.0 s. */
    {
        ace_det_reset(&d);
        vc = 1000;
        (void)det_run(&d, &vc, k2, 1, 400);
        uint32_t change = vc, left = 0, entered = 0;
        for (int i = 0; i < 400 && !entered; i++) {
            vc += 1;
            (void)ace_det_flip(&d, vc, 1);
            if (!left && d.stable != ACE_RATE_K2) left = vc;
            if (d.stable == ACE_RATE_K1) entered = vc;
        }
        CHECK(left && left - change <= 32u + ACE_DET_LEAVE_VBLANKS + 2u, "30 Hz left after %u VBLANKs",
              left - change);
        CHECK(entered && d.ever_stable && d.last_rate == ACE_RATE_K1, "60 Hz entered after %u VBLANKs",
              entered - change);
    }
    /* Hitches the class rule absorbs (two short intervals, one long one) never move it. */
    {
        static const uint8_t hitch[] = {1,1,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,6,2,2,2,2,2,2,2,2,2,2,2,
                                        2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2};
        ace_det_reset(&d);
        vc = 1000;
        (void)det_run(&d, &vc, k2, 1, 400);
        int changed = 0;
        for (size_t i = 0; i < sizeof(hitch); i++) {
            vc += hitch[i];
            changed |= ace_det_flip(&d, vc, 1);
        }
        CHECK(!changed && d.stable == ACE_RATE_K2, "hitches keep 30 Hz: %s", ace_rate_name(d.stable));
    }
    /* STATIC: 30 VBLANKs with no new frame, then frames at the old rate return to it at once. */
    {
        ace_det_reset(&d);
        vc = 1000;
        (void)det_run(&d, &vc, k2, 1, 400);
        uint32_t last = vc;
        for (int i = 1; i <= 40; i++) (void)ace_det_flip(&d, last + (uint32_t)i, 0);
        CHECK(d.stable == ACE_RATE_STATIC && d.last_rate == ACE_RATE_K2, "static keeps the class: %s",
              ace_rate_name(d.stable));
        vc = last + 40;
        vc += 2;
        (void)ace_det_flip(&d, vc, 1);
        CHECK(d.stable == ACE_RATE_K2, "frames at the kept rate return to it: %s", ace_rate_name(d.stable));
        CHECK(ace_det_holds(&d), "the first frame back at 30 Hz after a static stretch is held: %d", ace_det_holds(&d));
    }
    /* What smooth motion may hold (ace_det_holds, #2341): a frame at a stable 30 Hz that does
     * not run ahead of it. One frame that comes less than two VBLANKs after the one before it
     * is still held: an early frame can be a hitch, and whether it starts a faster pace shows
     * only at the next flip. The second such frame in a row is not held although the class still
     * reads 30, and the class does not move for it. */
    {
        ace_det_reset(&d);
        vc = 1000;
        CHECK(!ace_det_holds(&d) && !ace_det_holds(NULL), "no class, and no detector, holds no frame");
        (void)det_run(&d, &vc, k2, 1, 400);
        CHECK(d.stable == ACE_RATE_K2 && ace_det_holds(&d), "a steady 30 Hz frame is held: %s, %d",
              ace_rate_name(d.stable), ace_det_holds(&d));
        vc += 1;
        int changed = ace_det_flip(&d, vc, 1);
        CHECK(!changed && d.stable == ACE_RATE_K2 && ace_det_holds(&d),
              "one frame one VBLANK after an on-time one is held: %s, %d", ace_rate_name(d.stable),
              ace_det_holds(&d));
        vc += 1;
        changed = ace_det_flip(&d, vc, 1);
        CHECK(!changed && d.stable == ACE_RATE_K2 && !ace_det_holds(&d),
              "the second frame in a row one VBLANK after the one before it is not held, at 30 Hz still: %s, %d",
              ace_rate_name(d.stable), ace_det_holds(&d));
        (void)ace_det_flip(&d, vc + 1u, 0);
        CHECK(!ace_det_holds(&d), "a re-flip of that frame leaves it not held: %d", ace_det_holds(&d));
        vc += 2;
        changed = ace_det_flip(&d, vc, 1);
        CHECK(!changed && d.stable == ACE_RATE_K2 && ace_det_holds(&d),
              "the next frame, two VBLANKs later, is held again: %s, %d", ace_rate_name(d.stable),
              ace_det_holds(&d));
        /* Two new frames in one VBLANK are an interval of none: one short interval after an
         * on-time frame, held as the frame one VBLANK later is above. A third is the second in
         * a row. */
        (void)ace_det_flip(&d, vc, 1);
        CHECK(d.stable == ACE_RATE_K2 && ace_det_holds(&d), "a second new frame in one VBLANK is held: %s, %d",
              ace_rate_name(d.stable), ace_det_holds(&d));
        (void)ace_det_flip(&d, vc, 1);
        CHECK(d.stable == ACE_RATE_K2 && !ace_det_holds(&d), "a third new frame in one VBLANK is not held: %s, %d",
              ace_rate_name(d.stable), ace_det_holds(&d));
        vc += 3;
        (void)ace_det_flip(&d, vc, 1);
        CHECK(d.stable == ACE_RATE_K2 && ace_det_holds(&d), "a late 30 Hz frame is held: %s, %d",
              ace_rate_name(d.stable), ace_det_holds(&d));
        for (size_t r = 0; r < sizeof(rates) / sizeof(rates[0]); r++) {
            ace_det_reset(&d);
            vc = 1000;
            (void)det_run(&d, &vc, rates[r].g, rates[r].n, 400);
            CHECK(ace_det_holds(&d) == (rates[r].want == ACE_RATE_K2), "only a steady 30 Hz is held: %s, %d",
                  ace_rate_name(rates[r].want), ace_det_holds(&d));
        }
    }
    /* A catch-up frame is held (#2341): one that comes less than two VBLANKs after a late frame,
     * itself three VBLANKs or more after its predecessor, puts the title back on a 30 Hz pace. A
     * frame that comes as soon after the catch-up runs ahead and is not held. */
    {
        ace_det_reset(&d);
        vc = 1000;
        (void)det_run(&d, &vc, k2, 1, 400);
        vc += 3;
        (void)ace_det_flip(&d, vc, 1);
        vc += 1;
        (void)ace_det_flip(&d, vc, 1);
        CHECK(d.stable == ACE_RATE_K2 && ace_det_holds(&d), "a frame one VBLANK after a late one is held: %s, %d",
              ace_rate_name(d.stable), ace_det_holds(&d));
        vc += 1;
        (void)ace_det_flip(&d, vc, 1);
        CHECK(d.stable == ACE_RATE_K2 && !ace_det_holds(&d),
              "the frame one VBLANK after a catch-up is not held: %s, %d", ace_rate_name(d.stable), ace_det_holds(&d));
        vc += 3;
        (void)ace_det_flip(&d, vc, 1);
        (void)ace_det_flip(&d, vc, 1);
        CHECK(d.stable == ACE_RATE_K2 && ace_det_holds(&d),
              "a second new frame in a late frame's VBLANK is held: %s, %d", ace_rate_name(d.stable),
              ace_det_holds(&d));
        /* Intervals that alternate 3 and 1 are a 30 Hz pace throughout. */
        ace_det_reset(&d);
        vc = 1000;
        (void)det_run(&d, &vc, k2, 1, 400);
        int held = 0, moved = 0;
        for (int i = 0; i < 64; i++) {
            vc += (i % 2) ? 1u : 3u;
            moved |= ace_det_flip(&d, vc, 1);
            held += ace_det_holds(&d);
        }
        CHECK(!moved && d.stable == ACE_RATE_K2 && held == 64, "3,1 alternating holds every frame: %s, %d of 64",
              ace_rate_name(d.stable), held);
    }
    /* An early frame, then a late one (#2341): intervals that repeat 2, 1, 3 or 2, 2, 1, 3
     * average two VBLANKs, so the class reads 30 for as long as they last, and no two short
     * intervals come in a row, so every frame is held. 96 frames are 32 and 24 turns of the two
     * patterns and three class windows. */
    {
        static const uint8_t early_late[] = {2, 1, 3}, on_early_late[] = {2, 2, 1, 3};
        struct { const uint8_t *g; size_t n; const char *name; } paces[] = {
            { early_late, 3, "2,1,3" }, { on_early_late, 4, "2,2,1,3" },
        };
        for (size_t p = 0; p < sizeof(paces) / sizeof(paces[0]); p++) {
            ace_det_reset(&d);
            vc = 1000;
            (void)det_run(&d, &vc, k2, 1, 400);
            int held = 0, moved = 0;
            for (size_t i = 0; i < 96; i++) {
                vc += paces[p].g[i % paces[p].n];
                moved |= ace_det_flip(&d, vc, 1);
                held += ace_det_holds(&d);
            }
            CHECK(!moved && d.stable == ACE_RATE_K2 && held == 96, "%s repeating holds every frame: %s, %d of 96",
                  paces[p].name, ace_rate_name(d.stable), held);
        }
    }
    /* A static stretch (#2341). The first frame after it is held whatever the frame before the
     * stretch was: here that one ran ahead, the second of two frames flipped one VBLANK apart.
     * The first frame's own interval is the long one, so a frame one VBLANK after it is the
     * first short interval and is held, and the one after that is not. */
    {
        ace_det_reset(&d);
        vc = 1000;
        (void)det_run(&d, &vc, k2, 1, 400);
        vc += 1;
        (void)ace_det_flip(&d, vc, 1);
        vc += 1;
        (void)ace_det_flip(&d, vc, 1);
        CHECK(!ace_det_holds(&d), "the frame before the stretch runs ahead: %d", ace_det_holds(&d));
        for (int i = 1; i <= 40; i++) (void)ace_det_flip(&d, vc + (uint32_t)i, 0);
        CHECK(d.stable == ACE_RATE_STATIC, "40 VBLANKs with no new frame read static: %s", ace_rate_name(d.stable));
        vc += 42;
        (void)ace_det_flip(&d, vc, 1);
        CHECK(d.stable == ACE_RATE_K2 && ace_det_holds(&d),
              "the first frame after a static stretch is held, though the one before it ran ahead: %s, %d",
              ace_rate_name(d.stable), ace_det_holds(&d));
        vc += 1;
        (void)ace_det_flip(&d, vc, 1);
        CHECK(d.stable == ACE_RATE_K2 && ace_det_holds(&d),
              "a frame one VBLANK after the first frame back is held: %s, %d", ace_rate_name(d.stable),
              ace_det_holds(&d));
        vc += 1;
        (void)ace_det_flip(&d, vc, 1);
        CHECK(d.stable == ACE_RATE_K2 && !ace_det_holds(&d), "the frame one VBLANK after that is not held: %s, %d",
              ace_rate_name(d.stable), ace_det_holds(&d));
    }
}

/* C4's feed: a flip is new when its target was drawn since its own previous flip, and two
 * flips of the same slot are both seen (the feed sits before the presenter's slot rule). */
static void cell_feed(void) {
    AceReadoutView v;
    (void)ace_init_spec(k_good, NULL);
    uint64_t ns = 0;
    /* Single buffer, 30 Hz: drawn every other VBLANK, flipped every VBLANK. */
    for (uint32_t vc = 1; vc <= 601; vc++) {
        if (vc % 2 == 0) ace_note_target_draw(0x0u);
        ns += 16683333u;
        ace_note_display_vblank(1, 1);
        (void)ace_flip(0x0u, 0x22000u, vc, ns);
    }
    CHECK(ace_rate_stable() == ACE_RATE_K2, "single-buffered 30 Hz: %s", ace_rate_name(ace_rate_stable()));
    CHECK(ace_readout_view(&v) && strcmp(v.text, "100%  30 FPS") == 0, "readout '%s'", v.text);
    /* The clock keeps up while the cadence detector still has the previous
     * 30 FPS phase in its ring at the start of a 20 FPS scene. */
    for (uint32_t vc = 602; vc <= 661; vc++) {
        if (vc % 3 == 0) ace_note_target_draw(0x0u);
        ns += 16683333u;
        ace_note_display_vblank(1, 1);
        (void)ace_flip(0x0u, 0x22000u, vc, ns);
    }
    CHECK(ace_rate_stable() != ACE_RATE_K3,
          "cadence has not settled to K3: %s", ace_rate_name(ace_rate_stable()));
    CHECK(ace_readout_view(&v) && !v.pc_limited && strcmp(v.text, "100%  20 FPS") == 0,
          "an on-time display clock through a cadence transition: '%s'", v.text);
    /* Double buffer, 60 Hz with every other flip landing in the slot of the one before. */
    (void)ace_init_spec(k_good, NULL);
    ns = 0;
    uint32_t vc = 1;
    for (int i = 0; i < 600; i++) {
        uint32_t fb = (i & 1) ? 0x88000u : 0x0u;
        ace_note_target_draw(fb);
        if (i % 16 == 7) { /* two flips share a slot, the next slot has none */ }
        else vc++;
        ns += 16683333u;
        (void)ace_flip(fb, 0x22000u, vc, ns);
    }
    CHECK(ace_rate_stable() == ACE_RATE_K1, "double-buffered 60 Hz with shared slots: %s",
          ace_rate_name(ace_rate_stable()));
    /* A latched flip of a target whose draws are not submitted yet is still new: the count is
     * taken when the draw is recorded, not when it is submitted. */
    (void)ace_init_spec(k_good, NULL);
    CHECK(ace_flip(0x44000u, 0x22000u, 1u, 0u) == 1, "a first flip is new");
    CHECK(ace_flip(0x44000u, 0x22000u, 2u, 0u) == 0, "an undrawn re-flip is not new");
    ace_note_target_draw(0x44000u);
    CHECK(ace_flip(0x44000u, 0x22000u, 3u, 0u) == 1, "a recorded draw makes the next flip new");
    ace_note_vram_write(0x50000u, 64u);
    CHECK(ace_flip(0x44000u, 0x22000u, 4u, 0u) == 1, "a CPU write inside the buffer makes it new");
    ace_note_vram_write(0x66000u, 64u);
    CHECK(ace_flip(0x44000u, 0x22000u, 5u, 0u) == 0, "a CPU write past the buffer does not");
    AceCounters n;
    ace_counters(&n);
    CHECK(n.flips == 5 && n.new_frames == 3 && n.draws == 2, "counters %llu %llu %llu",
          (unsigned long long)n.flips, (unsigned long long)n.new_frames, (unsigned long long)n.draws);
}

/* ---- C5: the speed readout ------------------------------------------------------------------ */

static AceWindow window(uint32_t frames, uint32_t vblanks) {
    AceWindow w = {0};
    w.wall_ns = 1001000000ull;
    w.new_frames = frames;
    w.display_vblanks = vblanks;
    w.display_clock_valid = 1;
    return w;
}

/* Smooth motion is never off without saying so: with it on, the readout ends with SMOOTH n, or
 * SMOOTH OFF in a window it showed no in-between in. n is what moved: the real pictures that
 * reached the screen, plus each in-between by its measured motion weight. */
static void cell_readout_smooth(void) {
    AceReadoutView v;
    AceWindow w;

    w = window(30, 60u);
    w.smooth = 1;
    w.betweens = 30;
    w.shown = 60;
    w.motion_milli = 30000;
    ace_readout_judge(&w, &v);
    CHECK(v.smooth_on && v.shown_fps > 59.9 && v.motion_fps > 59.9 &&
              strcmp(v.text, "100%  30 FPS  SMOOTH 60") == 0,
          "smooth engaged: '%s'", v.text);
    /* Sixty presents a second whose in-betweens all repeat the old frame: 30 pictures moved. */
    w.motion_milli = 0;
    ace_readout_judge(&w, &v);
    CHECK(v.shown_fps > 59.9 && v.motion_fps > 29.9 && v.motion_fps < 30.1 &&
              strcmp(v.text, "100%  30 FPS  SMOOTH 30") == 0,
          "in-betweens that repeat the old frame: '%s'", v.text);
    /* In-betweens that carry a sixteenth of what changes add two pictures, not thirty. */
    w.motion_milli = 30u * 64u;
    ace_readout_judge(&w, &v);
    CHECK(strcmp(v.text, "100%  30 FPS  SMOOTH 32") == 0, "in-betweens that move little: '%s'", v.text);
    /* Weights read late land in the next window: a window of 2 in-betweens credited with 5 in-betweens'
     * worth of motion still moves no more than the 60 pictures it showed. */
    w.betweens = 2;
    w.motion_milli = 5000;
    ace_readout_judge(&w, &v);
    CHECK(v.motion_fps < 60.1 && strcmp(v.text, "100%  30 FPS  SMOOTH 60") == 0,
          "late weights credit no more motion than the window showed: '%s' (%.2f)", v.text, v.motion_fps);
    /* A 60 FPS scene: nothing to add, and the readout says it added nothing. */
    w = window(60, 60u);
    w.smooth = 1;
    ace_readout_judge(&w, &v);
    CHECK(v.smooth_on && strcmp(v.text, "100%  60 FPS  SMOOTH OFF") == 0, "60 FPS scene: '%s'", v.text);
    /* A PC that cannot keep up: uneven frames get no in-between. */
    w = window(26u, 52u);
    w.smooth = 1;
    ace_readout_judge(&w, &v);
    CHECK(strcmp(v.text, "\xE2\x96\xB2 86%  26 FPS  DEVICE LIMITED  SMOOTH OFF") == 0,
          "PC limited: '%s'", v.text);
    /* Part of a second engaged: the count is what reached the screen. */
    w = window(30, 60u);
    w.smooth = 1;
    w.betweens = 12;
    w.shown = 42;
    w.motion_milli = 12000;
    ace_readout_judge(&w, &v);
    CHECK(strcmp(v.text, "100%  30 FPS  SMOOTH 42") == 0, "part engaged: '%s'", v.text);
    /* Flips whose present was dropped are not pictures on the screen: 30 new frames and 20
     * in-betweens, but only 37 pictures. */
    w = window(30, 60u);
    w.smooth = 1;
    w.betweens = 20;
    w.shown = 37;
    w.motion_milli = 20000;
    ace_readout_judge(&w, &v);
    CHECK(v.shown_fps > 36.9 && v.shown_fps < 37.1 && strcmp(v.text, "100%  30 FPS  SMOOTH 37") == 0,
          "pictures that reached the screen: '%s'", v.text);
    /* Smooth motion off: the text is as before. */
    w = window(30, 60u);
    ace_readout_judge(&w, &v);
    CHECK(!v.smooth_on && strcmp(v.text, "100%  30 FPS") == 0, "smooth off: '%s'", v.text);

    /* The feed: a 30 Hz run with smooth motion asked for counts the pictures that reached the
     * screen, each in-between and held frame the presenter accepted, and weighs each in-between
     * by its measurement. Here every in-between shows the changing content half-way. */
    (void)ace_init_spec("v1;tier=enhanced;af=16;text=on;readout=on;notice=on;wide=off;smooth=x2;sas=off;tess=off;twin=off",
                        NULL);
    uint64_t ns = 0;
    for (uint32_t vc = 1; vc <= 600; vc++) {
        if (vc % 2 == 0) ace_note_target_draw(0x0u);
        ns += 16683333u;
        ace_note_display_vblank(1, 1);
        (void)ace_flip(0x0u, 0x22000u, vc, ns);
        if (ace_smooth_take() == ACE_SHOW_BETWEEN) {
            ace_smooth_shown_between(ns);
            ace_smooth_note_present(ACE_PRESENT_BETWEEN, ns);
            ace_smooth_note_motion(4000u, 1900u, 1900u, 90000u, 90000u, 0u);
        } else {
            ace_smooth_note_present(ACE_PRESENT_REAL, ns);   /* the held frame, re-flipped */
        }
    }
    CHECK(ace_readout_view(&v) && strcmp(v.text, "100%  30 FPS  SMOOTH 60") == 0,
          "fed 30 Hz with smooth motion: '%s'", v.text);
    /* The same presents, but every in-between repeats the old frame over what changes: the
     * readout says 30, though sixty pictures a second reached the screen. */
    (void)ace_init_spec("v1;tier=enhanced;af=16;text=on;readout=on;notice=on;wide=off;smooth=x2;sas=off;tess=off;twin=off",
                        NULL);
    ns = 0;
    for (uint32_t vc = 1; vc <= 600; vc++) {
        if (vc % 2 == 0) ace_note_target_draw(0x0u);
        ns += 16683333u;
        ace_note_display_vblank(1, 1);
        (void)ace_flip(0x0u, 0x22000u, vc, ns);
        if (ace_smooth_take() == ACE_SHOW_BETWEEN) {
            ace_smooth_shown_between(ns);
            ace_smooth_note_present(ACE_PRESENT_BETWEEN, ns);
            ace_smooth_note_motion(4000u, 4000u, 0u, 0u, 180000u, 0u);
        } else {
            ace_smooth_note_present(ACE_PRESENT_REAL, ns);
        }
    }
    CHECK(ace_readout_view(&v) && v.shown_fps > 59.0 && strcmp(v.text, "100%  30 FPS  SMOOTH 30") == 0,
          "fed 30 Hz, in-betweens that repeat the old frame: '%s' (%.1f shown)", v.text, v.shown_fps);
    /* The same, but the presenter drops the present of every fourth VBLANK (an in-between on
     * its flip, or a held frame): the readout counts what reached the screen, not every flip. */
    (void)ace_init_spec("v1;tier=enhanced;af=16;text=on;readout=on;notice=on;wide=off;smooth=x2;sas=off;tess=off;twin=off",
                        NULL);
    ns = 0;
    for (uint32_t vc = 1; vc <= 600; vc++) {
        if (vc % 2 == 0) ace_note_target_draw(0x0u);
        ns += 16683333u;
        ace_note_display_vblank(1, 1);
        (void)ace_flip(0x0u, 0x22000u, vc, ns);
        int between = ace_smooth_take() == ACE_SHOW_BETWEEN;
        if (between) ace_smooth_shown_between(ns);
        if (vc % 4 == 0) continue;                               /* dropped: never noted */
        ace_smooth_note_present(between ? ACE_PRESENT_BETWEEN : ACE_PRESENT_REAL, ns);
        if (between) ace_smooth_note_motion(4000u, 1900u, 1900u, 90000u, 90000u, 0u);
    }
    CHECK(ace_readout_view(&v) && v.shown_fps > 40.0 && v.shown_fps < 50.0 &&
              strcmp(v.text, "100%  30 FPS  SMOOTH 45") == 0,
          "fed 30 Hz, some presents dropped: '%s'", v.text);
    /* The same with no in-between shown (no GPU for it): SMOOTH OFF. */
    (void)ace_init_spec("v1;tier=enhanced;af=16;text=on;readout=on;notice=on;wide=off;smooth=x2;sas=off;tess=off;twin=off",
                        NULL);
    ns = 0;
    for (uint32_t vc = 1; vc <= 600; vc++) {
        if (vc % 2 == 0) ace_note_target_draw(0x0u);
        ns += 16683333u;
        ace_note_display_vblank(1, 1);
        (void)ace_flip(0x0u, 0x22000u, vc, ns);
        (void)ace_smooth_take();
        ace_smooth_note_present(ACE_PRESENT_REAL, ns);
    }
    CHECK(ace_readout_view(&v) && strcmp(v.text, "100%  30 FPS  SMOOTH OFF") == 0,
          "fed 30 Hz, no in-between shown: '%s'", v.text);
}

static void cell_readout(void) {
    AceReadoutView v;
    static const uint32_t cadence[] = {15u, 20u, 30u, 60u};
    for (size_t i = 0; i < sizeof(cadence) / sizeof(cadence[0]); ++i) {
        AceWindow w = window(cadence[i], 60u);
        char want[24];
        snprintf(want, sizeof(want), "100%%  %u FPS", cadence[i]);
        ace_readout_judge(&w, &v);
        CHECK(!v.pc_limited && v.speed_pct == 100 && strcmp(v.text, want) == 0,
              "on-time display clock at cadence %u: '%s'", cadence[i], v.text);
    }

    AceWindow w = window(20u, 59u);
    ace_readout_judge(&w, &v);
    CHECK(!v.pc_limited && strcmp(v.text, "100%  20 FPS") == 0,
          "one display edge of sampling uncertainty: '%s'", v.text);
    w.display_vblanks = 61u;
    ace_readout_judge(&w, &v);
    CHECK(!v.pc_limited && v.speed_pct == 100, "one edge ahead also reads full speed: '%s'", v.text);
    w.display_vblanks = 42u;
    ace_readout_judge(&w, &v);
    CHECK(v.pc_limited && v.speed_pct == 70 &&
          strcmp(v.text, "\xE2\x96\xB2 70%  20 FPS  DEVICE LIMITED") == 0,
          "delay on the display clock with the same game FPS: '%s'", v.text);
    w.display_clock_valid = 0;
    ace_readout_judge(&w, &v);
    CHECK(!v.pc_limited && v.speed_pct == 0 && strcmp(v.text, "\xE2\x80\x94 20 FPS") == 0,
          "masked or unpaced clock has no slowdown verdict: '%s'", v.text);
}

static void cell_readout_clock_boundaries(void) {
    AceReadoutView v;
    (void)ace_init_spec(k_good, NULL);
    for (uint32_t vc = 0; vc <= 120u; vc++) {
        ace_note_display_vblank(1, 1);
        if (vc == 30u) ace_note_display_masked();
        if (vc % 3u == 0) ace_note_target_draw(0u);
        (void)ace_flip(0u, 0x22000u, vc, (uint64_t)vc * 1001000000ull / 60u);
        if (vc == 60u)
            CHECK(ace_readout_view(&v) && !v.pc_limited &&
                  strcmp(v.text, "\xE2\x80\x94 20 FPS") == 0,
                  "masked display window shows FPS only: '%s'", v.text);
    }
    CHECK(ace_readout_view(&v) && strcmp(v.text, "100%  20 FPS") == 0,
          "an unmasked window restores the speed readout: '%s'", v.text);
    ace_pause_readout();
    CHECK(!ace_readout_view(&v), "pause discards its partial window");
    ace_note_display_vblank(1, 1);
    (void)ace_flip(0u, 0x22000u, 121u, 8000000000ull);
    CHECK(!ace_readout_view(&v), "elapsed pause time cannot trigger a verdict on resume");
    ace_note_display_vblank(0, 1);
    (void)ace_flip(0u, 0x22000u, 122u, 8000000000ull);
    for (uint32_t vc = 123u; vc <= 182u; vc++) {
        ace_note_display_vblank(0, 1);
        if ((vc - 122u) % 3u == 0) ace_note_target_draw(0u);
        (void)ace_flip(0u, 0x22000u, vc, 8000000000ull + (uint64_t)(vc - 122u) * 1001000000ull / 60u);
    }
    CHECK(ace_readout_view(&v) && !v.pc_limited && strcmp(v.text, "\xE2\x80\x94 20 FPS") == 0,
          "unpaced display window shows FPS only: '%s'", v.text);
}

static void cell_readout_gpu_limited(void) {
    AceReadoutView v;
    AceWindow w = window(20u, 42u);
    uint64_t behind = ace_readout_behind_ns(&w);
    CHECK(behind == 300300000u, "18 missing episodes account for %llu ns",
          (unsigned long long)behind);

    w.gpu_wait_ns = behind;
    ace_readout_judge(&w, &v);
    CHECK(v.pc_limited && v.gpu_limited &&
          strcmp(v.text, "\xE2\x96\xB2 70%  20 FPS  GPU LIMITED") == 0,
          "GPU waits cover the clock shortfall: '%s'", v.text);
    w.gpu_wait_ns = behind - 1u;
    ace_readout_judge(&w, &v);
    CHECK(v.pc_limited && !v.gpu_limited &&
          strcmp(v.text, "\xE2\x96\xB2 70%  20 FPS  DEVICE LIMITED") == 0,
          "waits one nanosecond short leave DEVICE LIMITED: '%s'", v.text);

    w.display_vblanks = 60u;
    w.gpu_wait_ns = 600000000ull;
    ace_readout_judge(&w, &v);
    CHECK(!v.pc_limited && !v.gpu_limited && strcmp(v.text, "100%  20 FPS") == 0,
          "waits without a display-clock shortfall do not warn: '%s'", v.text);
}

/* The feed: ace_note_gpu_wait reaches the window ace_flip judges, and the report counts the second
 * among both gpu_limited_seconds and pc_limited_seconds. With Enhanced off it counts nothing.
 *
 * MUTANT: ace_note_gpu_wait adds nothing -- the slow second reads DEVICE LIMITED and the report 0.
 * MUTANT: the window keeps its GPU waits after it is judged -- the on-time second after it,
 *   with no waits of its own, still carries 300 ms and the counter grows on. */
/* The number the report gives `key` ("key": N), or -1 when the key is not there. */
static long long report_count(const char *json, const char *key) {
    char want[64];
    snprintf(want, sizeof(want), "\"%s\": ", key);
    const char *at = strstr(json, want);
    if (!at || at[strlen(want)] < '0' || at[strlen(want)] > '9') return -1;
    at += strlen(want);
    long long n = 0;
    while (*at >= '0' && *at <= '9' && n < 1000000000ll) n = n * 10 + (*at++ - '0');
    return n;
}

static void cell_readout_gpu_feed(void) {
    AceReadoutView v;
    AceCounters c;
    char json[ACE_REPORT_MAX];
    (void)ace_init_spec(k_good, NULL);
    uint64_t ns = 0;
    uint32_t vc = 1;
    for (; vc <= 300; vc++) {             /* five seconds at 30 FPS: the class settles at 30 Hz */
        if (vc % 2 == 0) ace_note_target_draw(0x0u);
        ns += 16683333u;
        ace_note_display_vblank(1, 1);
        (void)ace_flip(0x0u, 0x22000u, vc, ns);
    }
    CHECK(ace_readout_view(&v) && strcmp(v.text, "100%  30 FPS") == 0, "before: '%s'", v.text);
    /* Each new frame comes after three host periods, with two actual service episodes
     * and 20 ms of GPU waits. The display has fallen one period behind on each frame. */
    uint64_t end_ns = ns + 1100000000ull;
    while (ns < end_ns) {
        ace_note_target_draw(0x0u);
        ace_note_gpu_wait(20000000u);
        ace_note_display_vblank(1, 1);
        ace_note_display_vblank(1, 1);
        vc += 3u;
        ns += 3u * 16683333u;
        (void)ace_flip(0x0u, 0x22000u, vc, ns);
    }
    CHECK(ace_readout_view(&v) && v.gpu_limited && strstr(v.text, "GPU LIMITED") != NULL,
          "a second waiting on the GPU: '%s'", v.text);
    ace_counters(&c);
    CHECK(c.gpu_wait_ns >= 20000000ull * 20u, "the counter holds the waits: %llu",
          (unsigned long long)c.gpu_wait_ns);
    CHECK(ace_report_json(json, sizeof(json)) > 0 && report_count(json, "gpu_limited_seconds") > 0 &&
              report_count(json, "pc_limited_seconds") > 0,
          "the report counts the GPU LIMITED second in both:\n%s", json);
    for (uint32_t end = vc + 150; vc < end; vc++) {    /* back on time, no waits */
        if (vc % 2 == 0) ace_note_target_draw(0x0u);
        ns += 16683333u;
        ace_note_display_vblank(1, 1);
        (void)ace_flip(0x0u, 0x22000u, vc, ns);
    }
    CHECK(ace_readout_view(&v) && !v.pc_limited && !v.gpu_limited, "on time again: '%s'", v.text);

    /* Enhanced off: nothing is counted. */
    (void)ace_init_spec("off", NULL);
    ace_note_gpu_wait(5000000u);
    ace_counters(&c);
    CHECK(c.gpu_wait_ns == 0, "with Enhanced off the wait is not counted: %llu", (unsigned long long)c.gpu_wait_ns);
}

/* A window the readout marks can be longer than a second when flips are late; the report gives the
 * time it covered, not one second a window (#3667), to the nearest second. */
static void cell_limited_seconds_cover_long_windows(void) {
    static const struct { uint64_t window_ns, gpu_wait_ns; long long gpu, pc; const char *what; } want[] = {
        { 3000000000ull, 3000000000ull, 3, 3, "one GPU LIMITED window of three seconds" },
        { 3000000000ull, 0ull, 3, 6, "then one DEVICE LIMITED window of three seconds" },
        { 1400000000ull, 0ull, 3, 7, "then one of 1.4 seconds (7.4 in all)" },
        { 1200000000ull, 1200000000ull, 4, 9, "then a GPU LIMITED one of 1.2 seconds (4.2 and 8.6)" },
    };
    char json[ACE_REPORT_MAX];
    (void)ace_init_spec(k_good, NULL);
    uint64_t ns = 1000000000ull;
    uint32_t vc = 1u;
    ace_note_display_vblank(1, 1);
    ace_note_target_draw(0x0u);
    (void)ace_flip(0x0u, 0x22000u, vc, ns);
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        for (int v = 0; v < 30; v++) ace_note_display_vblank(1, 1);   /* half a second of the display clock */
        if (want[i].gpu_wait_ns) ace_note_gpu_wait(want[i].gpu_wait_ns);
        ace_note_target_draw(0x0u);
        ns += want[i].window_ns;
        vc += 30u;
        (void)ace_flip(0x0u, 0x22000u, vc, ns);
        CHECK(ace_report_json(json, sizeof(json)) > 0 && report_count(json, "gpu_limited_seconds") == want[i].gpu &&
                  report_count(json, "pc_limited_seconds") == want[i].pc,
              "limited-seconds: %s: want %lld and %lld:\n%s", want[i].what, want[i].gpu, want[i].pc, json);
    }
    (void)ace_init_spec("off", NULL);
}

/* ---- the per-run report --------------------------------------------------------------------- */

/* Fast forward (ENHANCEMENT_CONTRACT.md section 10.15) hides the readout
 * and judges no windows until a full second at normal speed. */
static void cell_fast_forward(void) {
    AceReadoutView v;
    AceCounters c0, c1;
    char json[ACE_REPORT_MAX];
    (void)ace_init_spec(k_good, NULL);
    uint64_t ns = 0;
    uint32_t vc = 1;
    for (; vc <= 300; vc++) {
        if (vc % 2 == 0) ace_note_target_draw(0x0u);
        ns += 16683333u;
        ace_note_display_vblank(1, 1);
        (void)ace_flip(0x0u, 0x22000u, vc, ns);
    }
    CHECK(ace_readout_view(&v) && strcmp(v.text, "100%  30 FPS") == 0, "before fast forward '%s'", v.text);
    ace_counters(&c0);
    ace_note_fast_forward(1);
    CHECK(!ace_readout_view(&v), "the readout hides while fast forward runs");
    for (uint32_t end = vc + 900; vc < end; vc++) {
        if (vc % 2 == 0) ace_note_target_draw(0x0u);
        ns += 16683333u / 3u;
        if (vc % 10 != 0) ace_note_display_vblank(1, 1);
        (void)ace_flip(0x0u, 0x22000u, vc, ns);
    }
    ace_counters(&c1);
    CHECK(!ace_readout_view(&v), "five seconds of fast forward judge no window");
    CHECK(c1.windows == c0.windows, "fast forward adds no window (%llu to %llu)",
          (unsigned long long)c0.windows, (unsigned long long)c1.windows);
    ace_note_fast_forward(0);
    for (uint32_t end = vc + 30; vc < end; vc++) {
        if (vc % 2 == 0) ace_note_target_draw(0x0u);
        ns += 16683333u;
        ace_note_display_vblank(1, 1);
        (void)ace_flip(0x0u, 0x22000u, vc, ns);
    }
    CHECK(!ace_readout_view(&v), "half a second after fast forward the readout is still hidden");
    for (uint32_t end = vc + 60; vc < end; vc++) {
        if (vc % 2 == 0) ace_note_target_draw(0x0u);
        ns += 16683333u;
        ace_note_display_vblank(1, 1);
        (void)ace_flip(0x0u, 0x22000u, vc, ns);
    }
    CHECK(ace_readout_view(&v) && strcmp(v.text, "100%  30 FPS") == 0,
          "a full second at normal speed brings the readout back: '%s'", v.text);
    CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"pc_limited_seconds\": 0\n"),
          "fast forward adds no DEVICE LIMITED second to the report:\n%s", json);
}

/* Smooth motion under fast forward (ENHANCEMENT_CONTRACT 10.6, 10.15): no in-between is made
 * while it runs, every new frame is shown and kept, and the first new frame after it gets its
 * in-between again, made of the frame kept last. */
static void cell_fast_forward_smooth(void) {
    AcePaceStats st0, st1;
    (void)ace_init_spec("v1;tier=enhanced;af=16;text=on;readout=on;notice=on;wide=off;smooth=x2;sas=off;tess=off;twin=off",
                        NULL);
    uint64_t ns = 0;
    uint32_t vc = 1, betweens = 0, keeps = 0, reals = 0, k2_frames = 0;
    for (; vc <= 300; vc++) {
        if (vc % 2 == 0) ace_note_target_draw(0x0u);
        ns += 16683333u;
        (void)ace_flip(0x0u, 0x22000u, vc, ns);
        if (vc % 2 == 0 && ace_rate_stable() == ACE_RATE_K2) k2_frames++;
        AceShow show = ace_smooth_take();
        if (show == ACE_SHOW_BETWEEN) {
            ace_smooth_shown_between(ns);
            ace_smooth_note_present(ACE_PRESENT_BETWEEN, ns);
            betweens++;
        } else {
            ace_smooth_note_present(ACE_PRESENT_REAL, ns);
        }
    }
    /* The detector holds 30 once its window is full (ACE_DET_WINDOW intervals of two VBLANKs)
     * and has agreed for ACE_DET_ENTER_VBLANKS; from then on every new frame is an in-between. */
    CHECK(ace_rate_stable() == ACE_RATE_K2 && betweens == k2_frames &&
              k2_frames >= (300u - 2u * ACE_DET_WINDOW - ACE_DET_ENTER_VBLANKS) / 2u,
          "30 Hz at normal speed makes an in-between of every new frame once 30 is held (%u of %u)",
          betweens, k2_frames);
    ace_pace_stats(&st0);
    ace_note_fast_forward(1);
    betweens = 0;
    for (uint32_t end = vc + 900; vc < end; vc++) {
        int new_frame = vc % 2 == 0;
        if (new_frame) ace_note_target_draw(0x0u);
        ns += 16683333u / 3u;
        (void)ace_flip(0x0u, 0x22000u, vc, ns);
        AceShow show = ace_smooth_take();
        if (show == ACE_SHOW_BETWEEN) betweens++;
        else if (show == ACE_SHOW_KEEP) keeps++;
        else if (new_frame) reals++;
        ace_smooth_note_present(ACE_PRESENT_REAL, ns);
    }
    ace_pace_stats(&st1);
    CHECK(betweens == 0u && st1.kind[ACE_PRESENT_BETWEEN] == st0.kind[ACE_PRESENT_BETWEEN],
          "fast forward makes no in-between (%u taken, %llu to %llu shown)", betweens,
          (unsigned long long)st0.kind[ACE_PRESENT_BETWEEN], (unsigned long long)st1.kind[ACE_PRESENT_BETWEEN]);
    CHECK(keeps == 450u && reals == 0u, "fast forward shows and keeps every new frame (%u kept, %u not)", keeps,
          reals);
    ace_note_fast_forward(0);
    if (vc % 2 != 0) {
        ns += 16683333u;
        (void)ace_flip(0x0u, 0x22000u, vc++, ns);
        (void)ace_smooth_take();
    }
    ace_note_target_draw(0x0u);
    ns += 16683333u;
    (void)ace_flip(0x0u, 0x22000u, vc++, ns);
    CHECK(ace_smooth_take() == ACE_SHOW_BETWEEN,
          "the first new frame after fast forward gets its in-between from the frame kept last");
}

/* Fast forward starts while a frame is held after a busy display: the frame owed at VBLANK 299
 * is shown at flip 300, and frame 300 is held. Its present comes due at the first VBLANK of
 * fast forward and finds the display busy, so it is owed when the first new frame arrives. With
 * the display busy at every VBLANK, that frame supersedes the owed one and every new frame is
 * shown and kept as it comes; none is held, owed or presented late. The title flips only its
 * new frames, so the held frame's present is the VBLANK between flips. */
static void cell_fast_forward_owed(void) {
    AcePaceStats st0, st1;
    (void)ace_init_spec("v1;tier=enhanced;af=16;text=on;readout=on;notice=on;wide=off;smooth=x2;sas=off;tess=off;twin=off",
                        NULL);
    uint64_t ns = 0;
    uint32_t vc = 1, owed = 0, keeps = 0, betweens = 0, others = 0, due = 0;
    for (; vc <= 300; vc++) {
        ns += 16683333u;
        if (vc % 2 != 0) {
            if (ace_smooth_vblank(vc)) {
                if (vc == 299) ace_smooth_held_missed(1);   /* busy: the held frame is owed */
                else ace_smooth_note_present(ACE_PRESENT_HELD, ns);
            }
            continue;
        }
        ace_note_target_draw(0x0u);
        (void)ace_flip(0x0u, 0x22000u, vc, ns);
        AceShow show = ace_smooth_take();
        if (show == ACE_SHOW_BETWEEN) {
            ace_smooth_shown_between(ns);
            ace_smooth_note_present(ACE_PRESENT_BETWEEN, ns);
        } else if (show == ACE_SHOW_OWED) {
            ace_smooth_shown_owed(ns);
            ace_smooth_note_present(ACE_PRESENT_HELD, ns);
        } else {
            ace_smooth_note_present(ACE_PRESENT_REAL, ns);
        }
    }
    ace_pace_stats(&st0);
    CHECK(ace_rate_stable() == ACE_RATE_K2 && st0.busy == 1u && ace_smooth_vblank(vc),
          "a frame is held and due when fast forward starts, after one busy VBLANK (busy %llu)",
          (unsigned long long)st0.busy);
    CHECK(ace_smooth_holds_newest(), "the held frame is the newest one flipped");
    ace_note_fast_forward(1);
    for (uint32_t end = vc + 900; vc < end; vc++) {
        ns += 16683333u / 3u;
        if (vc % 2 != 0) {
            if (ace_smooth_vblank(vc)) {
                due++;
                ace_smooth_held_missed(1);                   /* the display is busy */
            }
            continue;
        }
        ace_note_target_draw(0x0u);
        (void)ace_flip(0x0u, 0x22000u, vc, ns);
        CHECK(!ace_smooth_holds_newest(), "a newer frame no present took yet is not the held one (vblank %u)", vc);
        AceShow show = ace_smooth_take();
        if (show == ACE_SHOW_OWED) {
            owed++;
            ace_smooth_shown_owed(ns);
            ace_smooth_note_present(ACE_PRESENT_HELD, ns);
            continue;
        }
        if (show == ACE_SHOW_BETWEEN) {
            betweens++;
            ace_smooth_shown_between(ns);
            ace_smooth_note_present(ACE_PRESENT_BETWEEN, ns);
            continue;
        }
        if (show == ACE_SHOW_KEEP) keeps++;
        else others++;
        ace_smooth_note_present(ACE_PRESENT_REAL, ns);
    }
    ace_pace_stats(&st1);
    /* The held frame is due at the one VBLANK before the first new frame; busy, it is owed. */
    CHECK(owed == 0u && betweens == 0u && others == 0u && keeps == 450u && due == 1u,
          "fast forward from an owed frame shows and keeps every new frame (%u kept, %u owed, %u "
          "in-betweens, %u other, %u held presents due)", keeps, owed, betweens, others, due);
    CHECK(st1.superseded == st0.superseded + 1u && st1.busy == st0.busy + 1u &&
              st1.kind[ACE_PRESENT_HELD] == st0.kind[ACE_PRESENT_HELD],
          "the owed frame is superseded once and no new frame is held or owed "
          "(superseded %llu to %llu, busy %llu to %llu)",
          (unsigned long long)st0.superseded, (unsigned long long)st1.superseded,
          (unsigned long long)st0.busy, (unsigned long long)st1.busy);
    ace_note_fast_forward(0);
}

/* A part's exit stamp (ace_set_exit_report): ace_finish runs it, so it prints on the
   SR_EXIT_AT_VBLANK path that skips the renderer's shutdown. */
/* ---- movie captions (contract section 10.28): the file and the pictures a cue covers ---------- */
#define CAP_BR "\\" "n"   /* a cue's own line break: a backslash and an n */
#define CAP_A "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff"
#define CAP_B "ffeeddccbbaa99887766554433221100ffeeddccbbaa99887766554433221100"
static void cell_captions(void) {
    static const char good[] =
        "nakagawa-captions 1\r\n# a comment\n\nmovie " CAP_A "\n"
        "2 4 One line\n5 5 Two\\nlines \\\\ \xc3\xa9\n9 12 Last\n"
        "movie " CAP_B "\n0 0 First picture";
    static const struct { const char *body, *why; } bad[] = {
        {"", "line 1: the first line must be: nakagawa-captions 1"},
        {"nakagawa-captions 2\n", "line 1: the first line must be: nakagawa-captions 1"},
        {"nakagawa-captions 1\n", "line 1: the file names no movie"},
        {"nakagawa-captions 1\n1 2 Words\n", "line 2: a cue before the first movie line"},
        {"nakagawa-captions 1\nmovie 0011\n", "line 2: a movie is named by 64 lowercase hex digits"},
        {"nakagawa-captions 1\nmovie " CAP_A "\n", "line 2: the last movie has no cues"},
        {"nakagawa-captions 1\nmovie " CAP_A "\nmovie " CAP_B "\n", "line 3: the movie before it has no cues"},
        {"nakagawa-captions 1\nmovie " CAP_A "\n1 2 a\nmovie " CAP_A "\n", "line 4: the movie is named twice"},
        {"nakagawa-captions 1\nmovie " CAP_A "\n1 a\n", "line 3: a cue is <first picture> <last picture> <words>"},
        {"nakagawa-captions 1\nmovie " CAP_A "\n-1 2 a\n", "line 3: a cue is <first picture> <last picture> <words>"},
        {"nakagawa-captions 1\nmovie " CAP_A "\n1 99999999999 a\n",
         "line 3: a cue is <first picture> <last picture> <words>"},
        {"nakagawa-captions 1\nmovie " CAP_A "\n3 2 a\n", "line 3: the last picture comes before the first"},
        {"nakagawa-captions 1\nmovie " CAP_A "\n1 4 a\n4 5 b\n", "line 4: a cue starts before the one above it ends"},
        {"nakagawa-captions 1\nmovie " CAP_A "\n1 2  \n", "line 3: an empty line in the words"},
        {"nakagawa-captions 1\nmovie " CAP_A "\n1 2 \n", "line 3: a cue without words"},
        {"nakagawa-captions 1\nmovie " CAP_A "\n1 2 a" CAP_BR CAP_BR "b\n", "line 3: an empty line in the words"},
        {"nakagawa-captions 1\nmovie " CAP_A "\n1 2 a" CAP_BR "b" CAP_BR "c" CAP_BR "d\n", "line 3: more than 3 lines of words"},
        {"nakagawa-captions 1\nmovie " CAP_A "\n1 2 a" "\\" "t\n", "line 3: a \\ is followed by n or \\ only"},
        {"nakagawa-captions 1\nmovie " CAP_A "\n1 2 a\tb\n", "line 3: a control character in the words"},
        {"nakagawa-captions 1\nmovie " CAP_A "\n1 2 \xc0\xaf\n", "line 3: the words are not UTF-8"},
        {"nakagawa-captions 1\nmovie " CAP_A "\n1 2 \xed\xa0\x80\n", "line 3: the words are not UTF-8"},
        {"nakagawa-captions 1\nmovie " CAP_A "\n1 2 \xe3\x81\n", "line 3: the words are not UTF-8"},
    };
    char why[128], longest[512];
    uint8_t a[32], b[32], other[32];
    uint32_t picture = 99u;
    for (int i = 0; i < 32; i++) {
        a[i] = (uint8_t)((i % 16) * 0x11);
        b[i] = (uint8_t)(0xff - a[i]);
        other[i] = 7u;
    }
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(ace_captions_load(bad[i].body, strlen(bad[i].body), why, sizeof(why)) == 0 &&
                  strcmp(why, bad[i].why) == 0 && !ace_captions_on(),
              "caption file %u: \"%s\", want \"%s\"", (unsigned)i, why, bad[i].why);
    for (int extra = 0; extra < 2; extra++) {
        int n = snprintf(longest, sizeof(longest), "nakagawa-captions 1\nmovie " CAP_A "\n1 2 ");
        memset(longest + n, 'x', ACE_CAPTION_WORDS_MAX + (size_t)extra);
        CHECK(ace_captions_load(longest, (size_t)n + ACE_CAPTION_WORDS_MAX + (size_t)extra, why, sizeof(why)) ==
                  !extra, "words of %u bytes: \"%s\"", ACE_CAPTION_WORDS_MAX + (unsigned)extra, why);
    }
    CHECK(ace_captions_load(good, sizeof(good) - 1u, why, sizeof(why)) == 1 && ace_captions_on(),
          "a good caption file loads (%s)", why);

    /* Pictures 0 to 13 of the first movie: each cue shows for its own pictures and starts once. */
    static const char *const want[14] = {NULL, NULL, "One line", "One line", "One line", "Two\nlines \\ \xc3\xa9",
                                         NULL, NULL, NULL, "Last", "Last", "Last", "Last", NULL};
    static const uint32_t starts[14] = {0, 0, 1, 0, 0, 2, 0, 0, 0, 3, 0, 0, 0, 0};
    uint64_t held = 0;
    for (int run = 0; run < 2; run++) {
        ace_captions_movie(0x100u, a);
        for (uint32_t i = 0; i < 14u; i++) {
            const uint32_t started = ace_captions_picture(0x100u, &picture);
            const char *words = ace_captions_words(ace_captions_current(0x100u));
            CHECK(started == starts[i] && picture == i, "picture %u starts cue %u, want %u", (unsigned)picture,
                  (unsigned)started, (unsigned)starts[i]);
            CHECK(want[i] ? words && strcmp(words, want[i]) == 0 : !words, "picture %u shows \"%s\"", (unsigned)i,
                  words ? words : "nothing");
            if (i == 3u) held = ace_captions_current(0x100u);
        }
        const char *paused = ace_captions_words(held);
        CHECK(paused && !strcmp(paused, "One line"), "a paused movie keeps its caption");
    }
    /* Its decoder starts over: the pictures are counted from 0 again. */
    ace_captions_rewind(0x100u);
    CHECK(!ace_captions_words(held), "rewind clears the held picture");
    CHECK(ace_captions_picture(0x100u, &picture) == 0u && picture == 0u, "a rewound movie counts from 0");
    /* Another decoder, another movie; a movie the file does not name; a decoder that is gone. */
    ace_captions_movie(0x200u, b);
    CHECK(ace_captions_picture(0x200u, NULL) == 4u, "the second movie has its own cues");
    held = ace_captions_current(0x200u);
    CHECK(ace_captions_words(held), "the second movie shows its cue");
    ace_captions_forget(0x200u);
    CHECK(!ace_captions_words(held) && ace_captions_picture(0x200u, NULL) == 0u, "a closed decoder shows nothing");
    ace_captions_movie(0x100u, other);
    CHECK(ace_captions_picture(0x100u, NULL) == 0u && !ace_captions_current(0x100u), "an unnamed movie shows nothing");
    CHECK(ace_captions_load(NULL, 0u, NULL, 0u) == 0 && !ace_captions_on(), "no file, no captions");

    /* The run's side: read only with captions=on, and a missing file turns the part off by name. */
    CHECK(ace_captions_load(good, sizeof(good) - 1u, why, sizeof(why)), "previous run had captions");
    CHECK(ace_init_spec("off", NULL) == 0, "off");
    ace_captions_init("no-such-caption-file.txt");
    CHECK(!ace_captions_on(), "an authentic run reads no caption file");
    CHECK(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;"
                        "captions=on", NULL) == 1 && ace_effective()->captions == 1, "captions=on is taken");
    ace_captions_init("no-such-caption-file.txt");
    CHECK(!ace_captions_on() && ace_effective()->captions == 0 && ace_requested()->captions == 1,
          "a caption file that cannot be read turns the part off for the run");
    (void)ace_init_spec("off", NULL);
}

static int s_exit_reports;
static void count_exit_report(void) { s_exit_reports++; }

static void cell_report(const char *dir) {
    char json[ACE_REPORT_MAX];
    (void)ace_init_spec(k_good, NULL);
    ace_set_af_effective(8, NULL);
    ace_feature_unavailable(ACE_FEATURE_TEXT, "no \"window\" \\ here");
    uint64_t ns = 0;
    for (uint32_t vc = 1; vc <= 300; vc++) {
        if (vc % 2 == 0) ace_note_target_draw(0x0u);
        ns += 16683333u;
        (void)ace_flip(0x0u, 0x22000u, vc, ns);
    }
    size_t len = ace_report_json(json, sizeof(json));
    CHECK(len > 0 && len < ACE_REPORT_MAX, "report length %zu", len);
    CHECK(strstr(json, "\"schema\": 1") && strstr(json, "\"af\": 8") &&
          strstr(json, "\"af_device_max\": 8") && strstr(json, "\"dominant\": \"30 Hz\"") &&
          strstr(json, "\"text\": \"no window  here\""), "report content:\n%s", json);
    CHECK(ace_report_json(json, 64) == 0 && json[0] == '\0', "a short buffer refuses the report");

    /* ace_finish writes it through a temporary file and replaces an older one. */
    char path[512];
    snprintf(path, sizeof(path), "%s%sace_selftest_report.json", dir ? dir : "", dir ? "/" : "");
    FILE *old = fopen(path, "wb");
    if (old) { fputs("stale", old); fclose(old); }
    (void)ace_init_spec(k_good, path);
    for (uint32_t vc = 1; vc <= 100; vc++) { ace_note_target_draw(0x0u); (void)ace_flip(0x0u, 0x22000u, vc, vc * 16683333ull); }
    /* Filtering ran; the in-game UI never started (an offscreen run, say). */
    ace_confirm(ACE_FEATURE_AF);
    ace_note_af_failure();
    s_exit_reports = 0;
    ace_set_exit_report(ACE_FEATURE_MIPS, count_exit_report);
    ace_finish();
    CHECK(s_exit_reports == 1, "ace_finish runs a part's exit report once (%d)", s_exit_reports);
    CHECK(ace_effective()->af == 16 && ace_effective()->text == 0 && ace_effective()->notice == 0,
          "at exit, features that never ran are off and named");
    FILE *f = fopen(path, "rb");
    char back[ACE_REPORT_MAX] = {0};
    size_t got = f ? fread(back, 1, sizeof(back) - 1, f) : 0;
    if (f) fclose(f);
    CHECK(got > 0 && strncmp(back, "{\n  \"schema\": 1", 15) == 0, "report file replaced (%zu bytes)", got);
    CHECK(strstr(back, "\"text\": \"did not run") != NULL && strstr(back, "\"af\": 16") != NULL &&
          strstr(back, "\"af_sampler_failures\": 1") != NULL,
          "the report names what did not run and counts sampler failures:\n%s", back);
    (void)remove(path);
    /* An off run writes nothing. */
    (void)ace_init_spec("off", path);
    ace_finish();
    CHECK(s_exit_reports == 1, "a new run starts with no exit report, and an off run runs none (%d)", s_exit_reports);
    f = fopen(path, "rb");
    CHECK(f == NULL, "an off run wrote a report");
    if (f) fclose(f);

    /* Smooth motion's inputs: what the HUD rule and the depth gate did is in the report. */
    (void)ace_init_spec("v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=x2;sas=off;tess=off;twin=off", NULL);
    CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "smooth_aux") == NULL,
          "a smooth run reported inputs before the renderer counted any");
    AceSmoothAuxStats st;
    memset(&st, 0, sizeof(st));
    st.pairs = 40; st.pairs_mask = 30; st.pairs_depth = 20; st.depth_refused = 1;
    st.boxes_kept = 500; st.boxes_merged = 450; st.boxes_large = 7; st.boxes_target = 3;
    st.boxes_outside = 2; st.boxes_full = 11;
    st.frames_mask = 41; st.frames_overflow = 2; st.frames_depth = 30; st.frames_depth_unwritten = 9;
    st.frames_depth_none = 4; st.published_unshown = 5;
    ace_smooth_aux_report(&st);
    len = ace_report_json(json, sizeof(json));
    CHECK(len > 0 && strstr(json, "\"smooth_aux\": {\"pairs\": 40, \"pairs_mask\": 30, \"pairs_depth\": 20, "
                                  "\"depth_refused\": 1,") &&
          strstr(json, "\"boxes\": {\"kept\": 500, \"merged\": 450, \"large\": 7, \"target\": 3, "
                       "\"outside\": 2, \"full\": 11}") &&
          strstr(json, "\"frames\": {\"mask\": 41, \"overflow\": 2, \"depth\": 30, \"depth_unwritten\": 9, "
                       "\"depth_none\": 4, \"unshown\": 5}}"),
          "the report lacks smooth motion's input counts:\n%s", json);
    /* The exit line alone carries every one of those counts (#3667), told apart by distinct values. */
    static char out[8192], line[1024];
    st.pairs = 101; st.pairs_mask = 102; st.pairs_depth = 103; st.depth_refused = 104;
    st.boxes_kept = 105; st.boxes_merged = 106; st.boxes_large = 107; st.boxes_target = 108;
    st.boxes_outside = 109; st.boxes_full = 110;
    st.frames_mask = 111; st.frames_overflow = 112; st.frames_depth = 113; st.frames_depth_unwritten = 114;
    st.frames_depth_none = 115; st.published_unshown = 116;
    ace_smooth_aux_report(&st);
    CHECK(capture_stderr(ace_finish, out, sizeof(out)) > 0 &&
              find_line(out, "ACE_MODE: smooth inputs (", line, sizeof(line)), "no smooth inputs line:\n%s", out);
    CHECK(strcmp(line, "ACE_MODE: smooth inputs (pairs 101: HUD mask 102, depth 103; depth copies refused 104; "
                       "HUD boxes kept 105, merged 106, dropped 434: 107 large, 108 sampling a target, 109 off "
                       "screen, 110 past the limit; frames with a mask 111, past the mask limit 112, with depth "
                       "113, with unwritten depth 114, with no depth buffer 115; inputs not shown 116)") == 0,
          "the exit line lacks one of smooth motion's counts: %s", line);
    /* A run without smooth motion reports none, whatever the renderer said. */
    (void)ace_init_spec(k_good, NULL);
    ace_smooth_aux_report(&st);
    CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "smooth_aux") == NULL,
          "a run without smooth motion reported its inputs");
}

/* Each part's report key is the one for its AceFeature: the key table is in enum order. */
static void cell_feature_keys(void) {
    static const struct { AceFeature f; const char *key; } want[] = {
        { ACE_FEATURE_AF, "af" }, { ACE_FEATURE_TEXT, "text" }, { ACE_FEATURE_READOUT, "readout" },
        { ACE_FEATURE_NOTICE, "notice" }, { ACE_FEATURE_WIDE, "wide" }, { ACE_FEATURE_SMOOTH, "smooth" },
        { ACE_FEATURE_SAS, "sas" }, { ACE_FEATURE_TESS, "tess" }, { ACE_FEATURE_STICK, "stick" },
        { ACE_FEATURE_LOAD, "load" }, { ACE_FEATURE_CULL, "cull" }, { ACE_FEATURE_DEPTH, "depth" },
        { ACE_FEATURE_TWIN, "twin" }, { ACE_FEATURE_SSAA, "ssaa" }, { ACE_FEATURE_PEAK, "peak" },
        { ACE_FEATURE_GLYPHS, "glyphs" }, { ACE_FEATURE_MIPS, "mips" }, { ACE_FEATURE_TEXPACK, "texpack" },
        { ACE_FEATURE_PAD, "pad" }, { ACE_FEATURE_SHADOW, "shadow" }, { ACE_FEATURE_TEXSCALE, "texscale" },
        { ACE_FEATURE_SMART2D, "smart2d" }, { ACE_FEATURE_LINES, "lines" },
        { ACE_FEATURE_LIGHT, "light" },
        { ACE_FEATURE_FILES, "files" },
        { ACE_FEATURE_CAPTIONS, "captions" },
    };
    CHECK(sizeof(want) / sizeof(want[0]) == ACE_FEATURE_COUNT, "feature-keys: the test lacks a part");
    static char json[ACE_REPORT_MAX];
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        char probe[64];
        (void)ace_init_spec(k_good, NULL);
        ace_feature_unavailable(want[i].f, "probe");
        snprintf(probe, sizeof(probe), "\"unavailable\": {\"%s\": \"probe\"}", want[i].key);
        CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, probe) != NULL,
              "feature-keys: part %d is not reported as %s", (int)want[i].f, want[i].key);
    }
}

/* A UTF-8 path opened as the report writer must open it: as UTF-16 on Windows. */
static FILE *open_utf8(const char *path, const char *mode) {
#if defined(_WIN32)
    wchar_t wpath[1200], wmode[8];
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wpath, 1200) <= 0 ||
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, mode, -1, wmode, 8) <= 0) return NULL;
    return _wfopen(wpath, wmode);
#else
    return fopen(path, mode);
#endif
}

static void remove_utf8(const char *path) {
#if defined(_WIN32)
    wchar_t wpath[1200];
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wpath, 1200) > 0) (void)DeleteFileW(wpath);
#else
    (void)remove(path);
#endif
}

/* A short run with the report on, ended: what ace_finish wrote at `path`, or 0 bytes. */
static size_t report_run_read(const char *path, char *back, size_t cap) {
    for (uint32_t vc = 1; vc <= 20; vc++) {
        ace_note_target_draw(0x0u);
        (void)ace_flip(0x0u, 0x22000u, vc, vc * 16683333ull);
    }
    ace_finish();
    memset(back, 0, cap);
    FILE *f = open_utf8(path, "rb");
    size_t got = f ? fread(back, 1, cap - 1, f) : 0;
    if (f) fclose(f);
    return got;
}

#if defined(_WIN32)
/* SR_ACE_REPORT with an unpaired surrogate is no path. An Enhanced run, which would write there, says
 * so; an Authentic one and a refused line write no report and say nothing about it (#3667). */
static void init_from_env(void) { (void)ace_init_from_env(); }

static void cell_authentic_ignores_invalid_report_path(void) {
    static const wchar_t bad[] = { L'x', 0xD800, L'y', 0 };
    static const struct { const wchar_t *spec; int said; } runs[] = {
        { L"v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off", 1 },
        { L"off", 0 }, { L"", 0 }, { L"v1;nonsense=1", 0 },
    };
    static char out[8192];
    for (size_t i = 0; i < sizeof(runs) / sizeof(runs[0]); i++) {
        CHECK(_wputenv_s(L"SR_ACE", runs[i].spec) == 0 && SetEnvironmentVariableW(L"SR_ACE_REPORT", bad),
              "invalid-report: the environment could not be set");
        CHECK(capture_stderr(init_from_env, out, sizeof(out)) >= 0 &&
                  (strstr(out, "SR_ACE_REPORT is not valid UTF-16") != NULL) == runs[i].said,
              "invalid-report: run %u:\n%s", (unsigned)i, out);
    }
    (void)SetEnvironmentVariableW(L"SR_ACE_REPORT", NULL);
    (void)_wputenv_s(L"SR_ACE", L"");
    (void)ace_init_spec("off", NULL);
}
#endif

/* The report's path: a user-data root under a profile whose name is outside the
 * ANSI code page is written whole, given directly or through SR_ACE_REPORT; a path longer than
 * the run keeps is refused, never cut short into another file's name. */
static void cell_report_paths(const char *dir) {
    const char *d = dir ? dir : ".";
    char path[512], back[ACE_REPORT_MAX];
    /* "ace_selftest_report_" then e-acute and a CJK ideograph, in UTF-8. */
    snprintf(path, sizeof(path), "%s/ace_selftest_report_\xC3\xA9\xE6\x97\xA5.json", d);
    remove_utf8(path);
    (void)ace_init_spec(k_good, path);
    size_t got = report_run_read(path, back, sizeof(back));
    CHECK(got > 0 && strncmp(back, "{\n  \"schema\": 1", 15) == 0,
          "report-utf8: no report at a UTF-8 path outside the ANSI code page (%zu bytes)", got);
    remove_utf8(path);
#if defined(_WIN32)
    /* The player hands the path in the (wide) environment; the run must not read it narrowed. */
    wchar_t wenv[700] = L"SR_ACE_REPORT=", wspec[600] = L"SR_ACE=";
    size_t at = wcslen(wenv), at_spec = wcslen(wspec);
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wenv + at, (int)(700 - at)) > 0 &&
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, k_good, -1, wspec + at_spec, (int)(600 - at_spec)) > 0 &&
        _wputenv(wenv) == 0 && _wputenv(wspec) == 0) {
        (void)ace_init_from_env();
        got = report_run_read(path, back, sizeof(back));
        CHECK(got > 0 && strncmp(back, "{\n  \"schema\": 1", 15) == 0,
              "report-utf8: SR_ACE_REPORT outside the ANSI code page wrote no report (%zu bytes)", got);
        remove_utf8(path);
        (void)_wputenv(L"SR_ACE_REPORT=");
        (void)_wputenv(L"SR_ACE=");
        cell_authentic_ignores_invalid_report_path();
    } else {
        CHECK(0, "report-utf8: the environment could not be set");
    }
#endif
    /* Longer than the 1023 bytes kept: "./" steps make it long, and the cut would land inside
     * the file's name, naming a shorter file in the same folder. */
    static char longp[1400], cut[1100];
    const char *tail = "ace_selftest_cut_yyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyy.json";
    int n = snprintf(longp, sizeof(longp), "%s/", d);
    int steps = (1023 - n - 20) / 2;
    for (int i = 0; i < steps && n + 2 < (int)sizeof(longp); i++) { longp[n++] = '.'; longp[n++] = '/'; }
    snprintf(longp + n, sizeof(longp) - (size_t)n, "%s", tail);
    CHECK(strlen(longp) > 1023u, "report-long: the test path is only %zu bytes", strlen(longp));
    memcpy(cut, longp, 1023);
    cut[1023] = '\0';
    remove_utf8(cut);
    (void)ace_init_spec(k_good, longp);
    got = report_run_read(cut, back, sizeof(back));
    CHECK(got == 0, "report-long: a path too long was cut short and the report written to another file");
    remove_utf8(cut);
}

/* The report's worst case fits ACE_REPORT_MAX: every block present, the spec and every reason at
 * their longest, and every number as wide as one can be. A count is a uint64_t, at most 20 digits;
 * the widest other number is a rate's seconds, a uint64_t VBLANK count over 59.94 with one decimal,
 * also 20 characters. So each run of digits and points in the report is counted as 20 wide, and
 * each rate class the run has no seconds for as present. */
static void cell_report_worst(void) {
    char json[ACE_REPORT_MAX];
    char reason[ACE_UNAVAILABLE_REASON_CAP + 1u];
    memset(reason, 'r', sizeof(reason));
    reason[sizeof(reason) - 1] = '\0';
    /* Every part on (ace_every_part_line), so a key added later brings its report block here
     * too, with stick at its widest count. */
    char line[2u * ACE_SPEC_MAX], rest[2u * ACE_SPEC_MAX];
    CHECK(ace_every_part_line(line, sizeof(line)) > 0u, "every part on is not a line this build takes");
    char *stick = strstr(line, ";stick=");
    if (stick) {
        const char *after = strchr(stick + 1, ';');
        snprintf(rest, sizeof(rest), "%s", after ? after : "");
        snprintf(stick, sizeof(line) - (size_t)(stick - line), ";stick=%d%s", ACE_STICK_COUNTS_MAX, rest);
    }
    CHECK(stick != NULL && ace_init_spec(line, NULL), "every part on with stick=%d was refused: %s",
          ACE_STICK_COUNTS_MAX, line);
    ace_set_peak_stats(UINT64_MAX, UINT64_MAX, UINT64_MAX, 1e-9);
    ace_set_af_effective(8, NULL);
    ace_set_ssaa_effective(2, reason);   /* "ssaa" and "ssaa_requested" with their reason */
    ace_note_af_failure();
    ace_set_cull_untracked(1ul);
    /* Every step aside the report lists: a paced 30 FPS title without one in-between of its own, which
     * is tried again after each pause. Before the parts are marked unavailable, smooth motion too. */
    AceStepStats steps;
    uint32_t vc0 = 0;
    do {
        vc0 += 2u;
        ace_note_display_vblank(1, 1);
        ace_note_display_vblank(1, 1);
        ace_note_target_draw(0x0u);
        (void)ace_flip(0x0u, 0x22000u, vc0, vc0 * 16683333ull);
        ace_smooth_note_present(ACE_PRESENT_REAL, vc0 * 16683333ull);
        ace_smooth_note_dropped();
        ace_step_stats(&steps);
    } while (steps.steps[ACE_STEP_SLOW] < 9u && vc0 < 400000u);
    CHECK(steps.steps[ACE_STEP_SLOW] == 9u, "%llu steps aside for the report",
          (unsigned long long)steps.steps[ACE_STEP_SLOW]);
    for (int f = 0; f < ACE_FEATURE_COUNT; f++) ace_feature_unavailable((AceFeature)f, reason);
    for (uint32_t vc = 1; vc <= 200; vc++) {
        if (vc % 2 == 0) ace_note_target_draw(0x0u);
        (void)ace_flip(0x0u, 0x22000u, vc0 + vc, (vc0 + vc) * 16683333ull);
    }
    ace_smooth_note_present(ACE_PRESENT_BETWEEN, (vc0 + 201u) * 16683333ull);
    ace_smooth_note_present(ACE_PRESENT_REAL, (vc0 + 202u) * 16683333ull);
    ace_smooth_note_motion(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);
    ace_smooth_note_motion_unread();
    ace_smooth_note_cost(1u);
    ace_smooth_note_present_time(1u);
    AceSmoothAuxStats st;
    memset(&st, 0xFF, sizeof(st));
    ace_smooth_aux_report(&st);
    /* Late pad sampling's plan and latency measure (contract 11.3.9) at their widest. */
    AcePadPlan *pad = ace_pad_plan();
    pad->updates = pad->measured = pad->unmeasured = pad->late_held = pad->late_unheld = pad->refreshed =
        pad->far_deadlines = pad->interrupted = pad->hold_ns_sum = pad->hold_ns_max = UINT64_MAX;
    pad->held_updates = 1u;
    ace_note_input_latency(UINT64_MAX);
    ace_note_frame_without_read();
    size_t len = ace_report_json(json, sizeof(json));
    CHECK(len > 0 && strstr(json, "\"far_deadline\": 18446744073709551615, \"interrupted\": 18446744073709551615") &&
              strstr(json, "\"input_latency_ms\""),
          "the worst-case report carries late pad sampling's objects:\n%s", json);
    CHECK(len > 0 && strstr(json, "\"cull_untracked\"") && strstr(json, "\"af_device_max\"") &&
              strstr(json, "\"af_sampler_failures\"") && strstr(json, "\"presents\"") &&
              strstr(json, "\"added_delay_ms\"") && strstr(json, "\"smooth_motion\"") &&
              strstr(json, "\"smooth_aux\"") && strstr(json, "\"present_interval_ms\"") &&
              strstr(json, "\"samples_remapped\"") && strstr(json, "\"load_paced\"") &&
              strstr(json, "\"frames_limited\"") && strstr(json, "\"texpack\": ") &&
              strstr(json, "\"shadow\": ") && strstr(json, "\"shadow_declared\": ") &&
              strstr(json, "\"texscale\": ") && strstr(json, "\"smart2d\": ") &&
              strstr(json, "\"lines\": "),
          "a report with every block:\n%s", json);
    uint32_t listed = 0;
    for (const char *at = json; (at = strstr(at, "\"pause_s\": ")) != NULL; at++) listed++;
    CHECK(listed == 8u, "the worst-case report lists %u steps aside, not eight", listed);
    if (!len) return;
    size_t worst = len;
    for (size_t i = 0; i < len;) {
        size_t run = 0;
        while (i + run < len && ((json[i + run] >= '0' && json[i + run] <= '9') || json[i + run] == '.')) run++;
        if (run && run < 20u) worst += 20u - run;
        i += run ? run : 1u;
    }
    for (int r = ACE_RATE_K1; r < ACE_RATE_COUNT; r++) {
        char key[64];
        snprintf(key, sizeof(key), "\"%s\": ", ace_rate_name((AceRate)r));
        if (!strstr(json, key)) worst += strlen(", ") + strlen(key) + 20u;
    }
    const char *spec = strstr(json, "\"spec\": \"");
    const char *spec_end = spec ? strchr(spec + 9, '"') : NULL;
    CHECK(spec_end != NULL, "the report has no spec");
    if (spec_end) worst += (ACE_SPEC_MAX - 1u) - (size_t)(spec_end - (spec + 9));
    /* A feature named unavailable reads "off" in the effective block, shorter than its value on. */
    worst += (strlen("fill") - strlen("off")) + (strlen("match") - strlen("off")) + (strlen("sinc") - strlen("off"));
    CHECK(worst < ACE_REPORT_MAX, "the worst-case report needs %zu bytes; ACE_REPORT_MAX is %u",
          worst + 1u, ACE_REPORT_MAX);
    /* Room for eight more features, each the size of today's average share of the worst case. */
    const size_t share = (worst + ACE_FEATURE_COUNT - 1u) / ACE_FEATURE_COUNT;
    CHECK(worst + 8u * share < ACE_REPORT_MAX,
          "the worst-case report (%zu bytes) and eight more features of %zu bytes fit ACE_REPORT_MAX %u",
          worst + 1u, share, ACE_REPORT_MAX);
    /* A buffer one byte short of the report is refused whole: no bytes, length 0, which ace_finish
       names ("report not written"). */
    CHECK(ace_report_json(json, len) == 0 && json[0] == '\0', "a report one byte too long is refused");
    printf("ace-selftest: the worst-case report needs %zu of %u bytes\n", worst + 1u, ACE_REPORT_MAX);
}

/* Room for later parts: the launch line and the badge words each hold the longest case the key
 * table makes plus eight more keys or words of its average length, so the next parts do not each
 * need a widening first. Past a limit the line is refused by name and the words drop whole, never
 * cut. Nothing here names a key, so a part that lands changes no line of this cell. */
static void cell_room(void) {
    char longest[2 * ACE_SPEC_MAX], every[ACE_SPEC_MAX], more[2 * ACE_SPEC_MAX], why[64];
    AceConfig c;
    const size_t n = ace_longest_line(longest, sizeof(longest));
    size_t keys = 0;
    for (const char *s = longest; (s = strchr(s, ';')) != NULL; s++) keys++;
    CHECK(n > 0 && keys > 0, "the longest line is computed (%s)", longest);
    if (n == 0 || keys == 0) return;
    const size_t avg = (n - strlen("v1") + keys - 1u) / keys;   /* ";key=value", rounded up */
    CHECK(n + 8u * avg < ACE_SPEC_MAX,
          "the longest line (%zu characters, %zu keys) and eight more keys of %zu fit ACE_SPEC_MAX %d",
          n, keys, avg, ACE_SPEC_MAX);
    /* Every part on (ace_every_part_line): the line cell_switch builds for the words check. */
    CHECK(ace_every_part_line(every, sizeof(every)) > 0u, "every part on is a line this build takes (%s)", every);
    /* Every part on and eight synthetic keys of that average length: the length check takes it, and
       the key table refuses the first unknown key by name. One byte more is refused for its length
       ("line too long", cell_parse's edge check). */
    size_t used = (size_t)snprintf(more, sizeof(more), "%s", every);
    for (int k = 0; k < 8 && avg > strlen(";k0=") && used < sizeof(more); k++) {
        int w = snprintf(more + used, sizeof(more) - used, ";k%d=%.*s", k, (int)(avg - strlen(";k0=")),
                         "zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz");
        if (w > 0) used += (size_t)w;
    }
    why[0] = '\0';
    CHECK(used < (size_t)ACE_SPEC_MAX && ace_parse(more, &c, why, sizeof(why)) == 0 &&
              strcmp(why, "unknown key") == 0,
          "every part on and eight more keys (%zu characters) pass the length check (%s)", used, why);
    printf("ace-selftest: the longest line is %zu of %d characters (%zu keys, %zu each); %zu more keys fit\n",
           n, ACE_SPEC_MAX - 1, keys, avg, (ACE_SPEC_MAX - 1u - n) / avg);
    /* The words with every part on, and eight more of their average length. */
    char all[2 * ACE_WORDS_MAX], fit[ACE_WORDS_MAX];
    const char *const sep = " \xC2\xB7 ";
    CHECK(ace_init_spec(every, NULL) == 1, "every part on is a valid run (%s)", every);
    const size_t w = ace_feature_words(all, sizeof(all));
    size_t words = 1;
    for (const char *s = all; (s = strstr(s, sep)) != NULL; s += strlen(sep)) words++;
    const size_t word_avg = strlen(sep) + (w + words - 1u) / words;
    CHECK(w > 0 && ace_feature_words(fit, sizeof(fit)) == w, "every part's words fit ACE_WORDS_MAX (%zu bytes)",
          w + 1u);
    CHECK(w + 8u * word_avg < ACE_WORDS_MAX,
          "the words (%zu bytes, %zu words) and eight more of %zu bytes fit ACE_WORDS_MAX %d", w + 1u, words,
          word_avg, ACE_WORDS_MAX);
    /* One byte short: the last word drops whole, and the text (which the notice and the pause caption
       show) is the full words' prefix up to the word before it, with no part of the dropped one. */
    const size_t short_len = ace_feature_words(fit, w);
    CHECK(short_len > 0 && short_len < w && strlen(fit) == short_len && strncmp(fit, all, short_len) == 0 &&
              all[short_len] == ' ',
          "words one byte short drop a whole word (%zu of %zu bytes: '%s')", short_len, w, fit);
    printf("ace-selftest: the words with every part on take %zu of %d bytes (%zu words, %zu each); %zu more fit\n",
           w + 1u, ACE_WORDS_MAX, words, word_avg, (ACE_WORDS_MAX - 1u - w) / word_avg);
    (void)ace_init_spec("off", NULL);
}

/* What an in-between moved: the weight of a measurement, when a measurement may be read, and the
 * report's totals. */
static void cell_motion(void) {
    /* The weight: 0 for a repeat of either frame or when nothing differs, 1000 at half-way, and
     * the same from either side. */
    CHECK(ace_motion_weight_milli(0u, 0u) == 0u, "nothing differs: %u", ace_motion_weight_milli(0u, 0u));
    CHECK(ace_motion_weight_milli(0u, 5000u) == 0u, "a repeat of the old frame");
    CHECK(ace_motion_weight_milli(5000u, 0u) == 0u, "the new frame shown early");
    CHECK(ace_motion_weight_milli(5000u, 5000u) == 1000u, "half-way");
    CHECK(ace_motion_weight_milli(1000u, 3000u) == 500u && ace_motion_weight_milli(3000u, 1000u) == 500u,
          "a quarter of the way, from either side: %u %u", ace_motion_weight_milli(1000u, 3000u),
          ace_motion_weight_milli(3000u, 1000u));
    CHECK(ace_motion_weight_milli(32u, 968u) == 64u, "phase 0.032: %u", ace_motion_weight_milli(32u, 968u));
    CHECK(ace_motion_weight_milli(0xFFFFFFFFu, 0xFFFFFFFFu) == 1000u, "the largest sums do not overflow");

    /* A measurement is due once the presenter has seen its submission finished, in the order
     * made. Submissions finish in order, so the count of the newest one seen finished says it for
     * every one before. */
    AceMotionQueue q;
    ace_motion_queue_reset(&q);
    CHECK(ace_motion_queue_due(&q, 100u) == 0u, "an empty queue had something due");
    CHECK(ace_motion_queue_made(&q, 1u, 5u) == 1, "the queue refused its first serial");
    CHECK(ace_motion_queue_due(&q, 4u) == 0u, "due before its submission finished");
    /* Two entries with one submission serial. The presenter no longer makes this case (each
     * made entry has its own submission); the queue must still hold both until it is done. */
    CHECK(ace_motion_queue_made(&q, 2u, 7u) == 1 && ace_motion_queue_made(&q, 3u, 7u) == 1,
          "the queue refused serials 2 and 3");
    CHECK(ace_motion_queue_due(&q, 6u) == 1u, "serial 1 was not due once its submission finished");
    CHECK(ace_motion_queue_due(&q, 6u) == 0u, "serial 2 was due before its submission finished");
    /* Slots used out of turn (a failed present keeps its slot) change nothing: only the count
     * of finished submissions decides. */
    CHECK(ace_motion_queue_due(&q, 9u) == 2u && ace_motion_queue_due(&q, 9u) == 3u &&
              ace_motion_queue_due(&q, 9u) == 0u,
          "serials 2 and 3 were not due, in order, once a later submission finished");
    /* A queue nobody reads fills, then drops and counts: it never overwrites a pending serial. */
    ace_motion_queue_reset(&q);
    for (uint64_t serial = 1; serial <= ACE_MOTION_PENDING + 2u; serial++) {
        int kept = ace_motion_queue_made(&q, serial, serial);
        CHECK(kept == (serial <= ACE_MOTION_PENDING), "serial %llu kept=%d", (unsigned long long)serial, kept);
    }
    CHECK(q.dropped == 2u && ace_motion_queue_due(&q, 1u) == 1u && ace_motion_queue_due(&q, 1u) == 0u,
          "a full queue dropped %llu", (unsigned long long)q.dropped);

    /* The report: the totals, the pooled phase and the mean weight; nothing before a measurement
     * and nothing in a run without smooth motion. */
    char json[ACE_REPORT_MAX];
    AceMotionStats m;
    (void)ace_init_spec("v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=x2;sas=off;tess=off;twin=off", NULL);
    CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "smooth_motion") == NULL,
          "a smooth run reported motion before any in-between was measured");
    ace_smooth_note_motion(1000u, 900u, 10u, 300u, 9700u, 4u);      /* phase 0.03: weight 60 */
    ace_smooth_note_motion(3000u, 100u, 1400u, 5000u, 5000u, 6u);   /* half-way: weight 1000 */
    ace_smooth_note_motion_unread();
    ace_motion_stats(&m);
    CHECK(m.measured == 2u && m.unread == 1u && m.moving == 4000u && m.eq_old == 1000u && m.eq_new == 1410u &&
              m.sum_old == 5300u && m.sum_new == 14700u && m.novel == 10u && m.weight_milli == 1060u,
          "motion totals: measured %llu weight %llu", (unsigned long long)m.measured,
          (unsigned long long)m.weight_milli);
    CHECK(ace_report_json(json, sizeof(json)) > 0 &&
              strstr(json, "\"smooth_motion\": {\"measured\": 2, \"unread\": 1, \"moving_px\": 4000, "
                           "\"old_px\": 1000, \"new_px\": 1410, \"novel_px\": 10, \"phase\": 0.265, "
                           "\"weight\": 0.530,\n    \"present_ms\": {\"count\": 0, \"mean\": 0.00, \"max\": 0.00}, "
                           "\"dropped\": 0,\n    \"stepped_aside\": {\"slow\": 0, \"cost\": 0, \"seconds\": 0.0, "
                           "\"first\": []}},"),
          "the report lacks what the in-betweens moved:\n%s", json);
    (void)ace_init_spec(k_good, NULL);
    ace_smooth_note_motion(1000u, 900u, 10u, 300u, 9700u, 4u);
    CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "smooth_motion") == NULL,
          "a run without smooth motion reported motion");
    /* Off, the feed reads nothing. */
    (void)ace_init_spec(NULL, NULL);
    ace_smooth_note_motion(1000u, 900u, 10u, 300u, 9700u, 4u);
    ace_smooth_note_motion_unread();
    ace_motion_stats(&m);
    CHECK(m.measured == 0u && m.unread == 0u, "an off run counted a measurement");
}

/* A 30 Hz title's frames: the flip shows the in-between, the next VBLANK the frame. */
static void cell_pace(void) {
    AceConfig c;
    char why[64];
    AcePace p;
    CHECK(ace_parse("v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=x2;sas=off;tess=off;twin=off", &c, why, sizeof(why)) == 1 &&
          c.smooth == ACE_SMOOTH_X2, "smooth=x2 is part of this build");
    ace_pace_reset(&p);
    /* Off: every present is today's and nothing is ever held. */
    ace_pace_flip(&p, 1, ACE_RATE_K2, 0, 100u);
    CHECK(ace_pace_take(&p) == ACE_SHOW_REAL && !ace_pace_vblank(&p, 11u), "smooth off holds nothing");
    /* 30 Hz: flip at 10, in-between shown; nothing in its own VBLANK; the frame at 11. */
    ace_pace_flip(&p, 1, ACE_RATE_K2, 1, 100u);
    CHECK(ace_pace_take(&p) == ACE_SHOW_BETWEEN, "a new 30 Hz frame is interpolated");
    CHECK(ace_pace_take(&p) == ACE_SHOW_REAL, "the verdict is taken once");
    ace_pace_shown_between(&p, 10u, 0u);
    CHECK(!ace_pace_vblank(&p, 10u), "the held frame waits for the next VBLANK");
    CHECK(ace_pace_vblank(&p, 11u), "the held frame shows on the next VBLANK");
    CHECK(ace_pace_vblank(&p, 11u), "the held frame stays due until a present shows it");
    CHECK(ace_pace_held_shown(&p) == 0u && !p.held, "the present that shows it ends the hold");
    CHECK(!ace_pace_vblank(&p, 12u), "a held frame shows once");
    /* A present that was dropped holds nothing. */
    ace_pace_flip(&p, 1, ACE_RATE_K2, 1, 200u);
    CHECK(!ace_pace_vblank(&p, 13u), "no in-between shown, nothing held");
    /* A flip replaces a frame still held: a stale frame is never shown after a newer one. */
    ace_pace_shown_between(&p, 14u, 0u);
    ace_pace_flip(&p, 1, ACE_RATE_K2, 1, 300u);
    CHECK(!ace_pace_vblank(&p, 15u) && p.superseded == 1u, "a later flip replaces the held frame");
    (void)ace_pace_take(&p);
    /* A take whose present failed before its submission is undone (ace_pace_untake): the pass
     * holds the frame before it, so the next new frame is not paired across the gap; it is kept
     * as itself and counted unpaired. A REAL take, or a second untake, changes nothing. */
    {
        AcePace u;
        ace_pace_reset(&u);
        ace_pace_flip(&u, 1, ACE_RATE_K2, 1, 100u);
        CHECK(ace_pace_take(&u) != ACE_SHOW_REAL, "untake: the first frame is not kept");
        ace_pace_flip(&u, 1, ACE_RATE_K2, 1, 133u);
        CHECK(ace_pace_take(&u) == ACE_SHOW_BETWEEN, "untake: the second frame is not interpolated");
        ace_pace_untake(&u);
        ace_pace_untake(&u);
        CHECK(ace_pace_take(&u) == ACE_SHOW_REAL, "untake: the verdict came back");
        ace_pace_untake(&u);
        ace_pace_flip(&u, 1, ACE_RATE_K2, 1, 166u);
        CHECK(ace_pace_take(&u) == ACE_SHOW_KEEP && u.unpaired == 1u,
              "untake: a frame was paired with one the pass never recorded (unpaired %llu)",
              (unsigned long long)u.unpaired);
        ace_pace_flip(&u, 1, ACE_RATE_K2, 1, 200u);
        CHECK(ace_pace_take(&u) == ACE_SHOW_BETWEEN && u.unpaired == 1u, "untake: in-betweens did not resume");
    }
    /* Only Match display also accepts a steady 60 FPS source (contract 10.5). */
    static const AceRate others[] = { ACE_RATE_NONE, ACE_RATE_K1, ACE_RATE_K3, ACE_RATE_K4,
                                      ACE_RATE_STATIC, ACE_RATE_VARIABLE };
    for (size_t i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
        ace_pace_flip(&p, 1, others[i], ACE_SMOOTH_X2, 400u);
        CHECK(ace_pace_take(&p) == ACE_SHOW_KEEP, "x2 keeps class %d", (int)others[i]);
        ace_pace_flip(&p, 1, others[i], ACE_SMOOTH_MATCH, 400u);
        CHECK(ace_pace_take(&p) == (others[i] == ACE_RATE_K1 ? ACE_SHOW_BETWEEN : ACE_SHOW_KEEP),
              "match class %d", (int)others[i]);
    }
    /* A second flip of an unchanged frame is no new frame: there is nothing to make. */
    ace_pace_flip(&p, 0, ACE_RATE_K2, 1, 500u);
    CHECK(ace_pace_take(&p) == ACE_SHOW_REAL, "an unchanged frame is not interpolated");
    CHECK(ace_pace_flip_kind(&p) == ACE_PRESENT_REAL, "nothing was held: a real present");
    /* A title that flips each frame twice: the second flip shows the held frame, and its
     * VBLANK has nothing left to show. */
    ace_pace_flip(&p, 1, ACE_RATE_K2, 1, 600u);
    (void)ace_pace_take(&p);
    ace_pace_shown_between(&p, 20u, 601u);
    ace_pace_flip(&p, 0, ACE_RATE_K2, 1, 617u);
    CHECK(ace_pace_take(&p) == ACE_SHOW_REAL && ace_pace_flip_kind(&p) == ACE_PRESENT_HELD,
          "a re-flip of the held frame is its held present");
    CHECK(ace_pace_held_shown(&p) == 601u, "the added delay runs from the in-between's present");
    CHECK(!ace_pace_vblank(&p, 21u), "a re-flipped frame is not shown again");

    /* A held frame whose present finds the display busy is owed, not lost. It stays due, and the
     * next new flip's present shows it in place of an in-between and holds the new frame. */
    ace_pace_reset(&p);
    ace_pace_flip(&p, 1, ACE_RATE_K2, 1, 800u);
    CHECK(ace_pace_take(&p) == ACE_SHOW_BETWEEN, "the frame before the busy present is interpolated");
    ace_pace_shown_between(&p, 30u, 801u);
    CHECK(ace_pace_vblank(&p, 31u), "its held frame is due");
    ace_pace_held_missed(&p, 1);
    CHECK(p.held && p.owed && p.busy == 1u && p.superseded == 0u, "a busy display leaves the frame owed");
    CHECK(ace_pace_vblank(&p, 32u), "an owed frame is due again at the next VBLANK");
    ace_pace_flip(&p, 1, ACE_RATE_K2, 1, 833u);
    CHECK(p.held && p.superseded == 0u, "a new flip does not replace an owed frame");
    CHECK(ace_pace_take(&p) == ACE_SHOW_OWED, "the next flip's present shows the owed frame");
    ace_pace_shown_owed(&p, 32u, 834u);
    CHECK(ace_pace_held_shown(&p) == 801u, "the owed frame's delay runs from its own in-between");
    CHECK(p.held && !p.owed && !ace_pace_vblank(&p, 32u) && ace_pace_vblank(&p, 33u),
          "the new frame is held for the VBLANK after its flip");
    CHECK(ace_pace_held_shown(&p) == 834u && !p.held, "the new frame's held present ends the hold");
    ace_pace_flip(&p, 1, ACE_RATE_K2, 1, 867u);
    CHECK(ace_pace_take(&p) == ACE_SHOW_BETWEEN && p.unpaired == 0u, "in-betweens resume with the next frame");
    /* A title that flips each frame twice: the second flip is the held present. Busy, the
     * frame stays held and owed; taken, the hold ends. */
    ace_pace_shown_between(&p, 34u, 868u);
    ace_pace_flip(&p, 0, ACE_RATE_K2, 1, 884u);
    CHECK(ace_pace_flip_kind(&p) == ACE_PRESENT_HELD && p.held, "a re-flip leaves the frame held until shown");
    ace_pace_held_missed(&p, 1);
    CHECK(p.held && p.owed && p.busy == 2u, "a busy re-flip leaves the frame owed");
    /* Owed, and the frame after it never reached a show pass either (its present was busy too).
     * The owed frame is still the pass's newest, so the next present that takes a flip shows it
     * and holds that flip's frame: in order, and nothing is superseded. */
    ace_pace_flip(&p, 1, ACE_RATE_K2, 1, 900u);     /* verdict OWED, never taken */
    CHECK(p.held && p.owed, "a flip whose present is dropped leaves the owed frame owed");
    ace_pace_flip(&p, 1, ACE_RATE_K2, 1, 933u);
    CHECK(ace_pace_take(&p) == ACE_SHOW_OWED && p.superseded == 0u && p.unpaired == 0u,
          "an owed frame is shown however many flips the display missed (superseded %llu)",
          (unsigned long long)p.superseded);
    ace_pace_shown_owed(&p, 38u, 934u);
    CHECK(ace_pace_held_shown(&p) == 868u, "the owed frame's delay runs from its own in-between");
    CHECK(ace_pace_vblank(&p, 39u) && ace_pace_held_shown(&p) == 934u && !p.held,
          "the frame of the flip that showed it is held for its VBLANK");
    /* A title that flips each frame twice. The display is busy at the held frame's re-flip and
     * VBLANK and at the next frame's flip, so that frame's re-flip is its first present: it
     * shows the owed frame and holds its own, never replaces the owed one. */
    ace_pace_flip(&p, 1, ACE_RATE_K2, 1, 967u);
    CHECK(ace_pace_take(&p) == ACE_SHOW_BETWEEN, "consecutive again");
    ace_pace_shown_between(&p, 40u, 968u);
    ace_pace_flip(&p, 0, ACE_RATE_K2, 1, 984u);
    CHECK(ace_pace_flip_kind(&p) == ACE_PRESENT_HELD, "the re-flip is the held present");
    ace_pace_held_missed(&p, 1);                         /* the re-flip's present: busy */
    ace_pace_held_missed(&p, 1);                         /* its VBLANK: busy */
    ace_pace_flip(&p, 1, ACE_RATE_K2, 1, 1000u);    /* verdict OWED, its present busy */
    ace_pace_flip(&p, 0, ACE_RATE_K2, 1, 1017u);
    CHECK(ace_pace_take(&p) == ACE_SHOW_OWED && ace_pace_flip_kind(&p) == ACE_PRESENT_REAL && p.held &&
              p.superseded == 0u && p.busy == 4u,
          "the re-flip of a newer frame shows the owed frame (superseded %llu, busy %llu)",
          (unsigned long long)p.superseded, (unsigned long long)p.busy);
    /* That present fails, and the renderer can present again: nothing reached the screen, so the
     * frame stays owed and the verdict stands for the present that takes over. */
    ace_pace_owed_failed(&p);
    CHECK(p.held && p.owed && p.busy == 5u && p.superseded == 0u, "a failed present leaves the frame owed");
    CHECK(ace_pace_take(&p) == ACE_SHOW_OWED, "the present that takes over shows the owed frame");
    ace_pace_shown_owed(&p, 43u, 1018u);
    CHECK(ace_pace_held_shown(&p) == 968u && p.held && p.owed,
          "the re-flip's own frame is owed: its present showed the older one");
    CHECK(ace_pace_vblank(&p, 44u) && ace_pace_held_shown(&p) == 1018u && !p.held,
          "then the newer frame at its VBLANK");
    /* An OWED verdict that no present took before a VBLANK showed the held frame owes nothing:
     * the present that takes it shows its own frame and keeps it. */
    ace_pace_flip(&p, 1, ACE_RATE_K2, 1, 1050u);
    CHECK(ace_pace_take(&p) == ACE_SHOW_BETWEEN, "consecutive after the re-flip");
    ace_pace_shown_between(&p, 46u, 1051u);
    ace_pace_held_missed(&p, 1);
    ace_pace_flip(&p, 1, ACE_RATE_K2, 1, 1083u);    /* verdict OWED, its present busy */
    CHECK(ace_pace_vblank(&p, 48u) && ace_pace_held_shown(&p) == 1051u && !p.held, "its VBLANK shows it");
    CHECK(ace_pace_take(&p) == ACE_SHOW_KEEP && p.superseded == 0u, "a stale OWED verdict shows its own frame");
    /* A failed held present, or a closed window, gives the frame up, and it is counted. */
    ace_pace_flip(&p, 1, ACE_RATE_K2, 1, 1117u);
    CHECK(ace_pace_take(&p) == ACE_SHOW_BETWEEN, "consecutive again");
    ace_pace_shown_between(&p, 50u, 1118u);
    ace_pace_held_missed(&p, 0);
    CHECK(!p.held && !p.owed && p.superseded == 1u && !ace_pace_vblank(&p, 51u),
          "a failed held present gives the frame up");
    /* Nothing held: a miss changes nothing. */
    const uint64_t busy_before = p.busy;
    ace_pace_held_missed(&p, 1);
    ace_pace_owed_failed(&p);
    CHECK(!p.held && !p.owed && p.busy == busy_before, "a miss with nothing held counted something");
    /* An in-between is made only of consecutive frames. The frame flipped at 700 never reached
     * a present (the presenter's slot rule dropped it): the pass still holds the one before, so
     * the next frame is shown as it is and kept, never blended with a frame two steps back. */
    ace_pace_reset(&p);
    ace_pace_flip(&p, 1, ACE_RATE_K2, 1, 650u);
    CHECK(ace_pace_take(&p) == ACE_SHOW_BETWEEN, "consecutive: an in-between");
    ace_pace_flip(&p, 1, ACE_RATE_K2, 1, 667u);
    CHECK(ace_pace_take(&p) == ACE_SHOW_BETWEEN && p.unpaired == 0u, "consecutive again");
    ace_pace_flip(&p, 1, ACE_RATE_K2, 1, 700u);          /* its present is dropped */
    ace_pace_flip(&p, 0, ACE_RATE_K2, 1, 717u);
    CHECK(ace_pace_take(&p) == ACE_SHOW_REAL, "the re-flip after the drop shows the real frame");
    ace_pace_flip(&p, 1, ACE_RATE_K2, 1, 733u);
    CHECK(ace_pace_take(&p) == ACE_SHOW_KEEP && p.unpaired == 1u,
          "after a dropped frame, no in-between: the real frame is shown and kept");
    ace_pace_flip(&p, 1, ACE_RATE_K2, 1, 767u);
    CHECK(ace_pace_take(&p) == ACE_SHOW_BETWEEN && p.unpaired == 1u, "the next pair is consecutive");
    /* The report's numbers. */
    AcePaceStats st;
    memset(&st, 0, sizeof(st));
    ace_pace_stats_add(&st, ACE_PRESENT_BETWEEN, 1000000000ull);
    ace_pace_stats_add(&st, ACE_PRESENT_HELD, 1016683000ull);
    ace_pace_stats_add(&st, ACE_PRESENT_BETWEEN, 1033366000ull);
    ace_pace_stats_add(&st, ACE_PRESENT_REAL, 2033366000ull);
    CHECK(st.kind[ACE_PRESENT_BETWEEN] == 2u && st.kind[ACE_PRESENT_HELD] == 1u &&
          st.kind[ACE_PRESENT_REAL] == 1u, "presents counted by kind");
    CHECK(st.interval_count == 3u && st.interval[16] == 2u && st.interval[ACE_PACE_BINS - 1u] == 1u,
          "intervals fall in 1 ms bins, the last open-ended");
}

/* ---- smooth motion: stepping aside (contract 10.6) ------------------------------------------- */

/* A 30 FPS game on a device: `trouble` of every eight real frames come late or not at all while an
 * in-between is made, and each in-between takes the graphics chip `cost` ns. */
typedef struct { uint32_t trouble; uint64_t cost; } StepDevice;
#define STEP_PAIR 33366666ull
#define STEP_S 1000000000ull

/* Runs the rule from *ns for `secs` seconds and returns the number of steps down. */
static uint32_t step_run(AceStep *s, uint64_t *ns, uint32_t secs, StepDevice dev) {
    uint32_t steps = 0;
    const uint64_t end = *ns + (uint64_t)secs * STEP_S;
    for (uint32_t n = 0; *ns < end; n++, *ns += STEP_PAIR) {
        if (s->now && dev.cost) ace_step_cost(s, dev.cost);
        steps += ace_step_frame(s, *ns, s->now && n % 8u < dev.trouble ? 1u : 0u) != ACE_STEP_NONE;
    }
    return steps;
}

static void cell_step(void) {
    const StepDevice fast = { 0u, 2000000ull }, slow = { 4u, 6000000ull }, dear = { 0u, 9000000ull };
    AceStep s;
    uint64_t ns = 0;

    /* A fast device: ten minutes and never a step. Its share is half of one VBLANK. */
    ace_step_reset(&s, 1u, STEP_PAIR);
    CHECK(ace_step_share_ns(&s) == STEP_PAIR / 4u, "the share of one in-between: %llu ns",
          (unsigned long long)ace_step_share_ns(&s));
    CHECK(step_run(&s, &ns, 600u, fast) == 0u && s.now == 1u, "a fast device stepped aside");

    /* A slow device: aside within a second and a quarter, then one short try after each pause, and
     * each pause twice the one before, up to the longest. */
    ace_step_reset(&s, 1u, STEP_PAIR);
    ns = 5u * STEP_S;
    uint64_t from = ns, pause = ACE_STEP_PAUSE_NS;
    for (int try_ = 0; try_ < 9; try_++) {
        while (ace_step_frame(&s, ns, (ns / STEP_PAIR) % 2u) == ACE_STEP_NONE && ns - from < 10u * STEP_S) ns += STEP_PAIR;
        CHECK(!s.now && ns - from <= 1250000000ull, "try %d: aside after %llu ms", try_,
              (unsigned long long)((ns - from) / 1000000ull));
        CHECK(s.pause_ns == pause, "try %d: a pause of %llu s", try_, (unsigned long long)(s.pause_ns / STEP_S));
        const uint64_t down = ns;
        while (!s.now) { ns += STEP_PAIR; (void)ace_step_frame(&s, ns, 0u); }
        CHECK(ns - down >= pause && ns - down <= pause + STEP_PAIR, "try %d: tried again after %llu ms", try_,
              (unsigned long long)((ns - down) / 1000000ull));
        from = ns;
        pause = pause * 2u > ACE_STEP_PAUSE_MAX_NS ? ACE_STEP_PAUSE_MAX_NS : pause * 2u;
    }
    CHECK(s.steps[ACE_STEP_SLOW] == 9u && !s.steps[ACE_STEP_DEAR], "the reason is counted: %llu slow",
          (unsigned long long)s.steps[ACE_STEP_SLOW]);
    /* The #5721 device: about half its real frames late. Ten minutes hold few tries. */
    ace_step_reset(&s, 1u, STEP_PAIR);
    ns = 0;
    CHECK(step_run(&s, &ns, 600u, slow) <= 6u && !s.now, "a slow device flaps: %llu steps",
          (unsigned long long)s.steps[ACE_STEP_SLOW]);

    /* One hitch of a quarter second, wherever it falls against the slices: never a step. */
    for (uint64_t at = 0; at < ACE_STEP_SLICE_NS; at += 7000000ull) {
        ace_step_reset(&s, 1u, STEP_PAIR);
        uint32_t steps = 0;
        for (ns = 0; ns < 4u * STEP_S; ns += STEP_PAIR) {
            const int bad = ns >= STEP_S + at && ns < STEP_S + at + ACE_STEP_SLICE_NS;
            ace_step_cost(&s, bad ? 60000000ull : 2000000ull);
            steps += ace_step_frame(&s, ns, bad ? 2u : 0u) != ACE_STEP_NONE;
        }
        CHECK(steps == 0u, "one hitch at %llu ms stepped aside", (unsigned long long)((STEP_S + at) / 1000000ull));
    }
    /* A game that stands still (a load) says nothing, and cuts off the slices before it. */
    ace_step_reset(&s, 1u, STEP_PAIR);
    ns = 0;
    (void)step_run(&s, &ns, 0u, slow);
    for (uint32_t n = 0; n < 60u; n++, ns += 200000000ull)
        CHECK(ace_step_frame(&s, ns, 1u) == ACE_STEP_NONE, "five frames a second were judged");

    /* A device that gets hot: the graphics time creeps up from 4 ms, and the rule steps aside for
     * its cost, once it passes the share and before any frame was late. */
    ace_step_reset(&s, 1u, STEP_PAIR);
    AceStepWhy why = ACE_STEP_NONE;
    uint64_t cost = 4000000ull;
    for (ns = 0; why == ACE_STEP_NONE && ns < 900u * STEP_S; ns += STEP_PAIR, cost += 1000u) {
        ace_step_cost(&s, cost);
        why = ace_step_frame(&s, ns, 0u);
    }
    CHECK(why == ACE_STEP_DEAR && cost > STEP_PAIR / 4u && cost < STEP_PAIR / 4u + 50000u,
          "hot: stepped aside (%d) at %llu ns", (int)why, (unsigned long long)cost);
    /* It cools down: the next try stays, and once that has lasted, the next pause is a first one. */
    CHECK(step_run(&s, &ns, 100u, fast) == 0u && s.now == 1u && s.pause_ns == ACE_STEP_PAUSE_NS,
          "a device that recovered did not get its in-betweens back");
    CHECK(step_run(&s, &ns, 3u, dear) == 1u && s.pause_ns == ACE_STEP_PAUSE_NS,
          "a try that lasted left a pause of %llu s", (unsigned long long)(s.pause_ns / STEP_S));
    /* A try that did not last a minute does not. */
    CHECK(step_run(&s, &ns, 30u, fast) == 0u && s.now == 1u && step_run(&s, &ns, 3u, dear) == 1u &&
              s.pause_ns == 2u * ACE_STEP_PAUSE_NS, "a short try left a pause of %llu s",
          (unsigned long long)(s.pause_ns / STEP_S));

    /* A break drops what was seen: slow stretches of half a second between breaks are no window. */
    ace_step_reset(&s, 1u, STEP_PAIR);
    ns = 0;
    for (uint32_t n = 0; n < 300u; n++, ns += STEP_PAIR) {
        if (n % 18u == 0u) ace_step_break(&s);
        CHECK(ace_step_frame(&s, ns, 1u) == ACE_STEP_NONE, "judged across a break");
    }
}

/* The rule with more in-betweens: fewer first, none at last, and back up the same way. */
static void cell_step_levels(void) {
    AceStep s;
    uint64_t ns = 0;
    static const uint32_t down[] = { 5u, 2u, 1u, 0u, 0u }, up[] = { 1u, 2u, 4u, 8u, 11u, 11u };
    ace_step_reset(&s, 11u, STEP_PAIR);   /* 30 FPS on 360 Hz */
    CHECK(ace_step_share_ns(&s) == STEP_PAIR / 24u, "eleven in-betweens share %llu ns",
          (unsigned long long)ace_step_share_ns(&s));
    for (int i = 0; i < 5; i++) {
        AceStepWhy why = ACE_STEP_NONE;
        for (int n = 0; n < 60 && s.now && why == ACE_STEP_NONE; n++, ns += STEP_PAIR)
            why = ace_step_frame(&s, ns, 1u);
        CHECK(s.now == down[i], "step %d leaves %u in-betweens, not %u", i + 1, s.now, down[i]);
    }
    /* What one in-between may take grows as there are fewer. */
    ace_step_reset(&s, 5u, STEP_PAIR);
    const StepDevice four_ms = { 0u, 4000000ull };
    ns = 0;
    CHECK(step_run(&s, &ns, 9u, four_ms) == 1u && s.now == 2u && s.steps[ACE_STEP_DEAR] == 1u,
          "4 ms each: %u of five in-betweens left", s.now);
    ace_step_reset(&s, 11u, STEP_PAIR);
    s.now = 0;
    s.pause_ns = ACE_STEP_PAUSE_NS;
    for (int i = 0; i < 6; i++) {
        ns += ACE_STEP_PAUSE_NS;
        (void)ace_step_frame(&s, ns, 0u);
        CHECK(s.now == up[i], "try %d makes %u in-betweens, not %u", i + 1, s.now, up[i]);
    }
}

/* ---- smooth motion at the display's own rate (contract 10.5) ---------------------------------- */

/* A game and a display on one fake clock, in picoseconds so that no rate is rounded: a new real frame
 * every `per_frame` VBLANKs of 60000/1001 Hz, and refreshes of `hz_milli` thousandths of a hertz. */
#define MATCH_VBLANK_PS 16683333333ull
typedef struct {
    uint32_t hz_milli, per_frame, betweens;
    uint64_t phase_ps;                   /* the first refresh after the first frame */
    uint64_t jitter_ps;                  /* an arrival comes up to this much after its VBLANK */
    uint64_t late_frame, late_ps;        /* that frame comes this much later still, 0 for none */
} MatchCase;
typedef struct {
    uint64_t reals, betweens, holds, arrivals;
    uint32_t backward, repeated, order, brief;   /* what must never happen */
    uint64_t alone;                      /* refreshes before a second frame came: no in-between can be made */
    double delay_ms, delay_max_ms;       /* arrival to the refresh that shows the frame */
    double step_max;                     /* the longest move between two refreshes in a row, in frames */
    AceMatch m;
} MatchRun;

static void match_run(const MatchCase *c, uint32_t secs, MatchRun *r) {
    static uint64_t came[4096];
    const uint64_t refresh = 1000000000000000ull / c->hz_milli, pair = MATCH_VBLANK_PS * c->per_frame;
    const uint64_t end = (uint64_t)secs * 1000000000000ull;
    uint64_t next = 1u, frame_at = 0;
    double last = 0.0;
    int held = 0;
    uint32_t stayed = 0;
    memset(r, 0, sizeof(*r));
    ace_match_reset(&r->m);
    ace_match_rates(&r->m, refresh / 1000u, pair / 1000u, c->betweens);
    for (uint64_t t = c->phase_ps; t < end; t += refresh) {
        while (frame_at <= t && next < 4096u) {
            came[next++] = frame_at;
            ace_match_frame(&r->m);
            r->arrivals++;
            frame_at = (next - 1u) * pair + (c->jitter_ps ? next * 7919u % 1000u * (c->jitter_ps / 1000u) : 0u) +
                       (next == c->late_frame ? c->late_ps : 0u);
        }
        const AceMatchShow s = ace_match_present(&r->m);
        stayed++;
        if (s.kind == ACE_MATCH_HOLD) {
            if (r->arrivals < 2u) r->alone++;
            else r->holds++;
            held = 1;
            continue;
        }
        if (last > 0.0 && stayed < r->m.every) r->brief++;        /* the picture before had more refreshes */
        stayed = 0;
        const double at = (double)(s.frame - 1u) + s.at;
        if (at < last) r->backward++;
        if (at == last) r->repeated++;
        if (s.frame > r->arrivals) r->order++;                    /* shown before it was made */
        if (!held && last > 0.0 && at - last > r->step_max) r->step_max = at - last;
        held = 0;
        last = at;
        if (s.kind == ACE_MATCH_BETWEEN) {
            r->betweens++;
            if (!(s.at > 0.0 && s.at < 1.0) || s.frame < 2u) r->order++;   /* the first has none before it */
            continue;
        }
        r->reals++;
        const double delay = (double)(t - came[s.frame]) / 1e9;
        r->delay_ms += delay;
        if (delay > r->delay_max_ms) r->delay_max_ms = delay;
    }
    if (r->reals) r->delay_ms /= (double)r->reals;
}

static void cell_match(void) {
    static const uint32_t k_hz[] = { 59940u, 60000u, 90000u, 120000u, 144000u, 165000u, 240000u, 360000u };
    MatchRun r;
    printf("ace-selftest: smooth motion at the display's rate: the delay of a real frame, mean and longest\n");
    for (uint32_t per = 1u; per <= 2u; per++) {
        for (size_t i = 0; i < sizeof(k_hz) / sizeof(k_hz[0]); i++) {
            const double refresh_ms = 1e6 / (double)k_hz[i], pair_ms = 16.683333 * per;
            const uint32_t most = ace_match_most(1000000000000ull / k_hz[i], MATCH_VBLANK_PS * per / 1000u);
            for (int phase = 0; phase < 4; phase++) {
                const MatchCase c = { k_hz[i], per, most, (uint64_t)phase * 1000000000000000ull / k_hz[i] / 4u, 0u, 0u, 0u };
                match_run(&c, 30u, &r);
                const double seen = (double)(r.reals + r.betweens + r.alone) / 30.0;
                CHECK(!r.backward && !r.repeated && !r.order && !r.m.lost,
                      "%u FPS on %u mHz: %u backward, %u repeated, %u early, %llu lost", 60u / per, k_hz[i],
                      r.backward, r.repeated, r.order, (unsigned long long)r.m.lost);
                CHECK(r.reals + 1u >= r.arrivals && r.reals <= r.arrivals, "%u FPS on %u mHz: %llu of %llu real frames",
                      60u / per, k_hz[i], (unsigned long long)r.reals, (unsigned long long)r.arrivals);
                /* A new picture on every refresh. A display a little faster than a multiple of the
                 * game has that many refreshes too many, and no pace can fill them with a frame
                 * the game has not made: 360 Hz has 0.36 a second more than 6 times 59.94. */
                const double multiple = (double)(most + 1u) * 1000.0 / pair_ms;
                const double drift = (double)k_hz[i] / 1000.0 - multiple;
                const double extra = drift > 0.0 && drift < multiple * 0.01 ? drift * 30.0 : 0.0;
                CHECK(most ? (double)r.holds <= extra + 2.0 && r.m.skipped <= 2u : r.betweens == 0u,
                      "%u FPS on %u mHz: %llu refreshes had no new picture, %llu in-betweens left out", 60u / per,
                      k_hz[i], (unsigned long long)r.holds, (unsigned long long)r.m.skipped);
                CHECK(!most || seen > ((double)k_hz[i] / 1000.0 - extra / 30.0) - 0.2, "%u FPS on %u mHz: %.2f pictures a second",
                      60u / per, k_hz[i], seen);
                CHECK(r.delay_max_ms < (most ? pair_ms + 1.51 * refresh_ms : refresh_ms * 1.01),
                      "%u FPS on %u mHz: a real frame came %.2f ms late", 60u / per, k_hz[i], r.delay_max_ms);
                /* The first refresh after a frame came is half a refresh away here. The rest is the
                 * delay the in-betweens add: one frame of the game less one refresh. */
                const double added = r.delay_ms - refresh_ms / 2.0;
                if (phase == 2)
                    CHECK(!most || (added > pair_ms - refresh_ms - 1.0 && added < pair_ms - refresh_ms + 1.0),
                          "%u FPS on %u mHz: %.2f ms added, not %.2f", 60u / per, k_hz[i], added, pair_ms - refresh_ms);
                if (phase == 2)
                    printf("ace-selftest:   %u FPS on %7.3f Hz: %2u in-betweens at most, %5.1f ms, %5.1f ms\n",
                           60u / per, (double)k_hz[i] / 1000.0, most, r.delay_ms, r.delay_max_ms);
            }
        }
    }

    /* Every rate from 48 to 500 Hz with one to twelve in-betweens allowed, so steps of every size: no
     * picture is named before its frames came, and each stays for the refreshes it was given. */
    uint32_t bad = 0;
    for (uint32_t hz = 48000u; hz <= 500000u; hz += 1000u) {
        for (uint32_t per = 1u; per <= 2u; per++) {
            for (uint32_t allowed = 1u; allowed <= 12u; allowed++) {
                const MatchCase c = { hz, per, allowed, 0u, 0u, 0u, 0u };
                match_run(&c, 4u, &r);
                /* A display slower than the game can't show every frame. */
                const int all = (uint64_t)hz * per < 59940u || (!r.m.lost && r.reals + 2u >= r.arrivals);
                if (!r.order && !r.backward && !r.repeated && !r.brief && all) continue;
                if (!bad++) CHECK(0, "%u FPS on %u mHz, %u allowed: %u early, %u backward, %u repeated, %u brief, "
                                     "%llu lost, %llu of %llu real frames", 60u / per, hz, allowed, r.order, r.backward, r.repeated,
                                  r.brief, (unsigned long long)r.m.lost, (unsigned long long)r.reals,
                                  (unsigned long long)r.arrivals);
            }
        }
    }
    CHECK(!bad, "%u of 10872 pairs of rates broke the pace", bad);

    /* 30 FPS on a display at exactly twice its rate is smooth=x2: the middle, then the frame. */
    AceMatch m;
    ace_match_reset(&m);
    ace_match_rates(&m, 16683333u, 33366666u, 1u);
    ace_match_frame(&m);
    AceMatchShow s = ace_match_present(&m);
    CHECK(s.kind == ACE_MATCH_REAL && s.frame == 1u, "the first frame is shown as itself");
    (void)ace_match_present(&m);
    for (uint64_t f = 2u; f < 200u; f++) {
        ace_match_frame(&m);
        s = ace_match_present(&m);
        CHECK(s.kind == ACE_MATCH_BETWEEN && s.frame == f && s.at == 0.5, "frame %llu: its flip shows %d at %.3f",
              (unsigned long long)f, (int)s.kind, s.at);
        s = ace_match_present(&m);
        CHECK(s.kind == ACE_MATCH_REAL && s.frame == f, "frame %llu: then the frame", (unsigned long long)f);
    }
    /* Three on 120 Hz: the quarters. */
    ace_match_rates(&m, 8341666u, 33366666u, 3u);
    for (uint64_t f = 200u; f < 300u; f++) {
        ace_match_frame(&m);
        for (int q = 1; q <= 4; q++) {
            s = ace_match_present(&m);
            CHECK(s.frame == f && s.kind == (q == 4 ? ACE_MATCH_REAL : ACE_MATCH_BETWEEN) &&
                      s.at > q * 0.25 - 1e-6 && s.at < q * 0.25 + 1e-6,
                  "a quarter of the way %d: frame %llu at %.4f", q, (unsigned long long)s.frame, s.at);
        }
    }

    /* Arrivals that jitter by up to 3 ms, more than a refresh at 360 Hz: the pictures run a little
     * later, and the jitter does not show as a hold and a skip for each frame. */
    static const uint32_t k_jitter_hz[] = { 60000u, 144000u, 360000u };
    for (size_t i = 0; i < 3u; i++) {
        const MatchCase c = { k_jitter_hz[i], 2u, 11u, 3000000000ull, 3000000000ull, 0u, 0u };
        match_run(&c, 30u, &r);
        CHECK(!r.backward && !r.repeated && !r.order && !r.m.lost && r.reals + 2u >= r.arrivals,
              "jitter on %u mHz: %u backward, %u repeated, %llu lost", k_jitter_hz[i], r.backward, r.repeated,
              (unsigned long long)r.m.lost);
        CHECK(r.holds <= 40u, "jitter on %u mHz: %llu holds in 30 s", k_jitter_hz[i], (unsigned long long)r.holds);
    }

    /* One frame 25 ms late: the real frame before it stays, nothing runs backward, every real frame is
     * shown, and the delay it added is worked off by leaving out in-betweens. */
    for (size_t i = 0; i < sizeof(k_hz) / sizeof(k_hz[0]); i++) {
        const MatchCase c = { k_hz[i], 2u, 11u, 1000000000ull, 0u, 100u, 25000000000ull };
        match_run(&c, 30u, &r);
        CHECK(!r.backward && !r.repeated && !r.order && !r.m.lost && r.reals + 1u >= r.arrivals && r.m.late &&
                  r.m.skipped, "a late frame on %u mHz: %llu real frames of %llu, %llu left out", k_hz[i],
              (unsigned long long)r.reals, (unsigned long long)r.arrivals, (unsigned long long)r.m.skipped);
        const double behind = (double)r.m.newest - r.m.x;
        CHECK(behind <= 1.0, "a late frame on %u mHz: still %.2f frames behind", k_hz[i], behind);
    }

    /* A display that changes its rate, a title that goes from 30 to 60 and back before the detector
     * says so, and a title that is not steady: in order, forward, and every real frame shown. */
    static const struct { uint64_t refresh, pair; uint32_t betweens, every_refreshes, refreshes; } k_leg[] = {
        { 6944444u, 33366666u, 4u, 5u, 500u },  { 16666666u, 33366666u, 1u, 2u, 200u },
        { 2777777u, 33366666u, 11u, 12u, 900u }, { 2777777u, 33366666u, 11u, 6u, 180u },
        { 2777777u, 16683333u, 5u, 6u, 600u },  { 2777777u, 0u, 5u, 9u, 300u },
        { 8333333u, 33366666u, 3u, 4u, 300u },  { 8333333u, 33366666u, 0u, 4u, 100u },
        { 16666666u, 33366666u, 1u, 1u, 40u },  { 8333333u, 33366666u, 3u, 4u, 300u },
    };
    ace_match_reset(&m);
    uint64_t arrived = 0, reals = 0, last_real = 0;
    double last = 0.0;
    for (size_t leg = 0; leg < sizeof(k_leg) / sizeof(k_leg[0]); leg++) {
        ace_match_rates(&m, k_leg[leg].refresh, k_leg[leg].pair, k_leg[leg].betweens);
        for (uint32_t n = 0; n < k_leg[leg].refreshes; n++) {
            if (n % k_leg[leg].every_refreshes == 0u) { ace_match_frame(&m); arrived++; }
            s = ace_match_present(&m);
            if (s.kind == ACE_MATCH_HOLD) continue;
            const double at = (double)(s.frame - 1u) + s.at;
            CHECK(at > last && s.frame <= arrived, "leg %zu, refresh %u: %.3f after %.3f", leg, n, at, last);
            last = at;
            if (s.kind != ACE_MATCH_REAL) continue;
            CHECK(s.frame == last_real + 1u, "leg %zu: frame %llu after %llu", leg, (unsigned long long)s.frame,
                  (unsigned long long)last_real);
            last_real = s.frame;
            reals++;
        }
        CHECK((double)arrived - m.x < 2.0, "leg %zu ends %.2f frames behind", leg, (double)arrived - m.x);
        if (!k_leg[leg].pair) CHECK(m.shown == arrived, "a title that is not steady waits");
    }
    CHECK(reals + 1u >= arrived && !m.lost, "%llu of %llu real frames", (unsigned long long)reals,
          (unsigned long long)arrived);

    /* From twelve short steps to one long one just before a real frame: that frame is next, and the
     * step past it is not kept as a lead over the frames to come. */
    ace_match_reset(&m);
    ace_match_rates(&m, 2780555u, 33366666u, 11u);
    ace_match_frame(&m);
    ace_match_frame(&m);
    do s = ace_match_present(&m); while (!(s.kind == ACE_MATCH_BETWEEN && s.frame == 2u && s.at > 0.9));
    ace_match_rates(&m, 13333333u, 16683333u, 1u);
    s = ace_match_present(&m);
    CHECK(s.kind == ACE_MATCH_REAL && s.frame == 2u && m.x == 2.0, "a longer step: frame %llu, x %.2f",
          (unsigned long long)s.frame, m.x);

    /* Five frames within one refresh: more than can be kept. The newest is shown at once, and the four
     * that never were are counted. */
    for (int i = 0; i < 5; i++) ace_match_frame(&m);
    s = ace_match_present(&m);
    CHECK(s.kind == ACE_MATCH_REAL && s.frame == 7u && m.lost == 4u, "five at once: frame %llu, %llu lost",
          (unsigned long long)s.frame, (unsigned long long)m.lost);
    /* The same with three refreshes for each picture: this one has three as well. */
    ace_match_reset(&m);
    ace_match_rates(&m, 5561111u, 33366666u, 1u);
    for (int i = 0; i < 5; i++) ace_match_frame(&m);
    s = ace_match_present(&m);
    CHECK(m.every == 3u && s.kind == ACE_MATCH_REAL && s.frame == 5u, "every %u: frame %llu", m.every,
          (unsigned long long)s.frame);
    ace_match_frame(&m);
    CHECK(ace_match_present(&m).kind == ACE_MATCH_HOLD && ace_match_present(&m).kind == ACE_MATCH_HOLD &&
              ace_match_present(&m).kind == ACE_MATCH_BETWEEN, "a caught-up picture did not keep its refreshes");

    /* 30 FPS on 90 Hz with one in-between of two allowed: each picture stays two refreshes, so 45 a
     * second, and every other step ends exactly halfway to a real frame. None is left empty. */
    const MatchCase halfway = { 90000u, 2u, 1u, 0u, 0u, 0u, 0u };
    match_run(&halfway, 30u, &r);
    CHECK(!r.order && !r.brief && !r.m.lost && r.reals + r.betweens >= 45u * 30u - 6u,
          "one of two in-betweens on 90 Hz: %llu pictures in 30 s", (unsigned long long)(r.reals + r.betweens));

    /* Fewer in-betweens (AceStep) on 360 Hz: never more than allowed, each real frame once, and
     * with none the frame is shown at the first refresh after it came. */
    for (uint32_t allowed = 0; allowed <= 12u; allowed++) {
        const MatchCase c = { 360000u, 2u, allowed, 1000000000ull, 0u, 0u, 0u };
        match_run(&c, 30u, &r);
        CHECK(r.betweens <= (uint64_t)allowed * r.arrivals && r.reals + 1u >= r.arrivals && !r.backward && !r.repeated &&
                  !r.m.lost && (allowed || r.delay_max_ms < 2.8), "%u allowed: %llu in-betweens for %llu frames",
              allowed, (unsigned long long)r.betweens, (unsigned long long)r.arrivals);
        CHECK(allowed == 0u || r.betweens > 0u, "%u allowed: none made", allowed);
    }
}

/* The rule in a run: a 30 FPS title whose flips and held presents go through ace_flip. FEED_LATE: the
 * display misses the held present of every second frame, so that frame shows with the next flip, a
 * VBLANK late. FEED_NONE: it takes no present at all. FEED_UNSEEN: the same, because the window can
 * show nothing. The real frames are numbered, so the feed knows which one each picture is. */
typedef enum { FEED_ALL = 0, FEED_LATE, FEED_NONE, FEED_UNSEEN } FeedDisplay;
typedef struct {
    uint32_t vc;
    uint64_t ns;
    uint32_t reals, betweens;
    uint32_t flipped, held, shown;   /* frames by number: the newest, the held one, the last shown */
    uint32_t skipped, backward;      /* frames left out, and shown again or after a newer one */
} StepFeed;

static void feed_real(StepFeed *f, uint32_t frame) {
    f->reals++;
    if (frame <= f->shown) f->backward++;
    else f->skipped += frame - f->shown - 1u;
    f->shown = frame;
}

static void step_feed(StepFeed *f, uint32_t vblanks, int paced, FeedDisplay display, uint64_t cost) {
    const int none = display == FEED_NONE || display == FEED_UNSEEN;
    f->reals = f->betweens = 0;
    for (uint32_t i = 0; i < vblanks; i++) {
        f->vc++;
        f->ns += 16683333u;
        ace_note_display_vblank(paced, 1);
        if (f->vc % 2u == 0u) {
            ace_note_target_draw(0x0u);
            (void)ace_flip(0x0u, 0x22000u, f->vc, f->ns);
            f->flipped++;
            if (none) {
                ace_smooth_flip_busy();
                ace_smooth_note_unseen(display == FEED_UNSEEN);
                continue;
            }
            switch (ace_smooth_take()) {
            case ACE_SHOW_BETWEEN:
                ace_smooth_shown_between(f->ns);
                ace_smooth_note_present(ACE_PRESENT_BETWEEN, f->ns);
                if (cost) ace_smooth_note_cost(cost);
                f->betweens++;
                f->held = f->flipped;
                break;
            case ACE_SHOW_OWED:
                ace_smooth_shown_owed(f->ns);
                ace_smooth_note_present(ACE_PRESENT_HELD, f->ns);
                feed_real(f, f->held);
                f->held = f->flipped;
                break;
            default:
                ace_smooth_note_present(ACE_PRESENT_REAL, f->ns);
                feed_real(f, f->flipped);
            }
            ace_smooth_note_unseen(0);
        } else if (ace_smooth_vblank(f->vc)) {
            if (none || (display == FEED_LATE && f->vc % 4u == 1u)) {
                ace_smooth_held_missed(1);
            } else {
                ace_smooth_note_present(ACE_PRESENT_HELD, f->ns);
                feed_real(f, f->held);
            }
        }
    }
}

static void cell_step_run(void) {
    static const char spec[] =
        "v1;tier=enhanced;af=16;text=on;readout=on;notice=on;wide=off;smooth=x2;sas=off;tess=off;twin=off";
    AceStepStats st;
    AcePaceStats ps;
    AceReadoutView v;
    StepFeed f;
    char json[ACE_REPORT_MAX];

    /* A device that keeps up is left alone, and the player hears nothing. */
    (void)ace_init_spec(spec, NULL);
    memset(&f, 0, sizeof(f));
    step_feed(&f, 3600u, 1, FEED_ALL, 2000000u);
    ace_step_stats(&st);
    CHECK(!st.aside && !st.steps[ACE_STEP_SLOW] && !st.steps[ACE_STEP_DEAR] && !ace_smooth_aside_notice() &&
              f.betweens > 1700u, "a device that keeps up: %u in-betweens", f.betweens);
    /* Late real frames: aside, no in-between left, every real frame shown at its own flip, none
     * lost on the way, the readout's OFF, and one message for the run. */
    step_feed(&f, 150u, 1, FEED_LATE, 2000000u);
    ace_step_stats(&st);
    CHECK(st.aside && st.steps[ACE_STEP_SLOW] == 1u, "late frames did not step aside");
    CHECK(ace_smooth_aside_notice() == 1 && ace_smooth_aside_notice() == 0, "the player is told once");
    step_feed(&f, 240u, 1, FEED_LATE, 0u);
    ace_pace_stats(&ps);
    CHECK(f.betweens == 0u && f.reals == 120u && ps.superseded == 0u,
          "aside: %u in-betweens, %u of 120 real frames, %llu lost", f.betweens, f.reals,
          (unsigned long long)ps.superseded);
    /* The frame held or owed at the step came first: every frame once, in the game's order. */
    CHECK(!f.skipped && !f.backward && f.shown == f.flipped,
          "stepping aside left out %u frames and showed %u again or late", f.skipped, f.backward);
    CHECK(ace_readout_view(&v) && strstr(v.text, "SMOOTH OFF") != NULL, "aside reads '%s'", v.text);
    /* The pause ends on a device that recovered. The first frame has no partner: it is kept, and
     * the second has its in-between again. */
    const uint64_t between = ps.kind[ACE_PRESENT_BETWEEN];
    step_feed(&f, 600u, 1, FEED_ALL, 2000000u);
    ace_step_stats(&st);
    ace_pace_stats(&ps);
    CHECK(!st.aside && ps.kind[ACE_PRESENT_BETWEEN] > between + 100u && st.aside_ns > 9900000000ull &&
              st.aside_ns < 10200000000ull && ps.superseded == 0u, "the try after the pause: aside %d, %llu ms",
          st.aside, (unsigned long long)(st.aside_ns / 1000000ull));
    CHECK(ace_report_json(json, sizeof(json)) > 0 && strstr(json, "\"unpaired\": 1") &&
              strstr(json, "\"gpu_ms\": {\"count\": ") && strstr(json, "\"mean\": 2.00, \"max\": 2.00}") &&
              strstr(json, "\"why\": \"slow\", \"left\": 0, \"pause_s\": 10}]"),
          "the report says when and why:\n%s", json);
    /* An in-between dearer than its share, and later steps tell the player nothing new. */
    step_feed(&f, 150u, 1, FEED_ALL, 9000000u);
    ace_step_stats(&st);
    CHECK(st.aside && st.steps[ACE_STEP_DEAR] == 1u && !ace_smooth_aside_notice(), "a dear in-between");
    CHECK(!f.skipped && !f.backward, "a dear in-between: %u frames left out, %u again or late", f.skipped, f.backward);

    /* A display that takes nothing while the window is there: the frames are lost, and that is judged. */
    (void)ace_init_spec(spec, NULL);
    memset(&f, 0, sizeof(f));
    step_feed(&f, 600u, 1, FEED_ALL, 0u);
    step_feed(&f, 90u, 1, FEED_NONE, 0u);
    ace_step_stats(&st);
    CHECK(st.aside && st.steps[ACE_STEP_SLOW] == 1u && st.dropped == 0u, "lost frames did not step aside");

    /* A window that shows nothing (minimized) for a second, a minute and five and a half: no step, no
     * message, and in-betweens again at once. */
    static const uint32_t k_unseen[] = { 60u, 3600u, 19800u };
    for (size_t i = 0; i < sizeof(k_unseen) / sizeof(k_unseen[0]); i++) {
        (void)ace_init_spec(spec, NULL);
        memset(&f, 0, sizeof(f));
        step_feed(&f, 600u, 1, FEED_ALL, 0u);
        step_feed(&f, k_unseen[i], 1, FEED_UNSEEN, 0u);
        step_feed(&f, 120u, 1, FEED_ALL, 0u);
        ace_step_stats(&st);
        CHECK(!st.aside && !st.steps[ACE_STEP_SLOW] && !ace_smooth_aside_notice() && f.betweens >= 57u && !f.backward,
              "minimized for %u VBLANKs: aside %d, %llu steps, %u in-betweens in the two seconds after", k_unseen[i],
              st.aside, (unsigned long long)st.steps[ACE_STEP_SLOW], f.betweens);
    }
    /* Aside already when it is minimized: no try is spent there, so the pause does not grow, and the
     * first try comes when the window is back. A device that is still slow is then judged as before. */
    (void)ace_init_spec(spec, NULL);
    memset(&f, 0, sizeof(f));
    step_feed(&f, 600u, 1, FEED_LATE, 0u);
    step_feed(&f, 6000u, 1, FEED_UNSEEN, 0u);
    ace_step_stats(&st);
    CHECK(st.aside && st.steps[ACE_STEP_SLOW] == 1u, "minimized while aside: %llu steps",
          (unsigned long long)st.steps[ACE_STEP_SLOW]);
    step_feed(&f, 30u, 1, FEED_ALL, 0u);
    ace_step_stats(&st);
    CHECK(!st.aside && f.betweens > 10u, "no try when the window came back");
    step_feed(&f, 150u, 1, FEED_LATE, 0u);
    ace_step_stats(&st);
    CHECK(st.aside && st.steps[ACE_STEP_SLOW] == 2u, "a slow device was not judged after the window came back");

    /* Late frames for half a second before each pause of the run: what came before a pause is not
     * added to what comes after it. */
    (void)ace_init_spec(spec, NULL);
    memset(&f, 0, sizeof(f));
    step_feed(&f, 600u, 1, FEED_ALL, 0u);
    for (int i = 0; i < 20; i++) {
        step_feed(&f, 32u, 1, FEED_LATE, 0u);
        ace_pause_readout();
    }
    ace_step_stats(&st);
    CHECK(!st.steps[ACE_STEP_SLOW], "judged across a pause: %llu steps", (unsigned long long)st.steps[ACE_STEP_SLOW]);

    /* In-betweens the graphics chip had no time for count as trouble. */
    (void)ace_init_spec(spec, NULL);
    memset(&f, 0, sizeof(f));
    step_feed(&f, 240u, 1, FEED_ALL, 0u);
    for (int i = 0; i < 60; i++) {
        ace_smooth_note_dropped();
        step_feed(&f, 2u, 1, FEED_ALL, 0u);
    }
    ace_step_stats(&st);
    CHECK(st.aside && st.steps[ACE_STEP_SLOW] == 1u && st.dropped == 60u, "dropped in-betweens did not step aside");

    /* A run nobody paces (a deterministic clock) keeps every in-between. */
    (void)ace_init_spec(spec, NULL);
    memset(&f, 0, sizeof(f));
    step_feed(&f, 3600u, 0, FEED_LATE, 9000000u);
    ace_step_stats(&st);
    CHECK(!st.aside && !st.steps[ACE_STEP_SLOW] && !st.steps[ACE_STEP_DEAR], "an unpaced run stepped aside");
    /* Without smooth motion nothing is judged. */
    (void)ace_init_spec(k_good, NULL);
    memset(&f, 0, sizeof(f));
    step_feed(&f, 600u, 1, FEED_LATE, 9000000u);
    ace_step_stats(&st);
    CHECK(!st.aside && f.betweens == 0u && f.reals == 300u, "smooth motion off was judged");
}

/* ---- late pad sampling: the hold plan (contract 11.3.9) ------------------------------------ */

#define MS(x) ((uint64_t)((x) * 1000000.0))
#define PERIOD MS(16.683333)

/* One update of the plan: the boundary at `at` with the next deadline `deadline`, then `work` of
 * work after whatever hold the plan asks for. Returns the hold, and sets *late. */
static uint64_t plan_update(AcePadPlan *p, uint64_t at, uint64_t deadline, uint64_t work, int allow, int *late) {
    const uint64_t hold = ace_pad_plan_begin(p, at, deadline, PERIOD, allow);
    ace_pad_plan_release(p, at + hold);
    const int miss = ace_pad_plan_wait(p, at + hold + work);
    if (late) *late = (deadline && at + hold + work > deadline) || miss;
    return hold;
}

static void cell_pad_plan(void) {
    AcePadPlan p;
    int late = 0;
    uint64_t t = MS(1000);

    /* No hold until ACE_PAD_WARM updates were measured; then the hold leaves the longest work, a
       quarter of it again and the margin before the deadline. */
    ace_pad_plan_reset(&p);
    for (uint32_t i = 0; i < ACE_PAD_WARM; i++, t += PERIOD)
        CHECK(plan_update(&p, t, t + PERIOD, MS(4), 1, &late) == 0 && !late, "no hold while warming (%u)", i);
    uint64_t hold = plan_update(&p, t, t + PERIOD, MS(4), 1, &late);
    CHECK(hold == PERIOD - MS(4) - MS(1) - ACE_PAD_MARGIN_NS && !late,
          "a warm plan holds to the deadline minus 1.25x the work and the margin (%llu)", (unsigned long long)hold);
    CHECK(p.held_updates == 1 && p.measured == ACE_PAD_WARM + 1u, "the plan counts its holds and measures");

    /* Steady work never ends late: 600 updates of 2 to 6 ms of work, every one held. */
    ace_pad_plan_reset(&p);
    t = MS(1000);
    uint64_t lates = 0;
    for (uint32_t i = 0; i < 600; i++, t += PERIOD) {
        const uint64_t work = MS(2) + (uint64_t)(i * 7919u % 4001u) * 1000u;
        (void)plan_update(&p, t, t + PERIOD, work, 1, &late);
        lates += (uint64_t)late;
    }
    CHECK(lates == 0 && p.late_held == 0 && p.held_updates == 600u - ACE_PAD_WARM,
          "steady work: %llu late, %llu held", (unsigned long long)lates, (unsigned long long)p.held_updates);
    CHECK(p.hold_ns_sum / p.held_updates > MS(5), "the mean hold is several ms (%llu)",
          (unsigned long long)(p.hold_ns_sum / p.held_updates));

    /* A spike past the reserve is late once; then the plan holds nothing for the backoff and
       keeps a wider margin after it. */
    {
        hold = plan_update(&p, t, t + PERIOD, MS(15), 1, &late);
        t += PERIOD;
        CHECK(hold > 0 && late && p.late_held == 1, "a held update with a long spike is late");
        uint32_t held_after = 0;
        for (uint32_t i = 0; i < ACE_PAD_BACKOFF_UPDATES; i++, t += PERIOD)
            held_after += plan_update(&p, t, t + PERIOD, MS(4), 1, &late) != 0;
        CHECK(held_after == 0, "no hold during the backoff (%u)", held_after);
        CHECK(p.extra_margin_ns == ACE_PAD_MARGIN_STEP_NS, "the margin grew by one step");
        hold = plan_update(&p, t, t + PERIOD, MS(4), 1, &late);
        t += PERIOD;
        CHECK(hold == PERIOD - MS(4) - MS(1) - ACE_PAD_MARGIN_NS - ACE_PAD_MARGIN_STEP_NS,
              "after the backoff the plan holds again with the wider margin (%llu)", (unsigned long long)hold);
    }

    /* Work too long for any hold, a plan that may not hold, and no paced deadline: never held,
       still measured. */
    ace_pad_plan_reset(&p);
    t = MS(1000);
    for (uint32_t i = 0; i < 100; i++, t += PERIOD)
        CHECK(plan_update(&p, t, t + PERIOD, MS(12), 1, &late) == 0, "12 ms of work leaves no hold");
    for (uint32_t i = 0; i < 100; i++, t += PERIOD)
        CHECK(plan_update(&p, t, t + PERIOD, MS(1), 0, &late) == 0, "pad=off never holds");
    for (uint32_t i = 0; i < 100; i++, t += PERIOD)
        CHECK(plan_update(&p, t, 0, MS(1), 1, &late) == 0, "no deadline, no hold");
    CHECK(p.held_updates == 0 && p.measured == 300 && p.updates == 300, "measured without a hold");

    /* Updates that never wait for a VBLANK are unmeasured and restart the warm count. */
    ace_pad_plan_reset(&p);
    t = MS(1000);
    for (uint32_t i = 0; i < 200; i++, t += PERIOD)
        CHECK(ace_pad_plan_begin(&p, t, t + PERIOD, PERIOD, 1) == 0, "an update with no wait is never held");
    CHECK(p.unmeasured == 199 && p.measured == 0, "unmeasured updates are counted (%llu)",
          (unsigned long long)p.unmeasured);
    ace_pad_plan_release(&p, t);
    (void)ace_pad_plan_wait(&p, t + MS(2));
    t += PERIOD;
    CHECK(plan_update(&p, t, t + PERIOD, MS(2), 1, &late) == 0, "one measured update is not warm");

    /* A boundary reached after its deadline (an overrun before it) is not held. */
    ace_pad_plan_reset(&p);
    t = MS(1000);
    for (uint32_t i = 0; i < ACE_PAD_WARM; i++, t += PERIOD) (void)plan_update(&p, t, t + PERIOD, MS(3), 1, &late);
    CHECK(plan_update(&p, t, t + MS(5), MS(3), 1, &late) == 0, "5 ms to the deadline: no hold");
    CHECK(plan_update(&p, t + MS(6), t + MS(5), MS(3), 1, &late) == 0 && late && p.late_unheld >= 1,
          "a boundary past its deadline is late without a hold");

    /* Every hold is shorter than one period. A deadline more than a period ahead (a paced clock
       running ahead of the host's) is not planned against: no hold, not judged late, and the plan
       warms up again; so is any deadline when no period is known. */
    ace_pad_plan_reset(&p);
    t = MS(1000);
    for (uint32_t i = 0; i < ACE_PAD_WARM; i++, t += PERIOD) (void)plan_update(&p, t, t + PERIOD, MS(1), 1, &late);
    hold = plan_update(&p, t, t + PERIOD, MS(1), 1, &late);
    t += PERIOD;
    CHECK(hold > 0 && hold < PERIOD, "a deadline one period ahead: a hold shorter than the period (%llu)",
          (unsigned long long)hold);
    CHECK(plan_update(&p, t, t + PERIOD + 1u, MS(1), 1, &late) == 0 && p.far_deadlines == 1 && p.warm == 1 && !p.late_held &&
              !p.late_unheld,
          "a deadline 1 ns more than a period ahead: no hold, counted, the warm count restarted (%u)", p.warm);
    t += PERIOD;
    CHECK(ace_pad_plan_begin(&p, t, t + 600u * PERIOD, PERIOD, 1) == 0 && p.far_deadlines == 2 && p.warm == 0,
          "a deadline ten seconds ahead: no hold");
    ace_pad_plan_release(&p, t);
    CHECK(ace_pad_plan_wait(&p, t + 2u * PERIOD) == 0 && p.late_unheld == 0,
          "an update planned against no deadline is never late");
    t += 3u * PERIOD;
    CHECK(plan_update(&p, t, t + PERIOD, MS(1), 1, &late) == 0, "after a far deadline the plan warms up again");
    CHECK(ace_pad_plan_begin(&p, t + 4u * PERIOD, t + 5u * PERIOD, 0u, 1) == 0 && p.far_deadlines == 3,
          "no period known: no hold");

    /* An interrupted update (a pause or a speed change before its wait) closes with no cost and
       no verdict: costs, back-off and margin stay, and a later wait finds nothing open. */
    {
        AcePadPlan q;
        ace_pad_plan_reset(&q);
        uint64_t u = 0;
        int qlate = 0;
        for (unsigned i = 0; i < ACE_PAD_WARM; i++, u += PERIOD)
            (void)plan_update(&q, u, u + PERIOD, MS(2), 1, &qlate);
        const AcePadPlan before = q;
        CHECK(ace_pad_plan_begin(&q, u, u + PERIOD, PERIOD, 1) > 0 && q.open, "a warm update is held");
        ace_pad_plan_interrupt(&q);
        CHECK(!q.open && q.interrupted == 1u && q.measured == before.measured && q.ncost == before.ncost &&
                  q.next == before.next && memcmp(q.cost, before.cost, sizeof(q.cost)) == 0 && !q.backoff &&
                  q.extra_margin_ns == before.extra_margin_ns && !q.late_held,
              "an interrupted update leaves the plan's costs, back-off and margin");
        CHECK(ace_pad_plan_wait(&q, u + 600u * PERIOD) == 0 && q.late_held == 0u && q.measured == before.measured,
              "a wait after an interrupted update finds nothing open");
        ace_pad_plan_interrupt(&q);
        CHECK(q.interrupted == 1u, "with nothing open, an interrupt counts nothing");
    }

    /* The latency histogram: half-millisecond bins, percentiles at a bin's upper edge. */
    AceLatency l;
    ace_latency_reset(&l);
    CHECK(ace_latency_percentile_ns(&l, 50) == 0, "no samples, no percentile");
    for (uint32_t i = 0; i < 90; i++) ace_latency_note(&l, MS(10.2));
    for (uint32_t i = 0; i < 10; i++) ace_latency_note(&l, MS(30.7));
    ace_latency_note(&l, MS(500));
    CHECK(l.count == 101 && l.max_ns == MS(500), "counted with the max");
    CHECK(ace_latency_percentile_ns(&l, 50) == MS(10.5), "p50 (%llu)", (unsigned long long)ace_latency_percentile_ns(&l, 50));
    CHECK(ace_latency_percentile_ns(&l, 95) == MS(31.0), "p95 (%llu)", (unsigned long long)ace_latency_percentile_ns(&l, 95));
    CHECK(ace_latency_percentile_ns(&l, 100) == ACE_LAT_BINS * ACE_LAT_BIN_NS, "the last bin holds the rest");
}

static int set_ace_test_env(const char *name, const char *value) {
#ifdef _WIN32
    return _putenv_s(name, value ? value : "") == 0;
#else
    return (value ? setenv(name, value, 1) : unsetenv(name)) == 0;
#endif
}

static void cell_load_transport(void) {
    static const char base[] = "v1;af=8;text=on;readout=on;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off";
    static const struct { const char *tail, *flag; int on, load; } cells[] = {
        { ";tier=enhanced", "1", 1, ACE_LOAD_AUTO },
        { ";tier=ace", "1", 1, ACE_LOAD_AUTO },
        { "", "1", 1, ACE_LOAD_AUTO },
        { "", "0", 1, ACE_LOAD_OFF },
        { "", "on", 1, ACE_LOAD_OFF },
        { "", NULL, 1, ACE_LOAD_OFF },
        { ";load=off", "1", 1, ACE_LOAD_OFF },
        { ";tier=ace;load=fast", "1", 1, ACE_LOAD_FAST },
        { ";load=auto", "0", 1, ACE_LOAD_AUTO },
        { ";load=fast", "1", 0, ACE_LOAD_OFF },
        { ";load=off;load=auto", "1", 0, ACE_LOAD_OFF },
        { ";unknown=on", "1", 0, ACE_LOAD_OFF },
        { NULL, "1", 0, ACE_LOAD_OFF },
    };
    CHECK(set_ace_test_env("SR_ACE_REPORT", NULL), "isolate the load transport report path");
    for (size_t i = 0; i < sizeof(cells) / sizeof(cells[0]); ++i) {
        char spec[ACE_SPEC_MAX];
        if (cells[i].tail) snprintf(spec, sizeof(spec), "%s%s", base, cells[i].tail);
        else snprintf(spec, sizeof(spec), "off");
        CHECK(set_ace_test_env("SR_ACE", spec) && set_ace_test_env("SR_ACE_LOAD_AUTO", cells[i].flag),
              "set the load transport environment (cell %zu)", i);
        CHECK(ace_init_from_env() == cells[i].on && ace_requested()->load == cells[i].load &&
              ace_effective()->load == cells[i].load, "resolve the load transport (cell %zu)", i);
        if (cells[i].on) {
            CHECK(ace_effective()->af == 8 && ace_effective()->text && ace_effective()->readout,
                  "the base v1 selections survive the transport (cell %zu)", i);
            CHECK((strstr(ace_spec_text(), ";load=auto") != NULL) == (cells[i].load == ACE_LOAD_AUTO),
                  "the normalized line reports Automatic (cell %zu)", i);
        }
    }
    CHECK(set_ace_test_env("SR_ACE", NULL) && set_ace_test_env("SR_ACE_LOAD_AUTO", "1"),
          "set the Automatic transport without a base line");
    CHECK(!ace_init_from_env() && !g_ace_on && ace_effective()->load == ACE_LOAD_OFF,
          "Automatic does not enable an unset base line");
    CHECK(set_ace_test_env("SR_ACE_LOAD_AUTO", NULL), "clear the load transport test environment");
}

int main(int argc, char **argv) {
    /* `--retired-env VALUE [NAME]`: set NAME (SR_GLYPHS when not given) to VALUE, clear the other retired
       variables, set SR_ACE off, and start Ace Mode the way a run does.
       ace_init_from_env must stop the process with exit 1 and its line; mk/selftests.mk checks both, so a
       start that ignores the retired variable fails there. Returning here is that failure. */
    if (argc >= 3 && strcmp(argv[1], "--retired-env") == 0) {
        const char *name = argc >= 4 ? argv[3] : "SR_GLYPHS";
        int set_failed = 0;
        for (size_t i = 0; i < ace_retired_env_count(); i++) {
            const char *other = ace_retired_env_name(i);
            const char *value = strcmp(other, name) == 0 ? argv[2] : "";
#ifdef _WIN32
            set_failed |= _putenv_s(other, value) != 0;
#else
            set_failed |= (value[0] ? setenv(other, value, 1) : unsetenv(other)) != 0;
#endif
        }
#ifdef _WIN32
        set_failed |= _putenv_s(name, argv[2]) != 0 || _putenv_s("SR_ACE", "off") != 0;
#else
        set_failed |= setenv(name, argv[2], 1) != 0 || setenv("SR_ACE", "off", 1) != 0;
#endif
        if (set_failed) {
            fprintf(stderr, "ace-selftest: FAIL could not set %s for --retired-env\n", name);
            return 2;
        }
        ace_init_from_env();
        fprintf(stderr, "ace-selftest: FAIL %s=%s did not stop the run at start\n", name, argv[2]);
        return 3;
    }
    cell_parse();
    cell_load_transport();
    cell_stick_curve();
    cell_stick_host_dead_zone_at_or_above_g();
    cell_stick_round_host();
    cell_stick_run();
    cell_pad_plan();
    cell_pace();
    cell_step();
    cell_step_levels();
    cell_match();
    cell_step_run();
    cell_switch();
    cell_primary_stamp_names_optional_keys();
    cell_detector();
    cell_display_rate();
    cell_work_limit();
    cell_work_limit_slow_game();
    cell_work_limit_still();
    cell_feed();
    cell_readout();
    cell_readout_clock_boundaries();
    cell_readout_gpu_limited();
    cell_readout_gpu_feed();
    cell_limited_seconds_cover_long_windows();
    cell_readout_smooth();
    cell_motion();
    cell_fast_forward();
    cell_fast_forward_smooth();
    cell_fast_forward_owed();
    cell_captions();
    cell_report(argc > 1 ? argv[1] : NULL);
    cell_report_paths(argc > 1 ? argv[1] : NULL);
    cell_feature_keys();
    cell_report_worst();
    cell_room();
    if (s_fail) {
        fprintf(stderr, "ace-selftest: %d check(s) FAILED\n", s_fail);
        return 1;
    }
    printf("ace-selftest: PASS (parse, stick, pad plan, switch, detector, feed, readout, fast forward, report)\n");
    return 0;
}
