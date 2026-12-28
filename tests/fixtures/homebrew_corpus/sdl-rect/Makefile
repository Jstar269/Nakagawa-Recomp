# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors
#
# The corpus's SDL program (main.c, #5678), built with the SDL 2 of the pinned PSPDEV release:
#   python tools/homebrew_corpus.py build sdl-rect --pspdev /usr/local/pspdev --out build/sdl_rect.elf

TARGET = sdl_rect
OBJS = main.o

SDL_CONFIG = $(shell psp-config --psp-prefix)/bin/sdl2-config

CFLAGS = -O2 -G0 -Wall $(shell $(SDL_CONFIG) --cflags)
CXXFLAGS = $(CFLAGS) -fno-exceptions -fno-rtti
ASFLAGS = $(CFLAGS)

LIBS = $(shell $(SDL_CONFIG) --libs)

PSP_EBOOT_TITLE = SDL Rectangle

PSPSDK = $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build.mak
