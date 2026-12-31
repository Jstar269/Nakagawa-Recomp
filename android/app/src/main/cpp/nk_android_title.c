/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/*
 * Process start and end for a title's runtime library on Android (libnk_title_<id>.so).
 *
 * TitleActivity runs in its own app process (":title") and calls nk_android_title_main() with the
 * argv the launcher built, exactly what a desktop child process gets. This file adds what the
 * desktop gets from the operating system for free:
 *   - the launcher's environment, which TitleActivity sets from Java, in this library's own C
 *     library (nk_platform_android_import_environment);
 *   - the pid, in NK_ANDROID_PID_FILE, so the launcher can follow a process that is not its child;
 *   - the exit status, in NK_ANDROID_EXIT_FILE, from a return out of main() or from exit(),
 *     _exit() or _Exit() anywhere in the runtime (the library is linked with --wrap for those);
 *   - the end of the process when the run ends, as on the desktop: the runtime's global state
 *     is never reused by a second run in the same process.
 *
 * The process is an app process, though, with Android's own threads running in it (hwui's
 * render threads among them). exit() would run every handler in the process, the framework's
 * C++ static destructors included, and a render thread then locks a destroyed mutex and aborts
 * the process (FORTIFY, SIGABRT). A desktop child has no such threads. So the runtime's atexit()
 * goes through the shim too: its handlers are kept here and run, last registered first, as exit()
 * would run them; the system log copy is drained (nk_platform_host_shutdown); and the process
 * ends with _exit(), which runs nobody else's. The exit status is recorded last, after the log
 * is drained, because the launcher takes the exit file as the end of the run.
 *
 * Guest threads call exit() too (sceKernelExitGame). The first thread to end the process owns
 * the exit; any other thread that calls exit(), _exit() or _Exit() meanwhile waits for the
 * process to end. A handler that calls exit() itself goes on with the handlers not yet run, then
 * ends the process with its own status, as each handler runs once. So a handler must not wait for
 * a thread that ends the process or registers a handler meanwhile: that thread waits on the exit
 * lock, and the two never finish (no handler the runtime registers does). The wrapped _exit()
 * and _Exit() take the lock too, so they are not for signal handlers.
 * See nk_platform_spawn_process in src/core/nk_platform_posix.c for the launcher side.
 */

#if !defined(_WIN32)
/* setenv(), O_NOFOLLOW and O_CLOEXEC are POSIX.1-2008: a strict -std=c11 compile on Linux, as
   contrib-check's, declares them only with this. */
#define _POSIX_C_SOURCE 200809L
#endif

#include "nk_platform.h"

#if defined(__ANDROID__)
#include "../rt/iso.h"
#include <SDL3/SDL_system.h>   /* SDL_GetAndroidJNIEnv */
#else
/* This file is also built on Linux, without SDL, by its host test (tools/test_android_build.py),
   whose harness supplies this. */
void *SDL_GetAndroidJNIEnv(void);
#endif

#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv);   /* src/rt/driver.c */
void sr_coro_call_on_thread_stack(void (*fn)(void *arg), void *arg);   /* src/rt/sr_coro.h */

void __real__exit(int status) __attribute__((noreturn));
void __real__Exit(int status) __attribute__((noreturn));

/* The runtime registers about a dozen; more than this is a programming error: atexit() fails
   and says so on stderr. */
#define NK_TITLE_EXIT_HANDLERS 64
static void (*s_exit_handlers[NK_TITLE_EXIT_HANDLERS])(void);
static int s_exit_handler_count;
/* Held from the start of an exit to the end of the process, never released. Recursive, so a
   handler that calls exit() on the exiting thread goes on; any other thread blocks here. It also
   guards the handler table, which atexit() fills while the runtime runs. */
static pthread_mutex_t s_exit_lock;
static pthread_once_t s_exit_lock_once = PTHREAD_ONCE_INIT;

static void init_exit_lock(void) {
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&s_exit_lock, &attr);
    pthread_mutexattr_destroy(&attr);
}

static void lock_exit(void) {
    pthread_once(&s_exit_lock_once, init_exit_lock);
    pthread_mutex_lock(&s_exit_lock);
}

static void write_number_file(const char *env_name, long value) {
    const char *path = getenv(env_name);
    char text[32];
    if (!path || !path[0]) return;
    int length = snprintf(text, sizeof(text), "%ld\n", value);
    if (length <= 0) return;
    /* Written to a temporary name and renamed, so the launcher never reads half a number. The
       temporary file is always a new one: a link or file left at its name is removed first, and
       O_EXCL with O_NOFOLLOW never writes through one put there meanwhile. */
    char temp[1024];
    if (snprintf(temp, sizeof(temp), "%s.tmp", path) >= (int)sizeof(temp)) return;
    (void)unlink(temp);
    int flags = O_WRONLY | O_CREAT | O_EXCL;
#if !defined(_WIN32)
    flags |= O_NOFOLLOW | O_CLOEXEC;   /* MinGW, which the strict syntax check also uses, has neither */
#endif
    int fd = open(temp, flags, 0600);
    if (fd < 0) return;
    ssize_t written = write(fd, text, (size_t)length);
    close(fd);
    if (written == (ssize_t)length) (void)rename(temp, path);
}

/* Sets NAME only when the launch did not (setenv with overwrite 0). setenv is POSIX: MinGW, which
   contrib-check's strict syntax check also builds this Android-only file with, has none. */
static void set_env_default(const char *name, const char *value) {
#if defined(_WIN32)
    (void)name;
    (void)value;
#else
    (void)setenv(name, value, 0);
#endif
}

/* The project fonts the APK unpacks to <app files>/font (#4012), as SR_FONTDIR for a title started
   straight through TitleActivity (a kit's start-title.py, adb am start): without it the runtime
   looks beside its library, where there are none. In-app Play names the same folder
   (nk_launch_project_font_root); a value the launch or the process set is kept. */
static void set_project_font_default(void) {
    char app_dir[1024];
    char font_dir[1100];
    if (!nk_platform_get_bundled_files_dir(app_dir, sizeof(app_dir))) return;
    int written = snprintf(font_dir, sizeof(font_dir), "%s/font", app_dir);
    if (written <= 0 || (size_t)written >= sizeof(font_dir) || !nk_platform_dir_exists(font_dir)) {
        return;
    }
    set_env_default("SR_FONTDIR", font_dir);
}

/* The performance counters (SR_PERF, src/rt/perf.c) for a title started from the app (#5088). In-app
   Play names a fixed set of variables (nk_launch.c), so only a title started through adb with
   SR_PERF could print the PERF lines. A file named perf-counters in the app's data folder
   (NK_ANDROID_DATA_DIR, files/Nakagawa) turns them on for every title started while it is there;
   a debug build lets adb create it (docs/ANDROID_DEVELOPMENT.md). The counters go where the title's
   other output goes, the system log and the run log. Off without the file, and a value the launch
   or the process set is kept, so SR_PERF=0 turns them off for one run. Called once the log is open,
   so the log says why they are on. */
static void set_perf_counters_default(void) {
    const char *data_dir = getenv("NK_ANDROID_DATA_DIR");
    char marker[1100];
    if (!data_dir || !data_dir[0] || getenv("SR_PERF")) return;
    int written = snprintf(marker, sizeof(marker), "%s/perf-counters", data_dir);
    if (written <= 0 || (size_t)written >= sizeof(marker) || access(marker, F_OK) != 0) return;
    set_env_default("SR_PERF", "1");
    fprintf(stderr, "nk_android_title: performance counters on (SR_PERF=1): %s is there\n", marker);
}

/* The import could not apply every variable; its own NK_ENV_IMPORT_FAILED lines say which. The game
   goes on: except under ARM translation, Os.setenv already set them all in this C library, so
   ending the run here would stop a game that has everything it needs. Without the launcher's two
   files the launcher does not learn that the game started or ended, so the line says whether they
   are known. Called once the log is open, so the run log has it too. */
static void report_failed_import(void) {
    const char *pid_file = getenv("NK_ANDROID_PID_FILE");
    const char *exit_file = getenv("NK_ANDROID_EXIT_FILE");
    fprintf(stderr, "nk_android_title: TITLE_ENV_INCOMPLETE: not every variable of this start could be "
                    "read from Java; the game goes on (pid file %s, exit file %s)\n",
            pid_file && pid_file[0] ? "known" : "missing", exit_file && exit_file[0] ? "known" : "missing");
}

/* The last step before the process ends: the log is drained first, so the launcher, which takes
   the exit file as the end of the run, has every line by then. Called with s_exit_lock held. */
static void finish_process(int status) {
    fflush(NULL);
    nk_platform_host_shutdown();
    write_number_file("NK_ANDROID_EXIT_FILE", (long)(status & 0xff));
}

int __wrap_atexit(void (*handler)(void)) {
    if (!handler) return -1;
    lock_exit();
    int full = s_exit_handler_count == NK_TITLE_EXIT_HANDLERS;
    if (!full) s_exit_handlers[s_exit_handler_count++] = handler;
    pthread_mutex_unlock(&s_exit_lock);
    if (full) {
        fprintf(stderr, "nk_android_title: more than %d atexit handlers; this one will not run\n",
                NK_TITLE_EXIT_HANDLERS);
        return -1;
    }
    return 0;
}

/* Each handler is taken off the table before it runs, so a handler that calls exit() goes on
   from the next one and never runs one twice. */
static void run_exit_handlers(void *unused) {
    (void)unused;
    while (s_exit_handler_count > 0) s_exit_handlers[--s_exit_handler_count]();
}

__attribute__((noreturn)) void __wrap_exit(int status) {
    lock_exit();   /* never released: the process ends below */
    /* A guest thread ends the run from its coroutine (sceKernelExitGame, a named stop), and the
       handlers close the window and the audio device, which reaches Java: the JVM takes a call
       from a coroutine's stack for a stack overflow. So they run on the thread's own stack
       (src/rt/sr_coro.h); a handler's own exit() is already there and runs in place. */
    sr_coro_call_on_thread_stack(run_exit_handlers, NULL);
    finish_process(status);
    __real__exit(status);
}

__attribute__((noreturn)) void __wrap__exit(int status) {
    lock_exit();
    finish_process(status);
    __real__exit(status);
}

__attribute__((noreturn)) void __wrap__Exit(int status) {
    lock_exit();
    finish_process(status);
    __real__Exit(status);
}

__attribute__((visibility("default"))) int nk_android_title_main(int argc, char **argv) {
    /* First: TitleActivity set the launcher's variables (the pid, exit and boot-event files, the
       app folder) with Os.setenv, which an arm64 library under ARM translation does not see. A
       library the APK ships by name took them in its JNI_OnLoad; one SDL dlopen()s by path (a
       package in the files folder) has no JNI_OnLoad, so they are applied here, on SDL's Java
       thread, before anything reads them. */
    const bool imported = nk_platform_android_import_environment(SDL_GetAndroidJNIEnv());
    write_number_file("NK_ANDROID_PID_FILE", (long)getpid());
    /* The GE the in-app Play path asks for (NK_PLAY_GPU_GE, which nk_launch_start sets), so a title
       started straight through TitleActivity (a kit's start-title.py, adb am start) does not fall
       back to the runtime's software default. It fills in only a value neither the process nor the
       import set: any explicit value, 0 or empty (both the software GE) included, is kept. */
    set_env_default("SR_GPU_GE", NK_PLAY_GPU_GE);
    /* The launcher always sends on or off here. A title started without it eases, since the
       runtime may not ask Java from a guest's stack (#5951). */
    set_env_default("SR_REDUCE_MOTION", "off");
    set_project_font_default();
    (void)nk_platform_host_startup("nakagawa-title");
    if (!imported) report_failed_import();
    set_perf_counters_default();
#if defined(__ANDROID__)
    /* Open the document on SDL's Java thread before a guest coroutine can ask for it. */
    if (nk_disc_document(getenv("PSP_ISO")) && iso_init() != 0) __wrap_exit(1);
#endif
    __wrap_exit(main(argc, argv));
}
