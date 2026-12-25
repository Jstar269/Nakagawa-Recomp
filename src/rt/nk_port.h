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
 * change without notice; a build with NK_PORT_CHECK=1 stops a listener that writes to guest memory.
 */
#ifndef NK_PORT_H
#define NK_PORT_H

#include <stdint.h>

/* Goes up when something here changes so that a port has to look at its code. New event kinds and new
 * fields at the end of a struct don't raise it. */
#define NK_PORT_API_VERSION 1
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
    NK_PORT_PLAYER_DELETED,
    NK_PORT_PROGRAM_REPLACED     /* the game started another program in its place (sceKernelLoadExec):
                                  * address is its entry, name the end of its path, and what the first
                                  * one had is gone, told one by one or not */
} NkPortEventKind;

/* What happened, told after the runtime has done it. */
typedef struct {
    uint32_t size;               /* of this struct: a later version may add fields at the end */
    uint32_t kind;               /* NkPortEventKind; skip one you don't know */
    uint32_t address;            /* guest address of what the kind names */
    uint32_t bytes;              /* how much guest memory it covers; 0 when that says nothing */
    char name[64];               /* the module's or overlay's file name, its last 63 bytes when it is
                                  * longer; empty for movies */
} NkPortEvent;

/* Called on the thread that runs the game, inside the call that made the event, so keep it short.
 * `event` is a copy for this one call. */
typedef void (*NkPortListener)(const NkPortEvent *event, void *user);

typedef struct {
    uint32_t size;               /* of this struct */
    uint32_t api;                /* NK_PORT_API_VERSION */
    /* Adds a listener for every event from now on, in the order they are added. 0 when there is no
     * room (NK_PORT_LISTENERS_MAX) or outside nk_port_start. */
    int (*listen)(NkPortListener listener, void *user);
} NkPort;
#define NK_PORT_LISTENERS_MAX 8

/* The port writes this one. It runs once, right before the game's first thread, and never in a run
 * that doesn't start the game. Anything but 0 ends the run by name. */
int nk_port_start(const NkPort *port);

/* ---- the runtime's side; not for a port ------------------------------------------------------- */

#ifdef NK_PORT_API
int nk_port_run_start(void);     /* driver.c: 0, or what nk_port_start gave */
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
