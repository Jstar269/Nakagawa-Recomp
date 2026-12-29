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
    return LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
}

/* mk/pipeline.mk sets NK_SDL_STARTUP_GAME for a game's link. */
#ifdef NK_SDL_STARTUP_GAME
#define STARTUP_REPAIR NK_SDL_REPAIR_GAME
#else
#define STARTUP_REPAIR NK_SDL_REPAIR
#endif

/* GNU ld doesn't list dlltool's descriptor in the PE delay directory. Resolve
   the linked functions by name now, so an incomplete DLL fails before use. */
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

static void startup_error(const char *message, int status) {
    const char *hidden = getenv("SR_WINDOW_HIDDEN");
    fprintf(stderr, "%s\n", message);
    fflush(stderr);
    if (!hidden || !*hidden || !strcmp(hidden, "0"))
        MessageBoxA(NULL, message, NK_APP_NAME, MB_OK | MB_ICONERROR);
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
