// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

/* The GE thread (#4276): one host thread that runs a display list's commands beside the guest,
 * behind the developer switch SR_GE_THREAD=1. Off by default.
 *
 * This module moves only ge.c's ge_run_list_until to another thread. The list queue, the
 * callbacks and everything else the guest is told stay with hle_ge.c on the runtime thread, the
 * one that runs guest code; every function here except the thread's own body is called there.
 *
 * One list is open on the thread at a time. ge_thread_open hands it over with its first stall
 * address, ge_thread_fence hands on each later one (sceGeListUpdateStallAddr), and the thread runs
 * to each in the order given, one ge_run_list_until call per stall address, as the synchronous
 * path makes them. A run that ends the list (END), names a fault or owes the guest a signal
 * handler call closes it: nothing more runs until ge_thread_take gives the runtime thread the
 * result, with the stall addresses the list did not reach.
 *
 * Between two commands of the runtime thread the GE has one owner (ge_shared.h, ge_thread_gate):
 * the thread while it has work, the runtime thread from the return of ge_thread_wait on. */
#ifndef GE_THREAD_H
#define GE_THREAD_H

#include <stdint.h>
#include <stdio.h>

#include "ge_shared.h"
#include "recomp.h"

/* What one run of a list left for the runtime thread, however it was run. */
typedef struct GeRunOutcome {
    uint32_t next;               /* what ge_run_list returned: 0 at the END, else where it stopped */
    int stopped;                 /* it stopped early (ge_run_list_until), not at a stall address */
    int suspended;               /* it stopped after a SIGNAL whose handler comes first */
    GeSignalState signal;
    int faulted;                 /* `fault` names why it cannot go on */
    unsigned dispatches;         /* signal handler calls owed, in list order */
    GeSignalDispatch dispatch[GE_SIGNAL_DISPATCH_MAX];
    char fault[160];
} GeRunOutcome;
/* Take from ge.c what the run that just returned `next` left. On the thread that ran it. */
void ge_run_outcome_take(GeRunOutcome *out, uint32_t next, int stopped);

/* A stall address (0: none, run to the END), with the guest time and bus clock it was given at:
 * the SR_GE_TIMING model charges the work up to it from then (hle_ge.c ge_timing_add_clk). */
typedef struct GeThreadFence {
    uint32_t stall;
    uint32_t bus_mhz;
    uint64_t now_ns;
} GeThreadFence;

typedef struct GeThreadList {
    uint32_t pc;
    int resume;                  /* as ge_run_list's */
    uint32_t signal_stacks;      /* g_ge_signal_stack_limit */
    uint32_t signal_handler;     /* g_ge_signal_handler */
    GeSignalState signal;
    int timing;                  /* the SR_GE_TIMING model is on */
    uint64_t busy_until_ns;      /* its timeline when the list was handed over */
    GeThreadFence first;
} GeThreadList;

enum { GE_THREAD_FENCES = 64 };

typedef struct GeThreadResult {
    GeRunOutcome run;            /* the last run's */
    uint32_t stall;              /* the stall address it ran to */
    uint64_t busy_until_ns;
    unsigned left;               /* stall addresses it did not reach, in order */
    uint32_t left_stall[GE_THREAD_FENCES];
} GeThreadResult;

/* Counters of the whole run. */
typedef struct GeThreadStats {
    unsigned long long lists;    /* lists, or later parts of one, handed over */
    unsigned long long runs;     /* ge_run_list_until calls made */
    unsigned long long run_ns;   /* host time inside them */
    unsigned long long waits[GE_THREAD_WAIT_COUNT];     /* waits of the runtime thread */
    unsigned long long wait_ns[GE_THREAD_WAIT_COUNT];   /* and for how long */
} GeThreadStats;

/* Start the thread, once. 0: this build or host has none, said once; run the list yourself. */
int  ge_thread_start(void);
/* Hand a list over. None may be open. */
void ge_thread_open(const GeThreadList *list);
/* Hand the open list its next stall address: 1. 0: the list closed first; take its result. -1: the
 * queue of GE_THREAD_FENCES is full; wait for room (ge_thread_wait_room_step). Never waits. */
int  ge_thread_fence(const GeThreadFence *fence);
/* The open list closed: its result waits to be taken. Never waits. */
int  ge_thread_closed(void);
/* The thread has nothing to do: no open list, a closed one, or one stopped at its last stall
 * address. Never waits. */
int  ge_thread_quiet(void);
/* Wait until ge_thread_quiet. The GE belongs to the runtime thread from then on. */
void ge_thread_wait(GeThreadWait why);
/* ge_thread_wait for at most about a millisecond; returns ge_thread_quiet. */
int  ge_thread_wait_step(GeThreadWait why);
/* As ge_thread_wait_step, but until the queue has room for a stall address or the list closed. */
int  ge_thread_wait_room_step(GeThreadWait why);
/* Wait, give the list's result and close it. */
void ge_thread_take(GeThreadResult *out);

void ge_thread_stats(GeThreadStats *out);
/* The run's summary as one line; nothing when no list was handed over. */
void ge_thread_report(FILE *out);

#endif /* GE_THREAD_H */
