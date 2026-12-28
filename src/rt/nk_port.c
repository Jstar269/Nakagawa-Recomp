/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/*
 * nk_port.c - runs a port's start function and hands it the read-only events (nk_port.h, #3400).
 * Compiled only into a build that names NK_PORT_SOURCES (mk/runtime_sources.mk).
 */
#include "nk_port.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "recomp.h"
#include "sr_coro.h"

static struct { NkPortListener listener; void *user; } s_listeners[NK_PORT_LISTENERS_MAX];
static unsigned s_listener_count;
static int s_starting;

static int port_listen(NkPortListener listener, void *user) {
    if (!s_starting || !listener || s_listener_count == NK_PORT_LISTENERS_MAX) return 0;
    s_listeners[s_listener_count].listener = listener;
    s_listeners[s_listener_count].user = user;
    s_listener_count++;
    return 1;
}

#ifdef NK_PORT_CHECK
/* `make NK_PORT_CHECK=1`, for a port's author: guest memory is compared around each call into the
 * port. It costs a copy of guest memory each time, so it is no part of an ordinary build. */
static struct { uint32_t address, bytes; uint8_t *before; } s_checked[] = {
    { SR_RAM_BASE, SR_GUEST_RAM_SIZE, NULL },
    { SR_VRAM_CPU_BASE, 0x00200000u, NULL },   /* video memory; its other views show the same bytes */
    { 0x00010000u, 0x00004000u, NULL },        /* the scratchpad */
};
#define CHECKED_COUNT (sizeof s_checked / sizeof s_checked[0])

static void check_before(void) {
    for (size_t i = 0; i < CHECKED_COUNT; i++) {
        if (!s_checked[i].before) s_checked[i].before = (uint8_t *)malloc(s_checked[i].bytes);
        if (!s_checked[i].before) {
            fprintf(stderr, "PORT_CHECK_UNAVAILABLE: no memory for a copy of guest memory\n");
            exit(2);
        }
        memcpy(s_checked[i].before, SR_HOST(s_checked[i].address), s_checked[i].bytes);
    }
}

static void check_after(const char *where) {
    for (size_t i = 0; i < CHECKED_COUNT; i++) {
        const uint8_t *now = SR_HOST(s_checked[i].address);
        if (memcmp(s_checked[i].before, now, s_checked[i].bytes) == 0) continue;
        uint32_t at = 0u;
        while (s_checked[i].before[at] == now[at]) at++;
        fprintf(stderr, "PORT_WROTE_GUEST_MEMORY: the port's code changed guest memory at 0x%08x during %s; "
                        "the events are read-only\n", (unsigned)(s_checked[i].address + at), where);
        fflush(stderr);
        exit(1);
    }
}
#else
static void check_before(void) {}
static void check_after(const char *where) { (void)where; }
#endif

static void run_start(void *result) {
    const NkPort port = { sizeof port, NK_PORT_API_VERSION, port_listen };
    *(int *)result = nk_port_start(&port);
}

int nk_port_run_start(void) {
    int result = 1;
    fprintf(stderr, "PORT_CODE: this build has a port's own code (NK_PORT_API %d); it doesn't go online\n",
            NK_PORT_API_VERSION);
    s_starting = 1;
    check_before();
    sr_coro_call_on_thread_stack(run_start, &result);
    check_after("nk_port_start");
    s_starting = 0;
    if (result != 0)
        fprintf(stderr, "PORT_START_REFUSED: the port's nk_port_start gave %d; the game doesn't start\n", result);
    return result;
}

void nk_port_refuse_direct_run(void) {
    fprintf(stderr, "PORT_NEEDS_SCHEDULER: this build has a port's own code, and only a run with --sched or "
                    "--gui can start it; the game doesn't start\n");
}

typedef struct { NkPortListener listener; void *user; NkPortEvent event; } PortCall;

static void run_listener(void *call) {
    PortCall *c = (PortCall *)call;
    c->listener(&c->event, c->user);
}

void nk_port_event(NkPortEventKind kind, uint32_t address, uint32_t bytes, const char *name) {
    NkPortEvent event;
    memset(&event, 0, sizeof event);
    event.size = sizeof event;
    event.kind = (uint32_t)kind;
    event.address = address;
    event.bytes = bytes;
    if (name) {
        const size_t length = strlen(name), room = sizeof event.name - 1u;
        if (length > room) {
            name += length - room;
            while (((unsigned char)*name & 0xC0u) == 0x80u) name++;   /* the rest of a cut character */
        }
        snprintf(event.name, sizeof event.name, "%s", name);
    }
    for (unsigned i = 0; i < s_listener_count; i++) {
        /* A copy each: what one listener does to it, the next one doesn't see. */
        PortCall call = { s_listeners[i].listener, s_listeners[i].user, event };
        check_before();
        sr_coro_call_on_thread_stack(run_listener, &call);
        check_after("an event");
    }
}
