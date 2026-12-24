/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The corpus's SDL program (#5678): one green rectangle on a dark blue screen for ten seconds, then
 * the program ends. Opening the screen is the point: SDL then starts a thread that asks for the
 * headphone remote's key (sceHprmPeekCurrentKey) about 60 times a second. */

#include <SDL.h>

int main(int argc, char *argv[]) {
    (void)argc;
    (void)argv;
    if (SDL_Init(SDL_INIT_VIDEO) != 0) return 1;
    SDL_Window *window = SDL_CreateWindow("SDL rectangle", 0, 0, 480, 272, 0);
    SDL_Renderer *renderer = window ? SDL_CreateRenderer(window, -1, SDL_RENDERER_PRESENTVSYNC) : NULL;
    if (!renderer) return 1;
    const SDL_Rect rectangle = {160, 86, 160, 100};
    for (int frame = 0; frame < 600; frame++) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {}
        SDL_SetRenderDrawColor(renderer, 16, 24, 64, 255);
        SDL_RenderClear(renderer);
        SDL_SetRenderDrawColor(renderer, 32, 200, 80, 255);
        SDL_RenderFillRect(renderer, &rectangle);
        SDL_RenderPresent(renderer);
    }
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
