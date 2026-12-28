// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors
//
// sdl3_headless.c: sdl3_headless.h's functions on pthreads and the monotonic clock, for the
// headless native selftests on a POSIX host without SDL3 (NK_HEADLESS_SDL3=1, mk/selftests.mk).
// Test-only: no production target links it. Each function keeps the documented SDL3 contract
// the selftests rely on: a mutex is recursive, a NULL object is ignored, a condition wait with a
// negative timeout waits forever and reports whether it was signalled, a detached thread frees
// itself when it ends, and the tick clock starts at its first read. What differs from SDL3 is
// said where it differs (thread priority, below).

#if !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1
#endif

#include "sdl3_headless.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(__linux__)
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

/* Every function is a weak definition, so a selftest that defines one itself (several define
 * SDL_GetTicksNS to drive time) keeps its own, as it does over the shared SDL3 library. */
#define NK_SDL3_SHIM __attribute__((weak))

/* ---- error string ----------------------------------------------------------------------- */

static _Thread_local char s_error[256];

static void set_error(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_error, sizeof s_error, fmt, ap);
    va_end(ap);
}

NK_SDL3_SHIM const char *SDL_GetError(void) { return s_error; }

/* ---- tick clock and delays -------------------------------------------------------------- */

static Uint64 monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (Uint64)ts.tv_sec * SDL_NS_PER_SECOND + (Uint64)ts.tv_nsec;
}

static pthread_once_t s_ticks_once = PTHREAD_ONCE_INIT;
static Uint64 s_ticks_start;
static void ticks_init(void) { s_ticks_start = monotonic_ns(); }

/* SDL_GetTicks reads this, not SDL_GetTicksNS: inside SDL3 the call does not go through the
 * exported name either, so a selftest that defines its own SDL_GetTicksNS (hle_thread_selftest
 * pins it at 0) still sees real milliseconds from SDL_GetTicks, as it does with SDL3. */
static Uint64 ticks_ns(void) {
    pthread_once(&s_ticks_once, ticks_init);
    return monotonic_ns() - s_ticks_start;
}

NK_SDL3_SHIM Uint64 SDL_GetTicksNS(void) { return ticks_ns(); }

NK_SDL3_SHIM Uint64 SDL_GetTicks(void) { return ticks_ns() / SDL_NS_PER_MS; }

/* Sleeps at least ns, resuming after a signal interrupts the sleep. */
static void sleep_ns(Uint64 ns) {
    struct timespec req, rem;
    req.tv_sec = (time_t)(ns / SDL_NS_PER_SECOND);
    req.tv_nsec = (long)(ns % SDL_NS_PER_SECOND);
    while (nanosleep(&req, &rem) != 0 && errno == EINTR) req = rem;
}

NK_SDL3_SHIM void SDL_DelayNS(Uint64 ns) { sleep_ns(ns); }

NK_SDL3_SHIM void SDL_Delay(Uint32 ms) { sleep_ns(SDL_MS_TO_NS(ms)); }

/* Sleeps to within a millisecond of the deadline, then yields until it has passed. */
NK_SDL3_SHIM void SDL_DelayPrecise(Uint64 ns) {
    const Uint64 deadline = monotonic_ns() + ns;
    for (;;) {
        const Uint64 now = monotonic_ns();
        if (now >= deadline) return;
        const Uint64 left = deadline - now;
        if (left > SDL_NS_PER_MS) sleep_ns(left - SDL_NS_PER_MS);
        else sched_yield();
    }
}

/* ---- atomic ints (sequentially consistent, as SDL3's are full barriers) ------------------ */

NK_SDL3_SHIM bool SDL_CompareAndSwapAtomicInt(SDL_AtomicInt *a, int oldval, int newval) {
    return __atomic_compare_exchange_n(&a->value, &oldval, newval, false,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

NK_SDL3_SHIM int SDL_SetAtomicInt(SDL_AtomicInt *a, int v) { return __atomic_exchange_n(&a->value, v, __ATOMIC_SEQ_CST); }

NK_SDL3_SHIM int SDL_GetAtomicInt(SDL_AtomicInt *a) { return __atomic_load_n(&a->value, __ATOMIC_SEQ_CST); }

NK_SDL3_SHIM int SDL_AddAtomicInt(SDL_AtomicInt *a, int v) { return __atomic_fetch_add(&a->value, v, __ATOMIC_SEQ_CST); }

/* ---- mutexes ---------------------------------------------------------------------------- */

struct SDL_Mutex { pthread_mutex_t m; };

NK_SDL3_SHIM SDL_Mutex *SDL_CreateMutex(void) {
    SDL_Mutex *mutex = calloc(1, sizeof *mutex);
    pthread_mutexattr_t attr;
    if (!mutex) { set_error("out of memory"); return NULL; }
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    const int rc = pthread_mutex_init(&mutex->m, &attr);
    pthread_mutexattr_destroy(&attr);
    if (rc != 0) { set_error("sdl3_headless: a new mutex could not be initialized (%s)", strerror(rc)); free(mutex); return NULL; }
    return mutex;
}

NK_SDL3_SHIM void SDL_LockMutex(SDL_Mutex *mutex) {
    if (!mutex) return;
    const int rc = pthread_mutex_lock(&mutex->m);
    if (rc != 0) { fprintf(stderr, "sdl3_headless: pthread_mutex_lock() failed: %s\n", strerror(rc)); abort(); }
}

NK_SDL3_SHIM bool SDL_TryLockMutex(SDL_Mutex *mutex) { return !mutex || pthread_mutex_trylock(&mutex->m) == 0; }

NK_SDL3_SHIM void SDL_UnlockMutex(SDL_Mutex *mutex) {
    if (!mutex) return;
    const int rc = pthread_mutex_unlock(&mutex->m);
    if (rc != 0) { fprintf(stderr, "sdl3_headless: pthread_mutex_unlock() failed: %s\n", strerror(rc)); abort(); }
}

NK_SDL3_SHIM void SDL_DestroyMutex(SDL_Mutex *mutex) {
    if (!mutex) return;
    pthread_mutex_destroy(&mutex->m);
    free(mutex);
}

/* ---- conditions (timed waits on the monotonic clock) ------------------------------------ */

struct SDL_Condition { pthread_cond_t c; };

NK_SDL3_SHIM SDL_Condition *SDL_CreateCondition(void) {
    SDL_Condition *cond = calloc(1, sizeof *cond);
    pthread_condattr_t attr;
    if (!cond) { set_error("out of memory"); return NULL; }
    pthread_condattr_init(&attr);
#if !defined(__APPLE__)
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
#endif
    const int rc = pthread_cond_init(&cond->c, &attr);
    pthread_condattr_destroy(&attr);
    if (rc != 0) { set_error("sdl3_headless: a new condition could not be initialized (%s)", strerror(rc)); free(cond); return NULL; }
    return cond;
}

NK_SDL3_SHIM void SDL_DestroyCondition(SDL_Condition *cond) {
    if (!cond) return;
    pthread_cond_destroy(&cond->c);
    free(cond);
}

NK_SDL3_SHIM void SDL_SignalCondition(SDL_Condition *cond) { if (cond) pthread_cond_signal(&cond->c); }

NK_SDL3_SHIM void SDL_BroadcastCondition(SDL_Condition *cond) { if (cond) pthread_cond_broadcast(&cond->c); }

NK_SDL3_SHIM void SDL_WaitCondition(SDL_Condition *cond, SDL_Mutex *mutex) {
    if (cond && mutex) pthread_cond_wait(&cond->c, &mutex->m);
}

NK_SDL3_SHIM bool SDL_WaitConditionTimeout(SDL_Condition *cond, SDL_Mutex *mutex, Sint32 timeoutMS) {
    if (!cond || !mutex) return true;
    if (timeoutMS < 0) { pthread_cond_wait(&cond->c, &mutex->m); return true; }
#if defined(__APPLE__)
    struct timespec rel;
    rel.tv_sec = timeoutMS / 1000;
    rel.tv_nsec = (long)(timeoutMS % 1000) * 1000000L;
    return pthread_cond_timedwait_relative_np(&cond->c, &mutex->m, &rel) != ETIMEDOUT;
#else
    const Uint64 deadline = monotonic_ns() + SDL_MS_TO_NS(timeoutMS);
    struct timespec abs;
    abs.tv_sec = (time_t)(deadline / SDL_NS_PER_SECOND);
    abs.tv_nsec = (long)(deadline % SDL_NS_PER_SECOND);
    int rc;
    do rc = pthread_cond_timedwait(&cond->c, &mutex->m, &abs); while (rc == EINTR);
    return rc != ETIMEDOUT;
#endif
}

/* ---- semaphores (a count under a mutex, so no platform sem_t is needed) ----------------- */

struct SDL_Semaphore {
    pthread_mutex_t m;
    pthread_cond_t c;
    Uint32 count;
};

NK_SDL3_SHIM SDL_Semaphore *SDL_CreateSemaphore(Uint32 initial_value) {
    SDL_Semaphore *sem = calloc(1, sizeof *sem);
    if (!sem) { set_error("out of memory"); return NULL; }
    pthread_mutex_init(&sem->m, NULL);
    pthread_cond_init(&sem->c, NULL);
    sem->count = initial_value;
    return sem;
}

NK_SDL3_SHIM void SDL_DestroySemaphore(SDL_Semaphore *sem) {
    if (!sem) return;
    pthread_cond_destroy(&sem->c);
    pthread_mutex_destroy(&sem->m);
    free(sem);
}

static bool semaphore_wait(SDL_Semaphore *sem, Sint32 timeoutMS);

/* An untimed wait returns only with a count taken; anything else is a broken stand-in, stopped by
 * name rather than left to surface as a scheduler or HLE selftest failure. */
NK_SDL3_SHIM void SDL_WaitSemaphore(SDL_Semaphore *sem) {
    if (!semaphore_wait(sem, -1)) {
        fprintf(stderr, "sdl3_headless: an untimed SDL_WaitSemaphore returned without a count\n");
        abort();
    }
}

NK_SDL3_SHIM bool SDL_TryWaitSemaphore(SDL_Semaphore *sem) { return semaphore_wait(sem, 0); }

NK_SDL3_SHIM bool SDL_WaitSemaphoreTimeout(SDL_Semaphore *sem, Sint32 timeoutMS) { return semaphore_wait(sem, timeoutMS); }

/* A negative timeout waits until the count is positive, 0 only tries, a positive one gives up
 * at the deadline. Returns whether the count was taken. */
static bool semaphore_wait(SDL_Semaphore *sem, Sint32 timeoutMS) {
    if (!sem) return true;
    const Uint64 deadline = timeoutMS > 0 ? monotonic_ns() + SDL_MS_TO_NS(timeoutMS) : 0;
    bool taken = false;
    pthread_mutex_lock(&sem->m);
    for (;;) {
        if (sem->count > 0) { sem->count--; taken = true; break; }
        if (timeoutMS == 0) break;
        if (timeoutMS < 0) { pthread_cond_wait(&sem->c, &sem->m); continue; }
        const Uint64 now = monotonic_ns();
        if (now >= deadline) break;
        /* The default condition clock is CLOCK_REALTIME: wait in steps that cannot overshoot. */
        const Uint64 step = deadline - now < SDL_NS_PER_MS ? deadline - now : SDL_NS_PER_MS;
        struct timespec abs;
        clock_gettime(CLOCK_REALTIME, &abs);
        const Uint64 when = (Uint64)abs.tv_sec * SDL_NS_PER_SECOND + (Uint64)abs.tv_nsec + step;
        abs.tv_sec = (time_t)(when / SDL_NS_PER_SECOND);
        abs.tv_nsec = (long)(when % SDL_NS_PER_SECOND);
        (void)pthread_cond_timedwait(&sem->c, &sem->m, &abs);
    }
    pthread_mutex_unlock(&sem->m);
    return taken;
}

NK_SDL3_SHIM void SDL_SignalSemaphore(SDL_Semaphore *sem) {
    if (!sem) return;
    pthread_mutex_lock(&sem->m);
    sem->count++;
    pthread_cond_signal(&sem->c);
    pthread_mutex_unlock(&sem->m);
}

NK_SDL3_SHIM Uint32 SDL_GetSemaphoreValue(SDL_Semaphore *sem) {
    if (!sem) return 0;
    pthread_mutex_lock(&sem->m);
    const Uint32 value = sem->count;
    pthread_mutex_unlock(&sem->m);
    return value;
}

/* ---- threads ---------------------------------------------------------------------------- */

enum { THREAD_DONE = 1, THREAD_DETACHED = 2 };

struct SDL_Thread {
    pthread_t handle;
    SDL_ThreadFunction fn;
    void *data;
    int status;
    int state;            /* THREAD_DONE | THREAD_DETACHED, set atomically */
    char name[16];        /* the longest name a Linux thread can carry */
};

/* The tests use static TLS IDs and create all workers through SDL_CreateThread.
 * Keep one binding per ID per worker, including the destructor from the last set. */
typedef struct Binding {
    SDL_TLSID *id;
    void *value;
    SDL_TLSDestructorCallback destroy;
    struct Binding *next;
} Binding;
static _Thread_local Binding *bindings;
static _Thread_local bool worker;

NK_SDL3_SHIM bool SDL_IsMainThread(void) { return !worker; }

NK_SDL3_SHIM bool SDL_SetTLS(SDL_TLSID *id, const void *value, SDL_TLSDestructorCallback destroy) {
    if (!id) return false;
    Binding *b = bindings;
    while (b && b->id != id) b = b->next;
    if (!b) {
        b = malloc(sizeof *b);
        if (!b) { set_error("out of memory"); return false; }
        b->id = id;
        b->next = bindings;
        bindings = b;
    }
    b->value = (void *)value;
    b->destroy = destroy;
    return true;
}

static void *thread_main(void *arg) {
    worker = true;
    SDL_Thread *thread = arg;
#if defined(__linux__)
    if (thread->name[0]) pthread_setname_np(pthread_self(), thread->name);
#endif
    thread->status = thread->fn(thread->data);
    while (bindings) {
        Binding *b = bindings;
        bindings = b->next;
        if (b->destroy) b->destroy(b->value);
        free(b);
    }
    /* Whichever of the end and SDL_DetachThread comes second frees a detached thread. */
    if (__atomic_fetch_or(&thread->state, THREAD_DONE, __ATOMIC_ACQ_REL) & THREAD_DETACHED) free(thread);
    return NULL;
}

NK_SDL3_SHIM SDL_Thread *SDL_CreateThread(SDL_ThreadFunction fn, const char *name, void *data) {
    SDL_Thread *thread = calloc(1, sizeof *thread);
    if (!thread) { set_error("out of memory"); return NULL; }
    thread->fn = fn;
    thread->data = data;
    if (name) snprintf(thread->name, sizeof thread->name, "%s", name);
    const int rc = pthread_create(&thread->handle, NULL, thread_main, thread);
    if (rc != 0) { set_error("sdl3_headless: a new thread could not be started (%s)", strerror(rc)); free(thread); return NULL; }
    return thread;
}

NK_SDL3_SHIM void SDL_WaitThread(SDL_Thread *thread, int *status) {
    if (!thread) {
        if (status) *status = -1; /* as SDL3 reports a NULL thread */
        return;
    }
    pthread_join(thread->handle, NULL);
    if (status) *status = thread->status;
    free(thread);
}

NK_SDL3_SHIM void SDL_DetachThread(SDL_Thread *thread) {
    if (!thread) return;
    pthread_detach(thread->handle);
    if (__atomic_fetch_or(&thread->state, THREAD_DETACHED, __ATOMIC_ACQ_REL) & THREAD_DONE) free(thread);
}

NK_SDL3_SHIM SDL_ThreadID SDL_GetCurrentThreadID(void) { return (SDL_ThreadID)(uintptr_t)pthread_self(); }

/* On Linux, as SDL3 does there first, the calling thread's nice value: 19, 0, -10 or -20. An
 * ordinary session refuses the two raised values, and the refusal is reported, as by SDL3. This
 * shim does not then ask rtkit, and TIME_CRITICAL takes no realtime policy: no selftest that may
 * use it needs either. Elsewhere it changes nothing and reports that. */
NK_SDL3_SHIM bool SDL_SetCurrentThreadPriority(SDL_ThreadPriority priority) {
#if defined(__linux__)
    int nice_value = 0;
    switch (priority) {
    case SDL_THREAD_PRIORITY_LOW: nice_value = 19; break;
    case SDL_THREAD_PRIORITY_NORMAL: nice_value = 0; break;
    case SDL_THREAD_PRIORITY_HIGH: nice_value = -10; break;
    case SDL_THREAD_PRIORITY_TIME_CRITICAL: nice_value = -20; break;
    }
    if (setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), nice_value) < 0) {
        set_error("sdl3_headless: the thread's nice value could not be set to %d (%s)", nice_value,
                  strerror(errno));
        return false;
    }
    return true;
#else
    (void)priority;
    set_error("the headless SDL3 test shim does not set thread priorities on this host");
    return false;
#endif
}

/* ---- video ------------------------------------------------------------------------------ */

NK_SDL3_SHIM const char *SDL_GetCurrentVideoDriver(void) { return NULL; }
