/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#if !defined(_WIN32) && !defined(_WIN64)
#define _POSIX_C_SOURCE 200809L
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#include <tlhelp32.h>
#else
#include <time.h>
#include <unistd.h>
#include <sys/types.h>
#endif

#if defined(_WIN32) || defined(_WIN64)
/* The stop tests' stand-ins (test_win32_process.c). */

static int write_mark(const char *path, unsigned long value) {
    FILE *f = fopen(path, "w");
    if (!f) return 0;
    fprintf(f, "%lu\n", value);
    return fclose(f) == 0;
}

/* Starts this program again with `arguments`; the new process's number, or 0. */
static DWORD start_again(const char *exe, const char *arguments) {
    char cmd[2048];
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    snprintf(cmd, sizeof(cmd), "\"%s\" %s", exe, arguments);
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    memset(&pi, 0, sizeof(pi));
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) return 0;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return pi.dwProcessId;
}

/* --hung-window <ready file>: a top-level window, never shown, whose program stops reading
   its messages, as a game whose window does not answer. */
static int run_hung_window(const char *ready) {
    WNDCLASSW cls;
    memset(&cls, 0, sizeof(cls));
    cls.lpfnWndProc = DefWindowProcW;
    cls.hInstance = GetModuleHandleW(NULL);
    cls.lpszClassName = L"NkStopTestHungWindow";
    if (!RegisterClassW(&cls)) return 3;
    HWND window = CreateWindowExW(0, cls.lpszClassName, L"hung", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64,
                                  NULL, NULL, cls.hInstance, NULL);
    if (!window || !write_mark(ready, (unsigned long)GetCurrentProcessId())) return 4;
    Sleep(60000);   /* no message is read from here on */
    return 0;
}

/* --hold-process <process number> <ready file>: suspends every thread of that process and
   keeps it so, as the system's fault reporter holds a program that crashed while its dialog
   is up. The ready file gets this program's own number. */
static int run_hold_process(DWORD held, const char *ready) {
    HANDLE threads = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 entry;
    unsigned long suspended = 0;
    if (threads == INVALID_HANDLE_VALUE) return 3;
    memset(&entry, 0, sizeof(entry));
    entry.dwSize = sizeof(entry);
    for (BOOL more = Thread32First(threads, &entry); more; more = Thread32Next(threads, &entry)) {
        if (entry.th32OwnerProcessID != held) continue;
        HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME, FALSE, entry.th32ThreadID);
        if (thread && SuspendThread(thread) != (DWORD)-1) suspended++;
        if (thread) CloseHandle(thread);
    }
    CloseHandle(threads);
    if (suspended == 0 || !write_mark(ready, (unsigned long)GetCurrentProcessId())) return 4;
    Sleep(60000);
    return 0;
}
#endif

int main(int argc, char *argv[]) {
    for (int i = 1; i < argc; i++) {
#if defined(_WIN32) || defined(_WIN64)
        if (strcmp(argv[i], "--hung-window") == 0 && i + 1 < argc) {
            return run_hung_window(argv[i + 1]);
        }
        if (strcmp(argv[i], "--hold-process") == 0 && i + 2 < argc) {
            return run_hold_process((DWORD)strtoul(argv[i + 1], NULL, 10), argv[i + 2]);
        }
        /* --held-by-another <this program> <ready file>: starts the program that suspends
           this one (--hold-process) and waits; the ready file is written by that program. */
        if (strcmp(argv[i], "--held-by-another") == 0 && i + 2 < argc) {
            char arguments[1536];
            snprintf(arguments, sizeof(arguments), "--hold-process %lu \"%s\"",
                     (unsigned long)GetCurrentProcessId(), argv[i + 2]);
            if (!start_again(argv[i + 1], arguments)) return 3;
            Sleep(60000);
            return 0;
        }
        /* --spawn-and-exit <this program> <pid file>: a program that only starts the real one
           and ends, as a game started through another program. */
        if (strcmp(argv[i], "--spawn-and-exit") == 0 && i + 2 < argc) {
            DWORD started = start_again(argv[i + 1], "--sleep-ms 60000");
            return started && write_mark(argv[i + 2], (unsigned long)started) ? 0 : 3;
        }
#endif
        if (strcmp(argv[i], "--write-stdio-probe") == 0 && i + 1 < argc) {
            FILE *probe = fopen(argv[i + 1], "wb");
            if (!probe) return 3;
#if defined(_WIN32) || defined(_WIN64)
            const char *console_status = GetConsoleWindow() ? "PRESENT" : "NULL";
#else
            const char *console_status = "UNAVAILABLE";
#endif
            fprintf(probe, "CONSOLE_WINDOW=%s\n", console_status);
            fclose(probe);
            printf("CONSOLE_WINDOW=%s\n", console_status);
            puts("PROCESS_STDOUT_MARKER");
            fputs("PROCESS_STDERR_MARKER\n", stderr);
            fflush(stdout);
            fflush(stderr);
            return 0;
        }
        if (strcmp(argv[i], "--sleep-ms") == 0 && i + 1 < argc) {
            int ms = atoi(argv[i + 1]);
#if defined(_WIN32) || defined(_WIN64)
            Sleep((DWORD)ms);
#else
            struct timespec req;
            req.tv_sec = ms / 1000;
            req.tv_nsec = (long)(ms % 1000) * 1000000L;
            nanosleep(&req, NULL);
#endif
            return 0;
        }
        if (strcmp(argv[i], "--spawn-grandchild") == 0 && i + 2 < argc) {
            const char *grandchild_exe = argv[i + 1];
            const char *pid_file = argv[i + 2];
#if defined(_WIN32) || defined(_WIN64)
            char cmd[2048];
            snprintf(cmd, sizeof(cmd), "\"%s\" --sleep-ms 60000", grandchild_exe);
            STARTUPINFOA si;
            PROCESS_INFORMATION pi;
            memset(&si, 0, sizeof(si));
            si.cb = sizeof(si);
            memset(&pi, 0, sizeof(pi));
            if (CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
                FILE *f = fopen(pid_file, "w");
                if (f) {
                    fprintf(f, "%lu\n", pi.dwProcessId);
                    fclose(f);
                }
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            }
            Sleep(60000);
            return 0;
#else
            pid_t pid = fork();
            if (pid == 0) {
                char *g_argv[] = { (char *)grandchild_exe, (char *)"--sleep-ms", (char *)"60000", NULL };
                execv(grandchild_exe, g_argv);
                _exit(127);
            }
            if (pid > 0) {
                FILE *f = fopen(pid_file, "w");
                if (f) {
                    fprintf(f, "%d\n", (int)pid);
                    fclose(f);
                }
            }
            struct timespec req = { 60, 0 };
            nanosleep(&req, NULL);
            return 0;
#endif
        }
    }

#if defined(_WIN32) || defined(_WIN64)
    SetConsoleOutputCP(CP_UTF8);
    int wargc = 0;
    LPWSTR *wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
#endif
    FILE *out = stdout;
    const char *out_path = NULL;

    for (int i = 1; i < argc; i++) {
        if (strncmp(argv[i], "--output=", 9) == 0) {
            out_path = argv[i] + 9;
            break;
        }
    }

    if (out_path) {
        out = fopen(out_path, "wb");
    }

#if defined(_WIN32) || defined(_WIN64)
    fprintf(out, "ARGC=%d\n", wargc);
    for (int i = 0; i < wargc; i++) {
        char u8[1024] = {0};
        WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, u8, sizeof(u8), NULL, NULL);
        fprintf(out, "ARG[%d]=%s\n", i, u8);
    }
    LocalFree(wargv);
#else
    fprintf(out, "ARGC=%d\n", argc);
    for (int i = 0; i < argc; i++) {
        fprintf(out, "ARG[%d]=%s\n", i, argv[i]);
    }
#endif

    const char *test_env = getenv("TEST_ENV_KEY");
    if (test_env) {
        fprintf(out, "TEST_ENV_KEY=%s\n", test_env);
    }

    const char *sys_root = getenv("SystemRoot");
    if (!sys_root) {
        sys_root = getenv("SYSTEMROOT");
    }
    if (sys_root) {
        fprintf(out, "SYSTEMROOT_PRESENT=1\n");
    }

    if (out && out != stdout) {
        fclose(out);
    }

    return 0;
}
