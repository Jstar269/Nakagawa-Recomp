/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/*
 * nk_port.h - for the own code of a port of one game (#3400; docs/PORTING.md, "A port's own code").
 *
 * This is the only header of the runtime a port's C files may rely on. A port names its files with
 * NK_PORT_SOURCES and the version it was written for with NK_PORT_API; the build stops by name when
 * the two don't match. Without NK_PORT_SOURCES nothing of this is compiled into the runtime.
 *
 * The events are read-only. A listener gets a copy of plain values: no pointer into guest memory, no
 * registers and no way to answer, so nothing it does with an event reaches the game. The runtime's
 * other headers can be included, as they can in any C program, but they are not offered here and
 * change without notice; a build with NK_PORT_CHECK=1 stops a port that writes to guest memory (main
 * memory, video memory and the scratchpad) from its start function or a listener.
 *
 * A saved state is loaded by playing the run again from its start, so a port hears the events of
 * that replay again. When the game starts another program in its place (sceKernelLoadExec), no event
 * says so yet, and what the first program had can be gone without its own.
 */
#ifndef NK_PORT_H
#define NK_PORT_H

#include <stdint.h>

/* Goes up when something here changes so that a port has to look at its code. New event kinds and new
 * fields at the end of a struct don't raise it. */
#if !defined(NK_PORT_API) || NK_PORT_API != 1
#define NK_PORT_API_VERSION 2
#else
#define NK_PORT_API_VERSION 1
#endif
#if defined(NK_PORT_API) && NK_PORT_API != NK_PORT_API_VERSION
#error "NK_PORT_API_MISMATCH: this port was written for another version of nk_port.h"
#endif

typedef enum {
    NK_PORT_MODULE_LOADED = 1,   /* a module of the game with translated code is in memory */
    NK_PORT_MODULE_UNLOADED,     /* and gone again */
    NK_PORT_CODE_BOUND,          /* a code overlay the game read into memory runs from now on */
    NK_PORT_CODE_UNBOUND,        /* other bytes lie there now */
    NK_PORT_MOVIE_CREATED,       /* sceMpegCreate made a movie decoder; address is its handle's */
    NK_PORT_MOVIE_DELETED,       /* by sceMpegDelete, by sceMpegFinish or by a create at its place */
    NK_PORT_PLAYER_CREATED,      /* scePsmfPlayerCreate made a movie player */
    NK_PORT_PLAYER_DELETED
} NkPortEventKind;

/* What happened, told after the runtime has done it. */
typedef struct {
    uint32_t size;               /* of this struct: a later version may add fields at the end */
    uint32_t kind;               /* NkPortEventKind; skip one you don't know */
    uint32_t address;            /* guest address of what the kind names */
    uint32_t bytes;              /* how much guest memory it covers; 0 when that says nothing */
    char name[64];               /* the module's or overlay's file name in UTF-8; of a longer one the end,
                                  * at most 63 bytes, from a whole character on; empty for movies */
} NkPortEvent;

/* Called on the thread that runs the game, inside the call that made the event, so keep it short.
 * `event` is a copy for this one call. */
typedef void (*NkPortListener)(const NkPortEvent *event, void *user);

#if NK_PORT_API_VERSION >= 2
/* One short index, a scrolling card per page, and short lists to cycle with Confirm.
 * Text includes its terminator. Names fit a menu button, labels can wrap, values fit a row. */
#define NK_PORT_PAGES 8
#define NK_PORT_ROWS 16
#define NK_PORT_CHOICES 8
#define NK_PORT_NAME 24
#define NK_PORT_LABEL 64
#define NK_PORT_OPTION 24

typedef enum { NK_PORT_TEXT, NK_PORT_TOGGLE, NK_PORT_CHOICE, NK_PORT_NUMBER, NK_PORT_ACTION } NkPortKind;
typedef enum { NK_PORT_PAPER, NK_PORT_MUTED, NK_PORT_ACCENT, NK_PORT_INK } NkPortColour;

typedef struct {
    unsigned id;                 /* stable, nonzero, unique on this page */
    NkPortKind kind;
    char label[NK_PORT_LABEL];
    int value;                   /* default in, current value out */
    int min, max, step;          /* number only */
    unsigned count;              /* choice only, numbered from zero */
    char choices[NK_PORT_CHOICES][NK_PORT_OPTION];
} NkPortRow;

typedef struct {
    char name[NK_PORT_NAME];     /* one port per build, lower-case letters and digits */
    unsigned id;                 /* stable, nonzero, unique in this port */
    char title[NK_PORT_NAME];
    NkPortColour heading, text;  /* ink on the dark card is refused */
    unsigned count;
    NkPortRow rows[NK_PORT_ROWS];
    void (*changed)(unsigned page, unsigned row, int value); /* actions give zero */
} NkPortPage;
#endif

typedef struct {
    uint32_t size;               /* of this struct */
    uint32_t api;                /* NK_PORT_API_VERSION */
    /* Adds a listener for every event from now on, in the order they are added. 0 when there is no
     * room (NK_PORT_LISTENERS_MAX) or outside nk_port_start. */
    int (*listen)(NkPortListener listener, void *user);
#if NK_PORT_API_VERSION >= 2
    /* Only during start. NULL on success, otherwise the name logged for the refusal. */
    const char *(*page)(NkPortPage *page);
#endif
} NkPort;
#define NK_PORT_LISTENERS_MAX 8

/* The port writes this one. It runs once, right before the game's first thread, and never in a run
 * that doesn't start the game. Anything but 0 ends the run by name. Only a run with the scheduler
 * (--sched or --gui, as the game is played) can start a port: a direct run of the program ends with
 * PORT_NEEDS_SCHEDULER before the game's first instruction. */
int nk_port_start(const NkPort *port);

/* ---- the runtime's side; not for a port ------------------------------------------------------- */

#if defined(NK_PORT_API) && NK_PORT_API >= 2 && !defined(SR_LITE_PROFILE)
#define NK_PORT_MENU
unsigned nk_port_pages(const NkPortPage **pages);
const char *nk_port_change(unsigned index, int direction); /* flat row, -1/1 step or 0 Confirm */
#endif

#ifdef NK_PORT_API
int nk_port_run_start(void);     /* driver.c: 0, or what nk_port_start gave */
void nk_port_refuse_direct_run(void); /* driver.c: says why a run without the scheduler ends */
void nk_port_event(NkPortEventKind kind, uint32_t address, uint32_t bytes, const char *name);
#define NK_PORT_EVENT(kind, address, bytes, name) nk_port_event((kind), (address), (bytes), (name))
#else
#define NK_PORT_EVENT(kind, address, bytes, name) ((void)0)
#endif

/* Online, everyone plays the original game (#5841). What a port's own code does can't be checked, so a
 * build that has some never connects, in Online play or Local play (hle_network.c). */
#define NK_PORT_ONLINE_REFUSED_TEXT \
    "This version of the game has its own changes. Online, everyone plays the original game."

#endif /* NK_PORT_H */
