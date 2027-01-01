/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The next UI's disc-art loader and launcher sounds (src/player/ui/player_ui_art.c,
   player_ui_sound.c). The art reader is a fake: it hands back project-owned PNG
   bytes (the embedded Kenney glyphs) and hostile ones, so no disc image is
   needed. The sounds run on SDL's dummy audio driver, so no device is opened. */

#include "player_ui_art.h"
#include "player_ui_sound.h"
#include "nk_ui_assets.h"

#include <SDL3/SDL.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32) || defined(_WIN64)
#include <process.h>
#define test_process_id() ((unsigned long)_getpid())
#else
#include <unistd.h>
#define test_process_id() ((unsigned long)getpid())
#endif

#ifndef SR_SELFTEST_BUILD_ROOT
#define SR_SELFTEST_BUILD_ROOT "build"
#endif

#define CHECK(condition, message) do { \
    if (!(condition)) { \
        fprintf(stderr, "FAIL (line %d): %s\n", __LINE__, message); \
        return 0; \
    } \
} while (0)

static SDL_AtomicInt g_reads;

static uint8_t *copy_bytes(const unsigned char *bytes, size_t size) {
    uint8_t *copy = (uint8_t *)malloc(size);
    if (copy != NULL) memcpy(copy, bytes, size);
    return copy;
}

static uint8_t *embedded_copy(const char *name, size_t *size) {
    const NkUiEmbeddedAsset *asset = nk_ui_embedded_asset(name);
    *size = asset != NULL ? asset->size : 0u;
    return asset != NULL ? copy_bytes(asset->bytes, asset->size) : NULL;
}

/* Red then blue, generated with libx264 (aud=1:keyint=1, no SEI). The
   PSMF and PES layout follows tests/native/psmf_media_selftest.c. */
static uint8_t *movie_bytes(const char *path, size_t *size) {
    static const uint8_t frames[] = {
        0x00, 0x00, 0x00, 0x01, 0x09, 0x10, 0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xc0, 0x0a,
        0xdc, 0x24, 0xbb, 0x01, 0x10, 0x00, 0x00, 0x03, 0x00, 0x10, 0x00, 0x00, 0x03, 0x03,
        0xc0, 0xf1, 0x22, 0x78, 0x00, 0x00, 0x00, 0x01, 0x68, 0xce, 0x0f, 0xc8, 0x00, 0x00,
        0x01, 0x65, 0x88, 0x84, 0x3a, 0x11, 0x8a, 0x00, 0x02, 0x18, 0xf1, 0xc0, 0x00, 0x40,
        0xf6, 0x38, 0x00, 0x08, 0x79, 0x49, 0xc9, 0xc9, 0xc9, 0xc9, 0xc9, 0xc9, 0xc9, 0xd7,
        0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75,
        0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xe0, 0x00,
        0x00, 0x00, 0x01, 0x09, 0x10, 0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xc0, 0x0a, 0xdc,
        0x24, 0xbb, 0x01, 0x10, 0x00, 0x00, 0x03, 0x00, 0x10, 0x00, 0x00, 0x03, 0x03, 0xc0,
        0xf1, 0x22, 0x78, 0x00, 0x00, 0x00, 0x01, 0x68, 0xce, 0x0f, 0xc8, 0x00, 0x00, 0x01,
        0x65, 0x88, 0x82, 0x02, 0xa8, 0x46, 0x28, 0x00, 0x09, 0xe9, 0xc7, 0x00, 0x01, 0x26,
        0x88, 0xe0, 0x00, 0x20, 0x8b, 0x27, 0x27, 0x27, 0x27, 0x27, 0x27, 0x27, 0x27, 0x5d,
        0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7,
        0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x80,
    };
    static const uint8_t packet[] = {
        0,0,1,0xba, 0x44,0,4,0,4,1,0,0,1,0,
        0,0,1,0xe0, 0,sizeof(frames)+3,0x80,0,0
    };
    if (!strcmp(path, "missing")) return NULL;
    size_t pairs = !strcmp(path, "long") ? 181 : !strcmp(path, "limit") ? 180 : 1;
    size_t stream = pairs * (sizeof(packet) + sizeof(frames));
    *size = 2048 + stream;
    if (!strcmp(path, "oversize")) *size = PLAYER_UI_ICON_MAX_BYTES + 1;
    uint8_t *data = calloc(1, *size);
    if (!data) return NULL;
    memcpy(data, "PSMF0015", 8);
    data[10] = 8;
    data[14] = (uint8_t)(stream >> 8);
    data[15] = (uint8_t)stream;
    data[0x81] = 1;
    data[0x82] = 0xe0;
    for (size_t i = 0; i < pairs; ++i) {
        uint8_t *start = data + 2048 + i * (sizeof(packet) + sizeof(frames));
        memcpy(start, packet, sizeof(packet));
        memcpy(start + sizeof(packet), frames, sizeof(frames));
    }
    if (!strcmp(path, "one")) {
        const size_t red = 97; /* up to the second access unit delimiter */
        data[15] = sizeof(packet) + red;
        data[2048 + 19] = red + 3;
        *size = 2048 + sizeof(packet) + red;
    }
    if (!strcmp(path, "no-video")) data[0x82] = 0xbd;
    if (!strcmp(path, "short")) --*size;
    if (!strcmp(path, "header")) *size = 12;
    if (!strcmp(path, "bad-pes")) ++data[2048 + 19];
    if (!strcmp(path, "junk")) memset(data, 0xa5, *size);
    if (!strcmp(path, "bad-video")) memset(data + 2048 + sizeof(packet) + 6, 0xa5, sizeof(frames) - 6);
    return data;
}

static SDL_ThreadID main_thread;
static SDL_AtomicInt movie_reads;
static SDL_Semaphore *reading, *resume;

/* "good": both images; "bad": bytes that are not a PNG; "huge": a PNG header
   claiming 5000 x 5000; "slow": the icon after 50 ms; anything else: nothing. */
static void fake_reader(const char *iso_path, unsigned wanted, uint8_t **icon,
                        size_t *icon_size, uint8_t **picture, size_t *picture_size) {
    static const unsigned char huge[33] = {
        0x89u, 'P', 'N', 'G', '\r', '\n', 0x1Au, '\n', 0u, 0u, 0u, 13u, 'I', 'H', 'D', 'R',
        0u, 0u, 0x13u, 0x88u, 0u, 0u, 0x13u, 0x88u, 8u, 6u, 0u, 0u, 0u, 0u, 0u, 0u, 0u
    };
    *icon = NULL;
    *icon_size = 0u;
    *picture = NULL;
    *picture_size = 0u;
    if (wanted == PLAYER_UI_ART_MOVIE) {
        if (SDL_GetCurrentThreadID() != main_thread) SDL_AddAtomicInt(&movie_reads, 1);
        if (!strcmp(iso_path, "paused")) {
            SDL_SignalSemaphore(reading);
            SDL_WaitSemaphore(resume);
        }
        *icon = movie_bytes(iso_path, icon_size);
        return;
    }
    SDL_AddAtomicInt(&g_reads, 1);
    if (strcmp(iso_path, "slow") == 0) {
        SDL_Delay(50u);
    }
    if (strcmp(iso_path, "good") == 0 || strcmp(iso_path, "slow") == 0) {
        if ((wanted & PLAYER_UI_ART_ICON) != 0u) {
            *icon = embedded_copy("input-prompts/xbox_button_a.png", icon_size);
        }
        if ((wanted & PLAYER_UI_ART_PICTURE) != 0u) {
            *picture = embedded_copy("input-prompts/kbd_enter.png", picture_size);
        }
    } else if (strcmp(iso_path, "bad") == 0) {
        *icon = copy_bytes((const unsigned char *)"GIF89a, not a PNG", 17u);
        *icon_size = 17u;
    } else if (strcmp(iso_path, "huge") == 0) {
        *icon = copy_bytes(huge, sizeof(huge));
        *icon_size = sizeof(huge);
    }
}

/* Pumps frames until the loader is idle (at most two seconds). */
static int settle(PlayerUiArt *art) {
    int i;
    for (i = 0; i < 400; ++i) {
        player_ui_art_pump(art);
        if (!player_ui_art_busy(art)) return 1;
        SDL_Delay(5u);
    }
    return 0;
}

static int test_art_loads_once_and_falls_back(void) {
    PlayerUiArt *art = player_ui_art_create(fake_reader);
    const NkUiImage *icon = NULL;
    const NkUiImage *picture = NULL;
    int reads;
    CHECK(player_ui_art_create(NULL) == NULL, "a reader is required");
    CHECK(art != NULL, "create the loader");
    player_ui_art_pump(art);
    player_ui_art_get(art, "good", false, &icon, &picture);
    CHECK(icon == NULL && picture == NULL, "nothing before the read");
    CHECK(settle(art), "the icon read finishes");
    player_ui_art_get(art, "good", false, &icon, &picture);
    CHECK(icon != NULL && icon->width == 64u && icon->height == 64u && picture == NULL,
          "the icon is decoded; the picture was not asked for");
    player_ui_art_get(art, "good", true, &icon, &picture);
    CHECK(settle(art), "the picture read finishes");
    player_ui_art_get(art, "good", true, &icon, &picture);
    CHECK(icon != NULL && picture != NULL && picture->width == 64u,
          "the picture joins the icon");
    reads = SDL_GetAtomicInt(&g_reads);
    CHECK(reads == 2, "one read for the icon, one for the picture");

    player_ui_art_get(art, "bad", true, &icon, &picture);
    player_ui_art_get(art, "huge", false, &icon, NULL);
    player_ui_art_get(art, "none", true, &icon, &picture);
    CHECK(settle(art), "the failing reads finish");
    player_ui_art_get(art, "bad", true, &icon, &picture);
    CHECK(icon == NULL && picture == NULL, "a file that is not a PNG leaves the placeholder");
    player_ui_art_get(art, "huge", false, &icon, NULL);
    CHECK(icon == NULL, "an oversized PNG is refused, not decoded");
    player_ui_art_get(art, "none", true, &icon, &picture);
    CHECK(icon == NULL && picture == NULL, "a disc without art has none");
    reads = SDL_GetAtomicInt(&g_reads);
    CHECK(settle(art) && SDL_GetAtomicInt(&g_reads) == reads, "a settled disc is never read again");
    player_ui_art_get(art, "", false, &icon, NULL);
    player_ui_art_get(art, NULL, false, &icon, NULL);
    CHECK(icon == NULL && !player_ui_art_busy(art), "an empty path asks for nothing");
    player_ui_art_destroy(art);
    player_ui_art_destroy(NULL);
    return 1;
}

static int test_art_slots_and_shutdown(void) {
    PlayerUiArt *art = player_ui_art_create(fake_reader);
    const NkUiImage *icon = NULL;
    char path[32];
    unsigned i;
    CHECK(art != NULL, "create the loader");
    player_ui_art_pump(art);
    /* Every slot shown in one frame: one more disc gets no slot rather than
       evicting an image the frame may already draw. */
    for (i = 0; i < PLAYER_UI_ART_SLOTS; ++i) {
        snprintf(path, sizeof(path), "disc-%u", i);
        player_ui_art_get(art, path, false, &icon, NULL);
    }
    player_ui_art_get(art, "good", false, &icon, NULL);
    CHECK(settle(art), "the slot reads finish");
    player_ui_art_get(art, "good", false, &icon, NULL);
    CHECK(icon == NULL, "on a later frame the least recently shown slot is reused");
    CHECK(settle(art), "the evicting read finishes");
    player_ui_art_get(art, "good", false, &icon, NULL);
    CHECK(icon != NULL, "the reused slot holds the new disc's icon");
    /* Destroying with a read in flight waits for it. */
    player_ui_art_get(art, "slow", false, &icon, NULL);
    player_ui_art_pump(art);
    CHECK(player_ui_art_busy(art), "the slow read runs");
    player_ui_art_destroy(art);
    return 1;
}

/* While a read runs or one waits to start, the host loop wakes about once a
   frame to collect it and start the next disc's read; idle, it sleeps the full
   wait (audit 2026-11-17). */
static int test_art_wakes_the_loop_while_busy(void) {
    PlayerUiArt *art = player_ui_art_create(fake_reader);
    const NkUiImage *icon = NULL;
    CHECK(art != NULL, "create the loader");
    CHECK(player_ui_art_wait_ms(NULL, 50u) == 50u, "no loader: the idle wait");
    CHECK(player_ui_art_wait_ms(art, 50u) == 50u, "nothing wanted: the idle wait");
    player_ui_art_get(art, "good", false, &icon, NULL);
    CHECK(player_ui_art_wait_ms(art, 50u) == PLAYER_UI_ART_POLL_MS,
          "a read waiting to start wakes the loop on the next frame");
    CHECK(player_ui_art_wait_ms(art, 5u) == 5u, "never past a shorter wait");
    player_ui_art_get(art, "slow", false, &icon, NULL);
    player_ui_art_pump(art);
    CHECK(player_ui_art_wait_ms(art, 50u) == PLAYER_UI_ART_POLL_MS,
          "a running read wakes the loop on the next frame");
    CHECK(settle(art), "the reads finish");
    CHECK(player_ui_art_wait_ms(art, 50u) == 50u, "settled: the idle wait again");
    player_ui_art_destroy(art);
    return 1;
}

static int test_sounds(void) {
    PlayerUiSounds *sounds = player_ui_sounds_create();
    int i;
    CHECK(sounds != NULL, "create the sounds");
    for (i = 0; i < PLAYER_UI_SOUND_COUNT; ++i) {
        const NkUiEmbeddedAsset *asset =
            nk_ui_embedded_asset(player_ui_sound_asset_name((PlayerUiSound)i));
        SDL_AudioSpec spec;
        Uint8 *pcm = NULL;
        Uint32 size = 0u;
        CHECK(asset != NULL, "every sound is embedded");
        CHECK(SDL_LoadWAV_IO(SDL_IOFromConstMem(asset->bytes, asset->size), true, &spec, &pcm,
                             &size), "every clip decodes as WAV");
        CHECK(spec.format == SDL_AUDIO_S16LE && spec.channels == 1 && spec.freq == 44100 &&
              size > 0u, "every clip is 44.1 kHz mono 16-bit");
        SDL_free(pcm);
    }
    CHECK(player_ui_sound_asset_name(PLAYER_UI_SOUND_COUNT) == NULL, "no clip past the set");
    CHECK(!player_ui_sounds_enabled(sounds), "sounds start off");
    player_ui_sounds_play(sounds, PLAYER_UI_SOUND_CONFIRM);
    CHECK(SDL_WasInit(SDL_INIT_AUDIO) == 0, "while off, SDL audio is never started");
    player_ui_sounds_set_enabled(sounds, true);
    CHECK(player_ui_sounds_enabled(sounds) && SDL_WasInit(SDL_INIT_AUDIO) == 0,
          "turning them on opens nothing until a sound plays");
    player_ui_sounds_play(sounds, PLAYER_UI_SOUND_MOVE);
    CHECK(SDL_WasInit(SDL_INIT_AUDIO) != 0, "the first sound opens the (dummy) device");
    player_ui_sounds_play(sounds, PLAYER_UI_SOUND_BACK);
    player_ui_sounds_play(sounds, PLAYER_UI_SOUND_COUNT);
    player_ui_sounds_set_enabled(sounds, false);
    CHECK(SDL_WasInit(SDL_INIT_AUDIO) == 0, "turning them off stops SDL audio again");
    player_ui_sounds_destroy(sounds);
    player_ui_sounds_destroy(NULL);
    return 1;
}

static int test_cover_art_decodes_and_invalidates(void) {
    PlayerUiArt *art = player_ui_art_create(fake_reader);
    const NkUiImage *icon = NULL;
    const NkUiImage *cover = NULL;
    char cover_file[512];
    size_t png_size = 0u;
    uint8_t *png_bytes = embedded_copy("input-prompts/xbox_button_a.png", &png_size);
    FILE *f;
    CHECK(art != NULL && png_bytes != NULL && png_size > 0u,
          "create loader and copy PNG fixture for cover test");
    /* A name of this run's own: two runs at once in one checkout shared one. */
    (void)snprintf(cover_file, sizeof(cover_file), "%s/test_cover_art_ui_%lu.png",
                   SR_SELFTEST_BUILD_ROOT, test_process_id());
    f = fopen(cover_file, "wb");
    CHECK(f != NULL && fwrite(png_bytes, 1u, png_size, f) == png_size, "write cover PNG file");
    fclose(f);
    free(png_bytes);

    player_ui_art_pump(art);
    player_ui_art_get_title(art, "good", cover_file, false, &icon, NULL, &cover);
    CHECK(icon == NULL && cover == NULL, "neither image before background decode");
    CHECK(settle(art), "icon and cached cover art finish decoding");
    player_ui_art_get_title(art, "good", cover_file, false, &icon, NULL, &cover);
    CHECK(icon != NULL && cover != NULL && cover->width == 64u && cover->height == 64u,
          "cached cover PNG decodes alongside the disc icon");

    /* Turning cover art off (NULL path) drops cover while keeping ICON0.PNG. */
    player_ui_art_get_title(art, "good", NULL, false, &icon, NULL, &cover);
    CHECK(icon != NULL && cover == NULL, "clearing cover path removes cover without re-reading icon");

    /* Invalidating covers forces a fresh disk check (after delete -> stays NULL). */
    player_ui_art_get_title(art, "good", cover_file, false, &icon, NULL, &cover);
    CHECK(settle(art), "cover reloads when re-enabled");
    player_ui_art_get_title(art, "good", cover_file, false, &icon, NULL, &cover);
    CHECK(cover != NULL, "re-enabled cover decodes again");

    /* Refresh waits for a cover read in flight before it deletes the cache
       (Windows refuses to delete an open file), and no longer once it ends. */
    CHECK(!player_ui_art_reading_cover(NULL), "no loader reads no cover");
    CHECK(!player_ui_art_reading_cover(art), "no cover read while idle");
    player_ui_art_get_title(art, "slow", cover_file, false, &icon, NULL, &cover);
    player_ui_art_pump(art);
    CHECK(player_ui_art_reading_cover(art), "a cover read in flight is reported");
    CHECK(settle(art), "the slow cover read finishes");
    CHECK(!player_ui_art_reading_cover(art), "a finished cover read releases the file");
    (void)remove(cover_file);
    player_ui_art_invalidate_covers(art);
    player_ui_art_get_title(art, "good", cover_file, false, &icon, NULL, &cover);
    CHECK(cover == NULL && settle(art), "invalidated missing cover settles cleanly");
    player_ui_art_get_title(art, "good", cover_file, false, &icon, NULL, &cover);
    CHECK(cover == NULL, "deleted cover file stays absent");

    player_ui_art_destroy(art);
    return 1;
}

static const NkUiImage *show(PlayerUiArt *art, const char *path, bool library, double now) {
    player_ui_art_pump(art);
    const NkUiImage *image = player_ui_art_motion(art, path, library, now);
    player_ui_art_end(art);
    return image;
}

/* Change selection while the ISO read is in flight. A late result must
   never replace the new selection or keep it from being read. */
static int test_movie_selection_change(void) {
    PlayerUiArt *art = player_ui_art_create(fake_reader);
    reading = SDL_CreateSemaphore(0);
    resume = SDL_CreateSemaphore(0);
    CHECK(art && reading && resume, "create the gated reader");
    CHECK(!show(art, "paused", true, 0) && !show(art, "paused", true, 1) &&
          player_ui_art_busy(art), "read the first selection");
    SDL_WaitSemaphore(reading);
    CHECK(!show(art, "missing", true, 2) && !show(art, "missing", true, 3),
          "change the selection during the read");
    SDL_SignalSemaphore(resume);
    CHECK(settle(art) && !show(art, "missing", true, 4) && player_ui_art_busy(art),
          "discard the late clip and start the new read");
    CHECK(settle(art) && !show(art, "missing", true, 5), "the second game stays still");
    player_ui_art_destroy(art);
    SDL_DestroySemaphore(reading);
    SDL_DestroySemaphore(resume);
    return 1;
}

static int test_moving_icon(void) {
    main_thread = SDL_GetCurrentThreadID();
    PlayerUiArt *art = player_ui_art_create(fake_reader);
    CHECK(art, "create the movie loader");
    CHECK(!show(art, "good", true, 0) && !player_ui_art_busy(art), "rest before reading");
    CHECK(!show(art, "other", true, .5) && !player_ui_art_busy(art), "selection changed");
    CHECK(!show(art, "other", true, 1) && !player_ui_art_busy(art), "rest starts over");
    CHECK(!show(art, "other", true, 1.2) && player_ui_art_busy(art), "read after rest");
    CHECK(settle(art) && SDL_GetAtomicInt(&movie_reads) == 1, "one read off the UI thread");
    const NkUiImage *red = show(art, "other", true, 2);
    CHECK(red && red->width == 144 && red->height == 80, "decoded icon dimensions");
    /* PSP-MPEG-001: the runtime's PSP conversion, in RGBA order. */
    size_t middle = 4 * (40 * 144 + 72);
    CHECK(red->rgba_pm[middle] > 240 && red->rgba_pm[middle+2] < 10, "red first");
    uint64_t first = red->serial;
    const NkUiImage *blue = show(art, "other", true, 2.034);
    CHECK(blue == red, "nk_ui_art_alpha must not restart the fade on every frame");
    CHECK(blue->serial != first && blue->rgba_pm[middle+2] > 240, "then blue");
    const NkUiImage *loop = show(art, "other", true, 2.067);
    CHECK(loop && loop->serial == first && SDL_GetAtomicInt(&movie_reads) == 1, "loop without reading again");
    CHECK(player_ui_art_wait_ms(art, 500) < 34, "wake for the next picture");
    const NkUiImage *restart = show(art, "other", true, 1.5);
    CHECK(restart && restart->serial == first, "a reset UI clock restarts the clip");
    CHECK(!show(art, "good", true, 3), "never show the previous game's frame");
    CHECK(!show(art, "good", false, 3) && player_ui_art_busy(art), "game page starts at once");
    player_ui_art_pump(art);
    player_ui_art_end(art);
    CHECK(settle(art) && player_ui_art_wait_ms(art, 500) == 500, "leaving stops the worker");
    CHECK(!show(art, "good", false, 4) && settle(art) && show(art, "good", false, 5),
          "returning to the game starts its clip");
    CHECK(!show(art, "limit", false, 5) && settle(art) && show(art, "limit", false, 6),
          "all 360 pictures fit");
    const char *bad[] = {"missing", "header", "short", "junk", "no-video",
                         "bad-pes", "bad-video", "one", "oversize", "long"};
    for (size_t i = 0; i < sizeof(bad)/sizeof(bad[0]); ++i) {
        int reads = SDL_GetAtomicInt(&movie_reads);
        CHECK(!show(art, bad[i], false, 6) && settle(art) &&
              SDL_GetAtomicInt(&movie_reads) == reads + 1, "bad input settles");
        CHECK(!show(art, bad[i], false, 7) && player_ui_art_wait_ms(art, 500) == 500,
              "no frame and no retry");
    }
    player_ui_art_destroy(art);
    return 1;
}

int main(void) {
    SDL_SetAtomicInt(&g_reads, 0);
    (void)SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");
    if (!test_moving_icon() || !test_movie_selection_change() ||
        !test_art_loads_once_and_falls_back() || !test_art_slots_and_shutdown() ||
        !test_art_wakes_the_loop_while_busy() ||
        !test_cover_art_decodes_and_invalidates() || !test_sounds()) {
        return 1;
    }
    puts("player UI disc art and launcher sounds passed");
    return 0;
}
