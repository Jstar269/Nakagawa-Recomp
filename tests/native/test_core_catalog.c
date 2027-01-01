/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Feature-test macro first: the per-run cache root uses POSIX setenv, mkdir,
 * open, fdopendir, and getpid on non-Windows hosts. */
#if !defined(_WIN32) && !defined(_WIN64)
#define _POSIX_C_SOURCE 200809L
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <errno.h>
#include <signal.h>
#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#include <wchar.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include "nk_types.h"
#include "nk_iso.h"
#include "nk_library.h"
#include "nk_font.h"
#include "nk_launch.h"
#include "nk_platform.h"
#include "generated/nk_title_catalog.h"
#include "native_test_isolation.h"
#include "pgf_golden_vectors.h"
#include "nk_shared_helpers.h"
#include "nk_title_manifest.h"
#include <time.h>

static void seed_game_entry(NkGameEntry *entry, const char *disc_id, const char *title) {
    memset(entry, 0, sizeof(*entry));
    snprintf(entry->disc_id, sizeof(entry->disc_id), "%s", disc_id);
    snprintf(entry->title_name, sizeof(entry->title_name), "%s", title);
    snprintf(entry->disc_version, sizeof(entry->disc_version), "1.00");
    snprintf(entry->title_id, sizeof(entry->title_id), "%s-id", disc_id);
    snprintf(entry->iso_path, sizeof(entry->iso_path), "games/%s.iso", disc_id);
    snprintf(entry->boot_executable, sizeof(entry->boot_executable), "EBOOT.BIN");
    entry->status = NK_STATUS_IDENTIFIED;
    entry->iso_size_bytes = 1048576;
}

static void test_nk_library_init_and_null_guards(void) {
    printf("[NATIVE_TEST] Testing nk_library init and NULL guards...\n");

    static NkLibrary lib;  /* too large for the stack (NK_MAX_GAMES) */
    memset(&lib, 0xFF, sizeof(lib));
    nk_library_init(&lib);

    assert(lib.count == 0);
    assert(lib.library_path[0] == '\0');
    assert(nk_library_count(&lib) == 0);
    assert(nk_library_count(NULL) == 0);

    assert(nk_library_get(&lib, 0) == NULL);
    assert(nk_library_get(&lib, -1) == NULL);
    assert(nk_library_get(NULL, 0) == NULL);

    assert(nk_library_find_by_disc_id(&lib, "TEST00001") == NULL);
    assert(nk_library_find_by_disc_id(&lib, "") == NULL);
    assert(nk_library_find_by_disc_id(&lib, NULL) == NULL);
    assert(nk_library_find_by_disc_id(NULL, "TEST00001") == NULL);

    NkGameEntry entry;
    seed_game_entry(&entry, "TEST00001", "Test Title");

    assert(nk_library_add_or_update(NULL, &entry) == NK_ERROR_GENERIC);
    assert(nk_library_add_or_update(&lib, NULL) == NK_ERROR_GENERIC);

    NkGameEntry empty_id;
    memset(&empty_id, 0, sizeof(empty_id));
    assert(nk_library_add_or_update(&lib, &empty_id) == NK_ERROR_GENERIC);

    assert(nk_library_remove(NULL, "TEST00001") == NK_ERROR_GENERIC);
    assert(nk_library_remove(&lib, NULL) == NK_ERROR_GENERIC);
    assert(nk_library_remove(&lib, "") == NK_ERROR_GENERIC);

    assert(nk_library_save(NULL, "path.json") == NK_ERROR_GENERIC);
    assert(nk_library_load(NULL, "path.json") == NK_ERROR_GENERIC);

    nk_library_init(NULL); /* Should not crash */
}

static void test_nk_library_add_update_remove_bounds(void) {
    printf("[NATIVE_TEST] Testing nk_library add, update, remove, and bounds...\n");

    static NkLibrary lib;  /* too large for the stack (NK_MAX_GAMES) */
    nk_library_init(&lib);

    NkGameEntry g1, g2;
    seed_game_entry(&g1, "TEST00001", "Game One");
    seed_game_entry(&g2, "TEST00002", "Game Two");

    assert(nk_library_add_or_update(&lib, &g1) == NK_OK);
    assert(nk_library_count(&lib) == 1);

    assert(nk_library_add_or_update(&lib, &g2) == NK_OK);
    assert(nk_library_count(&lib) == 2);

    const NkGameEntry *p1 = nk_library_find_by_disc_id(&lib, "TEST00001");
    assert(p1 != NULL);
    assert(strcmp(p1->title_name, "Game One") == 0);

    const NkGameEntry *idx0 = nk_library_get(&lib, 0);
    assert(idx0 == p1);

    const NkGameEntry *p2 = nk_library_find_by_disc_id(&lib, "TEST00002");
    assert(p2 != NULL);
    assert(strcmp(p2->title_name, "Game Two") == 0);

    /* In-place update */
    NkGameEntry g1_updated = g1;
    snprintf(g1_updated.title_name, sizeof(g1_updated.title_name), "Game One Updated");
    g1_updated.status = NK_STATUS_PLAYABLE;

    assert(nk_library_add_or_update(&lib, &g1_updated) == NK_OK);
    assert(nk_library_count(&lib) == 2);

    p1 = nk_library_find_by_disc_id(&lib, "TEST00001");
    assert(p1 != NULL);
    assert(strcmp(p1->title_name, "Game One Updated") == 0);
    assert(p1->status == NK_STATUS_PLAYABLE);

    /* Removal */
    assert(nk_library_remove(&lib, "NONEXISTENT") == NK_ERROR_FILE_NOT_FOUND);
    assert(nk_library_count(&lib) == 2);

    assert(nk_library_remove(&lib, "TEST00001") == NK_OK);
    assert(nk_library_count(&lib) == 1);
    assert(nk_library_find_by_disc_id(&lib, "TEST00001") == NULL);

    const NkGameEntry *rem = nk_library_get(&lib, 0);
    assert(rem != NULL);
    assert(strcmp(rem->disc_id, "TEST00002") == 0);

    assert(nk_library_remove(&lib, "TEST00002") == NK_OK);
    assert(nk_library_count(&lib) == 0);

    /* Capacity bounds */
    for (int i = 0; i < NK_MAX_GAMES; i++) {
        char disc_id[NK_MAX_DISC_ID_LEN];
        snprintf(disc_id, sizeof(disc_id), "FULL%05d", i);
        NkGameEntry entry;
        seed_game_entry(&entry, disc_id, "Filler Game");
        assert(nk_library_add_or_update(&lib, &entry) == NK_OK);
    }
    assert(nk_library_count(&lib) == NK_MAX_GAMES);

    NkGameEntry overflow;
    seed_game_entry(&overflow, "OVERFLOW01", "Overflow Game");
    assert(nk_library_add_or_update(&lib, &overflow) == NK_ERROR_OUT_OF_MEMORY);
    assert(nk_library_count(&lib) == NK_MAX_GAMES);
}

static void test_nk_library_save_load_escaping_and_samples(void) {
    printf("[NATIVE_TEST] Testing nk_library save, load, escaping, and sample filtering...\n");

    const char *test_root = native_test_get_root();
    char file_path[NATIVE_TEST_PATH_MAX];
    snprintf(file_path, sizeof(file_path), "%s%clibrary_test.json",
             test_root, nk_platform_path_separator());

    static NkLibrary lib;  /* too large for the stack (NK_MAX_GAMES) */
    nk_library_init(&lib);

    NkGameEntry g1, g2;
    seed_game_entry(&g1, "TEST00001", "Title with \"quotes\" & \n newline & \t tab");
    snprintf(g1.last_played, sizeof(g1.last_played), "2026-03-30 12:34:56");
    g1.is_experimental = true;
    g1.executable_eboot_kind = 1;
    g1.executable_boot_kind = 2;
    g1.executable_selection = 1;
    g1.executable_boot_fallback = true;
    g1.is_prepared = true;
    g1.assets_staged = true;
    g1.extracted_asset_count = 10;
    g1.extracted_audio_count = 5;
    g1.extracted_visual_count = 3;
    g1.extracted_layout_count = 2;

    seed_game_entry(&g2, "TEST00002", "Sample Game");
    g2.is_sample = true; /* Samples must NOT be written to disk */

    assert(nk_library_add_or_update(&lib, &g1) == NK_OK);
    assert(nk_library_add_or_update(&lib, &g2) == NK_OK);
    assert(nk_library_count(&lib) == 2);

    assert(nk_library_save(&lib, file_path) == NK_OK);
    assert(nk_platform_file_exists(file_path));

    static NkLibrary loaded;  /* too large for the stack (NK_MAX_GAMES) */
    nk_library_init(&loaded);
    assert(nk_library_load(&loaded, file_path) == NK_OK);

    assert(nk_library_count(&loaded) == 1);
    assert(strcmp(loaded.library_path, file_path) == 0);

    const NkGameEntry *lg1 = nk_library_find_by_disc_id(&loaded, "TEST00001");
    assert(lg1 != NULL);
    assert(strcmp(lg1->title_name, g1.title_name) == 0);
    assert(strcmp(lg1->disc_version, g1.disc_version) == 0);
    assert(strcmp(lg1->iso_path, g1.iso_path) == 0);
    assert(strcmp(lg1->boot_executable, g1.boot_executable) == 0);
    assert(strcmp(lg1->last_played, g1.last_played) == 0);
    assert(lg1->is_experimental == g1.is_experimental);
    assert(lg1->executable_eboot_kind == g1.executable_eboot_kind);
    assert(lg1->executable_boot_kind == g1.executable_boot_kind);
    assert(lg1->executable_selection == g1.executable_selection);
    assert(lg1->executable_boot_fallback == g1.executable_boot_fallback);
    assert(lg1->is_prepared == g1.is_prepared);
    assert(lg1->assets_staged == g1.assets_staged);
    assert(lg1->extracted_asset_count == g1.extracted_asset_count);
    assert(lg1->extracted_audio_count == g1.extracted_audio_count);
    assert(lg1->extracted_visual_count == g1.extracted_visual_count);
    assert(lg1->extracted_layout_count == g1.extracted_layout_count);

    assert(nk_library_find_by_disc_id(&loaded, "TEST00002") == NULL);
}

/* A Linux folder's name can be any bytes. A game in one is refused, since library.json could not
   name its file; and whatever a record holds, the saved file loads again with every game.
   MUTANT: the bytes are written as they are: the next load refuses the file, every game with it. */
static void test_nk_library_only_holds_utf8(void) {
    printf("[NATIVE_TEST] Testing that library.json holds UTF-8 only...\n");
    char path[NATIVE_TEST_PATH_MAX];
    snprintf(path, sizeof(path), "%s%clibrary_utf8.json", native_test_get_root(),
             nk_platform_path_separator());
    static NkLibrary lib;
    nk_library_init(&lib);
    NkGameEntry good, bad;
    seed_game_entry(&good, "TEST00004", "Pok\xC3\xA9");
    seed_game_entry(&bad, "TEST00005", "Latin 1 folder");
    snprintf(bad.iso_path, sizeof(bad.iso_path), "/games/Pok\xE9/disc.iso");
    assert(nk_library_add_fresh(&lib, &good) == NK_OK);
    assert(nk_library_add_fresh(&lib, &bad) == NK_ERROR_IO);
    assert(nk_library_add_or_update(&lib, &bad) == NK_ERROR_IO);
    assert(nk_library_count(&lib) == 1);

    lib.entries[lib.count++] = bad;
    assert(nk_library_save(&lib, path) == NK_OK);
    static NkLibrary loaded;
    nk_library_init(&loaded);
    assert(nk_library_load(&loaded, path) == NK_OK && nk_library_count(&loaded) == 2);
    assert(strcmp(nk_library_find_by_disc_id(&loaded, "TEST00004")->title_name, good.title_name) == 0);
    assert(strcmp(nk_library_find_by_disc_id(&loaded, "TEST00005")->iso_path, "/games/Pok?/disc.iso") == 0);
}

/* F-c01f8c97: last_played is escaped like every other string field. The loader
   decodes escapes, so a value read from a hand-edited or tool-written library can
   hold a quote, a backslash or a control character. Failing before: the value was
   written raw, the saved file was not JSON, and the next load refused it. */
static void test_nk_library_last_played_escaped(void) {
    printf("[NATIVE_TEST] Testing that last_played is escaped on save...\n");
    char path[NATIVE_TEST_PATH_MAX];
    snprintf(path, sizeof(path), "%s%clibrary_last_played.json", native_test_get_root(),
             nk_platform_path_separator());
    static NkLibrary lib;
    nk_library_init(&lib);
    NkGameEntry g;
    seed_game_entry(&g, "TEST00003", "Last Played");
    snprintf(g.last_played, sizeof(g.last_played), "a\"b\\" "c\x01" "d");
    assert(nk_library_add_or_update(&lib, &g) == NK_OK);
    assert(nk_library_save(&lib, path) == NK_OK);

    static NkLibrary loaded;
    nk_library_init(&loaded);
    assert(nk_library_load(&loaded, path) == NK_OK);
    const NkGameEntry *got = nk_library_find_by_disc_id(&loaded, "TEST00003");
    assert(got != NULL);
    assert(strcmp(got->last_played, g.last_played) == 0);
}

/* A full library (NK_MAX_GAMES titles, the tools' record limit) saves and
   loads whole; one title more is refused, never truncated. The player held 64
   titles before, and the first library of a whole collection loaded as empty. */
static void test_nk_library_full_library_round_trip(void) {
    printf("[NATIVE_TEST] Testing a full library round trip...\n");

    const char *test_root = native_test_get_root();
    char file_path[NATIVE_TEST_PATH_MAX];
    snprintf(file_path, sizeof(file_path), "%s%cfull_library_test.json",
             test_root, nk_platform_path_separator());

    static NkLibrary lib;  /* too large for the stack (NK_MAX_GAMES) */
    nk_library_init(&lib);
    for (int i = 0; i < NK_MAX_GAMES; i++) {
        char disc_id[NK_MAX_DISC_ID_LEN];
        NkGameEntry entry;
        snprintf(disc_id, sizeof(disc_id), "FULL%05d", i);
        seed_game_entry(&entry, disc_id, "A synthetic title with a long enough name");
        snprintf(entry.iso_path, sizeof(entry.iso_path),
                 "D:\\PSP collection\\a folder name of typical length\\disc-%05d.iso", i);
        snprintf(entry.prepared_root, sizeof(entry.prepared_root),
                 "D:\\Nakagawa data\\prepared\\%s", disc_id);
        snprintf(entry.title_id, sizeof(entry.title_id), "experimental-full%05d", i);
        assert(nk_library_add_or_update(&lib, &entry) == NK_OK);
    }
    assert(nk_library_save(&lib, file_path) == NK_OK);

    static NkLibrary loaded;  /* too large for the stack (NK_MAX_GAMES) */
    assert(nk_library_load(&loaded, file_path) == NK_OK);
    assert(nk_library_count(&loaded) == NK_MAX_GAMES);
    const NkGameEntry *last = nk_library_get(&loaded, NK_MAX_GAMES - 1);
    assert(last != NULL);
    assert(strcmp(last->disc_id, lib.entries[NK_MAX_GAMES - 1].disc_id) == 0);
    assert(strcmp(last->iso_path, lib.entries[NK_MAX_GAMES - 1].iso_path) == 0);
    assert(strcmp(last->title_id, lib.entries[NK_MAX_GAMES - 1].title_id) == 0);

    /* One record over the limit: the load fails and hands back no titles. */
    size_t capacity = (size_t)(NK_MAX_GAMES + 1) * 32u + 64u;
    char *over = (char *)malloc(capacity);
    assert(over != NULL);
    size_t used = (size_t)snprintf(over, capacity, "{\"schema_version\": 1, \"games\": [");
    for (int i = 0; i <= NK_MAX_GAMES; i++) {
        used += (size_t)snprintf(over + used, capacity - used, "%s{\"disc_id\": \"OVER%05d\"}",
                                 i ? "," : "", i);
    }
    used += (size_t)snprintf(over + used, capacity - used, "]}");
    assert(used < capacity);
    FILE *f = fopen(file_path, "wb");
    assert(f != NULL);
    assert(fwrite(over, 1, used, f) == used);
    fclose(f);
    free(over);
    char bak_path[NATIVE_TEST_PATH_MAX + 8];
    snprintf(bak_path, sizeof(bak_path), "%s.bak", file_path);
    remove(bak_path);
    assert(nk_library_load(&loaded, file_path) == NK_ERROR_GENERIC);
    assert(nk_library_count(&loaded) == 0);
    remove(file_path);
}

static void test_nk_library_null_path_default_routing(void) {
    printf("[NATIVE_TEST] Testing nk_library load/save default path routing (file_path == NULL)...\n");

    char expected_default_dir[NK_MAX_PATH];
    assert(nk_platform_get_path(NK_PATH_DATA, expected_default_dir, sizeof(expected_default_dir)));

    char expected_default_file[NK_MAX_PATH];
    int written = snprintf(expected_default_file, sizeof(expected_default_file), "%s%clibrary.json",
                           expected_default_dir, nk_platform_path_separator());
    assert(written > 0 && (size_t)written < sizeof(expected_default_file));

    /* Ensure initial clean state in isolated data root */
    remove(expected_default_file);
    char bak_file[NK_MAX_PATH + 8];
    snprintf(bak_file, sizeof(bak_file), "%s.bak", expected_default_file);
    remove(bak_file);

    static NkLibrary lib;  /* too large for the stack (NK_MAX_GAMES) */
    nk_library_init(&lib);

    /* 1. Loading with file_path == NULL on non-existent file returns NK_OK with empty library */
    assert(nk_library_load(&lib, NULL) == NK_OK);
    assert(nk_library_count(&lib) == 0);
    assert(strcmp(lib.library_path, expected_default_file) == 0);

    /* 2. Add an entry and save with file_path == NULL (uses lib.library_path) */
    NkGameEntry entry;
    seed_game_entry(&entry, "DEFAULT001", "Default Path Game");
    assert(nk_library_add_or_update(&lib, &entry) == NK_OK);
    assert(nk_library_save(&lib, NULL) == NK_OK);
    assert(nk_platform_file_exists(expected_default_file));

    /* 3. Re-load with file_path == NULL and verify entry */
    static NkLibrary reloaded;  /* too large for the stack (NK_MAX_GAMES) */
    nk_library_init(&reloaded);
    assert(nk_library_load(&reloaded, NULL) == NK_OK);
    assert(nk_library_count(&reloaded) == 1);
    assert(strcmp(reloaded.library_path, expected_default_file) == 0);

    const NkGameEntry *found = nk_library_find_by_disc_id(&reloaded, "DEFAULT001");
    assert(found != NULL);
    assert(strcmp(found->title_name, "Default Path Game") == 0);

    /* Clean up */
    remove(expected_default_file);
    remove(bak_file);
}

/* A commit re-reads the file under the library lock and changes only its own
 * entry (#1768): a title another writer saved since is kept, in the file and in
 * the caller's library, and the caller's in-memory samples stay out of the file. */
static void test_nk_library_commit_keeps_other_writers_titles(void) {
    printf("[NATIVE_TEST] Testing library commits keep another writer's titles...\n");
    char path[NATIVE_TEST_PATH_MAX];
    snprintf(path, sizeof(path), "%s%ccommit_library.json", native_test_get_root(),
             nk_platform_path_separator());
    remove(path);

    static NkLibrary mine;  /* too large for the stack (NK_MAX_GAMES) */
    static NkLibrary other;
    static NkLibrary loaded;
    nk_library_init(&mine);
    NkGameEntry entry;
    seed_game_entry(&entry, "SAMPLE001", "In-memory sample");
    entry.is_sample = true;
    assert(nk_library_add_or_update(&mine, &entry) == NK_OK);
    seed_game_entry(&entry, "COMMIT001", "First");
    assert(nk_library_commit_entry(&mine, &entry, path) == NK_OK);

    assert(nk_library_load(&other, path) == NK_OK);
    seed_game_entry(&entry, "COMMIT002", "Saved by another writer");
    assert(nk_library_add_or_update(&other, &entry) == NK_OK);
    assert(nk_library_save(&other, path) == NK_OK);

    seed_game_entry(&entry, "COMMIT003", "Third");
    assert(nk_library_commit_entry(&mine, &entry, path) == NK_OK);
    assert(nk_library_load(&loaded, path) == NK_OK);
    assert(nk_library_count(&loaded) == 3);
    assert(nk_library_find_by_disc_id(&loaded, "SAMPLE001") == NULL);
    assert(nk_library_count(&mine) == 4);
    assert(strcmp(nk_library_get(&mine, 0)->disc_id, "SAMPLE001") == 0);
    assert(nk_library_get(&mine, 0)->is_sample);
    assert(strcmp(nk_library_get(&mine, 1)->disc_id, "COMMIT001") == 0);
    assert(nk_library_find_by_disc_id(&mine, "COMMIT002") != NULL);

    assert(nk_library_commit_remove(&mine, "COMMIT002", path) == NK_OK);
    /* Already gone: another writer's removal is not an error. */
    assert(nk_library_commit_remove(&mine, "COMMIT002", path) == NK_OK);
    assert(nk_library_load(&loaded, path) == NK_OK);
    assert(nk_library_count(&loaded) == 2);
    assert(nk_library_find_by_disc_id(&loaded, "COMMIT002") == NULL);
    assert(nk_library_count(&mine) == 3);
    assert(nk_library_find_by_disc_id(&mine, "COMMIT002") == NULL);

    char bak_path[NATIVE_TEST_PATH_MAX + 8];
    snprintf(bak_path, sizeof(bak_path), "%s.bak", path);
    remove(path);
    remove(bak_path);
}

/* The library lock has one holder at a time. It is locks/library.lock beside
 * library.json, the file tools/nk_cli.py's bring-up locks too. */
static void test_nk_library_lock_has_one_holder(void) {
    printf("[NATIVE_TEST] Testing the library lock...\n");
    char sep = nk_platform_path_separator();
    char path[NATIVE_TEST_PATH_MAX];
    snprintf(path, sizeof(path), "%s%clock_library.json", native_test_get_root(), sep);
    char lock_path[NATIVE_TEST_PATH_MAX + 32];
    snprintf(lock_path, sizeof(lock_path), "%s%clocks%clibrary.lock", native_test_get_root(),
             sep, sep);

    NkFileLock first;
    NkFileLock second;
    assert(nk_library_lock_acquire(&first, path, 0) == NK_OK);
    assert(first.held);
    assert(nk_platform_file_exists(lock_path));
    assert(nk_library_lock_acquire(&second, path, 0) == NK_ERROR_IO);
    assert(!second.held);
    nk_platform_file_lock_release(&first);
    assert(nk_library_lock_acquire(&second, path, 0) == NK_OK);
    nk_platform_file_lock_release(&second);
    nk_platform_file_lock_release(&second);  /* releasing twice is harmless */
    assert(nk_library_lock_acquire(NULL, path, 0) == NK_ERROR_GENERIC);
    assert(nk_library_lock_acquire(&first, "", 0) == NK_ERROR_GENERIC);
}

static void test_nk_library_corrupt_load_and_backup_recovery(void) {
    printf("[NATIVE_TEST] Testing nk_library corrupt load handling and backup recovery...\n");

    const char *test_root = native_test_get_root();
    char primary_path[NATIVE_TEST_PATH_MAX];
    char bak_path[NATIVE_TEST_PATH_MAX];

    snprintf(primary_path, sizeof(primary_path), "%s%crecovery_lib.json",
             test_root, nk_platform_path_separator());
    snprintf(bak_path, sizeof(bak_path), "%s%crecovery_lib.json.bak",
             test_root, nk_platform_path_separator());

    static NkLibrary lib;  /* too large for the stack (NK_MAX_GAMES) */
    nk_library_init(&lib);

    NkGameEntry g1;
    seed_game_entry(&g1, "TEST00001", "Valid Game V1");
    assert(nk_library_add_or_update(&lib, &g1) == NK_OK);

    assert(nk_library_save(&lib, primary_path) == NK_OK);
    assert(nk_platform_file_exists(primary_path));

    snprintf(g1.title_name, sizeof(g1.title_name), "Valid Game V2");
    assert(nk_library_add_or_update(&lib, &g1) == NK_OK);
    assert(nk_library_save(&lib, primary_path) == NK_OK);
    assert(nk_platform_file_exists(primary_path));
    assert(nk_platform_file_exists(bak_path));

    /* Corrupt primary file */
    FILE *f = fopen(primary_path, "wb");
    assert(f != NULL);
    fputs("{ \"schema_version\": 1, \"games\": [ corrupt_json ", f);
    fclose(f);

    static NkLibrary loaded;  /* too large for the stack (NK_MAX_GAMES) */
    nk_library_init(&loaded);
    assert(nk_library_load(&loaded, primary_path) == NK_OK);
    assert(nk_library_count(&loaded) == 1);

    const NkGameEntry *lg = nk_library_find_by_disc_id(&loaded, "TEST00001");
    assert(lg != NULL);
    assert(strcmp(lg->title_name, "Valid Game V1") == 0);

    /* Corrupt both primary and backup */
    f = fopen(primary_path, "wb");
    assert(f != NULL);
    fputs("{ \"schema_version\": 999 }", f);
    fclose(f);

    f = fopen(bak_path, "wb");
    assert(f != NULL);
    fputs("NOT_JSON", f);
    fclose(f);

    nk_library_init(&loaded);
    assert(nk_library_load(&loaded, primary_path) != NK_OK);
    assert(nk_library_count(&loaded) == 0);

    /* Primary missing but backup valid */
    remove(primary_path);
    assert(nk_library_save(&lib, bak_path) == NK_OK);
    remove(primary_path);

    nk_library_init(&loaded);
    assert(nk_library_load(&loaded, primary_path) == NK_OK);
    assert(nk_library_count(&loaded) == 1);
}

static void library_test_path(char *out, size_t out_size, const char *name) {
    int written = snprintf(out, out_size, "%s%c%s", native_test_get_root(),
                           nk_platform_path_separator(), name);
    assert(written > 0 && (size_t)written < out_size);
}

static void library_write_text(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    assert(fwrite(text, 1, strlen(text), f) == strlen(text));
    assert(fclose(f) == 0);
}

static long library_read_text(const char *path, char *out, size_t out_size) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    size_t got = fread(out, 1, out_size - 1u, f);
    fclose(f);
    out[got] = '\0';
    return (long)got;
}

/* #6398: a path is a key. Cutting it can name a different disc. */
static void test_library_long_paths(void) {
    static NkLibrary lib;
    const char *fields[] = {"iso_path", "source_image_path", "prepared_root", "selected_executable"};
    char path[NATIVE_TEST_PATH_MAX], bak[NATIVE_TEST_PATH_MAX + 8];
    char json[NK_MAX_PATH + 256], after[sizeof(json)];
    library_test_path(path, sizeof(path), "long-path.json");
    snprintf(bak, sizeof(bak), "%s.bak", path);
    library_write_text(bak, "{\"schema_version\":1,\"games\":[]}");
    NkGameEntry added;
    seed_game_entry(&added, "TEST06398", "New");
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        snprintf(json, sizeof(json), "{\"schema_version\":1,\"games\":[{\"disc_id\":\"OLD00001\","
                 "\"%s\":\"%0*d\\u30cax\"}]}", fields[i], NK_MAX_PATH - 3, 0);
        library_write_text(path, json);
        nk_library_init(&lib);
        NkResult result = nk_library_commit_entry(&lib, &added, path);
        assert(library_read_text(path, after, sizeof(after)) > 0 && !strcmp(after, json));
        assert(result == NK_ERROR_PATH_TOO_LONG);
        assert(nk_library_load(&lib, path) == NK_ERROR_PATH_TOO_LONG);
        assert(nk_library_save(&lib, path) != NK_OK);
    }
    /* Only that game is left out. The others are shown, and the file stays as it is until its
     * path is short enough. Failing before: no game was shown. */
    snprintf(json, sizeof(json), "{\"schema_version\":1,\"games\":[{\"disc_id\":\"OLD00001\"},{\"disc_id\":"
             "\"OLD00002\",\"iso_path\":\"%0*d\"},{\"disc_id\":\"OLD00003\"}]}", NK_MAX_PATH, 0);
    library_write_text(path, json);
    assert(nk_library_load(&lib, path) == NK_ERROR_PATH_TOO_LONG);
    assert(lib.count == 2 && lib.left_out == 1);
    assert(!strcmp(lib.entries[0].disc_id, "OLD00001") && !strcmp(lib.entries[1].disc_id, "OLD00003"));
    assert(nk_library_commit_entry(&lib, &added, path) == NK_ERROR_PATH_TOO_LONG);
    assert(nk_library_commit_remove(&lib, "OLD00001", path) == NK_ERROR_PATH_TOO_LONG);
    assert(nk_library_save(&lib, path) == NK_ERROR_PATH_TOO_LONG);
    assert(library_read_text(path, after, sizeof(after)) > 0 && !strcmp(after, json));
    char *shorter = strstr(json, "000000");
    memmove(shorter, strchr(shorter, '"'), strlen(strchr(shorter, '"')) + 1u);
    library_write_text(path, json);
    assert(nk_library_commit_entry(&lib, &added, path) == NK_OK);
    assert(lib.count == 4 && lib.left_out == 0 && nk_library_save(&lib, path) == NK_OK);
    remove(path);
    remove(bak);
}

#ifdef NK_LIBRARY_TEST_SEAMS
static const char *library_fault;

bool nk_library_test_fail(const char *step) {
    if (!library_fault || strcmp(library_fault, step)) return false;
    library_fault = NULL;
    return true;
}

static const char primary[] = "{\"schema_version\":1,\"games\":[{\"disc_id\":\"NEW00001\"}]}\n";
static const char previous[] = "{\"schema_version\":1,\"games\":[{\"disc_id\":\"OLD00001\"}]}";

static void test_library_failed_save(void) {
    static NkLibrary lib;
    char path[NATIVE_TEST_PATH_MAX], bak[NATIVE_TEST_PATH_MAX + 8], after[256];
    const char *steps[] = {"replace", "open", "write", "sync", "close", "backup open",
                           "backup write", "backup sync", "backup close", "backup replace",
                           "read open", "seek end", "tell", "rewind", "memory", "short",
                           "read error", "read close"};
    library_test_path(path, sizeof(path), "failed-save.json");
    snprintf(bak, sizeof(bak), "%s.bak", path);
    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); ++i) {
        for (int damaged = 0; damaged <= 1; ++damaged) {
            /* Only a good primary reaches the backup writer. */
            if (damaged && !strncmp(steps[i], "backup ", 7u)) continue;
            const char *original = damaged ? "{\"schema_version\":1,\"games\":[{\"iso_path\":42}]}" : primary;
            library_write_text(path, original);
            library_write_text(bak, previous);
            assert(nk_library_load(&lib, path) == NK_OK);
            lib.count = 0;
            library_fault = steps[i];
            NkResult result = nk_library_save(&lib, path);
            NkResult expected = !strcmp(steps[i], "memory") ? NK_ERROR_OUT_OF_MEMORY : NK_ERROR_IO;
            if (!strncmp(steps[i], "backup ", 7u)) {
                /* A locked or read-only backup never stops the library from being saved. */
                assert(!library_fault && result == NK_OK);
                assert(library_read_text(bak, after, sizeof(after)) > 0 && !strcmp(after, previous));
                assert(nk_library_load(&lib, path) == NK_OK && lib.count == 0);
                continue;
            }
            assert(!library_fault && result == expected);
            assert(library_read_text(path, after, sizeof(after)) > 0 && !strcmp(after, original));
            assert(library_read_text(bak, after, sizeof(after)) > 0);
            bool rotated = !damaged && !strcmp(steps[i], "replace");
            assert(!strcmp(after, rotated ? primary : previous));
            assert(nk_library_load(&lib, path) == NK_OK && lib.count == 1);
            assert(!strcmp(lib.entries[0].disc_id, damaged ? "OLD00001" : "NEW00001"));
        }
    }
    /* Invalid JSON must leave the backup alone on a successful save too. */
    library_write_text(path, "{\"schema_version\":1,\"games\":[{");
    assert(nk_library_load(&lib, path) == NK_OK && lib.count == 1);
    assert(nk_library_save(&lib, path) == NK_OK);
    assert(library_read_text(bak, after, sizeof(after)) > 0 && !strcmp(after, previous));
    remove(path);
    remove(bak);
}

static void test_library_incomplete_read(void) {
    static NkLibrary lib;
    char path[NATIVE_TEST_PATH_MAX], bak[NATIVE_TEST_PATH_MAX + 8], after[256];
    const char *steps[] = {"short", "seek end", "tell", "rewind", "read error", "memory",
                           "read open", "read close"};
    library_test_path(path, sizeof(path), "read-error.json");
    snprintf(bak, sizeof(bak), "%s.bak", path);
    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); ++i) {
        bool read = true;
        library_write_text(path, primary);
        library_write_text(bak, previous);
        library_fault = steps[i];
        NkResult result = nk_library_load_read(&lib, path, &read);
        assert(!library_fault && result != NK_OK && !read && !lib.count);
        assert(nk_library_save(&lib, path) != NK_OK);
        NkGameEntry entry;
        seed_game_entry(&entry, "TEST06398", "New");
        library_fault = steps[i];
        assert(nk_library_commit_entry(&lib, &entry, path) != NK_OK && !library_fault);
        assert(nk_library_save(&lib, path) != NK_OK);
        assert(library_read_text(path, after, sizeof(after)) > 0 && !strcmp(after, primary));
        assert(library_read_text(bak, after, sizeof(after)) > 0 && !strcmp(after, previous));
        /* A commit that read the file but could not save it leaves lib without its games. */
        library_fault = "replace";
        assert(nk_library_commit_entry(&lib, &entry, path) != NK_OK && !library_fault);
        assert(nk_library_save(&lib, path) != NK_OK);
        assert(library_read_text(path, after, sizeof(after)) > 0 && !strcmp(after, primary));
        /* A commit reads the file again, so nothing is lost once it can be read.
         * Failing before: every change was refused until the next start. */
        assert(nk_library_commit_entry(&lib, &entry, path) == NK_OK && lib.count == 2);
        assert(library_read_text(bak, after, sizeof(after)) > 0 && !strcmp(after, primary));
        assert(nk_library_save(&lib, path) == NK_OK);
        assert(nk_library_load(&lib, path) == NK_OK && lib.count == 2);
        assert(nk_library_find_by_disc_id(&lib, "NEW00001") &&
               nk_library_find_by_disc_id(&lib, "TEST06398"));
        /* The same when only a change in the middle of a session met the held file. */
        library_fault = steps[i];
        assert(nk_library_commit_remove(&lib, "TEST06398", path) != NK_OK && !library_fault);
        assert(lib.count == 2);
        assert(nk_library_commit_remove(&lib, "TEST06398", path) == NK_OK && lib.count == 1);
        assert(!strcmp(lib.entries[0].disc_id, "NEW00001"));
    }
    remove(path);
    remove(bak);
}
#endif

/* A string value longer than its field ends at the last code point that fits:
 * a code point that did not fit used to be dropped while a later, shorter one
 * was still appended, leaving a hole in the middle of a title or path. A value
 * that fits exactly loads whole, and an unknown key's long value is skipped. */
static void test_nk_library_overlong_field_cut_cleanly(void) {
    printf("[NATIVE_TEST] Testing nk_library cuts a value longer than its field at its end...\n");
    static NkLibrary lib;  /* too large for the stack (NK_MAX_GAMES) */
    NkGameEntry probe;
    const size_t title_cap = sizeof(probe.title_name);
    char path[NATIVE_TEST_PATH_MAX];
    library_test_path(path, sizeof(path), "overlong_field_lib.json");
    char bak[NATIVE_TEST_PATH_MAX + 8];
    snprintf(bak, sizeof(bak), "%s.bak", path);
    remove(bak);

    /* title_cap - 3 ASCII bytes, then a 3-byte character that does not fit,
       then one ASCII byte that would. */
    char title[NK_MAX_TITLE_LEN + 16];
    memset(title, 'a', title_cap - 3u);
    title[title_cap - 3u] = '\0';
    char json[1024];
    snprintf(json, sizeof(json),
             "{\n  \"schema_version\": 1,\n  \"games\": [\n    {\n"
             "      \"disc_id\": \"LONG00001\",\n"
             "      \"title_name\": \"%s\\u30cax\"\n    }\n  ]\n}\n", title);
    library_write_text(path, json);
    assert(nk_library_load(&lib, path) == NK_OK);
    assert(nk_library_count(&lib) == 1);
    assert(strcmp(nk_library_get(&lib, 0)->title_name, title) == 0);

    /* The longest value the field holds loads whole. */
    memset(title, 'b', title_cap - 1u);
    title[title_cap - 1u] = '\0';
    char unknown[300];
    memset(unknown, 'u', sizeof(unknown) - 1u);
    unknown[sizeof(unknown) - 1u] = '\0';
    snprintf(json, sizeof(json),
             "{\n  \"schema_version\": 1,\n  \"games\": [\n    {\n"
             "      \"disc_id\": \"LONG00001\",\n"
             "      \"some_future_field\": \"%s\",\n"
             "      \"title_name\": \"%s\"\n    }\n  ]\n}\n", unknown, title);
    library_write_text(path, json);
    assert(nk_library_load(&lib, path) == NK_OK);
    assert(nk_library_count(&lib) == 1);
    assert(strcmp(nk_library_get(&lib, 0)->title_name, title) == 0);
    remove(path);
}

/* With library.json missing, a .bak that fails part way is no library: the
 * entries it gave before the damaged member are not handed back as the whole
 * library (a commit would then save the truncation as the primary). */
static void test_nk_library_partial_backup_without_primary(void) {
    printf("[NATIVE_TEST] Testing a damaged .bak with no primary is refused whole...\n");
    static NkLibrary lib;  /* too large for the stack (NK_MAX_GAMES) */
    char path[NATIVE_TEST_PATH_MAX];
    library_test_path(path, sizeof(path), "partial_bak_lib.json");
    char bak[NATIVE_TEST_PATH_MAX + 8];
    snprintf(bak, sizeof(bak), "%s.bak", path);
    remove(path);
    remove(bak);

    nk_library_init(&lib);
    NkGameEntry entry;
    seed_game_entry(&entry, "PART00001", "Before the damage");
    assert(nk_library_add_or_update(&lib, &entry) == NK_OK);
    assert(nk_library_save(&lib, bak) == NK_OK);
    char text[8192];
    long length = library_read_text(bak, text, sizeof(text) - 64u);
    assert(length > 0);
    char *close = strstr(text, "  ]\n}\n");
    assert(close != NULL);
    snprintf(close, sizeof(text) - (size_t)(close - text),
             "    ,{ \"disc_id\": 12 }\n  ]\n}\n");
    library_write_text(bak, text);
    assert(!nk_platform_file_exists(path));

    assert(nk_library_load(&lib, path) == NK_ERROR_GENERIC);
    assert(nk_library_count(&lib) == 0);
    assert(strcmp(lib.library_path, path) == 0);
    remove(bak);
}

/* Holds or releases a block on reading path: a handle that shares nothing on
 * Windows, no permissions on POSIX. False where the host cannot block it (a
 * POSIX root reads any file). */
#if defined(_WIN32) || defined(_WIN64)
static HANDLE s_library_block = INVALID_HANDLE_VALUE;
#endif
static bool library_block_reading(const char *path, bool block) {
#if defined(_WIN32) || defined(_WIN64)
    if (block) {
        s_library_block = CreateFileA(path, GENERIC_READ, 0, NULL, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL, NULL);
        return s_library_block != INVALID_HANDLE_VALUE;
    }
    if (s_library_block != INVALID_HANDLE_VALUE) CloseHandle(s_library_block);
    s_library_block = INVALID_HANDLE_VALUE;
    return true;
#else
    if (block && geteuid() == 0) return false;
    return chmod(path, block ? 0 : 0600) == 0;
#endif
}

/* A library file that is there but cannot be read now (another program holds
 * it) is not damaged: its older .bak is not loaded in its place, and a commit
 * does not write over it. */
static void test_nk_library_unreadable_primary_kept(void) {
    printf("[NATIVE_TEST] Testing an unreadable library file is neither replaced nor stood in for...\n");
    static NkLibrary lib;  /* too large for the stack (NK_MAX_GAMES) */
    static NkLibrary mine;
    char path[NATIVE_TEST_PATH_MAX];
    library_test_path(path, sizeof(path), "unreadable_lib.json");
    char bak[NATIVE_TEST_PATH_MAX + 8];
    snprintf(bak, sizeof(bak), "%s.bak", path);
    remove(path);
    remove(bak);

    nk_library_init(&lib);
    NkGameEntry entry;
    seed_game_entry(&entry, "READ00001", "Older");
    assert(nk_library_add_or_update(&lib, &entry) == NK_OK);
    assert(nk_library_save(&lib, path) == NK_OK);
    seed_game_entry(&entry, "READ00002", "Newer");
    assert(nk_library_add_or_update(&lib, &entry) == NK_OK);
    assert(nk_library_save(&lib, path) == NK_OK);
    assert(nk_platform_file_exists(bak));  /* holds READ00001 only */
    char before[8192];
    assert(library_read_text(path, before, sizeof(before)) > 0);

    if (!library_block_reading(path, true)) {
        printf("[NATIVE_TEST] SKIP: this host reads any file (root); the unreadable-library case is not run\n");
        remove(path);
        remove(bak);
        return;
    }
    nk_library_init(&lib);
    NkResult load_result = nk_library_load(&lib, path);
    nk_library_init(&mine);
    seed_game_entry(&entry, "READ00003", "Committed while unreadable");
    NkResult commit_result = nk_library_commit_entry(&mine, &entry, path);
    assert(library_block_reading(path, false));

    assert(load_result == NK_ERROR_IO);
    assert(nk_library_count(&lib) == 0);
    assert(commit_result == NK_ERROR_IO);
    char after[8192];
    assert(library_read_text(path, after, sizeof(after)) > 0);
    assert(strcmp(after, before) == 0);
    assert(nk_library_load(&lib, path) == NK_OK);
    assert(nk_library_count(&lib) == 2);
    remove(path);
    remove(bak);
}

/* Review of the launcher bundle, finding 12: a library file the system would not
 * show was read as "no library yet". The loader asked only whether a file is
 * there, and "no" also answered refused access, a link that leads nowhere and a
 * name that is no file. The empty library it handed back let a game's own
 * controls be given up, and let a commit write one game over the whole library.
 * Missing and refused are two things: only a name the system says is missing is
 * an empty library, and only a file that was read whole counts as read. */
static void library_two_games(const char *path, char *text, size_t text_size) {
    static NkLibrary lib;
    NkGameEntry entry;
    nk_library_init(&lib);
    seed_game_entry(&entry, "KEEP00001", "First");
    assert(nk_library_add_or_update(&lib, &entry) == NK_OK);
    seed_game_entry(&entry, "KEEP00002", "Second");
    assert(nk_library_add_or_update(&lib, &entry) == NK_OK);
    assert(nk_library_save(&lib, path) == NK_OK);
    assert(library_read_text(path, text, text_size) > 0);
}

/* The library at path can't be told to be there or not: it loads as an error, never as an
 * empty library, and a commit writes nothing. */
static void library_assert_unknown(const char *path, const char *what) {
    static NkLibrary lib;
    static NkLibrary mine;
    NkGameEntry entry;
    bool was_read = true;
    nk_library_init(&lib);
    NkResult loaded = nk_library_load_read(&lib, path, &was_read);
    printf("[NATIVE_TEST]   %s: load %d, read %d, games %d\n", what, (int)loaded, (int)was_read,
           nk_library_count(&lib));
    assert(loaded == NK_ERROR_IO);
    assert(!was_read && nk_library_count(&lib) == 0);
    assert(nk_library_load(&lib, path) == NK_ERROR_IO);
    nk_library_init(&mine);
    seed_game_entry(&entry, "KEEP00003", "Committed while unknown");
    assert(nk_library_commit_entry(&mine, &entry, path) == NK_ERROR_IO);
}

#if !defined(_WIN32) && !defined(_WIN64)
/* One change of a path's mode. Two of them on one path in one function read as a race to CodeQL. */
static inline void test_path_mode(const char *path, mode_t mode) {
    assert(chmod(path, mode) == 0);
}
#endif

static void test_nk_library_refused_is_not_missing(void) {
    printf("[NATIVE_TEST] Testing a library the system would not show is not an empty one...\n");
    static NkLibrary lib;
    char folder[NATIVE_TEST_PATH_MAX];
    char path[NATIVE_TEST_PATH_MAX + 32];
    char bak[NATIVE_TEST_PATH_MAX + 40];
    char before[8192];
    char after[8192];
    bool was_read = true;
    library_test_path(folder, sizeof(folder), "refused_lib");
    assert(nk_platform_mkdir_p(folder));
    snprintf(path, sizeof(path), "%s%clibrary.json", folder, nk_platform_path_separator());
    snprintf(bak, sizeof(bak), "%s.bak", path);
    remove(path);
    remove(bak);

    /* Nothing there: the empty library of a new folder, and nothing was read. */
    assert(nk_library_load_read(&lib, path, &was_read) == NK_OK);
    assert(!was_read && nk_library_count(&lib) == 0);
    /* Read whole: from the file, and from its .bak when the file is damaged or gone. */
    library_two_games(path, before, sizeof(before));
    assert(nk_library_load_read(&lib, path, &was_read) == NK_OK);
    assert(was_read && nk_library_count(&lib) == 2);
    library_two_games(path, before, sizeof(before));   /* the second save leaves a .bak */
    assert(nk_platform_file_exists(bak));
    library_write_text(path, "{");
    was_read = false;
    assert(nk_library_load_read(&lib, path, &was_read) == NK_OK);
    assert(was_read && nk_library_count(&lib) == 2);
    assert(remove(path) == 0);
    was_read = false;
    assert(nk_library_load_read(&lib, path, &was_read) == NK_OK);
    assert(was_read && nk_library_count(&lib) == 2);
    /* Damaged, with no .bak: an error, and nothing was read. */
    assert(remove(bak) == 0);
    library_write_text(path, "{");
    was_read = true;
    assert(nk_library_load_read(&lib, path, &was_read) == NK_ERROR_GENERIC && !was_read);
    assert(remove(path) == 0);

    /* Something that is no file has the library's name, or its .bak's. */
    assert(nk_platform_mkdir_p(path));
    library_assert_unknown(path, "a folder has the library's name");
    assert(nk_platform_dir_exists(path));
    assert(nk_platform_remove_empty_dir(path));
    assert(nk_platform_mkdir_p(bak));
    library_assert_unknown(path, "a folder has the name of its .bak");
    assert(nk_platform_dir_exists(bak) && nk_platform_path_missing(path));
    assert(nk_platform_remove_empty_dir(bak));

#if !defined(_WIN32) && !defined(_WIN64)
    /* The library is a link to a file on a drive that is not plugged in. The link stays. */
    char elsewhere[NATIVE_TEST_PATH_MAX + 32];
    char target[NATIVE_TEST_PATH_MAX + 32];
    snprintf(elsewhere, sizeof(elsewhere), "%s/not-plugged-in/library.json", folder);
    assert(symlink(elsewhere, path) == 0);
    library_assert_unknown(path, "a link that leads nowhere");
    ssize_t length = readlink(path, target, sizeof(target) - 1u);
    assert(length > 0);
    target[length] = '\0';
    assert(strcmp(target, elsewhere) == 0);
    assert(unlink(path) == 0);
    /* So does its .bak, with no library beside it. */
    assert(symlink(elsewhere, bak) == 0);
    library_assert_unknown(path, "a .bak that leads nowhere");
    assert(nk_platform_path_missing(path));
    assert(unlink(bak) == 0);
    /* Its folder is a link that leads in a circle. */
    char circle[NATIVE_TEST_PATH_MAX + 32];
    char inside[NATIVE_TEST_PATH_MAX + 64];
    snprintf(circle, sizeof(circle), "%s/circle", folder);
    snprintf(inside, sizeof(inside), "%s/library.json", circle);
    assert(symlink(circle, circle) == 0);
    library_assert_unknown(inside, "a folder that leads in a circle");
    assert(unlink(circle) == 0);

    /* The reviewer's case: the folder refuses to be searched, with the library in it. */
    library_two_games(path, before, sizeof(before));
    if (geteuid() == 0) {
        printf("[NATIVE_TEST] SKIP: this host enters any folder (root); the refused-folder case is not run\n");
    } else {
        test_path_mode(folder, 0);
        nk_library_init(&lib);
        NkResult loaded = nk_library_load_read(&lib, path, &was_read);
        static NkLibrary mine;
        NkGameEntry entry;
        nk_library_init(&mine);
        seed_game_entry(&entry, "KEEP00003", "Committed while refused");
        NkResult committed = nk_library_commit_entry(&mine, &entry, path);
        test_path_mode(folder, 0700);
        printf("[NATIVE_TEST]   a folder that refuses a search: load %d, read %d\n",
               (int)loaded, (int)was_read);
        assert(loaded == NK_ERROR_IO && !was_read && nk_library_count(&lib) == 0);
        assert(committed == NK_ERROR_IO);
        assert(library_read_text(path, after, sizeof(after)) > 0 && strcmp(after, before) == 0);
    }
    assert(nk_library_load(&lib, path) == NK_OK && nk_library_count(&lib) == 2);
#endif
    (void)after;
    remove(path);
    remove(bak);
}

/* The default library path (the data folder plus library.json) that does not
 * fit is refused by name, not cut to a file of another name. */
static void test_nk_library_default_path_too_long(void) {
    printf("[NATIVE_TEST] Testing a default library path that does not fit is refused...\n");
    char sep = nk_platform_path_separator();
    char data_dir[NK_MAX_PATH];
    size_t used = (size_t)snprintf(data_dir, sizeof(data_dir), "%s%clong-data",
                                   native_test_get_root(), sep);
    assert(used + 20u < NK_MAX_PATH);
    /* Folder names of at most 64 bytes up to a few bytes short of the limit, so
       the folder fits but "<sep>library.json" after it does not. */
    while (used < NK_MAX_PATH - 8u) {
        size_t room = NK_MAX_PATH - 8u - used;
        size_t name = room > 65u ? 64u : room - 1u;
        if (name == 0) break;
        data_dir[used++] = sep;
        memset(data_dir + used, 'd', name);
        used += name;
        data_dir[used] = '\0';
    }
    assert(used + 14u > NK_MAX_PATH && used < NK_MAX_PATH);
    assert(nk_platform_set_app_data_dir_override(data_dir));

    static NkLibrary lib;  /* too large for the stack (NK_MAX_GAMES) */
    nk_library_init(&lib);
    NkResult load_result = nk_library_load(&lib, NULL);
    NkGameEntry entry;
    seed_game_entry(&entry, "PATH00001", "Default path");
    nk_library_init(&lib);
    assert(nk_library_add_or_update(&lib, &entry) == NK_OK);
    NkResult save_result = nk_library_save(&lib, NULL);
    assert(nk_platform_set_app_data_dir_override(NULL));

    assert(load_result == NK_ERROR_PATH_TOO_LONG);
    assert(save_result == NK_ERROR_PATH_TOO_LONG);
}

#if !defined(_WIN32) && !defined(_WIN64)
/* A save whose bytes cannot be made durable (here the temp file is /dev/null,
 * where fsync fails) is not promoted over the library. */
static void test_nk_library_save_refuses_unsynced_file(void) {
    printf("[NATIVE_TEST] Testing a library save that cannot sync leaves the library as it was...\n");
    static NkLibrary lib;  /* too large for the stack (NK_MAX_GAMES) */
    char path[NATIVE_TEST_PATH_MAX];
    library_test_path(path, sizeof(path), "unsynced_lib.json");
    char bak[NATIVE_TEST_PATH_MAX + 8];
    char tmp[NATIVE_TEST_PATH_MAX + 8];
    snprintf(bak, sizeof(bak), "%s.bak", path);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    remove(path);
    remove(bak);
    remove(tmp);

    nk_library_init(&lib);
    NkGameEntry entry;
    seed_game_entry(&entry, "SYNC00001", "Saved");
    assert(nk_library_add_or_update(&lib, &entry) == NK_OK);
    assert(nk_library_save(&lib, path) == NK_OK);
    char before[8192];
    assert(library_read_text(path, before, sizeof(before)) > 0);

    assert(symlink("/dev/null", tmp) == 0);
    seed_game_entry(&entry, "SYNC00002", "Not durable");
    assert(nk_library_add_or_update(&lib, &entry) == NK_OK);
    assert(nk_library_save(&lib, path) == NK_ERROR_IO);
    /* One descriptor answers what the library is and what it holds, so both
       are said of the same file; O_NOFOLLOW refuses a link promoted over it. */
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    assert(fd >= 0);
    struct stat st;
    assert(fstat(fd, &st) == 0 && S_ISREG(st.st_mode));
    FILE *held = fdopen(fd, "rb");
    assert(held != NULL);
    char after[8192];
    size_t after_length = fread(after, 1, sizeof(after) - 1u, held);
    after[after_length] = '\0';
    assert(fclose(held) == 0);
    assert(after_length > 0);
    assert(strcmp(after, before) == 0);
    struct stat left_over;  /* apart from st, which says what the open library is */
    assert(lstat(tmp, &left_over) != 0);
    remove(path);
    remove(bak);
}
#endif

static void test_nk_font_classify_verdict(void) {
    printf("[NATIVE_TEST] Testing nk_font_classify_verdict...\n");
    char reason[128];
    PgfVerdict verdict;

    /* 1. NULL verdict pointer */
    memset(reason, 0, sizeof(reason));
    assert(nk_font_classify_verdict(NULL, reason, sizeof(reason)) == -1);
    assert(strcmp(reason, "the reader refused the file") == 0);

    /* 2. Non-zero refusal status */
    memset(&verdict, 0, sizeof(verdict));
    verdict.refusal = PGF_REFUSE_MAGIC;
    verdict.has_latin = 1;
    memset(reason, 0, sizeof(reason));
    assert(nk_font_classify_verdict(&verdict, reason, sizeof(reason)) == -1);
    assert(strcmp(reason, "the reader refused the file") == 0);

    /* 3. Ambiguous verdict with both has_hangul and has_kana */
    memset(&verdict, 0, sizeof(verdict));
    verdict.refusal = PGF_REFUSE_NONE;
    verdict.has_hangul = 1;
    verdict.has_kana = 1;
    memset(reason, 0, sizeof(reason));
    assert(nk_font_classify_verdict(&verdict, reason, sizeof(reason)) == -1);
    assert(strcmp(reason, "covers both Hangul and kana, so it names no slot") == 0);

    /* 4. Korean slot classification (has_hangul = 1) */
    memset(&verdict, 0, sizeof(verdict));
    verdict.refusal = PGF_REFUSE_NONE;
    verdict.has_hangul = 1;
    verdict.has_latin = 1;
    memset(reason, 0, sizeof(reason));
    assert(nk_font_classify_verdict(&verdict, reason, sizeof(reason)) == NK_FONT_SLOT_KOREAN);

    /* 5. Japanese slot classification (has_kana = 1) */
    memset(&verdict, 0, sizeof(verdict));
    verdict.refusal = PGF_REFUSE_NONE;
    verdict.has_kana = 1;
    verdict.has_latin = 1;
    memset(reason, 0, sizeof(reason));
    assert(nk_font_classify_verdict(&verdict, reason, sizeof(reason)) == NK_FONT_SLOT_JAPANESE);

    /* 6. Latin slot classification (has_latin = 1) */
    memset(&verdict, 0, sizeof(verdict));
    verdict.refusal = PGF_REFUSE_NONE;
    verdict.has_latin = 1;
    memset(reason, 0, sizeof(reason));
    assert(nk_font_classify_verdict(&verdict, reason, sizeof(reason)) == NK_FONT_SLOT_LATIN);

    /* 7. No probe flags set */
    memset(&verdict, 0, sizeof(verdict));
    verdict.refusal = PGF_REFUSE_NONE;
    memset(reason, 0, sizeof(reason));
    assert(nk_font_classify_verdict(&verdict, reason, sizeof(reason)) == -1);
    assert(strcmp(reason, "covers none of the slot probe characters") == 0);

    /* 8. Null / zero-length reason buffer edge cases */
    memset(&verdict, 0, sizeof(verdict));
    verdict.refusal = PGF_REFUSE_NONE;
    assert(nk_font_classify_verdict(&verdict, NULL, 0) == -1);
    assert(nk_font_classify_verdict(&verdict, reason, 0) == -1);

    /* 9. Truncated reason buffer */
    char small_buf[5];
    assert(nk_font_classify_verdict(&verdict, small_buf, sizeof(small_buf)) == -1);
    assert(strcmp(small_buf, "cove") == 0);
}

/* ---- The list of imported fonts (#5949) ---- */
typedef struct {
    char root[NATIVE_TEST_PATH_MAX];
    char folder[NATIVE_TEST_PATH_MAX + 16];
    char cache[NATIVE_TEST_PATH_MAX + 32];
    char manifest[NATIVE_TEST_PATH_MAX + 64];
} FontListTest;

static void font_list_write(const char *folder, const char *name, const void *bytes, size_t length) {
    char path[NATIVE_TEST_PATH_MAX + 64];
    snprintf(path, sizeof(path), "%s/%s", folder, name);
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    assert(fwrite(bytes, 1, length, f) == length);
    assert(fclose(f) == 0);
}

static bool font_list_import(const FontListTest *test, const char *name, char *error, size_t error_len) {
    static NkFontImportResult result;
    error[0] = '\0';
    return nk_font_import_named_file(test->root, test->folder, name, &result, error, error_len) &&
           result.imported_count == 1;
}

/* A Japanese and a Latin font are imported, and a Korean one is ready to be added. */
static void font_list_begin(FontListTest *test, const char *name) {
    char error[NK_FONT_DETAIL_MAX];
    library_test_path(test->root, sizeof(test->root), name);
    snprintf(test->folder, sizeof(test->folder), "%s/source", test->root);
    assert(nk_platform_mkdir_p(test->folder));
    font_list_write(test->folder, "jpn0.pgf", kGoldenJapanesePgf, sizeof(kGoldenJapanesePgf));
    font_list_write(test->folder, "latin.pgf", kGoldenLatinPgf, sizeof(kGoldenLatinPgf));
    font_list_write(test->folder, "kr0.pgf", kGoldenKoreanPgf, sizeof(kGoldenKoreanPgf));
    assert(font_list_import(test, "jpn0.pgf", error, sizeof(error)));
    assert(font_list_import(test, "latin.pgf", error, sizeof(error)));
    assert(nk_font_get_cache_dir(test->root, test->cache, sizeof(test->cache)));
    snprintf(test->manifest, sizeof(test->manifest), "%s/%s", test->cache, NK_FONT_MANIFEST_NAME);
}

/* Which of the three slots the user's own fonts serve; the list itself must be valid. */
static void font_list_expect(const FontListTest *test, bool korean) {
    char message[NK_FONT_TEXT_MAX];
    static NkFontSlotState states[NK_FONT_SLOT_COUNT];
    assert(nk_font_check_cache(test->root, message, sizeof(message)) == NK_FONT_STATUS_OK);
    nk_font_slot_states(test->root, NULL, states);
    assert(states[NK_FONT_SLOT_JAPANESE].source == NK_FONT_SOURCE_USER);
    assert(states[NK_FONT_SLOT_LATIN].source == NK_FONT_SOURCE_USER);
    assert((states[NK_FONT_SLOT_KOREAN].source == NK_FONT_SOURCE_USER) == korean);
}

/* While the list is there and cannot be read, adding a font and removing one font both stop
 * and change nothing. Afterwards both old fonts load, and the third is added beside them. */
static void font_list_check_blocked(const FontListTest *test, bool (*block)(const char *, bool)) {
    const bool remove_latin[NK_FONT_SLOT_COUNT] = { false, true, false };
    char error[NK_FONT_DETAIL_MAX];
    char removal[NK_FONT_DETAIL_MAX] = "";
    assert(block(test->manifest, true));
    bool imported = font_list_import(test, "kr0.pgf", error, sizeof(error));
    int removed = nk_font_remove_imports(test->root, remove_latin, removal, sizeof(removal));
    assert(block(test->manifest, false));
    assert(!imported);
    assert(strstr(error, "couldn't be read") != NULL);
    assert(removed == -1);
    assert(strstr(removal, "couldn't be read") != NULL);
    font_list_expect(test, false);
    assert(font_list_import(test, "kr0.pgf", error, sizeof(error)));
    font_list_expect(test, true);
}

#if !defined(_WIN32) && !defined(_WIN64)
/* The list's name leads to itself, so it is there and no open of it works, for root too. */
static bool font_list_block_by_loop(const char *path, bool block) {
    char aside[NATIVE_TEST_PATH_MAX + 80];
    snprintf(aside, sizeof(aside), "%s.aside", path);
    if (block) return rename(path, aside) == 0 && symlink(path, path) == 0;
    return rename(aside, path) == 0;
}
#endif

#if defined(__linux__)
/* A kernel file that says it is one page long and gives only a few bytes: a read that stops early. */
#define FONT_LIST_SHORT_FILE "/sys/kernel/uevent_seqnum"
static bool font_list_short_file_present(void) {
    char bytes[64];
    struct stat st;
    FILE *f = fopen(FONT_LIST_SHORT_FILE, "rb");
    if (!f) return false;
    size_t length = fread(bytes, 1, sizeof(bytes), f);
    bool present = fstat(fileno(f), &st) == 0 && length > 0 && (off_t)length < st.st_size;
    fclose(f);
    return present;
}

static bool font_list_block_by_short_read(const char *path, bool block) {
    char aside[NATIVE_TEST_PATH_MAX + 80];
    snprintf(aside, sizeof(aside), "%s.aside", path);
    if (block) return rename(path, aside) == 0 && symlink(FONT_LIST_SHORT_FILE, path) == 0;
    return rename(aside, path) == 0;
}
#endif

static void test_nk_font_import_keeps_an_unreadable_list(void) {
    printf("[NATIVE_TEST] Testing a font import while the font list cannot be read...\n");
    static FontListTest test;
    font_list_begin(&test, "font-list-blocked");
    if (library_block_reading(test.manifest, true)) {
        assert(library_block_reading(test.manifest, false));
        font_list_check_blocked(&test, library_block_reading);
    } else {
        printf("[NATIVE_TEST] SKIP: this host reads any file (root); the held font list is not run\n");
    }
#if !defined(_WIN32) && !defined(_WIN64)
    font_list_begin(&test, "font-list-loop");
    font_list_check_blocked(&test, font_list_block_by_loop);
#endif
#if defined(__linux__)
    if (font_list_short_file_present()) {
        font_list_begin(&test, "font-list-short");
        font_list_check_blocked(&test, font_list_block_by_short_read);
    } else {
        printf("[NATIVE_TEST] SKIP: no " FONT_LIST_SHORT_FILE " here; the short read of the font list is not run\n");
    }
#endif
}

/* A damaged list is not replaced by an import either. The refusal names the way out, and that
 * way works: removing the imported fonts clears the list. */
static void test_nk_font_import_refuses_a_damaged_list(void) {
    printf("[NATIVE_TEST] Testing a font import over a damaged font list...\n");
    static const char *const damaged[] = { "", "{ \"schema_version\": 2, \"files\": {" };
    const bool remove_all[NK_FONT_SLOT_COUNT] = { true, true, true };
    static FontListTest test;
    char error[NK_FONT_DETAIL_MAX];
    char text[256];
    font_list_begin(&test, "font-list-damaged");
    for (size_t i = 0; i < sizeof(damaged) / sizeof(damaged[0]); i++) {
        library_write_text(test.manifest, damaged[i]);
        assert(!font_list_import(&test, "kr0.pgf", error, sizeof(error)));
        assert(strstr(error, "is damaged") != NULL);
        assert(strstr(error, "Remove imported fonts") != NULL);
        FILE *f = fopen(test.manifest, "rb");
        assert(f != NULL);
        size_t length = fread(text, 1, sizeof(text), f);
        assert(fclose(f) == 0);
        assert(length == strlen(damaged[i]) && memcmp(text, damaged[i], length) == 0);
        assert(nk_font_remove_imports(test.root, remove_all, error, sizeof(error)) == 2);
        assert(!nk_platform_file_exists(test.manifest));
        assert(font_list_import(&test, "jpn0.pgf", error, sizeof(error)));
        assert(font_list_import(&test, "latin.pgf", error, sizeof(error)));
        font_list_expect(&test, false);
    }
}

#if !defined(_WIN32) && !defined(_WIN64)
/* A font whose bytes cannot be put on the disk is not listed. The staged name leads to
 * /dev/null, which takes every write and refuses the sync. */
static void test_nk_font_import_refuses_an_unsynced_font(void) {
    printf("[NATIVE_TEST] Testing a font that cannot be synced is not listed...\n");
    static FontListTest test;
    char error[NK_FONT_DETAIL_MAX];
    char staged[NATIVE_TEST_PATH_MAX + 64];
    struct stat st;
    font_list_begin(&test, "font-list-unsynced");
    snprintf(staged, sizeof(staged), "%s/%s.tmp", test.cache, NK_FONT_SLOT_KOREAN_FILE);
    assert(symlink("/dev/null", staged) == 0);
    assert(!font_list_import(&test, "kr0.pgf", error, sizeof(error)));
    assert(strstr(error, "could not be written") != NULL);
    assert(lstat(staged, &st) != 0);
    font_list_expect(&test, false);
}
#endif

/* ---- Source media: the display memo and the full check (audit 2026-11-17, F-6e4d1bc2) ----
 * A synthetic image (no game data): PSP_GAME/SYSDIR/EBOOT.BIN, a little over 2.5 MiB so
 * the 1 MiB reads end part way, and PSP_GAME/USRDIR/MOD.PRX. The record names the
 * executable, the module, and the executable again as a module. */

#define MEDIA_SECTOR 2048u
#define MEDIA_EBOOT_LBA 21u
#define MEDIA_EBOOT_SIZE (2621440u + 777u)
#define MEDIA_MOD_SIZE 100000u
#define MEDIA_MOD_LBA (MEDIA_EBOOT_LBA + (MEDIA_EBOOT_SIZE + MEDIA_SECTOR - 1u) / MEDIA_SECTOR)
#define MEDIA_IMAGE_SIZE \
    ((size_t)(MEDIA_MOD_LBA + (MEDIA_MOD_SIZE + MEDIA_SECTOR - 1u) / MEDIA_SECTOR) * MEDIA_SECTOR)

static void media_put_both32(uint8_t *p, uint32_t value) {
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
    p[4] = (uint8_t)(value >> 24);
    p[5] = (uint8_t)(value >> 16);
    p[6] = (uint8_t)(value >> 8);
    p[7] = (uint8_t)value;
}

static size_t media_dir_record(uint8_t *sector, size_t offset, const char *name,
                               uint32_t lba, uint32_t size, bool directory) {
    size_t name_len = strlen(name);
    size_t record_len = 33u + name_len + ((33u + name_len) & 1u);
    memset(sector + offset, 0, record_len);
    sector[offset] = (uint8_t)record_len;
    media_put_both32(sector + offset + 2, lba);
    media_put_both32(sector + offset + 10, size);
    sector[offset + 25] = directory ? 0x02 : 0x00;
    sector[offset + 32] = (uint8_t)name_len;
    memcpy(sector + offset + 33, name, name_len);
    return offset + record_len;
}

/* The image, with `eboot_seed` choosing the executable's bytes. */
static uint8_t *media_build_image(uint8_t eboot_seed) {
    uint8_t *image = (uint8_t *)calloc(1u, MEDIA_IMAGE_SIZE);
    assert(image != NULL);
    uint8_t *pvd = image + 16u * MEDIA_SECTOR;
    pvd[0] = 0x01;
    memcpy(pvd + 1, "CD001", 5);
    memcpy(pvd + 40, "MEDIA_MEMO_FIXTURE              ", 32);
    media_dir_record(pvd, 156, "\x00", 17u, MEDIA_SECTOR, true);
    media_dir_record(image + 17u * MEDIA_SECTOR, 0, "PSP_GAME", 18u, MEDIA_SECTOR, true);
    size_t next = media_dir_record(image + 18u * MEDIA_SECTOR, 0, "SYSDIR", 19u, MEDIA_SECTOR, true);
    media_dir_record(image + 18u * MEDIA_SECTOR, next, "USRDIR", 20u, MEDIA_SECTOR, true);
    media_dir_record(image + 19u * MEDIA_SECTOR, 0, "EBOOT.BIN;1", MEDIA_EBOOT_LBA,
                     MEDIA_EBOOT_SIZE, false);
    media_dir_record(image + 20u * MEDIA_SECTOR, 0, "MOD.PRX;1", MEDIA_MOD_LBA, MEDIA_MOD_SIZE,
                     false);
    for (uint32_t i = 0; i < MEDIA_EBOOT_SIZE; i++) {
        image[(size_t)MEDIA_EBOOT_LBA * MEDIA_SECTOR + i] = (uint8_t)(i * 31u + eboot_seed);
    }
    for (uint32_t i = 0; i < MEDIA_MOD_SIZE; i++) {
        image[(size_t)MEDIA_MOD_LBA * MEDIA_SECTOR + i] = (uint8_t)(i * 7u + 3u);
    }
    return image;
}

static void media_hex(const uint8_t *data, size_t length, char out[65]) {
    NkSha256 ctx;
    uint8_t digest[32];
    nk_sha256_init(&ctx);
    nk_sha256_update(&ctx, data, length);
    nk_sha256_finish(&ctx, digest);
    for (size_t i = 0; i < 32u; i++) snprintf(out + i * 2u, 3, "%02x", digest[i]);
}

static void media_write(const char *path, const uint8_t *data, size_t length) {
    FILE *file = fopen(path, "wb");
    assert(file != NULL);
    assert(fwrite(data, 1u, length, file) == length);
    assert(fclose(file) == 0);
}

/* Rewrites one byte of the executable where it lies: the size and the file stay. */
static void media_poke_eboot(const char *path, uint8_t value) {
    FILE *file = fopen(path, "r+b");
    assert(file != NULL);
    assert(fseek(file, (long)((size_t)MEDIA_EBOOT_LBA * MEDIA_SECTOR + 4096u), SEEK_SET) == 0);
    assert(fputc(value, file) == value);
    assert(fclose(file) == 0);
}

#if defined(_WIN32) || defined(_WIN64)
/* Sets every time Windows keeps for the file (creation, access, write and change) to
   `when`, in 100 ns units since 1601: what an image rewritten with its times restored
   looks like to the memo. */
static void media_set_times(const char *path, int64_t when) {
    HANDLE handle = CreateFileA(path, FILE_WRITE_ATTRIBUTES | FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    assert(handle != INVALID_HANDLE_VALUE);
    FILE_BASIC_INFO basic;
    memset(&basic, 0, sizeof(basic));
    assert(GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof(basic)));
    basic.CreationTime.QuadPart = when;
    basic.LastAccessTime.QuadPart = when;
    basic.LastWriteTime.QuadPart = when;
    basic.ChangeTime.QuadPart = when;
    assert(SetFileInformationByHandle(handle, FileBasicInfo, &basic, sizeof(basic)));
    assert(CloseHandle(handle));
}
/* A distinct old time per step: 2020-01-01 plus k days, in 100 ns units since 1601. */
#define MEDIA_TIME(k) ((int64_t)132223104000000000LL + (int64_t)(k) * 864000000000LL)
#else
/* POSIX: the write time can be set, the change time cannot (it becomes now). */
static void media_set_times(const char *path, int64_t when) {
    struct timespec times[2];
    times[0].tv_sec = (time_t)when;
    times[0].tv_nsec = 0;
    times[1] = times[0];
    assert(utimensat(AT_FDCWD, path, times, 0) == 0);
}
/* A distinct old time per step: 2020-01-01 plus k days, in seconds. */
#define MEDIA_TIME(k) ((int64_t)1577836800 + (int64_t)(k) * 86400)
/* A digest is stored only for a file whose change time is 3 s old. */
static void media_wait_settled(void) {
    struct timespec wait = { 3, 300000000L };
    while (nanosleep(&wait, &wait) != 0 && errno == EINTR) {}
}
#endif

static bool media_check(const char *path, const char *record, NkSourceMediaCheck check,
                        uint64_t *hashed, char *error, size_t error_size) {
    uint64_t before = nk_title_manifest_source_media_hash_count();
    bool ok = nk_title_manifest_check_source_media(path, record, strlen(record), check,
                                                    error, error_size);
    *hashed = nk_title_manifest_source_media_hash_count() - before;
    return ok;
}

static void test_source_media_display_memo_and_full_check(void) {
    printf("[NATIVE_TEST] Source media: display memo and full check...\n");
    char path[1024], swap[1024], record[1024], error[512];
    char eboot_hex[65], mod_hex[65];
    uint64_t hashed = 0;
    snprintf(path, sizeof(path), "%s%csource-media.iso", native_test_get_root(),
             nk_platform_path_separator());
    snprintf(swap, sizeof(swap), "%s%csource-media-swap.iso", native_test_get_root(),
             nk_platform_path_separator());
    uint8_t *good = media_build_image(0x11);
    uint8_t *other = media_build_image(0x12);
    media_hex(good + (size_t)MEDIA_EBOOT_LBA * MEDIA_SECTOR, MEDIA_EBOOT_SIZE, eboot_hex);
    media_hex(good + (size_t)MEDIA_MOD_LBA * MEDIA_SECTOR, MEDIA_MOD_SIZE, mod_hex);
    snprintf(record, sizeof(record),
             "{\"source_media\":{\"executable\":{\"path\":\"PSP_GAME/SYSDIR/EBOOT.BIN\","
             "\"sha256\":\"%s\"},\"modules\":[{\"path\":\"PSP_GAME/USRDIR/MOD.PRX\","
             "\"sha256\":\"%s\"},{\"path\":\"PSP_GAME/SYSDIR/EBOOT.BIN\",\"sha256\":\"%s\"}]}}",
             eboot_hex, mod_hex, eboot_hex);

    media_write(path, good, MEDIA_IMAGE_SIZE);
    media_set_times(path, MEDIA_TIME(0));
#if !defined(_WIN32) && !defined(_WIN64)
    media_wait_settled();
#endif

    /* A screen's first check hashes each member once: the executable the record names
       twice is hashed once in the call. */
    assert(media_check(path, record, NK_SOURCE_MEDIA_DISPLAY, &hashed, error, sizeof(error)));
    assert(hashed == 2u);
    /* The next screen answers from the memo. */
    assert(media_check(path, record, NK_SOURCE_MEDIA_DISPLAY, &hashed, error, sizeof(error)));
    assert(hashed == 0u);
    /* The launch path hashes in full every time, memo or not. */
    assert(media_check(path, record, NK_SOURCE_MEDIA_FULL, &hashed, error, sizeof(error)));
    assert(hashed == 2u);

    /* Changed in place: the same size and file, the times put back. */
    media_poke_eboot(path, 0xA5);
    media_set_times(path, MEDIA_TIME(0));
#if defined(_WIN32) || defined(_WIN64)
    /* Windows lets every time be restored, so the memo still hits and a screen shows the old
       answer: the display shortcut, which is not a security check. */
    assert(media_check(path, record, NK_SOURCE_MEDIA_DISPLAY, &hashed, error, sizeof(error)));
    assert(hashed == 0u);
#else
    /* POSIX moved the change time, so a screen hashes again and refuses. */
    assert(!media_check(path, record, NK_SOURCE_MEDIA_DISPLAY, &hashed, error, sizeof(error)));
    assert(hashed >= 1u);
#endif
    /* The launch path refuses the changed image although its memo entry would hit. */
    assert(!media_check(path, record, NK_SOURCE_MEDIA_FULL, &hashed, error, sizeof(error)));
    assert(hashed >= 1u);
    assert(strstr(error, "Source executable revision changed") != NULL);
    /* That refusal dropped the memo entry: the next screen hashes and shows the change. */
    assert(!media_check(path, record, NK_SOURCE_MEDIA_DISPLAY, &hashed, error, sizeof(error)));
    assert(hashed >= 1u);
    assert(strstr(error, "Source executable revision changed") != NULL);

    /* Truncated (the module's last sector cut off), the times put back: the size differs,
       so a screen hashes again, and both checks refuse. On Windows the memo first holds the
       whole image under these times. */
    media_write(path, good, MEDIA_IMAGE_SIZE);
    media_set_times(path, MEDIA_TIME(1));
#if defined(_WIN32) || defined(_WIN64)
    assert(media_check(path, record, NK_SOURCE_MEDIA_DISPLAY, &hashed, error, sizeof(error)));
    assert(hashed == 2u);
    assert(media_check(path, record, NK_SOURCE_MEDIA_DISPLAY, &hashed, error, sizeof(error)));
    assert(hashed == 0u);
#endif
    media_write(path, good, MEDIA_IMAGE_SIZE - MEDIA_SECTOR);
    media_set_times(path, MEDIA_TIME(1));
    assert(!media_check(path, record, NK_SOURCE_MEDIA_DISPLAY, &hashed, error, sizeof(error)));
    assert(hashed >= 1u);
    assert(strstr(error, "could not be verified") != NULL);
    assert(!media_check(path, record, NK_SOURCE_MEDIA_FULL, &hashed, error, sizeof(error)));
    assert(strstr(error, "could not be verified") != NULL);

    /* Swapped: another image of the same size moved into its place, with the same times.
       Another file (its file ID or inode) is a miss, and both checks refuse. */
    media_write(path, good, MEDIA_IMAGE_SIZE);
    media_set_times(path, MEDIA_TIME(2));
#if defined(_WIN32) || defined(_WIN64)
    assert(media_check(path, record, NK_SOURCE_MEDIA_DISPLAY, &hashed, error, sizeof(error)));
    assert(hashed == 2u);
    assert(media_check(path, record, NK_SOURCE_MEDIA_DISPLAY, &hashed, error, sizeof(error)));
    assert(hashed == 0u);
#endif
    media_write(swap, other, MEDIA_IMAGE_SIZE);
    media_set_times(swap, MEDIA_TIME(2));
#if defined(_WIN32) || defined(_WIN64)
    assert(MoveFileExA(swap, path, MOVEFILE_REPLACE_EXISTING));
#else
    assert(rename(swap, path) == 0);
#endif
    media_set_times(path, MEDIA_TIME(2));
    assert(!media_check(path, record, NK_SOURCE_MEDIA_DISPLAY, &hashed, error, sizeof(error)));
    assert(hashed >= 1u);
    assert(strstr(error, "Source executable revision changed") != NULL);
    assert(!media_check(path, record, NK_SOURCE_MEDIA_FULL, &hashed, error, sizeof(error)));
    assert(strstr(error, "Source executable revision changed") != NULL);

    /* Only the times change: a screen hashes again, and the image still matches. */
    media_write(path, good, MEDIA_IMAGE_SIZE);
    media_set_times(path, MEDIA_TIME(3));
    assert(media_check(path, record, NK_SOURCE_MEDIA_DISPLAY, &hashed, error, sizeof(error)));
    assert(hashed == 2u);
    media_set_times(path, MEDIA_TIME(4));
    assert(media_check(path, record, NK_SOURCE_MEDIA_DISPLAY, &hashed, error, sizeof(error)));
    assert(hashed == 2u);

    (void)remove(path);
    free(good);
    free(other);
}

int main(void) {
    native_test_create_root("core-catalog");
    native_test_isolate_user_data_roots();
    native_test_assert_cache_root_isolated();
    native_test_assert_config_root_isolated();

#ifdef NK_LIBRARY_TEST_SEAMS
    test_library_failed_save();
    test_library_incomplete_read();
#endif
    test_library_long_paths();
    test_nk_library_init_and_null_guards();
    test_nk_library_add_update_remove_bounds();
    test_nk_library_save_load_escaping_and_samples();
    test_nk_library_last_played_escaped();
    test_nk_library_only_holds_utf8();
    test_nk_library_full_library_round_trip();
    test_nk_library_null_path_default_routing();
    test_nk_library_corrupt_load_and_backup_recovery();
    test_nk_library_commit_keeps_other_writers_titles();
    test_nk_library_lock_has_one_holder();
    test_nk_library_overlong_field_cut_cleanly();
    test_nk_library_partial_backup_without_primary();
    test_nk_library_unreadable_primary_kept();
    test_nk_library_refused_is_not_missing();
    test_nk_library_default_path_too_long();
#if !defined(_WIN32) && !defined(_WIN64)
    test_nk_library_save_refuses_unsynced_file();
#endif
    test_nk_font_classify_verdict();
    test_nk_font_import_keeps_an_unreadable_list();
    test_nk_font_import_refuses_a_damaged_list();
#if !defined(_WIN32) && !defined(_WIN64)
    test_nk_font_import_refuses_an_unsynced_font();
#endif
    test_source_media_display_memo_and_full_check();

    /* Catalog SIZE is deliberately not asserted here. It is a literal that every
       new public title has to come back and edit, and it never caught anything:
       tools/title_catalog_codegen.py --verify and the codegen drift test already
       prove the catalog matches assets/titles/ exactly. What the native side can
       usefully check is that the table it compiled is internally coherent. */
    printf("[NATIVE_TEST] Verifying public title catalog integrity...\n");
    assert(nk_title_catalog_count > 0);
    for (int i = 0; i < nk_title_catalog_count; i++) {
        const NkTitleEntry *e = &nk_title_catalog_entries[i];
        assert(e->id != NULL && e->id[0] != '\0');
        assert(e->game_name != NULL && e->game_name[0] != '\0');
        assert(e->display_name != NULL && e->display_name[0] != '\0');
        assert(e->primary_disc_id != NULL && e->primary_disc_id[0] != '\0');
        /* Every disc id resolves, and resolves to THIS entry. Two entries sharing
           a disc id used to be reachable: unassigned synthetic titles all shared a
           "TEST00000" sentinel, so lookup silently returned whichever came first. */
        NkTitleEntrySnapshot by_disc = {0};
        NkTitleEntrySnapshot by_id = {0};
        assert(nk_title_catalog_find_by_disc_id(e->primary_disc_id, &by_disc));
        assert(nk_title_catalog_find_by_id(e->id, &by_id));
        assert(strcmp(by_disc.entry.id, e->id) == 0);
        assert(strcmp(by_id.entry.id, e->id) == 0);
        nk_title_catalog_snapshot_release(&by_disc);
        nk_title_catalog_snapshot_release(&by_id);
    }

    printf("[NATIVE_TEST] Verifying public source-owned title lookups...\n");
    NkTitleEntrySnapshot t_synth1 = {0};
    assert(nk_title_catalog_find_by_disc_id("TEST00001", &t_synth1));
    assert(strcmp(t_synth1.entry.id, "synthetic-allegrex-v1") == 0);
    assert(t_synth1.entry.kind == NK_TITLE_KIND_SYNTHETIC);

    NkTitleEntrySnapshot t_p5 = {0};
    assert(nk_title_catalog_find_by_disc_id("TEST00005", &t_p5));
    assert(strcmp(t_p5.entry.id, "pspdev-phase5-v1") == 0);
    assert(t_p5.entry.kind == NK_TITLE_KIND_SYNTHETIC);

    NkTitleEntrySnapshot t_synth2 = {0};
    assert(nk_title_catalog_find_by_disc_id("TEST00002", &t_synth2));
    assert(strcmp(t_synth2.entry.id, "synthetic-title2-v1") == 0);

    /* The display fixture is the one public title built under the layout
       src/core/nk_launch.c can actually resolve, so its addresses are load
       bearing for the launch path, not just for the catalog. */
    NkTitleEntrySnapshot t_disp = {0};
    assert(nk_title_catalog_find_by_disc_id("TEST00006", &t_disp));
    assert(strcmp(t_disp.entry.id, "display-smoke-v1") == 0);
    assert(t_disp.entry.kind == NK_TITLE_KIND_SYNTHETIC);
    assert(strcmp(t_disp.entry.game_name, "display-smoke") == 0);
    assert(t_disp.entry.executable_base == 0x08810000u);
    assert(t_disp.entry.executable_entry == 0x08810000u);

    /* Verify normalization (hyphens/spaces) */
    NkTitleEntrySnapshot normalized = {0};
    assert(nk_title_catalog_find_by_disc_id("test-00001", &normalized));
    assert(strcmp(normalized.entry.id, t_synth1.entry.id) == 0);
    nk_title_catalog_snapshot_release(&normalized);
    assert(nk_title_catalog_find_by_disc_id("  TEST_00005  ", &normalized));
    assert(strcmp(normalized.entry.id, t_p5.entry.id) == 0);
    nk_title_catalog_snapshot_release(&normalized);

    printf("[NATIVE_TEST] Verifying the public HST manifest is the one catalogued retail title...\n");
    NkTitleEntrySnapshot t_hst = {0};
    assert(nk_title_catalog_find_by_disc_id("UCUS98701", &t_hst));
    assert(strcmp(t_hst.entry.id, "hst-ucus98701-v1") == 0);
    assert(t_hst.entry.kind == NK_TITLE_KIND_RETAIL);
    assert(strcmp(t_hst.entry.codegen_profile, "hst") == 0);
    assert(strcmp(t_hst.entry.hle_profile, "hst-current") == 0);
    nk_title_catalog_snapshot_release(&t_hst);

    printf("[NATIVE_TEST] Verifying other retail IDs are NOT present in public catalog...\n");
    NkTitleEntrySnapshot missing = {0};
    assert(!nk_title_catalog_find_by_disc_id("UCES01402", &missing));
    assert(!nk_title_catalog_find_by_disc_id("ULUS99999", &missing));

    printf("[NATIVE_TEST] Verifying in-memory private overlay registration...\n");
    NkTitleEntry private_overlay;
    memset(&private_overlay, 0, sizeof(private_overlay));
    private_overlay.id = "private-local-test-v1";
    private_overlay.display_name = "Local Acceptance Private Title";
    private_overlay.kind = NK_TITLE_KIND_RETAIL;
    private_overlay.primary_disc_id = "UCES01402";

    /* Before registration: NULL */
    assert(!nk_title_catalog_find_by_disc_id("UCES01402", &missing));

    /* Register overlay */
    nk_title_catalog_register_overlay(&private_overlay);
    NkTitleEntrySnapshot found_ov = {0};
    NkTitleEntrySnapshot found_ov_by_id = {0};
    assert(nk_title_catalog_find_by_disc_id("UCES-01402", &found_ov));
    assert(strcmp(found_ov.entry.id, "private-local-test-v1") == 0);
    assert(nk_title_catalog_find_by_id("private-local-test-v1",
                                       &found_ov_by_id));
    assert(strcmp(found_ov_by_id.entry.id, found_ov.entry.id) == 0);

    /* Clear overlay */
    nk_title_catalog_clear_overlay();
    assert(strcmp(found_ov.entry.display_name,
                  "Local Acceptance Private Title") == 0);
    assert(!nk_title_catalog_find_by_disc_id("UCES01402", &missing));
    assert(!nk_title_catalog_find_by_id("private-local-test-v1", &missing));

    printf("[NATIVE_TEST] Verifying library in-memory operations...\n");
    static NkLibrary lib;  /* too large for the stack (NK_MAX_GAMES) */
    nk_library_init(&lib);
    assert(nk_library_count(&lib) == 0);

    NkGameEntry g1;
    memset(&g1, 0, sizeof(g1));
    snprintf(g1.disc_id, sizeof(g1.disc_id), "TEST00001");
    snprintf(g1.title_name, sizeof(g1.title_name), "%s", t_synth1.entry.display_name);
    snprintf(g1.title_id, sizeof(g1.title_id), "%s", t_synth1.entry.id);
    g1.status = NK_STATUS_VERIFIED;
    g1.is_prepared = true;

    assert(nk_library_add_or_update(&lib, &g1) == NK_OK);
    assert(nk_library_count(&lib) == 1);
    assert(nk_library_find_by_disc_id(&lib, "TEST00001") != NULL);

    assert(nk_library_remove(&lib, "TEST00001") == NK_OK);
    assert(nk_library_count(&lib) == 0);

    printf("[NATIVE_TEST] Verifying structured data directory routing...\n");
    char path_buf[512];
    assert(nk_platform_get_path(NK_PATH_CONFIG, path_buf, sizeof(path_buf)));
    assert(strlen(path_buf) > 0 && nk_platform_dir_exists(path_buf));

    assert(nk_platform_get_path(NK_PATH_DATA, path_buf, sizeof(path_buf)));
    assert(strlen(path_buf) > 0 && nk_platform_dir_exists(path_buf));

    assert(nk_platform_get_path(NK_PATH_CACHE, path_buf, sizeof(path_buf)));
    assert(strlen(path_buf) > 0 && nk_platform_dir_exists(path_buf));

    assert(nk_platform_get_path(NK_PATH_LOGS, path_buf, sizeof(path_buf)));
    assert(strlen(path_buf) > 0 && nk_platform_dir_exists(path_buf));

    assert(nk_platform_get_path(NK_PATH_SAVES, path_buf, sizeof(path_buf)));
    assert(strlen(path_buf) > 0 && nk_platform_dir_exists(path_buf));

    printf("[NATIVE_TEST] Verifying Unicode directory & file handling...\n");
    char cache_dir[512];
    assert(nk_platform_get_path(NK_PATH_CACHE, cache_dir, sizeof(cache_dir)));

    /* Test 1: Japanese characters (日本語) */
    char u_jp[600];
    snprintf(u_jp, sizeof(u_jp), "%s%c%s", cache_dir, nk_platform_path_separator(), "テスト_日本語_ディレクトリ");
    assert(nk_platform_mkdir_p(u_jp));
    assert(nk_platform_dir_exists(u_jp));

    /* Test 2: Latin accents and spaces */
    char u_latin[600];
    snprintf(u_latin, sizeof(u_latin), "%s%c%s", cache_dir, nk_platform_path_separator(), "Carpeta con Espacios y Acentos áéíóú");
    assert(nk_platform_mkdir_p(u_latin));
    assert(nk_platform_dir_exists(u_latin));

    /* Test 3: Emoji directory */
    char u_emoji[600];
    snprintf(u_emoji, sizeof(u_emoji), "%s%c%s", cache_dir, nk_platform_path_separator(), "🎮_PSP_Game_Directory");
    assert(nk_platform_mkdir_p(u_emoji));
    assert(nk_platform_dir_exists(u_emoji));

    /* Test 4: File existence in Unicode directory */
    char u_file[700];
    snprintf(u_file, sizeof(u_file), "%s%c%s", u_jp, nk_platform_path_separator(), "テスト_file.txt");
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wfile[1024];
    MultiByteToWideChar(CP_UTF8, 0, u_file, -1, wfile, 1024);
    FILE *f_uni = _wfopen(wfile, L"wb");
#else
    FILE *f_uni = fopen(u_file, "wb");
#endif
    assert(f_uni != NULL);
    const char test_data[] = "Unicode content check 12345";
    fwrite(test_data, 1, sizeof(test_data), f_uni);
    fclose(f_uni);

    assert(nk_platform_file_exists(u_file));
    assert(nk_platform_get_file_size(u_file) == (int64_t)sizeof(test_data));

    printf("[NATIVE_TEST] Verifying nk_platform_get_file_size edge cases...\n");
    /* NULL path returns -1 */
    assert(nk_platform_get_file_size(NULL) == -1);

    /* Non-existent path returns -1 */
    char missing_file_path[700];
    snprintf(missing_file_path, sizeof(missing_file_path), "%s%c%s", cache_dir, nk_platform_path_separator(), "non_existent_file_12345.dat");
    assert(nk_platform_get_file_size(missing_file_path) == -1);

    /* Zero-byte file returns 0 */
    char zero_file_path[700];
    snprintf(zero_file_path, sizeof(zero_file_path), "%s%c%s", cache_dir, nk_platform_path_separator(), "zero_byte_file.dat");
    FILE *f_zero = nk_fopen_utf8(zero_file_path, "wb");
    assert(f_zero != NULL);
    fclose(f_zero);
    assert(nk_platform_get_file_size(zero_file_path) == 0);

    printf("[NATIVE_TEST] ALL CORE NATIVE C TESTS PASSED SUCCESSFULLY!\n");
    nk_title_catalog_snapshot_release(&found_ov);
    nk_title_catalog_snapshot_release(&found_ov_by_id);
    nk_title_catalog_snapshot_release(&t_synth1);
    nk_title_catalog_snapshot_release(&t_p5);
    nk_title_catalog_snapshot_release(&t_synth2);
    nk_title_catalog_snapshot_release(&t_disp);
    native_test_assert_real_config_untouched();
    return 0;
}
