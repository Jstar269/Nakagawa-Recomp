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
static uint8_t *s_before;

static void check_before(void) {
    if (!s_before) s_before = (uint8_t *)malloc(SR_GUEST_RAM_SIZE);
    if (!s_before) {
        fprintf(stderr, "PORT_CHECK_UNAVAILABLE: no memory for a copy of guest memory\n");
        exit(2);
    }
    memcpy(s_before, g_mem, SR_GUEST_RAM_SIZE);
}

static void check_after(const char *where) {
    if (memcmp(s_before, g_mem, SR_GUEST_RAM_SIZE) == 0) return;
    uint32_t at = 0u;
    while (s_before[at] == g_mem[at]) at++;
    fprintf(stderr, "PORT_WROTE_GUEST_MEMORY: the port's code changed guest memory at offset 0x%08x during "
                    "%s; the events are read-only\n", (unsigned)at, where);
    fflush(stderr);
    exit(1);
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
        snprintf(event.name, sizeof event.name, "%s", length > room ? name + (length - room) : name);
    }
    for (unsigned i = 0; i < s_listener_count; i++) {
        /* A copy each: what one listener does to it, the next one doesn't see. */
        PortCall call = { s_listeners[i].listener, s_listeners[i].user, event };
        check_before();
        sr_coro_call_on_thread_stack(run_listener, &call);
        check_after("an event");
    }
}
