/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* POSIX process backend: wait timeouts and exit-status reporting.
 *
 * nk_platform.h reserves a negative timeout for an infinite wait, and the
 * Win32 backend has always honoured finite ones through WaitForSingleObject.
 * The POSIX backend discarded the value and always blocked, so a caller such
 * as nk_launch_wait(session, 5000) hung forever whenever the runtime stalled.
 * Win32 has tests/native/test_win32_process.c; this is the equivalent for the
 * other backend, and only builds where that backend does.
 *
 * The children are this program itself in a child mode (--child-sleep, --child-exit,
 * --child-tree, --child-fds), so the same subtests run wherever the backend does. On Android the app may
 * run only the programs its APK ships, from the folder its code was loaded from: there they
 * start through nk_platform_spawn_tool, which a test program run from its own folder
 * satisfies, and a program anywhere else must be refused (#360).
 */

/* Scratch root for the files this test writes: the checkout's build/ by default, or
 * the BUILD_ROOT the Makefile passes as -DSR_SELFTEST_BUILD_ROOT, so a scratch run never
 * touches the checkout. */
#ifndef SR_SELFTEST_BUILD_ROOT
#define SR_SELFTEST_BUILD_ROOT "build"
#endif

#if defined(_WIN32) || defined(_WIN64)

#include <stdio.h>

int main(void) {
    printf("[POSIX_PROCESS_TEST] Skipped: this backend is not built on Windows.\n");
    return 0;
}

#else

/* Strict -std=c99 hides clock_gettime, nanosleep and CLOCK_MONOTONIC behind
   the feature-test macro, exactly as src/core/nk_platform_posix.c does; symlink and
   mkdtemp need the XSI level. */
#define _XOPEN_SOURCE 700
#define _POSIX_C_SOURCE 200809L
#if defined(__linux__)
#define _GNU_SOURCE   /* RTLD_NEXT and syscall() */
#endif

#include "nk_launch.h"
#include "nk_memstick_layout.h"
#include "nk_platform.h"

/* The checks below spawn and wait inside assert(): keep them in every build. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#if defined(__linux__)
#include <dlfcn.h>
#endif
#include <errno.h>
#include <fcntl.h>
#if defined(__linux__) && !defined(__ANDROID__)
#include <pthread.h>   /* the launcher stand-in that starts its game from a short thread */
#endif
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#if defined(__linux__)
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#endif
#if defined(__linux__) && !defined(__ANDROID__)
#include <sys/prctl.h>
#include <sys/ptrace.h>
#define STOP_TEST_HAS_PTRACE 1
#endif
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static char s_self[NK_MAX_PATH];

/* Subtest 18 looks at every descriptor below this one, and closes those above 2 first. */
#define FD_TEST_LIMIT 1024
#define FD_TEST_INPUT "synthetic input\n"

static double elapsed_ms(const struct timespec *a, const struct timespec *b) {
    return (double)(b->tv_sec - a->tv_sec) * 1000.0
         + (double)(b->tv_nsec - a->tv_nsec) / 1000000.0;
}

static void pause_ms(long ms) {
    struct timespec slice = { ms / 1000L, (ms % 1000L) * 1000L * 1000L };
    nanosleep(&slice, NULL);
}

/* Writes two numbers to `path` in one step: a reader never sees half of them. */
static bool stop_mark(const char *path, long first, long second) {
    char temp[NK_MAX_PATH];
    int n = snprintf(temp, sizeof(temp), "%s.tmp", path);
    if (n <= 0 || (size_t)n >= sizeof(temp)) return false;
    FILE *f = fopen(temp, "w");
    if (!f) return false;
    fprintf(f, "%ld %ld\n", first, second);
    return fclose(f) == 0 && rename(temp, path) == 0;
}

/* Waits until something ends this process. The alarm keeps a failed test from leaving it. */
static int stop_child_stays(void) {
    alarm(60);
    for (;;) (void)pause();
    return 0;
}

#if defined(__linux__) && !defined(__ANDROID__)
typedef struct {
    const char *mode;
    NkProcessHandle game;
    bool started;
} StopLauncherStart;

static void *stop_launcher_start(void *arg) {
    StopLauncherStart *start = (StopLauncherStart *)arg;
    char self[NK_MAX_PATH];
    if (!nk_platform_get_executable_path(self, sizeof(self))) return NULL;
    const char *game_argv[] = { self, start->mode, NULL };
    start->started = nk_platform_spawn_process(self, game_argv, NULL, NULL, NULL, &start->game);
    return NULL;
}

/* --child-launcher <mark file> [thread] stays|ends|waits */
static int stop_launcher_main(int argc, char **argv) {
    const bool from_thread = argc >= 5 && strcmp(argv[3], "thread") == 0;
    const char *then = argv[argc - 1];
    StopLauncherStart start;
    memset(&start, 0, sizeof(start));
    start.mode = strcmp(then, "waits") == 0 ? "--child-late-exit" : "--child-stays";
    if (from_thread) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, stop_launcher_start, &start) != 0 ||
            pthread_join(thread, NULL) != 0) return 81;
    } else {
        (void)stop_launcher_start(&start);
    }
    if (!start.started || !stop_mark(argv[2], (long)start.game.process_id, 0)) return 82;
    if (strcmp(then, "waits") == 0) {
        int code = nk_platform_wait_process(&start.game, -1);
        nk_platform_close_process(&start.game);
        return code;
    }
    if (strcmp(then, "ends") == 0) {
        pause_ms(300);
        return 0;
    }
    return stop_child_stays();
}
#endif

/* The stop subtests' children (stop_ways_out_subtest). */
static int stop_child_main(int argc, char **argv) {
    /* Out of the process group the spawn gave it, into the test's. */
    if (strcmp(argv[1], "--child-left-group") == 0 && argc >= 3) {
        if (setpgid(0, getpgid(getppid())) != 0 || !stop_mark(argv[2], (long)getpid(), 0)) return 93;
        return stop_child_stays();
    }
    /* Starts a process that takes a session of its own, so it is outside the group, and that
       starts another one there. Their numbers go to the named file. */
    if (strcmp(argv[1], "--child-started-outside") == 0 && argc >= 3) {
        pid_t outside = fork();
        if (outside < 0) return 94;
        if (outside == 0) {
            if (setsid() < 0) _exit(94);
            pid_t second = fork();
            if (second < 0) _exit(94);
            if (second == 0) _exit(stop_child_stays());
            if (!stop_mark(argv[2], (long)getpid(), (long)second)) _exit(94);
            _exit(stop_child_stays());
        }
        return stop_child_stays();
    }
    /* Stopped, as by SIGSTOP from a terminal or a task manager. */
    if (strcmp(argv[1], "--child-stopped") == 0 && argc >= 3) {
        alarm(60);
        if (!stop_mark(argv[2], (long)getpid(), 0)) return 95;
        (void)raise(SIGSTOP);
        for (;;) (void)pause();
    }
    /* Starts a grandchild in its own group, records it, and ends at once with code 0. */
    if (strcmp(argv[1], "--child-leader-exits") == 0 && argc >= 3) {
        pid_t left = fork();
        if (left < 0) return 96;
        if (left == 0) _exit(stop_child_stays());
        return stop_mark(argv[2], (long)left, 0) ? 0 : 96;
    }
    if (strcmp(argv[1], "--child-stays") == 0) return stop_child_stays();
#if defined(__linux__) && !defined(__ANDROID__)
    /* A launcher: starts a game, records the game's number and then, by its third argument,
       "stays" (until it is killed), "ends" (returns without stopping the game) or "waits" (for
       the game, as the player does for a game started from a shortcut or from Steam; the game
       ends by itself with code 7). "thread" before it starts the game from a thread that ends
       at once, as the player's launch worker does. */
    if (strcmp(argv[1], "--child-launcher") == 0 && argc >= 4) return stop_launcher_main(argc, argv);
    if (strcmp(argv[1], "--child-late-exit") == 0) {
        pause_ms(500);
        return 7;
    }
#endif
#if defined(STOP_TEST_HAS_PTRACE)
    /* Lets any program trace it (where the system asks for that), then waits. */
    if (strcmp(argv[1], "--child-traceable") == 0 && argc >= 3) {
        (void)prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
        if (!stop_mark(argv[2], (long)getpid(), 0)) return 97;
        return stop_child_stays();
    }
    /* Starts a program outside its group that traces it and never takes what it is told, as a
       crash reporter that hangs. The file gets that program's number and the reason of a
       refused trace (0: it traces). */
    if (strcmp(argv[1], "--child-traced-by-own") == 0 && argc >= 3) {
        const pid_t traced = getpid();
        (void)prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
        pid_t tracer = fork();
        if (tracer < 0) return 98;
        if (tracer == 0) {
            if (setsid() < 0) _exit(98);
            const long refused = ptrace(PTRACE_SEIZE, traced, 0, 0) == 0 ? 0 : (long)errno;
            if (!stop_mark(argv[2], (long)getpid(), refused)) _exit(98);
            _exit(stop_child_stays());
        }
        return stop_child_stays();
    }
#endif
    return -1;
}

/* The child modes. --child-tree starts a grandchild that sleeps, records its pid in the named
 * file and waits for it, as `sh -c "sleep 60 & echo $! > file; wait"` would. */
static int child_main(int argc, char **argv) {
    int stop_child = stop_child_main(argc, argv);
    if (stop_child >= 0) return stop_child;
    if (strcmp(argv[1], "--child-sleep") == 0 && argc >= 3) {
        pause_ms(atol(argv[2]) * 1000L);
        return 0;
    }
    if (strcmp(argv[1], "--child-exit") == 0 && argc >= 3) return atoi(argv[2]);
    /* --child-term ends with code 6 on SIGTERM, once the named file says it waits for one. */
    if (strcmp(argv[1], "--child-term") == 0 && argc >= 3) {
        sigset_t term;
        int got = 0;
        if (sigemptyset(&term) != 0 || sigaddset(&term, SIGTERM) != 0 ||
            sigprocmask(SIG_BLOCK, &term, NULL) != 0) return 92;
        FILE *rf = fopen(argv[2], "w");
        if (!rf || fclose(rf) != 0) return 91;
        alarm(60);   /* a failed test does not leave it behind */
        return sigwait(&term, &got) == 0 ? 6 : 90;
    }
    if (strcmp(argv[1], "--child-tree") == 0 && argc >= 3) {
        pid_t grandchild = fork();
        if (grandchild < 0) return 98;
        if (grandchild == 0) {
            pause_ms(60000L);
            _exit(0);
        }
        FILE *pf = fopen(argv[2], "w");
        if (!pf) return 97;
        fprintf(pf, "%d\n", (int)grandchild);
        fclose(pf);
        int status = 0;
        (void)waitpid(grandchild, &status, 0);
        return 0;
    }
    /* --child-nice writes the niceness a grandchild of the spawned child runs at. */
    if (strcmp(argv[1], "--child-nice") == 0 && argc >= 3) {
        pid_t grandchild = fork();
        if (grandchild < 0) return 98;
        if (grandchild == 0) {
            FILE *nf = fopen(argv[2], "w");
            if (!nf) _exit(97);
            errno = 0;
            int niceness = getpriority(PRIO_PROCESS, 0);
            fprintf(nf, "%d\n", niceness == -1 && errno != 0 ? -100 : niceness);
            fclose(nf);
            _exit(0);
        }
        int status = 0;
        if (waitpid(grandchild, &status, 0) != grandchild) return 96;
        return WIFEXITED(status) ? WEXITSTATUS(status) : 95;
    }
    /* --child-mask reports what the program started with: 1 when SIGTERM is blocked, 2 when
       SIGPIPE is ignored, 0 when neither. */
    if (strcmp(argv[1], "--child-mask") == 0) {
        sigset_t blocked;
        if (sigprocmask(SIG_BLOCK, NULL, &blocked) != 0) return 94;
        if (sigismember(&blocked, SIGTERM)) return 1;
        struct sigaction pipe_action;
        if (sigaction(SIGPIPE, NULL, &pipe_action) != 0) return 93;
        if (pipe_action.sa_handler == SIG_IGN) return 2;
        return 0;
    }
    /* --child-fds checks what the program was given: exactly the standard descriptors named
       ("012" or "12") and no other, a log on 1 and 2, and with "0" the input's own text. */
    if (strcmp(argv[1], "--child-fds") == 0 && argc >= 4) {
        for (int fd = 0; fd < FD_TEST_LIMIT; fd++) {
            bool expected = fd <= 2 && strchr(argv[2], '0' + fd) != NULL;
            if ((fcntl(fd, F_GETFD) != -1) != expected) return 80 + (fd < 9 ? fd : 9);
        }
        if (argv[3][0]) {
            char text[sizeof(FD_TEST_INPUT) + 8];
            ssize_t got = read(STDIN_FILENO, text, sizeof(text));
            if (got != (ssize_t)strlen(argv[3]) || memcmp(text, argv[3], (size_t)got) != 0)
                return 90;
        }
        if (write(STDOUT_FILENO, "out ", 4) != 4 || write(STDERR_FILENO, "err ", 4) != 4) return 91;
        return 0;
    }
    return 99;
}

/* Starts this program in a child mode the way the backend under test starts a program here. */
static bool spawn_self(const char *mode, const char *value, NkProcessHandle *out) {
    const char *argv[] = { s_self, mode, value, NULL };
#if defined(__ANDROID__)
    return nk_platform_spawn_tool(s_self, argv, NULL, NULL, NULL, out);
#else
    return nk_platform_spawn_process(s_self, argv, NULL, NULL, NULL, out);
#endif
}

/* 0. Settings > Build speed: Background starts the build child at nice
 * NK_PLATFORM_LOW_PRIORITY_NICE, and what the child starts inherits it (the build's Make and
 * compilers). Before nk_platform_spawn_process_at_priority every child ran at the player's
 * priority. On Android the build is a tool child, so a low one starts through
 * nk_platform_spawn_tool_at_priority, which keeps the tool-folder rule at every priority. */
static bool spawn_self_low(const char *mode, const char *value, NkProcessHandle *out) {
    const char *argv[] = { s_self, mode, value, NULL };
#if defined(__ANDROID__)
    return nk_platform_spawn_tool_at_priority(s_self, argv, NULL, NULL, NULL,
                                              NK_PROCESS_PRIORITY_LOW, out);
#else
    return nk_platform_spawn_process_at_priority(s_self, argv, NULL, NULL, NULL,
                                                 NK_PROCESS_PRIORITY_LOW, out);
#endif
}

static void low_priority_subtest(void) {
    printf("[POSIX_PROCESS_TEST] Subtest 0: a low-priority child and its children\n");
    fflush(stdout);
    NkProcessPriority read_back = NK_PROCESS_PRIORITY_NORMAL;
    NkProcessHandle low;
    assert(spawn_self_low("--child-sleep", "30", &low));
    assert(nk_platform_process_priority(&low, &read_back));
    assert(read_back == NK_PROCESS_PRIORITY_LOW);
    nk_platform_terminate_process(&low);
    nk_platform_close_process(&low);

    const char *nice_file = SR_SELFTEST_BUILD_ROOT "/posix_process_nice.txt";
    (void)remove(nice_file);
    NkProcessHandle tree;
    assert(spawn_self_low("--child-nice", nice_file, &tree));
    assert(nk_platform_wait_process(&tree, 10000) == 0);
    nk_platform_close_process(&tree);
    FILE *nf = fopen(nice_file, "r");
    int niceness = -1;
    assert(nf != NULL);
    assert(fscanf(nf, "%d", &niceness) == 1);
    fclose(nf);
    (void)remove(nice_file);
    assert(niceness >= NK_PLATFORM_LOW_PRIORITY_NICE);

#if defined(__ANDROID__)
    /* A low priority is no way around the tool-folder rule. */
    NkProcessHandle none;
    const char *outside_argv[] = { "/system/bin/true", NULL };
    assert(!nk_platform_spawn_tool_at_priority("/system/bin/true", outside_argv, NULL, NULL, NULL,
                                               NK_PROCESS_PRIORITY_LOW, &none));
    assert(none.spawn_error == EACCES);
#endif
}

/* 8. nk_platform_get_file_size POSIX file size queries. */
static void file_size_subtest(void) {
    printf("[POSIX_PROCESS_TEST] Subtest 8: nk_platform_get_file_size file size queries\n");
    fflush(stdout);

    /* 8a. NULL path handling returns -1 */
    assert(nk_platform_get_file_size(NULL) == -1);

    /* 8b. Non-existent file path returns -1 */
    const char *nonexistent_path = SR_SELFTEST_BUILD_ROOT "/test_posix_nonexistent_12345.tmp";
    remove(nonexistent_path);
    assert(nk_platform_get_file_size(nonexistent_path) == -1);

    /* 8c. Empty file returns 0 */
    const char *empty_path = SR_SELFTEST_BUILD_ROOT "/test_posix_empty.tmp";
    FILE *f_empty = fopen(empty_path, "wb");
    assert(f_empty != NULL);
    fclose(f_empty);
    assert(nk_platform_get_file_size(empty_path) == 0);
    remove(empty_path);

    /* 8d. Regular file with known size */
    const char *data_path = SR_SELFTEST_BUILD_ROOT "/test_posix_data.tmp";
    FILE *f_data = fopen(data_path, "wb");
    assert(f_data != NULL);
    char test_buf[2048];
    memset(test_buf, 0x5A, sizeof(test_buf));
    assert(fwrite(test_buf, 1, sizeof(test_buf), f_data) == sizeof(test_buf));
    fclose(f_data);
    assert(nk_platform_get_file_size(data_path) == (int64_t)sizeof(test_buf));
    remove(data_path);
}

static void touch(const char *path) {
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    fclose(f);
}

/* 9. The tool-folder rule nk_platform_spawn_tool applies on Android: a program qualifies only
 * when it resolves, links followed, to a regular file directly in the folder. */
static void tool_dir_rule_subtest(void) {
    printf("[POSIX_PROCESS_TEST] Subtest 9: the bundled-tool folder rule\n");
    fflush(stdout);
    /* Inside the run's scratch BUILD_ROOT, never the host's shared TMPDIR, so a failed run
       leaves its tree only there. Absolute, so the links below resolve from any folder. */
    char root[NK_MAX_PATH];
    char *scratch = realpath(SR_SELFTEST_BUILD_ROOT, NULL);
    assert(scratch != NULL);
    int root_len = snprintf(root, sizeof(root), "%s/nk-tool-rule-XXXXXX", scratch);
    free(scratch);
    assert(root_len > 0 && (size_t)root_len < sizeof(root));
    assert(mkdtemp(root) != NULL);
    char tools[NK_MAX_PATH + 8], other[NK_MAX_PATH + 8], nested[NK_MAX_PATH + 8];
    char tool[NK_MAX_PATH + 32], outside[NK_MAX_PATH + 32], deep[NK_MAX_PATH + 32];
    char link_out[NK_MAX_PATH + 32], link_in[NK_MAX_PATH + 32], escape[NK_MAX_PATH + 32];
    char missing[NK_MAX_PATH + 32];
    snprintf(tools, sizeof(tools), "%s/lib", root);
    snprintf(other, sizeof(other), "%s/files", root);
    snprintf(nested, sizeof(nested), "%s/lib/sub", root);
    assert(mkdir(tools, 0700) == 0 && mkdir(other, 0700) == 0 && mkdir(nested, 0700) == 0);
    snprintf(tool, sizeof(tool), "%s/libtool.so", tools);
    snprintf(outside, sizeof(outside), "%s/written", other);
    snprintf(deep, sizeof(deep), "%s/libdeep.so", nested);
    snprintf(link_out, sizeof(link_out), "%s/liblink.so", tools);
    snprintf(link_in, sizeof(link_in), "%s/link-to-tool", other);
    snprintf(escape, sizeof(escape), "%s/../files/written", tools);
    snprintf(missing, sizeof(missing), "%s/libmissing.so", tools);
    touch(tool);
    touch(outside);
    touch(deep);
    assert(symlink(outside, link_out) == 0);
    assert(symlink(tool, link_in) == 0);

    assert(nk_platform_path_is_tool_in_dir(tools, tool));
    assert(nk_platform_path_is_tool_in_dir(tools, link_in));     /* resolves into the folder */
    assert(!nk_platform_path_is_tool_in_dir(tools, outside));
    assert(!nk_platform_path_is_tool_in_dir(tools, escape));     /* ".." out of the folder */
    assert(!nk_platform_path_is_tool_in_dir(tools, link_out));   /* resolves out of it */
    assert(!nk_platform_path_is_tool_in_dir(tools, deep));       /* below it, not in it */
    assert(!nk_platform_path_is_tool_in_dir(tools, nested));     /* a folder, not a file */
    assert(!nk_platform_path_is_tool_in_dir(tools, tools));
    assert(!nk_platform_path_is_tool_in_dir(tools, missing));
    assert(!nk_platform_path_is_tool_in_dir(NULL, tool));
    assert(!nk_platform_path_is_tool_in_dir(tools, ""));

    remove(link_in);
    remove(link_out);
    remove(deep);
    remove(outside);
    remove(tool);
    rmdir(nested);
    rmdir(other);
    rmdir(tools);
    rmdir(root);
}

#if defined(__ANDROID__)
/* A title starts through TitleActivity over JNI, and a program run from adb shell has no Java
 * VM, so the title spawn must fail closed and leave no handle a caller could wait on. A tool
 * outside the tool folder must be refused before anything runs. */
static void android_refusals_subtest(void) {
    printf("[POSIX_PROCESS_TEST] Subtest 10: Android refuses what it may not start\n");
    fflush(stdout);
    NkProcessHandle none;
    memset(&none, 0x5a, sizeof(none));
    const char *argv[] = { "/system/bin/true", NULL };
    assert(!nk_platform_spawn_process("/system/bin/true", argv, NULL, NULL, NULL, &none));
    assert(none.spawn_error == ENOSYS);
    assert(!none.is_active && none.native_handle == NULL && none.process_id == 0);

    memset(&none, 0x5a, sizeof(none));
    assert(!nk_platform_spawn_tool("/system/bin/true", argv, NULL, NULL, NULL, &none));
    assert(none.spawn_error == EACCES);
    assert(!none.is_active && !none.tool_child && none.process_id == 0);

    char tool_dir[NK_MAX_PATH];
    assert(nk_platform_get_tool_dir(tool_dir, sizeof(tool_dir)));
    assert(nk_platform_path_is_tool_in_dir(tool_dir, s_self));
}
#else
/* On the desktop a tool program is an ordinary child. */
static void desktop_tool_subtest(void) {
    printf("[POSIX_PROCESS_TEST] Subtest 10: a desktop tool is an ordinary child\n");
    fflush(stdout);
    char unused[8];
    assert(!nk_platform_get_tool_dir(unused, sizeof(unused)));
    NkProcessHandle tool;
    memset(&tool, 0, sizeof(tool));
    const char *argv[] = { s_self, "--child-exit", "4", NULL };
    assert(nk_platform_spawn_tool(s_self, argv, NULL, NULL, NULL, &tool));
    assert(!tool.tool_child);
    assert(nk_platform_wait_process(&tool, 10000) == 4);
    nk_platform_close_process(&tool);
}
#endif

/* nk_platform_env_utf8 gives the bytes as they are: unset is 0, set and empty is 1, a value that
   does not fit is -1, with `out` emptied. */
static void env_utf8_subtest(void) {
    printf("[POSIX_PROCESS_TEST] Subtest 11: nk_platform_env_utf8\n");
    fflush(stdout);
    const char *expected = "pack_\xC3\xA9\xE6\xBC\xA2";    /* 10 bytes */
    char out[64];
    assert(unsetenv("NK_ENV_UTF8_TEST") == 0);
    out[0] = 'x';
    assert(nk_platform_env_utf8("NK_ENV_UTF8_TEST", out, sizeof(out)) == 0 && out[0] == '\0');
    assert(setenv("NK_ENV_UTF8_TEST", "", 1) == 0);
    out[0] = 'x';
    assert(nk_platform_env_utf8("NK_ENV_UTF8_TEST", out, sizeof(out)) == 1 && out[0] == '\0');
    assert(setenv("NK_ENV_UTF8_TEST", expected, 1) == 0);
    assert(nk_platform_env_utf8("NK_ENV_UTF8_TEST", out, sizeof(out)) == 1 && strcmp(out, expected) == 0);
    assert(nk_platform_env_utf8("NK_ENV_UTF8_TEST", out, 11) == 1 && strcmp(out, expected) == 0);
    out[0] = 'x';
    assert(nk_platform_env_utf8("NK_ENV_UTF8_TEST", out, 10) == -1 && out[0] == '\0');
    assert(unsetenv("NK_ENV_UTF8_TEST") == 0);
}

static void scratch_root(char *root, size_t capacity, const char *name) {
    snprintf(root, capacity, "%s/%s-XXXXXX",
             getenv("TMPDIR") && getenv("TMPDIR")[0] ? getenv("TMPDIR") : "/tmp", name);
    assert(mkdtemp(root) != NULL);
}

/* 12. nk_platform_mkdir_p_private follows a symlink at an ancestor that already exists
 * (/home -> var/home on Fedora Silverblue, /tmp -> private/tmp on macOS) and still refuses a
 * symlink as the final folder. It used to lstat every prefix, so any data path under a
 * symlinked folder failed and every library lock with it. */
static void mkdir_private_symlink_subtest(void) {
    printf("[POSIX_PROCESS_TEST] Subtest 12: a symlinked ancestor of a private folder\n");
    fflush(stdout);
    char root[NK_MAX_PATH];
    scratch_root(root, sizeof(root), "nk-mkdir-private");
    char real[NK_MAX_PATH + 16], link[NK_MAX_PATH + 16], below[NK_MAX_PATH + 32];
    char leaf[NK_MAX_PATH + 32], mid[NK_MAX_PATH + 32];
    snprintf(real, sizeof(real), "%s/real", root);
    snprintf(link, sizeof(link), "%s/link", root);
    snprintf(below, sizeof(below), "%s/link/a/b", root);
    snprintf(mid, sizeof(mid), "%s/real/a", root);
    snprintf(leaf, sizeof(leaf), "%s/real/a/b", root);
    assert(mkdir(real, 0700) == 0);
    assert(symlink("real", link) == 0);

    assert(nk_platform_mkdir_p_private(below));
    /* One descriptor answers for the folder itself, so its kind and its mode are said
       of the same folder; O_NOFOLLOW refuses a link in the leaf's place. */
    int leaf_fd = open(leaf, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    assert(leaf_fd >= 0);
    struct stat st;
    assert(fstat(leaf_fd, &st) == 0 && S_ISDIR(st.st_mode));
    assert((st.st_mode & 0777) == 0700);
    assert(close(leaf_fd) == 0);
    assert(!nk_platform_mkdir_p_private(link));          /* a final symlink stays refused */

    rmdir(leaf);
    rmdir(mid);
    remove(link);
    rmdir(real);
    rmdir(root);
}

/* A folder on a read-only mount is told from one this user may not write (#4057). */
static void folder_read_only_subtest(void) {
    printf("[POSIX_PROCESS_TEST] Subtest: a read-only file system\n");
    char root[NK_MAX_PATH], missing[NK_MAX_PATH + 16];
    scratch_root(root, sizeof(root), "nk-read-only");
    snprintf(missing, sizeof(missing), "%s/missing", root);
    assert(!nk_platform_folder_is_read_only(root));
    assert(chmod(root, 0500) == 0);
    assert(!nk_platform_folder_is_read_only(root));
    assert(!nk_platform_folder_is_read_only(missing));
    assert(!nk_platform_folder_is_read_only(""));
    assert(!nk_platform_folder_is_read_only(NULL));
    rmdir(root);
#if defined(__linux__) && !defined(__ANDROID__)
    /* A test cannot mount without privileges, so ask about a read-only mount this system
       already has. The device number tells it from another file system mounted over it. */
    FILE *mounts = fopen("/proc/self/mountinfo", "r");
    char line[4096], folder[NK_MAX_PATH], options[NK_MAX_PATH];
    bool found = false;
    while (mounts && !found && fgets(line, sizeof(line), mounts)) {
        unsigned int device_major = 0u, device_minor = 0u;
        struct stat st;
        if (sscanf(line, "%*s %*s %u:%u %*s %511s %511s", &device_major, &device_minor, folder,
                   options) != 4 ||
            (strcmp(options, "ro") != 0 && strncmp(options, "ro,", 3) != 0) ||
            stat(folder, &st) != 0 || major(st.st_dev) != device_major ||
            minor(st.st_dev) != device_minor) continue;
        found = true;
        assert(nk_platform_folder_is_read_only(folder));
    }
    if (mounts) fclose(mounts);
    if (!found) printf("[POSIX_PROCESS_TEST] SKIP: this system has no read-only mount to ask about\n");
#endif
}

/* 13. The per-user folders nk_platform_get_path creates are owner-only. They were made
 * 0755, so under umask 022 other local users could list and read saves and logs. */
static void get_path_private_subtest(void) {
    printf("[POSIX_PROCESS_TEST] Subtest 13: per-user folders are created owner-only\n");
    fflush(stdout);
    char root[NK_MAX_PATH];
    scratch_root(root, sizeof(root), "nk-get-path");
    char data_root[NK_MAX_PATH + 16];
    snprintf(data_root, sizeof(data_root), "%s/data", root);
    mode_t old_mask = umask(022);
    assert(nk_platform_set_app_data_dir_override(data_root));
    char saves[NK_MAX_PATH];
    assert(nk_platform_get_path(NK_PATH_SAVES, saves, sizeof(saves)));
    assert(nk_platform_set_app_data_dir_override(NULL));
    umask(old_mask);
    struct stat st;
    assert(stat(data_root, &st) == 0 && S_ISDIR(st.st_mode));
    assert((st.st_mode & 0777) == 0700);
    assert(stat(saves, &st) == 0 && S_ISDIR(st.st_mode));
    assert((st.st_mode & 0777) == 0700);
    assert(nk_platform_remove_tree(root, NULL));
}

struct listed_names {
    int hidden;
    int shown;
    int other;
};

static bool count_listed_name(const char *name, void *ctx) {
    struct listed_names *seen = (struct listed_names *)ctx;
    if (strcmp(name, ".hidden.json") == 0) seen->hidden++;
    else if (strcmp(name, "shown.json") == 0) seen->shown++;
    else seen->other++;
    return true;
}

/* Writes `text` as the whole file at `path`. */
static void write_text_file(const char *path, const char *text) {
    FILE *file = fopen(path, "wb");
    assert(file != NULL);
    assert(fputs(text, file) >= 0);
    assert(fclose(file) == 0);
}

/* The whole file at `path` as text, or "" when it does not exist. */
static const char *read_text_file(const char *path, char *out, size_t out_size) {
    FILE *file = fopen(path, "rb");
    out[0] = '\0';
    if (!file) return out;
    size_t n = fread(out, 1u, out_size - 1u, file);
    out[n] = '\0';
    fclose(file);
    return out;
}

/* dir/leaf into out, a NK_MAX_PATH buffer. */
static void in_dir(char *out, const char *dir, const char *leaf) {
    int n = snprintf(out, NK_MAX_PATH, "%s/%s", dir, leaf);
    assert(n > 0 && (size_t)n < NK_MAX_PATH);
}

/* 17. Android's launcher keeps its own log, rotated (nk_platform_setup_standard_streams): each
 * start sets the earlier runs' files aside, newest first, and drops the oldest beyond `keep`;
 * a copy that is missing is skipped, and the numbers go before the extension. */
static void log_rotation_subtest(void) {
    printf("[POSIX_PROCESS_TEST] Subtest 17: log files rotate, newest first\n");
    fflush(stdout);
    char dir[NK_MAX_PATH];
    char path[NK_MAX_PATH];
    char copy[NK_MAX_PATH];
    char text[64];
    snprintf(dir, sizeof(dir), "%s/posix_log_rotation_XXXXXX", SR_SELFTEST_BUILD_ROOT);
    assert(mkdtemp(dir) != NULL);
    in_dir(path, dir, "player-output.txt");

    /* Nothing there yet: nothing to move, and that is not a failure. */
    assert(nk_platform_rotate_log_files(path, 2u));
    for (int run = 1; run <= 4; run++) {
        snprintf(text, sizeof(text), "run %d\n", run);
        write_text_file(path, text);
        assert(nk_platform_rotate_log_files(path, 2u));
        assert(access(path, F_OK) != 0);   /* free for the next run to create */
    }
    in_dir(copy, dir, "player-output.1.txt");
    assert(strcmp(read_text_file(copy, text, sizeof(text)), "run 4\n") == 0);
    in_dir(copy, dir, "player-output.2.txt");
    assert(strcmp(read_text_file(copy, text, sizeof(text)), "run 3\n") == 0);
    in_dir(copy, dir, "player-output.3.txt");
    assert(access(copy, F_OK) != 0);   /* beyond keep: gone, not kept */

    /* A gap in the copies is skipped; a name with no extension, or only a leading dot, takes
       the number at its end. */
    in_dir(copy, dir, "player-output.1.txt");
    assert(remove(copy) == 0);
    write_text_file(path, "run 5\n");
    assert(nk_platform_rotate_log_files(path, 2u));
    assert(strcmp(read_text_file(copy, text, sizeof(text)), "run 5\n") == 0);
    in_dir(copy, dir, "player-output.2.txt");
    assert(access(copy, F_OK) != 0);   /* the oldest copy still goes first */
    in_dir(path, dir, ".log");
    write_text_file(path, "dot\n");
    assert(nk_platform_rotate_log_files(path, 1u));
    in_dir(copy, dir, ".log.1");
    assert(strcmp(read_text_file(copy, text, sizeof(text)), "dot\n") == 0);

    /* keep 0 keeps no copy; an over-long name is refused, not truncated. */
    write_text_file(path, "dot\n");
    assert(nk_platform_rotate_log_files(path, 0u));
    assert(access(path, F_OK) != 0);
    char long_path[NK_MAX_PATH + 8];
    memset(long_path, 'a', sizeof(long_path) - 1u);
    long_path[sizeof(long_path) - 1u] = '\0';
    assert(!nk_platform_rotate_log_files(long_path, 2u));
    assert(!nk_platform_rotate_log_files("", 2u));

    const char *leaves[] = { "player-output.1.txt", "player-output.2.txt", ".log.1" };
    for (size_t i = 0; i < sizeof(leaves) / sizeof(leaves[0]); i++) {
        in_dir(copy, dir, leaves[i]);
        (void)remove(copy);
    }
    assert(rmdir(dir) == 0);
}

/* 14. nk_platform_list_files lists a file whose name starts with a dot, as the Win32 backend
 * does and as nk_platform.h says ("each regular file directly inside dir"). POSIX dropped
 * every such name, so a caller saw different files on the two hosts. */
static void list_files_dot_subtest(void) {
    printf("[POSIX_PROCESS_TEST] Subtest 14: list_files lists dot-files\n");
    fflush(stdout);
    char root[NK_MAX_PATH];
    scratch_root(root, sizeof(root), "nk-list-files");
    char hidden[NK_MAX_PATH + 32], shown[NK_MAX_PATH + 32], sub[NK_MAX_PATH + 32];
    snprintf(hidden, sizeof(hidden), "%s/.hidden.json", root);
    snprintf(shown, sizeof(shown), "%s/shown.json", root);
    snprintf(sub, sizeof(sub), "%s/.sub", root);
    touch(hidden);
    touch(shown);
    assert(mkdir(sub, 0700) == 0);
    struct listed_names seen = { 0, 0, 0 };
    assert(nk_platform_list_files(root, count_listed_name, &seen));
    assert(seen.hidden == 1 && seen.shown == 1 && seen.other == 0);
    rmdir(sub);
    remove(shown);
    remove(hidden);
    rmdir(root);
}

/* 15. A child starts with no signal blocked and SIGPIPE at its default, whatever the spawning
 * thread had. SDL's threads block SIGTERM and the player starts games from one, so the child
 * kept SIGTERM blocked and every Stop waited out the grace period and ended in SIGKILL. */
static void child_signal_state_subtest(void) {
    printf("[POSIX_PROCESS_TEST] Subtest 15: a child does not inherit blocked signals\n");
    fflush(stdout);
    sigset_t block, old_set;
    sigemptyset(&block);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGINT);
    assert(sigprocmask(SIG_BLOCK, &block, &old_set) == 0);
    struct sigaction ignore, old_pipe;
    memset(&ignore, 0, sizeof(ignore));
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    assert(sigaction(SIGPIPE, &ignore, &old_pipe) == 0);

    NkProcessHandle child;
    memset(&child, 0, sizeof(child));
    bool started = spawn_self("--child-mask", "", &child);
    assert(sigaction(SIGPIPE, &old_pipe, NULL) == 0);
    assert(sigprocmask(SIG_SETMASK, &old_set, NULL) == 0);
    assert(started);
    assert(nk_platform_wait_process(&child, 10000) == 0);
    nk_platform_close_process(&child);
}

#if !defined(__ANDROID__)
/* 16. A program that exists but cannot be executed fails the spawn with exec's errno. The
 * spawn reported success with spawn_error 0, and the caller only later saw exit code 127. */
static void exec_failure_subtest(void) {
    printf("[POSIX_PROCESS_TEST] Subtest 16: a failed exec fails the spawn with its errno\n");
    fflush(stdout);
    char root[NK_MAX_PATH];
    scratch_root(root, sizeof(root), "nk-exec-fail");
    char plain[NK_MAX_PATH + 32], missing[NK_MAX_PATH + 32];
    snprintf(plain, sizeof(plain), "%s/not-executable", root);
    snprintf(missing, sizeof(missing), "%s/missing", root);
    touch(plain);
    assert(chmod(plain, 0600) == 0);

    NkProcessHandle child;
    memset(&child, 0, sizeof(child));
    const char *argv_plain[] = { plain, NULL };
    assert(!nk_platform_spawn_process(plain, argv_plain, NULL, NULL, NULL, &child));
    assert(child.spawn_error == EACCES);
    assert(!child.is_active && child.process_id == 0);

    memset(&child, 0, sizeof(child));
    const char *argv_missing[] = { missing, NULL };
    assert(!nk_platform_spawn_process(missing, argv_missing, NULL, NULL, NULL, &child));
    assert(child.spawn_error == ENOENT);
    assert(!child.is_active && child.process_id == 0);

    /* A working folder that cannot be entered fails the same way, before exec. */
    memset(&child, 0, sizeof(child));
    const char *argv_self[] = { s_self, "--child-exit", "0", NULL };
    assert(!nk_platform_spawn_process(s_self, argv_self, NULL, missing, NULL, &child));
    assert(child.spawn_error == ENOENT);

    remove(plain);
    rmdir(root);
}

/* What one spawn of subtest 18 is given, and what it must do. */
typedef enum {
    FD_CASE_INPUT,          /* an input and a log: the child runs */
    FD_CASE_EXEC_FAILURE,   /* the program is missing */
    FD_CASE_LOG_FAILURE,    /* the log's folder is missing */
    FD_CASE_NO_INPUT,       /* a log alone: the child runs */
    FD_CASE_COUNT
} FdCase;

static void fd_set_read(bool open_fds[FD_TEST_LIMIT]) {
    for (int fd = 0; fd < FD_TEST_LIMIT; fd++) open_fds[fd] = fcntl(fd, F_GETFD) != -1;
}

/* One spawn with the descriptors from first_closed to 2 closed (3: none), in a process of its
 * own: 0, or the number of the check that failed. No assert here, since standard error may be
 * one of the closed ones. */
static int fd_case_run(int first_closed, FdCase which, const char *input_path,
                       const char *log_path, const char *missing_path) {
    static const char *const environment[] = { "PATH=/usr/bin:/bin", NULL };
    const bool with_input = which != FD_CASE_NO_INPUT;
    const char *program = which == FD_CASE_EXEC_FAILURE ? missing_path : s_self;
    const char *log = which == FD_CASE_LOG_FAILURE ? missing_path : log_path;
    /* Without an input the child has its parent's own standard input, or none. */
    const char *argv[] = { program, "--child-fds", with_input || first_closed > 0 ? "012" : "12",
                           with_input ? FD_TEST_INPUT : "", NULL };
    bool before[FD_TEST_LIMIT], after[FD_TEST_LIMIT];
    struct stat input_before, input_after;
    NkProcessHandle child;
    int input = -1;
    for (int fd = first_closed; fd < FD_TEST_LIMIT; fd++) close(fd);
    if (with_input) {
        /* The lowest free descriptor: 0, 1 or 2 itself when that one is closed. */
        input = open(input_path, O_RDONLY | O_CLOEXEC);
        if (input != first_closed || fstat(input, &input_before) != 0) return 1;
    }
    fd_set_read(before);
    memset(&child, 0, sizeof(child));
    bool started = with_input
        ? nk_platform_spawn_tool_with_input(program, argv, environment, input, log, &child)
        : nk_platform_spawn_tool(program, argv, environment, NULL, log, &child);
    if (which == FD_CASE_EXEC_FAILURE || which == FD_CASE_LOG_FAILURE) {
        if (started) return 2;
        if (child.spawn_error != ENOENT) return 3;
        if (child.is_active || child.process_id != 0) return 4;
    } else {
        if (!started) return 5;
        int code = nk_platform_wait_process(&child, 10000);
        nk_platform_close_process(&child);
        if (code != 0) return code > 0 ? code : 6;
    }
    /* The spawner leaves its caller's descriptors as they were, the input included. */
    fd_set_read(after);
    if (memcmp(before, after, sizeof(before)) != 0) return 7;
    if (with_input && (fstat(input, &input_after) != 0 ||
                       input_after.st_dev != input_before.st_dev ||
                       input_after.st_ino != input_before.st_ino)) return 8;
    return 0;
}

/* 18. A spawn keeps its descriptors apart whichever of 0, 1 and 2 the player was started
 * without (#5384): the next files opened take those numbers, and the child's redirection must
 * not land on one still in use, nor the spawner close one that is its caller's. */
static void standard_descriptor_subtest(void) {
    static const char *const names[FD_CASE_COUNT] = { "input", "exec failure", "log failure",
                                                      "no input" };
    printf("[POSIX_PROCESS_TEST] Subtest 18: spawns with standard descriptors closed\n");
    fflush(stdout);
    char root[NK_MAX_PATH];
    char input[NK_MAX_PATH + 32], log[NK_MAX_PATH + 32], missing[NK_MAX_PATH + 48];
    int failures = 0;
    scratch_root(root, sizeof(root), "nk-spawn-fds");
    snprintf(input, sizeof(input), "%s/input", root);
    snprintf(log, sizeof(log), "%s/log", root);
    snprintf(missing, sizeof(missing), "%s/missing/file", root);
    write_text_file(input, FD_TEST_INPUT);
    for (int first_closed = 0; first_closed <= 3; first_closed++) {
        for (int which = 0; which < FD_CASE_COUNT; which++) {
            char text[64] = "";
            int status = 0;
            remove(log);
            fflush(NULL);
            pid_t pid = fork();
            assert(pid >= 0);
            if (pid == 0) _exit(fd_case_run(first_closed, (FdCase)which, input, log, missing));
            assert(waitpid(pid, &status, 0) == pid);
            int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            if (code == 0 && (which == FD_CASE_INPUT || which == FD_CASE_NO_INPUT) &&
                strcmp(read_text_file(log, text, sizeof(text)), "out err ") != 0) code = 9;
            if (code != 0) {
                fprintf(stderr, "[POSIX_PROCESS_TEST] %s, closed from %d (3: none): check %d\n",
                        names[which], first_closed, code);
                failures++;
            }
        }
    }
    assert(failures == 0);
    remove(input);
    remove(log);
    rmdir(root);
}
#endif

static bool s_refuse_noreplace;
/* What the refused calls answer: by default what Linux gives for a file system without them. */
static int s_refused_link = EPERM, s_refused_rename = EINVAL;

#if defined(__linux__) && defined(SYS_renameat2)
/* The platform code's link() and syscall(): this program's own definitions come before libc's, so
 * a file system without hard links that refuses renameat2's flags can be played on any other. */
int link(const char *from, const char *to) {
    static int (*next)(const char *, const char *);
    if (s_refuse_noreplace) {
        errno = s_refused_link;
        return -1;
    }
    if (!next) *(void **)&next = dlsym(RTLD_NEXT, "link");
    assert(next);
    return next(from, to);
}

/* No call in this program or the platform code passes more than five arguments. */
long syscall(long number, ...) {
    static long (*next)(long, ...);
    long a[5];
    va_list args;
    va_start(args, number);
    for (int i = 0; i < 5; i++) a[i] = va_arg(args, long);
    va_end(args);
    if (s_refuse_noreplace && number == SYS_renameat2) {
        errno = s_refused_rename;
        return -1;
    }
    if (!next) *(void **)&next = dlsym(RTLD_NEXT, "syscall");
    assert(next);
    return next(number, a[0], a[1], a[2], a[3], a[4]);
}
#endif

static void folder_move_file(const char *path) {
    FILE *file = fopen(path, "wb");
    assert(file && fclose(file) == 0);
}

/* #5565: a finished folder is moved into place without replacing anything, also where the file
 * system knows neither hard links nor renameat2's no-replace flag. A file is refused there: a
 * plain rename could replace another one. */
static void folder_move_subtest(void) {
    printf("[POSIX_PROCESS_TEST] Subtest: a folder moves into place and replaces nothing\n");
    char root[NK_MAX_PATH], from[NK_MAX_PATH + 16], to[NK_MAX_PATH + 16];
    char staged[NK_MAX_PATH + 32], entry[NK_MAX_PATH + 32];
    scratch_root(root, sizeof(root), "nk-folder-move");
    snprintf(from, sizeof(from), "%s/new", root);
    snprintf(to, sizeof(to), "%s/place", root);
    snprintf(staged, sizeof(staged), "%s/save.bin", from);
    snprintf(entry, sizeof(entry), "%s/save.bin", to);
    for (int refuse = 0; refuse < 2; refuse++) {
        s_refuse_noreplace = refuse != 0;
        assert(mkdir(from, 0700) == 0);
        folder_move_file(staged);
        assert(nk_rename_noreplace_utf8(from, to) == 0);
        assert(!nk_platform_path_missing(entry) && nk_platform_path_missing(from));
        /* Taken by a folder with a file in it, an empty folder, a link to nowhere and a file. */
        assert(mkdir(from, 0700) == 0);
        assert(nk_rename_noreplace_utf8(from, to) == 1 && !nk_platform_path_missing(entry));
        assert(unlink(entry) == 0);
        assert(nk_rename_noreplace_utf8(from, to) == 1 && !nk_platform_path_missing(from));
        assert(rmdir(to) == 0 && symlink("nowhere", to) == 0);
        assert(nk_rename_noreplace_utf8(from, to) == 1 && unlink(to) == 0);
        folder_move_file(to);
        assert(nk_rename_noreplace_utf8(from, to) == 1 && unlink(to) == 0);
        assert(rmdir(from) == 0);
        assert(nk_rename_noreplace_utf8(from, to) == -1);   /* nothing to move */
        /* A part of the new path is a file: a failure, not a taken name. */
        assert(mkdir(from, 0700) == 0);
        folder_move_file(to);
        assert(nk_rename_noreplace_utf8(from, entry) == -1);
        assert(unlink(to) == 0 && rmdir(from) == 0);
    }
#if defined(__linux__) && defined(SYS_renameat2)
    folder_move_file(from);
    assert(nk_rename_noreplace_utf8(from, to) == -1);
    assert(!nk_platform_path_missing(from) && nk_platform_path_missing(to) && unlink(from) == 0);
#endif
    s_refuse_noreplace = false;
    assert(rmdir(root) == 0);
}

#if defined(__linux__) && defined(SYS_renameat2)
static void drive_write(const char *path, const char *text) {
    FILE *file = fopen(path, "wb");
    assert(file && fputs(text, file) >= 0 && fclose(file) == 0);
}

static void drive_expect(const char *path, const char *text) {
    char read[64];
    FILE *file = fopen(path, "rb");
    assert(file);
    size_t length = fread(read, 1u, sizeof(read) - 1u, file);
    assert(fclose(file) == 0);
    read[length] = '\0';
    assert(strcmp(read, text) == 0);
}

typedef struct {
    char name[128];
} DriveFind;

static bool drive_find_aside(const char *name, bool is_dir, void *ctx) {
    DriveFind *find = (DriveFind *)ctx;
    if (is_dir && strncmp(name, "set-aside-", 10u) == 0)
        snprintf(find->name, sizeof(find->name), "%s", name);
    return true;
}

/* The first move of the saves in `saves`, as a start makes it under the stick lock. */
static void drive_first_move(const char *saves) {
    NkMemstickPaths paths;
    NkFileLock lock;
    char error[512] = "";
    assert(nk_memstick_layout_paths(saves, &paths));
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 20000u));
    NkMemstickSharedResult ready = nk_memstick_open_shared(saves, NULL, NULL, error, sizeof(error));
    if (ready == NK_MEMSTICK_SHARED_NEEDS_PLAN) {
        NkMemstickSavePlan plan;
        assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
        ready = nk_memstick_prepare_shared(saves, &plan, "test", error, sizeof(error));
        nk_memstick_save_plan_free(&plan);
    }
    if (ready == NK_MEMSTICK_SHARED_MOVING) {
        bool complete = false;
        assert(nk_memstick_savedata_move_resume(saves, 0u, &complete) ==
               NK_MEMSTICK_COLLISION_COPIED && complete);
        ready = nk_memstick_prepare_shared(saves, NULL, "test", error, sizeof(error));
    }
    if (ready != NK_MEMSTICK_SHARED_READY)
        printf("[POSIX_PROCESS_TEST] first move: %d %s\n", (int)ready, error);
    fflush(stdout);
    nk_platform_file_lock_release(&lock);
    assert(ready == NK_MEMSTICK_SHARED_READY);
}

/* #5948: on a drive with neither hard links nor a no-replace rename the first move could not
 * write its plan, so no game started, even without old saves. Under the stick lock a file moves
 * there with a check and a plain rename, which replaces nothing, and only when both calls said
 * that the drive does not have them. */
static void drive_without_links_subtest(void) {
    printf("[POSIX_PROCESS_TEST] Subtest: the first move on a drive without hard links\n");
    fflush(stdout);
    char root[NK_MAX_PATH], from[NK_MAX_PATH + 16], to[NK_MAX_PATH + 16];
    char path[NK_MAX_PATH + 256];
    scratch_root(root, sizeof(root), "nk-no-links");
    snprintf(from, sizeof(from), "%s/new", root);
    snprintf(to, sizeof(to), "%s/place", root);
    s_refuse_noreplace = true;

    drive_write(from, "new");
    drive_write(to, "kept");
    assert(nk_rename_noreplace_locked_utf8(from, to) == 1);
    drive_expect(to, "kept");
    drive_expect(from, "new");
    assert(unlink(to) == 0 && symlink("nowhere", to) == 0);
    assert(nk_rename_noreplace_locked_utf8(from, to) == 1 && unlink(to) == 0);

    /* Any other answer from either call is a failure, and no plain rename follows it. */
    const struct { int link, rename; } failures[] = {
        {EIO, EINVAL}, {EACCES, EINVAL}, {ENOSPC, EINVAL}, {EPERM, EIO}, {EPERM, EPERM}};
    for (size_t i = 0; i < sizeof(failures) / sizeof(failures[0]); i++) {
        s_refused_link = failures[i].link;
        s_refused_rename = failures[i].rename;
        assert(nk_rename_noreplace_locked_utf8(from, to) == -1);
        assert(nk_platform_path_missing(to));
        drive_expect(from, "new");
    }
    const struct { int link, rename; } unsupported[] = {
        {EPERM, EINVAL}, {ENOSYS, ENOSYS}, {EOPNOTSUPP, EOPNOTSUPP}};
    for (size_t i = 0; i < sizeof(unsupported) / sizeof(unsupported[0]); i++) {
        s_refused_link = unsupported[i].link;
        s_refused_rename = unsupported[i].rename;
        assert(nk_rename_noreplace_utf8(from, to) == -1 && nk_platform_path_missing(to));
        assert(nk_rename_noreplace_locked_utf8(from, to) == 0 && nk_platform_path_missing(from));
        drive_expect(to, "new");
        assert(rename(to, from) == 0);
    }
    s_refused_link = EPERM;
    s_refused_rename = EINVAL;
    assert(unlink(from) == 0);

    /* No old saves, then an old save folder and a loose file, moved by two starts at once. */
    for (int saved = 0; saved < 2; saved++) {
        char saves[NK_MAX_PATH + 16];
        snprintf(saves, sizeof(saves), "%s/saves%d", root, saved);
        assert(mkdir(saves, 0700) == 0);
        if (saved) {
            snprintf(path, sizeof(path), "%s/TEST05948/PSP/SAVEDATA/TEST05948DATA", saves);
            assert(nk_platform_mkdir_p(path));
            snprintf(path, sizeof(path), "%s/TEST05948/PSP/SAVEDATA/TEST05948DATA/DATA.BIN", saves);
            drive_write(path, "progress");
            snprintf(path, sizeof(path), "%s/TEST05948/PSP/SAVEDATA/LOOSE.BIN", saves);
            drive_write(path, "loose");
        }
        pid_t starts[2];
        fflush(stdout);
        for (int i = 0; i < 2; i++) {
            starts[i] = fork();
            assert(starts[i] >= 0);
            if (starts[i] == 0) {
                drive_first_move(saves);
                _exit(0);
            }
        }
        for (int i = 0; i < 2; i++) {
            int status = -1;
            assert(waitpid(starts[i], &status, 0) == starts[i]);
            assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        }
        if (saved) {
            snprintf(path, sizeof(path), "%s/Memory Stick/PSP/SAVEDATA/TEST05948DATA/DATA.BIN", saves);
            drive_expect(path, "progress");
            snprintf(path, sizeof(path), "%s/Memory Stick/PSP/SAVEDATA/LOOSE.BIN", saves);
            drive_expect(path, "loose");
            snprintf(path, sizeof(path), "%s/TEST05948/PSP/SAVEDATA/LOOSE.BIN", saves);
            drive_expect(path, "loose");
        }
    }

    /* #5944 there: the move stops part way and a file manager leaves files in the copy. The next
       start sets them aside and goes on. Failing before: a file could not be moved aside there, so
       every start was refused until it was deleted by hand. */
    {
        static const char *const strays[] = {"desktop.ini", "PSP/SAVEDATA/TEST05948DATA/.DS_Store"};
        char saves[NK_MAX_PATH + 16], error[512] = "";
        NkMemstickPaths paths;
        NkFileLock lock;
        NkMemstickSavePlan plan;
        DriveFind aside = {{0}};
        bool complete = true;
        snprintf(saves, sizeof(saves), "%s/stray", root);
        snprintf(path, sizeof(path), "%s/TEST05948/PSP/SAVEDATA/TEST05948DATA", saves);
        assert(nk_platform_mkdir_p(path));
        snprintf(path, sizeof(path), "%s/TEST05948/PSP/SAVEDATA/TEST05948DATA/DATA.BIN", saves);
        drive_write(path, "progress");
        assert(nk_memstick_layout_paths(saves, &paths));
        assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
        assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
        assert(nk_memstick_open_shared(saves, &plan, "test", error, sizeof(error)) ==
               NK_MEMSTICK_SHARED_MOVING);
        nk_memstick_save_plan_free(&plan);
        assert(nk_memstick_savedata_move_resume(saves, 1u, &complete) ==
               NK_MEMSTICK_COLLISION_COPIED);
        nk_platform_file_lock_release(&lock);
        assert(nk_platform_path_missing(paths.stick));
        for (size_t i = 0; i < sizeof(strays) / sizeof(strays[0]); i++) {
            snprintf(path, sizeof(path), "%s/%s", paths.staging, strays[i]);
            drive_write(path, strays[i]);
        }
        drive_first_move(saves);
        snprintf(path, sizeof(path), "%s/PSP/SAVEDATA/TEST05948DATA/DATA.BIN", paths.stick);
        drive_expect(path, "progress");
        assert(nk_platform_list_dir(paths.migration, drive_find_aside, &aside) && aside.name[0]);
        for (size_t i = 0; i < sizeof(strays) / sizeof(strays[0]); i++) {
            snprintf(path, sizeof(path), "%s/%s", paths.stick, strays[i]);
            assert(nk_platform_path_missing(path));
            snprintf(path, sizeof(path), "%s/%s/Memory Stick.moving/%s", paths.migration, aside.name,
                     strays[i]);
            drive_expect(path, strays[i]);
        }
    }
    s_refuse_noreplace = false;
    assert(nk_platform_remove_tree(root, NULL));
}
#endif

/* ---- The stop: every way a forced close could miss ------------------------------------- */

/* The two numbers a stop child wrote to `path`; false after 10 s. */
static bool stop_read_mark(const char *path, long *first, long *second) {
    for (int i = 0; i < 1000; i++) {
        FILE *f = fopen(path, "r");
        if (f) {
            int got = fscanf(f, "%ld %ld", first, second);
            fclose(f);
            if (got == 2) return true;
        }
        pause_ms(10);
    }
    return false;
}

/* Whether a process that is not this test's child has ended: gone, or ended and waiting for
   whoever took it over to take its end. */
static bool stop_process_ended(pid_t pid) {
    if (kill(pid, 0) != 0 && errno == ESRCH) return true;
#if defined(__linux__)
    char path[64], text[512];
    snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid);
    FILE *f = fopen(path, "r");
    if (!f) return true;
    size_t got = fread(text, 1, sizeof(text) - 1u, f);
    fclose(f);
    text[got] = '\0';
    const char *state = strrchr(text, ')');
    return state && (state[2] == 'Z' || state[2] == 'X');
#else
    return false;
#endif
}

/* Whether `pid` ended within `ms`. It is killed here whatever the answer, so a failed case
   leaves nothing behind. */
static bool stop_ended_within(pid_t pid, int ms) {
    bool ended = false;
    for (int waited = 0; !ended && waited <= ms; waited += 10) {
        ended = stop_process_ended(pid);
        if (!ended) pause_ms(10);
    }
    if (!ended) (void)kill(pid, SIGKILL);
    return ended;
}

/* Each case says its own result, so one run shows every case that fails; the test fails at
   its end when any did. */
static int s_stop_cases_failed;

static void stop_case(const char *what, bool passed) {
    printf("[POSIX_PROCESS_TEST] STOP_CASE %s: %s\n", what, passed ? "PASS" : "FAIL");
    fflush(stdout);
    if (!passed) s_stop_cases_failed++;
}

static void stop_started_outside_case(const char *root, bool with_pidfd) {
    char mark[NK_MAX_PATH];
    long first = 0, second = 0;
    NkProcessHandle game;
    in_dir(mark, root, with_pidfd ? "outside" : "outside-by-number");
    memset(&game, 0, sizeof(game));
    assert(spawn_self("--child-started-outside", mark, &game));
    assert(stop_read_mark(mark, &first, &second) && first > 0 && second > 0);
    assert(getpgid((pid_t)first) != (pid_t)game.process_id);   /* outside the game's group */
    assert(getpgid((pid_t)second) != (pid_t)game.process_id);
    nk_platform_terminate_process(&game);
    bool game_ended = !game.is_active;
    bool first_ended = stop_ended_within((pid_t)first, 2000);
    bool second_ended = stop_ended_within((pid_t)second, 2000);
    nk_platform_close_process(&game);
    stop_case(with_pidfd ? "what the child started outside its group ends too"
                         : "what the child started outside its group ends too, without pidfds",
              game_ended && first_ended && second_ended);
    assert(unlink(mark) == 0);
}

static void stop_ways_out_subtest(void) {
    char root[NK_MAX_PATH], mark[NK_MAX_PATH];
    long first = 0, second = 0;
    struct timespec t0, t1;
    NkProcessHandle game, other;
    scratch_root(root, sizeof(root), "nk-stop");

    /* 19. A game that left its process group: the group's signal finds nobody, so the game
     * itself is signalled too. Failing before: it ran on after the stop. */
    printf("[POSIX_PROCESS_TEST] Subtest 19: a stop ends a child that left its process group\n");
    fflush(stdout);
    in_dir(mark, root, "left-group");
    memset(&game, 0, sizeof(game));
    assert(spawn_self("--child-left-group", mark, &game));
    assert(stop_read_mark(mark, &first, &second) && first == (long)game.process_id);
    assert(getpgid((pid_t)game.process_id) == getpgrp());
    assert(clock_gettime(CLOCK_MONOTONIC, &t0) == 0);
    nk_platform_terminate_process(&game);
    assert(clock_gettime(CLOCK_MONOTONIC, &t1) == 0);
    /* Asked, not forced: it ended on the request, and it is reaped. */
    bool left_group_ended = !game.is_active && !nk_platform_is_process_running(&game) &&
                            elapsed_ms(&t0, &t1) < 1500.0 &&
                            kill((pid_t)game.process_id, 0) != 0 && errno == ESRCH;
    if (!left_group_ended) {
        int status = 0;
        (void)kill((pid_t)game.process_id, SIGKILL);
        (void)waitpid((pid_t)game.process_id, &status, 0);
    }
    stop_case("a child that left its process group", left_group_ended);
    nk_platform_close_process(&game);
    assert(unlink(mark) == 0);

    /* 20. What the game started outside its group, and what that started, ends with it: found
     * by their parents before the first signal. Failing before: both ran on. */
#if defined(__linux__)
    printf("[POSIX_PROCESS_TEST] Subtest 20: a stop ends what the child started outside its group\n");
    fflush(stdout);
    stop_started_outside_case(root, true);
#if defined(NK_PLATFORM_HAS_STOP_TEST_SEAM)
    /* The same where the system has no pidfds: each is taken by its number and start time. */
    nk_platform_test_set_no_pidfd(true);
    stop_started_outside_case(root, false);
    nk_platform_test_set_no_pidfd(false);
#else
    printf("[POSIX_PROCESS_TEST] Subtest 20 without pidfds: NOT_RUN (built without the "
           "platform's stop seam; tools.test_native_host_backends builds with it)\n");
#endif
#else
    printf("[POSIX_PROCESS_TEST] Subtest 20: NOT_RUN (this system has no /proc to ask who "
           "started whom)\n");
#endif

    /* 21. A stopped game is continued, so it acts on the request at once and is not left
     * waiting for the forced close. Failing before: the request stayed pending for the whole
     * two seconds, and only the forced close ended it. */
    printf("[POSIX_PROCESS_TEST] Subtest 21: a stop ends a stopped child on the request\n");
    fflush(stdout);
    in_dir(mark, root, "stopped");
    memset(&game, 0, sizeof(game));
    assert(spawn_self("--child-stopped", mark, &game));
    assert(stop_read_mark(mark, &first, &second));
    bool is_stopped = false;
    for (int i = 0; i < 1000 && !is_stopped; i++) {
        int status = 0;
        is_stopped = waitpid((pid_t)game.process_id, &status, WUNTRACED | WNOHANG) ==
                         (pid_t)game.process_id && WIFSTOPPED(status);
        if (!is_stopped) pause_ms(10);
    }
    assert(is_stopped);
    assert(clock_gettime(CLOCK_MONOTONIC, &t0) == 0);
    nk_platform_terminate_process(&game);
    assert(clock_gettime(CLOCK_MONOTONIC, &t1) == 0);
    stop_case("a stopped child ends on the request", !game.is_active && elapsed_ms(&t0, &t1) < 1500.0);
    nk_platform_close_process(&game);
    assert(unlink(mark) == 0);

#if defined(STOP_TEST_HAS_PTRACE)
    /* 22. A game traced by a program it started, which left the group and never takes what
     * it is told (a crash reporter that hangs): the request stops in that program, and the
     * forced close leaves a game that has ended but cannot be reaped. The program ends with
     * the game's other processes, and the game's end is seen. Failing before: the game
     * counted as running for as long as that program lived. */
    printf("[POSIX_PROCESS_TEST] Subtest 22: a stop ends a child traced by a program it started\n");
    fflush(stdout);
    in_dir(mark, root, "traced-by-own");
    memset(&game, 0, sizeof(game));
    assert(spawn_self("--child-traced-by-own", mark, &game));
    assert(stop_read_mark(mark, &first, &second) && first > 0);
    if (second != 0) {
        printf("[POSIX_PROCESS_TEST] Subtest 22: NOT_RUN (this system refused the trace: %s)\n",
               strerror((int)second));
        (void)kill((pid_t)first, SIGKILL);
        nk_platform_terminate_process(&game);
    } else {
        nk_platform_terminate_process(&game);
        bool game_ended = !game.is_active;
        bool tracer_ended = stop_ended_within((pid_t)first, 2000);
        if (!game_ended) {
            /* Let go of it, so the failed case leaves nothing behind. */
            int status = 0;
            (void)waitpid((pid_t)game.process_id, &status, 0);
        }
        stop_case("a child traced by a program it started", game_ended && tracer_ended);
    }
    nk_platform_close_process(&game);
    assert(unlink(mark) == 0);

    /* 23. A game traced by a program that is not the game's (somebody's debugger) and that
     * does not take the game's end: after the forced close the game has ended, though it
     * cannot be reaped while that program holds on. It counts as ended, with no exit status.
     * Failing before: it counted as running for as long as the debugger stayed. */
    printf("[POSIX_PROCESS_TEST] Subtest 23: a child that ended under another program's trace "
           "counts as ended\n");
    fflush(stdout);
    in_dir(mark, root, "traceable");
    memset(&game, 0, sizeof(game));
    assert(spawn_self("--child-traceable", mark, &game));
    assert(stop_read_mark(mark, &first, &second));
    int told[2];
    assert(pipe(told) == 0);
    const pid_t tracer = fork();
    assert(tracer >= 0);
    if (tracer == 0) {
        int refused = ptrace(PTRACE_SEIZE, (pid_t)game.process_id, 0, 0) == 0 ? 0 : errno;
        close(told[0]);
        if (write(told[1], &refused, sizeof(refused)) != (ssize_t)sizeof(refused)) _exit(2);
        close(told[1]);
        _exit(stop_child_stays());
    }
    close(told[1]);
    int trace_refused = -1;
    assert(read(told[0], &trace_refused, sizeof(trace_refused)) == (ssize_t)sizeof(trace_refused));
    close(told[0]);
    if (trace_refused != 0) {
        printf("[POSIX_PROCESS_TEST] Subtest 23: NOT_RUN (this system refused the trace: %s)\n",
               strerror(trace_refused));
        nk_platform_terminate_process(&game);
    } else {
        nk_platform_terminate_process(&game);
        bool counted_ended = !game.is_active && !nk_platform_is_process_running(&game) &&
                             nk_platform_wait_process(&game, 0) == -1;
        /* Still the tracer's to let go of: this is the state the stop found. */
        int status = 0;
        bool held_back = waitpid((pid_t)game.process_id, &status, WNOHANG) == 0;
        assert(kill(tracer, SIGKILL) == 0);
        assert(waitpid(tracer, &status, 0) == tracer);
        assert(waitpid((pid_t)game.process_id, &status, 0) == (pid_t)game.process_id);
        stop_case("a child that ended under another program's trace counts as ended",
                  counted_ended && held_back && WIFSIGNALED(status));
    }
    if (trace_refused != 0) {
        int status = 0;
        assert(kill(tracer, SIGKILL) == 0 && waitpid(tracer, &status, 0) == tracer);
    }
    nk_platform_close_process(&game);
    assert(unlink(mark) == 0);
#else
    printf("[POSIX_PROCESS_TEST] Subtests 22 and 23: NOT_RUN (the traced children are staged "
           "with Linux's ptrace)\n");
#endif

    /* 24. A number that was given to another program is not signalled. The first child has
     * ended and is reaped; its handle then carries the number of another running program,
     * which leads a group, as a number given out again would. Failing before: the stop
     * signalled that program's group and ended it. */
    printf("[POSIX_PROCESS_TEST] Subtest 24: a stop leaves another program with the number alone\n");
    fflush(stdout);
    memset(&game, 0, sizeof(game));
    memset(&other, 0, sizeof(other));
    assert(spawn_self("--child-exit", "0", &game));
    assert(nk_platform_wait_process(&game, 10000) == 0 && !game.is_active);
    assert(spawn_self("--child-sleep", "30", &other));
    game.process_id = other.process_id;
    game.native_handle = other.native_handle;
    nk_platform_terminate_process(&game);
    pause_ms(200);
    stop_case("another program that has the number is left alone",
              nk_platform_is_process_running(&other));
    nk_platform_close_process(&game);
    nk_platform_terminate_process(&other);
    assert(!other.is_active);
    nk_platform_close_process(&other);

    /* 25. What a child that has ended left behind in its group still ends with a stop, as
     * before: the group keeps the number, so it is still that group's. */
    printf("[POSIX_PROCESS_TEST] Subtest 25: a stop ends what a child that ended left in its group\n");
    fflush(stdout);
    in_dir(mark, root, "leader-exits");
    memset(&game, 0, sizeof(game));
    assert(spawn_self("--child-leader-exits", mark, &game));
    assert(stop_read_mark(mark, &first, &second) && first > 0);
    assert(nk_platform_wait_process(&game, 10000) == 0 && !game.is_active);
    assert(kill((pid_t)first, 0) == 0);
    nk_platform_terminate_process(&game);
    bool left_ended = stop_ended_within((pid_t)first, 2000);
    nk_platform_close_process(&game);
    stop_case("what a child that ended left in its group", left_ended);
    assert(unlink(mark) == 0);

#if defined(__linux__) && !defined(__ANDROID__)
    /* 26. A game ends with its launcher, however the launcher goes, so it never plays on
     * unseen. The launcher here is this program again; it starts the game as the player does.
     * Failing before: the game ran on after its launcher was killed or had ended.
     * The game is started from a thread that ends at once in one case: the system's
     * parent-death signal follows the thread that started the child, so a game tied to that
     * thread would end with it, half a second into its run. */
    printf("[POSIX_PROCESS_TEST] Subtest 26: a game ends with its launcher\n");
    fflush(stdout);
    static const char *const launcher_cases[][3] = {
        { "stays", NULL, "a game ends when its launcher is killed" },
        { "thread", "stays", "a game started from a short thread runs on, and ends when its "
                             "launcher is killed" },
        { "ends", NULL, "a game ends when its launcher ends without stopping it" },
    };
    for (size_t i = 0; i < sizeof(launcher_cases) / sizeof(launcher_cases[0]); i++) {
        const char *launcher_argv[] = { s_self, "--child-launcher", mark, launcher_cases[i][0],
                                        launcher_cases[i][1], NULL };
        const bool killed = strcmp(launcher_argv[launcher_cases[i][1] ? 4 : 3], "stays") == 0;
        NkProcessHandle launcher;
        in_dir(mark, root, "launcher");
        memset(&launcher, 0, sizeof(launcher));
        assert(nk_platform_spawn_tool(s_self, launcher_argv, NULL, NULL, NULL, &launcher));
        assert(stop_read_mark(mark, &first, &second) && first > 0);
        bool ran_on = true;
        if (killed) {
            /* Well past the end of the thread that started it. */
            pause_ms(700);
            ran_on = !stop_process_ended((pid_t)first);
            assert(kill((pid_t)launcher.process_id, SIGKILL) == 0);
        }
        (void)nk_platform_wait_process(&launcher, 10000);
        assert(!launcher.is_active);
        nk_platform_close_process(&launcher);
        bool game_ended = stop_ended_within((pid_t)first, 3000);
        stop_case(launcher_cases[i][2], ran_on && game_ended);
        assert(unlink(mark) == 0);
    }
    /* A launcher that waits for its game, as the player does for a game started from a
     * shortcut or from Steam, is the game's launcher all the same: the game plays to its own
     * end. It did before this change too. */
    {
        const char *launcher_argv[] = { s_self, "--child-launcher", mark, "waits", NULL };
        NkProcessHandle launcher;
        in_dir(mark, root, "launcher");
        memset(&launcher, 0, sizeof(launcher));
        assert(nk_platform_spawn_tool(s_self, launcher_argv, NULL, NULL, NULL, &launcher));
        assert(stop_read_mark(mark, &first, &second) && first > 0);
        stop_case("a game whose launcher waits for it plays to its own end",
                  nk_platform_wait_process(&launcher, 10000) == 7);
        nk_platform_close_process(&launcher);
        assert(unlink(mark) == 0);
    }
#else
    printf("[POSIX_PROCESS_TEST] Subtest 26: NOT_RUN (a game is tied to its launcher's life by "
           "Linux's parent-death signal; an Android title is another app process, and macOS has "
           "no such signal)\n");
#endif

    assert(rmdir(root) == 0);
    assert(s_stop_cases_failed == 0);
}

int main(int argc, char **argv) {
    if (argc >= 2 && strncmp(argv[1], "--child-", 8) == 0) return child_main(argc, argv);
    assert(nk_platform_get_executable_path(s_self, sizeof(s_self)));
    folder_move_subtest();
#if defined(__linux__) && defined(SYS_renameat2)
    drive_without_links_subtest();
#endif

    struct timespec t0, t1;

    low_priority_subtest();

    /* 1. A finite timeout must expire and return, leaving the child alive.
     *
     * Before the fix this blocked for the child's full 30 seconds and then
     * returned sleep's exit status, so both assertions below failed. */
    printf("[POSIX_PROCESS_TEST] Subtest 1: a finite timeout expires\n");
    fflush(stdout);

    NkProcessHandle slow;
    memset(&slow, 0, sizeof(slow));
    assert(spawn_self("--child-sleep", "30", &slow));

    assert(clock_gettime(CLOCK_MONOTONIC, &t0) == 0);
    int timed_out = nk_platform_wait_process(&slow, 300);
    assert(clock_gettime(CLOCK_MONOTONIC, &t1) == 0);

    assert(timed_out == -1);
    assert(elapsed_ms(&t0, &t1) < 5000.0);
    /* The handle is still usable: a timeout is not a reap. */
    assert(nk_platform_is_process_running(&slow));

    nk_platform_terminate_process(&slow);
    nk_platform_close_process(&slow);

    /* 1b. A child that ends itself on the stop's SIGTERM keeps its own code (#5952). */
    printf("[POSIX_PROCESS_TEST] Subtest 1b: a stopped child's own exit code\n");
    fflush(stdout);
    char term_root[NK_MAX_PATH], term_ready[NK_MAX_PATH];
    scratch_root(term_root, sizeof(term_root), "term");
    in_dir(term_ready, term_root, "ready");
    NkProcessHandle term;
    memset(&term, 0, sizeof(term));
    assert(spawn_self("--child-term", term_ready, &term));
    for (int i = 0; i < 1000 && access(term_ready, F_OK) != 0; ++i) pause_ms(10);
    assert(access(term_ready, F_OK) == 0);
    nk_platform_terminate_process(&term);
    assert(!nk_platform_is_process_running(&term));
    assert(nk_platform_wait_process(&term, 0) == 6);
    nk_platform_close_process(&term);
    assert(unlink(term_ready) == 0 && rmdir(term_root) == 0);

    /* 2. A child that finishes inside the timeout reports its real code. */
    printf("[POSIX_PROCESS_TEST] Subtest 2: exit code within the timeout\n");
    fflush(stdout);

    NkProcessHandle quick;
    memset(&quick, 0, sizeof(quick));
    assert(spawn_self("--child-exit", "7", &quick));
    assert(nk_platform_wait_process(&quick, 10000) == 7);
    nk_platform_close_process(&quick);

    /* 3. A negative timeout still means an unbounded wait. */
    printf("[POSIX_PROCESS_TEST] Subtest 3: negative timeout waits\n");
    fflush(stdout);

    NkProcessHandle blocking;
    memset(&blocking, 0, sizeof(blocking));
    assert(spawn_self("--child-exit", "5", &blocking));
    assert(nk_platform_wait_process(&blocking, -1) == 5);
    nk_platform_close_process(&blocking);

    /* 4. A child already reaped by the running-check still reports its code.
     *
     * A POSIX child can be reaped exactly once. nk_platform_is_process_running
     * reaps it to learn that it exited, which used to throw the status away and
     * leave nk_platform_wait_process with nothing but ECHILD -- so the player,
     * which polls before waiting, printed "exited with code -1" for every run
     * on POSIX regardless of what the runtime actually returned. */
    printf("[POSIX_PROCESS_TEST] Subtest 4: status survives the running-check\n");
    fflush(stdout);

    NkProcessHandle polled;
    memset(&polled, 0, sizeof(polled));
    assert(spawn_self("--child-exit", "3", &polled));

    bool observed_exit = false;
    for (int i = 0; i < 2000; i++) {
        if (!nk_platform_is_process_running(&polled)) {
            observed_exit = true;
            break;
        }
        pause_ms(5);
    }
    assert(observed_exit);
    assert(nk_platform_wait_process(&polled, 0) == 3);
    nk_platform_close_process(&polled);

    /* 5. The nk_launch wrapper must keep a timed-out session usable.
     *
     * Both backends leave the handle valid when a finite wait expires, but the
     * wrapper recorded -1 as the exit code and marked the session stopped. A
     * caller that timed out could then neither wait again nor stop the child:
     * nk_launch_stop skips termination when is_running is false, and went on to
     * discard a still-live handle. The session is built directly here because
     * nk_launch_start would insist on a prepared runtime; the wrapper under
     * test does not care how the handle was filled in. */
    printf("[POSIX_PROCESS_TEST] Subtest 5: a timed-out session stays usable\n");
    fflush(stdout);

    NkLaunchSession session;
    memset(&session, 0, sizeof(session));
    assert(spawn_self("--child-sleep", "30", &session.process));
    session.is_running = true;
    pid_t session_pid = (pid_t)session.process.process_id;

    assert(nk_launch_wait(&session, 200) == -1);
    assert(session.is_running);                 /* still the caller's to stop */
    assert(nk_launch_is_running(&session));

    nk_launch_stop(&session);
    assert(!session.is_running);
    /* Stop must reap, not just signal: an unreaped child stays a zombie until
     * the player exits, and kill(pid, 0) still succeeds for one. */
    assert(kill(session_pid, 0) != 0);

    /* 6. A session whose exit was observed by polling reports the real code.
     *
     * This is the sequence src/player/main.c uses -- is_running first, then
     * wait -- and it reported 0 for every runtime exit on POSIX. */
    printf("[POSIX_PROCESS_TEST] Subtest 6: a polled exit keeps its code\n");
    fflush(stdout);

    memset(&session, 0, sizeof(session));
    assert(spawn_self("--child-exit", "9", &session.process));
    session.is_running = true;

    bool session_exited = false;
    for (int i = 0; i < 2000; i++) {
        if (!nk_launch_is_running(&session)) {
            session_exited = true;
            break;
        }
        pause_ms(5);
    }
    assert(session_exited);
    assert(nk_launch_wait(&session, 0) == 9);
    assert(session.exit_code == 9);
    nk_launch_stop(&session);

    /* 7. Terminating a child process must terminate its process tree (grandchildren).
     *
     * Before the fix, nk_platform_terminate_process signaled only the direct
     * child, leaving background children/grandchildren running until they
     * finished on their own. */
    printf("[POSIX_PROCESS_TEST] Subtest 7: process tree termination stops grandchildren\n");
    fflush(stdout);

    const char *posix_pid_file = SR_SELFTEST_BUILD_ROOT "/test_posix_grandchild.pid";
    char pid_file_abs[NK_MAX_PATH];
    remove(posix_pid_file);
    /* The child resolves the file name itself; give it the absolute form. */
    assert(getcwd(pid_file_abs, sizeof(pid_file_abs)) != NULL);
    if (posix_pid_file[0] == '/') {
        snprintf(pid_file_abs, sizeof(pid_file_abs), "%s", posix_pid_file);
    } else {
        size_t used = strlen(pid_file_abs);
        snprintf(pid_file_abs + used, sizeof(pid_file_abs) - used, "/%s", posix_pid_file);
    }

    NkProcessHandle tree_proc;
    memset(&tree_proc, 0, sizeof(tree_proc));
    assert(spawn_self("--child-tree", pid_file_abs, &tree_proc));
    assert(tree_proc.is_active);

    pid_t grandchild_pid = 0;
    for (int i = 0; i < 200; i++) {
        FILE *pf = fopen(posix_pid_file, "r");
        if (pf) {
            int pid_val = 0;
            if (fscanf(pf, "%d", &pid_val) == 1 && pid_val > 0) {
                grandchild_pid = (pid_t)pid_val;
                fclose(pf);
                break;
            }
            fclose(pf);
        }
        pause_ms(10);
    }
    assert(grandchild_pid > 0);
    assert(kill(grandchild_pid, 0) == 0);

    nk_platform_terminate_process(&tree_proc);
    nk_platform_close_process(&tree_proc);

    bool grandchild_dead = false;
    for (int i = 0; i < 200; i++) {
        /* In a container whose first process doesn't clear up, the dead one still answers kill. */
        if (stop_process_ended(grandchild_pid)) {
            grandchild_dead = true;
            break;
        }
        pause_ms(10);
    }
    if (!grandchild_dead) {
        kill(grandchild_pid, SIGKILL);
        remove(posix_pid_file);
        fprintf(stderr, "[POSIX_PROCESS_TEST] Grandchild PID %d survived child termination!\n", (int)grandchild_pid);
        assert(grandchild_dead);
    }
    remove(posix_pid_file);
    printf("[POSIX_PROCESS_TEST] Grandchild PID %d terminated successfully.\n", (int)grandchild_pid);

    file_size_subtest();
    tool_dir_rule_subtest();
    env_utf8_subtest();
#if defined(__ANDROID__)
    android_refusals_subtest();
#else
    desktop_tool_subtest();
#endif
    mkdir_private_symlink_subtest();
    folder_read_only_subtest();
    get_path_private_subtest();
    list_files_dot_subtest();
    child_signal_state_subtest();
    log_rotation_subtest();
#if !defined(__ANDROID__)
    exec_failure_subtest();
    standard_descriptor_subtest();
#endif

    stop_ways_out_subtest();

    printf("[POSIX_PROCESS_TEST] ALL POSIX PROCESS TESTS PASSED!\n");
    return 0;
}

#endif /* !_WIN32 */
