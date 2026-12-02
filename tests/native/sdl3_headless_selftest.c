// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors
//
// sdl3_headless_selftest.c: checks that sdl3_headless.c keeps the SDL3 contracts the headless
// selftests rely on (NK_HEADLESS_SDL3=1, mk/selftests.mk), so a stand-in that drifts from SDL3
// fails here by name rather than as a confusing failure in a scheduler or HLE selftest. Every
// headless selftest target runs it first. It includes <SDL3/SDL.h>, so it also checks that the
// generated forwarding headers reach the stand-in.

#if !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1 /* SIGWINCH and pthread_sigmask under -std=c11 */
#endif

#include <SDL3/SDL.h>

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

#if !defined(NK_SDL3_HEADLESS)
#error "sdl3_headless_selftest.c builds only against the headless stand-in (NK_HEADLESS_SDL3=1)"
#endif

static int s_checks;
static int s_failures;

#define CHECK(cond, what)                                                                      \
    do {                                                                                       \
        s_checks++;                                                                            \
        if (!(cond)) {                                                                         \
            s_failures++;                                                                      \
            fprintf(stderr, "FAIL: %s (%s:%d)\n", (what), __FILE__, __LINE__);                 \
        }                                                                                      \
    } while (0)

/* As hle_thread_selftest.c does, this file pins SDL_GetTicksNS at 0. The stand-in's weak
 * definition yields to it, and SDL_GetTicks must still advance, as SDL3's own does: SDL3 does
 * not read its tick clock through the exported SDL_GetTicksNS. */
Uint64 SDL_GetTicksNS(void) { return 0; }

/* ---- mutexes ------------------------------------------------------------------------------ */

typedef struct { SDL_Mutex *mutex; bool locked; } TryLockArgs;

static int try_lock_elsewhere(void *data) {
    TryLockArgs *args = data;
    args->locked = SDL_TryLockMutex(args->mutex);
    if (args->locked) SDL_UnlockMutex(args->mutex);
    return 0;
}

static void check_mutexes(void) {
    SDL_Mutex *mutex = SDL_CreateMutex();
    CHECK(mutex != NULL, "SDL_CreateMutex returns a mutex");
    SDL_LockMutex(mutex);
    SDL_LockMutex(mutex); /* recursive, as SDL3's mutexes are */
    CHECK(SDL_TryLockMutex(mutex), "the owner can lock its mutex again");
    TryLockArgs args = { mutex, true };
    SDL_Thread *other = SDL_CreateThread(try_lock_elsewhere, "nk-trylock", &args);
    SDL_WaitThread(other, NULL);
    CHECK(!args.locked, "another thread cannot lock a held mutex");
    SDL_UnlockMutex(mutex);
    SDL_UnlockMutex(mutex);
    SDL_UnlockMutex(mutex);
    args.locked = false;
    other = SDL_CreateThread(try_lock_elsewhere, "nk-trylock", &args);
    SDL_WaitThread(other, NULL);
    CHECK(args.locked, "a mutex unlocked as often as it was locked is free");
    SDL_DestroyMutex(mutex);

    /* SDL3 ignores a NULL object; so does the stand-in. */
    SDL_LockMutex(NULL);
    CHECK(SDL_TryLockMutex(NULL), "SDL_TryLockMutex(NULL) reports success");
    SDL_UnlockMutex(NULL);
    SDL_DestroyMutex(NULL);
}

/* ---- conditions --------------------------------------------------------------------------- */

typedef struct { SDL_Mutex *mutex; SDL_Condition *cond; bool ready; } CondArgs;

static int signal_condition(void *data) {
    CondArgs *args = data;
    SDL_Delay(5);
    SDL_LockMutex(args->mutex);
    args->ready = true;
    SDL_SignalCondition(args->cond);
    SDL_UnlockMutex(args->mutex);
    return 0;
}

static void check_conditions(void) {
    CondArgs args = { SDL_CreateMutex(), SDL_CreateCondition(), false };
    CHECK(args.cond != NULL, "SDL_CreateCondition returns a condition");

    SDL_LockMutex(args.mutex);
    const Uint64 before = SDL_GetTicks();
    CHECK(!SDL_WaitConditionTimeout(args.cond, args.mutex, 20), "an unsignalled timed wait reports a timeout");
    CHECK(SDL_GetTicks() - before >= 19, "an unsignalled timed wait lasts its timeout");
    SDL_UnlockMutex(args.mutex);

    SDL_Thread *signaller = SDL_CreateThread(signal_condition, "nk-signal", &args);
    SDL_LockMutex(args.mutex);
    bool signalled = true;
    while (!args.ready && signalled) signalled = SDL_WaitConditionTimeout(args.cond, args.mutex, 5000);
    SDL_UnlockMutex(args.mutex);
    SDL_WaitThread(signaller, NULL);
    CHECK(args.ready && signalled, "a signalled timed wait reports the signal");

    args.ready = false;
    signaller = SDL_CreateThread(signal_condition, "nk-signal", &args);
    SDL_LockMutex(args.mutex);
    /* Bounded, so a wait that returns at once fails here by name instead of spinning. */
    int waits = 0;
    while (!args.ready && waits++ < 1000) SDL_WaitCondition(args.cond, args.mutex);
    const bool woken = args.ready; /* read under the mutex, before the signaller can set it late */
    SDL_UnlockMutex(args.mutex);
    SDL_WaitThread(signaller, NULL);
    CHECK(woken, "an untimed condition wait blocks until signalled");

    SDL_DestroyCondition(args.cond);
    SDL_DestroyMutex(args.mutex);
}

/* ---- semaphores --------------------------------------------------------------------------- */

static int post_later(void *data) {
    SDL_Delay(5);
    SDL_SignalSemaphore((SDL_Semaphore *)data);
    return 0;
}

static void check_semaphores(void) {
    SDL_Semaphore *sem = SDL_CreateSemaphore(2);
    CHECK(sem != NULL, "SDL_CreateSemaphore returns a semaphore");
    CHECK(SDL_GetSemaphoreValue(sem) == 2, "a new semaphore holds its initial value");
    CHECK(SDL_TryWaitSemaphore(sem), "the first try takes a count");
    CHECK(SDL_TryWaitSemaphore(sem), "the second try takes a count");
    CHECK(SDL_GetSemaphoreValue(sem) == 0, "each successful wait takes one count");
    CHECK(!SDL_TryWaitSemaphore(sem), "a try at zero fails");
    const Uint64 before = SDL_GetTicks();
    CHECK(!SDL_WaitSemaphoreTimeout(sem, 10), "a timed wait at zero times out");
    CHECK(SDL_GetTicks() - before >= 9, "a timed wait at zero lasts its timeout");
    SDL_SignalSemaphore(sem);
    CHECK(SDL_GetSemaphoreValue(sem) == 1, "a signal adds one count");
    CHECK(SDL_WaitSemaphoreTimeout(sem, 10), "a timed wait takes an available count");
    CHECK(SDL_GetSemaphoreValue(sem) == 0, "the timed wait took the count");
    SDL_SignalSemaphore(sem);
    SDL_SignalSemaphore(sem);
    SDL_WaitSemaphore(sem);
    CHECK(SDL_GetSemaphoreValue(sem) == 1, "an untimed wait takes one available count");
    SDL_WaitSemaphore(sem);
    CHECK(SDL_GetSemaphoreValue(sem) == 0, "a second untimed wait takes the last count");
    SDL_Thread *poster = SDL_CreateThread(post_later, "nk-post", sem);
    SDL_WaitSemaphore(sem); /* blocks until post_later signals */
    SDL_WaitThread(poster, NULL);
    CHECK(SDL_GetSemaphoreValue(sem) == 0, "an untimed wait at zero blocks until a signal, then takes it");
    SDL_DestroySemaphore(sem);
}

/* ---- threads and atomics ------------------------------------------------------------------ */

typedef struct { SDL_AtomicInt counter; SDL_ThreadID id; SDL_Semaphore *done; } ThreadArgs;

static int main_thread_signals_blocked(void *data) {
    (void)data;
    static const int signals[] = { SIGHUP, SIGINT, SIGQUIT, SIGPIPE, SIGALRM, SIGTERM, SIGWINCH,
                                   SIGVTALRM, SIGPROF };
    sigset_t mask;
    pthread_sigmask(SIG_BLOCK, NULL, &mask);
    for (size_t i = 0; i < sizeof signals / sizeof signals[0]; i++) {
        if (!sigismember(&mask, signals[i])) return 0;
    }
    return 1;
}

static int count_up(void *data) {
    ThreadArgs *args = data;
    for (int i = 0; i < 10000; i++) SDL_AddAtomicInt(&args->counter, 1);
    return 42;
}

static int record_id(void *data) {
    ((ThreadArgs *)data)->id = SDL_GetCurrentThreadID();
    return 0;
}

static int detached_body(void *data) {
    ThreadArgs *args = data;
    SDL_SignalSemaphore(args->done);
    return 0;
}

static void check_threads_and_atomics(void) {
    ThreadArgs args;
    memset(&args, 0, sizeof args);
    CHECK(SDL_SetAtomicInt(&args.counter, 5) == 0, "SDL_SetAtomicInt returns the previous value");
    CHECK(SDL_AddAtomicInt(&args.counter, 3) == 5, "SDL_AddAtomicInt returns the previous value");
    CHECK(SDL_GetAtomicInt(&args.counter) == 8, "SDL_GetAtomicInt reads the stored value");
    CHECK(!SDL_CompareAndSwapAtomicInt(&args.counter, 7, 1), "a compare-and-swap with a stale value fails");
    CHECK(SDL_CompareAndSwapAtomicInt(&args.counter, 8, 0), "a compare-and-swap with the current value succeeds");
    CHECK(SDL_GetAtomicInt(&args.counter) == 0, "the successful compare-and-swap stored its value");

    SDL_Thread *threads[4];
    for (int i = 0; i < 4; i++) threads[i] = SDL_CreateThread(count_up, "nk-count", &args);
    int status = 0, all42 = 1;
    for (int i = 0; i < 4; i++) {
        SDL_WaitThread(threads[i], &status);
        all42 &= status == 42;
    }
    CHECK(all42, "SDL_WaitThread returns the thread function's result");
    CHECK(SDL_GetAtomicInt(&args.counter) == 40000, "concurrent SDL_AddAtomicInt loses no update");
    SDL_Thread *recorder = SDL_CreateThread(record_id, "nk-id", &args);
    SDL_WaitThread(recorder, NULL);
    CHECK(args.id != 0 && args.id != SDL_GetCurrentThreadID(), "each thread has its own ID");

    args.done = SDL_CreateSemaphore(0);
    SDL_Thread *detached = SDL_CreateThread(detached_body, "nk-detach", &args);
    CHECK(detached != NULL, "SDL_CreateThread returns a thread");
    SDL_DetachThread(detached);
    CHECK(SDL_WaitSemaphoreTimeout(args.done, 5000), "a detached thread runs to its end");

    /* Detaching a thread that has already ended frees it then (run under a sanitizer to see
     * a leak or a double free; here the call must simply return). */
    SDL_Thread *ended = SDL_CreateThread(detached_body, "nk-ended", &args);
    CHECK(SDL_WaitSemaphoreTimeout(args.done, 5000), "the thread to detach after its end ran");
    SDL_Delay(20);
    SDL_DetachThread(ended);
    SDL_DestroySemaphore(args.done);

    SDL_Thread *masked = SDL_CreateThread(main_thread_signals_blocked, "nk-sigmask", NULL);
    SDL_WaitThread(masked, &status);
    CHECK(status == 1, "a created thread blocks the main thread's signals, as SDL3's do");

    status = 0;
    SDL_WaitThread(NULL, &status);
    CHECK(status == -1, "SDL_WaitThread(NULL) reports -1, as SDL3 does");
}

/* ---- clock -------------------------------------------------------------------------------- */

static void check_clock(void) {
    const Uint64 before = SDL_GetTicks();
    SDL_Delay(5);
    const Uint64 after_delay = SDL_GetTicks();
    CHECK(after_delay - before >= 4, "SDL_GetTicks advances across SDL_Delay with SDL_GetTicksNS pinned");
    SDL_DelayNS(SDL_MS_TO_NS(3));
    SDL_DelayPrecise(SDL_MS_TO_NS(3));
    CHECK(SDL_GetTicks() - after_delay >= 5, "SDL_DelayNS and SDL_DelayPrecise wait at least as asked");
    CHECK(SDL_GetCurrentVideoDriver() == NULL, "the headless host has no current video driver");
    const Sint64 negative = -2000000;
    CHECK(negative / SDL_NS_PER_MS == -2, "SDL_NS_PER_MS is a signed int, as in SDL3");
    CHECK(-SDL_NS_PER_SECOND < 0, "SDL_NS_PER_SECOND is signed, as in SDL3");
}

int main(void) {
    check_mutexes();
    check_conditions();
    check_semaphores();
    check_threads_and_atomics();
    check_clock();
    printf("sdl3_headless_selftest: %d checks, %d failures\n", s_checks, s_failures);
    return s_failures ? 1 : 0;
}
