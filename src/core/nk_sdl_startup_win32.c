/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#if defined(_WIN32) || defined(_WIN64)

/* Linked only into the MinGW player and games. Check before either uses SDL,
   while a caller's standard error is still open. */
#include "nk_launch.h"
#include "backend/nk_ui_sdlr.h"
#include <windows.h>
#include <delayimp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static HMODULE load_beside_program(const wchar_t *name) {
    wchar_t path[32768];
    DWORD length = GetModuleFileNameW(NULL, path, 32768);
    if (!length || length >= 32768) return NULL;
    wchar_t *leaf = wcsrchr(path, L'\\');
    if (!leaf || (size_t)(leaf + 1 - path) + wcslen(name) >= 32768) return NULL;
    wcscpy(leaf + 1, name);
    /* For a damaged file Windows would show a box of its own first. */
    DWORD mode = GetThreadErrorMode();
    SetThreadErrorMode(mode | SEM_FAILCRITICALERRORS, NULL);
    HMODULE library = LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    SetThreadErrorMode(mode, NULL);
    return library;
}

/* mk/pipeline.mk sets NK_SDL_STARTUP_GAME for a game's link. */
#ifdef NK_SDL_STARTUP_GAME
#define STARTUP_REPAIR NK_SDL_REPAIR_GAME
#else
#define STARTUP_REPAIR NK_SDL_REPAIR
#endif

/* Resolve the linked functions by name now, so an incomplete DLL fails before
   use. The descriptor comes by its symbol: only a newer GNU ld also lists it in
   the PE delay directory. */
static bool bind_sdl(HMODULE library) {
    extern IMAGE_DOS_HEADER __ImageBase;
    extern const ImgDelayDescr __DELAY_IMPORT_DESCRIPTOR_sdl_a;
    const ImgDelayDescr *desc = &__DELAY_IMPORT_DESCRIPTOR_sdl_a;
    BYTE *base = (BYTE *)&__ImageBase;
    const IMAGE_THUNK_DATA *name = (const void *)(base + desc->rvaINT);
    FARPROC *slot = (void *)(base + desc->rvaIAT);
    for (; name->u1.AddressOfData; ++name, ++slot) {
        const IMAGE_IMPORT_BY_NAME *entry = (const void *)(base + name->u1.AddressOfData);
        *slot = GetProcAddress(library, (const char *)entry->Name);
        if (!*slot) return false;
    }
    return true;
}

static bool env_set(const char *name) {
    const char *value = getenv(name);
    return value && *value && strcmp(value, "0") != 0;
}

static void startup_error(const char *message, int status) {
    bool box = !env_set("SR_WINDOW_HIDDEN");
#ifdef NK_SDL_STARTUP_GAME
    /* The launcher sets this for every game it starts and names the error on its own card, from
       the exit code. A box left open would run into its limit for a game's first event. */
    box = box && !env_set("SR_BOOT_EVENT_FILE");
#endif
    fprintf(stderr, "%s\n", message);
    fflush(stderr);
    if (box) MessageBoxA(NULL, message, NK_APP_NAME, MB_OK | MB_ICONERROR);
    exit(status);
}

static void __attribute__((constructor)) check_sdl(void) {
    HMODULE sdl = load_beside_program(L"SDL3.dll");
    if (!sdl || !bind_sdl(sdl))
        startup_error(NK_SDL_LOAD_ERROR STARTUP_REPAIR, NK_LAUNCH_EXIT_SDL);
    const char *const *names = nk_ui_ttf_symbols();
    if (names) {
        HMODULE ttf = load_beside_program(L"SDL3_ttf.dll");
        for (; *names; ++names) {
            if (!ttf || !GetProcAddress(ttf, *names))
                startup_error(NK_TTF_LOAD_ERROR STARTUP_REPAIR, NK_LAUNCH_EXIT_TTF);
        }
    }
}
#endif /* _WIN32 */
