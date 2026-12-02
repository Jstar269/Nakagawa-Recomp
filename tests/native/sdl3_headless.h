// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors
//
// sdl3_headless.h: the part of SDL3's API that the headless native selftests use, declared for
// a POSIX host that has no SDL3 installed. Test-only. NK_HEADLESS_SDL3=1 (mk/selftests.mk) puts
// it behind the <SDL3/...> names those selftests include, and only for the selftest targets that
// open no window and touch no GPU or audio device. No production target ever sees it, and Make
// refuses the switch when build discovery found a real SDL3, so every SDL3 build is unchanged.
//
// What is here, and nothing else: mutexes (recursive, as SDL3's are), conditions, semaphores,
// threads, thread IDs and priorities, atomic ints, the tick clock and delays, the error string,
// and the current video driver (none: this host never initializes video). The declarations are
// written from SDL3's public API documentation, so code compiled against this header calls the
// same functions with the same types as against SDL3. sdl3_headless.c implements them on
// pthreads and the monotonic clock. A call outside this list fails to compile or link by name.

#ifndef NK_SDL3_HEADLESS_H
#define NK_SDL3_HEADLESS_H

#if defined(_WIN32) || defined(_WIN64)
#error "sdl3_headless.h is for a POSIX host without SDL3; Windows builds use the real SDL3"
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NK_SDL3_HEADLESS 1

/* SDL3's calling-convention marker for callbacks; empty on every POSIX host SDL3 supports. */
#define SDLCALL

typedef int8_t Sint8;
typedef uint8_t Uint8;
typedef int16_t Sint16;
typedef uint16_t Uint16;
typedef int32_t Sint32;
typedef uint32_t Uint32;
typedef int64_t Sint64;
typedef uint64_t Uint64;

#define SDL_NS_PER_SECOND 1000000000ULL
#define SDL_NS_PER_MS     1000000ULL
#define SDL_MS_TO_NS(ms)  (((Uint64)(ms)) * SDL_NS_PER_MS)
#define SDL_NS_TO_MS(ns)  ((ns) / SDL_NS_PER_MS)

/* Error string. */
const char *SDL_GetError(void);

/* Tick clock and delays. */
Uint64 SDL_GetTicks(void);
Uint64 SDL_GetTicksNS(void);
void SDL_Delay(Uint32 ms);
void SDL_DelayNS(Uint64 ns);
void SDL_DelayPrecise(Uint64 ns);

/* Atomic ints. */
typedef struct SDL_AtomicInt { int value; } SDL_AtomicInt;
bool SDL_CompareAndSwapAtomicInt(SDL_AtomicInt *a, int oldval, int newval);
int SDL_SetAtomicInt(SDL_AtomicInt *a, int v);
int SDL_GetAtomicInt(SDL_AtomicInt *a);
int SDL_AddAtomicInt(SDL_AtomicInt *a, int v);

/* Mutexes, conditions and semaphores. */
typedef struct SDL_Mutex SDL_Mutex;
typedef struct SDL_Condition SDL_Condition;
typedef struct SDL_Semaphore SDL_Semaphore;
SDL_Mutex *SDL_CreateMutex(void);
void SDL_LockMutex(SDL_Mutex *mutex);
bool SDL_TryLockMutex(SDL_Mutex *mutex);
void SDL_UnlockMutex(SDL_Mutex *mutex);
void SDL_DestroyMutex(SDL_Mutex *mutex);
SDL_Condition *SDL_CreateCondition(void);
void SDL_DestroyCondition(SDL_Condition *cond);
void SDL_SignalCondition(SDL_Condition *cond);
void SDL_BroadcastCondition(SDL_Condition *cond);
void SDL_WaitCondition(SDL_Condition *cond, SDL_Mutex *mutex);
bool SDL_WaitConditionTimeout(SDL_Condition *cond, SDL_Mutex *mutex, Sint32 timeoutMS);
SDL_Semaphore *SDL_CreateSemaphore(Uint32 initial_value);
void SDL_DestroySemaphore(SDL_Semaphore *sem);
void SDL_WaitSemaphore(SDL_Semaphore *sem);
bool SDL_TryWaitSemaphore(SDL_Semaphore *sem);
bool SDL_WaitSemaphoreTimeout(SDL_Semaphore *sem, Sint32 timeoutMS);
void SDL_SignalSemaphore(SDL_Semaphore *sem);
Uint32 SDL_GetSemaphoreValue(SDL_Semaphore *sem);

/* Threads. */
typedef struct SDL_Thread SDL_Thread;
typedef Uint64 SDL_ThreadID;
typedef int (SDLCALL *SDL_ThreadFunction)(void *data);
typedef enum SDL_ThreadPriority {
    SDL_THREAD_PRIORITY_LOW,
    SDL_THREAD_PRIORITY_NORMAL,
    SDL_THREAD_PRIORITY_HIGH,
    SDL_THREAD_PRIORITY_TIME_CRITICAL
} SDL_ThreadPriority;
SDL_Thread *SDL_CreateThread(SDL_ThreadFunction fn, const char *name, void *data);
void SDL_WaitThread(SDL_Thread *thread, int *status);
void SDL_DetachThread(SDL_Thread *thread);
SDL_ThreadID SDL_GetCurrentThreadID(void);
bool SDL_SetCurrentThreadPriority(SDL_ThreadPriority priority);

/* Video: this host never initializes a video subsystem, so there is no current driver. */
const char *SDL_GetCurrentVideoDriver(void);

#endif /* NK_SDL3_HEADLESS_H */
