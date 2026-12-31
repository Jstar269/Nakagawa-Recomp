/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Strict C99 hides POSIX declarations used by the route and environment probes. */
#if !defined(_WIN32) && !defined(_WIN64)
#define _POSIX_C_SOURCE 200809L
#endif

#include "package_builder.h"
#include "nk_achievements.h"
#include "nk_json.h"
#include "nk_platform.h"
#include "nk_shared_helpers.h"
#include "nk_title_manifest.h"
#include "nk_zip.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <errno.h>
#include <signal.h>
#if defined(_WIN32) || defined(_WIN64)
#include <winsock2.h>
#include <windows.h>
#include <aclapi.h>
#include <wchar.h>
#include <fcntl.h>
#include <io.h>
#include <sys/locking.h>
#include <sys/stat.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "native_test_isolation.h"

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#include <direct.h>
#define nk_tb_chdir _chdir
#define nk_tb_getcwd _getcwd
#else
#include <time.h>
#include <unistd.h>
#define nk_tb_chdir chdir
#define nk_tb_getcwd getcwd
#endif

/* Set (value non-NULL) or clear (value NULL) a process environment variable
 * for the duration of a probe, restored by the caller. */
static void nk_tb_set_env(const char *key, const char *value) {
    size_t len = strlen(key) + (value ? strlen(value) : 0) + 2;
    char *pair = (char *)malloc(len);
    assert(pair != NULL);
    if (value) snprintf(pair, len, "%s=%s", key, value);
    else snprintf(pair, len, "%s=", key);
#if defined(_WIN32) || defined(_WIN64)
    /* _putenv may retain the pointer, so the string outlives this call. */
    _putenv(pair);
#else
    if (value) setenv(key, value, 1); /* setenv copies */
    else unsetenv(key);
    free(pair);
#endif
}

/* With NK_TEST_WRAP_KILL the link wraps kill (-Wl,--wrap=kill: PACKAGE_BUILDER_WRAP_KILL in
 * the Makefile, and CMake where the linker has --wrap), so a test can have the host refuse
 * with EPERM every signal a stop sends to one child or its process group, as a sandbox or a
 * host policy does (#4613); s_kill_refused counts the refused SIGTERMs to the group. A look
 * (signal 0) and every other process's signals go to the real kill. */
#if defined(NK_TEST_WRAP_KILL) && !defined(_WIN32) && !defined(_WIN64) && !defined(__ANDROID__)
int __real_kill(pid_t pid, int sig);
int __wrap_kill(pid_t pid, int sig);
static pid_t s_kill_refuse_term_group = 0;
static int s_kill_refused = 0;
/* The host refuses what asks a program to end and lets the forced close through. */
static bool s_kill_let_sigkill_through = false;
int __wrap_kill(pid_t pid, int sig) {
    if (s_kill_refuse_term_group > 0 && sig != 0 &&
        !(sig == SIGKILL && s_kill_let_sigkill_through) &&
        (pid == -s_kill_refuse_term_group || pid == s_kill_refuse_term_group)) {
        if (pid < 0 && sig == SIGTERM) s_kill_refused++;
        errno = EPERM;
        return -1;
    }
    return __real_kill(pid, sig);
}
#define NK_TB_HAS_KILL_WRAP 1
#endif

static void test_progress_line_parsing(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest 1: progress JSON parsing\n");
    PackageProgressEvent ev;

    /* 1. Normal valid progress lines */
    const char *line1 = "{\"stage\": \"preflight\", \"status\": \"START\", \"message\": \"Inspecting disc...\"}\n";
    assert(package_builder_parse_progress_line(line1, strlen(line1), &ev));
    assert(strcmp(ev.stage, "preflight") == 0);
    assert(strcmp(ev.status, "START") == 0);
    assert(strcmp(ev.message, "Inspecting disc...") == 0);
    assert(ev.stage_enum == PACKAGE_BUILD_STAGE_PREFLIGHT);
    assert(ev.status_enum == PACKAGE_PROGRESS_STATUS_START);

    const char *line2 = "{\"stage\": \"compile\", \"status\": \"RUNNING\", \"message\": \"Building native host object\"}";
    assert(package_builder_parse_progress_line(line2, strlen(line2), &ev));
    assert(ev.stage_enum == PACKAGE_BUILD_STAGE_COMPILE);
    assert(ev.status_enum == PACKAGE_PROGRESS_STATUS_RUNNING);

    const char *line3 = "{\"stage\": \"package\", \"status\": \"PASS\", \"message\": \"Runtime package cached\"}";
    assert(package_builder_parse_progress_line(line3, strlen(line3), &ev));
    assert(ev.stage_enum == PACKAGE_BUILD_STAGE_PACKAGE);
    assert(ev.status_enum == PACKAGE_PROGRESS_STATUS_PASS);

    const char *line_fail = "{\"stage\": \"preflight\", \"status\": \"FAIL\", \"message\": \"Encrypted executable\"}";
    assert(package_builder_parse_progress_line(line_fail, strlen(line_fail), &ev));
    assert(ev.stage_enum == PACKAGE_BUILD_STAGE_PREFLIGHT);
    assert(ev.status_enum == PACKAGE_PROGRESS_STATUS_FAIL);
    assert(strcmp(ev.message, "Encrypted executable") == 0);

    /* 2. Malformed or invalid lines */
    assert(!package_builder_parse_progress_line(NULL, 0, &ev));
    assert(!package_builder_parse_progress_line("", 0, &ev));
    assert(!package_builder_parse_progress_line("not json at all", 15, &ev));
    assert(!package_builder_parse_progress_line("{\"foo\": \"bar\"}", 14, &ev));
    assert(!package_builder_parse_progress_line("{\"stage\": \"preflight\"}", 22, &ev));
    assert(!package_builder_parse_progress_line("{truncated", 10, &ev));
}

/* The compile stage's part count reaches the session, and the build card's bar is
 * determinate only while that count is known. */
static void test_compile_part_count(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: compile part count\n");
    PackageProgressEvent ev;
    PackageBuildSession session;
    package_builder_init_session(&session, "TEST00001", "Part Count");

    const char *start = "{\"stage\": \"compile\", \"status\": \"START\", \"message\": \"Compiling the translated code\"}";
    assert(package_builder_parse_progress_line(start, strlen(start), &ev));
    assert(ev.parts_total == 0);
    package_builder_apply_event(&session, &ev);
    assert(package_builder_compile_fraction(&session) < 0.0f);
    int lines_before = session.output_line_count;

    const char *part = "{\"stage\": \"compile\", \"status\": \"RUNNING\", \"message\": \"Compiling part 11 of 40\", \"completed\": 10, \"total\": 40}";
    assert(package_builder_parse_progress_line(part, strlen(part), &ev));
    assert(ev.parts_completed == 10 && ev.parts_total == 40);
    package_builder_apply_event(&session, &ev);
    assert(session.parts_completed == 10 && session.parts_total == 40);
    assert(package_builder_compile_fraction(&session) == 0.25f);
    assert(strcmp(session.current_message, "Compiling part 11 of 40") == 0);
    assert(session.output_line_count == lines_before);
    assert(package_builder_compile_notice(&session) == NULL);

    /* A count with a load note keeps the note for the compile stage. */
    const char *noted = "{\"stage\": \"compile\", \"status\": \"RUNNING\", \"message\": \"Compiling part 12 of 40\", \"completed\": 11, \"total\": 40, \"notice\": \"Other apps may feel slower.\"}";
    assert(package_builder_parse_progress_line(noted, strlen(noted), &ev));
    assert(strcmp(ev.notice, "Other apps may feel slower.") == 0);
    package_builder_apply_event(&session, &ev);
    assert(package_builder_compile_notice(&session) != NULL);
    assert(strcmp(package_builder_compile_notice(&session), "Other apps may feel slower.") == 0);

    /* The child's build speed line replaces the speed's bare name on the card. */
    const char *speed = "{\"stage\": \"compile\", \"status\": \"RUNNING\", \"message\": \"Compiling part 12 of 40\", \"completed\": 11, \"total\": 40, \"speed\": \"Build speed: Fastest. 24 parts at a time, one for each processor.\"}";
    assert(package_builder_parse_progress_line(speed, strlen(speed), &ev));
    assert(strcmp(ev.speed, "Build speed: Fastest. 24 parts at a time, one for each processor.") == 0);
    package_builder_apply_event(&session, &ev);
    assert(package_builder_speed_line(&session) == NULL);   /* not building */
    session.is_building = true;
    assert(strcmp(package_builder_speed_line(&session),
                  "Build speed: Fastest. 24 parts at a time, one for each processor.") == 0);
    /* A later event without a line keeps it. */
    assert(package_builder_parse_progress_line(noted, strlen(noted), &ev));
    assert(ev.speed[0] == '\0');
    package_builder_apply_event(&session, &ev);
    assert(strstr(package_builder_speed_line(&session), "Fastest") != NULL);
    session.is_building = false;

    /* An inconsistent or malformed count is ignored; the line still applies. */
    const char *over = "{\"stage\": \"compile\", \"status\": \"RUNNING\", \"message\": \"m\", \"completed\": 41, \"total\": 40}";
    assert(package_builder_parse_progress_line(over, strlen(over), &ev));
    assert(ev.parts_total == 0);
    const char *zero = "{\"stage\": \"compile\", \"status\": \"RUNNING\", \"message\": \"m\", \"completed\": 0, \"total\": 0}";
    assert(package_builder_parse_progress_line(zero, strlen(zero), &ev));
    assert(ev.parts_total == 0);
    const char *text = "{\"stage\": \"compile\", \"status\": \"RUNNING\", \"message\": \"m\", \"completed\": \"1\", \"total\": 40}";
    assert(package_builder_parse_progress_line(text, strlen(text), &ev));
    assert(ev.parts_total == 0);
    const char *negative = "{\"stage\": \"compile\", \"status\": \"RUNNING\", \"message\": \"m\", \"completed\": -1, \"total\": 40}";
    assert(package_builder_parse_progress_line(negative, strlen(negative), &ev));
    assert(ev.parts_total == 0);

    /* Leaving the compile stage returns the bar to its own state. */
    const char *package = "{\"stage\": \"package\", \"status\": \"START\", \"message\": \"Putting the package together and checking it\"}";
    assert(package_builder_parse_progress_line(package, strlen(package), &ev));
    package_builder_apply_event(&session, &ev);
    assert(package_builder_compile_fraction(&session) < 0.0f);
    assert(package_builder_compile_notice(&session) == NULL);

    /* A new compile phase starts without a count or a note. */
    assert(package_builder_parse_progress_line(start, strlen(start), &ev));
    package_builder_apply_event(&session, &ev);
    assert(session.parts_total == 0);
    assert(session.compile_notice[0] == '\0');
    assert(package_builder_compile_notice(NULL) == NULL);
    assert(package_builder_compile_fraction(&session) < 0.0f);
    assert(package_builder_compile_fraction(NULL) < 0.0f);
}

/* Elapsed time runs while a build is active: the first poll starts the clock and
 * later polls advance it (it stayed at 0.0 s because nothing set the start time). */
static void test_elapsed_time_advances_while_building(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: elapsed time advances while building\n");
    PackageBuildSession session;
    package_builder_init_session(&session, "TEST00001", "Elapsed Clock");
    session.is_building = true;
    session.start_time_ms = 0;
    package_builder_poll(&session, 5000u);
    assert(session.elapsed_ms == 0);
    package_builder_poll(&session, 7500u);
    assert(session.elapsed_ms == 2500);
    package_builder_poll(&session, 9100u);
    assert(session.elapsed_ms == 4100);
}

/* A session is reusable. A new start must not inherit the previous run's
 * clock, or the UI reports the earlier build's elapsed time. This drives the
 * production entry point with an unavailable interpreter: Windows rejects the
 * spawn synchronously, while POSIX may fork successfully before exec fails.
 * Both paths must start with a reset clock. */
static void test_reused_session_restarts_the_clock(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: reused session restarts the clock\n");
    PackageBuildSession session;
    package_builder_init_session(&session, "TEST00001", "Reused Clock");

    /* State left behind by a finished build. */
    session.is_building = false;
    session.is_complete = true;
    session.is_failed = true;
    session.is_cancelled = true;
    session.exit_code = 3;
    session.start_time_ms = 5000u;
    session.elapsed_ms = 90000u;

    char log_dir[NK_MAX_PATH];
    char user_data_root[NK_MAX_PATH];
    /* Inside the run's own root, which main() made, so a start that makes its folders
     * before the spawn fails leaves nothing in the system temp folder or the checkout. */
    const char *probe = native_test_get_root();
    assert(probe != NULL && probe[0] != '\0');
    snprintf(log_dir, sizeof(log_dir), "%s%cnk_pkg_reuse_logs", probe,
             nk_platform_path_separator());
    snprintf(user_data_root, sizeof(user_data_root), "%s%cnk_pkg_reuse_data",
             probe, nk_platform_path_separator());

    /* An unspawnable interpreter still exercises the reset: a reused session
     * must not keep reporting the previous build while a new start is refused. */
    NkResult result = package_builder_start(&session,
                                            "nk-no-such-python-for-clock-test",
                                            "nk-no-such-cli",
                                            user_data_root, log_dir);
    assert(session.start_time_ms == 0);
    assert(session.elapsed_ms == 0);
    assert(!session.is_complete);
    assert(!session.is_cancelled);
    assert(session.is_building == (result == NK_OK));
    assert(session.exit_code == -1);

    /* Reap a child accepted by the POSIX spawn backend. The clock's poll
     * behavior is exercised separately by test_elapsed_time_advances_while_building. */
    if (result == NK_OK) package_builder_cancel(&session);
    assert(native_test_remove_tree(log_dir));
    assert(native_test_remove_tree(user_data_root));
    assert(nk_platform_path_missing(log_dir) && nk_platform_path_missing(user_data_root));
}

static void test_state_machine_transitions(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest 2: state machine transitions\n");
    PackageBuildSession session;
    package_builder_init_session(&session, "TEST80001", "Synthetic Package Fixture");

    assert(strcmp(session.disc_id, "TEST80001") == 0);
    assert(strcmp(session.title_name, "Synthetic Package Fixture") == 0);
    assert(session.current_stage == PACKAGE_BUILD_STAGE_IDLE);
    assert(!session.is_building);
    assert(!session.is_complete);
    assert(!session.is_failed);
    assert(!session.is_cancelled);

    /* Event: preflight START */
    PackageProgressEvent ev;
    const char *l1 = "{\"stage\": \"preflight\", \"status\": \"START\", \"message\": \"Checking preflight\"}";
    assert(package_builder_parse_progress_line(l1, strlen(l1), &ev));
    package_builder_apply_event(&session, &ev);
    assert(session.current_stage == PACKAGE_BUILD_STAGE_PREFLIGHT);
    assert(strcmp(session.current_stage_name, "preflight") == 0);
    assert(strcmp(session.current_message, "Checking preflight") == 0);
    assert(!session.is_complete);
    assert(!session.is_failed);

    /* Event: extract RUNNING */
    const char *l2 = "{\"stage\": \"extract\", \"status\": \"RUNNING\", \"message\": \"Extracting plain modules\"}";
    assert(package_builder_parse_progress_line(l2, strlen(l2), &ev));
    package_builder_apply_event(&session, &ev);
    assert(session.current_stage == PACKAGE_BUILD_STAGE_EXTRACT);

    /* Event: compile RUNNING */
    const char *l3 = "{\"stage\": \"compile\", \"status\": \"RUNNING\", \"message\": \"Compiling recompiled C\"}";
    assert(package_builder_parse_progress_line(l3, strlen(l3), &ev));
    package_builder_apply_event(&session, &ev);
    assert(session.current_stage == PACKAGE_BUILD_STAGE_COMPILE);

    /* Event: package PASS -> complete */
    const char *l4 = "{\"stage\": \"package\", \"status\": \"PASS\", \"message\": \"Package validation OK\"}";
    assert(package_builder_parse_progress_line(l4, strlen(l4), &ev));
    package_builder_apply_event(&session, &ev);
    assert(session.current_stage == PACKAGE_BUILD_STAGE_COMPLETE);
    assert(session.is_complete);
    assert(!session.is_failed);

    /* Test failure transition */
    PackageBuildSession fail_session;
    package_builder_init_session(&fail_session, "TEST80002", "Encrypted Title");
    const char *l_err = "{\"stage\": \"preflight\", \"status\": \"FAIL\", \"message\": \"ENCRYPTED_EXECUTABLE: EBOOT.BIN is encrypted and built-in decryption stopped: KEY_REQUIRED.\"}";
    assert(package_builder_parse_progress_line(l_err, strlen(l_err), &ev));
    package_builder_apply_event(&fail_session, &ev);
    assert(fail_session.current_stage == PACKAGE_BUILD_STAGE_FAILED);
    assert(fail_session.is_failed);
    assert(!fail_session.is_complete);
    assert(strcmp(fail_session.failure_boundary, "ENCRYPTED_EXECUTABLE: EBOOT.BIN is encrypted and built-in decryption stopped: KEY_REQUIRED.") == 0);
}

static void test_output_line_circular_buffer(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest 3: output circular buffer\n");
    PackageBuildSession session;
    package_builder_init_session(&session, "TEST00001", "Buffer Test");

    assert(session.output_line_count == 0);

    /* Add 3 lines */
    package_builder_add_output_line(&session, "line 1");
    package_builder_add_output_line(&session, "line 2");
    package_builder_add_output_line(&session, "line 3");
    assert(session.output_line_count == 3);
    assert(strcmp(package_builder_get_output_line(&session, 0), "line 1") == 0);
    assert(strcmp(package_builder_get_output_line(&session, 1), "line 2") == 0);
    assert(strcmp(package_builder_get_output_line(&session, 2), "line 3") == 0);

    /* Fill buffer to capacity (8 lines) */
    for (int i = 4; i <= 8; i++) {
        char buf[32];
        snprintf(buf, sizeof(buf), "line %d", i);
        package_builder_add_output_line(&session, buf);
    }
    assert(session.output_line_count == PACKAGE_BUILD_MAX_OUTPUT_LINES);
    assert(strcmp(package_builder_get_output_line(&session, 0), "line 1") == 0);
    assert(strcmp(package_builder_get_output_line(&session, 7), "line 8") == 0);

    /* Push 2 more lines -> wraps, dropping lines 1 and 2 */
    package_builder_add_output_line(&session, "line 9");
    package_builder_add_output_line(&session, "line 10");
    assert(session.output_line_count == PACKAGE_BUILD_MAX_OUTPUT_LINES);
    assert(strcmp(package_builder_get_output_line(&session, 0), "line 3") == 0);
    assert(strcmp(package_builder_get_output_line(&session, 6), "line 9") == 0);
    assert(strcmp(package_builder_get_output_line(&session, 7), "line 10") == 0);

    /* Out of bounds returns empty string */
    assert(strcmp(package_builder_get_output_line(&session, -1), "") == 0);
    assert(strcmp(package_builder_get_output_line(&session, 8), "") == 0);
}

/* The review of #4530's build lines: the ring cut an event's message at 180 bytes, so the
 * Build screen lost the end of a long failure reason that Copy details kept, and could split a
 * character at the cut. A reason as long as an event carries (511 bytes) reaches the ring
 * whole, through the parser and package_builder_apply_event. The parser's stage names (the
 * table the Build screen's marks now share) are unchanged. */
static void test_output_line_keeps_whole_event(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest 3b: an output line keeps the whole event\n");
    char message[512];
    size_t used = 0;
    while (used + 8u <= 179u) {
        memcpy(message + used, "reason, ", 8u);
        used += 8u;
    }
    while (used < 179u) message[used++] = 'r';
    memcpy(message + used, "\xC3\xA9", 2u); /* an e-acute across the old 180-byte cut */
    used += 2u;
    while (used + 8u <= 507u) {
        memcpy(message + used, " detail.", 8u);
        used += 8u;
    }
    while (used < 507u) message[used++] = 'd';
    memcpy(message + used, "TAIL", 5u);
    assert(strlen(message) == sizeof(message) - 1u);

    char json[1024];
    int n = snprintf(json, sizeof(json),
                     "{\"stage\":\"compile\",\"status\":\"FAIL\",\"message\":\"%s\"}", message);
    assert(n > 0 && (size_t)n < sizeof(json));
    PackageProgressEvent event;
    assert(package_builder_parse_progress_line(json, (size_t)n, &event));
    assert(strcmp(event.message, message) == 0);

    PackageBuildSession session;
    package_builder_init_session(&session, "TEST00001", "Whole Line Test");
    package_builder_apply_event(&session, &event);
    char want[16u + sizeof(message)];
    snprintf(want, sizeof(want), "[compile] FAIL: %s", message);
    assert(session.output_line_count == 1);
    assert(strcmp(package_builder_get_output_line(&session, 0), want) == 0);
    assert(strcmp(session.failure_boundary, message) == 0);

    static const struct { const char *name; PackageBuildStage stage; } names[] = {
        {"preflight", PACKAGE_BUILD_STAGE_PREFLIGHT}, {"extract", PACKAGE_BUILD_STAGE_EXTRACT},
        {"codegen", PACKAGE_BUILD_STAGE_COMPILE}, {"compile", PACKAGE_BUILD_STAGE_COMPILE},
        {"package", PACKAGE_BUILD_STAGE_PACKAGE}, {"build_package", PACKAGE_BUILD_STAGE_PACKAGE},
        {"future", PACKAGE_BUILD_STAGE_IDLE}, {"build", PACKAGE_BUILD_STAGE_IDLE},
        {"Compile", PACKAGE_BUILD_STAGE_IDLE}, {"compiles", PACKAGE_BUILD_STAGE_IDLE},
        {"", PACKAGE_BUILD_STAGE_IDLE},
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        n = snprintf(json, sizeof(json), "{\"stage\":\"%s\",\"status\":\"PASS\",\"message\":\"m\"}",
                     names[i].name);
        assert(package_builder_parse_progress_line(json, (size_t)n, &event));
        assert(event.stage_enum == names[i].stage);
    }
}

/* The review of #4530's build lines (round 3): the Build screen read a line's mark back from
 * its text, so an event whose stage name held "] PASS: " showed a success mark for what the
 * parser counted as no stage at all, and the player's own start line showed its raw wrapper.
 * The builder now marks each line from the event it wrote it for: only a stage the parser
 * names, starting, passing or failing with a message, gets a mark, and its sentence is the
 * event's message. Every other line is RAW, its text unchanged. */
static void test_output_marks_come_from_the_event(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest 3c: output marks come from the event, not its text\n");
    static const struct {
        const char *json;
        const char *line;          /* the ring's text, unchanged by marking */
        PackageBuildLineMark mark;
        const char *sentence;      /* NULL for RAW */
    } cases[] = {
        {"{\"stage\":\"preflight\",\"status\":\"PASS\",\"message\":\"Files ready\"}",
         "[preflight] PASS: Files ready", PACKAGE_BUILD_LINE_PASSED, "Files ready"},
        {"{\"stage\":\"compile\",\"status\":\"START\",\"message\":\"Building caf\\u00e9\"}",
         "[compile] START: Building caf\xC3\xA9", PACKAGE_BUILD_LINE_STARTED, "Building caf\xC3\xA9"},
        {"{\"stage\":\"compile\",\"status\":\"FAIL\",\"message\":\"Missing part: end\"}",
         "[compile] FAIL: Missing part: end", PACKAGE_BUILD_LINE_FAILED, "Missing part: end"},
        {"{\"stage\":\"codegen\",\"status\":\"PASS\",\"message\":\"Code translated\"}",
         "[codegen] PASS: Code translated", PACKAGE_BUILD_LINE_PASSED, "Code translated"},
        {"{\"stage\":\"build_package\",\"status\":\"START\",\"message\":\"Packing the game\"}",
         "[build_package] START: Packing the game", PACKAGE_BUILD_LINE_STARTED,
         "Packing the game"},
        /* The malformed stage of the review: the line reads like a compile step that passed. */
        {"{\"stage\":\"compile] PASS: Ready\",\"status\":\"FAIL\",\"message\":\"Needs attention\"}",
         "[compile] PASS: Ready] FAIL: Needs attention", PACKAGE_BUILD_LINE_RAW, NULL},
        {"{\"stage\":\"future\",\"status\":\"PASS\",\"message\":\"Needs attention\"}",
         "[future] PASS: Needs attention", PACKAGE_BUILD_LINE_RAW, NULL},
        {"{\"stage\":\"future\",\"status\":\"FAIL\",\"message\":\"Unknown stage\"}",
         "[future] FAIL: Unknown stage", PACKAGE_BUILD_LINE_RAW, NULL},
        {"{\"stage\":\"Compile\",\"status\":\"PASS\",\"message\":\"Case counts\"}",
         "[Compile] PASS: Case counts", PACKAGE_BUILD_LINE_RAW, NULL},
        {"{\"stage\":\"caf\\u00e9\",\"status\":\"PASS\",\"message\":\"Raw\"}",
         "[caf\xC3\xA9] PASS: Raw", PACKAGE_BUILD_LINE_RAW, NULL},
        {"{\"stage\":\"compile\",\"status\":\"WARN\",\"message\":\"35% {path}\"}",
         "[compile] WARN: 35% {path}", PACKAGE_BUILD_LINE_RAW, NULL},
        {"{\"stage\":\"compile\",\"status\":\"CANCEL\",\"message\":\"Still raw\"}",
         "[compile] CANCEL: Still raw", PACKAGE_BUILD_LINE_RAW, NULL},
        {"{\"stage\":\"compile\",\"status\":\"PASS\",\"message\":\"  \"}",
         "[compile] PASS:   ", PACKAGE_BUILD_LINE_RAW, NULL},
        {"{\"stage\":\"compile\",\"status\":\"START\",\"message\":\"\"}",
         "[compile] START: ", PACKAGE_BUILD_LINE_RAW, NULL},
        {"{\"stage\":\"unreasonably_long_stage_name_over_31\",\"status\":\"PASS\",\"message\":\"Keep\"}",
         "[unreasonably_long_stage_name_ov] PASS: Keep", PACKAGE_BUILD_LINE_RAW, NULL},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        PackageProgressEvent event;
        PackageBuildSession session;
        const char *sentence = "unset";
        package_builder_init_session(&session, "TEST00001", "Mark Test");
        assert(package_builder_parse_progress_line(cases[i].json, strlen(cases[i].json), &event));
        package_builder_apply_event(&session, &event);
        assert(session.output_line_count == 1);
        if (strcmp(package_builder_get_output_line(&session, 0), cases[i].line) != 0) {
            fprintf(stderr, "case %zu line: %s\n", i, package_builder_get_output_line(&session, 0));
        }
        assert(strcmp(package_builder_get_output_line(&session, 0), cases[i].line) == 0);
        assert(package_builder_get_output_mark(&session, 0, &sentence) == cases[i].mark);
        if (cases[i].sentence == NULL) {
            assert(sentence == NULL);
        } else {
            assert(sentence != NULL && strcmp(sentence, cases[i].sentence) == 0);
        }
    }
    /* A line the builder did not write from an event is never marked, however it reads. */
    {
        PackageBuildSession session;
        const char *sentence = "unset";
        package_builder_init_session(&session, "TEST00001", "Mark Test");
        package_builder_add_output_line(&session, "[compile] PASS: Looks like a step");
        assert(package_builder_get_output_mark(&session, 0, &sentence) == PACKAGE_BUILD_LINE_RAW);
        assert(sentence == NULL);
        assert(package_builder_get_output_mark(&session, 1, &sentence) == PACKAGE_BUILD_LINE_RAW);
        assert(package_builder_get_output_mark(NULL, 0, &sentence) == PACKAGE_BUILD_LINE_RAW);
    }
}

/* Whether s[0..len) is whole UTF-8 (nk_json's own check). */
static bool whole_utf8(const char *s) {
    return nk_json_validate_utf8((const uint8_t *)s, strlen(s));
}

/* The review of #4530's build lines (round 3): a real compiler failure lost its reason. The
 * player read an event's message into 511 bytes, so nk_cli.py's longest reason (a 300-character
 * diagnostic, here in four-byte characters, and the log path) lost its end, the cut fell inside
 * a character, and Copy details and the Build screen carried the broken text. The progress line
 * below is the one _BuildProgressReporter writes for _package_build_failure_message's message
 * (json.dumps with ensure_ascii=False; tools/test_iso_parity.py checks that message's longest
 * form fits). Through package_builder_poll it reaches the session's reason and the newest output
 * line whole. A message longer than any nk_cli.py writes is cut at a character and ends in an
 * ellipsis, so the cut shows. */
static void test_compiler_failure_reason_reaches_the_player_whole(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: a compiler failure's whole reason reaches the player\n");
    static char message[PACKAGE_BUILD_MESSAGE_LEN];
    size_t used = (size_t)snprintf(message, sizeof(message),
                                   "PACKAGE_BUILD_FAILED: x.c:1:1: error: ");
    for (int i = 0; i < 280; ++i) {       /* U+1D11E, four bytes each */
        memcpy(message + used, "\xF0\x9D\x84\x9E", 4u);
        used += 4u;
    }
    used += (size_t)snprintf(message + used, sizeof(message) - used, "TAIL (exit code 2; full log: /");
    while (used < (size_t)(1700 - 21)) {  /* a long log path, with an e-acute in it */
        memcpy(message + used, "\xC3\xA9", 2u);
        used += 2u;
    }
    used += (size_t)snprintf(message + used, sizeof(message) - used, "/build_TEST.log)");
    assert(used > 1600u && used < sizeof(message) - 1u && whole_utf8(message));

    PackageBuildSession session;
    package_builder_init_session(&session, "TEST80011", "Compiler Failure Fixture");
    int n = snprintf(session.progress_file_path, sizeof(session.progress_file_path),
                     "%s%ccompiler-failure.progress", native_test_get_root(),
                     nk_platform_path_separator());
    assert(n > 0 && (size_t)n < sizeof(session.progress_file_path));
    FILE *progress = nk_fopen_utf8(session.progress_file_path, "wb");
    assert(progress != NULL);
    fprintf(progress, "{\"stage\": \"compile\", \"status\": \"FAIL\", \"message\": \"%s\"}\n",
            message);
    assert(fclose(progress) == 0);
    session.is_building = true;
    package_builder_poll(&session, 1000u);
    assert(session.is_failed);
    assert(strcmp(session.failure_boundary, message) == 0);
    {
        static char want[PACKAGE_BUILD_LINE_LEN];
        const char *sentence = NULL;
        snprintf(want, sizeof(want), "[compile] FAIL: %s", message);
        assert(strcmp(package_builder_get_output_line(&session, session.output_line_count - 1),
                      want) == 0);
        assert(package_builder_get_output_mark(&session, session.output_line_count - 1,
                                               &sentence) == PACKAGE_BUILD_LINE_FAILED);
        assert(sentence != NULL && strcmp(sentence, message) == 0);
    }

    /* Longer than any reason nk_cli.py gives: cut at a character, the cut shown. */
    static char longer[PACKAGE_BUILD_MESSAGE_LEN + 64];
    used = (size_t)snprintf(longer, sizeof(longer), "PACKAGE_BUILD_FAILED: x.c:1:1: error: a");
    while (used + 2u < sizeof(longer)) {
        memcpy(longer + used, "\xC3\xA9", 2u);
        used += 2u;
    }
    longer[used] = '\0';
    progress = nk_fopen_utf8(session.progress_file_path, "ab");
    assert(progress != NULL);
    fprintf(progress, "{\"stage\": \"compile\", \"status\": \"FAIL\", \"message\": \"%s\"}\n",
            longer);
    assert(fclose(progress) == 0);
    session.failure_boundary[0] = '\0';
    package_builder_poll(&session, 1100u);
    {
        size_t len = strlen(session.failure_boundary);
        assert(len > 1000u && len < PACKAGE_BUILD_MESSAGE_LEN);
        assert(whole_utf8(session.failure_boundary));
        assert(len >= 3u && strcmp(session.failure_boundary + len - 3u, "\xE2\x80\xA6") == 0);
        assert(strncmp(session.failure_boundary, longer, len - 3u) == 0);
        assert(whole_utf8(package_builder_get_output_line(&session,
                                                          session.output_line_count - 1)));
    }
    (void)nk_remove_utf8(session.progress_file_path);
}

/* The review of 93d9ed634 (#4530 round 3): nk_json ends a string value at a decoded NUL, so a
 * stage written "compile\u0000future" was recognised as compile and its PASS line showed a
 * success mark, and a status "PASS\u0000x" counted as PASS. A stage or status that held a NUL
 * is now none the parser knows, so its line stays RAW; a NUL in the message alone, or an
 * escaped backslash before "u0000", leaves the names as they are. A stage or status longer
 * than its field was cut at a byte, so 30 letters and an e-acute left half a character in
 * the field and the output line; the cut now falls between characters. */
static void test_event_names_are_read_whole(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest 3d: a stage or status is recognised only whole\n");
    static const struct {
        const char *json;
        PackageBuildStage stage;
        PackageProgressStatus status;
        PackageBuildLineMark mark;
        const char *line;
    } cases[] = {
        {"{\"stage\":\"compile\\u0000future\",\"status\":\"PASS\",\"message\":\"Needs attention\"}",
         PACKAGE_BUILD_STAGE_IDLE, PACKAGE_PROGRESS_STATUS_PASS, PACKAGE_BUILD_LINE_RAW,
         "[compile] PASS: Needs attention"},
        {"{\"stage\":\"package\\u0000\",\"status\":\"PASS\",\"message\":\"Not the package\"}",
         PACKAGE_BUILD_STAGE_IDLE, PACKAGE_PROGRESS_STATUS_PASS, PACKAGE_BUILD_LINE_RAW,
         "[package] PASS: Not the package"},
        {"{\"stage\":\"compile\",\"status\":\"PASS\\u0000x\",\"message\":\"Needs attention\"}",
         PACKAGE_BUILD_STAGE_COMPILE, PACKAGE_PROGRESS_STATUS_UNKNOWN, PACKAGE_BUILD_LINE_RAW,
         "[compile] PASS: Needs attention"},
        {"{\"stage\":\"compile\",\"status\":\"PASS\",\"message\":\"Kept\\u0000 cut\"}",
         PACKAGE_BUILD_STAGE_COMPILE, PACKAGE_PROGRESS_STATUS_PASS, PACKAGE_BUILD_LINE_PASSED,
         "[compile] PASS: Kept\xE2\x80\xA6"},
        {"{\"stage\":\"compile\",\"status\":\"PASS\",\"message\":\"\\\\u0000 is text\"}",
         PACKAGE_BUILD_STAGE_COMPILE, PACKAGE_PROGRESS_STATUS_PASS, PACKAGE_BUILD_LINE_PASSED,
         "[compile] PASS: \\u0000 is text"},
        {"{\"stage\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\\u00e9\",\"status\":\"PASS\",\"message\":\"Raw\"}",
         PACKAGE_BUILD_STAGE_IDLE, PACKAGE_PROGRESS_STATUS_PASS, PACKAGE_BUILD_LINE_RAW,
         "[aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa] PASS: Raw"},
        {"{\"stage\":\"compile\",\"status\":\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\\u00e9\",\"message\":\"Raw\"}",
         PACKAGE_BUILD_STAGE_COMPILE, PACKAGE_PROGRESS_STATUS_UNKNOWN, PACKAGE_BUILD_LINE_RAW,
         "[compile] bbbbbbbbbbbbbbbbbbbbbbbbbbbbbb: Raw"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        PackageProgressEvent event;
        PackageBuildSession session;
        const char *sentence = "unset";
        package_builder_init_session(&session, "TEST00001", "Name Test");
        assert(package_builder_parse_progress_line(cases[i].json, strlen(cases[i].json), &event));
        if (event.stage_enum != cases[i].stage || event.status_enum != cases[i].status) {
            fprintf(stderr, "case %zu: stage %d status %d\n", i, (int)event.stage_enum,
                    (int)event.status_enum);
        }
        assert(event.stage_enum == cases[i].stage);
        assert(event.status_enum == cases[i].status);
        assert(whole_utf8(event.stage) && whole_utf8(event.status));
        package_builder_apply_event(&session, &event);
        assert(session.output_line_count == 1);
        if (strcmp(package_builder_get_output_line(&session, 0), cases[i].line) != 0) {
            fprintf(stderr, "case %zu line: %s\n", i, package_builder_get_output_line(&session, 0));
        }
        assert(strcmp(package_builder_get_output_line(&session, 0), cases[i].line) == 0);
        assert(whole_utf8(package_builder_get_output_line(&session, 0)));
        assert(package_builder_get_output_mark(&session, 0, &sentence) == cases[i].mark);
    }
    /* Nothing changed for the package's own PASS: it still completes the build, and one that
       held a NUL does not. */
    {
        static const char pass[] =
            "{\"stage\":\"package\",\"status\":\"PASS\",\"message\":\"Runtime package cached\"}";
        static const char nul_pass[] =
            "{\"stage\":\"package\",\"status\":\"PASS\\u0000\",\"message\":\"Runtime package cached\"}";
        PackageProgressEvent event;
        PackageBuildSession session;
        package_builder_init_session(&session, "TEST00001", "Name Test");
        assert(package_builder_parse_progress_line(nul_pass, sizeof(nul_pass) - 1u, &event));
        package_builder_apply_event(&session, &event);
        assert(session.current_stage != PACKAGE_BUILD_STAGE_COMPLETE);
        assert(package_builder_parse_progress_line(pass, sizeof(pass) - 1u, &event));
        package_builder_apply_event(&session, &event);
        assert(session.current_stage == PACKAGE_BUILD_STAGE_COMPLETE);
    }
}

/* #4876: nk_json ends a string at a decoded NUL, so a FAIL message "START\u0000TAIL" gave the
 * reason "START" and the line "[compile] FAIL: START" with nothing to show the rest was gone.
 * A message that held a NUL now ends in the "…" of a cut text, in the reason and the line;
 * one that fills its field keeps the mark inside it, between characters. */
static void test_message_cut_at_a_nul_is_marked(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest 3d2: a message cut at a NUL is marked as cut\n");
    static const char fail[] =
        "{\"stage\":\"compile\",\"status\":\"FAIL\",\"message\":\"START\\u0000TAIL\"}";
    PackageProgressEvent event;
    PackageBuildSession session;
    const char *sentence = NULL;
    package_builder_init_session(&session, "TEST00001", "Cut Test");
    assert(package_builder_parse_progress_line(fail, sizeof(fail) - 1u, &event));
    assert(event.stage_enum == PACKAGE_BUILD_STAGE_COMPILE);
    assert(event.status_enum == PACKAGE_PROGRESS_STATUS_FAIL);
    package_builder_apply_event(&session, &event);
    assert(session.is_failed);
    if (strcmp(session.failure_boundary, "START\xE2\x80\xA6") != 0) {
        fprintf(stderr, "reason: %s\n", session.failure_boundary);
    }
    assert(strcmp(session.failure_boundary, "START\xE2\x80\xA6") == 0);
    assert(strcmp(package_builder_get_output_line(&session, 0),
                  "[compile] FAIL: START\xE2\x80\xA6") == 0);
    assert(package_builder_get_output_mark(&session, 0, &sentence) == PACKAGE_BUILD_LINE_FAILED);

    /* The build tools' own failure reads its message the same way. */
    static const char install[] = "{\"event\":\"install-failed\",\"code\":\"FETCH_FAILED\","
                                  "\"message\":\"Download stopped\\u0000 at 40%\"}";
    assert(package_builder_parse_progress_line(install, sizeof(install) - 1u, &event));
    assert(strcmp(event.message, "Download stopped\xE2\x80\xA6") == 0);

    /* No NUL, no mark; a NUL in another field marks nothing in the message. */
    static const char plain[] = "{\"stage\":\"compile\",\"status\":\"FAIL\",\"message\":\"START\","
                                "\"notice\":\"a\\u0000b\"}";
    assert(package_builder_parse_progress_line(plain, sizeof(plain) - 1u, &event));
    assert(strcmp(event.message, "START") == 0);

    /* A message that fills its field before the NUL: the mark replaces its last characters,
       never half of one. */
    static char full[PACKAGE_BUILD_MESSAGE_LEN + 128];
    size_t used = (size_t)snprintf(full, sizeof(full),
                                   "{\"stage\":\"compile\",\"status\":\"FAIL\",\"message\":\"x");
    for (size_t i = 0; i < (PACKAGE_BUILD_MESSAGE_LEN - 3u) / 2u; ++i) {
        memcpy(full + used, "\xC3\xA9", 2u); /* e-acute */
        used += 2u;
    }
    used += (size_t)snprintf(full + used, sizeof(full) - used, "\\u0000TAIL\"}");
    assert(used < sizeof(full));
    assert(package_builder_parse_progress_line(full, used, &event));
    size_t len = strlen(event.message);
    assert(len < sizeof(event.message) && len > sizeof(event.message) - 8u);
    assert(memcmp(event.message + len - 3u, "\xE2\x80\xA6", 3u) == 0);
    assert(whole_utf8(event.message));
}

/* The review of 93d9ed634 (#4530 round 3): any event that carried a part count was taken for a
 * count update and left out of the output lines, so a warning or a failure with counters
 * disappeared from the log the Build screen shows. Counts come on nk_cli.py's RUNNING compile
 * lines, and only those stay out of it; a WARN or FAIL with a count is a line like any other. */
static void test_counted_warning_stays_in_the_log(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest 3e: a warning that carries a count stays in the log\n");
    static const char running[] = "{\"stage\":\"compile\",\"status\":\"RUNNING\","
                                  "\"message\":\"Compiling part 2 of 4\",\"completed\":1,\"total\":4}";
    static const char warn[] = "{\"stage\":\"compile\",\"status\":\"WARN\","
                               "\"message\":\"Warning TAIL\",\"completed\":2,\"total\":4}";
    static const char fail[] = "{\"stage\":\"compile\",\"status\":\"FAIL\","
                               "\"message\":\"Stopped TAIL\",\"completed\":3,\"total\":4}";
    PackageProgressEvent event;
    PackageBuildSession session;
    const char *sentence = NULL;
    package_builder_init_session(&session, "TEST00001", "Count Test");
    assert(package_builder_parse_progress_line(running, sizeof(running) - 1u, &event));
    package_builder_apply_event(&session, &event);
    assert(session.output_line_count == 0);
    assert(session.parts_completed == 1 && session.parts_total == 4);
    assert(package_builder_parse_progress_line(warn, sizeof(warn) - 1u, &event));
    assert(event.parts_total == 4);
    package_builder_apply_event(&session, &event);
    assert(session.parts_completed == 2 && session.parts_total == 4);
    assert(session.output_line_count == 1);
    assert(strcmp(package_builder_get_output_line(&session, 0),
                  "[compile] WARN: Warning TAIL") == 0);
    assert(package_builder_get_output_mark(&session, 0, &sentence) == PACKAGE_BUILD_LINE_RAW);
    assert(package_builder_parse_progress_line(fail, sizeof(fail) - 1u, &event));
    package_builder_apply_event(&session, &event);
    assert(session.output_line_count == 2);
    assert(strcmp(package_builder_get_output_line(&session, 1),
                  "[compile] FAIL: Stopped TAIL") == 0);
    assert(package_builder_get_output_mark(&session, 1, &sentence) == PACKAGE_BUILD_LINE_FAILED);
    assert(sentence != NULL && strcmp(sentence, "Stopped TAIL") == 0);
    assert(session.is_failed && strcmp(session.failure_boundary, "Stopped TAIL") == 0);

    /* #4876: only the compile stage's own RUNNING count stays out of the log. A counted
       RUNNING line of a stage the parser does not name is shown as it is written. */
    static const char future[] = "{\"stage\":\"future\",\"status\":\"RUNNING\","
                                 "\"message\":\"Needs attention TAIL\",\"completed\":1,\"total\":2}";
    package_builder_init_session(&session, "TEST00001", "Count Test");
    assert(package_builder_parse_progress_line(future, sizeof(future) - 1u, &event));
    assert(event.parts_total == 2 && event.status_enum == PACKAGE_PROGRESS_STATUS_RUNNING);
    package_builder_apply_event(&session, &event);
    assert(session.output_line_count == 1);
    assert(strcmp(package_builder_get_output_line(&session, 0),
                  "[future] RUNNING: Needs attention TAIL") == 0);
    assert(package_builder_get_output_mark(&session, 0, &sentence) == PACKAGE_BUILD_LINE_RAW);
}

static void test_python_and_cli_discovery(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest 4: toolchain discovery\n");
    char python_path[NK_MAX_PATH];
    bool found_py = package_builder_find_python(python_path, sizeof(python_path));
    if (found_py) {
        assert(strlen(python_path) > 0);
        printf("   Found compatible Python at: %s\n", python_path);
    } else {
        assert(python_path[0] == '\0');
        printf("   No runnable CPython 3.15 or 3.14 found on this host.\n");
    }

    /* The Makefile runs this test from the checkout root. The search is given that root
     * by name, with NK_INSTALL_ROOT cleared, so the CLI it finds is this checkout's own and
     * not one an inherited override points at. */
    char repo_root[NK_MAX_PATH];
    char expected_cli[NK_MAX_PATH + 32];
    char expected_abs[NK_MAX_PATH + 32];
    assert(nk_tb_getcwd(repo_root, sizeof(repo_root)) != NULL);
    snprintf(expected_cli, sizeof(expected_cli), "%s%ctools%cnk_cli.py", repo_root,
             nk_platform_path_separator(), nk_platform_path_separator());
    if (!nk_platform_file_exists(expected_cli)) {
        fprintf(stderr, "[PACKAGE_BUILDER_TEST] Subtest 4 runs from the checkout root: "
                        "%s is missing\n", expected_cli);
        assert(nk_platform_file_exists(expected_cli));
    }
    assert(nk_platform_absolute_path(expected_cli, expected_abs, sizeof(expected_abs)));
    /* Copy the prior value out: clearing or resetting invalidates getenv's pointer. */
    char prior_override[1024];
    prior_override[0] = '\0';
    const char *live_override = getenv("NK_INSTALL_ROOT");
    if (live_override && live_override[0]) {
        snprintf(prior_override, sizeof(prior_override), "%s", live_override);
    }
    nk_tb_set_env("NK_INSTALL_ROOT", NULL);

    char cli_path[NK_MAX_PATH];
    bool found_cli = package_builder_find_cli(repo_root, cli_path, sizeof(cli_path));
    nk_tb_set_env("NK_INSTALL_ROOT", prior_override[0] ? prior_override : NULL);
    assert(found_cli);
    if (strcmp(cli_path, expected_abs) != 0) {
        fprintf(stderr, "[PACKAGE_BUILDER_TEST] CLI from another tree: expected '%s', got '%s'\n",
                expected_abs, cli_path);
        assert(strcmp(cli_path, expected_abs) == 0);
    }
    printf("   Found CLI at: %s\n", cli_path);
}

static void test_session_cancellation(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest 5: session cancellation\n");
    PackageBuildSession session;
    package_builder_init_session(&session, "TEST80001", "Cancel Test");
    session.is_building = true;

    package_builder_cancel(&session);
    assert(!session.is_building);
    assert(session.is_cancelled);
    assert(session.current_stage == PACKAGE_BUILD_STAGE_CANCELLED);
    assert(strcmp(session.current_stage_name, "cancelled") == 0);
    assert(strcmp(session.current_message, "Build canceled.") == 0);

    /* #4202: a child that has reported its failure still runs until it ends; neither its
       later events nor Cancel move the failed stage, which the card (a preflight refusal
       is "Build not started") and Copy details read. A later FAIL is the failure. */
    static const struct { const char *stage; const char *fail; } kept[] = {
        {"preflight", "{\"stage\":\"preflight\",\"status\":\"FAIL\","
                      "\"message\":\"Build refused: another build in progress.\"}"},
        {"compile", "{\"stage\":\"compile\",\"status\":\"FAIL\","
                    "\"message\":\"Compiler missing.\",\"code\":\"PACKAGE_BUILD_FAILED\"}"},
    };
    static const char *const later[] = {
        "{\"stage\":\"package\",\"status\":\"START\",\"message\":\"Cleaning up.\"}",
        "{\"stage\":\"package\",\"status\":\"PASS\",\"message\":\"Package ready.\"}",
    };
    for (size_t i = 0; i < sizeof(kept) / sizeof(kept[0]); i++) {
        PackageBuildSession failed;
        PackageProgressEvent ev;
        package_builder_init_session(&failed, "TEST80003", "Cancel After Failure");
        failed.is_building = true;
        assert(package_builder_parse_progress_line(kept[i].fail, strlen(kept[i].fail), &ev));
        package_builder_apply_event(&failed, &ev);
        char reason[sizeof(failed.failure_boundary)];
        char code[sizeof(failed.failure_code)];
        snprintf(reason, sizeof(reason), "%s", failed.failure_boundary);
        snprintf(code, sizeof(code), "%s", failed.failure_code);
        for (size_t j = 0; j < sizeof(later) / sizeof(later[0]); j++) {
            assert(package_builder_parse_progress_line(later[j], strlen(later[j]), &ev));
            package_builder_apply_event(&failed, &ev);
        }
        bool after_events = failed.current_stage == PACKAGE_BUILD_STAGE_FAILED &&
                            strcmp(failed.current_stage_name, kept[i].stage) == 0 &&
                            failed.is_failed && !failed.is_complete;
        package_builder_cancel(&failed);
        bool after_cancel = !failed.is_building && failed.is_cancelled && failed.is_failed &&
                            failed.current_stage == PACKAGE_BUILD_STAGE_FAILED &&
                            strcmp(failed.current_stage_name, kept[i].stage) == 0 &&
                            strcmp(failed.failure_boundary, reason) == 0 &&
                            strcmp(failed.failure_code, code) == 0;
        if (!after_events || !after_cancel) {
            fprintf(stderr, "[PACKAGE_BUILDER_TEST] %s failure: stage \"%s\" (%d), complete %d, "
                    "reason \"%s\", code \"%s\"\n", kept[i].stage,
                    failed.current_stage_name, (int)failed.current_stage, failed.is_complete ? 1 : 0,
                    failed.failure_boundary, failed.failure_code);
        }
        assert(after_events && "a later event keeps the failed stage");
        assert(after_cancel && "Cancel after a failure keeps its stage, reason and code");
    }

    /* A later FAIL replaces the failure, its stage with it. */
    PackageBuildSession twice;
    PackageProgressEvent ev;
    package_builder_init_session(&twice, "TEST80004", "Two Failures");
    assert(package_builder_parse_progress_line(kept[0].fail, strlen(kept[0].fail), &ev));
    package_builder_apply_event(&twice, &ev);
    assert(package_builder_parse_progress_line(kept[1].fail, strlen(kept[1].fail), &ev));
    package_builder_apply_event(&twice, &ev);
    assert(strcmp(twice.current_stage_name, "compile") == 0);
    assert(strcmp(twice.failure_boundary, "Compiler missing.") == 0);
    assert(strcmp(twice.failure_code, "PACKAGE_BUILD_FAILED") == 0);
}

/* Bounded wait for a real package build (#509). The child's own exit status is
   the answer; this only caps a build that never ends. */
#define ROUTE_BUILD_TIMEOUT_MS 900000
#define ROUTE_POLL_INTERVAL_MS 50

/* The wait for a child that should end. It only ends a test that would hang, so it is long: a child
   at background priority has taken 25 s just to start and end on a busy PC (#6214). */
#define CHILD_END_LIMIT_MS 300000u

static uint64_t route_now_ms(void) {
#if defined(_WIN32) || defined(_WIN64)
    return (uint64_t)GetTickCount64();
#else
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000u + (uint64_t)(now.tv_nsec / 1000000);
#endif
}

/* An snprintf result that must fit: a path or line the test builds is never cut short. */
static void assert_formatted(int written, size_t size) {
    assert(written > 0 && (size_t)written < size);
}

static void route_pause_ms(int ms) {
#if defined(_WIN32) || defined(_WIN64)
    Sleep((DWORD)ms);
#else
    struct timespec request;
    request.tv_sec = ms / 1000;
    request.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&request, NULL);
#endif
}

static bool route_unpack_progress(void *context, uint64_t done, uint64_t total) {
    (void)context;
    if (done == total) printf("PACKAGE_UNPACK_ROUTE bytes=%llu\n", (unsigned long long)done);
    return true;
}

/* What the player does before a build or a report: the root the finders take, unpacked first when
   the ZIP holds its tools packed (#4266). */
static bool route_tools_root(const char *install_root, const char *user_data_root, char *out,
                             size_t out_size) {
    char error[512];
    char code[48];
    PackageUnpackState state = package_builder_tools_root(install_root, user_data_root, out, out_size,
                                                          error, sizeof(error));
    if (state == PACKAGE_UNPACK_NEEDED) {
        if (package_builder_unpack_tools(install_root, user_data_root, route_unpack_progress, NULL, code,
                                         sizeof(code), error, sizeof(error)) != PACKAGE_UNPACK_DONE) {
            printf("PACKAGE_UNPACK_ROUTE status=FAIL code=%s boundary=%s\n", code, error);
            return false;
        }
        state = package_builder_tools_root(install_root, user_data_root, out, out_size, error,
                                           sizeof(error));
    }
    printf("PACKAGE_UNPACK_ROUTE state=%d root=%s\n", (int)state, out);
    return state == PACKAGE_UNPACK_NONE || state == PACKAGE_UNPACK_READY;
}

/* Unpacks a packed ZIP's tools and compares the build identity its list names with the one the
   unpacked source tree has. */
static int run_unpack_route(const char *install_root, const char *user_data_root) {
    char root[NK_MAX_PATH];
    char listed[4][65];
    NkPackageBuildIdentity tree;
    if (!package_builder_tools_packed(install_root) ||
        !route_tools_root(install_root, user_data_root, root, sizeof(root)) ||
        !package_builder_packed_build_identity(install_root, listed) ||
        !nk_title_manifest_source_build_identity(root, &tree)) {
        puts("PACKAGE_UNPACK_ROUTE status=FAIL");
        return 1;
    }
    bool same = strcmp(listed[0], tree.runtime_source_digest) == 0 &&
                strcmp(listed[1], tree.analyzer_sha256) == 0 &&
                strcmp(listed[2], tree.codegen_sha256) == 0 && strcmp(listed[3], tree.planner_sha256) == 0;
    printf("PACKAGE_UNPACK_ROUTE status=%s\n", same ? "PASS" : "FAIL reason=build-identity");
    return same ? 0 : 1;
}

/* Drive the BUILD PACKAGE action the way the player does: discover the
 * interpreter and the CLI through the player's own lookups, start the build
 * through the player's own session, and report the state the UI would show.
 * Nothing here is stubbed -- nk_cli.py build-package runs the production
 * analysis, codegen and compile. A release zip's prereqs/ beside install_root
 * outranks PATH and is refused by name when damaged, as in
 * player_app_start_package_build (#3458). */
static int run_build_package_route(const char *install_folder,
                                   const char *user_data_root,
                                   const char *disc_id,
                                   const char *log_dir) {
    char install_root[NK_MAX_PATH];
    if (!route_tools_root(install_folder, user_data_root, install_root, sizeof(install_root))) {
        printf("PACKAGE_BUILD_ROUTE status=FAIL reason=unpack\n");
        return 2;
    }
    char cli_path[NK_MAX_PATH];
    bool have_cli = package_builder_find_cli(install_root, cli_path, sizeof(cli_path));
    PackageBundledTools bundled;
    PackageBundleStatus bundle = have_cli ?
        package_builder_resolve_bundled_tools(install_root, cli_path, &bundled) : PACKAGE_BUNDLE_ABSENT;
    if (bundle == PACKAGE_BUNDLE_INVALID) {
        printf("PACKAGE_BUILD_ROUTE status=FAIL reason=bundle-invalid\n");
        printf("PACKAGE_BUILD_ROUTE boundary=%s\n", bundled.error);
        return 2;
    }
    char python_path[NK_MAX_PATH];
    if (bundle == PACKAGE_BUNDLE_VALID) {
        snprintf(python_path, sizeof(python_path), "%s", bundled.python_path);
    } else if (!package_builder_find_python(python_path, sizeof(python_path))) {
        printf("PACKAGE_BUILD_ROUTE status=FAIL reason=python-not-found\n");
        return 2;
    }
    if (!have_cli) {
        printf("PACKAGE_BUILD_ROUTE status=FAIL reason=cli-not-found\n");
        return 2;
    }
    printf("PACKAGE_BUILD_ROUTE python=%s\n", python_path);
    printf("PACKAGE_BUILD_ROUTE cli=%s\n", cli_path);

    PackageBuildSession session;
    package_builder_init_session(&session, disc_id, "Player Package Route");
    if (bundle == PACKAGE_BUNDLE_VALID) {
        snprintf(session.prerequisites_root, sizeof(session.prerequisites_root), "%s", bundled.root);
        printf("PACKAGE_BUILD_ROUTE bundle=%s\n", bundled.root);
    }
    if (package_builder_start(&session, python_path, cli_path, user_data_root, log_dir) != NK_OK) {
        printf("PACKAGE_BUILD_ROUTE status=FAIL reason=spawn-failed\n");
        printf("PACKAGE_BUILD_ROUTE boundary=%s\n", session.failure_boundary);
        return 2;
    }

    uint64_t deadline = route_now_ms() + ROUTE_BUILD_TIMEOUT_MS;
    while (session.is_building && route_now_ms() < deadline) {
        package_builder_poll(&session, route_now_ms());
        if (session.is_building) route_pause_ms(ROUTE_POLL_INTERVAL_MS);
    }
    if (session.is_building) {
        package_builder_cancel(&session);
        printf("PACKAGE_BUILD_ROUTE status=FAIL reason=timeout boundary=package build did not finish in %d ms\n",
               ROUTE_BUILD_TIMEOUT_MS);
        return 3;
    }

    for (int i = 0; i < session.output_line_count; i++) {
        printf("PACKAGE_BUILD_OUTPUT %s\n", package_builder_get_output_line(&session, i));
    }
    printf("PACKAGE_BUILD_ROUTE stage=%s complete=%d failed=%d exit=%d\n",
           session.current_stage_name, session.is_complete ? 1 : 0,
           session.is_failed ? 1 : 0, session.exit_code);
    if (session.failure_boundary[0]) {
        printf("PACKAGE_BUILD_ROUTE boundary=%s\n", session.failure_boundary);
    }
    printf("PACKAGE_BUILD_ROUTE log=%s\n", session.log_file_path);
    printf("PACKAGE_BUILD_ROUTE progress=%s\n", session.progress_file_path);

    if (session.is_failed) {
        printf("PACKAGE_BUILD_ROUTE status=FAIL\n");
        return 1;
    }
    if (!session.is_complete) {
        printf("PACKAGE_BUILD_ROUTE status=FAIL reason=incomplete\n");
        return 1;
    }
    printf("PACKAGE_BUILD_ROUTE status=PASS\n");
    return 0;
}

/* A build child that exits 0 without ever reporting a package PASS must end the
 * session as a failure. Before this, the session stayed in the building state
 * with no terminal flag, so the screen read "Building package..." forever. The
 * child is this test binary run with --child-exit-zero. */
static const char *s_self_executable;
/* Checks this host cannot run, named in the final summary so a skip never reads as a pass. */
static int s_not_run_checks;

static char *copy_env_value(const char *name) {
    const char *value = getenv(name);
    if (!value) return NULL;
    size_t length = strlen(value) + 1;
    char *copy = (char *)malloc(length);
    assert(copy != NULL);
    memcpy(copy, value, length);
    return copy;
}

static void restore_env_value(const char *name, const char *value) {
#if defined(_WIN32) || defined(_WIN64)
    assert(_putenv_s(name, value ? value : "") == 0);
#else
    native_test_set_env(name, value);
#endif
}

static void copy_self_executable(const char *destination) {
    char source[NK_MAX_PATH];
    assert(s_self_executable && s_self_executable[0]);
    assert(nk_platform_absolute_path(s_self_executable, source, sizeof(source)));
    FILE *input = nk_fopen_utf8(source, "rb");
    FILE *output = nk_fopen_utf8(destination, "wb");
    assert(input != NULL);
    assert(output != NULL);
    unsigned char buffer[16384];
    for (;;) {
        size_t count = fread(buffer, 1, sizeof(buffer), input);
        if (count) assert(fwrite(buffer, 1, count, output) == count);
        if (count < sizeof(buffer)) {
            assert(feof(input));
            break;
        }
    }
    assert(fclose(input) == 0);
    assert(fclose(output) == 0);
#if !defined(_WIN32) && !defined(_WIN64)
    assert(chmod(destination, S_IRUSR | S_IWUSR | S_IXUSR) == 0);
#endif
}

/* A stub answering the version probe as stub_mode says: on PATH, or on Android
 * the APK's Python in the native library folder (the test's own folder under
 * adb shell). on_path puts it on PATH on Android too, where it must be ignored. */
static void assert_python_probe_case_at(const char *case_name, const char *stub_mode,
                                        bool on_path, bool expected_found) {
    char directory[NATIVE_TEST_PATH_MAX];
    char candidate[NATIVE_TEST_PATH_MAX];
    char resolved_candidate[NATIVE_TEST_PATH_MAX];
#if defined(_WIN32) || defined(_WIN64)
    const char *candidate_name = "python.exe";
#else
    const char *candidate_name = "python3";
#endif
    int written = snprintf(directory, sizeof(directory), "%s%c%s",
                           native_test_get_root(), nk_platform_path_separator(), case_name);
    assert(written > 0 && (size_t)written < sizeof(directory));
    assert(nk_platform_mkdir_p(directory));
#if defined(__ANDROID__)
    char tool_dir[NATIVE_TEST_PATH_MAX];
    assert(nk_platform_get_tool_dir(tool_dir, sizeof(tool_dir)));
    written = on_path
        ? snprintf(candidate, sizeof(candidate), "%s/%s", directory, candidate_name)
        : snprintf(candidate, sizeof(candidate), "%s/libnk_python.so", tool_dir);
#else
    (void)on_path;
    written = snprintf(candidate, sizeof(candidate), "%s%c%s",
                       directory, nk_platform_path_separator(), candidate_name);
#endif
    assert(written > 0 && (size_t)written < sizeof(candidate));
    copy_self_executable(candidate);

    native_test_set_env("PATH", directory);
    native_test_set_env("PYTHON", NULL);
    native_test_set_env("NAKAGAWA_PLAYER_UI_TEST_NO_HOST_PYTHON", "1");
    native_test_set_env("NAKAGAWA_TEST_PYTHON_STUB_MODE", stub_mode);

    char found_path[NK_MAX_PATH];
    bool found = package_builder_find_python(found_path, sizeof(found_path));
    printf("[PACKAGE_BUILDER_PYTHON_PROBE] case=%s expected=%s found=%s\n",
           case_name, expected_found ? "true" : "false", found ? "true" : "false");
    fflush(stdout);
    assert(found == expected_found);
    if (expected_found) {
        assert(nk_platform_absolute_path(candidate, resolved_candidate,
                                         sizeof(resolved_candidate)));
        assert(strcmp(found_path, resolved_candidate) == 0);
    } else {
        assert(found_path[0] == '\0');
    }
#if defined(__ANDROID__)
    /* The tool folder is the runner's bin folder: leave nothing behind in it. */
    assert(nk_remove_utf8(candidate) == 0);
#endif
}

static void assert_python_probe_case(const char *case_name, const char *stub_mode,
                                     bool expected_found) {
    assert_python_probe_case_at(case_name, stub_mode, false, expected_found);
}

static void test_python_candidate_validation(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: Python candidates must run CPython 3.14 or 3.15\n");
    char *saved_path = copy_env_value("PATH");
    char *saved_python = copy_env_value("PYTHON");
    char *saved_isolation = copy_env_value("NAKAGAWA_PLAYER_UI_TEST_NO_HOST_PYTHON");
    char *saved_mode = copy_env_value("NAKAGAWA_TEST_PYTHON_STUB_MODE");

    assert_python_probe_case("python-probe-store-stub", "store-stub", false);
    assert_python_probe_case("python-probe-wrong-version", "wrong-version", false);
#if defined(__ANDROID__)
    /* The app's own Python is the pinned 3.15, as in a release bundle: a 3.14
     * in the tool folder is not it. */
    assert_python_probe_case("python-probe-cpython-314", "cpython-314", false);
#else
    assert_python_probe_case("python-probe-cpython-314", "cpython-314", true);
#endif
    assert_python_probe_case("python-probe-cpython-315", "cpython-315", true);
    assert_python_probe_case("python-probe-timeout", "timeout", false);
#if defined(__ANDROID__)
    /* A runnable 3.15 on PATH is outside the native library folder: Android
     * would refuse to start it, so the search never offers it. */
    assert_python_probe_case_at("python-probe-path-ignored", "cpython-315", true, false);
#endif

    restore_env_value("PATH", saved_path);
    restore_env_value("PYTHON", saved_python);
    restore_env_value("NAKAGAWA_PLAYER_UI_TEST_NO_HOST_PYTHON", saved_isolation);
    restore_env_value("NAKAGAWA_TEST_PYTHON_STUB_MODE", saved_mode);
    free(saved_path);
    free(saved_python);
    free(saved_isolation);
    free(saved_mode);
}

#if !defined(_WIN32) && !defined(_WIN64) && !defined(__ANDROID__)
/* A fresh folder for one versioned-name case. */
static void python_names_case_dir(const char *case_name, char *out, size_t out_size) {
    int written = snprintf(out, out_size, "%s/%s", native_test_get_root(), case_name);
    assert(written > 0 && (size_t)written < out_size);
    assert(nk_platform_mkdir_p(out));
}

/* A probe stub named name in directory; its absolute path goes to out. */
static void python_names_stub(const char *directory, const char *name,
                              char *out, size_t out_size) {
    char candidate[NATIVE_TEST_PATH_MAX];
    int written = snprintf(candidate, sizeof(candidate), "%s/%s", directory, name);
    assert(written > 0 && (size_t)written < sizeof(candidate));
    copy_self_executable(candidate);
    assert(nk_platform_absolute_path(candidate, out, out_size));
}

static void assert_python_names_case(const char *case_name, const char *path_env,
                                     const char *python_env, const char *expected) {
    native_test_set_env("PATH", path_env);
    native_test_set_env("PYTHON", python_env);
    /* PYTHON is read only without the isolation switch; the PATH-only cases keep it
     * so the host's own /usr/bin interpreters cannot answer for the stubs. */
    native_test_set_env("NAKAGAWA_PLAYER_UI_TEST_NO_HOST_PYTHON", python_env ? NULL : "1");
    char found_path[NK_MAX_PATH];
    bool found = package_builder_find_python(found_path, sizeof(found_path));
    printf("[PACKAGE_BUILDER_PYTHON_NAMES] case=%s found=%s path=%s expected=%s\n",
           case_name, found ? "true" : "false", found ? found_path : "", expected);
    fflush(stdout);
    assert(found);
    assert(strcmp(found_path, expected) == 0);
}

/* Linux installs CPython under its versioned name (python3.15 from deadsnakes on
 * Ubuntu 24.04, whose python3 is 3.12): the search finds it on PATH, and a bare
 * PYTHON name is looked up on PATH (issue #306). */
static void test_python_versioned_names(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: versioned CPython names on PATH and in PYTHON\n");
    char *saved_path = copy_env_value("PATH");
    char *saved_python = copy_env_value("PYTHON");
    char *saved_isolation = copy_env_value("NAKAGAWA_PLAYER_UI_TEST_NO_HOST_PYTHON");
    char *saved_mode = copy_env_value("NAKAGAWA_TEST_PYTHON_STUB_MODE");
    native_test_set_env("NAKAGAWA_TEST_PYTHON_STUB_MODE", "by-name");

    char dir[NATIVE_TEST_PATH_MAX];
    char dir_b[NATIVE_TEST_PATH_MAX];
    char stub[NATIVE_TEST_PATH_MAX];
    char other[NATIVE_TEST_PATH_MAX];
    char path_env[NATIVE_TEST_PATH_MAX * 2 + 2];

    /* 1. A python3.15 beside a python3 that is not 3.14 or 3.15. */
    python_names_case_dir("python-names-315-beside-python3", dir, sizeof(dir));
    python_names_stub(dir, "python3.15", stub, sizeof(stub));
    python_names_stub(dir, "python3", other, sizeof(other));
    assert_python_names_case("python3.15-on-path", dir, NULL, stub);

    /* 2. PYTHON=python3.15, a bare name, with it on PATH. */
    python_names_case_dir("python-names-env-bare-315", dir, sizeof(dir));
    python_names_stub(dir, "python3.15", stub, sizeof(stub));
    assert_python_names_case("python-env-bare-python3.15", dir, "python3.15", stub);

    /* 2b. A bare PYTHON naming a 3.14 is the user's choice over a 3.15 beside it:
     * PYTHON itself was resolved, not the PATH scan. */
    python_names_case_dir("python-names-env-bare-314", dir, sizeof(dir));
    python_names_stub(dir, "python3.15", other, sizeof(other));
    python_names_stub(dir, "python3.14", stub, sizeof(stub));
    assert_python_names_case("python-env-bare-python3.14", dir, "python3.14", stub);

    /* 2c. A PYTHON value with a '/' is that path, even off PATH: a 3.14 outside PATH is
     * the user's choice over a 3.15 on it. */
    python_names_case_dir("python-names-env-path-off-path", dir_b, sizeof(dir_b));
    python_names_stub(dir_b, "python3.14", stub, sizeof(stub));
    python_names_case_dir("python-names-env-path-on-path", dir, sizeof(dir));
    python_names_stub(dir, "python3.15", other, sizeof(other));
    assert_python_names_case("python-env-path-off-path", dir, stub, stub);

    /* 3. Only a python3.14: the 3.14 pass finds it. */
    python_names_case_dir("python-names-314-only", dir, sizeof(dir));
    python_names_stub(dir, "python3.14", stub, sizeof(stub));
    assert_python_names_case("python3.14-only", dir, NULL, stub);

    /* 4. A python3.15 later on PATH wins over an earlier python3.14. */
    python_names_case_dir("python-names-314-first", dir, sizeof(dir));
    python_names_case_dir("python-names-315-later", dir_b, sizeof(dir_b));
    python_names_stub(dir, "python3.14", other, sizeof(other));
    python_names_stub(dir_b, "python3.15", stub, sizeof(stub));
    int written = snprintf(path_env, sizeof(path_env), "%s:%s", dir, dir_b);
    assert(written > 0 && (size_t)written < sizeof(path_env));
    assert_python_names_case("python3.15-over-earlier-3.14", path_env, NULL, stub);

    restore_env_value("PATH", saved_path);
    restore_env_value("PYTHON", saved_python);
    restore_env_value("NAKAGAWA_PLAYER_UI_TEST_NO_HOST_PYTHON", saved_isolation);
    restore_env_value("NAKAGAWA_TEST_PYTHON_STUB_MODE", saved_mode);
    free(saved_path);
    free(saved_python);
    free(saved_isolation);
    free(saved_mode);
}
#endif

static int run_python_probe_stub(int argc, char *argv[]) {
    static const char *probe_315 =
        "import sys, sysconfig; sys.exit(sys.implementation.name != 'cpython' or "
        "sysconfig.get_platform().startswith('mingw') or "
        "sys.version_info[:2] != (3, 15))";
    static const char *probe_314_or_315 =
        "import sys, sysconfig; sys.exit(sys.implementation.name != 'cpython' or "
        "sysconfig.get_platform().startswith('mingw') or "
        "not ((3, 14) <= sys.version_info[:2] <= (3, 15)))";
    /* Every start is written down when asked, so a case can prove that an interpreter
     * outside the release's own folders was never started, not even for the probe. */
    const char *record = getenv("NAKAGAWA_TEST_PYTHON_STUB_RECORD");
    if (record && record[0]) {
        FILE *log = nk_fopen_utf8(record, "ab");
        if (!log) return 96;
        fprintf(log, "%s\n", argv[0]);
        fclose(log);
    }
    /* The probe must run isolated, or a module beside the player would run with it; the app's own
     * Python on Android needs PYTHONHOME, which isolation ignores. */
#if !defined(__ANDROID__)
    if (argc < 2 || strcmp(argv[1], "-I") != 0) return 97;
    argv[1] = argv[0];
    argc--;
    argv++;
#endif
    if (argc != 3 || strcmp(argv[1], "-c") != 0) return 97;
    bool is_315_probe = strcmp(argv[2], probe_315) == 0;
    if (!is_315_probe && strcmp(argv[2], probe_314_or_315) != 0) return 97;
    const char *mode = getenv("NAKAGAWA_TEST_PYTHON_STUB_MODE");
    if (!mode) return 98;
    if (strcmp(mode, "store-stub") == 0) return 9009;
    if (strcmp(mode, "wrong-version") == 0) return 1;
    /* A 3.14 stub fails the 3.15-only probe that the search runs first. */
    if (strcmp(mode, "cpython-314") == 0) return is_315_probe ? 1 : 0;
    if (strcmp(mode, "cpython-315") == 0) return 0;
    /* The versioned-name cases: a stub answers as the CPython its file name names,
     * and any other name (python3, python) is a wrong version. */
    if (strcmp(mode, "by-name") == 0) {
        const char *slash = strrchr(argv[0], '/');
        const char *name = slash ? slash + 1 : argv[0];
        if (strcmp(name, "python3.15") == 0) return 0;
        if (strcmp(name, "python3.14") == 0) return is_315_probe ? 1 : 0;
        return 1;
    }
    if (strcmp(mode, "timeout") == 0) {
        for (;;) {
#if defined(_WIN32) || defined(_WIN64)
            Sleep(1000);
#else
            struct timespec delay = { 1, 0 };
            nanosleep(&delay, NULL);
#endif
        }
    }
    return 99;
}

static void test_clean_exit_without_completion_is_a_failure(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: clean exit without a package event\n");
    assert(s_self_executable && s_self_executable[0]);
    const char *child_argv[] = { s_self_executable, "--child-exit-zero", NULL };

    PackageBuildSession session;
    package_builder_init_session(&session, "TEST80003", "Synthetic Exit Fixture");
    session.is_building = true;
    session.start_time_ms = 0;
    bool spawned = nk_platform_spawn_tool(s_self_executable, child_argv, NULL, NULL,
                                          NULL, &session.process);
    assert(spawned);

    uint64_t deadline = route_now_ms() + CHILD_END_LIMIT_MS;
    while (session.is_building && route_now_ms() < deadline) {
        package_builder_poll(&session, route_now_ms());
        if (session.is_building) route_pause_ms(10);
    }
    assert(!session.is_building);
    assert(session.exit_code == 0);
    assert(!session.is_complete);
    assert(session.is_failed);
    assert(session.current_stage == PACKAGE_BUILD_STAGE_FAILED);
    assert(strstr(session.failure_boundary, "without confirming a package") != NULL);
}

static void test_cli_search_order_and_guidance(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest 6: CLI search order and not-found guidance\n");
    char cands[PACKAGE_BUILDER_CLI_MAX_CANDIDATES][NK_MAX_PATH];

    /* Documented order: override, exe dir, exe parent, release layout. The working
     * directory and its parent are not candidates (audit 2026-11-17). */
    int n = package_builder_cli_candidate_paths("C:/rel/bin", "D:/ovr", cands,
                                                PACKAGE_BUILDER_CLI_MAX_CANDIDATES);
    assert(n == 4);
    assert(strcmp(cands[0], "D:/ovr/tools/nk_cli.py") == 0);
    assert(strcmp(cands[1], "C:/rel/bin/tools/nk_cli.py") == 0);
    assert(strcmp(cands[2], "C:/rel/bin/../tools/nk_cli.py") == 0);
    assert(strcmp(cands[3], "C:/rel/bin/../source/tools/nk_cli.py") == 0);

    /* No override: the executable folder leads. */
    n = package_builder_cli_candidate_paths("C:/rel/bin", NULL, cands,
                                            PACKAGE_BUILDER_CLI_MAX_CANDIDATES);
    assert(n == 3);
    assert(strcmp(cands[0], "C:/rel/bin/tools/nk_cli.py") == 0);

    /* Trailing separators never double up. */
    n = package_builder_cli_candidate_paths("C:/rel/bin/", "D:/ovr/", cands,
                                            PACKAGE_BUILDER_CLI_MAX_CANDIDATES);
    assert(n == 4);
    assert(strcmp(cands[0], "D:/ovr/tools/nk_cli.py") == 0);
    assert(strcmp(cands[1], "C:/rel/bin/tools/nk_cli.py") == 0);

    /* Unknown executable folder and no override: nothing relative to the working
     * directory is searched. */
    n = package_builder_cli_candidate_paths("", "", cands,
                                            PACKAGE_BUILDER_CLI_MAX_CANDIDATES);
    assert(n == 0);

    /* The not-found card names every searched location and every fix. */
    char msg[512];
    package_builder_describe_cli_not_found("C:/rel/bin", msg, sizeof(msg));
    assert(strstr(msg, "C:/rel/bin/tools") != NULL);
    assert(strstr(msg, "C:/rel/bin/../source/tools") != NULL);
    assert(strstr(msg, "NK_INSTALL_ROOT") != NULL);
    assert(strstr(msg, "source checkout") != NULL);

    /* End to end: isolated cwd, no override -> not found; NK_INSTALL_ROOT -> found. */
    char saved_cwd[NK_MAX_PATH];
    char probe_dir[NK_MAX_PATH + 64];
    assert(nk_tb_getcwd(saved_cwd, sizeof(saved_cwd)) != NULL);
    assert(nk_platform_get_path(NK_PATH_CACHE, probe_dir, sizeof(probe_dir)));
    size_t plen = strlen(probe_dir);
    snprintf(probe_dir + plen, sizeof(probe_dir) - plen, "%ccli_probe",
             nk_platform_path_separator());
    assert(nk_platform_mkdir_p(probe_dir));

    /* Copy the prior value out: clearing or resetting invalidates getenv's pointer. */
    char prior_override[1024];
    prior_override[0] = '\0';
    const char *live_override = getenv("NK_INSTALL_ROOT");
    if (live_override && live_override[0]) {
        snprintf(prior_override, sizeof(prior_override), "%s", live_override);
    }
    nk_tb_set_env("NK_INSTALL_ROOT", NULL);
    assert(nk_tb_chdir(probe_dir) == 0);

    char found[NK_MAX_PATH];
    assert(!package_builder_find_cli(probe_dir, found, sizeof(found)));

    /* Audit 2026-11-17: a tools/nk_cli.py planted in the working directory was found
     * (and then run by BUILD PACKAGE) when the install-root candidates were absent.
     * Failing before: find_cli returned the planted cwd/tools/nk_cli.py. */
    {
        char planted_dir[NK_MAX_PATH + 96];
        char planted[NK_MAX_PATH + 128];
        char exe_dir[NK_MAX_PATH + 96];
        snprintf(planted_dir, sizeof(planted_dir), "%s%ctools", probe_dir,
                 nk_platform_path_separator());
        snprintf(exe_dir, sizeof(exe_dir), "%s%cbin%cdeep", probe_dir,
                 nk_platform_path_separator(), nk_platform_path_separator());
        assert(nk_platform_mkdir_p(planted_dir));
        assert(nk_platform_mkdir_p(exe_dir));
        snprintf(planted, sizeof(planted), "%s%cnk_cli.py", planted_dir,
                 nk_platform_path_separator());
        FILE *pf = nk_fopen_utf8(planted, "wb");
        assert(pf != NULL);
        fputs("# planted\n", pf);
        fclose(pf);
        assert(!package_builder_find_cli(exe_dir, found, sizeof(found)));
        assert(!package_builder_find_cli("", found, sizeof(found)));
        assert(!package_builder_find_cli(NULL, found, sizeof(found)));
        assert(found[0] == '\0');
        (void)nk_remove_utf8(planted);
    }

    nk_tb_set_env("NK_INSTALL_ROOT", saved_cwd);
    assert(package_builder_find_cli(probe_dir, found, sizeof(found)));
    assert(strstr(found, "nk_cli.py") != NULL);

    assert(nk_tb_chdir(saved_cwd) == 0);
    if (prior_override[0]) {
        nk_tb_set_env("NK_INSTALL_ROOT", prior_override);
    } else {
        nk_tb_set_env("NK_INSTALL_ROOT", NULL);
    }
}

static void test_toolchain_preflight(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest 7: toolchain preflight\n");
    char tool[32];
    char msg[1024];

    assert(!package_builder_toolchain_missing(true, true, true, false,
                                              tool, sizeof(tool), msg, sizeof(msg)));
    assert(tool[0] == '\0');
    assert(msg[0] == '\0');

    assert(package_builder_toolchain_missing(true, false, true, false,
                                             tool, sizeof(tool), msg, sizeof(msg)));
    assert(strcmp(tool, "gcc") == 0);
    assert(strstr(msg, "BUILD_TOOLCHAIN_MISSING") != NULL);
    assert(strstr(msg, "gcc") != NULL);
    assert(strstr(msg, "PATH") != NULL);
#if defined(_WIN32) || defined(_WIN64)
    assert(strstr(msg, "build tools download prompt") != NULL);
    assert(strstr(msg, "mingw-w64-ucrt-x86_64-gcc") != NULL);
#elif defined(__ANDROID__)
    /* No download exists off Windows (#306), and Android has no system package for a
       compiler (#360): the card says the app ships none and gives no desktop advice. */
    assert(strstr(msg, "build tools download prompt") == NULL);
    assert(strstr(msg, "MSYS2") == NULL);
    assert(strstr(msg, "build-essential") == NULL);
    assert(strstr(msg, "ships no compiler") != NULL);
    assert(strstr(msg, "downloads build tools only on Windows") != NULL);
#else
    /* No download exists off Windows (#306): the card points at the system's
       packages and never at a consent card or an MSYS2 package. */
    assert(strstr(msg, "build tools download prompt") == NULL);
    assert(strstr(msg, "MSYS2") == NULL);
    assert(strstr(msg, "build-essential") != NULL);
    assert(strstr(msg, "downloads build tools only on Windows") != NULL);
#endif

    /* The make the preflight looks for is the one tools/title_codegen_plan.py
       runs by default. */
#if defined(_WIN32) || defined(_WIN64)
    assert(strcmp(package_builder_make_tool_name(), "mingw32-make") == 0);
#else
    assert(strcmp(package_builder_make_tool_name(), "make") == 0);
#endif
    assert(package_builder_toolchain_missing(true, true, false, false,
                                             tool, sizeof(tool), msg, sizeof(msg)));
    assert(strcmp(tool, package_builder_make_tool_name()) == 0);
    assert(strstr(msg, package_builder_make_tool_name()) != NULL);
#if !defined(_WIN32) && !defined(_WIN64)
    assert(strstr(msg, "mingw32-make") == NULL);
#endif

    assert(package_builder_toolchain_missing(false, true, true, false,
                                             tool, sizeof(tool), msg, sizeof(msg)));
    assert(strcmp(tool, "python") == 0);
    assert(strstr(msg, "python") != NULL);
#if !defined(_WIN32) && !defined(_WIN64) && !defined(__ANDROID__)
    /* The card names what was searched, versioned names included (issue #306). */
    assert(strstr(msg, "python3.15, python3.14, python3 or python") != NULL);
#endif

    /* With several absent, the compiler is named first. */
    assert(package_builder_toolchain_missing(true, false, false, false,
                                             tool, sizeof(tool), msg, sizeof(msg)));
    assert(strcmp(tool, "gcc") == 0);

    /* #4057: the usual package install does not work on a Linux system with read-only files, so
       every missing tool gets the container route there, and no other host does. */
    for (int missing = 0; missing < 3; missing++) {
        assert(package_builder_toolchain_missing(missing != 0, missing != 1, missing != 2, true,
                                                 tool, sizeof(tool), msg, sizeof(msg)));
        const bool container = strstr(msg, "distrobox create --name nakagawa") != NULL;
        assert(container == (nk_platform_host_kind() == NK_HOST_LINUX));
        assert(strstr(msg, tool) != NULL);
        if (container) {
            assert(strstr(msg, "Build games on a read-only system") != NULL);
            assert(strstr(msg, "build-essential") == NULL && strstr(msg, "deadsnakes") == NULL);
        }
    }
    assert(!package_builder_toolchain_missing(true, true, true, true,
                                              tool, sizeof(tool), msg, sizeof(msg)));

    /* PATH lookup refuses a name that cannot exist anywhere. */
    char found[NK_MAX_PATH];
    assert(!package_builder_find_tool("nk_no_such_tool_zz9", found, sizeof(found)));

#if !defined(_WIN32) && !defined(_WIN64)
    /* Off Windows the per-user prerequisites folder holds no download, and the
       build child never gets it on PATH, so a tool there must not satisfy the
       preflight: only PATH counts. */
    {
        char root[NK_MAX_PATH];
        char bin[NK_MAX_PATH + 64];
        char planted[NK_MAX_PATH + 96];
        char path_dir[NK_MAX_PATH + 64];
        char *saved_path = getenv("PATH") ? strdup(getenv("PATH")) : NULL;
        int n = snprintf(root, sizeof(root), "%s/toolchain-root", native_test_get_root());
        assert(n > 0 && (size_t)n < sizeof(root));
        snprintf(bin, sizeof(bin), "%s/prerequisites/msys64/ucrt64/bin", root);
        assert(nk_platform_mkdir_p(bin));
        snprintf(planted, sizeof(planted), "%s/nk_planted_tool_zz9", bin);
        FILE *f = fopen(planted, "wb");
        assert(f != NULL);
        assert(fclose(f) == 0);
        snprintf(path_dir, sizeof(path_dir), "%s/empty-path", root);
        assert(nk_platform_mkdir_p(path_dir));
        nk_tb_set_env("PATH", path_dir);
        assert(!package_builder_find_tool_in_root("nk_planted_tool_zz9", root,
                                                  found, sizeof(found)));
        /* The same tool on PATH is found. */
        snprintf(planted, sizeof(planted), "%s/nk_planted_tool_zz9", path_dir);
        f = fopen(planted, "wb");
        assert(f != NULL);
        assert(fclose(f) == 0);
        assert(package_builder_find_tool_in_root("nk_planted_tool_zz9", root,
                                                 found, sizeof(found)));
        assert(strstr(found, "empty-path") != NULL);
        nk_tb_set_env("PATH", saved_path);
        free(saved_path);
    }
#endif
}

/* Create an empty file, and its folders. */
static void toolchain_path_touch(const char *dir, const char *name) {
    char file[NK_MAX_PATH * 2];
    assert(nk_platform_mkdir_p(dir));
    snprintf(file, sizeof(file), "%s%c%s", dir, nk_platform_path_separator(), name);
    FILE *f = fopen(file, "wb");
    assert(f != NULL);
    assert(fclose(f) == 0);
}

/* Spawn the build exactly as BUILD PACKAGE does, with this executable standing in
 * for python, and return the child's log (the child mode is in main). A non-empty
 * prerequisites_root is the verified release bundle the player found. */
static const char *toolchain_child_log(const char *prerequisites_root, const char *data_root,
                                       const char *log_dir) {
    PackageBuildSession session;
    package_builder_init_session(&session, "TEST80010", "Synthetic Toolchain Path Fixture");
    if (prerequisites_root) {
        int n = snprintf(session.prerequisites_root, sizeof(session.prerequisites_root), "%s",
                         prerequisites_root);
        assert(n >= 0 && (size_t)n < sizeof(session.prerequisites_root));
    }
    assert(package_builder_start(&session, s_self_executable, "--print-child-path", data_root,
                                 log_dir) == NK_OK);
    uint64_t deadline = route_now_ms() + CHILD_END_LIMIT_MS;
    while (session.is_building && route_now_ms() < deadline) {
        package_builder_poll(&session, route_now_ms());
        if (session.is_building) route_pause_ms(10);
    }
    assert(!session.is_building);
    FILE *log = fopen(session.log_file_path, "rb");
    assert(log != NULL);
    static char text[40000];
    size_t got = fread(text, 1, sizeof(text) - 1, log);
    fclose(log);
    text[got] = '\0';
    return text;
}

#if defined(_WIN32) || defined(_WIN64)
/* The [build] NOTE line the player shows: the build view reads the session's output
 * lines through package_builder_get_output_line (player_ui_nk.c). Empty when there is
 * no note; otherwise the last note line, copied out before the session goes away. */
static const char *toolchain_child_note(const char *data_root, const char *log_dir) {
    PackageBuildSession session;
    package_builder_init_session(&session, "TEST80010", "Synthetic Toolchain Path Fixture");
    assert(package_builder_start(&session, s_self_executable, "--print-child-path", data_root,
                                 log_dir) == NK_OK);
    uint64_t deadline = route_now_ms() + CHILD_END_LIMIT_MS;
    while (session.is_building && route_now_ms() < deadline) {
        package_builder_poll(&session, route_now_ms());
        if (session.is_building) route_pause_ms(10);
    }
    assert(!session.is_building);
    static char note[PACKAGE_BUILD_LINE_LEN];
    note[0] = '\0';
    for (int i = 0; i < session.output_line_count; i++) {
        const char *line = package_builder_get_output_line(&session, i);
        if (strstr(line, "[build] NOTE:") != NULL) {
            snprintf(note, sizeof(note), "%s", line);
        }
    }
    return note;
}
#endif

/* The value after `marker` on its line of a child log. */
static void toolchain_child_value(const char *text, const char *marker, char *out,
                                  size_t out_size) {
    const char *mark = strstr(text, marker);
    assert(mark != NULL);
    mark += strlen(marker);
    size_t len = strcspn(mark, "\r\n");
    assert(len < out_size);
    memcpy(out, mark, len);
    out[len] = '\0';
}

/* The PATH the build child saw. */
static void toolchain_path_child_path(const char *data_root, const char *log_dir,
                                      char *out, size_t out_size) {
    toolchain_child_value(toolchain_child_log(NULL, data_root, log_dir), "CHILD_PATH=", out,
                          out_size);
}

static void test_build_path_leads_with_ucrt64(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest 7b: a UCRT64 toolchain leads the build child's PATH (#2278)\n");
    const char sep = nk_platform_path_separator();
#if defined(_WIN32) || defined(_WIN64)
    const char list_sep = ';';
#else
    const char list_sep = ':';
#endif
    /* Short enough that every path derived from it fits in NK_MAX_PATH. */
    char root[200];
    int root_len = snprintf(root, sizeof(root), "%s%ctoolchain-path", native_test_get_root(), sep);
    assert(root_len > 0 && (size_t)root_len < sizeof(root));

    /* A stray MinGW with a gcc, and a UCRT64 prefix with gcc and SDL3 headers. */
    char stray_bin[NK_MAX_PATH], prefix[NK_MAX_PATH / 2], ucrt_bin[NK_MAX_PATH];
    char headers[NK_MAX_PATH], bare_prefix[NK_MAX_PATH / 2], bare_bin[NK_MAX_PATH];
    char data_root[NK_MAX_PATH], log_dir[NK_MAX_PATH];
    snprintf(stray_bin, sizeof(stray_bin), "%s%cchoco%cmingw64%cbin", root, sep, sep, sep);
    snprintf(prefix, sizeof(prefix), "%s%cmsys64%cucrt64", root, sep, sep);
    snprintf(ucrt_bin, sizeof(ucrt_bin), "%s%cbin", prefix, sep);
    snprintf(headers, sizeof(headers), "%s%cinclude%cSDL3", prefix, sep, sep);
    snprintf(bare_prefix, sizeof(bare_prefix), "%s%cbare%cucrt64", root, sep, sep);
    snprintf(bare_bin, sizeof(bare_bin), "%s%cbin", bare_prefix, sep);
    snprintf(data_root, sizeof(data_root), "%s%cdata", root, sep);
    snprintf(log_dir, sizeof(log_dir), "%s%clogs", root, sep);
    toolchain_path_touch(stray_bin, "gcc.exe");
    toolchain_path_touch(ucrt_bin, "gcc.exe");
    toolchain_path_touch(headers, "SDL.h");
    toolchain_path_touch(bare_bin, "gcc.exe"); /* a UCRT64-named prefix without SDL3 */
    assert(nk_platform_mkdir_p(data_root));

    char *saved_path = getenv("PATH") ? strdup(getenv("PATH")) : NULL;
    char path_env[NK_MAX_PATH * 4];
    char composed[NK_MAX_PATH * 4];
    char found[NK_MAX_PATH];

    /* Pure resolution: the stray gcc first on PATH, the UCRT64 bin behind it. */
    snprintf(path_env, sizeof(path_env), "%s%c%s", stray_bin, list_sep, ucrt_bin);
    assert(package_builder_resolve_toolchain_bin("", data_root, path_env, NULL, NULL,
                                                 found, sizeof(found)));
    assert(strcmp(found, ucrt_bin) == 0);
    assert(package_builder_compose_build_path(found, path_env, composed, sizeof(composed)));
    assert(strncmp(composed, ucrt_bin, strlen(ucrt_bin)) == 0);
    assert(composed[strlen(ucrt_bin)] == list_sep);

    /* Composing: an empty or missing PATH gives the toolchain bin alone, a missing
       toolchain bin gives nothing, and an overflow gives nothing with out emptied. */
    assert(package_builder_compose_build_path(ucrt_bin, NULL, composed, sizeof(composed)));
    assert(strcmp(composed, ucrt_bin) == 0);
    assert(package_builder_compose_build_path(ucrt_bin, "", composed, sizeof(composed)));
    assert(strcmp(composed, ucrt_bin) == 0);
    assert(!package_builder_compose_build_path(NULL, path_env, composed, sizeof(composed)));
    assert(composed[0] == '\0');
    assert(!package_builder_compose_build_path("", path_env, composed, sizeof(composed)));
    assert(composed[0] == '\0');
    {
        char small[8];
        memset(small, 'x', sizeof(small));
        small[sizeof(small) - 1] = '\0';
        assert(!package_builder_compose_build_path(ucrt_bin, path_env, small, sizeof(small)));
        assert(small[0] == '\0');
        /* The bin alone also needs room for its terminator. */
        assert(!package_builder_compose_build_path(ucrt_bin, NULL, composed, strlen(ucrt_bin)));
        assert(composed[0] == '\0');
        assert(package_builder_compose_build_path(ucrt_bin, NULL, composed, strlen(ucrt_bin) + 1));
    }

    /* The same toolchain named by MSYS_PATH (a prefix or its bin) or the default
       prefix, while PATH holds only the stray gcc. */
    assert(package_builder_resolve_toolchain_bin("", data_root, stray_bin, prefix, NULL,
                                                 found, sizeof(found)));
    assert(strcmp(found, ucrt_bin) == 0);
    assert(package_builder_resolve_toolchain_bin("", data_root, stray_bin, ucrt_bin, NULL,
                                                 found, sizeof(found)));
    assert(strcmp(found, ucrt_bin) == 0);
    assert(package_builder_resolve_toolchain_bin("", data_root, stray_bin, NULL, prefix,
                                                 found, sizeof(found)));
    assert(strcmp(found, ucrt_bin) == 0);

    /* No complete toolchain: nothing is chosen, so PATH stays as it was and the
       sdl3-check failure stays the named one. A gcc without SDL3 headers, a stray
       MinGW alone, and an empty hint all resolve to nothing. */
    assert(!package_builder_resolve_toolchain_bin("", data_root, stray_bin, bare_prefix,
                                                  NULL, found, sizeof(found)));
    assert(found[0] == '\0');
    snprintf(path_env, sizeof(path_env), "%s%c%s", stray_bin, list_sep, bare_bin);
    assert(!package_builder_resolve_toolchain_bin("", data_root, path_env, "", NULL,
                                                  found, sizeof(found)));

    /* A release bundle decides alone: it wins over a system install, and a bundle
       without its gcc is never swapped for another toolchain. */
    char bundle[NK_MAX_PATH / 2], bundle_bin[NK_MAX_PATH];
    snprintf(bundle, sizeof(bundle), "%s%cbundle", root, sep);
    snprintf(bundle_bin, sizeof(bundle_bin), "%s%cmsys64%cucrt64%cbin", bundle, sep, sep, sep);
    assert(!package_builder_resolve_toolchain_bin(bundle, data_root, stray_bin, prefix, NULL,
                                                  found, sizeof(found)));
    toolchain_path_touch(bundle_bin, "gcc.exe");
    assert(package_builder_resolve_toolchain_bin(bundle, data_root, stray_bin, prefix, NULL,
                                                 found, sizeof(found)));
    assert(strcmp(found, bundle_bin) == 0);

    /* The child process itself: a stray gcc first, the UCRT64 bin behind it. */
    char child_path[NK_MAX_PATH * 4];
    snprintf(path_env, sizeof(path_env), "%s%c%s", stray_bin, list_sep, ucrt_bin);
    nk_tb_set_env("PATH", path_env);
    toolchain_path_child_path(data_root, log_dir, child_path, sizeof(child_path));
    assert(strncmp(child_path, ucrt_bin, strlen(ucrt_bin)) == 0);
    assert(child_path[strlen(ucrt_bin)] == list_sep);
    assert(strstr(child_path, stray_bin) != NULL);

    /* An incomplete UCRT64 prefix on PATH never leads, and PATH is never trimmed.
       A host with a real MSYS2 UCRT64 at the default prefix may still put that
       one in front, so the exact PATH is only asserted when the host has none. */
    snprintf(path_env, sizeof(path_env), "%s%c%s", stray_bin, list_sep, bare_bin);
    nk_tb_set_env("PATH", path_env);
    toolchain_path_child_path(data_root, log_dir, child_path, sizeof(child_path));
    assert(strncmp(child_path, bare_bin, strlen(bare_bin)) != 0);
    size_t child_len = strlen(child_path), env_len = strlen(path_env);
    assert(child_len >= env_len && strcmp(child_path + child_len - env_len, path_env) == 0);
    {
        char host_bin[NK_MAX_PATH];
        const char *host_prefix = NULL;
#if defined(_WIN32) || defined(_WIN64)
        host_prefix = "C:/msys64/ucrt64";
#endif
        bool host_has_ucrt64 = package_builder_resolve_toolchain_bin(
            "", data_root, path_env, getenv("MSYS_PATH"), host_prefix, host_bin,
            sizeof(host_bin));
        if (!host_has_ucrt64) assert(strcmp(child_path, path_env) == 0);
        else assert(strncmp(child_path, host_bin, strlen(host_bin)) == 0);
    }

    nk_tb_set_env("PATH", saved_path);
    free(saved_path);
}

#if defined(_WIN32) || defined(_WIN64)
/* #5558: a PATH folder with a letter outside plain English, as the account of someone called José
 * puts there, stopped every build: PATH was read in the code page, and the spawn refused it.
 * The child starts, gets the whole PATH, and a tool in such a folder is found. (Where the system's
 * code page is UTF-8 this passed before as well.) */
static void test_build_path_keeps_non_english_folders(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: PATH folders outside plain English reach the build "
           "(#5558)\n");
    char root[200];
    char prefix[NK_MAX_PATH / 2], ucrt_bin[NK_MAX_PATH], headers[NK_MAX_PATH];
    char named[NK_MAX_PATH], data_root[NK_MAX_PATH], log_dir[NK_MAX_PATH];
    char path_env[NK_MAX_PATH * 3], expected[NK_MAX_PATH * 4], child_path[NK_MAX_PATH * 4];
    char found[NK_MAX_PATH];
    int n = snprintf(root, sizeof(root), "%s\\letters-path", native_test_get_root());
    assert(n > 0 && (size_t)n < sizeof(root));
    snprintf(prefix, sizeof(prefix), "%s\\msys64\\ucrt64", root);
    snprintf(ucrt_bin, sizeof(ucrt_bin), "%s\\bin", prefix);
    snprintf(headers, sizeof(headers), "%s\\include\\SDL3", prefix);
    static const char account[] = "Jos\xc3\xa9 \xe4\xb8\xad\xe5\xb7\x9d";
    snprintf(named, sizeof(named), "%s\\%s\\WindowsApps", root, account);
    snprintf(data_root, sizeof(data_root), "%s\\data", root);
    snprintf(log_dir, sizeof(log_dir), "%s\\logs", root);
    toolchain_path_touch(ucrt_bin, "gcc.exe");
    toolchain_path_touch(headers, "SDL.h");
    assert(nk_platform_mkdir_p(data_root));
    assert(nk_platform_mkdir_p(named));
    {
        char tool[NK_MAX_PATH + 32];
        snprintf(tool, sizeof(tool), "%s\\nk_letters_tool.exe", named);
        FILE *f = nk_fopen_utf8(tool, "wb");
        assert(f != NULL && fclose(f) == 0);
    }

    const wchar_t *before = _wgetenv(L"PATH");
    wchar_t *saved = before ? _wcsdup(before) : NULL;
    wchar_t wide[NK_MAX_PATH * 3];
    snprintf(path_env, sizeof(path_env), "%s;%s", named, ucrt_bin);
    assert(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path_env, -1, wide,
                               (int)(sizeof(wide) / sizeof(wide[0]))) > 0);
    assert(_wputenv_s(L"PATH", wide) == 0);

    toolchain_path_child_path(data_root, log_dir, child_path, sizeof(child_path));
    snprintf(expected, sizeof(expected), "%s;%s", ucrt_bin, path_env);
    assert(strcmp(child_path, expected) == 0);
    assert(package_builder_find_tool("nk_letters_tool", found, sizeof(found)));
    assert(strncmp(found, named, strlen(named)) == 0);

    assert(_wputenv_s(L"PATH", saved ? saved : L"") == 0);
    free(saved);
}
#endif

/* Check both the compiler selection and SDK in the same spawned child. A NULL
 * pin means the developer's environment must pass through unchanged. */
static void check_build_vulkan(const char *bundle, const char *data_root, const char *log_dir,
                               const char *bin, const char *pin, const char *sdk) {
    const char *inherited = sdk ? sdk : "(unset)";
    nk_tb_set_env("VULKAN_SDK", sdk);
    nk_tb_set_env("VK_SDK_PATH", sdk);
    const char *log = toolchain_child_log(bundle, data_root, log_dir);
    char value[NK_MAX_PATH * 4];
    toolchain_child_value(log, "CHILD_PATH=", value, sizeof(value));
    assert(strncmp(value, bin, strlen(bin)) == 0);
    assert(value[strlen(bin)] == nk_platform_path_list_separator());
    toolchain_child_value(log, "CHILD_VULKAN_SDK=", value, sizeof(value));
    printf("[PACKAGE_BUILDER_VULKAN] child VULKAN_SDK=%s\n", value);
    assert(strcmp(value, pin ? pin : inherited) == 0);
    toolchain_child_value(log, "CHILD_VK_SDK_PATH=", value, sizeof(value));
    assert(strcmp(value, pin ? "(unset)" : inherited) == 0);
    assert(sdk ? getenv("VULKAN_SDK") && strcmp(getenv("VULKAN_SDK"), sdk) == 0
               : getenv("VULKAN_SDK") == NULL);
    assert(sdk ? getenv("VK_SDK_PATH") && strcmp(getenv("VK_SDK_PATH"), sdk) == 0
               : getenv("VK_SDK_PATH") == NULL);
}

static void test_build_vulkan_selection(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest 7c: Vulkan follows the selected build tools "
           "(#4199, #4205)\n");
    const char sep = nk_platform_path_separator();
    char root[200];
    int root_len = snprintf(root, sizeof(root), "%s%cvulkan-pin", native_test_get_root(), sep);
    assert(root_len > 0 && (size_t)root_len < sizeof(root));

    /* The release bundle (prereqs/ beside bin/) with its UCRT64 toolchain, and an
       installed Vulkan SDK the way the LunarG installer leaves one: a versioned folder
       named by VULKAN_SDK and VK_SDK_PATH. */
    char bundle[NK_MAX_PATH / 2], bundle_prefix[NK_MAX_PATH], bundle_bin[NK_MAX_PATH + 8];
    char sdk[NK_MAX_PATH / 2], sdk_include[NK_MAX_PATH], sdk_lib[NK_MAX_PATH];
    char data_root[NK_MAX_PATH / 2], log_dir[NK_MAX_PATH];
    snprintf(bundle, sizeof(bundle), "%s%cprereqs", root, sep);
    snprintf(bundle_prefix, sizeof(bundle_prefix), "%s%cmsys64%cucrt64", bundle, sep, sep);
    snprintf(bundle_bin, sizeof(bundle_bin), "%s%cbin", bundle_prefix, sep);
    snprintf(sdk, sizeof(sdk), "%s%cVulkanSDK%c1.4.999.0", root, sep, sep);
    snprintf(sdk_include, sizeof(sdk_include), "%s%cInclude%cvulkan", sdk, sep, sep);
    snprintf(sdk_lib, sizeof(sdk_lib), "%s%cLib", sdk, sep);
    snprintf(data_root, sizeof(data_root), "%s%cdata", root, sep);
    snprintf(log_dir, sizeof(log_dir), "%s%clogs", root, sep);
    toolchain_path_touch(bundle_bin, "gcc.exe");
    toolchain_path_touch(sdk_include, "vulkan.h");
    toolchain_path_touch(sdk_lib, "vulkan-1.lib");
    assert(nk_platform_mkdir_p(data_root));

    char *saved_vulkan = copy_env_value("VULKAN_SDK");
    char *saved_vk_path = copy_env_value("VK_SDK_PATH");
    char *saved_path = copy_env_value("PATH");
    char dev_bin[NK_MAX_PATH], dev_headers[NK_MAX_PATH];
    snprintf(dev_bin, sizeof(dev_bin), "%s%cdev%cucrt64%cbin", root, sep, sep, sep);
    snprintf(dev_headers, sizeof(dev_headers), "%s%cdev%cucrt64%cinclude%cSDL3",
             root, sep, sep, sep, sep);
    toolchain_path_touch(dev_bin, "gcc.exe");
    toolchain_path_touch(dev_headers, "SDL.h");
    nk_tb_set_env("PATH", dev_bin);

    /* With no download, or one missing gcc, a checkout still uses the developer's SDK. */
    char prefix[NK_MAX_PATH], bin[NK_MAX_PATH + 8];
    snprintf(prefix, sizeof(prefix), "%s%cprerequisites%cmsys64%cucrt64", data_root, sep, sep, sep);
    snprintf(bin, sizeof(bin), "%s%cbin", prefix, sep);
    check_build_vulkan(NULL, data_root, log_dir, dev_bin, NULL, sdk);
    toolchain_path_touch(bin, "mingw32-make.exe");
    check_build_vulkan(NULL, data_root, log_dir, dev_bin, NULL, sdk);
    check_build_vulkan(NULL, data_root, log_dir, dev_bin, NULL, NULL);

    /* The bundle still wins over the download. Only Windows pins the download. */
    toolchain_path_touch(bin, "gcc.exe");
    check_build_vulkan(bundle, data_root, log_dir, bundle_bin, bundle_prefix, sdk);
    check_build_vulkan(bundle, data_root, log_dir, bundle_bin, bundle_prefix, NULL);
#if defined(_WIN32) || defined(_WIN64)
    const char *pin = prefix;
#else
    const char *pin = NULL;
#endif
    check_build_vulkan(NULL, data_root, log_dir, bin, pin, sdk);
    check_build_vulkan(NULL, data_root, log_dir, bin, pin, NULL);
#if defined(_WIN32) || defined(_WIN64)
    /* #4205: a download path with the PATH separator cannot be one PATH entry.
       It is not selected; the developer's gcc and both inherited SDK variables stay. */
    char semi_data_root[NK_MAX_PATH / 2], semi_prefix[NK_MAX_PATH], semi_bin[NK_MAX_PATH + 8];
    snprintf(semi_data_root, sizeof(semi_data_root), "%s%csemi;colon%cdata", root, sep, sep);
    snprintf(semi_prefix, sizeof(semi_prefix), "%s%cprerequisites%cmsys64%cucrt64",
             semi_data_root, sep, sep, sep);
    snprintf(semi_bin, sizeof(semi_bin), "%s%cbin", semi_prefix, sep);
    toolchain_path_touch(semi_bin, "gcc.exe");
    assert(nk_platform_mkdir_p(semi_data_root));
    check_build_vulkan(NULL, semi_data_root, log_dir, dev_bin, NULL, sdk);
    check_build_vulkan(NULL, semi_data_root, log_dir, dev_bin, NULL, NULL);
    /* #4205: the fallback note the build view shows (the session's output lines, read
       through package_builder_get_output_line as player_ui_nk.c does). It names the
       cause and says how to make the downloaded tools usable again. */
    const char *note = toolchain_child_note(semi_data_root, log_dir);
    assert(strstr(note, "[build] NOTE: the data folder's path contains ';'") != NULL);
    assert(strstr(note, "using the developer's tools") != NULL);
    assert(strstr(note, "To use the download again, move the data folder to a path "
                        "without ';' (or use portable mode), then build again.") != NULL);
#endif
    assert(strcmp(getenv("PATH"), dev_bin) == 0);
    restore_env_value("PATH", saved_path);
    free(saved_path);

    restore_env_value("VULKAN_SDK", saved_vulkan);
    restore_env_value("VK_SDK_PATH", saved_vk_path);
    free(saved_vulkan);
    free(saved_vk_path);
    assert(native_test_remove_tree(root));
}

static void test_pinned_prerequisite_manifest(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest 8: pinned prerequisite manifest metadata\n");
    char cli_path[NK_MAX_PATH];
    char error[256];
    PackagePrerequisiteList list;
    assert(package_builder_find_cli(".", cli_path, sizeof(cli_path)));
    assert(package_builder_load_prerequisites(cli_path, &list, error, sizeof(error)));
    assert(list.count == 35);
    uint64_t artifact_bytes = 0;
    for (size_t i = 0; i < list.count; i++) {
        artifact_bytes += list.items[i].size_bytes;
    }
    assert(list.total_bytes == artifact_bytes);
    assert(strcmp(list.items[0].id, "cpython-embed-amd64") == 0);
    assert(strcmp(list.items[0].host, "www.python.org") == 0);
    assert(strcmp(list.items[0].version, "3.15.3") == 0);
    assert(strcmp(list.items[0].license, "PSF-2.0") == 0);
    assert(strcmp(list.items[0].sha256,
                  "7a81e95e5d28752c0a22b3eb6511738ce22749c78d58785bcd41678477b1be50") == 0);
}

typedef struct {
    const unsigned char *body;
    size_t body_size;
    size_t delivered_size;
    size_t offset;
    const char *final_url;
    uint64_t content_length;
    int close_count;
} FakeDownload;

static bool fake_download_open(void *context, const char *url,
                               const char *allowed_hosts,
                               PackageHttpResponse *response) {
    FakeDownload *fake = (FakeDownload *)context;
    (void)url;
    (void)allowed_hosts;
    response->final_url = fake->final_url;
    response->has_content_length = true;
    response->content_length = fake->content_length;
    response->context = fake;
    response->read = NULL;
    response->close = NULL;
    return true;
}

static bool fake_download_read(void *context, unsigned char *buffer,
                               size_t capacity, size_t *bytes_read) {
    FakeDownload *fake = (FakeDownload *)context;
    size_t remaining = fake->delivered_size - fake->offset;
    size_t count = remaining < capacity ? remaining : capacity;
    if (count) memcpy(buffer, fake->body + fake->offset, count);
    fake->offset += count;
    *bytes_read = count;
    return true;
}

static void fake_download_close(void *context) {
    FakeDownload *fake = (FakeDownload *)context;
    fake->close_count++;
}

static bool fake_download_transport(void *context, const char *url,
                                    const char *allowed_hosts,
                                    PackageHttpResponse *response) {
    bool ok = fake_download_open(context, url, allowed_hosts, response);
    response->read = fake_download_read;
    response->close = fake_download_close;
    return ok;
}

#if defined(__linux__) && defined(__GLIBC__)
/* This program's own mkdir, in place of the C library's: a test can have a folder (every
   folder when s_mkdir_refused is NULL) fail the way a full disk does. */
static int s_mkdir_errno = 0;
static const char *s_mkdir_refused = NULL;
int mkdir(const char *path, mode_t mode) {
    if (s_mkdir_errno != 0 && (!s_mkdir_refused || strcmp(path, s_mkdir_refused) == 0)) {
        errno = s_mkdir_errno;
        return -1;
    }
    return mkdirat(AT_FDCWD, path, mode);
}
#define NK_TB_HAS_MKDIR_FAULT 1
#endif

/* The three things a build tools card may say about storage (#5411), each only when the system
   reported it. */
#if defined(__linux__)
static void assert_says_disk_full(const char *code, const char *message, const char *action) {
    char expected[512];
    snprintf(expected, sizeof(expected),
             "The disk is full, so Nakagawa couldn't %s. Free some disk space, then try again.",
             action);
    assert(strcmp(code, "DISK_FULL") == 0);
    assert(strcmp(message, expected) == 0);
}
#endif

static void assert_says_path_too_long(const char *code, const char *message) {
    assert(strcmp(code, "PATH_TOO_LONG") == 0);
    assert(strcmp(message, "The path to Nakagawa's data folder is too long for the build tools. "
                           "Use a shorter data folder location, then try again.") == 0);
}

/* `reason` is the system's own text, or NULL where it differs between systems. */
static void assert_says_not_written(const char *code, const char *expected_code,
                                    const char *message, const char *action,
                                    const char *reason) {
    char prefix[256];
    static const char advice[] =
        ". Check that Nakagawa can write to its data folder, then try again.";
    snprintf(prefix, sizeof(prefix), "Nakagawa couldn't %s: %s", action, reason ? reason : "");
    assert(strcmp(code, expected_code) == 0);
    assert(strncmp(message, prefix, strlen(prefix)) == 0);
    assert(strlen(message) > strlen(prefix) + (reason ? 0u : sizeof(advice)));
    assert(strcmp(message + strlen(message) - (sizeof(advice) - 1u), advice) == 0);
    assert(!strstr(message, "..") && !strstr(message, "disk space") && !strstr(message, "full"));
}

static void storage_download(const PackagePrerequisite *item, const unsigned char *body,
                             const char *destination, char *code, size_t code_size,
                             char *message, size_t message_size) {
    FakeDownload fake = { body, (size_t)item->size_bytes, (size_t)item->size_bytes, 0, item->url,
                          item->size_bytes, 0 };
    code[0] = '\0';
    message[0] = '\0';
    assert(!package_builder_download_verified(item, destination, fake_download_transport, &fake,
                                              NULL, NULL, code, code_size, message,
                                              message_size));
}

/* #5411: a download that could not be saved says the disk is full, or the path too long, only
 * when the system reported that. Failing before: a .part file that could not be opened, written
 * or flushed was DISK_FULL whatever the cause, a move into place that failed asked for free
 * disk space, and a path too long for its buffer had no sentence. */
static void test_download_storage_failure_names_its_cause(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: a download that cannot be saved names its cause\n");
    static const char action[] = "save the downloaded tools";
    static const unsigned char hello[] = "hello";
    char sep = nk_platform_path_separator();
    char root[NK_MAX_PATH], dest[NK_MAX_PATH], partial[NK_MAX_PATH + 8], inside[NK_MAX_PATH + 32];
    char code[64], message[512];
    int n = snprintf(root, sizeof(root), "%s%cstorage-cause-5411", native_test_get_root(), sep);
    assert(n > 0 && (size_t)n < sizeof(root));
    assert(nk_platform_mkdir_p(root));
    n = snprintf(dest, sizeof(dest), "%s%ctool.zip", root, sep);
    assert(n > 0 && (size_t)n < sizeof(dest));
    snprintf(partial, sizeof(partial), "%s.part", dest);

    PackagePrerequisite item;
    memset(&item, 0, sizeof(item));
    snprintf(item.id, sizeof(item.id), "synthetic-test");
    snprintf(item.name, sizeof(item.name), "Synthetic test payload");
    snprintf(item.url, sizeof(item.url), "https://www.python.org/test.zip");
    snprintf(item.host, sizeof(item.host), "www.python.org");
    snprintf(item.allowed_hosts, sizeof(item.allowed_hosts), "www.python.org");
    snprintf(item.sha256, sizeof(item.sha256),
             "2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824");
    item.size_bytes = sizeof(hello) - 1;

    /* A folder stands where the .part file belongs: it cannot be opened. */
    assert(nk_platform_mkdir_p(partial));
    storage_download(&item, hello, dest, code, sizeof(code), message, sizeof(message));
#if defined(_WIN32) || defined(_WIN64)
    assert_says_not_written(code, "DISK_WRITE_FAILED", message, action, NULL);
#else
    assert_says_not_written(code, "DISK_WRITE_FAILED", message, action, strerror(EISDIR));
#endif
    assert(nk_platform_remove_empty_dir(partial));

    /* A folder that holds a file stands where the finished download belongs: the move fails. */
    assert(nk_platform_mkdir_p(dest));
    snprintf(inside, sizeof(inside), "%s%ckeep.txt", dest, sep);
    FILE *file = nk_fopen_utf8(inside, "wb");
    assert(file != NULL);
    assert(fclose(file) == 0);
    storage_download(&item, hello, dest, code, sizeof(code), message, sizeof(message));
    assert_says_not_written(code, "DESTINATION_WRITE_FAILED", message, action, NULL);
    assert(nk_platform_file_exists(inside));
    assert(nk_remove_utf8(inside) == 0);
    assert(nk_platform_remove_empty_dir(dest));

    /* No room for ".part" in the path's buffer. */
    {
        char long_dest[NK_MAX_PATH];
        memset(long_dest, 'x', sizeof(long_dest) - 1u);
        long_dest[sizeof(long_dest) - 1u] = '\0';
        storage_download(&item, hello, long_dest, code, sizeof(code), message, sizeof(message));
        assert_says_path_too_long(code, message);
    }

#if !defined(_WIN32) && !defined(_WIN64)
    {
        /* The path fits, but the system refuses a name this long. */
        char long_name[NK_MAX_PATH];
        char name[300];
        memset(name, 'x', sizeof(name) - 1u);
        name[sizeof(name) - 1u] = '\0';
        n = snprintf(long_name, sizeof(long_name), "/tmp/%s", name);
        assert(n > 0 && (size_t)n < sizeof(long_name));
        storage_download(&item, hello, long_name, code, sizeof(code), message, sizeof(message));
        assert_says_path_too_long(code, message);
    }
    {
        /* A file size limit stops the write part way: not a full disk. Five bytes wait in the
           stream until the flush; the large body is refused by the write itself. */
        static unsigned char large[256u * 1024u];
        PackagePrerequisite big = item;
        struct rlimit saved, small;
        void (*saved_handler)(int) = signal(SIGXFSZ, SIG_IGN);
        big.size_bytes = sizeof(large);
        assert(getrlimit(RLIMIT_FSIZE, &saved) == 0);
        small = saved;
        small.rlim_cur = 1;
        assert(fflush(NULL) == 0);
        assert(setrlimit(RLIMIT_FSIZE, &small) == 0);
        char big_code[64], big_message[512];
        storage_download(&item, hello, dest, code, sizeof(code), message, sizeof(message));
        storage_download(&big, large, dest, big_code, sizeof(big_code), big_message,
                         sizeof(big_message));
        assert(setrlimit(RLIMIT_FSIZE, &saved) == 0);
        (void)signal(SIGXFSZ, saved_handler);
        assert_says_not_written(code, "DISK_WRITE_FAILED", message, action, strerror(EFBIG));
        assert_says_not_written(big_code, "DISK_WRITE_FAILED", big_message, action,
                                strerror(EFBIG));
#if defined(__linux__)
        /* /dev/full answers every write as a full disk does. */
        if (access("/dev/full", W_OK) == 0) {
            assert(symlink("/dev/full", partial) == 0);
            storage_download(&item, hello, dest, code, sizeof(code), message, sizeof(message));
            assert_says_disk_full(code, message, action);
            assert(symlink("/dev/full", partial) == 0);
            storage_download(&big, large, dest, code, sizeof(code), message, sizeof(message));
            assert_says_disk_full(code, message, action);
        } else {
            printf("[PACKAGE_BUILDER_TEST] SKIP: no /dev/full for the full-disk writes\n");
        }
#endif
    }
#endif
    assert(!nk_platform_file_exists(partial));
    assert(!nk_platform_file_exists(dest));
    assert(native_test_remove_tree(root));
}

/* #5411: the same for the folder the build tools go in. Failing before: every one of these was
 * DISK_FULL with "Free some disk space". */
static void test_build_tools_folder_failure_names_its_cause(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: a build tools folder that cannot be made names its cause\n");
    static const char action[] = "make a folder for the build tools";
    char sep = nk_platform_path_separator();
    char cli[NK_MAX_PATH], root[NK_MAX_PATH], blocker[NK_MAX_PATH + 16];
    PackageBuildSession session;
    assert(package_builder_find_cli(".", cli, sizeof(cli)));
    int n = snprintf(root, sizeof(root), "%s%cfolder-cause-5411", native_test_get_root(), sep);
    assert(n > 0 && (size_t)n < sizeof(root));
    assert(nk_platform_mkdir_p(root));
    snprintf(blocker, sizeof(blocker), "%s%cprerequisites", root, sep);
    FILE *file = nk_fopen_utf8(blocker, "wb");
    assert(file != NULL);
    assert(fclose(file) == 0);
    package_builder_init_session(&session, "TEST80012", "Folder Cause Fixture");

    /* A file stands where the folder belongs. */
    assert(package_builder_start_prerequisite_fetch(&session, "missing-python", cli, root, "",
                                                    false) == NK_ERROR_IO);
#if defined(_WIN32) || defined(_WIN64)
    assert_says_not_written(session.failure_code, "DISK_WRITE_FAILED", session.failure_boundary,
                            action, NULL);
#else
    assert_says_not_written(session.failure_code, "DISK_WRITE_FAILED", session.failure_boundary,
                            action, strerror(EEXIST));
#endif
    /* A file stands where one of its parents belongs: the reason is that parent's. */
    assert(package_builder_start_prerequisite_fetch(&session, "missing-python", cli, blocker, "",
                                                    false) == NK_ERROR_IO);
#if defined(_WIN32) || defined(_WIN64)
    assert_says_not_written(session.failure_code, "DISK_WRITE_FAILED", session.failure_boundary,
                            action, NULL);
#else
    assert_says_not_written(session.failure_code, "DISK_WRITE_FAILED", session.failure_boundary,
                            action, strerror(ENOTDIR));
#endif
#if defined(_WIN32) || defined(_WIN64)
    {
        /* The extended form of the same path starts with a prefix that is no folder, as a
           network path does. The reason is still the file in the way. */
        char absolute[NK_MAX_PATH], below[NK_MAX_PATH + 32], extended[NK_MAX_PATH + 40];
        assert(nk_platform_absolute_path(blocker, absolute, sizeof(absolute)));
        snprintf(below, sizeof(below), "%s\\below", absolute);
        snprintf(extended, sizeof(extended), "\\\\?\\%s", below);
        assert(!nk_platform_mkdir_p(below));
        int plain_error = nk_platform_last_os_error();
        assert(!nk_platform_mkdir_p(extended));
        assert(plain_error != 0 && nk_platform_last_os_error() == plain_error);
    }
#endif
    assert(nk_remove_utf8(blocker) == 0);

    /* The folder's path does not fit its buffer. */
    {
        char long_root[NK_MAX_PATH];
        memset(long_root, 'x', sizeof(long_root) - 1u);
        long_root[sizeof(long_root) - 1u] = '\0';
        assert(package_builder_start_prerequisite_fetch(&session, "missing-python", cli,
                                                        long_root, "", false) == NK_ERROR_IO);
        assert_says_path_too_long(session.failure_code, session.failure_boundary);
    }
#if !defined(_WIN32) && !defined(_WIN64)
    {
        /* The path fits, but the system refuses a name this long. */
        char long_root[NK_MAX_PATH];
        memset(long_root, 'x', sizeof(long_root));
        memcpy(long_root, "/tmp/", 5u);
        long_root[305] = '\0';
        assert(package_builder_start_prerequisite_fetch(&session, "missing-python", cli,
                                                        long_root, "", false) == NK_ERROR_IO);
        assert_says_path_too_long(session.failure_code, session.failure_boundary);
    }
#endif
#if defined(NK_TB_HAS_MKDIR_FAULT)
    s_mkdir_errno = ENOSPC;
    NkResult full = package_builder_start_prerequisite_fetch(&session, "missing-python", cli,
                                                             root, "", false);
    s_mkdir_errno = EACCES;
    PackageBuildSession refused = session;
    NkResult denied = package_builder_start_prerequisite_fetch(&refused, "missing-python", cli,
                                                               root, "", false);
    /* Only the highest of three missing folders is refused; the two below it then fail because
       it is missing. The card gives the refusal, not that. */
    char refused_parent[NK_MAX_PATH + 16], deep_root[NK_MAX_PATH + 32];
    snprintf(refused_parent, sizeof(refused_parent), "%s%crefused", root, sep);
    snprintf(deep_root, sizeof(deep_root), "%s%cbelow", refused_parent, sep);
    s_mkdir_refused = refused_parent;
    PackageBuildSession deep = session;
    NkResult deep_denied = package_builder_start_prerequisite_fetch(&deep, "missing-python", cli,
                                                                    deep_root, "", false);
    s_mkdir_refused = NULL;
    s_mkdir_errno = 0;
    assert(full == NK_ERROR_IO && denied == NK_ERROR_IO && deep_denied == NK_ERROR_IO);
    assert_says_not_written(deep.failure_code, "DISK_WRITE_FAILED", deep.failure_boundary,
                            action, strerror(EACCES));
    assert_says_disk_full(session.failure_code, session.failure_boundary, action);
    assert_says_not_written(refused.failure_code, "DISK_WRITE_FAILED", refused.failure_boundary,
                            action, strerror(EACCES));
#endif
    assert(native_test_remove_tree(root));
}

#if defined(_WIN32) || defined(_WIN64)
static void assert_download_failure(PackagePrerequisite *item,
                                   FakeDownload *fake, const char *destination,
                                   const char *expected_code) {
    char code[64];
    char message[256];
    fake->offset = 0;
    fake->close_count = 0;
    assert(!package_builder_download_verified(item, destination,
            fake_download_transport, fake, NULL, NULL,
            code, sizeof(code), message, sizeof(message)));
    assert(strcmp(code, expected_code) == 0);
    assert(message[0] != '\0');
    assert(fake->close_count == 1);
    assert(!nk_platform_file_exists(destination));
    char partial[NK_MAX_PATH];
    snprintf(partial, sizeof(partial), "%s.part", destination);
    assert(!nk_platform_file_exists(partial));
}

static void test_native_download_verification(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest 9: native download verification failures\n");
    static const unsigned char body[] = "hello";
    char root[NK_MAX_PATH];
    char dir[NK_MAX_PATH];
    char dest[NK_MAX_PATH];
    assert(nk_platform_get_path(NK_PATH_CACHE, root, sizeof(root)));
    int n = snprintf(dir, sizeof(dir), "%s%cnative-bootstrap-%lu", root,
                     nk_platform_path_separator(), (unsigned long)time(NULL));
    assert(n > 0 && (size_t)n < sizeof(dir));
    assert(nk_platform_mkdir_p(dir));
    n = snprintf(dest, sizeof(dest), "%s%cverified.zip", dir,
                 nk_platform_path_separator());
    assert(n > 0 && (size_t)n < sizeof(dest));

    PackagePrerequisite item;
    memset(&item, 0, sizeof(item));
    snprintf(item.id, sizeof(item.id), "synthetic-test");
    snprintf(item.name, sizeof(item.name), "Synthetic test payload");
    snprintf(item.url, sizeof(item.url), "https://www.python.org/test.zip");
    snprintf(item.host, sizeof(item.host), "www.python.org");
    snprintf(item.allowed_hosts, sizeof(item.allowed_hosts), "www.python.org");
    snprintf(item.sha256, sizeof(item.sha256),
             "%064d", 0);
    item.size_bytes = sizeof(body) - 1;

    FakeDownload fake = {
        body, sizeof(body) - 1, sizeof(body) - 1, 0,
        "https://www.python.org/test.zip", sizeof(body) - 1, 0
    };
    assert_download_failure(&item, &fake, dest, "HASH_MISMATCH");

    snprintf(item.sha256, sizeof(item.sha256),
             "2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824");
    item.size_bytes++;
    assert_download_failure(&item, &fake, dest, "SIZE_MISMATCH");
    item.size_bytes--;

    fake.final_url = "https://foreign.example/test.zip";
    assert_download_failure(&item, &fake, dest, "REDIRECT_REJECTED");
    fake.final_url = "https://www.python.org/test.zip";

    fake.delivered_size = 3;
    assert_download_failure(&item, &fake, dest, "TRUNCATED_BODY");
    fake.delivered_size = sizeof(body) - 1;

    char code[64];
    char message[256];
    fake.offset = 0;
    fake.close_count = 0;
    assert(package_builder_download_verified(&item, dest, fake_download_transport,
            &fake, NULL, NULL, code, sizeof(code), message, sizeof(message)));
    assert(fake.close_count == 1);
    FILE *saved = fopen(dest, "rb");
    assert(saved);
    unsigned char actual[sizeof(body)] = { 0 };
    assert(fread(actual, 1, sizeof(body) - 1, saved) == sizeof(body) - 1);
    fclose(saved);
    assert(memcmp(actual, body, sizeof(body) - 1) == 0);
    remove(dest);
    assert(_rmdir(dir) == 0);
}
#endif

static void test_remove_downloaded_tools_preserves_other_app_data(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest 10: downloaded-tool removal boundary\n");
    char data_root[NK_MAX_PATH];
    char prerequisites_root[NK_MAX_PATH];
    char nested_tool_dir[NK_MAX_PATH];
    char tool_marker[NK_MAX_PATH];
    char retained_file[NK_MAX_PATH];
    char sep = nk_platform_path_separator();
    int n = snprintf(data_root, sizeof(data_root), "%s%cdata_root_removal_test", native_test_get_root(), sep);
    assert(n > 0 && (size_t)n < sizeof(data_root));
    assert(nk_platform_mkdir_p(data_root));

    n = snprintf(prerequisites_root, sizeof(prerequisites_root),
                 "%s%cprerequisites", data_root, sep);
    assert(n > 0 && (size_t)n < sizeof(prerequisites_root));
    n = snprintf(nested_tool_dir, sizeof(nested_tool_dir),
                 "%s%csynthetic-tool", prerequisites_root, sep);
    assert(n > 0 && (size_t)n < sizeof(nested_tool_dir));
    n = snprintf(tool_marker, sizeof(tool_marker), "%s%cmarker.txt",
                 nested_tool_dir, sep);
    assert(n > 0 && (size_t)n < sizeof(tool_marker));
    n = snprintf(retained_file, sizeof(retained_file), "%s%ckeep.txt",
                 data_root, sep);
    assert(n > 0 && (size_t)n < sizeof(retained_file));
    assert(nk_platform_mkdir_p(nested_tool_dir));

    FILE *file = fopen(tool_marker, "wb");
    assert(file != NULL);
    assert(fputs("synthetic downloaded tool marker", file) >= 0);
    assert(fclose(file) == 0);
    file = fopen(retained_file, "wb");
    assert(file != NULL);
    assert(fputs("synthetic save and library data", file) >= 0);
    assert(fclose(file) == 0);

    char error_code[64];
    char error_message[256];
    assert(package_builder_remove_downloaded_tools(
        data_root, error_code, sizeof(error_code),
        error_message, sizeof(error_message), NULL, 0));
    assert(error_code[0] == '\0');
    assert(error_message[0] == '\0');
    assert(!nk_platform_dir_exists(prerequisites_root));
    assert(nk_platform_file_exists(retained_file));
    /* #4798: removing again finds no download folder. That is no failure, and the code says
       nothing was there to remove, so the player does not report tools removed. */
    assert(package_builder_remove_downloaded_tools(
        data_root, error_code, sizeof(error_code),
        error_message, sizeof(error_message), NULL, 0));
    assert(strcmp(error_code, "TOOLS_NOT_DOWNLOADED") == 0);
    assert(error_message[0] == '\0');
    assert(nk_platform_file_exists(retained_file));
    assert(nk_remove_utf8(retained_file) == 0);
    assert(native_test_remove_tree(data_root));
}

static void test_clear_shared_library_cache_keeps_other_caches(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest 11: shared library cache clear boundary\n");
    char data_root[NK_MAX_PATH];
    char library_object[NK_MAX_PATH];
    char object_dir[NK_MAX_PATH];
    char kept_object[NK_MAX_PATH];
    char library_dir[NK_MAX_PATH];
    char error_code[64];
    char error_message[256];
    char sep = nk_platform_path_separator();
    int n = snprintf(data_root, sizeof(data_root), "%s%cdata_root_library_cache_test",
                     native_test_get_root(), sep);
    assert(n > 0 && (size_t)n < sizeof(data_root));
    n = snprintf(library_dir, sizeof(library_dir), "%s%ccache%cshared-libraries%cab",
                 data_root, sep, sep, sep);
    assert(n > 0 && (size_t)n < sizeof(library_dir));
    n = snprintf(library_object, sizeof(library_object), "%s%cab00.o", library_dir, sep);
    assert(n > 0 && (size_t)n < sizeof(library_object));
    n = snprintf(object_dir, sizeof(object_dir), "%s%ccache%cobjects%ccd", data_root, sep, sep, sep);
    assert(n > 0 && (size_t)n < sizeof(object_dir));
    n = snprintf(kept_object, sizeof(kept_object), "%s%ccd00.o", object_dir, sep);
    assert(n > 0 && (size_t)n < sizeof(kept_object));
    assert(nk_platform_mkdir_p(library_dir));
    assert(nk_platform_mkdir_p(object_dir));
    const char *const objects[2] = { library_object, kept_object };
    for (int i = 0; i < 2; i++) {
        FILE *file = fopen(objects[i], "wb");
        assert(file != NULL);
        assert(fputs("synthetic object", file) >= 0);
        assert(fclose(file) == 0);
    }

    assert(package_builder_clear_shared_library_cache(
        data_root, error_code, sizeof(error_code), error_message, sizeof(error_message)));
    assert(error_code[0] == '\0' && error_message[0] == '\0');
    assert(!nk_platform_file_exists(library_object));
    assert(nk_platform_file_exists(kept_object));
    /* Clearing again finds nothing to remove and still succeeds. */
    assert(package_builder_clear_shared_library_cache(
        data_root, error_code, sizeof(error_code), error_message, sizeof(error_message)));
    assert(!package_builder_clear_shared_library_cache(
        "", error_code, sizeof(error_code), error_message, sizeof(error_message)));
    assert(strcmp(error_code, "DATA_DIR_UNAVAILABLE") == 0);
    assert(native_test_remove_tree(data_root));
}

/* ---- Bundled prerequisite tree (#1285) ---------------------------------- */

#if defined(_WIN32) || defined(_WIN64)
#define BUNDLE_TEST_EXE ".exe"
#else
#define BUNDLE_TEST_EXE ""
#endif

/* Synthetic pins. The player compares them with the record and never hashes
   bundled file contents, so the inventory's digest column is a placeholder. */
static const char kBundlePythonSha[] =
    "1111111111111111111111111111111111111111111111111111111111111111";
static const char kBundleGccSha[] =
    "2222222222222222222222222222222222222222222222222222222222222222";
static const char kBundleOtherSha[] =
    "3333333333333333333333333333333333333333333333333333333333333333";
static const char *const kBundleFiles[] = {
    "python/python" BUNDLE_TEST_EXE,
    "msys64/ucrt64/bin/gcc" BUNDLE_TEST_EXE,
    "msys64/ucrt64/bin/mingw32-make" BUNDLE_TEST_EXE,
    "notices/mingw-w64-ucrt-x86_64-gcc/COPYING",
    /* The Vulkan headers and loader import library a title compiles and links
       against (#4199): the last two entries, which bundle_fixture_create_without
       can leave out of the tree and its inventory. */
    "msys64/ucrt64/include/vulkan/vulkan.h",
    "msys64/ucrt64/lib/libvulkan-1.dll.a",
};
#define BUNDLE_TEST_VULKAN_HEADER 4
#define BUNDLE_TEST_VULKAN_IMPORT_LIB 5

typedef struct {
    char root[NATIVE_TEST_PATH_MAX];
    char install_root[NATIVE_TEST_PATH_MAX];
    char cli_path[NATIVE_TEST_PATH_MAX];
    char prereqs[NATIVE_TEST_PATH_MAX];
    int64_t file_count;
    int64_t unpacked_bytes;
} BundleFixture;

typedef struct {
    const char *python_version;
    const char *gcc_sha256;
    int64_t file_count_delta;
    bool extra_record;
    bool drop_gcc_record;
    bool no_bundle_section;
} BundleRecordOptions;

static void bundle_test_path(char *out, size_t out_size, const char *base, const char *relative) {
    int n = snprintf(out, out_size, "%s%c%s", base, nk_platform_path_separator(), relative);
    assert(n > 0 && (size_t)n < out_size);
    for (char *p = out + strlen(base); *p; p++) {
        if (*p == '/') *p = nk_platform_path_separator();
    }
}

static FILE *bundle_test_open(const char *base, const char *relative, const char *mode) {
    char path[NATIVE_TEST_PATH_MAX];
    char parent[NATIVE_TEST_PATH_MAX];
    bundle_test_path(path, sizeof(path), base, relative);
    snprintf(parent, sizeof(parent), "%s", path);
    char *slash = strrchr(parent, nk_platform_path_separator());
    assert(slash != NULL);
    *slash = '\0';
    assert(nk_platform_mkdir_p(parent));
    FILE *file = nk_fopen_utf8(path, mode);
    assert(file != NULL);
    return file;
}

static void bundle_test_write(const char *base, const char *relative, const char *text) {
    FILE *file = bundle_test_open(base, relative, "wb");
    assert(fputs(text, file) >= 0);
    assert(fclose(file) == 0);
}

static void bundle_write_record(const BundleFixture *fx, const BundleRecordOptions *options) {
    FILE *record = bundle_test_open(fx->prereqs, "installed.json", "wb");
    fprintf(record, "{\"schema_version\": 1,\n");
    if (!options->no_bundle_section) {
        fprintf(record, " \"bundle\": {\"schema_version\": 1, \"inventory\": \"bundle-inventory.txt\", "
                        "\"file_count\": %lld, \"unpacked_bytes\": %lld},\n",
                (long long)(fx->file_count + options->file_count_delta),
                (long long)fx->unpacked_bytes);
    }
    fprintf(record, " \"installed\": {\n  \"cpython-embed-amd64\": {\"version\": \"%s\", "
                    "\"size_bytes\": 100, \"sha256\": \"%s\", \"license\": \"PSF-2.0\", "
                    "\"notices\": []}",
            options->python_version ? options->python_version : "3.15.1", kBundlePythonSha);
    if (!options->drop_gcc_record) {
        fprintf(record, ",\n  \"mingw-w64-ucrt-x86_64-gcc\": {\"version\": \"16.2.0-6\", "
                        "\"size_bytes\": 200, \"sha256\": \"%s\", \"license\": \"GPL-3.0-or-later\", "
                        "\"notices\": [\"notices/mingw-w64-ucrt-x86_64-gcc/COPYING\"], "
                        "\"package\": {\"name\": \"mingw-w64-ucrt-x86_64-gcc\", "
                        "\"version\": \"16.2.0-6\", \"dlls\": {}}}",
                options->gcc_sha256 ? options->gcc_sha256 : kBundleGccSha);
    }
    if (options->extra_record) {
        fprintf(record, ",\n  \"unpinned-extra\": {\"version\": \"1\", \"size_bytes\": 1, "
                        "\"sha256\": \"%s\", \"license\": \"MIT\", \"notices\": []}",
                kBundleOtherSha);
    }
    fprintf(record, "\n }\n}\n");
    assert(fclose(record) == 0);
}

/* <root>/<tag>/{bin, source/tools/nk_cli.py, source/assets/prereq_manifest.json,
   prereqs/...}: the release layout with a two-artifact pinned set. `omitted` names
   one kBundleFiles entry (or -1 for none) that is neither written nor listed in the
   inventory: a consistent bundle that simply lacks the file. */
static void bundle_fixture_create_without(BundleFixture *fx, const char *tag, int omitted) {
    memset(fx, 0, sizeof(*fx));
    char sep = nk_platform_path_separator();
    int n = snprintf(fx->root, sizeof(fx->root), "%s%c%s", native_test_get_root(), sep, tag);
    assert(n > 0 && (size_t)n < sizeof(fx->root));
    if (nk_platform_dir_exists(fx->root)) assert(native_test_remove_tree(fx->root));
    bundle_test_path(fx->install_root, sizeof(fx->install_root), fx->root, "bin");
    assert(nk_platform_mkdir_p(fx->install_root));
    bundle_test_path(fx->cli_path, sizeof(fx->cli_path), fx->root, "source/tools/nk_cli.py");
    bundle_test_write(fx->root, "source/tools/nk_cli.py", "# synthetic CLI\n");
    bundle_test_write(fx->root, "source/assets/prereq_manifest.json",
        "{\"schema_version\": 1, \"total_download_bytes\": 300, \"artifacts\": [\n"
        " {\"id\": \"cpython-embed-amd64\", \"name\": \"Synthetic CPython\", \"version\": \"3.15.1\",\n"
        "  \"url\": \"https://www.python.org/ftp/synthetic.zip\", \"allowed_hosts\": [\"www.python.org\"],\n"
        "  \"filename\": \"synthetic.zip\", \"size_bytes\": 100,\n"
        "  \"sha256\": \"1111111111111111111111111111111111111111111111111111111111111111\",\n"
        "  \"license\": \"PSF-2.0\", \"status\": \"ready\"},\n"
        " {\"id\": \"mingw-w64-ucrt-x86_64-gcc\", \"name\": \"Synthetic GCC\", \"version\": \"16.2.0-6\",\n"
        "  \"url\": \"https://repo.msys2.org/synthetic.pkg.tar.zst\", \"allowed_hosts\": [\"repo.msys2.org\"],\n"
        "  \"filename\": \"synthetic.pkg.tar.zst\", \"size_bytes\": 200,\n"
        "  \"sha256\": \"2222222222222222222222222222222222222222222222222222222222222222\",\n"
        "  \"license\": \"GPL-3.0-or-later\", \"status\": \"ready\"}\n"
        "]}\n");
    bundle_test_path(fx->prereqs, sizeof(fx->prereqs), fx->root, "prereqs");
    char python_path[NATIVE_TEST_PATH_MAX];
    bundle_test_path(python_path, sizeof(python_path), fx->prereqs, kBundleFiles[0]);
    fclose(bundle_test_open(fx->prereqs, kBundleFiles[0], "wb"));
    copy_self_executable(python_path);
    bundle_test_write(fx->prereqs, kBundleFiles[1], "synthetic gcc\n");
    bundle_test_write(fx->prereqs, kBundleFiles[2], "synthetic make\n");
    bundle_test_write(fx->prereqs, kBundleFiles[3], "synthetic licence text\n");
    if (omitted != BUNDLE_TEST_VULKAN_HEADER) {
        bundle_test_write(fx->prereqs, kBundleFiles[BUNDLE_TEST_VULKAN_HEADER],
                          "/* synthetic vulkan.h */\n");
    }
    if (omitted != BUNDLE_TEST_VULKAN_IMPORT_LIB) {
        bundle_test_write(fx->prereqs, kBundleFiles[BUNDLE_TEST_VULKAN_IMPORT_LIB],
                          "synthetic import library\n");
    }
    FILE *inventory = bundle_test_open(fx->prereqs, "bundle-inventory.txt", "wb");
    for (size_t i = 0; i < sizeof(kBundleFiles) / sizeof(kBundleFiles[0]); i++) {
        if ((int)i == omitted) continue;
        char path[NATIVE_TEST_PATH_MAX];
        bundle_test_path(path, sizeof(path), fx->prereqs, kBundleFiles[i]);
        int64_t size = nk_platform_get_file_size(path);
        assert(size > 0);
        fprintf(inventory, "%s %lld %s\n", kBundleOtherSha, (long long)size, kBundleFiles[i]);
        fx->file_count++;
        fx->unpacked_bytes += size;
    }
    assert(fclose(inventory) == 0);
    BundleRecordOptions defaults = { 0 };
    bundle_write_record(fx, &defaults);
}

static void bundle_fixture_create(BundleFixture *fx, const char *tag) {
    bundle_fixture_create_without(fx, tag, -1);
}

static void assert_bundle_refused(const BundleFixture *fx, const char *case_name,
                                  const char *expected_detail) {
    PackageBundledTools tools;
    PackageBundleStatus status = package_builder_resolve_bundled_tools(fx->install_root,
                                                                       fx->cli_path, &tools);
    printf("[PACKAGE_BUILDER_BUNDLE] case=%s status=%d error=%s\n", case_name, (int)status, tools.error);
    fflush(stdout);
    assert(status == PACKAGE_BUNDLE_INVALID);
    assert(strncmp(tools.error, "PREREQUISITE_BUNDLE_INVALID: ", 29) == 0);
    assert(strstr(tools.error, expected_detail) != NULL);
    assert(strstr(tools.error, "Extract the release zip again") != NULL);
    assert(tools.python_path[0] == '\0' && tools.gcc_path[0] == '\0' && tools.make_path[0] == '\0');
}

static void test_bundled_prerequisites(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest 12: bundled prerequisite tree\n");
    char *saved_path = copy_env_value("PATH");
    char *saved_python = copy_env_value("PYTHON");
    char *saved_isolation = copy_env_value("NAKAGAWA_PLAYER_UI_TEST_NO_HOST_PYTHON");
    char *saved_mode = copy_env_value("NAKAGAWA_TEST_PYTHON_STUB_MODE");
    /* No host tool can stand in: PATH is empty and PYTHON unset. */
    native_test_set_env("PATH", "");
    native_test_set_env("PYTHON", NULL);
    native_test_set_env("NAKAGAWA_PLAYER_UI_TEST_NO_HOST_PYTHON", "1");
    native_test_set_env("NAKAGAWA_TEST_PYTHON_STUB_MODE", "cpython-315");

    BundleFixture fx;
    bundle_fixture_create(&fx, "bundle-release");
    PackageBundledTools tools;
    char expected[NK_MAX_PATH];
    char relative[NK_MAX_PATH];

    /* The bundle sits beside bin/: <install root>/../prereqs. */
    char root[NK_MAX_PATH];
    assert(package_builder_bundled_prerequisites_root(fx.install_root, root, sizeof(root)));
    assert(nk_platform_absolute_path(fx.prereqs, expected, sizeof(expected)));
    assert(strcmp(root, expected) == 0);

#if defined(__ANDROID__)
    {
        /* Android runs only the app's own tools (its native library folder), so a
           release zip's prereqs/ tree never applies there, complete or not. The
           record check itself is the same on every host. */
        assert(package_builder_resolve_bundled_tools(fx.install_root, fx.cli_path, &tools) ==
               PACKAGE_BUNDLE_ABSENT);
        assert(tools.root[0] == '\0' && tools.error[0] == '\0' && tools.python_path[0] == '\0');
        PackagePrerequisiteList pinned_android;
        char android_error[256];
        assert(package_builder_load_prerequisites(fx.cli_path, &pinned_android, android_error,
                                                  sizeof(android_error)));
        assert(package_builder_check_bundled_prerequisites(expected, &pinned_android, android_error,
                                                           sizeof(android_error)) ==
               PACKAGE_BUNDLE_VALID);
        printf("[PACKAGE_BUILDER_BUNDLE] Android: the release prereqs/ tree is not used; "
               "its record still checks\n");
        goto restore;
    }
#endif

    /* No prereqs/ folder: the per-user download flow stays in charge. */
    char other_install[NATIVE_TEST_PATH_MAX];
    bundle_test_path(other_install, sizeof(other_install), fx.root, "source/tools");
    assert(package_builder_resolve_bundled_tools(other_install, fx.cli_path, &tools) ==
           PACKAGE_BUNDLE_ABSENT);
    assert(tools.root[0] == '\0' && tools.error[0] == '\0' && tools.python_path[0] == '\0');

    /* A complete bundle resolves all three tools inside it, with no download. */
    assert(package_builder_resolve_bundled_tools(fx.install_root, fx.cli_path, &tools) ==
           PACKAGE_BUNDLE_VALID);
    assert(tools.error[0] == '\0');
    assert(strcmp(tools.root, expected) == 0);
    bundle_test_path(relative, sizeof(relative), fx.prereqs, kBundleFiles[0]);
    assert(nk_platform_absolute_path(relative, expected, sizeof(expected)));
    assert(strcmp(tools.python_path, expected) == 0);
    bundle_test_path(relative, sizeof(relative), fx.prereqs, kBundleFiles[1]);
    assert(nk_platform_absolute_path(relative, expected, sizeof(expected)));
    assert(strcmp(tools.gcc_path, expected) == 0);
    bundle_test_path(relative, sizeof(relative), fx.prereqs, kBundleFiles[2]);
    assert(nk_platform_absolute_path(relative, expected, sizeof(expected)));
    assert(strcmp(tools.make_path, expected) == 0);
    char app_data[NK_MAX_PATH];
    char app_prereqs[NK_MAX_PATH];
    assert(nk_platform_get_app_data_dir(app_data, sizeof(app_data)));
    bundle_test_path(app_prereqs, sizeof(app_prereqs), app_data, "prerequisites");
    assert(!nk_platform_dir_exists(app_prereqs));

    /* The About screen lists the bundle's records and notices. */
    PackagePrerequisiteList pinned;
    char error[256];
    assert(package_builder_load_prerequisites(fx.cli_path, &pinned, error, sizeof(error)));
    assert(package_builder_check_bundled_prerequisites(tools.root, &pinned, error, sizeof(error)) ==
           PACKAGE_BUNDLE_VALID);
    package_builder_mark_prerequisites_installed_at(&pinned, tools.root);
    assert(pinned.items[0].installed && pinned.items[1].installed);
    assert(strcmp(pinned.items[1].notice_path, "notices/mingw-w64-ucrt-x86_64-gcc/COPYING") == 0);

    /* Tampered or incomplete bundles are refused by name, never repaired. */
    BundleRecordOptions options = { 0 };
    options.gcc_sha256 = kBundleOtherSha;
    bundle_write_record(&fx, &options);
    assert_bundle_refused(&fx, "record-sha256", "differs from the pinned manifest: mingw-w64-ucrt-x86_64-gcc");
    memset(&options, 0, sizeof(options));
    options.python_version = "3.15.0";
    bundle_write_record(&fx, &options);
    assert_bundle_refused(&fx, "record-version", "differs from the pinned manifest: cpython-embed-amd64");
    memset(&options, 0, sizeof(options));
    options.drop_gcc_record = true;
    bundle_write_record(&fx, &options);
    assert_bundle_refused(&fx, "record-missing", "exactly the pinned artifacts");
    memset(&options, 0, sizeof(options));
    options.extra_record = true;
    bundle_write_record(&fx, &options);
    assert_bundle_refused(&fx, "record-extra", "exactly the pinned artifacts");
    memset(&options, 0, sizeof(options));
    options.no_bundle_section = true;
    bundle_write_record(&fx, &options);
    assert_bundle_refused(&fx, "record-not-a-bundle", "not a schema 1 bundle record");
    memset(&options, 0, sizeof(options));
    options.file_count_delta = 1;
    bundle_write_record(&fx, &options);
    assert_bundle_refused(&fx, "inventory-count", "does not match its record");

    bundle_fixture_create(&fx, "bundle-release");
    bundle_test_path(relative, sizeof(relative), fx.prereqs, "installed.json");
    assert(nk_remove_utf8(relative) == 0);
    assert_bundle_refused(&fx, "record-absent", "bundle record is missing");

    bundle_fixture_create(&fx, "bundle-release");
    bundle_test_path(relative, sizeof(relative), fx.prereqs, kBundleFiles[1]);
    assert(nk_remove_utf8(relative) == 0);
    assert_bundle_refused(&fx, "file-missing", "missing: msys64/ucrt64/bin/gcc");

    bundle_fixture_create(&fx, "bundle-release");
    FILE *grown = bundle_test_open(fx.prereqs, kBundleFiles[3], "ab");
    assert(fputs("x", grown) >= 0);
    assert(fclose(grown) == 0);
    assert_bundle_refused(&fx, "file-size", "wrong size: notices/mingw-w64-ucrt-x86_64-gcc/COPYING");

    bundle_fixture_create(&fx, "bundle-release");
    FILE *inventory = bundle_test_open(fx.prereqs, "bundle-inventory.txt", "ab");
    fprintf(inventory, "%s 15 msys64/../../outside.txt\n", kBundleOtherSha);
    assert(fclose(inventory) == 0);
    assert_bundle_refused(&fx, "inventory-escape", "malformed: line 7");

    bundle_fixture_create(&fx, "bundle-release");
    native_test_set_env("NAKAGAWA_TEST_PYTHON_STUB_MODE", "wrong-version");
    assert_bundle_refused(&fx, "python-probe", "CPython 3.15 is missing or did not run");
    native_test_set_env("NAKAGAWA_TEST_PYTHON_STUB_MODE", "cpython-315");

    /* A bundle whose record and inventory agree but that carries no Vulkan headers or
       loader import library is refused by name (#4199): the title build compiles and
       links only against the bundle's, so the build never starts without them. */
    bundle_fixture_create_without(&fx, "bundle-release", BUNDLE_TEST_VULKAN_HEADER);
    assert_bundle_refused(&fx, "vulkan-header",
                          "the bundled Vulkan headers are missing: msys64/ucrt64/include/vulkan/vulkan.h");
    bundle_fixture_create_without(&fx, "bundle-release", BUNDLE_TEST_VULKAN_IMPORT_LIB);
    assert_bundle_refused(&fx, "vulkan-import-library",
                          "the bundled Vulkan loader import library is missing: "
                          "msys64/ucrt64/lib/libvulkan-1.dll.a");

#if defined(__ANDROID__)
restore:
#endif
    assert(native_test_remove_tree(fx.root));
    restore_env_value("PATH", saved_path);
    restore_env_value("PYTHON", saved_python);
    restore_env_value("NAKAGAWA_PLAYER_UI_TEST_NO_HOST_PYTHON", saved_isolation);
    restore_env_value("NAKAGAWA_TEST_PYTHON_STUB_MODE", saved_mode);
    free(saved_path);
    free(saved_python);
    free(saved_isolation);
    free(saved_mode);
}

/* ---- The packed tools of the Windows ZIP (#4266) ------------------------- */

enum { PACKED_SOURCE = 0, PACKED_TOOLS, PACKED_OUTSIDE, PACKED_BIN_ASSET };
#define PACKED_GENERATED 300  /* more than two rounds of files put on the disk */

typedef struct {
    char path[64];
    char text[64];
    int place;
} PackedFile;

typedef struct {
    char package[NATIVE_TEST_PATH_MAX];
    char install_root[NATIVE_TEST_PATH_MAX];
    char whole[NATIVE_TEST_PATH_MAX];   /* what the two folders unpack to */
    char data[NATIVE_TEST_PATH_MAX];
    char folder[NATIVE_TEST_PATH_MAX];  /* <data>/tools/<name> */
    PackedFile files[PACKED_GENERATED + 16];
    size_t count;
    char *list;
} PackedFixture;

static int packed_compare(const void *left, const void *right) {
    return strcmp(((const PackedFile *)left)->path, ((const PackedFile *)right)->path);
}

static void packed_sha256(const void *data, size_t size, char out[65]) {
    NkSha256 hash;
    uint8_t digest[32];
    nk_sha256_init(&hash);
    nk_sha256_update(&hash, (const uint8_t *)data, size);
    nk_sha256_finish(&hash, digest);
    for (size_t i = 0; i < sizeof(digest); i++) snprintf(out + i * 2u, 3u, "%02x", digest[i]);
}

static PackedFile *packed_file(PackedFixture *fx, const char *path) {
    for (size_t i = 0; i < fx->count; i++) {
        if (strcmp(fx->files[i].path, path) == 0) return &fx->files[i];
    }
    assert(!"the made-up package holds this file");
    abort();
}

static void packed_folder(const PackedFixture *fx, const char *suffix, char *out, size_t size) {
    int n = snprintf(out, size, "%s%s", fx->folder, suffix);
    assert(n > 0 && (size_t)n < size);
}

static void packed_write_list(PackedFixture *fx, const char *text) {
    char digest[65];
    char tools[NATIVE_TEST_PATH_MAX];
    bundle_test_write(fx->package, "prereqs/unpack-list.txt", text);
    packed_sha256(text, strlen(text), digest);
    digest[12] = '\0';
    bundle_test_path(tools, sizeof(tools), fx->data, "tools");
    bundle_test_path(fx->folder, sizeof(fx->folder), tools, digest);
}

static void packed_write_archive(const PackedFixture *fx, int place, const PackedFile *extra) {
    static const char *const names[] = {"source.zip", "prereqs/build-tools.zip"};
    char path[NATIVE_TEST_PATH_MAX];
    NkZipWriter *writer = NULL;
    bundle_test_path(path, sizeof(path), fx->package, names[place]);
    assert(nk_zip_writer_open(&writer, path, 0x0021u, 0u, NULL) == NK_ZIP_OK);
    for (size_t i = 0; i < fx->count; i++) {
        const PackedFile *file = &fx->files[i];
        if (file->place != place) continue;
        assert(nk_zip_writer_add_bytes(writer, file->path, file->text, strlen(file->text), NULL) == NK_ZIP_OK);
    }
    if (extra) {
        assert(nk_zip_writer_add_bytes(writer, extra->path, extra->text, strlen(extra->text), NULL) == NK_ZIP_OK);
    }
    assert(nk_zip_writer_finish(writer, NULL) == NK_ZIP_OK);
}

/* A small release ZIP as unpacked by the reader: <root>/<tag>/{bin,source,prereqs}, with the
   files of `release`, and a data folder of its own unless `data` names one. */
static void packed_create(PackedFixture *fx, const char *tag, const char *release, const char *data) {
    static const PackedFile base[] = {
        {"prereqs/installed.json", "{}\n", PACKED_OUTSIDE},
        {"prereqs/notices/gcc/COPYING", "a licence\n", PACKED_OUTSIDE},
        {"prereqs/python/empty.txt", "", PACKED_TOOLS},
        {"prereqs/python/python.exe", "synthetic python", PACKED_TOOLS},
        {"source/assets/enhancements/a.json", "{}\n", PACKED_OUTSIDE},
        {"source/assets/music/m.ogg", "synthetic music", PACKED_BIN_ASSET},
        {"source/docs/SETUP.md", "# Setup\n", PACKED_OUTSIDE},
        {"source/src/rt.c", "int beside_the_folder;\n", PACKED_SOURCE},
        {"source/src/rt/a.c", "int a;\n", PACKED_SOURCE},
        {"source/tools/nk_cli.py", "# synthetic CLI\n", PACKED_SOURCE},
    };
    char digest[65];
    memset(fx, 0, sizeof(*fx));
    bundle_test_path(fx->package, sizeof(fx->package), native_test_get_root(), tag);
    if (nk_platform_dir_exists(fx->package)) assert(native_test_remove_tree(fx->package));
    bundle_test_path(fx->install_root, sizeof(fx->install_root), fx->package, "bin");
    bundle_test_path(fx->whole, sizeof(fx->whole), fx->package, "whole");
    bundle_test_path(fx->data, sizeof(fx->data), fx->package, "bin/data");
    if (data) snprintf(fx->data, sizeof(fx->data), "%s", data);
    assert(nk_platform_mkdir_p(fx->install_root) && nk_platform_mkdir_p(fx->data));
    memcpy(fx->files, base, sizeof(base));
    fx->count = sizeof(base) / sizeof(base[0]);
    for (int i = 0; i < PACKED_GENERATED; i++) {
        PackedFile *file = &fx->files[fx->count++];
        snprintf(file->path, sizeof(file->path), "source/src/gen/f%03d.c", i);
        snprintf(file->text, sizeof(file->text), "int f%03d_%s;\n", i, release);
        file->place = PACKED_SOURCE;
    }
    qsort(fx->files, fx->count, sizeof(fx->files[0]), packed_compare);
    fx->list = (char *)malloc(fx->count * 160u + 300u);
    assert(fx->list != NULL);
    size_t at = (size_t)sprintf(fx->list, "nakagawa-unpack-list 1 %064d %064d %064d %064d\n", 1, 2, 3, 4);
    for (size_t i = 0; i < fx->count; i++) {
        const PackedFile *file = &fx->files[i];
        packed_sha256(file->text, strlen(file->text), digest);
        at += (size_t)sprintf(fx->list + at, "%s %u %s\n", digest, (unsigned)strlen(file->text), file->path);
        bundle_test_write(fx->whole, file->path, file->text);
        if (file->place == PACKED_OUTSIDE) bundle_test_write(fx->package, file->path, file->text);
        if (file->place == PACKED_BIN_ASSET) {
            char path[80];
            snprintf(path, sizeof(path), "bin/%s", file->path + strlen("source/"));
            bundle_test_write(fx->package, path, file->text);
        }
    }
    packed_write_list(fx, fx->list);
    packed_write_archive(fx, PACKED_SOURCE, NULL);
    packed_write_archive(fx, PACKED_TOOLS, NULL);
}

/* What the test does between two files. */
typedef struct {
    PackedFixture *fx;
    int calls;
    int stop_at;             /* false at this call; 0: never */
    const char *must_exist;  /* the folder of the release before */
    const char *full_from;   /* Linux: the disk is full from this file on */
    NkFileLock *held;        /* another window's lock, let go at the third call */
    const char *finished;    /* the folder that window puts in place just before */
    uint64_t last_done;
    uint64_t total;
    bool scanner;            /* packed_scan looks at each call */
#if defined(_WIN32) || defined(_WIN64)
    HANDLE taken[PACKED_GENERATED + 16];  /* by the fixture's files */
#else
    bool taken[PACKED_GENERATED + 16];
#endif
} PackedWatch;

/* A virus scanner on a file that was just written: it takes each one as soon as it can, and no
   one opens it again. Windows: a handle that shares only reading, which a file still open for
   writing refuses. Elsewhere there is no such handle, so a folder takes the file's name, which
   no open gets past, root's neither. After the last file all must be there to take, and each
   gets its name back before the folder is moved. */
static void packed_scan(PackedWatch *watch) {
    const PackedFixture *fx = watch->fx;
    const bool last = watch->calls > (int)fx->count;
    char part[NATIVE_TEST_PATH_MAX];
    packed_folder(fx, ".part", part, sizeof(part));
    for (size_t i = 0; i < fx->count; i++) {
        char path[NATIVE_TEST_PATH_MAX];
        bundle_test_path(path, sizeof(path), part, fx->files[i].path);
#if defined(_WIN32) || defined(_WIN64)
        if (!watch->taken[i]) {
            HANDLE taken = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
            if (taken != INVALID_HANDLE_VALUE) watch->taken[i] = taken;
        }
        if (last) assert(watch->taken[i] && CloseHandle(watch->taken[i]));
#else
        char aside[NATIVE_TEST_PATH_MAX];
        int n = snprintf(aside, sizeof(aside), "%s.taken", path);
        assert(n > 0 && (size_t)n < sizeof(aside));
        if (!watch->taken[i] && nk_rename_utf8(path, aside) == 0) {
            assert(nk_platform_mkdir_p(path));
            watch->taken[i] = true;
        }
        if (last) assert(watch->taken[i] && nk_platform_remove_empty_dir(path) && nk_rename_utf8(aside, path) == 0);
#endif
    }
}

static bool packed_progress(void *context, uint64_t done, uint64_t total) {
    PackedWatch *watch = (PackedWatch *)context;
    watch->calls++;
    assert(done >= watch->last_done && done <= total);
    watch->last_done = done;
    watch->total = total;
    /* The folder has no name before every file in it is checked and on the disk. */
    if (!watch->finished) assert(nk_platform_path_missing(watch->fx->folder));
    if (watch->must_exist) assert(nk_platform_dir_exists(watch->must_exist));
    if (watch->held && watch->calls == 3) {
        if (watch->finished) assert(nk_rename_utf8(watch->finished, watch->fx->folder) == 0);
        nk_platform_file_lock_release(watch->held);
    }
#if defined(__linux__)
    if (watch->full_from) {
        char part[NATIVE_TEST_PATH_MAX];
        char path[NATIVE_TEST_PATH_MAX];
        packed_folder(watch->fx, ".part", part, sizeof(part));
        bundle_test_path(path, sizeof(path), part, watch->full_from);
        if (nk_platform_path_missing(path)) assert(symlink("/dev/full", path) == 0);
    }
#endif
    if (watch->scanner) packed_scan(watch);
    return watch->stop_at == 0 || watch->calls < watch->stop_at;
}

static PackageUnpackResult packed_unpack(PackedFixture *fx, PackedWatch *watch, char code[48],
                                         char message[512]) {
    watch->fx = fx;
    PackageUnpackResult result = package_builder_unpack_tools(
        fx->install_root, fx->data, packed_progress, watch, code, 48u, message, 512u);
    printf("[PACKAGE_BUILDER_UNPACK] result=%d calls=%d code=%s message=%s\n", (int)result,
           watch->calls, code, message);
    fflush(stdout);
    return result;
}

static PackageUnpackState packed_state(const PackedFixture *fx, char *root, size_t size) {
    char error[512];
    PackageUnpackState state = package_builder_tools_root(fx->install_root, fx->data, root, size,
                                                          error, sizeof(error));
    assert((state == PACKAGE_UNPACK_READY) == (root[0] != '\0'));
    /* Damage is named: the list's, or the file that has gone from the unpacked folder. */
    assert((state == PACKAGE_UNPACK_INVALID || (state == PACKAGE_UNPACK_NEEDED &&
                                                nk_platform_dir_exists(fx->folder))) == (error[0] != '\0'));
    return state;
}

/* No file of the unpacked tree is left open. Windows shows it by itself: it removes no open
   file, so its folder would still be there. */
static void assert_packed_none_open(const PackedFixture *fx) {
#if defined(__linux__)
    DIR *open_files = opendir("/proc/self/fd");
    assert(open_files != NULL);
    for (struct dirent *entry = readdir(open_files); entry; entry = readdir(open_files)) {
        char link[64 + sizeof(entry->d_name)];
        char target[NATIVE_TEST_PATH_MAX];
        snprintf(link, sizeof(link), "/proc/self/fd/%s", entry->d_name);
        ssize_t length = readlink(link, target, sizeof(target) - 1u);
        if (length < 0) continue;
        target[length] = '\0';
        assert(strstr(target, fx->folder + strlen(fx->data)) == NULL);  /* "/tools/<name>" */
    }
    closedir(open_files);
#else
    (void)fx;
#endif
}

static void assert_packed_nothing_left(const PackedFixture *fx) {
    char part[NATIVE_TEST_PATH_MAX];
    char root[NK_MAX_PATH];
    packed_folder(fx, ".part", part, sizeof(part));
    assert_packed_none_open(fx);
    assert(nk_platform_path_missing(fx->folder) && nk_platform_path_missing(part));
    assert(packed_state(fx, root, sizeof(root)) == PACKAGE_UNPACK_NEEDED);
}

static void assert_packed_whole(const PackedFixture *fx) {
    uint8_t want[32];
    uint8_t got[32];
    char part[NATIVE_TEST_PATH_MAX];
    char root[NK_MAX_PATH];
    char source[NATIVE_TEST_PATH_MAX];
    assert(nk_zip_folder_digest(fx->whole, want, NULL) == NK_ZIP_OK);
    assert(nk_zip_folder_digest(fx->folder, got, NULL) == NK_ZIP_OK);
    assert(memcmp(want, got, sizeof(want)) == 0);
    packed_folder(fx, ".part", part, sizeof(part));
    assert(nk_platform_path_missing(part));
    assert(packed_state(fx, root, sizeof(root)) == PACKAGE_UNPACK_READY);
    bundle_test_path(source, sizeof(source), fx->folder, "source");
    assert(strcmp(root, source) == 0);
}

static void packed_unpacks(PackedFixture *fx) {
    char code[48];
    char message[512];
    PackedWatch watch = {0};
    assert(packed_unpack(fx, &watch, code, message) == PACKAGE_UNPACK_DONE);
    assert(code[0] == '\0' && message[0] == '\0');
    assert_packed_whole(fx);
}

static void packed_refused(PackedFixture *fx, const char *expected) {
    char code[48];
    char message[512];
    PackedWatch watch = {0};
    assert(packed_unpack(fx, &watch, code, message) == PACKAGE_UNPACK_FAILED);
    assert(strcmp(code, "PREREQUISITE_BUNDLE_INVALID") == 0);
    assert(strstr(message, expected) != NULL && strstr(message, "Extract the release zip again") != NULL);
}

static void test_packed_tools_unpack_once_and_the_finders_use_them(void) {
    PackedFixture fx;
    char root[NK_MAX_PATH];
    char path[NK_MAX_PATH];
    char want[NATIVE_TEST_PATH_MAX];
    char identity[4][65];
    char code[48];
    char message[512];
    uint8_t before[32];
    uint8_t after[32];
    printf("[PACKAGE_BUILDER_TEST] packed tools: unpacked once, then found\n");
    /* The data folder is <package>/bin/data: a portable copy. Its folder comes on top of the
       package, so the package without it is what must not change. */
    packed_create(&fx, "packed-once", "one", NULL);
    char other_data[NATIVE_TEST_PATH_MAX];
    bundle_test_path(other_data, sizeof(other_data), native_test_get_root(), "packed-data");
    assert(nk_platform_mkdir_p(other_data));
    assert(package_builder_tools_packed(fx.install_root));
    assert(packed_state(&fx, root, sizeof(root)) == PACKAGE_UNPACK_NEEDED);
    assert(package_builder_packed_build_identity(fx.install_root, identity));
    for (int i = 0; i < 4; i++) assert(atoi(identity[i] + 55) == i + 1 && strlen(identity[i]) == 64u);

    PackedWatch watch = {0};
    assert(packed_unpack(&fx, &watch, code, message) == PACKAGE_UNPACK_DONE);
    assert_packed_whole(&fx);
    assert(watch.calls > (int)fx.count && watch.last_done == watch.total && watch.total > 0u);

    /* A second call finds them ready and writes nothing. */
    bundle_test_write(fx.folder, "source/mark", "still here");
    PackedWatch again = {0};
    again.finished = fx.folder;
    assert(packed_unpack(&fx, &again, code, message) == PACKAGE_UNPACK_DONE && again.calls == 0);
    bundle_test_path(want, sizeof(want), fx.folder, "source/mark");
    assert(nk_platform_file_exists(want));

    /* The finders take the unpacked source folder as they take bin/. */
    assert(packed_state(&fx, root, sizeof(root)) == PACKAGE_UNPACK_READY);
    bundle_test_path(want, sizeof(want), fx.folder, "source/tools/nk_cli.py");
    assert(package_builder_find_cli(root, path, sizeof(path)) && strcmp(path, want) == 0);
    assert(!package_builder_find_cli(fx.install_root, path, sizeof(path)));
    bundle_test_path(want, sizeof(want), fx.package, "source/tools/nk_cli.py");
    assert(package_builder_find_shipped_cli(fx.install_root, path, sizeof(path)) && strcmp(path, want) == 0);
    assert(!nk_platform_file_exists(want));
    bundle_test_path(want, sizeof(want), fx.folder, "prereqs");
    assert(package_builder_bundled_prerequisites_root(root, path, sizeof(path)) && strcmp(path, want) == 0);

    /* The program folder is only read, so it can be read-only. */
    snprintf(fx.data, sizeof(fx.data), "%s", other_data);
    packed_write_list(&fx, fx.list);
    assert(nk_zip_folder_digest(fx.package, before, NULL) == NK_ZIP_OK);
    packed_unpacks(&fx);
    assert(nk_zip_folder_digest(fx.package, after, NULL) == NK_ZIP_OK);
    assert(memcmp(before, after, sizeof(before)) == 0);

    /* A folder without a list is used as it is: the installer, the Linux archive, a checkout. */
    bundle_test_path(want, sizeof(want), fx.package, "prereqs/unpack-list.txt");
    assert(nk_remove_utf8(want) == 0);
    assert(!package_builder_tools_packed(fx.install_root));
    assert(!package_builder_packed_build_identity(fx.install_root, identity));
    assert(package_builder_tools_root(fx.install_root, fx.data, root, sizeof(root), message,
                                      sizeof(message)) == PACKAGE_UNPACK_NONE);
    assert(strcmp(root, fx.install_root) == 0 && message[0] == '\0');
    free(fx.list);
}

static void test_packed_tools_stopped_anywhere_leave_nothing(void) {
    static const int stops[] = {1, 2, 5, 63, 64, 65, 200, PACKED_GENERATED + 9, PACKED_GENERATED + 10,
                                PACKED_GENERATED + 11};
    PackedFixture fx;
    char part[NATIVE_TEST_PATH_MAX];
    char code[48];
    char message[512];
    printf("[PACKAGE_BUILDER_TEST] packed tools: canceled, crashed and full disk at each step\n");
    packed_create(&fx, "packed-stop", "one", NULL);
    for (size_t i = 0; i < sizeof(stops) / sizeof(stops[0]); i++) {
        PackedWatch watch = {0};
        watch.stop_at = stops[i];
        assert(packed_unpack(&fx, &watch, code, message) == PACKAGE_UNPACK_STOPPED);
        assert(watch.calls == stops[i] && code[0] == '\0' && message[0] == '\0');
        assert_packed_nothing_left(&fx);
    }
    /* A crash or a power cut leaves the .part folder, whole or not. It is never used, and nothing
       of it reaches the next unpack. */
    packed_folder(&fx, ".part", part, sizeof(part));
    bundle_test_write(part, "source/tools/nk_cli.py", "half");
    bundle_test_write(part, "source/tools/not-in-the-list.py", "left over");
    char root[NK_MAX_PATH];
    assert(packed_state(&fx, root, sizeof(root)) == PACKAGE_UNPACK_NEEDED);
    packed_unpacks(&fx);

    /* A file the player's virus scanner took, or one cut short: unpacked again, not used. */
    char path[NATIVE_TEST_PATH_MAX];
    bundle_test_path(path, sizeof(path), fx.folder, "source/src/rt/a.c");
    assert(nk_remove_utf8(path) == 0);
    assert(packed_state(&fx, root, sizeof(root)) == PACKAGE_UNPACK_NEEDED);
    PackedWatch repair = {0};
    repair.finished = fx.folder;  /* the damaged folder keeps the name until the new one is whole */
    assert(packed_unpack(&fx, &repair, code, message) == PACKAGE_UNPACK_DONE);
    assert_packed_whole(&fx);
    bundle_test_write(fx.folder, "source/src/rt/a.c", "int");
    assert(packed_state(&fx, root, sizeof(root)) == PACKAGE_UNPACK_NEEDED);
    bundle_test_path(path, sizeof(path), fx.folder, "prereqs/python/empty.txt");
    bundle_test_write(fx.folder, "source/src/rt/a.c", "int a;\n");
    assert(nk_remove_utf8(path) == 0 && nk_platform_mkdir_p(path));  /* a folder is no empty file */
    assert(packed_state(&fx, root, sizeof(root)) == PACKAGE_UNPACK_NEEDED);
    assert(native_test_remove_tree(fx.folder));

    /* Too little room: said before anything is written. */
    char *big = (char *)malloc(strlen(fx.list) + 64u);
    assert(big != NULL);
    char *row = strstr(fx.list, " prereqs/installed.json\n");
    assert(row != NULL && row[-1] == '3' && row[-2] == ' ');
    sprintf(big, "%.*s1000000000000000000%s", (int)(row - 1 - fx.list), fx.list, row);
    packed_write_list(&fx, big);
    PackedWatch room = {0};
    assert(packed_unpack(&fx, &room, code, message) == PACKAGE_UNPACK_FAILED);
    assert(room.calls == 0 && strcmp(code, "DISK_FULL") == 0);
    assert(strcmp(message, "The disk is full, so Nakagawa couldn't unpack the build tools. Free some disk "
                           "space, then try again.") == 0);
    assert_packed_nothing_left(&fx);
    free(big);
    packed_write_list(&fx, fx.list);
#if defined(__linux__)
    /* Full in the middle: the write fails, and what was written goes. */
    static const char *const full[] = {"prereqs/python/python.exe", "source/src/gen/f150.c", "source/docs/SETUP.md"};
    for (size_t i = 0; i < sizeof(full) / sizeof(full[0]); i++) {
        PackedWatch watch = {0};
        watch.full_from = full[i];
        assert(packed_unpack(&fx, &watch, code, message) == PACKAGE_UNPACK_FAILED);
        assert(strcmp(code, "DISK_FULL") == 0 && strstr(message, "unpack the build tools") != NULL);
        assert_packed_nothing_left(&fx);
    }
#else
    puts("[PACKAGE_BUILDER_TEST] SKIP a disk that fills in the middle: needs Linux's /dev/full");
#endif
    /* The next try works. */
    packed_unpacks(&fx);

    /* A data folder that cannot be written: refused with the reason. */
    assert(native_test_remove_tree(fx.folder));
    bundle_test_path(path, sizeof(path), fx.data, "tools");
    assert(nk_platform_remove_empty_dir(path));
    bundle_test_write(fx.data, "tools", "a file where the folder goes");
    PackedWatch blocked = {0};
    assert(packed_unpack(&fx, &blocked, code, message) == PACKAGE_UNPACK_FAILED);
    assert(strcmp(code, "DISK_WRITE_FAILED") == 0);
    assert(strstr(message, "Nakagawa couldn't unpack the build tools") == message);
    /* No data folder at all: nothing goes to the drive's root. */
    fx.data[0] = '\0';
    assert(packed_unpack(&fx, &blocked, code, message) == PACKAGE_UNPACK_FAILED && blocked.calls == 0);
    assert(strcmp(code, "DISK_WRITE_FAILED") == 0);
    /* One so long that no path in it fits, also where Windows takes long paths. */
    memset(fx.data, 'd', NK_MAX_PATH - 2u);
    fx.data[NK_MAX_PATH - 2u] = '\0';
    assert(packed_unpack(&fx, &blocked, code, message) == PACKAGE_UNPACK_FAILED);
    assert(strcmp(code, "PATH_TOO_LONG") == 0);
    free(fx.list);
}

static void test_packed_tools_written_files_are_not_opened_again(void) {
    PackedFixture fx;
    char code[48];
    char message[512];
    printf("[PACKAGE_BUILDER_TEST] packed tools: a virus scanner takes each written file\n");
    packed_create(&fx, "packed-scan", "one", NULL);
    PackedWatch watch = {0};
    watch.scanner = true;
    assert(packed_unpack(&fx, &watch, code, message) == PACKAGE_UNPACK_DONE);
    assert_packed_whole(&fx);
    assert_packed_none_open(&fx);
    free(fx.list);
}

/* The flush of every file of this many bytes fails, as on a full disk. */
static long s_packed_flush_fails;

static bool packed_flush(FILE *file) {
    if (ftell(file) != s_packed_flush_fails) return nk_platform_sync_file(file);
    /* As a full disk fails nk_platform_sync_file. */
#if defined(_WIN32) || defined(_WIN64)
    nk_platform_set_last_os_error(ERROR_DISK_FULL);
#else
    errno = ENOSPC;
#endif
    return false;
}

static void test_packed_tools_a_failed_flush_leaves_nothing(void) {
    /* Files of the first batch, one in the middle and one in the last. */
    static const char *const fail[] = {"source/src/gen/f000.c", "source/src/rt.c", "source/docs/SETUP.md"};
    PackedFixture fx;
    printf("[PACKAGE_BUILDER_TEST] packed tools: a file that cannot be put on the disk\n");
    packed_create(&fx, "packed-flush", "one", NULL);
    package_builder_unpack_flush = packed_flush;
    for (size_t i = 0; i < sizeof(fail) / sizeof(fail[0]); i++) {
        char code[48];
        char message[512];
        PackedWatch watch = {0};
        s_packed_flush_fails = (long)strlen(packed_file(&fx, fail[i])->text);
        assert(packed_unpack(&fx, &watch, code, message) == PACKAGE_UNPACK_FAILED);
        assert(strcmp(code, "DISK_FULL") == 0 && strstr(message, "unpack the build tools") != NULL);
        assert_packed_nothing_left(&fx);
    }
    package_builder_unpack_flush = nk_platform_sync_file;
    packed_unpacks(&fx);
    free(fx.list);
}

/* What is left of a crash is gone before the free space is measured: it may be what fills the
   disk. */
static const PackedFixture *s_packed_measured;
static int s_packed_measures;

static bool packed_free_space(const char *path, uint64_t *available) {
    char part[NATIVE_TEST_PATH_MAX];
    char other[NATIVE_TEST_PATH_MAX];
    packed_folder(s_packed_measured, ".part", part, sizeof(part));
    assert(nk_platform_path_missing(part));
    bundle_test_path(other, sizeof(other), s_packed_measured->data, "tools/0123456789ab.part");
    assert(nk_platform_path_missing(other));
    bundle_test_path(other, sizeof(other), s_packed_measured->data, "tools/0123456789ab.old");
    assert(nk_platform_path_missing(other));
    s_packed_measures++;
    return nk_platform_available_disk_bytes(path, available);
}

static void test_packed_tools_leftovers_go_before_the_space_is_measured(void) {
    PackedFixture fx;
    char part[NATIVE_TEST_PATH_MAX];
    printf("[PACKAGE_BUILDER_TEST] packed tools: a crashed unpack goes before the space is measured\n");
    packed_create(&fx, "packed-leftovers", "one", NULL);
    packed_folder(&fx, ".part", part, sizeof(part));
    bundle_test_write(part, "source/tools/nk_cli.py", "half");
    bundle_test_write(fx.data, "tools/0123456789ab.part/a.txt", "another release's crashed unpack");
    bundle_test_write(fx.data, "tools/0123456789ab.old/a.txt", "a release half removed");
    s_packed_measured = &fx;
    s_packed_measures = 0;
    package_builder_unpack_free_space = packed_free_space;
    packed_unpacks(&fx);
    package_builder_unpack_free_space = nk_platform_available_disk_bytes;
    assert(s_packed_measures == 1);
    free(fx.list);
}

static void test_packed_tools_changed_files_are_refused(void) {
    static const PackedFile extra = {"source/extra.txt", "not in the list", 0};
    static const PackedFile twice = {"source/docs/SETUP.md", "# Setup\n", 0};
    PackedFixture fx;
    char path[NATIVE_TEST_PATH_MAX];
    printf("[PACKAGE_BUILDER_TEST] packed tools: changed and missing files\n");
    packed_create(&fx, "packed-changed", "one", NULL);

    /* The same size, and a checksum that fits the ZIP: only the list tells. */
    PackedFile *file = packed_file(&fx, "source/src/rt/a.c");
    snprintf(file->text, sizeof(file->text), "int b;\n");
    packed_write_archive(&fx, PACKED_SOURCE, NULL);
    packed_refused(&fx, "a file is not the one the release holds: source/src/rt/a.c");
    assert_packed_nothing_left(&fx);
    snprintf(file->text, sizeof(file->text), "int abc;\n");
    packed_write_archive(&fx, PACKED_SOURCE, NULL);
    packed_refused(&fx, "a file has the wrong size: source/src/rt/a.c");
    /* Left out of the archive, and nowhere else either. */
    file->place = PACKED_OUTSIDE;
    packed_write_archive(&fx, PACKED_SOURCE, NULL);
    packed_refused(&fx, "a file is missing or cannot be read: source/src/rt/a.c");
    assert_packed_nothing_left(&fx);
    snprintf(file->text, sizeof(file->text), "int a;\n");
    file->place = PACKED_SOURCE;
    packed_write_archive(&fx, PACKED_SOURCE, &extra);
    packed_refused(&fx, "an archive holds a file the unpack list does not name: source.zip");

    /* A changed byte inside the archive, and an archive that is gone. */
    packed_write_archive(&fx, PACKED_SOURCE, NULL);
    bundle_test_path(path, sizeof(path), fx.package, "prereqs/build-tools.zip");
    FILE *archive = nk_fopen_utf8(path, "r+b");
    assert(archive != NULL && fseek(archive, 30L + (long)strlen("prereqs/python/empty.txt") + 30L +
                                    (long)strlen("prereqs/python/python.exe") + 2L, SEEK_SET) == 0);
    assert(fputc('X', archive) == 'X' && fclose(archive) == 0);
    packed_refused(&fx, "an archive is damaged: prereqs/build-tools.zip");
    assert_packed_nothing_left(&fx);
    assert(nk_remove_utf8(path) == 0);
    packed_refused(&fx, "an archive could not be opened: prereqs/build-tools.zip");
    packed_write_archive(&fx, PACKED_TOOLS, NULL);

    /* The files beside the archives are checked too, wherever they come from. */
    bundle_test_write(fx.package, "source/docs/SETUP.md", "# setup\n");
    packed_refused(&fx, "a file is not the one the release holds: source/docs/SETUP.md");
    bundle_test_write(fx.package, "source/docs/SETUP.md", "# Setup, longer\n");
    packed_refused(&fx, "a file has the wrong size: source/docs/SETUP.md");
    bundle_test_write(fx.package, "source/docs/SETUP.md", "# Setup\n");
    bundle_test_write(fx.package, "bin/assets/music/m.ogg", "another music..");
    packed_refused(&fx, "a file is not the one the release holds: source/assets/music/m.ogg");
    bundle_test_write(fx.package, "bin/assets/music/m.ogg", "synthetic music");
    assert_packed_nothing_left(&fx);
    /* A file held twice is taken once, from the archive. */
    packed_write_archive(&fx, PACKED_SOURCE, &twice);
    packed_unpacks(&fx);
    free(fx.list);
}

static void test_packed_tools_damaged_list_is_refused(void) {
    static const char digest[] = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
    static const struct { const char *name; const char *rows; } bad[] = {
        {"no file", ""},
        {"no line end", "%s 0 source/a"},
        {"short digest", "%.63s 0 source/a\n"},
        {"negative size", "%s -1 source/a\n"},
        {"no size", "%s  source/a\n"},
        {"size too large", "%s 99999999999999999999999 source/a\n"},
        {"sizes add up too far", "%1$s 18446744073709551615 source/a\n%1$s 1 source/b\n"},
        {"no path", "%s 0 \n"},
        {"text after the size", "%s 0x source/a\n"},
        {"parent folder", "%s 0 source/../bin/a\n"},
        {"empty folder name", "%s 0 source//a\n"},
        {"absolute", "%s 0 /source/a\n"},
        {"backslash", "%s 0 source\x5c" "a\n"},
        {"drive", "%s 0 source/c:a\n"},
        {"another folder", "%s 0 bin/a\n"},
        {"twice", "%1$s 0 source/a\n%1$s 0 source/a\n"},
        {"not sorted", "%1$s 0 source/b\n%1$s 0 source/a\n"},
    };
    PackedFixture fx;
    char text[1024];
    char root[NK_MAX_PATH];
    char identity[4][65];
    printf("[PACKAGE_BUILDER_TEST] packed tools: a damaged list\n");
    packed_create(&fx, "packed-list", "one", NULL);
    size_t head = (size_t)(strchr(fx.list, '\n') + 1 - fx.list);
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        memcpy(text, fx.list, head);
        const char *from = bad[i].rows;
        size_t at = head;
        /* "%s" and "%1$s" are the digest; "%.63s" is one digit short. */
        while (*from) {
            if (*from == '%') {
                bool cut = strncmp(from, "%.63s", 5) == 0;
                at += (size_t)snprintf(text + at, sizeof(text) - at, "%.*s", cut ? 63 : 64, digest);
                from = strchr(from, 's') + 1;
            } else {
                text[at++] = *from++;
            }
        }
        text[at] = '\0';
        packed_write_list(&fx, text);
        printf("[PACKAGE_BUILDER_UNPACK] list=%s\n", bad[i].name);
        fflush(stdout);
        assert(packed_state(&fx, root, sizeof(root)) == PACKAGE_UNPACK_INVALID);
        assert(!package_builder_packed_build_identity(fx.install_root, identity));
        packed_refused(&fx, "the unpack list");
    }
    /* Another head line: a later form of the list, or none. */
    static const char *const heads[] = {"", "\n", "nakagawa-unpack-list 1 short\n"};
    for (size_t i = 0; i < sizeof(heads) / sizeof(heads[0]); i++) {
        packed_write_list(&fx, heads[i]);
        assert(packed_state(&fx, root, sizeof(root)) == PACKAGE_UNPACK_INVALID);
    }
    char *version = fx.list + strlen("nakagawa-unpack-list ");
    assert(*version == '1');
    *version = '2';
    packed_write_list(&fx, fx.list);
    assert(packed_state(&fx, root, sizeof(root)) == PACKAGE_UNPACK_INVALID);
    *version = '1';
    packed_write_list(&fx, fx.list);
    assert(packed_state(&fx, root, sizeof(root)) == PACKAGE_UNPACK_NEEDED);
    char *upper = strstr(fx.list, " prereqs/installed.json\n") - 3;
    while (*upper < 'a' || *upper > 'f') upper--;
    *upper = (char)(*upper - 'a' + 'A');
    packed_write_list(&fx, fx.list);
    assert(packed_state(&fx, root, sizeof(root)) == PACKAGE_UNPACK_INVALID);
    char tools[NATIVE_TEST_PATH_MAX];
    bundle_test_path(tools, sizeof(tools), fx.data, "tools");
    assert(nk_platform_path_missing(tools));
    free(fx.list);
}

static void packed_lock_path(const PackedFixture *fx, const char *name, char *out, size_t size) {
    char locks[NATIVE_TEST_PATH_MAX];
    bundle_test_path(locks, sizeof(locks), fx->data, "locks");
    assert(nk_platform_mkdir_p(locks));
    bundle_test_path(out, size, locks, name);
}

static void test_packed_tools_two_windows_at_once(void) {
    PackedFixture fx;
    NkFileLock lock;
    char path[NATIVE_TEST_PATH_MAX];
    char aside[NATIVE_TEST_PATH_MAX];
    char code[48];
    char message[512];
    printf("[PACKAGE_BUILDER_TEST] packed tools: two windows at once\n");
    packed_create(&fx, "packed-two", "one", NULL);
    packed_lock_path(&fx, "unpack-tools.lock", path, sizeof(path));
    /* The other window is stopped: this one waits for it, then does the work. */
    memset(&lock, 0, sizeof(lock));
    assert(nk_platform_file_lock_acquire(&lock, path, 0u));
    PackedWatch waits = {0};
    waits.held = &lock;
    assert(packed_unpack(&fx, &waits, code, message) == PACKAGE_UNPACK_DONE);
    assert_packed_whole(&fx);
    /* The other window finishes: its folder is used as it is. */
    packed_folder(&fx, ".aside", aside, sizeof(aside));
    bundle_test_write(fx.folder, "source/mark", "the other window's");
    assert(nk_rename_utf8(fx.folder, aside) == 0);
    assert(nk_platform_file_lock_acquire(&lock, path, 0u));
    PackedWatch late = {0};
    late.held = &lock;
    late.finished = aside;
    assert(packed_unpack(&fx, &late, code, message) == PACKAGE_UNPACK_DONE && late.last_done == 0u);
    bundle_test_path(aside, sizeof(aside), fx.folder, "source/mark");
    assert(nk_platform_file_exists(aside));
    /* Cancel works while it waits. */
    assert(native_test_remove_tree(fx.folder));
    assert(nk_platform_file_lock_acquire(&lock, path, 0u));
    PackedWatch stopped = {0};
    stopped.stop_at = 2;
    assert(packed_unpack(&fx, &stopped, code, message) == PACKAGE_UNPACK_STOPPED);
    nk_platform_file_lock_release(&lock);
    assert_packed_nothing_left(&fx);
#if !defined(_WIN32) && !defined(_WIN64) && !defined(__ANDROID__)
    pid_t children[4];
    fflush(stdout);
    for (size_t i = 0; i < 4u; i++) {
        children[i] = fork();
        assert(children[i] >= 0);
        if (children[i] == 0) {
            _exit(package_builder_unpack_tools(fx.install_root, fx.data, NULL, NULL, code, sizeof(code),
                                               message, sizeof(message)) == PACKAGE_UNPACK_DONE ? 0 : 1);
        }
    }
    for (size_t i = 0; i < 4u; i++) {
        int status = -1;
        assert(waitpid(children[i], &status, 0) == children[i] && status == 0);
    }
    assert_packed_whole(&fx);
#else
    puts("[PACKAGE_BUILDER_TEST] SKIP four processes at once: needs fork");
#endif
    free(fx.list);
}

/* A drive with room for one release's tools only: there is none while the other's folder is there. */
static bool packed_room_for_one(const char *path, uint64_t *available) {
    char other[NATIVE_TEST_PATH_MAX];
    (void)path;
    bundle_test_path(other, sizeof(other), s_packed_measured->data, "tools/0123456789ab");
    *available = nk_platform_path_missing(other) ? (uint64_t)1 << 40 : 0u;
    return true;
}

/* After an update on a full drive, what the older release unpacked goes first, as it goes anyway once the
   new folder is whole. It stays while a build may use it, and then the card says that the disk is full. */
static void test_packed_tools_of_another_release_make_room(void) {
    static const char others[] = "tools/0123456789ab/a.txt";
    PackedFixture fx;
    PackedWatch watch = {0};
    NkFileLock build;
    char path[NATIVE_TEST_PATH_MAX];
    char code[48];
    char message[512];
    printf("[PACKAGE_BUILDER_TEST] packed tools: another release's folder makes room\n");
    packed_create(&fx, "packed-room", "one", NULL);
    bundle_test_write(fx.data, others, "the tools of an older release");
    s_packed_measured = &fx;
    package_builder_unpack_free_space = packed_room_for_one;
    packed_lock_path(&fx, "build-package-UCUS00001.lock", path, sizeof(path));
    memset(&build, 0, sizeof(build));
    assert(nk_platform_file_lock_acquire(&build, path, 0u));
    assert(packed_unpack(&fx, &watch, code, message) == PACKAGE_UNPACK_FAILED);
    assert(strcmp(code, "DISK_FULL") == 0);
    assert_packed_nothing_left(&fx);
    nk_platform_file_lock_release(&build);
    bundle_test_path(path, sizeof(path), fx.data, others);
    assert(nk_platform_file_exists(path));
    packed_unpacks(&fx);
    assert(nk_platform_path_missing(path));
    package_builder_unpack_free_space = nk_platform_available_disk_bytes;
    free(fx.list);
}

static void test_packed_tools_update_and_older_data_folder(void) {
    PackedFixture old;
    PackedFixture next;
    PackedFixture last;
    NkFileLock build;
    char data[NATIVE_TEST_PATH_MAX];
    char path[NATIVE_TEST_PATH_MAX];
    char code[48];
    char message[512];
    printf("[PACKAGE_BUILDER_TEST] packed tools: an update over an older data folder\n");
    bundle_test_path(data, sizeof(data), native_test_get_root(), "packed-older-data");
    if (nk_platform_dir_exists(data)) assert(native_test_remove_tree(data));
    /* An older Nakagawa's download, and folders of the person's own. */
    bundle_test_write(data, "prerequisites/installed.json", "{}");
    bundle_test_write(data, "tools/my tools/a.txt", "mine");
    bundle_test_write(data, "tools/0123456789ab-mine/a.txt", "mine");
    bundle_test_write(data, "tools/0123456789ab.part/a.txt", "an unpack that crashed");
    packed_create(&old, "packed-old", "old", data);
    packed_unpacks(&old);
    packed_create(&next, "packed-next", "next", data);
    assert(strcmp(old.folder, next.folder) != 0);

    /* With room for both, the old folder stays until the new one is checked: a failed or stopped
       update costs nothing. */
    PackedWatch stopped = {0};
    stopped.must_exist = old.folder;
    stopped.stop_at = PACKED_GENERATED;
    assert(packed_unpack(&next, &stopped, code, message) == PACKAGE_UNPACK_STOPPED);
    assert_packed_nothing_left(&next);
    assert_packed_whole(&old);
    PackedWatch update = {0};
    update.must_exist = old.folder;
    assert(packed_unpack(&next, &update, code, message) == PACKAGE_UNPACK_DONE);
    assert_packed_whole(&next);
    assert(nk_platform_path_missing(old.folder));

    /* A build of another window may run from the folder in use: it stays. */
    packed_lock_path(&next, "build-package-UCUS00001.lock", path, sizeof(path));
    memset(&build, 0, sizeof(build));
    assert(nk_platform_file_lock_acquire(&build, path, 0u));
    packed_create(&last, "packed-last", "last", data);
    packed_unpacks(&last);
    assert_packed_whole(&next);
    nk_platform_file_lock_release(&build);
    packed_unpacks(&old);
    assert(nk_platform_path_missing(next.folder) && nk_platform_path_missing(last.folder));

    bundle_test_path(path, sizeof(path), data, "prerequisites/installed.json");
    assert(nk_platform_file_exists(path));
    bundle_test_path(path, sizeof(path), data, "tools/my tools/a.txt");
    assert(nk_platform_file_exists(path));
    bundle_test_path(path, sizeof(path), data, "tools/0123456789ab-mine/a.txt");
    assert(nk_platform_file_exists(path));
    bundle_test_path(path, sizeof(path), data, "tools/0123456789ab.part");
    assert(nk_platform_path_missing(path));

    /* Remove build tools: the download and the unpacked folders, and nothing of the person's.
       Not while a build or another window's unpack runs. */
    packed_lock_path(&old, "unpack-tools.lock", path, sizeof(path));
    assert(nk_platform_file_lock_acquire(&build, path, 0u));
    assert(!package_builder_remove_downloaded_tools(data, code, sizeof(code), message, sizeof(message),
                                                    NULL, 0u));
    assert(strcmp(code, "TOOLS_REMOVE_FAILED") == 0);
    nk_platform_file_lock_release(&build);
    assert_packed_whole(&old);
    assert(package_builder_remove_downloaded_tools(data, code, sizeof(code), message, sizeof(message),
                                                   NULL, 0u));
    assert(code[0] == '\0' && nk_platform_path_missing(old.folder));
    bundle_test_path(path, sizeof(path), data, "tools/my tools/a.txt");
    assert(nk_platform_file_exists(path));
    assert(package_builder_remove_downloaded_tools(data, code, sizeof(code), message, sizeof(message),
                                                   NULL, 0u));
    assert(strcmp(code, "TOOLS_NOT_DOWNLOADED") == 0);
    /* Only unpacked tools, no download: they go, and so does the empty folder. */
    assert(native_test_remove_tree(data));
    packed_create(&next, "packed-next", "next", data);
    packed_unpacks(&next);
    assert(package_builder_remove_downloaded_tools(data, code, sizeof(code), message, sizeof(message),
                                                   NULL, 0u));
    assert(code[0] == '\0');
    bundle_test_path(path, sizeof(path), data, "tools");
    assert(nk_platform_path_missing(path));
    free(old.list);
    free(next.list);
    free(last.list);
}

/* The ZIP extracted over an older release's folder: that one's loose source, its tools and its second
   copies of the assets are still there, and none of them is used. */
static void test_packed_tools_over_an_older_release(void) {
    PackedFixture fx;
    char root[NK_MAX_PATH];
    char path[NK_MAX_PATH];
    char want[NATIVE_TEST_PATH_MAX];
    printf("[PACKAGE_BUILDER_TEST] packed tools: extracted over an older release\n");
    packed_create(&fx, "packed-over", "one", NULL);
    bundle_test_write(fx.package, "source/tools/nk_cli.py", "# older CLI\n");
    bundle_test_write(fx.package, "source/src/rt/a.c", "int older;\n");
    bundle_test_write(fx.package, "source/assets/music/m.ogg", "the older music"); /* the same size */
    bundle_test_write(fx.package, "prereqs/bundle-inventory.txt", "older\n");
    bundle_test_write(fx.package, "prereqs/python/python.exe", "older python");
    assert(package_builder_tools_packed(fx.install_root));
    assert(packed_state(&fx, root, sizeof(root)) == PACKAGE_UNPACK_NEEDED);
    packed_unpacks(&fx);
    assert(packed_state(&fx, root, sizeof(root)) == PACKAGE_UNPACK_READY);
    bundle_test_path(want, sizeof(want), fx.folder, "source/tools/nk_cli.py");
    assert(package_builder_find_cli(root, path, sizeof(path)) && strcmp(path, want) == 0);
    /* The older copy is not a way around a damaged one. */
    assert(native_test_remove_tree(fx.folder));
    bundle_test_write(fx.package, "bin/assets/music/m.ogg", "another music..");
    packed_refused(&fx, "a file is not the one the release holds: source/assets/music/m.ogg");
    /* Two equal copies: either one will do. */
    bundle_test_write(fx.package, "source/assets/music/m.ogg", "synthetic music");
    packed_unpacks(&fx);
    free(fx.list);
}

static void test_packed_tools(void) {
    test_packed_tools_unpack_once_and_the_finders_use_them();
    test_packed_tools_stopped_anywhere_leave_nothing();
    test_packed_tools_written_files_are_not_opened_again();
    test_packed_tools_a_failed_flush_leaves_nothing();
    test_packed_tools_leftovers_go_before_the_space_is_measured();
    test_packed_tools_changed_files_are_refused();
    test_packed_tools_damaged_list_is_refused();
    test_packed_tools_two_windows_at_once();
    test_packed_tools_of_another_release_make_room();
    test_packed_tools_update_and_older_data_folder();
    test_packed_tools_over_an_older_release();
    puts("[PACKAGE_BUILDER_TEST] packed tools PASS");
}

#if !defined(__ANDROID__)
#if defined(_WIN32) || defined(_WIN64)
#define OWN_PYTHON_PLANTED_NAME "python.exe"
#define OWN_PYTHON_TOOL_NAME "python"
#define own_python_chdir _chdir
#define own_python_getcwd(buffer, size) _getcwd(buffer, (int)(size))
#else
#define OWN_PYTHON_PLANTED_NAME "python3"
#define OWN_PYTHON_TOOL_NAME "python3"
#define own_python_chdir chdir
#define own_python_getcwd getcwd
#endif

/* How many starts the probe stub wrote to record whose program path contains needle
   (every start for NULL); 0 when nothing was started. */
static int own_python_starts(const char *record, const char *needle) {
    FILE *file = nk_fopen_utf8(record, "rb");
    if (!file) return 0;
    char line[NATIVE_TEST_PATH_MAX + 16];
    int count = 0;
    while (fgets(line, sizeof(line), file)) {
        if (!needle || strstr(line, needle)) count++;
    }
    fclose(file);
    return count;
}

static void own_python_case(const char *case_name, const char *install_root,
                            const char *data_root, const char *record,
                            const char *expected_relative) {
    char found[NK_MAX_PATH];
    char expected[NK_MAX_PATH];
    (void)nk_remove_utf8(record);
    bool ok = package_builder_find_python_in_root(install_root, data_root, found, sizeof(found));
    printf("[PACKAGE_BUILDER_OWN_PYTHON] case=%s found=%s path=%s outside_starts=%d\n", case_name,
           ok ? "true" : "false", ok ? found : "", own_python_starts(record, "outside"));
    fflush(stdout);
    if (expected_relative) {
        assert(ok);
        assert(nk_platform_absolute_path(expected_relative, expected, sizeof(expected)));
        assert(strcmp(found, expected) == 0);
    } else {
        assert(!ok);
        assert(found[0] == '\0');
    }
}

static void replace_tree_write(const char *dir, const char *text) {
    char path[NATIVE_TEST_PATH_MAX];
    assert(nk_platform_mkdir_p(dir));
    bundle_test_path(path, sizeof(path), dir, "python.exe");
    FILE *file = nk_fopen_utf8(path, "wb");
    assert(file && fputs(text, file) >= 0 && fclose(file) == 0);
}

static void replace_tree_expect(const char *dir, const char *text) {
    char path[NATIVE_TEST_PATH_MAX], found[32] = "";
    bundle_test_path(path, sizeof(path), dir, "python.exe");
    FILE *file = nk_fopen_utf8(path, "rb");
    assert(file && fgets(found, sizeof(found), file) && fclose(file) == 0);
    assert(strcmp(found, text) == 0);
}

#if defined(_WIN32) || defined(_WIN64)
static DWORD WINAPI replace_tree_let_go(void *handle) {
    Sleep(400);
    return CloseHandle((HANDLE)handle) ? 0u : 1u;
}

static HANDLE replace_tree_hold(const char *dir) {
    char path[NATIVE_TEST_PATH_MAX];
    bundle_test_path(path, sizeof(path), dir, "python.exe");
    HANDLE held = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    assert(held != INVALID_HANDLE_VALUE);
    return held;
}
#endif

/* #5571: the installed Python was deleted before the new one was moved in, and one failed move
   left none. Now the old one stays until the new one is in place, and a file that a scanner
   holds for a moment does not stop the move. */
static void test_replacing_a_tree_never_leaves_none(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: a new Python takes the old one's place, or the old one stays\n");
    char root[NATIVE_TEST_PATH_MAX], staged[NATIVE_TEST_PATH_MAX], final[NATIVE_TEST_PATH_MAX];
    char old[NATIVE_TEST_PATH_MAX];
    snprintf(root, sizeof(root), "%.200s/replace-tree", native_test_get_root());
    bundle_test_path(staged, sizeof(staged), root, "python.pending");
    bundle_test_path(final, sizeof(final), root, "python");
    bundle_test_path(old, sizeof(old), root, "python.old");

    replace_tree_write(staged, "first");
    assert(package_builder_replace_tree(staged, final));
    replace_tree_expect(final, "first");
    replace_tree_write(staged, "second");
    assert(package_builder_replace_tree(staged, final));
    replace_tree_expect(final, "second");
    assert(nk_platform_path_missing(staged) && nk_platform_path_missing(old));

    /* Nothing to move in: the old one is back. */
    assert(!package_builder_replace_tree(staged, final));
    replace_tree_expect(final, "second");
    assert(nk_platform_path_missing(old));
    /* A stop between the two moves left it aside: it is put back first. */
    assert(nk_rename_noreplace_utf8(final, old) == 0);
    assert(!package_builder_replace_tree(staged, final));
    replace_tree_expect(final, "second");

#if defined(_WIN32) || defined(_WIN64)
    /* Held for a moment, the new one or the old one: the move waits. */
    for (int which = 0; which < 2; which++) {
        replace_tree_write(staged, which ? "fourth" : "third");
        HANDLE thread = CreateThread(NULL, 0, replace_tree_let_go,
                                     replace_tree_hold(which ? final : staged), 0, NULL);
        assert(thread != NULL);
        assert(package_builder_replace_tree(staged, final));
        assert(WaitForSingleObject(thread, INFINITE) == WAIT_OBJECT_0 && CloseHandle(thread));
        replace_tree_expect(final, which ? "fourth" : "third");
    }
    /* Held for good: it fails, and the old one is still there. */
    replace_tree_write(staged, "fifth");
    HANDLE held = replace_tree_hold(staged);
    assert(!package_builder_replace_tree(staged, final));
    replace_tree_expect(final, "fourth");
    assert(CloseHandle(held));
    /* The only whole tree is the one a stop left aside, and it is held for good: it stays whole
       there, and the new one stays too. Let go, the next call puts it back and goes on. */
    char extra[NATIVE_TEST_PATH_MAX];
    bundle_test_path(extra, sizeof(extra), final, "a.dll");
    FILE *file = nk_fopen_utf8(extra, "wb");
    assert(file && fclose(file) == 0);
    assert(nk_rename_noreplace_utf8(final, old) == 0);
    held = replace_tree_hold(old);
    assert(!package_builder_replace_tree(staged, final));
    assert(nk_platform_path_missing(final));
    replace_tree_expect(old, "fourth");
    bundle_test_path(extra, sizeof(extra), old, "a.dll");
    assert(nk_platform_file_exists(extra));
    replace_tree_expect(staged, "fifth");
    assert(CloseHandle(held));
    assert(package_builder_replace_tree(staged, final));
    replace_tree_expect(final, "fifth");
#endif
    assert(native_test_remove_tree(root));
}

/* #3749: a Windows release install starts only the Python it came with (prereqs/) or the
   one it downloaded into its own data folder. A runnable 3.15 planted outside them, named
   by PYTHON and on PATH, is never started, not even for the version probe, and with no
   Python of its own the lookup says none. A source checkout keeps the developer search,
   and no host follows a relative PATH entry into the working directory. */
static void test_release_install_runs_only_its_own_python(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: a release install starts only its own Python (#3749)\n");
    char *saved_path = copy_env_value("PATH");
    char *saved_python = copy_env_value("PYTHON");
    char *saved_isolation = copy_env_value("NAKAGAWA_PLAYER_UI_TEST_NO_HOST_PYTHON");
    char *saved_mode = copy_env_value("NAKAGAWA_TEST_PYTHON_STUB_MODE");
    char *saved_record = copy_env_value("NAKAGAWA_TEST_PYTHON_STUB_RECORD");

    BundleFixture fx;
    bundle_fixture_create(&fx, "release-own-python");
    char outside[NATIVE_TEST_PATH_MAX];
    char planted[NATIVE_TEST_PATH_MAX];
    char record[NATIVE_TEST_PATH_MAX];
    char data_root[NATIVE_TEST_PATH_MAX];
    char checkout[NATIVE_TEST_PATH_MAX];
    char found[NK_MAX_PATH];
    bundle_test_path(outside, sizeof(outside), fx.root, "outside");
    assert(nk_platform_mkdir_p(outside));
    bundle_test_path(planted, sizeof(planted), outside, OWN_PYTHON_PLANTED_NAME);
    copy_self_executable(planted);
    bundle_test_path(record, sizeof(record), fx.root, "python-starts.txt");
    bundle_test_path(data_root, sizeof(data_root), fx.root, "user");
    assert(nk_platform_mkdir_p(data_root));
    /* A checkout's player runs from <checkout>/build, with no source/ beside it. */
    bundle_test_path(checkout, sizeof(checkout), fx.root, "checkout/build");
    assert(nk_platform_mkdir_p(checkout));

    native_test_set_env("PATH", outside);
    native_test_set_env("PYTHON", planted);
    native_test_set_env("NAKAGAWA_PLAYER_UI_TEST_NO_HOST_PYTHON", NULL);
    native_test_set_env("NAKAGAWA_TEST_PYTHON_STUB_MODE", "cpython-315");
    native_test_set_env("NAKAGAWA_TEST_PYTHON_STUB_RECORD", record);

    /* The planted interpreter is a usable one: a checkout's search finds and probes it. */
    assert(!package_builder_release_install(checkout));
    own_python_case("checkout-keeps-the-search", checkout, data_root, record, planted);
    assert(own_python_starts(record, "outside") >= 1);

#if defined(_WIN32) || defined(_WIN64)
    char own[NATIVE_TEST_PATH_MAX];
    assert(package_builder_release_install(fx.install_root));
    /* 1. The release's own prereqs/python, the one Report a problem never tried before. */
    bundle_test_path(own, sizeof(own), fx.prereqs, kBundleFiles[0]);
    own_python_case("release-own-prereqs", fx.install_root, data_root, record, own);
    assert(own_python_starts(record, "outside") == 0);
    /* 2. Without it, the pinned Python downloaded into the player's own data folder. */
    assert(nk_remove_utf8(own) == 0);
    bundle_test_path(own, sizeof(own), data_root, "prerequisites/python/python.exe");
    fclose(bundle_test_open(data_root, "prerequisites/python/python.exe", "wb"));
    copy_self_executable(own);
    own_python_case("release-own-download", fx.install_root, data_root, record, own);
    assert(own_python_starts(record, "outside") == 0);
    /* 3. Neither: no Python, and nothing outside was started. */
    assert(nk_remove_utf8(own) == 0);
    own_python_case("release-no-own-python", fx.install_root, data_root, record, NULL);
    assert(own_python_starts(record, NULL) == 0);
    /* 4. A ZIP that still holds its source and tools packed (#4266) is a release all the same. */
    bundle_test_path(own, sizeof(own), fx.root, "source/tools/nk_cli.py");
    assert(nk_remove_utf8(own) == 0 && !package_builder_release_install(fx.install_root));
    fclose(bundle_test_open(fx.root, "source.zip", "wb")); /* also with its list of files gone */
    assert(package_builder_release_install(fx.install_root));
    own_python_case("packed-no-own-python", fx.install_root, data_root, record, NULL);
    assert(own_python_starts(record, NULL) == 0);
#else
    /* No build-tools download exists off Windows: the build uses the system's Python by
       design, so a release layout keeps the search. */
    assert(!package_builder_release_install(fx.install_root));
#endif

    /* A relative PATH entry names a folder under the working directory: never followed,
       for Python or for a tool, while the same folder written absolutely is. */
    char saved_cwd[NATIVE_TEST_PATH_MAX];
    assert(own_python_getcwd(saved_cwd, sizeof(saved_cwd)) != NULL);
    assert(own_python_chdir(fx.root) == 0);
    native_test_set_env("PATH", "outside");
    native_test_set_env("PYTHON", NULL);
    native_test_set_env("NAKAGAWA_PLAYER_UI_TEST_NO_HOST_PYTHON", "1");
    own_python_case("relative-path-entry", checkout, data_root, record, NULL);
    assert(own_python_starts(record, NULL) == 0);
    assert(!package_builder_find_tool(OWN_PYTHON_TOOL_NAME, found, sizeof(found)));
    native_test_set_env("PATH", outside);
    own_python_case("absolute-path-entry", checkout, data_root, record, planted);
    assert(package_builder_find_tool(OWN_PYTHON_TOOL_NAME, found, sizeof(found)));
    assert(own_python_chdir(saved_cwd) == 0);

    native_test_set_env("NAKAGAWA_TEST_PYTHON_STUB_RECORD", NULL);
    assert(native_test_remove_tree(fx.root));
    restore_env_value("PATH", saved_path);
    restore_env_value("PYTHON", saved_python);
    restore_env_value("NAKAGAWA_PLAYER_UI_TEST_NO_HOST_PYTHON", saved_isolation);
    restore_env_value("NAKAGAWA_TEST_PYTHON_STUB_MODE", saved_mode);
    restore_env_value("NAKAGAWA_TEST_PYTHON_STUB_RECORD", saved_record);
    free(saved_path);
    free(saved_python);
    free(saved_isolation);
    free(saved_mode);
    free(saved_record);
}
#endif

/* The last check's problem line and its likely cause (package_builder_per_user_tools_status). */
static char g_tools_problem[PACKAGE_TOOLS_PROBLEM_MAX];
static PackageToolsCause g_tools_cause;

static PackageToolsStatus tools_status(const char *cli_path, const char *data_root) {
    return package_builder_per_user_tools_status(cli_path, data_root, g_tools_problem,
                                                 sizeof(g_tools_problem), &g_tools_cause);
}

static bool tools_problem_says(const char *text) {
    if (strstr(g_tools_problem, text)) return true;
    fprintf(stderr, "problem line \"%s\" lacks \"%s\"\n", g_tools_problem, text);
    return false;
}

/* A junction on Windows (what a player makes with mklink /J, no privilege needed), a
   symbolic link elsewhere; the target need not exist. */
static void tools_test_link(const char *link, const char *target) {
#if defined(_WIN32) || defined(_WIN64)
    char command[2 * NATIVE_TEST_PATH_MAX + 64];
    snprintf(command, sizeof(command), "cmd /c mklink /J \"%s\" \"%s\" >NUL", link, target);
    assert(system(command) == 0);
#else
    assert(symlink(target, link) == 0);
#endif
}

/* #3480: a per-user install made before #3457 wrote installed.json without the
 * "package" object on MSYS2 (.pkg.tar.*) artifacts. Those artifacts must count
 * as not installed so the About screen and build flow offer to re-download. */
static void test_prereq_package_record_required(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest 13: MSYS2 prerequisite records require package object (#3480)\n");
    BundleFixture fx;
    bundle_fixture_create(&fx, "prereq-pkg-record");
    char data_root[NATIVE_TEST_PATH_MAX];
    char prereqs_root[NATIVE_TEST_PATH_MAX];
    bundle_test_path(data_root, sizeof(data_root), fx.root, "user-data");
    bundle_test_path(prereqs_root, sizeof(prereqs_root), data_root, "prerequisites");
    assert(nk_platform_mkdir_p(prereqs_root));

    /* No installed.json yet: do not flag a system toolchain as incomplete. */
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_OK);

    /* Pre-#3457 record: MSYS2 .pkg.tar.zst artifact lacks a "package" object. */
    bundle_test_write(prereqs_root, "installed.json",
        "{\"schema_version\": 1, \"installed\": {\n"
        " \"cpython-embed-amd64\": {\"version\": \"3.15.1\", \"size_bytes\": 100,\n"
        "  \"sha256\": \"1111111111111111111111111111111111111111111111111111111111111111\",\n"
        "  \"license\": \"PSF-2.0\", \"notices\": []},\n"
        " \"mingw-w64-ucrt-x86_64-gcc\": {\"version\": \"16.2.0-6\", \"size_bytes\": 200,\n"
        "  \"sha256\": \"2222222222222222222222222222222222222222222222222222222222222222\",\n"
        "  \"license\": \"GPL-3.0-or-later\", \"notices\": []}\n"
        "}}\n");
    PackagePrerequisiteList list;
    char error[256];
    assert(package_builder_load_prerequisites(fx.cli_path, &list, error, sizeof(error)));
    package_builder_mark_prerequisites_installed(&list, data_root);
    assert(list.items[0].installed);
    assert(!list.items[1].installed);
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_INCOMPLETE);

    /* Non-object "package" value is also rejected. */
    bundle_test_write(prereqs_root, "installed.json",
        "{\"schema_version\": 1, \"installed\": {\n"
        " \"cpython-embed-amd64\": {\"version\": \"3.15.1\", \"size_bytes\": 100,\n"
        "  \"sha256\": \"1111111111111111111111111111111111111111111111111111111111111111\",\n"
        "  \"license\": \"PSF-2.0\", \"notices\": []},\n"
        " \"mingw-w64-ucrt-x86_64-gcc\": {\"version\": \"16.2.0-6\", \"size_bytes\": 200,\n"
        "  \"sha256\": \"2222222222222222222222222222222222222222222222222222222222222222\",\n"
        "  \"license\": \"GPL-3.0-or-later\", \"notices\": [], \"package\": \"legacy\"}\n"
        "}}\n");
    assert(package_builder_load_prerequisites(fx.cli_path, &list, error, sizeof(error)));
    package_builder_mark_prerequisites_installed(&list, data_root);
    assert(list.items[0].installed);
    assert(!list.items[1].installed);
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_INCOMPLETE);

    static const char *const programs[] = {
        "msys64/ucrt64/bin/gcc.exe",
        "msys64/ucrt64/lib/gcc/x86_64-w64-mingw32/16.2.0/cc1.exe",
        "msys64/ucrt64/lib/gcc/x86_64-w64-mingw32/16.2.0/collect2.exe",
        "msys64/ucrt64/x86_64-w64-mingw32/bin/as.exe",
        "msys64/ucrt64/x86_64-w64-mingw32/bin/ld.exe",
        "msys64/ucrt64/bin/mingw32-make.exe"
    };
    for (size_t i = 0; i < sizeof(programs) / sizeof(programs[0]); ++i)
        bundle_test_write(prereqs_root, programs[i], "program");

    /* Complete record with "package" object counts as installed. */
    bundle_test_write(prereqs_root, "installed.json",
        "{\"schema_version\": 1, \"installed\": {\n"
        " \"cpython-embed-amd64\": {\"version\": \"3.15.1\", \"size_bytes\": 100,\n"
        "  \"sha256\": \"1111111111111111111111111111111111111111111111111111111111111111\",\n"
        "  \"license\": \"PSF-2.0\", \"notices\": []},\n"
        " \"mingw-w64-ucrt-x86_64-gcc\": {\"version\": \"16.2.0-6\", \"size_bytes\": 200,\n"
        "  \"sha256\": \"2222222222222222222222222222222222222222222222222222222222222222\",\n"
        "  \"license\": \"GPL-3.0-or-later\", \"notices\": [],\n"
        "  \"package\": {\"name\": \"mingw-w64-ucrt-x86_64-gcc\", \"version\": \"16.2.0-6\", \"dlls\": {}}}\n"
        "}}\n");
    assert(package_builder_load_prerequisites(fx.cli_path, &list, error, sizeof(error)));
    package_builder_mark_prerequisites_installed(&list, data_root);
    assert(list.items[0].installed);
    assert(list.items[1].installed);
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_OK);

    char path[NATIVE_TEST_PATH_MAX];
    for (size_t i = 0; i < sizeof(programs) / sizeof(programs[0]); ++i) {
        bundle_test_path(path, sizeof(path), prereqs_root, programs[i]);
        assert(nk_remove_utf8(path) == 0);
        assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_INCOMPLETE);
        bundle_test_write(prereqs_root, programs[i], "program");
    }

    /* The same record can outlive the DLL or its notice. Read both on each check. */
    bundle_test_write(prereqs_root, "installed.json",
        "{\"schema_version\":1,\"installed\":{\"cpython-embed-amd64\":{\"notices\":[]},"
        "\"mingw-w64-ucrt-x86_64-gcc\":{\"notices\":[\"notices/mingw-w64-ucrt-x86_64-gcc/COPYING\"],"
        "\"package\":{\"dlls\":{\"ucrt64/bin/helper.dll\":\"digest\"}}}}}");
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_INCOMPLETE);
    bundle_test_write(prereqs_root, "msys64/ucrt64/bin/helper.dll", "helper");
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_INCOMPLETE);
    bundle_test_write(prereqs_root, "notices/mingw-w64-ucrt-x86_64-gcc/COPYING", "notice");
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_OK);
    char helper[NATIVE_TEST_PATH_MAX];
    bundle_test_path(helper, sizeof(helper), prereqs_root, "msys64/ucrt64/bin/helper.dll");
    assert(nk_remove_utf8(helper) == 0);
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_INCOMPLETE);
    assert(tools_problem_says("msys64/ucrt64/bin/helper.dll is missing"));

    bundle_test_write(prereqs_root, "msys64/ucrt64/bin/helper.dll", "");
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_INCOMPLETE);
    assert(tools_problem_says("msys64/ucrt64/bin/helper.dll is empty"));
    /* #4477: the download refuses to replace a folder with a file (INSTALL_PATH_CONFLICT),
       so a folder where the DLL belongs is not offered a download that cannot finish. */
    assert(nk_remove_utf8(helper) == 0 && nk_platform_mkdir_p(helper));
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_BLOCKED);
    assert(tools_problem_says("msys64/ucrt64/bin/helper.dll is a folder where a file belongs"));
    assert(nk_platform_remove_tree(helper, NULL));
    bundle_test_write(prereqs_root, "msys64/ucrt64/bin/helper.dll", "helper");
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_OK);
    /* A file where a folder belongs is the same, and it is found behind a missing file the
       download would restore: the DLLs are checked before the compiler's programs. */
    char program_dir[NATIVE_TEST_PATH_MAX];
    bundle_test_path(program_dir, sizeof(program_dir), prereqs_root,
                     "msys64/ucrt64/lib/gcc/x86_64-w64-mingw32/16.2.0");
    assert(nk_platform_remove_tree(program_dir, NULL));
    bundle_test_write(prereqs_root, "msys64/ucrt64/lib/gcc/x86_64-w64-mingw32/16.2.0", "file");
    assert(nk_remove_utf8(helper) == 0);
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_BLOCKED);
    assert(tools_problem_says("msys64/ucrt64/lib/gcc/x86_64-w64-mingw32/16.2.0 is a file where "
                              "a folder belongs"));
    assert(nk_remove_utf8(program_dir) == 0);
    bundle_test_write(prereqs_root, "msys64/ucrt64/bin/helper.dll", "helper");
    for (size_t i = 1; i < 3; ++i) bundle_test_write(prereqs_root, programs[i], "program");
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_OK);

    /* #4477: a player may move the whole tools folder to another drive and leave a
       junction or link in its place. The build and the download both go through it, so it
       checks as the tools folder, and accepting it ends the repair offer instead of
       looping. A link to a folder that cannot be found is not offered a download. */
    char moved[NATIVE_TEST_PATH_MAX];
    bundle_test_path(moved, sizeof(moved), fx.root, "other-drive");
    assert(rename(prereqs_root, moved) == 0);
    tools_test_link(prereqs_root, moved);
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_OK);
    assert(package_builder_load_prerequisites(fx.cli_path, &list, error, sizeof(error)));
    package_builder_mark_prerequisites_installed(&list, data_root);
    assert(list.status == PACKAGE_TOOLS_OK && list.items[0].installed && list.items[1].installed);
    /* Below the moved folder nothing is followed. */
    char moved_bin[NATIVE_TEST_PATH_MAX];
    char elsewhere[NATIVE_TEST_PATH_MAX];
    bundle_test_path(moved_bin, sizeof(moved_bin), moved, "msys64/ucrt64/bin");
    bundle_test_path(elsewhere, sizeof(elsewhere), fx.root, "bin-elsewhere");
    assert(rename(moved_bin, elsewhere) == 0);
    tools_test_link(moved_bin, elsewhere);
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_BLOCKED);
    assert(tools_problem_says("msys64/ucrt64/bin is a link or junction"));
    assert(nk_platform_remove_tree(moved_bin, NULL));
    assert(rename(elsewhere, moved_bin) == 0);
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_OK);
    assert(nk_platform_remove_tree(prereqs_root, NULL));
    char gone[NATIVE_TEST_PATH_MAX];
    bundle_test_path(gone, sizeof(gone), fx.root, "unplugged-drive");
    tools_test_link(prereqs_root, gone);
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_BLOCKED);
    assert(tools_problem_says("cannot be found"));
    /* #4562: its likely cause is a drive that is not connected, and the card leads with it. */
    assert(g_tools_cause == PACKAGE_TOOLS_CAUSE_LINK_TARGET_MISSING);
    assert(nk_platform_remove_tree(prereqs_root, NULL));
    assert(rename(moved, prereqs_root) == 0);
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_OK);
    assert(g_tools_cause == PACKAGE_TOOLS_CAUSE_NONE);

    /* The GCC folder is named for the version without an MSYS2 epoch or package release,
       and a version the player cannot read is no reason to download the same one again. */
    bundle_test_write(prereqs_root, "installed.json",
        "{\"schema_version\":1,\"installed\":{\"cpython-embed-amd64\":{\"notices\":[]},"
        "\"mingw-w64-ucrt-x86_64-gcc\":{\"version\":\"1~16.2.0-6\","
        "\"notices\":[\"notices/mingw-w64-ucrt-x86_64-gcc/COPYING\"],"
        "\"package\":{\"dlls\":{\"ucrt64/bin/helper.dll\":\"digest\"}}}}}");
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_OK);
    bundle_test_write(prereqs_root, "installed.json",
        "{\"schema_version\":1,\"installed\":{\"cpython-embed-amd64\":{\"notices\":[]},"
        "\"mingw-w64-ucrt-x86_64-gcc\":{\"version\":\"16.2.0rc1-6\",\"notices\":[],"
        "\"package\":{\"dlls\":{}}}}}");
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_UNCHECKED);
    assert(tools_problem_says("GCC version 16.2.0rc1-6"));
    /* #4562: checking again finds the same record, so only removing the tools helps. */
    assert(g_tools_cause == PACKAGE_TOOLS_CAUSE_RECORD_UNCHECKABLE);

    /* #5224: a record with sizes finds a file cut short, which the presence check passes,
       and offers the download; the size of a program a build runs can come from another
       tool's record, as binutils and make keep theirs. A record without sizes checks as
       before. On disk: helper.dll "helper", COPYING "notice", each program "program". */
    const char *sized =
        "{\"schema_version\":1,\"installed\":{\"cpython-embed-amd64\":{\"notices\":[],"
        "\"file_sizes\":{\"msys64/ucrt64/bin/mingw32-make.exe\":%d}},"
        "\"mingw-w64-ucrt-x86_64-gcc\":{\"version\":\"16.2.0-6\","
        "\"notices\":[\"notices/mingw-w64-ucrt-x86_64-gcc/COPYING\"],"
        "\"package\":{\"dlls\":{\"ucrt64/bin/helper.dll\":\"digest\"}},"
        "\"file_sizes\":{\"msys64/ucrt64/bin/helper.dll\":%d,"
        "\"notices/mingw-w64-ucrt-x86_64-gcc/COPYING\":%d}}}}";
    char sized_record[1024];
    snprintf(sized_record, sizeof(sized_record), sized, 7, 6, 6);
    bundle_test_write(prereqs_root, "installed.json", sized_record);
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_OK);
    bundle_test_write(prereqs_root, "msys64/ucrt64/bin/helper.dll", "help");
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_INCOMPLETE);
    assert(tools_problem_says("msys64/ucrt64/bin/helper.dll has the wrong size"));
    assert(package_builder_load_prerequisites(fx.cli_path, &list, error, sizeof(error)));
    package_builder_mark_prerequisites_installed(&list, data_root);
    assert(list.items[0].installed && !list.items[1].installed);
    bundle_test_write(prereqs_root, "msys64/ucrt64/bin/helper.dll", "helper");
    bundle_test_write(prereqs_root, "msys64/ucrt64/bin/mingw32-make.exe", "prog");
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_INCOMPLETE);
    assert(tools_problem_says("msys64/ucrt64/bin/mingw32-make.exe has the wrong size"));
    bundle_test_write(prereqs_root, "msys64/ucrt64/bin/mingw32-make.exe", "program");
    snprintf(sized_record, sizeof(sized_record), sized, 7, 6, 60);
    bundle_test_write(prereqs_root, "installed.json", sized_record);
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_INCOMPLETE);
    assert(tools_problem_says("notices/mingw-w64-ucrt-x86_64-gcc/COPYING has the wrong size"));
    /* The same short file under a record written before sizes passes, as before. */
    bundle_test_write(prereqs_root, "msys64/ucrt64/bin/helper.dll", "help");
    bundle_test_write(prereqs_root, "installed.json",
        "{\"schema_version\":1,\"installed\":{\"cpython-embed-amd64\":{\"notices\":[]},"
        "\"mingw-w64-ucrt-x86_64-gcc\":{\"version\":\"16.2.0-6\","
        "\"notices\":[\"notices/mingw-w64-ucrt-x86_64-gcc/COPYING\"],"
        "\"package\":{\"dlls\":{\"ucrt64/bin/helper.dll\":\"digest\"}}}}}");
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_OK);
    bundle_test_write(prereqs_root, "msys64/ucrt64/bin/helper.dll", "helper");
    /* A size the download could not have written is a damaged record, which it rewrites. */
    static const char *const bad_sizes[] = { "[]", "{\"msys64/ucrt64/bin/helper.dll\":-1}",
                                             "{\"msys64/ucrt64/bin/helper.dll\":\"6\"}",
                                             "{\"msys64/ucrt64/bin/helper.dll\":6.5}" };
    for (size_t i = 0; i < sizeof(bad_sizes) / sizeof(bad_sizes[0]); ++i) {
        snprintf(sized_record, sizeof(sized_record),
                 "{\"schema_version\":1,\"installed\":{\"cpython-embed-amd64\":{\"notices\":[]},"
                 "\"mingw-w64-ucrt-x86_64-gcc\":{\"version\":\"16.2.0-6\",\"notices\":[],"
                 "\"package\":{\"dlls\":{}},\"file_sizes\":%s}}}", bad_sizes[i]);
        bundle_test_write(prereqs_root, "installed.json", sized_record);
        assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_INCOMPLETE);
        assert(tools_problem_says("installed.json is damaged: mingw-w64-ucrt-x86_64-gcc"));
    }

    /* The target really exists. Neither a sibling's notice nor a redirected
       directory under our own ID can supply this artifact's notice. */
    const char *prefix = "{\"installed\":{\"cpython-embed-amd64\":{},"
                         "\"mingw-w64-ucrt-x86_64-gcc\":{\"package\":{\"dlls\":{}},\"notices\":[";
    const char *own = "notices/mingw-w64-ucrt-x86_64-gcc";
    char record[1024];
    bundle_test_write(prereqs_root, "notices/other/COPYING", "other");
    snprintf(record, sizeof(record), "%s\"notices/other/COPYING\"]}}}", prefix);
    bundle_test_write(prereqs_root, "installed.json", record);
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_INCOMPLETE);
    snprintf(record, sizeof(record), "%s\"%s/COPYING\",\"%s/COPYING\"]}}}", prefix, own, own);
    bundle_test_write(prereqs_root, "installed.json", record);
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_INCOMPLETE);

    FILE *many = bundle_test_open(prereqs_root, "installed.json", "wb");
    fputs(prefix, many);
    for (int i = 0; i < 65; ++i) {
        snprintf(record, sizeof(record), "%s/file%d", own, i);
        bundle_test_write(prereqs_root, record, "notice");
        fprintf(many, "%s\"%s\"", i ? "," : "", record);
    }
    fputs("]}}}", many);
    assert(fclose(many) == 0);
    /* Past the player's own limit is not damage a download would repair: the download
       writes the same record again, so it is not offered. */
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_UNCHECKED);
    assert(tools_problem_says("more files than the player checks"));
    assert(g_tools_cause == PACKAGE_TOOLS_CAUSE_RECORD_UNCHECKABLE);

    char target[NATIVE_TEST_PATH_MAX];
    bundle_test_path(target, sizeof(target), prereqs_root, "notices/other");
    bundle_test_path(path, sizeof(path), prereqs_root, "notices/mingw-w64-ucrt-x86_64-gcc/link");
    tools_test_link(path, target);
    snprintf(record, sizeof(record), "%s\"%s/link/COPYING\"]}}}", prefix, own);
    bundle_test_write(prereqs_root, "installed.json", record);
    snprintf(record, sizeof(record), "%s/link/COPYING", own);
    bundle_test_path(helper, sizeof(helper), prereqs_root, record);
    assert(nk_platform_file_exists(helper));
    /* The download writes through the link, so it would find the same link again. */
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_BLOCKED);
    assert(tools_problem_says("notices/mingw-w64-ucrt-x86_64-gcc/link is a link or junction"));
    assert(nk_platform_remove_tree(path, NULL));

    /* Marking the same list again reads the record afresh: an artifact counted once
     * is not still counted after its record loses the "package" object or the
     * whole installed.json goes away. */
    bundle_test_write(prereqs_root, "installed.json",
        "{\"schema_version\": 1, \"installed\": {\n"
        " \"cpython-embed-amd64\": {\"version\": \"3.15.1\", \"size_bytes\": 100,\n"
        "  \"sha256\": \"1111111111111111111111111111111111111111111111111111111111111111\",\n"
        "  \"license\": \"PSF-2.0\", \"notices\": []},\n"
        " \"mingw-w64-ucrt-x86_64-gcc\": {\"version\": \"16.2.0-6\", \"size_bytes\": 200,\n"
        "  \"sha256\": \"2222222222222222222222222222222222222222222222222222222222222222\",\n"
        "  \"license\": \"GPL-3.0-or-later\", \"notices\": []}\n"
        "}}\n");
    package_builder_mark_prerequisites_installed(&list, data_root);
    assert(list.items[0].installed);
    assert(!list.items[1].installed);
    char installed_json[NATIVE_TEST_PATH_MAX];
    bundle_test_path(installed_json, sizeof(installed_json), prereqs_root, "installed.json");
    assert(remove(installed_json) == 0);
    package_builder_mark_prerequisites_installed(&list, data_root);
    assert(!list.items[0].installed);
    assert(!list.items[1].installed);

    /* A per-user install whose pinned list cannot be read is not reported as
     * incomplete: with no pinned artifacts there is nothing it is missing. */
    bundle_test_write(prereqs_root, "installed.json",
        "{\"schema_version\": 1, \"installed\": {}}\n");
    char missing_cli[NATIVE_TEST_PATH_MAX];
    bundle_test_path(missing_cli, sizeof(missing_cli), fx.root, "no-such-nk_cli.py");
    assert(tools_status(missing_cli, data_root) == PACKAGE_TOOLS_OK);
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_INCOMPLETE);
}

/* Take every access to path away (deny) or give back what it inherits. On Windows an
   empty, protected DACL; elsewhere mode 0. */
static bool tools_test_deny(const char *path, bool deny) {
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wide[NATIVE_TEST_PATH_MAX];
    ACL empty;
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, NATIVE_TEST_PATH_MAX) ||
        !InitializeAcl(&empty, sizeof(empty), ACL_REVISION)) return false;
    SECURITY_INFORMATION info = DACL_SECURITY_INFORMATION |
        (deny ? PROTECTED_DACL_SECURITY_INFORMATION : UNPROTECTED_DACL_SECURITY_INFORMATION);
    return SetNamedSecurityInfoW(wide, SE_FILE_OBJECT, info, NULL, NULL, &empty, NULL) ==
           ERROR_SUCCESS;
#else
    return chmod(path, deny ? 0 : 0755) == 0;
#endif
}

/* Whether the host refuses to say what path is, rather than saying it is absent: the
   condition the test needs, checked with the OS's own call. */
static bool tools_test_lookup_refused(const char *path) {
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wide[NATIVE_TEST_PATH_MAX];
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, NATIVE_TEST_PATH_MAX)) return false;
    return !GetFileAttributesExW(wide, GetFileExInfoStandard, &data) &&
           GetLastError() == ERROR_ACCESS_DENIED;
#else
    struct stat st;
    return lstat(path, &st) != 0 && errno == EACCES;
#endif
}

/* #4477: a lookup the OS refuses (access denied) says nothing about whether a file is
   there, so it never reads as missing and is never a reason to offer the download. This
   runs the platform layer's own mapping (nk_platform_win32.c, nk_platform_posix.c) on a
   folder the test makes unreadable; no seam. */
static void test_prereq_lookup_refused_is_not_missing(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest 13b: a refused lookup is not a missing tool (#4477)\n");
    BundleFixture fx;
    bundle_fixture_create(&fx, "prereq-lookup-refused");
    char data_root[NATIVE_TEST_PATH_MAX];
    char prereqs_root[NATIVE_TEST_PATH_MAX];
    bundle_test_path(data_root, sizeof(data_root), fx.root, "user-data");
    bundle_test_path(prereqs_root, sizeof(prereqs_root), data_root, "prerequisites");
    bundle_test_write(prereqs_root, "installed.json",
        "{\"schema_version\":1,\"installed\":{\"cpython-embed-amd64\":{\"notices\":[]},"
        "\"mingw-w64-ucrt-x86_64-gcc\":{\"version\":\"16.2.0-6\",\"notices\":[],"
        "\"package\":{\"dlls\":{\"ucrt64/bin/helper.dll\":\"digest\"}}}}}");
    static const char *const files[] = {
        "msys64/ucrt64/bin/helper.dll",
        "msys64/ucrt64/bin/gcc.exe",
        "msys64/ucrt64/lib/gcc/x86_64-w64-mingw32/16.2.0/cc1.exe",
        "msys64/ucrt64/lib/gcc/x86_64-w64-mingw32/16.2.0/collect2.exe",
        "msys64/ucrt64/x86_64-w64-mingw32/bin/as.exe",
        "msys64/ucrt64/x86_64-w64-mingw32/bin/ld.exe",
        "msys64/ucrt64/bin/mingw32-make.exe"
    };
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); ++i)
        bundle_test_write(prereqs_root, files[i], "tool");
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_OK);

    char bin[NATIVE_TEST_PATH_MAX];
    char dll[NATIVE_TEST_PATH_MAX];
    bundle_test_path(bin, sizeof(bin), prereqs_root, "msys64/ucrt64/bin");
    bundle_test_path(dll, sizeof(dll), prereqs_root, "msys64/ucrt64/bin/helper.dll");
    assert(tools_test_deny(bin, true));
#if defined(_WIN32) || defined(_WIN64)
    assert(tools_test_deny(dll, true));
#endif
    if (!tools_test_lookup_refused(dll)) {
        /* Root on POSIX reads past mode 0; there is nothing to refuse it. */
        puts("[PACKAGE_BUILDER_TEST] SKIP refused lookup: this account can read a folder "
             "denied to it");
    } else {
        uint64_t size = 0;
        assert(nk_platform_inspect_entry(dll, &size) == NK_ENTRY_UNKNOWN);
        assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_UNCHECKED);
        assert(tools_problem_says("msys64/ucrt64/bin/helper.dll could not be read"));
        puts("[PACKAGE_BUILDER_TEST] a refused lookup reads as unchecked, not missing PASS");
    }
#if defined(_WIN32) || defined(_WIN64)
    assert(tools_test_deny(dll, false));
#endif
    assert(tools_test_deny(bin, false));
    assert(tools_status(fx.cli_path, data_root) == PACKAGE_TOOLS_OK);
    assert(native_test_remove_tree(fx.root));
}

/* The GCC folder name is read from the pinned version the player ships with, so a pin
   it cannot read fails here rather than calling every healthy install unchecked. */
static void test_gcc_folder_reads_the_pinned_version(void) {
    char folder[48];
    assert(package_builder_gcc_version_folder("16.2.0-6", folder, sizeof(folder)) &&
           strcmp(folder, "16.2.0") == 0);
    assert(package_builder_gcc_version_folder("1~16.2.0-6", folder, sizeof(folder)) &&
           strcmp(folder, "16.2.0") == 0);
    assert(package_builder_gcc_version_folder("2:17.1.0-1", folder, sizeof(folder)) &&
           strcmp(folder, "17.1.0") == 0);
    static const char *const refused[] = {"", "-6", "16.2.0rc1-6", ".16-1", "16..2-1", "16.-1",
                                          "~16.2.0-1", "16.2.0/x-1"};
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); ++i)
        assert(!package_builder_gcc_version_folder(refused[i], folder, sizeof(folder)));
    char cli[NATIVE_TEST_PATH_MAX];
    snprintf(cli, sizeof(cli), ".%ctools%cnk_cli.py", nk_platform_path_separator(),
             nk_platform_path_separator());
    PackagePrerequisiteList list;
    char error[256];
    assert(package_builder_load_prerequisites(cli, &list, error, sizeof(error)));
    bool found = false;
    for (size_t i = 0; i < list.count; ++i) {
        if (strcmp(list.items[i].id, "mingw-w64-ucrt-x86_64-gcc") != 0) continue;
        found = true;
        assert(package_builder_gcc_version_folder(list.items[i].version, folder, sizeof(folder)));
        printf("[PACKAGE_BUILDER_TEST] pinned GCC %s keeps its programs under %s PASS\n",
               list.items[i].version, folder);
    }
    assert(found);
}

/* The build child for test_build_speed_reaches_the_child: this binary, started by
 * package_builder_start in place of Python with argv[1] "--build-speed-probe" in place of
 * nk_cli.py. It writes the arguments nk_cli.py would get, one a line, to
 * <progress file>.args, and the --build-speed it was given to <progress file>.speed, and
 * stays, that file still open, until <progress file>.release appears, so the parent can
 * read the priority it runs at. The file is complete only once the child exits, so the
 * parent reads it after that, never while the child runs. */
static int run_build_speed_probe(int argc, char *argv[]) {
    const char *speed = NULL;
    const char *progress = NULL;
    for (int i = 2; i + 1 < argc; ++i) {
        if (strcmp(argv[i], "--build-speed") == 0) speed = argv[i + 1];
        if (strcmp(argv[i], "--progress-json") == 0) progress = argv[i + 1];
    }
    if (!speed || !progress) return 2;
    char path[NK_MAX_PATH + 16];
    snprintf(path, sizeof(path), "%s.args", progress);
    FILE *f = fopen(path, "wb");
    if (!f) return 3;
    for (int i = 2; i < argc; ++i) {
        if (fputs(argv[i], f) == EOF || fputc('\n', f) == EOF) {
            fclose(f);
            return 4;
        }
    }
    if (fclose(f) != 0) return 4;
    /* The tool variables a build on the device hands nk_cli.py (#4900), one NAME=value line
       each, "(unset)" for one the child did not get. */
    if (snprintf(path, sizeof(path), "%s.env", progress) >= (int)sizeof(path)) return 3;
    f = fopen(path, "wb");
    if (!f) return 3;
    static const char *const device_variables[] = {
        "CC", "NK_MAKE", "ANDROID_SDL3_INCLUDE", "ANDROID_SDL3_TTF_INCLUDE", "ANDROID_SDL3_LIBDIR",
    };
    for (size_t i = 0; i < sizeof(device_variables) / sizeof(device_variables[0]); ++i) {
        const char *value = getenv(device_variables[i]);
        if (fprintf(f, "%s=%s\n", device_variables[i], value ? value : "(unset)") < 0) {
            fclose(f);
            return 4;
        }
    }
    if (fclose(f) != 0) return 4;
    snprintf(path, sizeof(path), "%s.speed", progress);
    f = fopen(path, "wb");
    if (!f) return 3;
    if (fputs(speed, f) == EOF) {
        fclose(f);
        return 4;
    }
    snprintf(path, sizeof(path), "%s.release", progress);
    for (int i = 0; i < 1500 && !nk_platform_file_exists(path); ++i) route_pause_ms(20);
    /* Not released within 30 s: exit 5, which the parent's exit-code check reports. */
    bool released = nk_platform_file_exists(path);
    if (fclose(f) != 0) return 4;
    return released ? 0 : 5;
}
/* Runs `child_argv` as the session's build child and polls until it has ended. */
static void run_failed_child(PackageBuildSession *session, const char *const *child_argv) {
    session->is_building = true;
    session->start_time_ms = 0;
    bool spawned = nk_platform_spawn_tool(s_self_executable, child_argv, NULL, NULL, NULL,
                                          &session->process);
    assert(spawned);
    uint64_t deadline = route_now_ms() + CHILD_END_LIMIT_MS;
    while (session->is_building && route_now_ms() < deadline) {
        package_builder_poll(session, route_now_ms());
        if (session->is_building) route_pause_ms(10);
    }
    assert(!session->is_building);
}

/* Stand in for nk_cli.py. The last command spans more than one 512-byte log
 * read, so the old fallback reported just its tail as the reason (#4202). The other
 * modes are the logs five review rounds raised against reading the log's text for a
 * full disk: genuine system disk-full errors in many shapes (a bare line, [Errno 28]
 * or [WinError 112] alone, Python's OSError with one or two file names, ld before
 * collect2's and make's trailers, a localized explanation) and look-alikes (warnings,
 * a "#error" directive, file names and cut-off quoted commands that contain the
 * words, an ignored or continuing cache error, a later different error). Since round
 * 6 the log's text decides nothing: every mode gets the generic reason unless the
 * drive is measured as nearly full (test_failed_build_reason). */
static int run_failed_build(int argc, char *argv[]) {
    for (int i = 2; i + 1 < argc; ++i) {
        if (strcmp(argv[i], "--progress-json") != 0) continue;
        FILE *progress = nk_fopen_utf8(argv[i + 1], "wb");
        if (!progress) return 2;
        fputs("{\"stage\":\"compile\",\"status\":\"START\",\"message\":\"Compiling\"}\n", progress);
        if (strcmp(argv[1], "--reported-failure") == 0) {
            fputs("{\"stage\":\"compile\",\"status\":\"FAIL\",\"message\":\"Compiler missing.\"}\n",
                  progress);
        }
        if (fclose(progress) != 0) return 2;
        if (strcmp(argv[1], "--disk-full-filename-build") == 0) {
            printf("build-tool --input %0600d -o D:\\fixture\\No space left on device\n", 1);
        } else if (strcmp(argv[1], "--disk-full-cut-tail-build") == 0) {
            /* The last 4096 bytes start exactly at the marker inside this command
               line: 23 marker bytes, 4073 blanks, no newline (#4202 round 3). */
            printf("build-tool --input %0600d --command-tail -o D:\\fixture\\"
                   "No space left on device%4073s", 1, "");
        } else {
            printf("build-tool --input %0600d --command-tail\n", 1);
        }
        if (strcmp(argv[1], "--disk-full-build") == 0) {
            fputs("No space left on device\n", stdout);
        } else if (strcmp(argv[1], "--errno-28-build") == 0) {
            /* Only the numeric marker: the reason must be normalized to the words. */
            fputs("[Errno 28]\n", stdout);
        } else if (strcmp(argv[1], "--disk-full-oserror-build") == 0) {
            fputs("OSError: [Errno 28] No space left on device: 'package.staging'\n", stdout);
        } else if (strcmp(argv[1], "--disk-full-make-build") == 0) {
            fputs("ld.exe: cannot open output file foo.exe: No space left on device\n"
                  "collect2.exe: error: ld returned 1 exit status\n"
                  "make: *** [Makefile:3: foo.exe] Error 1\n", stdout);
        } else if (strcmp(argv[1], "--disk-full-period-build") == 0) {
            fputs("cc1.exe: fatal error: foo.c: No space left on device.\n", stdout);
        } else if (strcmp(argv[1], "--disk-full-warning-build") == 0) {
            fputs("Cache write: No space left on device; bypassing cache\n"
                  "compiler: fatal error: missing.h\n", stdout);
        } else if (strcmp(argv[1], "--disk-full-warning-last-build") == 0) {
            fputs("warning: cache error: No space left on device\n", stdout);
        } else if (strcmp(argv[1], "--disk-full-error-path-build") == 0) {
            fputs("gcc: error: cannot open output file D:\\fixture\\No space left on device\n",
                  stdout);
        } else if (strcmp(argv[1], "--disk-full-winerror-build") == 0) {
            fputs("OSError: [WinError 112] There is not enough space on the disk: "
                  "'D:\\\\fixture\\\\package.staging'\n", stdout);
        } else if (strcmp(argv[1], "--disk-full-make-stop-build") == 0) {
            fputs("cp: error writing 'D:\\fixture\\cache\\x.o': No space left on device\n"
                  "mingw32-make: *** No rule to make target 'foo.c', needed by 'foo.o'.  Stop.\n",
                  stdout);
        } else if (strcmp(argv[1], "--disk-full-localized-build") == 0) {
            fputs("cp: error writing 'D:\\fixture\\cache\\x.o': No space left on device\n"
                  "cc1.exe: schwerwiegender Fehler: foo.h: Datei oder Verzeichnis nicht gefunden\n"
                  "compilation terminated.\n", stdout);
        } else if (strcmp(argv[1], "--disk-full-helper-code-build") == 0) {
            fputs("cp: error writing 'D:\\fixture\\cache\\x.o': No space left on device\n"
                  "PACKAGE_CODEGEN_FAILED: codegen stopped before the package was written\n",
                  stdout);
        } else if (strcmp(argv[1], "--disk-full-continuing-build") == 0) {
            fputs("OSError: [Errno 28] No space left on device: 'cache.tmp' -- cache disabled, "
                  "continuing\n", stdout);
        } else if (strcmp(argv[1], "--winerror-112-build") == 0) {
            /* Only the numeric Windows marker, as for [Errno 28] above. */
            fputs("[WinError 112]\n", stdout);
        } else if (strcmp(argv[1], "--disk-full-warning-name-build") == 0) {
            fputs("cp: error writing 'D:\\fixture\\warning.tmp': No space left on device\n",
                  stdout);
        } else if (strcmp(argv[1], "--disk-full-localized-winerror-build") == 0) {
            fputs("OSError: [WinError 112] Il n'y a pas assez d'espace sur le disque: "
                  "'D:\\\\fixture\\\\package.staging'\n", stdout);
        } else if (strcmp(argv[1], "--disk-full-two-names-build") == 0) {
            fputs("OSError: [Errno 28] No space left on device: 'a.staging' -> 'b.staging'\n",
                  stdout);
        } else if (strcmp(argv[1], "--disk-full-hash-error-build") == 0) {
            fputs("../buffer.c:1:2: error: #error No space left in buffer\n", stdout);
        } else if (strcmp(argv[1], "--disk-full-hash-error-phrase-build") == 0) {
            fputs("../buffer.c:1:2: error: #error No space left on device\n", stdout);
        } else if (strcmp(argv[1], "--disk-full-word-after-build") == 0) {
            fputs("ld.exe: final link failed: No space left in buffer\n", stdout);
        } else if (strcmp(argv[1], "--disk-full-ignored-build") == 0) {
            fputs("ld: undefined reference to main\n"
                  "cache: error: No space left on device (ignored)\n"
                  "make: *** [link] Error 1\n", stdout);
        } else if (strcmp(argv[1], "--disk-full-localized-warning-build") == 0) {
            fputs("ld: undefined reference to main\n"
                  "Warnung: Cache: No space left on device\n"
                  "make: *** [link] Error 1\n", stdout);
        } else if (strcmp(argv[1], "--disk-full-open-quote-build") == 0) {
            /* Cut off mid-command: the open quote holds a blank, then the phrase. */
            fputs("gcc -o \"D:\\fixture\\My No space left on device", stdout);
        } else if (strcmp(argv[1], "--disk-full-open-quote-colon-build") == 0) {
            /* As above, but a ": " and an error word inside the open quote. */
            fputs("gcc -o 'D:/fixture/error: No space left on device", stdout);
        }
        return -1;
    }
    return 2;
}

/* Run one failed-helper fixture to its end with the given disk-full limit. */
static void run_failed_build_fixture(PackageBuildSession *session, const char *mode,
                                     uint64_t disk_full_limit_bytes) {
    package_builder_init_session(session, "TEST80009", "Interrupted Build");
    session->disk_full_limit_bytes = disk_full_limit_bytes;
    assert(package_builder_start(session, s_self_executable, mode, native_test_get_root(),
                                 native_test_get_root()) == NK_OK);
    uint64_t deadline = route_now_ms() + CHILD_END_LIMIT_MS;
    while (session->is_building && route_now_ms() < deadline) {
        package_builder_poll(session, route_now_ms());
        if (session->is_building) route_pause_ms(10);
    }
    assert(!session->is_building && session->is_failed && !session->is_complete);
    assert(session->current_stage == PACKAGE_BUILD_STAGE_FAILED);
    assert(strcmp(session->current_stage_name, "compile") == 0);
#ifdef _WIN32
    assert(session->exit_code == -1);
#else
    assert(session->exit_code == 255); /* POSIX keeps the low byte. */
#endif
    FILE *log = nk_fopen_utf8(session->log_file_path, "rb");
    char line[1024];
    assert(log && fgets(line, sizeof(line), log));
    fclose(log);
    assert(strlen(line) > 512);
    if (strcmp(mode, "--disk-full-filename-build") == 0) {
        assert(strstr(line, "No space left on device") != NULL);
    } else {
        assert(strstr(line, "--command-tail") != NULL);
    }
    const char *boundary = session->failure_boundary;
    assert(strstr(boundary, "--command-tail") == NULL);
    assert(strstr(boundary, "fixture") == NULL && strstr(boundary, "cache") == NULL);
    /* The log's words never become the reason. */
    assert(strstr(boundary, "No space left") == NULL && strstr(boundary, "Errno") == NULL);
}

/* #4202 round 6: the text of the log never becomes the reason, and the free space of
 * the build's drive is measured when it fails. Every log fixture of rounds 1 to 5 runs
 * with a limit of 1 byte, which no drive with any free space is under: each one, whatever
 * its log says, gets the generic reason. With a limit no drive reaches (UINT64_MAX) the
 * same helpers are measured as nearly full, and every reason is kept as it was. */
static void test_failed_build_reason(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: failed helper keeps the command in the log\n");
    static const char *const modes[] = {
        "--interrupted-build", "--reported-failure",
        /* Rounds 1 to 5: logs that end with, or contain, disk-full words. */
        "--disk-full-build", "--errno-28-build", "--disk-full-oserror-build",
        "--disk-full-make-build", "--disk-full-period-build", "--disk-full-warning-build",
        "--disk-full-warning-last-build", "--disk-full-filename-build",
        "--disk-full-error-path-build", "--disk-full-winerror-build",
        "--disk-full-make-stop-build", "--disk-full-localized-build",
        "--disk-full-helper-code-build", "--disk-full-continuing-build",
        "--disk-full-cut-tail-build", "--winerror-112-build",
        "--disk-full-warning-name-build", "--disk-full-localized-winerror-build",
        "--disk-full-two-names-build", "--disk-full-hash-error-build",
        "--disk-full-hash-error-phrase-build", "--disk-full-word-after-build",
        "--disk-full-ignored-build", "--disk-full-localized-warning-build",
        "--disk-full-open-quote-build", "--disk-full-open-quote-colon-build"
    };
    int wrong = 0;
    for (size_t i = 0u; i < sizeof(modes) / sizeof(modes[0]); ++i) {
        PackageBuildSession session;
        run_failed_build_fixture(&session, modes[i], 1u);
        const char *boundary = session.failure_boundary;
        char expected[200];
        if (strcmp(modes[i], "--reported-failure") == 0) {
            snprintf(expected, sizeof(expected), "Compiler missing.");
        } else {
            snprintf(expected, sizeof(expected),
                     "The build helper ended unexpectedly during compile (exit %d).",
                     session.exit_code);
        }
        if (strcmp(boundary, expected) != 0 || !session.disk_free_measured ||
            session.disk_nearly_full) {
            fprintf(stderr, "  FAIL %s (drive not full): boundary \"%s\", expected \"%s\"; "
                    "measured %d, nearly full %d\n", modes[i], boundary, expected,
                    (int)session.disk_free_measured, (int)session.disk_nearly_full);
            ++wrong;
        }
        nk_remove_utf8(session.progress_file_path);
        nk_remove_utf8(session.log_file_path);
    }
    /* The same helpers on a drive measured as nearly full. */
    static const char *const full_modes[] = {
        "--interrupted-build", "--reported-failure", "--disk-full-build",
        "--disk-full-hash-error-build"
    };
    for (size_t i = 0u; i < sizeof(full_modes) / sizeof(full_modes[0]); ++i) {
        PackageBuildSession session;
        run_failed_build_fixture(&session, full_modes[i], UINT64_MAX);
        const char *boundary = session.failure_boundary;
        bool ok = session.disk_free_measured && session.disk_nearly_full;
        /* Round 7: the measurement never rewrites the reason (the card adds its own line,
           test_build_card_disk_rule in test_player_state.c), so the reason is the same
           as on a drive that is not full. */
        char expected[200];
        if (strcmp(full_modes[i], "--reported-failure") == 0) {
            snprintf(expected, sizeof(expected), "Compiler missing.");
        } else {
            snprintf(expected, sizeof(expected),
                     "The build helper ended unexpectedly during compile (exit %d).",
                     session.exit_code);
        }
        ok = ok && strcmp(boundary, expected) == 0;
        if (!ok) {
            fprintf(stderr, "  FAIL %s (drive nearly full): boundary \"%s\"; measured %d, "
                    "nearly full %d\n", full_modes[i], boundary,
                    (int)session.disk_free_measured, (int)session.disk_nearly_full);
            ++wrong;
        }
        nk_remove_utf8(session.progress_file_path);
        nk_remove_utf8(session.log_file_path);
    }
    /* No limit set: the stated one, PACKAGE_BUILD_DISK_FULL_LIMIT_BYTES, decides. */
    {
        PackageBuildSession session;
        run_failed_build_fixture(&session, "--interrupted-build", 0u);
        if (!session.disk_free_measured ||
            session.disk_nearly_full !=
                (session.disk_free_bytes < (uint64_t)PACKAGE_BUILD_DISK_FULL_LIMIT_BYTES)) {
            fprintf(stderr, "  FAIL default limit: free %llu, nearly full %d\n",
                    (unsigned long long)session.disk_free_bytes, (int)session.disk_nearly_full);
            ++wrong;
        }
        nk_remove_utf8(session.progress_file_path);
        nk_remove_utf8(session.log_file_path);
    }
    assert(wrong == 0);
}

/* Stand in for nk_cli.py for the round-7 reuse check: one progress line (the mode's),
 * then the mode's exit status. */
static int run_one_event_build(int argc, char *argv[]) {
    const char *line = NULL;
    int status = 0;
    if (strcmp(argv[1], "--typed-disk-full-build") == 0) {
        line = "{\"stage\":\"package\",\"status\":\"FAIL\",\"message\":\"PACKAGE_DISK_FULL: "
               "The package needs at least 8 bytes for its files; 7 bytes are free.\","
               "\"code\":\"PACKAGE_DISK_FULL\"}\n";
        status = 1;
    } else if (strcmp(argv[1], "--pass-then-exit-three-build") == 0) {
        line = "{\"stage\":\"package\",\"status\":\"PASS\",\"message\":\"Package ready.\"}\n";
        status = 3;
    } else {
        return 2;
    }
    for (int i = 2; i + 1 < argc; ++i) {
        if (strcmp(argv[i], "--progress-json") != 0) continue;
        FILE *progress = nk_fopen_utf8(argv[i + 1], "wb");
        if (!progress) return 2;
        fputs(line, progress);
        return fclose(progress) == 0 ? status : 2;
    }
    return 2;
}

static void run_session_to_end(PackageBuildSession *session, const char *mode) {
    assert(package_builder_start(session, s_self_executable, mode, native_test_get_root(),
                                 native_test_get_root()) == NK_OK);
    uint64_t deadline = route_now_ms() + CHILD_END_LIMIT_MS;
    while (session->is_building && route_now_ms() < deadline) {
        package_builder_poll(session, route_now_ms());
        if (session->is_building) route_pause_ms(10);
    }
    assert(!session->is_building);
}

/* #4530 and #4202: only a FAIL event supplies a reason. The same long UTF-8 text
 * in the log alone must leave the exact unexpected-exit message. With an event,
 * keep the reason whole or end it at a character with an ellipsis. */
static void test_failed_exit_reason_comes_from_progress(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: a failed exit keeps the progress reason only\n");
    assert(s_self_executable && s_self_executable[0]);
    const char *child_argv[] = { s_self_executable, "--child-exit-three", NULL };
    static char reason[600];
    static char longer[PACKAGE_BUILD_MESSAGE_LEN + 400];
    size_t used = (size_t)snprintf(reason, sizeof(reason), "[compile] FAIL: ");
    while (used < 510u) {
        reason[used] = (char)('0' + (int)(used % 10u));
        ++used;
    }
    memcpy(reason + used, "\xC3\xA9TAIL", 7u);   /* the e-acute across the old 511-byte read */
    used += 6u;
    assert(strlen(reason) == used && used == 516u && whole_utf8(reason));
    used = (size_t)snprintf(longer, sizeof(longer), "LONG_START ");
    while (used + 3u < sizeof(longer)) {
        memcpy(longer + used, "\xE2\x82\xAC", 3u);  /* a euro sign, three bytes each */
        used += 3u;
    }
    longer[used] = '\0';
    assert(used > PACKAGE_BUILD_MESSAGE_LEN && whole_utf8(longer));

    /* What a helper that exits 3 and says nothing is told: the log's text must change
     * none of it. The closing words are the production code's to choose (#4883 drops
     * "Run setup again to continue."), so the test pins the part that names the stage and
     * the exit code and compares every log-only case with this one. */
    static char generic[PACKAGE_BUILD_MESSAGE_LEN];
    {
        static const char head[] =
            "The build helper ended unexpectedly during the build (exit 3).";
        PackageBuildSession quiet;
        package_builder_init_session(&quiet, "TEST80012", "Failed Exit Quiet Fixture");
        run_failed_child(&quiet, child_argv);
        assert(quiet.exit_code == 3 && quiet.is_failed);
        assert(strncmp(quiet.failure_boundary, head, sizeof(head) - 1u) == 0);
        assert(strlen(quiet.failure_boundary) < sizeof(generic));
        snprintf(generic, sizeof(generic), "%s", quiet.failure_boundary);
    }

    for (int round = 0; round < 2; ++round) {
        const char *last = round == 0 ? reason : longer;
        PackageBuildSession session;
        package_builder_init_session(&session, "TEST80012", "Failed Exit Log Fixture");
        int n = snprintf(session.log_file_path, sizeof(session.log_file_path),
                         "%s%cfailed-exit-%d.log", native_test_get_root(),
                         nk_platform_path_separator(), round);
        assert(n > 0 && (size_t)n < sizeof(session.log_file_path));
        FILE *log = nk_fopen_utf8(session.log_file_path, "wb");
        assert(log != NULL);
        fputs("[preflight] PASS: an earlier line\r\n", log);
        fputs(last, log);
        fputs("\r\n\r\n\n", log);   /* the empty lines after it are not the reason */
        assert(fclose(log) == 0);
        run_failed_child(&session, child_argv);
        assert(session.exit_code == 3 && session.is_failed);
        assert(strcmp(session.failure_boundary, generic) == 0);

        (void)nk_remove_utf8(session.log_file_path);
        package_builder_init_session(&session, "TEST80012", "Failed Exit Progress Fixture");
        n = snprintf(session.progress_file_path, sizeof(session.progress_file_path),
                     "%s%cfailed-exit-%d.jsonl", native_test_get_root(),
                     nk_platform_path_separator(), round);
        assert(n > 0 && (size_t)n < sizeof(session.progress_file_path));
        FILE *progress = nk_fopen_utf8(session.progress_file_path, "wb");
        assert(progress != NULL);
        fprintf(progress, "{\"stage\":\"compile\",\"status\":\"FAIL\",\"message\":\"%s\"}\n", last);
        assert(fclose(progress) == 0);
        run_failed_child(&session, child_argv);
        assert(session.exit_code == 3);
        assert(session.is_failed);
        assert(whole_utf8(session.failure_boundary));
        if (round == 0) {
            if (strcmp(session.failure_boundary, reason) != 0) {
                fprintf(stderr, "failed exit reason: %s\n", session.failure_boundary);
            }
            assert(strcmp(session.failure_boundary, reason) == 0);
        } else {
            size_t len = strlen(session.failure_boundary);
            assert(len > 1000u && len < PACKAGE_BUILD_MESSAGE_LEN);
            assert(strncmp(session.failure_boundary, "LONG_START ", 11u) == 0);
            assert(len >= 3u && strcmp(session.failure_boundary + len - 3u, "\xE2\x80\xA6") == 0);
            assert(strncmp(session.failure_boundary, longer, len - 3u) == 0);
        }
        (void)nk_remove_utf8(session.progress_file_path);
    }
}

/* #4202 round 7: a reused session starts without the previous run's reason or code. A
 * helper failing with the driver's typed disk-full code, then in the same session one
 * that reports the package PASS and exits 3: the second reason is its own, and no code
 * is left to make its card the disk-full card. */
static void test_reused_session_forgets_the_last_failure(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: a reused session forgets the last failure\n");
    PackageBuildSession session;
    package_builder_init_session(&session, "TEST80010", "Reused Failure");
    session.disk_full_limit_bytes = 1u;
    run_session_to_end(&session, "--typed-disk-full-build");
    assert(session.is_failed && session.exit_code == 1);
    assert(strcmp(session.failure_code, "PACKAGE_DISK_FULL") == 0);
    assert(strncmp(session.failure_boundary, "PACKAGE_DISK_FULL: ", 19u) == 0);

    run_session_to_end(&session, "--pass-then-exit-three-build");
    assert(session.is_failed && !session.is_complete && session.exit_code == 3);
    assert(strstr(session.failure_boundary, "Run setup") == NULL);
    if (strcmp(session.failure_boundary,
               "The build helper ended unexpectedly during package (exit 3).") != 0 ||
        session.failure_code[0]) {
        fprintf(stderr, "  FAIL reused session: reason \"%s\", code \"%s\"\n",
                session.failure_boundary, session.failure_code);
        assert(!"a reused session keeps no earlier reason or code");
    }
    nk_remove_utf8(session.progress_file_path);
    nk_remove_utf8(session.log_file_path);
}

/* #4202 round 7: the failure code is read from the FAIL event's "code" only: never from
 * the message, quoted or leading, and never from an event that reports no failure. */
static void test_failure_code_is_typed(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: the failure code is the event's typed code\n");
    static const struct { const char *line; const char *code; } cases[] = {
        {"{\"stage\":\"package\",\"status\":\"FAIL\",\"message\":\"x\","
         "\"code\":\"PACKAGE_DISK_FULL\"}", "PACKAGE_DISK_FULL"},
        {"{\"stage\":\"compile\",\"status\":\"FAIL\",\"message\":\"PACKAGE_BUILD_FAILED: "
         "../tag.c:1:2: error: #error PACKAGE_DISK_FULL: deliberate test (exit code 2)\"}", ""},
        {"{\"stage\":\"package\",\"status\":\"FAIL\",\"message\":\"PACKAGE_DISK_FULL: x\"}", ""},
        {"{\"stage\":\"package\",\"status\":\"START\",\"message\":\"x\","
         "\"code\":\"PACKAGE_DISK_FULL\"}", ""},
    };
    for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        PackageBuildSession session;
        package_builder_init_session(&session, "TEST80011", "Typed Code");
        PackageProgressEvent event;
        assert(package_builder_parse_progress_line(cases[i].line, strlen(cases[i].line),
                                                   &event));
        package_builder_apply_event(&session, &event);
        if (strcmp(session.failure_code, cases[i].code) != 0) {
            fprintf(stderr, "  FAIL %s: code \"%s\"\n", cases[i].line, session.failure_code);
            assert(!"the failure code is the FAIL event's typed code only");
        }
    }
    /* A later FAIL without a code names none, whatever came before. */
    PackageBuildSession session;
    package_builder_init_session(&session, "TEST80011", "Typed Code");
    snprintf(session.failure_code, sizeof(session.failure_code), "PACKAGE_DISK_FULL");
    PackageProgressEvent event;
    static const char plain[] = "{\"stage\":\"compile\",\"status\":\"FAIL\",\"message\":\"y\"}";
    assert(package_builder_parse_progress_line(plain, strlen(plain), &event));
    package_builder_apply_event(&session, &event);
    assert(session.failure_code[0] == '\0');
}

/* Audit 2026-11-17: nk_cli.py reports the package PASS line before it has finished (it
 * still records the title's input identity and closes its reporter), and the child can
 * still fail after it. The session then ended both complete and failed, and the launcher's
 * completion branch, which read is_complete alone, adopted the build while the failure card
 * opened too. Failing before: is_complete stayed set after the non-zero exit. Complete now
 * means the PASS line and a clean exit. The child is this test binary with --child-exit-three. */
static void test_pass_then_failed_exit_is_not_complete(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: package PASS then a failed exit\n");
    assert(s_self_executable && s_self_executable[0]);
    const char *child_argv[] = { s_self_executable, "--child-exit-three", NULL };

    PackageBuildSession session;
    package_builder_init_session(&session, "TEST80007", "Pass Then Fail Fixture");
    int n = snprintf(session.progress_file_path, sizeof(session.progress_file_path),
                     "%s%cpass-then-fail.progress", native_test_get_root(),
                     nk_platform_path_separator());
    assert(n > 0 && (size_t)n < sizeof(session.progress_file_path));
    FILE *progress = nk_fopen_utf8(session.progress_file_path, "wb");
    assert(progress != NULL);
    fputs("{\"stage\": \"package\", \"status\": \"PASS\", "
          "\"message\": \"Runtime package cached\"}\n", progress);
    fclose(progress);
    session.is_building = true;
    session.start_time_ms = 0;
    bool spawned = nk_platform_spawn_tool(s_self_executable, child_argv, NULL, NULL,
                                          NULL, &session.process);
    assert(spawned);

    uint64_t deadline = route_now_ms() + CHILD_END_LIMIT_MS;
    while (session.is_building && route_now_ms() < deadline) {
        package_builder_poll(&session, route_now_ms());
        if (session.is_building) route_pause_ms(10);
    }
    assert(!session.is_building);
    assert(session.exit_code == 3);
    assert(session.is_failed);
    assert(!session.is_complete);
    assert(session.current_stage == PACKAGE_BUILD_STAGE_FAILED);
    assert(strstr(session.failure_boundary, "during package (exit 3)") != NULL);
    (void)nk_remove_utf8(session.progress_file_path);
}

/* Audit 2026-11-17: the build tools' fetch runs on the build session, and its
 * install-complete event was read as a package PASS. When the build that follows the
 * install stopped in its own preflight (before it reset the session), the launcher's
 * completion branch took the fetch for a finished build of the title. Failing before:
 * is_complete was set by install-complete. The install is now its own result, and a
 * clean exit after it is not a failure. The child is this test binary with
 * --child-exit-zero. */
static void test_install_complete_is_not_a_package_build(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: build tools install-complete is no package PASS\n");
    assert(s_self_executable && s_self_executable[0]);
    const char *child_argv[] = { s_self_executable, "--child-exit-zero", NULL };

    PackageBuildSession session;
    package_builder_init_session(&session, "TEST80008", "Build Tools Fixture");
    int n = snprintf(session.progress_file_path, sizeof(session.progress_file_path),
                     "%s%cinstall-complete.progress", native_test_get_root(),
                     nk_platform_path_separator());
    assert(n > 0 && (size_t)n < sizeof(session.progress_file_path));
    FILE *progress = nk_fopen_utf8(session.progress_file_path, "wb");
    assert(progress != NULL);
    fputs("{\"event\": \"install-complete\"}\n", progress);
    fclose(progress);
    session.is_building = true;
    session.start_time_ms = 0;
    bool spawned = nk_platform_spawn_tool(s_self_executable, child_argv, NULL, NULL,
                                          NULL, &session.process);
    assert(spawned);

    uint64_t deadline = route_now_ms() + CHILD_END_LIMIT_MS;
    while (session.is_building && route_now_ms() < deadline) {
        package_builder_poll(&session, route_now_ms());
        if (session.is_building) route_pause_ms(10);
    }
    assert(!session.is_building);
    assert(session.exit_code == 0);
    assert(session.prerequisite_install_complete);
    assert(!session.is_complete);
    assert(!session.is_failed);
    assert(session.current_stage != PACKAGE_BUILD_STAGE_COMPLETE);
    (void)nk_remove_utf8(session.progress_file_path);
}

#if defined(_WIN32) || defined(_WIN64)
static DWORD WINAPI wait_for_release(void *context) {
    WaitForSingleObject((HANDLE)context, INFINITE);
    return 0;
}

/* Audit 2026-11-17: a second Python install started on a session whose worker was still
 * running zeroed the session under it, lost its handle, and set two workers on one
 * python.pending folder. Failing before: start wiped the session and returned true. A
 * running worker now refuses the start; a finished one is joined, then the start goes
 * ahead. The item has no size, so the new worker stops at its manifest check offline. */
static void test_bootstrap_start_refuses_a_running_worker(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: Python install refuses a session in use\n");
    PackagePrerequisite item;
    memset(&item, 0, sizeof(item));
    snprintf(item.id, sizeof(item.id), "cpython-embed-amd64");
    snprintf(item.filename, sizeof(item.filename), "python-embed.zip");

    static PackageBootstrapSession session;
    memset(&session, 0, sizeof(session));
    HANDLE release = CreateEventA(NULL, TRUE, FALSE, NULL);
    assert(release != NULL);
    HANDLE worker = CreateThread(NULL, 0, wait_for_release, release, 0, NULL);
    assert(worker != NULL);
    session.thread_handle = worker;
    snprintf(session.staging_path, sizeof(session.staging_path), "worker-in-use");

    assert(!package_builder_bootstrap_python_start(&session, &item, native_test_get_root()));
    assert(session.thread_handle == worker);
    assert(strcmp(session.staging_path, "worker-in-use") == 0);

    /* Audit 2026-11-17: poll copied the worker's result strings before done was set,
     * while the worker could be writing them. Failing before: a poll of the running
     * worker returned the half-written code and message. They are read only once the
     * worker has published done. */
    {
        snprintf(session.error_code, sizeof(session.error_code), "IN_PROGRESS_WRITE");
        snprintf(session.error_message, sizeof(session.error_message), "partial");
        bool running_finished = true;
        char running_code[48] = "x";
        char running_message[64] = "x";
        assert(package_builder_bootstrap_python_poll(&session, NULL, &running_finished, NULL,
                                                     running_code, sizeof(running_code),
                                                     running_message,
                                                     sizeof(running_message)));
        assert(!running_finished);
        assert(running_code[0] == '\0');
        assert(running_message[0] == '\0');
        session.error_code[0] = '\0';
        session.error_message[0] = '\0';
    }

    /* The worker finishes; the next start joins it and runs a new one. */
    assert(SetEvent(release));
    assert(WaitForSingleObject(worker, 30000) == WAIT_OBJECT_0);
    session.done = 1;
    assert(package_builder_bootstrap_python_start(&session, &item, native_test_get_root()));
    /* (Windows may hand the closed handle's value to the new thread.) */
    assert(session.thread_handle != NULL);

    bool finished = false;
    bool succeeded = true;
    char code[48] = "";
    char message[512] = "";
    uint64_t deadline = route_now_ms() + CHILD_END_LIMIT_MS;
    while (!finished && route_now_ms() < deadline) {
        assert(package_builder_bootstrap_python_poll(&session, NULL, &finished, &succeeded,
                                                     code, sizeof(code),
                                                     message, sizeof(message)));
        if (!finished) route_pause_ms(10);
    }
    assert(finished && !succeeded);
    package_builder_bootstrap_python_close(&session);
    assert(session.thread_handle == NULL);
    CloseHandle(release);
}
#endif

/* Settings > Build speed reaches the build child: nk_cli.py gets --build-speed with the
 * setting's key, and a Background child runs below normal while Balanced keeps the
 * player's priority. */
/* Audit 2026-11-17: the player's shutdown waits for a cancelled build tools download with
 * nk_platform_wait_process between polls. When the child exits inside that wait, the wait
 * reaps it and clears process.is_active. Failing before: the next poll returned at the
 * is_active check, so is_building never cleared and the shutdown loop spun forever. A
 * child some other caller already reaped now ends the session like any other exit. */
static void test_poll_ends_a_session_whose_child_was_already_reaped(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: a child reaped by a wait ends the session\n");
    assert(s_self_executable && s_self_executable[0]);
    const char *child_argv[] = { s_self_executable, "--child-exit-zero", NULL };

    PackageBuildSession session;
    package_builder_init_session(&session, "TEST80006", "Reaped Child Fixture");
    session.is_building = true;
    session.start_time_ms = 0;
    bool spawned = nk_platform_spawn_tool(s_self_executable, child_argv, NULL, NULL,
                                          NULL, &session.process);
    assert(spawned);
    /* The shutdown loop's wait: it returns once the child has exited, reaping it. */
    int waited = nk_platform_wait_process(&session.process, 30000);
    assert(waited == 0);
    assert(!session.process.is_active);

    package_builder_poll(&session, route_now_ms());
    assert(!session.is_building);
    assert(session.is_failed);   /* a clean exit without a package event is a failure */
    assert(session.current_stage == PACKAGE_BUILD_STAGE_FAILED);
    assert(session.process.native_handle == NULL);
}

/* The children below wait for their release file this long at most, so one whose
 * test failed before releasing it does not outlive the run for long. */
#define CHILD_RELEASE_WAIT_MS 60000

static bool wait_for_path(const char *path, int timeout_ms) {
    for (int waited = 0; waited < timeout_ms; waited += 20) {
        if (nk_platform_file_exists(path)) return true;
        route_pause_ms(20);
    }
    return nk_platform_file_exists(path);
}

static bool touch_path(const char *path) {
    FILE *file = fopen(path, "wb");
    return file != NULL && fclose(file) == 0;
}

static int child_wait_for_release(const char *ready, const char *release) {
    if (!touch_path(ready)) return 5;
    return wait_for_path(release, CHILD_RELEASE_WAIT_MS) ? 0 : 6;
}

/* Child of test_remove_tools_refuses_a_build_lock_held_elsewhere: takes the build lock the
 * way nk_cli.py's _try_lock_file does (fcntl.flock LOCK_EX|LOCK_NB on POSIX; msvcrt.locking
 * LK_NBLCK on byte 0 on Windows) and holds it until released. */
static int run_child_hold_build_lock(const char *lock_path, const char *ready,
                                     const char *release) {
#if defined(_WIN32) || defined(_WIN64)
    wchar_t wide[NK_MAX_PATH];
    if (!MultiByteToWideChar(CP_UTF8, 0, lock_path, -1, wide, NK_MAX_PATH)) return 3;
    int fd = _wopen(wide, _O_RDWR | _O_CREAT | _O_APPEND | _O_BINARY | _O_NOINHERIT,
                    _S_IREAD | _S_IWRITE);
    if (fd < 0) return 4;
    if (_lseek(fd, 0, SEEK_SET) != 0 || _locking(fd, _LK_NBLCK, 1) != 0) return 5;
#else
    int fd = open(lock_path, O_RDWR | O_CREAT | O_APPEND, 0600);
    if (fd < 0) return 4;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) return 5;
#endif
    /* The lock goes with the process, as a build's does. */
    return child_wait_for_release(ready, release);
}

#if !defined(_WIN32) && !defined(_WIN64) && !defined(__ANDROID__)
/* Child of test_cancel_keeps_a_build_that_has_not_ended: waits for its release. The test names
 * it to the platform's seam (nk_platform_test_set_unstoppable), so no stop reaches it and it
 * outlives the terminate wait, as a build stuck in the kernel does. */
static int run_child_outlive_stop(const char *ready, const char *release) {
    return child_wait_for_release(ready, release);
}

/* #4456: a cancel whose process had not ended after the terminate wait cleared is_building
 * and closed the handle, so the removal guard let the tools go while the build ran on.
 * Failing before: stop_pending stayed false after the cancel (and POSIX reported the
 * surviving child as ended). The session now keeps the handle, refuses a new start, and
 * the poll reaps the child once it ends without waiting for it. */
static void test_cancel_keeps_a_build_that_has_not_ended(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: a cancelled build that has not ended is kept\n");
    char ready[NK_MAX_PATH];
    char release[NK_MAX_PATH];
    const char *root = native_test_get_root();
    char sep = nk_platform_path_separator();
    int n;
    assert(s_self_executable && s_self_executable[0] && root && root[0]);
    n = snprintf(ready, sizeof(ready), "%s%cleave-group.ready", root, sep);
    assert(n > 0 && (size_t)n < sizeof(ready));
    n = snprintf(release, sizeof(release), "%s%cleave-group.release", root, sep);
    assert(n > 0 && (size_t)n < sizeof(release));
    (void)remove(ready);
    (void)remove(release);
    const char *child_argv[] = { s_self_executable, "--child-outlive-stop", ready, release, NULL };

    PackageBuildSession session;
    package_builder_init_session(&session, "TEST80012", "Unending Cancel Fixture");
    assert(nk_platform_spawn_tool(s_self_executable, child_argv, NULL, NULL, NULL,
                                  &session.process));
    session.is_building = true;
    const int pid = session.process.process_id;
    assert(pid > 0);
    assert(wait_for_path(ready, 10000));

    nk_platform_test_set_unstoppable(pid);
    package_builder_cancel(&session);
    assert(session.is_cancelled);
    assert(!session.is_building);
    assert(session.current_stage == PACKAGE_BUILD_STAGE_CANCELLED);
    assert(session.stop_pending);
    assert(session.process.is_active);
    assert(session.process.process_id == pid);
    assert(kill((pid_t)pid, 0) == 0);
    /* A new start would reset the session over the live handle. */
    assert(package_builder_start(&session, "nk-no-such-python", "nk-no-such-cli", root, root) ==
           NK_ERROR_ALREADY_EXISTS);
    assert(session.stop_pending && session.process.process_id == pid);

    /* The poll does not wait for it. */
    uint64_t before = route_now_ms();
    package_builder_poll(&session, before);
    assert(route_now_ms() - before < 1000u);
    assert(session.stop_pending && session.process.is_active);
    /* #5921: it is alive for whoever asks, and a wait that lasts is told apart. */
    assert(package_builder_is_alive(&session) && !session.stop_overdue);
    package_builder_poll(&session, before + PACKAGE_BUILD_STOP_OVERDUE_MS - 1u);
    assert(!session.stop_overdue);
    package_builder_poll(&session, before + PACKAGE_BUILD_STOP_OVERDUE_MS);
    assert(session.stop_overdue && session.stop_pending);

    assert(touch_path(release));
    uint64_t deadline = route_now_ms() + CHILD_END_LIMIT_MS;
    while (session.stop_pending && route_now_ms() < deadline) {
        route_pause_ms(20);
        package_builder_poll(&session, route_now_ms());
    }
    nk_platform_test_set_unstoppable(0);
    assert(!session.stop_pending && !session.stop_overdue);
    assert(!package_builder_is_alive(&session));
    assert(session.process.native_handle == NULL && !session.process.is_active);
    assert(session.is_cancelled && !session.is_failed && !session.is_building);
    assert(session.current_stage == PACKAGE_BUILD_STAGE_CANCELLED);
    /* Reaped, not left a zombie: kill finds no such process. */
    errno = 0;
    assert(kill((pid_t)pid, 0) != 0 && errno == ESRCH);
    (void)remove(ready);
    (void)remove(release);
}
#endif

#if defined(NK_TB_HAS_KILL_WRAP)
/* #4613: when the host refused the terminate's SIGTERM with any error but ESRCH, the POSIX
 * terminate cleared is_active without seeing the build end, so the cancel closed the handle
 * and stop_pending stayed false: a new start (and Remove build tools, which reads the same
 * flag) was no longer refused while the build ran on. Failing before: stop_pending is false
 * after the cancel. The refusal is now reported by name and the handle is kept until the
 * poll reaps the child. */
static void test_cancel_keeps_a_build_whose_stop_was_refused(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: a cancelled build whose stop was refused is kept\n");
    char ready[NK_MAX_PATH];
    char release[NK_MAX_PATH];
    char log_path[NK_MAX_PATH];
    const char *root = native_test_get_root();
    char sep = nk_platform_path_separator();
    int n;
    assert(s_self_executable && s_self_executable[0] && root && root[0]);
    n = snprintf(ready, sizeof(ready), "%s%crefused-stop.ready", root, sep);
    assert(n > 0 && (size_t)n < sizeof(ready));
    n = snprintf(release, sizeof(release), "%s%crefused-stop.release", root, sep);
    assert(n > 0 && (size_t)n < sizeof(release));
    n = snprintf(log_path, sizeof(log_path), "%s%crefused-stop.stderr", root, sep);
    assert(n > 0 && (size_t)n < sizeof(log_path));
    (void)remove(ready);
    (void)remove(release);
    (void)remove(log_path);
    const char *child_argv[] = { s_self_executable, "--child-wait-for-release", ready, release,
                                 NULL };

    PackageBuildSession session;
    package_builder_init_session(&session, "TEST80013", "Refused Stop Fixture");
    assert(nk_platform_spawn_tool(s_self_executable, child_argv, NULL, NULL, NULL,
                                  &session.process));
    session.is_building = true;
    const int pid = session.process.process_id;
    assert(pid > 0);
    assert(wait_for_path(ready, 10000));

    /* The cancel's report goes to stderr; keep it in a file to read the name back. */
    fflush(stderr);
    int saved_stderr = dup(STDERR_FILENO);
    assert(saved_stderr >= 0);
    int log_fd = open(log_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(log_fd >= 0);
    assert(dup2(log_fd, STDERR_FILENO) == STDERR_FILENO);
    close(log_fd);
    s_kill_refuse_term_group = (pid_t)pid;
    s_kill_refused = 0;
    package_builder_cancel(&session);
    s_kill_refuse_term_group = 0;
    fflush(stderr);
    assert(dup2(saved_stderr, STDERR_FILENO) == STDERR_FILENO);
    close(saved_stderr);

    assert(s_kill_refused == 1);
    assert(session.is_cancelled);
    assert(!session.is_building);
    assert(session.current_stage == PACKAGE_BUILD_STAGE_CANCELLED);
    assert(session.stop_pending);
    assert(session.process.is_active);
    assert(session.process.process_id == pid);
    assert(kill((pid_t)pid, 0) == 0);
    char log_text[1024];
    FILE *log_file = fopen(log_path, "rb");
    assert(log_file != NULL);
    size_t log_len = fread(log_text, 1, sizeof(log_text) - 1u, log_file);
    fclose(log_file);
    log_text[log_len] = '\0';
    assert(strstr(log_text, "PROCESS_STOP_REFUSED") != NULL);
    /* A new start would reset the session over the live handle. */
    assert(package_builder_start(&session, "nk-no-such-python", "nk-no-such-cli", root, root) ==
           NK_ERROR_ALREADY_EXISTS);
    assert(session.stop_pending && session.process.process_id == pid);

    assert(touch_path(release));
    uint64_t deadline = route_now_ms() + CHILD_END_LIMIT_MS;
    while (session.stop_pending && route_now_ms() < deadline) {
        route_pause_ms(20);
        package_builder_poll(&session, route_now_ms());
    }
    assert(!session.stop_pending);
    assert(session.process.native_handle == NULL && !session.process.is_active);
    assert(session.is_cancelled && !session.is_failed && !session.is_building);
    errno = 0;
    assert(kill((pid_t)pid, 0) != 0 && errno == ESRCH);
    (void)remove(ready);
    (void)remove(release);
    (void)remove(log_path);
}

/* A host that refuses the request to end and not the forced close: the stop went no further
 * than the refused SIGTERM, so the build ran on though SIGKILL would have ended it. Failing
 * before: stop_pending is true after the cancel and the child lives. The forced close comes no
 * earlier for it than for any other build: after the two seconds the request has. */
static void test_cancel_ends_a_build_whose_request_was_refused(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: a cancelled build whose request to end was refused "
           "is ended by the forced close\n");
    char ready[NK_MAX_PATH];
    char release[NK_MAX_PATH];
    const char *root = native_test_get_root();
    char sep = nk_platform_path_separator();
    int n;
    assert(s_self_executable && s_self_executable[0] && root && root[0]);
    n = snprintf(ready, sizeof(ready), "%s%crefused-request.ready", root, sep);
    assert(n > 0 && (size_t)n < sizeof(ready));
    n = snprintf(release, sizeof(release), "%s%crefused-request.release", root, sep);
    assert(n > 0 && (size_t)n < sizeof(release));
    (void)remove(ready);
    (void)remove(release);
    const char *child_argv[] = { s_self_executable, "--child-wait-for-release", ready, release,
                                 NULL };

    PackageBuildSession session;
    package_builder_init_session(&session, "TEST80014", "Refused Request Fixture");
    assert(nk_platform_spawn_tool(s_self_executable, child_argv, NULL, NULL, NULL,
                                  &session.process));
    session.is_building = true;
    const int pid = session.process.process_id;
    assert(pid > 0);
    assert(wait_for_path(ready, 10000));

    s_kill_refuse_term_group = (pid_t)pid;
    s_kill_let_sigkill_through = true;
    s_kill_refused = 0;
    const uint64_t before = route_now_ms();
    package_builder_cancel(&session);
    const uint64_t took = route_now_ms() - before;
    s_kill_refuse_term_group = 0;
    s_kill_let_sigkill_through = false;

    assert(s_kill_refused == 1);
    assert(session.is_cancelled && !session.is_building);
    assert(!session.stop_pending);
    assert(session.process.native_handle == NULL && !session.process.is_active);
    assert(took >= 1900u);
    errno = 0;
    assert(kill((pid_t)pid, 0) != 0 && errno == ESRCH);
    (void)remove(ready);
    (void)remove(release);
}
#endif

/* Makes an existing file refuse a write open (read-only on Windows, mode 0 elsewhere) and
 * undoes it through the handle it opened, never by name again, so the file put back is
 * the one changed. */
typedef struct {
#if defined(_WIN32) || defined(_WIN64)
    HANDLE handle;
#else
    int fd;
#endif
    bool changed;
} WriteDenyFixture;

#if defined(_WIN32) || defined(_WIN64)
static bool write_deny_set_attributes(HANDLE handle, DWORD attributes) {
    FILE_BASIC_INFO info;
    memset(&info, 0, sizeof(info)); /* zero times are left as they are */
    info.FileAttributes = attributes;
    return SetFileInformationByHandle(handle, FileBasicInfo, &info, sizeof(info)) != 0;
}
#endif

static bool write_deny_begin(WriteDenyFixture *fixture, const char *path) {
    fixture->changed = false;
#if defined(_WIN32) || defined(_WIN64)
    wchar_t wide[NK_MAX_PATH];
    fixture->handle = INVALID_HANDLE_VALUE;
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, NK_MAX_PATH)) return false;
    fixture->handle = CreateFileW(wide, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                  OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (fixture->handle == INVALID_HANDLE_VALUE) return false;
    fixture->changed = write_deny_set_attributes(fixture->handle, FILE_ATTRIBUTE_READONLY);
#else
    fixture->fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fixture->fd < 0) return false;
    fixture->changed = fchmod(fixture->fd, 0) == 0;
#endif
    return fixture->changed;
}

static bool write_deny_end(WriteDenyFixture *fixture) {
    bool ok = true;
#if defined(_WIN32) || defined(_WIN64)
    if (fixture->handle == INVALID_HANDLE_VALUE) return true;
    if (fixture->changed) ok = write_deny_set_attributes(fixture->handle, FILE_ATTRIBUTE_NORMAL);
    ok = CloseHandle(fixture->handle) != 0 && ok;
    fixture->handle = INVALID_HANDLE_VALUE;
#else
    if (fixture->fd < 0) return true;
    if (fixture->changed) ok = fchmod(fixture->fd, S_IRUSR | S_IWUSR) == 0;
    ok = close(fixture->fd) == 0 && ok;
    fixture->fd = -1;
#endif
    fixture->changed = false;
    return ok;
}

/* #4456: a build in another process (--prepare skips the single-instance lock) holds
 * <data>/locks/build-package-<DISC>.lock. Failing before: the removal deleted the tools
 * under it. It now refuses with TOOLS_IN_USE and names the disc, and a lock file whose
 * holder has ended does not block. */
static void test_remove_tools_refuses_a_build_lock_held_elsewhere(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: tool removal refuses a build lock held elsewhere\n");
    char data_root[NK_MAX_PATH];
    char prerequisites_root[NK_MAX_PATH];
    char marker[NK_MAX_PATH];
    char locks_dir[NK_MAX_PATH];
    char lock_path[NK_MAX_PATH];
    char ready[NK_MAX_PATH];
    char release[NK_MAX_PATH];
    char code[48];
    char message[512];
    const char *root = native_test_get_root();
    char sep = nk_platform_path_separator();
    int n;
    assert(s_self_executable && s_self_executable[0] && root && root[0]);
    n = snprintf(data_root, sizeof(data_root), "%s%cbuild-lock-removal", root, sep);
    assert(n > 0 && (size_t)n < sizeof(data_root));
    n = snprintf(prerequisites_root, sizeof(prerequisites_root), "%s%cprerequisites", data_root, sep);
    assert(n > 0 && (size_t)n < sizeof(prerequisites_root));
    n = snprintf(marker, sizeof(marker), "%s%cinstalled.json", prerequisites_root, sep);
    assert(n > 0 && (size_t)n < sizeof(marker));
    n = snprintf(locks_dir, sizeof(locks_dir), "%s%clocks", data_root, sep);
    assert(n > 0 && (size_t)n < sizeof(locks_dir));
    n = snprintf(lock_path, sizeof(lock_path), "%s%cbuild-package-TEST80013.lock", locks_dir, sep);
    assert(n > 0 && (size_t)n < sizeof(lock_path));
    n = snprintf(ready, sizeof(ready), "%s%cbuild-lock.ready", root, sep);
    assert(n > 0 && (size_t)n < sizeof(ready));
    n = snprintf(release, sizeof(release), "%s%cbuild-lock.release", root, sep);
    assert(n > 0 && (size_t)n < sizeof(release));
    (void)remove(ready);
    (void)remove(release);
    assert(nk_platform_mkdir_p(prerequisites_root));
    assert(nk_platform_mkdir_p(locks_dir));
    assert(touch_path(marker));

    const char *child_argv[] = { s_self_executable, "--child-hold-build-lock", lock_path,
                                 ready, release, NULL };
    NkProcessHandle holder;
    assert(nk_platform_spawn_tool(s_self_executable, child_argv, NULL, NULL, NULL, &holder));
    assert(wait_for_path(ready, 10000));

    assert(!package_builder_remove_downloaded_tools(data_root, code, sizeof(code),
                                                    message, sizeof(message), NULL, 0));
    assert(strcmp(code, "TOOLS_IN_USE") == 0);
    /* The holder here is not a build, and the card does not say it is one: the probe saw
       only that the lock is held (#4456 review). Failing before: it said a build for the
       disc was running and the tools were in use. */
    assert(strcmp(message,
                  "The build lock for TEST80013 is held, so a package build may be running in "
                  "another Nakagawa window or command. No files were removed. Wait for that "
                  "build to finish, or close that window or command, then remove the build "
                  "tools.") == 0);
    assert(nk_platform_file_exists(marker));

    /* The holder ends; its lock file stays, as a crashed build's does, and no longer
       blocks. */
    assert(touch_path(release));
    assert(nk_platform_wait_process(&holder, 30000) == 0);
    nk_platform_close_process(&holder);
    assert(nk_platform_file_exists(lock_path));
    assert(package_builder_remove_downloaded_tools(data_root, code, sizeof(code),
                                                   message, sizeof(message), NULL, 0));
    assert(nk_platform_path_missing(prerequisites_root));
    assert(nk_platform_file_exists(lock_path));

    /* A build lock that cannot be opened may be held: the removal says the check failed,
       names the lock and what to do, and removes nothing. Failing before: such a lock
       counted as not held. The results are taken first and the lock made writable again
       before any of them is asserted, so a failing check never leaves it read-only. */
    assert(nk_platform_mkdir_p(prerequisites_root));
    assert(touch_path(marker));
    WriteDenyFixture deny;
    bool probe_blocked = write_deny_begin(&deny, lock_path);
#if !defined(_WIN32) && !defined(_WIN64)
    /* Permission bits do not stop root. */
    probe_blocked = probe_blocked && geteuid() != 0;
#endif
    /* A path one byte too long for Details names its folder instead. */
    static const char file_text[] =
        "Nakagawa couldn't check a build lock, so no files were removed. If no build is "
        "running, delete this lock file, then try again.";
    static const char folder_text[] =
        "Nakagawa couldn't check a build lock in this folder, so no files were removed. If no "
        "build is running, delete the build-package lock files in it, then try again.";
    char details[NK_MAX_PATH];
    char fitting[sizeof(message)];
    char short_by_one[sizeof(message)];
    char exact_path[NK_MAX_PATH], short_path[NK_MAX_PATH];
    const size_t exact = strlen(lock_path) + 1u;
    bool refused = false;
    bool refused_fitting = false;
    bool refused_short = false;
    bool marker_kept = false;
    if (probe_blocked) {
        refused = !package_builder_remove_downloaded_tools(data_root, code, sizeof(code),
                                                           message, sizeof(message), details, sizeof(details));
        refused_fitting = !package_builder_remove_downloaded_tools(
            data_root, code, sizeof(code), fitting, sizeof(fitting), exact_path, exact);
        refused_short = !package_builder_remove_downloaded_tools(
            data_root, code, sizeof(code), short_by_one, sizeof(short_by_one), short_path, exact - 1u);
        marker_kept = nk_platform_file_exists(marker);
    }
    assert(write_deny_end(&deny));
    if (probe_blocked) {
        assert(refused && refused_fitting && refused_short && marker_kept);
        assert(strcmp(code, "TOOLS_REMOVE_FAILED") == 0);
        assert(!strcmp(message, file_text) && !strcmp(details, lock_path));
        assert(!strcmp(fitting, file_text) && !strcmp(exact_path, lock_path));
        assert(!strcmp(short_by_one, folder_text) && !strcmp(short_path, locks_dir));
    } else {
        printf("[PACKAGE_BUILDER_TEST] an unreadable build lock refuses the removal SKIP "
               "(permission bits do not stop this user)\n");
        s_not_run_checks++;
    }
    assert(package_builder_remove_downloaded_tools(data_root, code, sizeof(code),
                                                   message, sizeof(message), details, sizeof(details)));
    assert(nk_platform_path_missing(prerequisites_root));
    assert(native_test_remove_tree(data_root));
    (void)remove(ready);
    (void)remove(release);
}

/* #4456 review: the lock scan accounts for every entry the building side can lock through.
 * Each leg takes its results first, undoes its fixture, then asserts. Failing before: a
 * held lock stored as BUILD-PACKAGE-<ID>.LOCK, a lock that is a link, an entry the listing
 * could not examine (POSIX: a locks folder that can be listed but not searched) and a
 * listing that ended on an error (Windows: a name that is not valid UTF-16) were all
 * passed over, and the tools were removed. */
typedef struct {
    const char *target;
    bool removed;
} LockProbeRemoval;

/* package_builder_test_set_lock_probe_hook: the lock was listed; remove it before the probe. */
static void remove_lock_before_probe(const char *lock_path, void *ctx) {
    LockProbeRemoval *removal = (LockProbeRemoval *)ctx;
    if (strcmp(lock_path, removal->target) == 0 && remove(lock_path) == 0) removal->removed = true;
}

typedef struct {
    const char *entry;
    const char *target;
    bool swapped;
} LockProbeSwap;

#if (defined(_WIN32) || defined(_WIN64)) && !defined(SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)
#define SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE 0x2
#endif

/* The lock was listed as a file; put a link to another free file in its place before the probe. */
static void link_lock_before_probe(const char *lock_path, void *ctx) {
    LockProbeSwap *swap = (LockProbeSwap *)ctx;
    if (strcmp(lock_path, swap->entry) != 0 || remove(lock_path) != 0) return;
#if defined(_WIN32) || defined(_WIN64)
    swap->swapped = CreateSymbolicLinkA(swap->entry, swap->target,
                                        SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE) != 0;
#else
    swap->swapped = symlink(swap->target, swap->entry) == 0;
#endif
}

static void test_remove_tools_lock_scan_sees_every_entry(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: tool removal lock scan sees every entry\n");
    char data_root[NK_MAX_PATH];
    char prerequisites_root[NK_MAX_PATH];
    char marker[NK_MAX_PATH];
    char locks_dir[NK_MAX_PATH];
    char details[NK_MAX_PATH];
    char entry[NK_MAX_PATH];
    char outside[NK_MAX_PATH];
    char ready[NK_MAX_PATH];
    char release[NK_MAX_PATH];
    char code[48];
    char message[512];
    const char *root = native_test_get_root();
    char sep = nk_platform_path_separator();
    int n;
    bool removed;
    bool marker_kept;
    assert(s_self_executable && s_self_executable[0] && root && root[0]);
    n = snprintf(data_root, sizeof(data_root), "%s%cbuild-lock-scan", root, sep);
    assert(n > 0 && (size_t)n < sizeof(data_root));
    n = snprintf(prerequisites_root, sizeof(prerequisites_root), "%s%cprerequisites", data_root, sep);
    assert(n > 0 && (size_t)n < sizeof(prerequisites_root));
    n = snprintf(marker, sizeof(marker), "%s%cinstalled.json", prerequisites_root, sep);
    assert(n > 0 && (size_t)n < sizeof(marker));
    n = snprintf(locks_dir, sizeof(locks_dir), "%s%clocks", data_root, sep);
    assert(n > 0 && (size_t)n < sizeof(locks_dir));
    n = snprintf(outside, sizeof(outside), "%s%clock-target", data_root, sep);
    assert(n > 0 && (size_t)n < sizeof(outside));
    n = snprintf(ready, sizeof(ready), "%s%cbuild-lock-scan.ready", root, sep);
    assert(n > 0 && (size_t)n < sizeof(ready));
    n = snprintf(release, sizeof(release), "%s%cbuild-lock-scan.release", root, sep);
    assert(n > 0 && (size_t)n < sizeof(release));
    (void)remove(ready);
    (void)remove(release);
    assert(nk_platform_mkdir_p(prerequisites_root));
    assert(nk_platform_mkdir_p(locks_dir));
    assert(touch_path(marker));

    /* 1. A held lock stored in another case: on case-insensitive storage Python's
          build-package-<ID>.lock opens this very file. */
    n = snprintf(entry, sizeof(entry), "%s%cBUILD-PACKAGE-TEST80014.LOCK", locks_dir, sep);
    assert(n > 0 && (size_t)n < sizeof(entry));
    const char *child_argv[] = { s_self_executable, "--child-hold-build-lock", entry,
                                 ready, release, NULL };
    NkProcessHandle holder;
    assert(nk_platform_spawn_tool(s_self_executable, child_argv, NULL, NULL, NULL, &holder));
    assert(wait_for_path(ready, 10000));
    removed = package_builder_remove_downloaded_tools(data_root, code, sizeof(code),
                                                      message, sizeof(message), details, sizeof(details));
    marker_kept = nk_platform_file_exists(marker);
    assert(touch_path(release));
    assert(nk_platform_wait_process(&holder, 30000) == 0);
    nk_platform_close_process(&holder);
    assert(remove(entry) == 0);
    assert(!removed && marker_kept);
    assert(strcmp(code, "TOOLS_IN_USE") == 0);
    assert(strstr(message, "The build lock for TEST80014 is held") != NULL);

    /* 2. A lock that is a link: it is not followed, so it cannot be tested. */
    n = snprintf(entry, sizeof(entry), "%s%cbuild-package-TEST80015.lock", locks_dir, sep);
    assert(n > 0 && (size_t)n < sizeof(entry));
    bool linked;
#if defined(_WIN32) || defined(_WIN64)
    /* A junction needs no privilege; a file symlink may. */
    assert(nk_platform_mkdir_p(outside));
    char command[3 * NK_MAX_PATH];
    n = snprintf(command, sizeof(command), "cmd /c mklink /J \"%s\" \"%s\" >nul 2>&1", entry,
                 outside);
    assert(n > 0 && (size_t)n < sizeof(command));
    DWORD attributes = system(command) == 0 ? GetFileAttributesA(entry) : INVALID_FILE_ATTRIBUTES;
    linked = attributes != INVALID_FILE_ATTRIBUTES &&
             (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
    assert(touch_path(outside));
    linked = symlink(outside, entry) == 0;
    assert(linked);
#endif
    if (linked) {
        removed = package_builder_remove_downloaded_tools(data_root, code, sizeof(code),
                                                          message, sizeof(message), details, sizeof(details));
        marker_kept = nk_platform_file_exists(marker);
#if defined(_WIN32) || defined(_WIN64)
        bool unlinked = RemoveDirectoryA(entry) != 0;
#else
        bool unlinked = unlink(entry) == 0;
#endif
        assert(unlinked && !removed && marker_kept);
        assert(strcmp(code, "TOOLS_REMOVE_FAILED") == 0);
        assert(!strstr(message, entry) && !strcmp(details, entry));
        assert(strstr(message, "no files were removed") != NULL);
        /* One step (#5056) that works for a link and for a folder that can't be searched
           alike, since the scan can't tell them apart: check the folder, then delete the
           lock. The card does not ask the player to work out which it was. */
        assert(strstr(message, "Check that you can open its folder.") != NULL);
        assert(strstr(message, "delete this lock file and try again") != NULL);
        assert(strstr(message, "link") == NULL && strstr(message, "permission") == NULL);
    } else {
        printf("[PACKAGE_BUILDER_TEST] a build lock that is a link refuses the removal SKIP "
               "(this host made no junction)\n");
        s_not_run_checks++;
    }

    /* 3. An entry the listing cannot examine, or a listing that stops on an error. */
#if defined(_WIN32) || defined(_WIN64)
    wchar_t wide_entry[NK_MAX_PATH];
    int wide_len = MultiByteToWideChar(CP_UTF8, 0, locks_dir, -1, wide_entry, NK_MAX_PATH);
    assert(wide_len > 0 && (size_t)wide_len + 32u < NK_MAX_PATH);
    wcscat(wide_entry, L"\\build-package-");
    size_t at = wcslen(wide_entry);
    wide_entry[at] = (wchar_t)0xD800; /* an unpaired surrogate: no UTF-8 spelling */
    wide_entry[at + 1] = L'\0';
    wcscat(wide_entry, L".lock");
    HANDLE made = CreateFileW(wide_entry, GENERIC_WRITE, 0, NULL, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    assert(made != INVALID_HANDLE_VALUE && CloseHandle(made));
    removed = package_builder_remove_downloaded_tools(data_root, code, sizeof(code),
                                                      message, sizeof(message), details, sizeof(details));
    marker_kept = nk_platform_file_exists(marker);
    assert(DeleteFileW(wide_entry));
    assert(!removed && marker_kept);
    assert(strcmp(code, "TOOLS_REMOVE_FAILED") == 0);
    assert(strstr(message, "couldn't read the list of build locks") != NULL);
    assert(!strstr(message, locks_dir) && !strcmp(details, locks_dir));
#else
    n = snprintf(entry, sizeof(entry), "%s%cbuild-package-TEST80016.lock", locks_dir, sep);
    assert(n > 0 && (size_t)n < sizeof(entry));
    assert(touch_path(entry));
    int dir_fd = open(locks_dir, O_RDONLY | O_DIRECTORY);
    assert(dir_fd >= 0);
    /* Read but not search: the names list, their details do not. Not for root. */
    bool searchable_only_by_root = geteuid() != 0 && fchmod(dir_fd, S_IRUSR) == 0;
    if (searchable_only_by_root) {
        removed = package_builder_remove_downloaded_tools(data_root, code, sizeof(code),
                                                          message, sizeof(message), details, sizeof(details));
        marker_kept = nk_platform_file_exists(marker);
    }
    assert(fchmod(dir_fd, S_IRWXU) == 0 && close(dir_fd) == 0);
    if (searchable_only_by_root) {
        assert(!removed && marker_kept);
        assert(strcmp(code, "TOOLS_REMOVE_FAILED") == 0);
        assert(strstr(message, "couldn't check a build lock") != NULL);
        /* No file can be deleted from a folder the account can't search, so the step that
           works, opening the folder, comes before the delete. Failing before (#5258 review):
           the card's only step was to delete a lock file the player could not reach. */
        const char *folder_step = strstr(message, "Check that you can open its folder.");
        const char *delete_step = strstr(message, "delete this lock file");
        assert(folder_step != NULL && delete_step != NULL && folder_step < delete_step);
        assert(!strstr(message, entry) && !strcmp(details, entry));
    } else {
        printf("[PACKAGE_BUILDER_TEST] an unsearchable locks folder refuses the removal SKIP "
               "(permission bits do not stop this user)\n");
        s_not_run_checks++;
    }
    assert(remove(entry) == 0);
#endif

    /* 4. A listed lock that is gone when probed: the check fails and the probe makes no
          new file (a POSIX build keeps its lock on a file unlinked under it, and a lock on
          a file made again would be another lock). The next try no longer lists it. The
          test-only hook removes the file between the listing and the probe. Failing before:
          the probe created the name again, took that new lock, and the tools went. */
    n = snprintf(entry, sizeof(entry), "%s%cbuild-package-TEST80017.lock", locks_dir, sep);
    assert(n > 0 && (size_t)n < sizeof(entry));
    assert(touch_path(entry));
    LockProbeRemoval vanish;
    memset(&vanish, 0, sizeof(vanish));
    vanish.target = entry;
    package_builder_test_set_lock_probe_hook(remove_lock_before_probe, &vanish);
    removed = package_builder_remove_downloaded_tools(data_root, code, sizeof(code),
                                                      message, sizeof(message), details, sizeof(details));
    package_builder_test_set_lock_probe_hook(NULL, NULL);
    marker_kept = nk_platform_file_exists(marker);
    bool not_made_again = nk_platform_path_missing(entry);
    NkFileLockFailure probe_failure = NK_FILE_LOCK_OK;
    bool probe_free = nk_platform_file_lock_probe_existing(entry, &probe_failure);
    bool still_missing = nk_platform_path_missing(entry);
    if (!not_made_again || !still_missing) (void)remove(entry);
    assert(vanish.removed && !removed && marker_kept);
    assert(not_made_again && !probe_free && probe_failure == NK_FILE_LOCK_IO && still_missing);
    assert(strcmp(code, "TOOLS_REMOVE_FAILED") == 0);
    assert(strstr(message, "Nakagawa couldn't check a build lock") == message);
    assert(!strstr(message, entry) && !strcmp(details, entry));
    /* The scan reached this lock's folder, so the step is the delete alone. */
    assert(strstr(message, "delete this lock file, then try again") != NULL);
    assert(strstr(message, "open its folder") == NULL);

    /* 5. A listed lock that is a link when probed (#4493): the probe tests the entry itself, not
          the free file the link leads to. Failing before on Windows: the probe followed the
          link, took that file's lock, and the tools went. */
    char elsewhere[NK_MAX_PATH];
    n = snprintf(elsewhere, sizeof(elsewhere), "%s%celsewhere.lock", data_root, sep);
    assert(n > 0 && (size_t)n < sizeof(elsewhere));
    n = snprintf(entry, sizeof(entry), "%s%cbuild-package-TEST80018.lock", locks_dir, sep);
    assert(n > 0 && (size_t)n < sizeof(entry));
    assert(touch_path(elsewhere) && touch_path(entry));
    LockProbeSwap swap;
    memset(&swap, 0, sizeof(swap));
    swap.entry = entry;
    swap.target = elsewhere;
    package_builder_test_set_lock_probe_hook(link_lock_before_probe, &swap);
    removed = package_builder_remove_downloaded_tools(data_root, code, sizeof(code),
                                                      message, sizeof(message), details, sizeof(details));
    package_builder_test_set_lock_probe_hook(NULL, NULL);
    marker_kept = nk_platform_file_exists(marker);
    if (swap.swapped) {
        assert(remove(entry) == 0);
        assert(!removed && marker_kept);
        assert(strcmp(code, "TOOLS_REMOVE_FAILED") == 0);
        assert(strstr(message, "Nakagawa couldn't check a build lock") == message);
        assert(!strstr(message, entry) && !strcmp(details, entry));
    } else {
        printf("[PACKAGE_BUILDER_TEST] a build lock swapped for a link refuses the removal SKIP "
               "(this host made no file link)\n");
        s_not_run_checks++;
    }

    /* Every leg undone: nothing holds a lock, and the tools go. */
    assert(package_builder_remove_downloaded_tools(data_root, code, sizeof(code),
                                                   message, sizeof(message), details, sizeof(details)));
    assert(nk_platform_path_missing(prerequisites_root));
    assert(native_test_remove_tree(data_root));
    (void)remove(ready);
    (void)remove(release);
}

static void test_build_speed_reaches_the_child(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: build speed reaches the child\n");
    static const PackageBuildSpeed speeds[] = {
        PACKAGE_BUILD_SPEED_BALANCED, PACKAGE_BUILD_SPEED_BACKGROUND, PACKAGE_BUILD_SPEED_FASTEST
    };
    NkProcessPriority balanced_priority = NK_PROCESS_PRIORITY_NORMAL;
    char self[NK_MAX_PATH];
    char log_dir[NK_MAX_PATH];
    char user_data_root[NK_MAX_PATH];
    const char *root = native_test_get_root();
    assert(s_self_executable && s_self_executable[0]);
    assert(nk_platform_absolute_path(s_self_executable, self, sizeof(self)));
    assert(root && root[0]);
    snprintf(log_dir, sizeof(log_dir), "%s%cbuild-speed-logs", root,
             nk_platform_path_separator());
    snprintf(user_data_root, sizeof(user_data_root), "%s%cbuild-speed-data", root,
             nk_platform_path_separator());

    assert(strcmp(package_build_speed_key(PACKAGE_BUILD_SPEED_BACKGROUND), "background") == 0);
    assert(strcmp(package_build_speed_name(PACKAGE_BUILD_SPEED_FASTEST), "Fastest") == 0);
    assert(package_build_speed_next(PACKAGE_BUILD_SPEED_BACKGROUND) ==
           PACKAGE_BUILD_SPEED_BALANCED);
    assert(package_build_speed_next(PACKAGE_BUILD_SPEED_BALANCED) ==
           PACKAGE_BUILD_SPEED_FASTEST);
    assert(package_build_speed_next(PACKAGE_BUILD_SPEED_FASTEST) ==
           PACKAGE_BUILD_SPEED_BACKGROUND);
    {
        PackageBuildSpeed parsed = PACKAGE_BUILD_SPEED_FASTEST;
        assert(!package_build_speed_from_key("turbo", &parsed));
        assert(parsed == PACKAGE_BUILD_SPEED_FASTEST);
        assert(package_build_speed_from_key("background", &parsed));
        assert(parsed == PACKAGE_BUILD_SPEED_BACKGROUND);
    }

    for (size_t s = 0; s < sizeof(speeds) / sizeof(speeds[0]); ++s) {
        PackageBuildSession session;
        NkProcessPriority priority = NK_PROCESS_PRIORITY_NORMAL;
        char path[NK_MAX_PATH + 16]; /* the progress file and a suffix */
        char given[32] = "";
        package_builder_init_session(&session, "TEST80005", "Build Speed Probe");
        session.build_speed = speeds[s];
        assert(package_builder_start(&session, self, "--build-speed-probe", user_data_root,
                                     log_dir) == NK_OK);
        /* The card names the speed from the start, before the child plans its jobs. */
        {
            char expected[64];
            snprintf(expected, sizeof(expected), "Build speed: %s",
                     package_build_speed_name(speeds[s]));
            assert(strcmp(package_builder_speed_line(&session), expected) == 0);
        }
        assert(nk_platform_process_priority(&session.process, &priority));
        snprintf(path, sizeof(path), "%s.release", session.progress_file_path);
        {
            FILE *f = fopen(path, "wb");
            assert(f != NULL);
            fclose(f);
        }
        uint64_t deadline = route_now_ms() + CHILD_END_LIMIT_MS;
        while (session.is_building && route_now_ms() < deadline) {
            package_builder_poll(&session, route_now_ms());
            if (session.is_building) route_pause_ms(10);
        }
        assert(!session.is_building);
        assert(session.exit_code == 0);
        /* The child has exited, so its file is complete. */
        snprintf(path, sizeof(path), "%s.speed", session.progress_file_path);
        {
            FILE *f = fopen(path, "rb");
            assert(f != NULL);
            size_t n = fread(given, 1, sizeof(given) - 1u, f);
            given[n] = '\0';
            fclose(f);
        }
        assert(strcmp(given, package_build_speed_key(speeds[s])) == 0);
        if (speeds[s] == PACKAGE_BUILD_SPEED_BALANCED) {
            balanced_priority = priority;
        } else if (speeds[s] == PACKAGE_BUILD_SPEED_BACKGROUND) {
            assert(priority == NK_PROCESS_PRIORITY_LOW);
            /* A child inherits a below-normal runner's priority, so LOW here cannot
             * show that Background lowered it: the check is not run, and says so. */
            if (balanced_priority == NK_PROCESS_PRIORITY_LOW) {
                printf("[PACKAGE_BUILDER_TEST] SKIP background-lowers-priority: this runner "
                       "is itself below normal, so a Background child that kept the "
                       "runner's priority would read LOW too (NOT_RUN on this host)\n");
                s_not_run_checks++;
            }
        } else {
            assert(priority == balanced_priority);
        }
        nk_remove_utf8(session.progress_file_path);
        snprintf(path, sizeof(path), "%s.speed", session.progress_file_path);
        nk_remove_utf8(path);
        snprintf(path, sizeof(path), "%s.release", session.progress_file_path);
        nk_remove_utf8(path);
        snprintf(path, sizeof(path), "%s.args", session.progress_file_path);
        nk_remove_utf8(path);
        assert_formatted(snprintf(path, sizeof(path), "%s.env", session.progress_file_path),
                         sizeof(path));
        nk_remove_utf8(path);
    }
}

/* Runs one build of `session` with the probe child and puts the arguments nk_cli.py got,
   one a line, in args, and its device tool variables (NAME=value lines) in env. */
static void run_probe_build_env(PackageBuildSession *session, const char *self,
                                const char *user_data_root, const char *log_dir,
                                char *args, size_t args_size, char *env, size_t env_size) {
    char path[NK_MAX_PATH + 16];
    assert(package_builder_start(session, self, "--build-speed-probe", user_data_root,
                                 log_dir) == NK_OK);
    {
        /* The player's own start line is a step that starts (#4530 round 3): the Build
           screen shows its sentence after the start mark, not its "[build] START:" wrapper. */
        const char *sentence = NULL;
        char want[64];
        snprintf(want, sizeof(want), "Building package for %s", session->disc_id);
        assert(session->output_line_count == 1);
        assert(strncmp(package_builder_get_output_line(session, 0), "[build] START: ", 15u) == 0);
        assert(package_builder_get_output_mark(session, 0, &sentence) == PACKAGE_BUILD_LINE_STARTED);
        assert(sentence != NULL && strcmp(sentence, want) == 0);
    }
    snprintf(path, sizeof(path), "%s.release", session->progress_file_path);
    {
        FILE *f = fopen(path, "wb");
        assert(f != NULL);
        fclose(f);
    }
    uint64_t deadline = route_now_ms() + CHILD_END_LIMIT_MS;
    while (session->is_building && route_now_ms() < deadline) {
        package_builder_poll(session, route_now_ms());
        if (session->is_building) route_pause_ms(10);
    }
    assert(!session->is_building);
    assert(session->exit_code == 0);
    snprintf(path, sizeof(path), "%s.args", session->progress_file_path);
    {
        FILE *f = fopen(path, "rb");
        assert(f != NULL);
        size_t n = fread(args, 1, args_size - 1u, f);
        args[n] = '\0';
        fclose(f);
    }
    assert_formatted(snprintf(path, sizeof(path), "%s.env", session->progress_file_path),
                     sizeof(path));
    {
        FILE *f = fopen(path, "rb");
        assert(f != NULL);
        size_t n = fread(env, 1, env_size - 1u, f);
        env[n] = '\0';
        fclose(f);
    }
    static const char *const suffixes[] = {"", ".speed", ".release", ".args", ".env"};
    for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); ++i) {
        snprintf(path, sizeof(path), "%s%s", session->progress_file_path, suffixes[i]);
        nk_remove_utf8(path);
    }
}

static void run_probe_build(PackageBuildSession *session, const char *self,
                            const char *user_data_root, const char *log_dir,
                            char *args, size_t args_size) {
    char env[4096];
    run_probe_build_env(session, self, user_data_root, log_dir, args, args_size, env,
                        sizeof(env));
}

/* #6315, docs/ENHANCEMENT_CONTRACT.md section 9.9. Android takes the same parts as the PC. */
static void test_android_export_reaches_the_child(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: a build for Android names its target and APK\n");
    char self[NK_MAX_PATH];
    char log_dir[NK_MAX_PATH];
    char user_data_root[NK_MAX_PATH];
    char apk[NK_MAX_PATH];
    char args[4096];
    char expected[4096];
    const char *root = native_test_get_root();
    const char sep = nk_platform_path_separator();
    assert(s_self_executable && s_self_executable[0]);
    assert(nk_platform_absolute_path(s_self_executable, self, sizeof(self)));
    assert(root && root[0]);
    snprintf(log_dir, sizeof(log_dir), "%s%candroid-export-logs", root, sep);
    snprintf(user_data_root, sizeof(user_data_root), "%s%candroid-export-data", root, sep);
    snprintf(apk, sizeof(apk), "%s%cSynthetic Nakagawa%cnakagawa-android-arm64.apk", root,
             sep, sep);

    PackageBuildSession session;
    package_builder_init_session(&session, "TEST80008", "Android Export Probe");
    session.build_speed = PACKAGE_BUILD_SPEED_BALANCED;
    run_probe_build(&session, self, user_data_root, log_dir, args, sizeof(args));
    snprintf(expected, sizeof(expected),
             "build-package\nTEST80008\n--build-speed\nbalanced\n--progress-json\n"
             "%s%cbuild_TEST80008_progress.jsonl\n--log-file\n%s%cbuild_TEST80008.log\n"
             "--user-data-root\n%s\n",
             log_dir, sep, log_dir, sep, user_data_root);
    assert(strcmp(args, expected) == 0);

    package_builder_init_session(&session, "TEST80008", "Android Export Probe");
    session.build_speed = PACKAGE_BUILD_SPEED_BALANCED;
    snprintf(session.android_apk_path, sizeof(session.android_apk_path), "%s", apk);
    run_probe_build(&session, self, user_data_root, log_dir, args, sizeof(args));
    snprintf(expected, sizeof(expected),
             "build-package\nTEST80008\n--build-speed\nbalanced\n--progress-json\n"
             "%s%cbuild_TEST80008_android_progress.jsonl\n--log-file\n"
             "%s%cbuild_TEST80008_android.log\n--user-data-root\n%s\n"
             "--target\nandroid\n--android-apk\n%s\n",
             log_dir, sep, log_dir, sep, user_data_root, apk);
    assert(strcmp(args, expected) == 0);
    assert(strstr(args, "--experimental-60hz") == NULL && strstr(args, "--ace-cull") == NULL);
    const char *variants[] = {"timing", "wide", "timing+wide"};
    const char *flags[] = {"--experimental-60hz\n", "--ace-cull\n", "--experimental-60hz\n--ace-cull\n"};
    size_t prefix = strlen(expected);
    for (int i = 0; i < 3; ++i) {
        package_builder_init_session(&session, "TEST80008", "Android Export Probe");
        session.build_speed = PACKAGE_BUILD_SPEED_BALANCED;
        snprintf(session.android_apk_path, sizeof(session.android_apk_path), "%s", apk);
        snprintf(session.enhancement_package_id, sizeof(session.enhancement_package_id), "%s", variants[i]);
        session.enhancement_hook_only = i == 1;
        run_probe_build(&session, self, user_data_root, log_dir, args, sizeof(args));
        snprintf(expected + prefix, sizeof(expected) - prefix, "%s", flags[i]);
        assert(strcmp(args, expected) == 0);
    }
}

/* The parent's own value of a tool variable as the probe child writes it. */
static void device_variable_line(char *out, size_t out_size, const char *name) {
    const char *value = getenv(name);
    assert_formatted(snprintf(out, out_size, "%s=%s\n", name, value ? value : "(unset)"),
                     out_size);
}

/* A build on the device itself (#4900): a session whose device tools are set starts
 * nk_cli.py with the device's own package arguments (no --target, no --android-apk, the
 * ordinary log name, even with an APK named), and the child gets CC, NK_MAKE and the three
 * SDL3 folders from those tools. A session without them changes nothing the child gets.
 * Failing before: the child got no CC or NK_MAKE, so nk_cli.py on the device found neither
 * a compiler nor make. */
static void test_device_build_reaches_the_child(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: a build on the device hands the child its tools\n");
    char self[NK_MAX_PATH];
    char log_dir[NK_MAX_PATH];
    char user_data_root[NK_MAX_PATH];
    char args[4096];
    char env[4096];
    char expected[4096];
    const char *root = native_test_get_root();
    const char sep = nk_platform_path_separator();
    assert(s_self_executable && s_self_executable[0]);
    assert(nk_platform_absolute_path(s_self_executable, self, sizeof(self)));
    assert(root && root[0]);
    assert_formatted(snprintf(log_dir, sizeof(log_dir), "%s%cdevice-build-logs", root, sep),
                     sizeof(log_dir));
    assert_formatted(snprintf(user_data_root, sizeof(user_data_root), "%s%cdevice-build-data",
                              root, sep),
                     sizeof(user_data_root));

    PackageBuildSession session;
    package_builder_init_session(&session, "TEST80009", "Device Build Probe");
    session.build_speed = PACKAGE_BUILD_SPEED_BALANCED;
    run_probe_build_env(&session, self, user_data_root, log_dir, args, sizeof(args), env,
                        sizeof(env));
    {
        char line[NK_MAX_PATH + 64];
        expected[0] = '\0';
        static const char *const names[] = {
            "CC", "NK_MAKE", "ANDROID_SDL3_INCLUDE", "ANDROID_SDL3_TTF_INCLUDE",
            "ANDROID_SDL3_LIBDIR",
        };
        for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
            device_variable_line(line, sizeof(line), names[i]);
            assert(strlen(expected) + strlen(line) < sizeof(expected));
            strcat(expected, line);
        }
        assert(strcmp(env, expected) == 0);
    }

    package_builder_init_session(&session, "TEST80009", "Device Build Probe");
    session.build_speed = PACKAGE_BUILD_SPEED_BALANCED;
    assert_formatted(snprintf(session.android_apk_path, sizeof(session.android_apk_path), "%s",
                              "/synthetic/nakagawa.apk"),
                     sizeof(session.android_apk_path));
    assert_formatted(snprintf(session.device.python_path, sizeof(session.device.python_path), "%s",
                              "/synthetic/lib/libnk_python.so"),
                     sizeof(session.device.python_path));
    assert_formatted(snprintf(session.device.cc_path, sizeof(session.device.cc_path), "%s",
                              "/synthetic/lib/libnk_cc.so"),
                     sizeof(session.device.cc_path));
    assert_formatted(snprintf(session.device.make_path, sizeof(session.device.make_path), "%s",
                              "/synthetic/lib/libnk_make.so"),
                     sizeof(session.device.make_path));
    assert_formatted(snprintf(session.device.cli_path, sizeof(session.device.cli_path), "%s",
                              "/synthetic/toolchain/build-tree/source/tools/nk_cli.py"),
                     sizeof(session.device.cli_path));
    assert_formatted(snprintf(session.device.sdl3_include, sizeof(session.device.sdl3_include), "%s",
                              "/synthetic/toolchain/sdl3-include"),
                     sizeof(session.device.sdl3_include));
    assert_formatted(snprintf(session.device.sdl3_libdir, sizeof(session.device.sdl3_libdir), "%s",
                              "/synthetic/lib"),
                     sizeof(session.device.sdl3_libdir));
    run_probe_build_env(&session, self, user_data_root, log_dir, args, sizeof(args), env,
                        sizeof(env));
    assert_formatted(snprintf(expected, sizeof(expected),
                              "build-package\nTEST80009\n--build-speed\nbalanced\n--progress-json\n"
                              "%s%cbuild_TEST80009_progress.jsonl\n--log-file\n"
                              "%s%cbuild_TEST80009.log\n--user-data-root\n%s\n",
                              log_dir, sep, log_dir, sep, user_data_root),
                     sizeof(expected));
    assert(strcmp(args, expected) == 0);
    assert(strcmp(env,
                  "CC=/synthetic/lib/libnk_cc.so\n"
                  "NK_MAKE=/synthetic/lib/libnk_make.so\n"
                  "ANDROID_SDL3_INCLUDE=/synthetic/toolchain/sdl3-include\n"
                  "ANDROID_SDL3_TTF_INCLUDE=/synthetic/toolchain/sdl3-include\n"
                  "ANDROID_SDL3_LIBDIR=/synthetic/lib\n") == 0);
}

/* Writes an empty file at <root>/<relative>, making its folders. */
static void device_tools_touch(const char *root, const char *relative) {
    char path[NK_MAX_PATH];
    char folder[NK_MAX_PATH];
    int n = snprintf(path, sizeof(path), "%s/%s", root, relative);
    assert_formatted(n, sizeof(path));
    memcpy(folder, path, (size_t)n + 1u);
    char *slash = strrchr(folder, '/');
    assert(slash != NULL);
    *slash = '\0';
    assert(nk_platform_mkdir_p(folder));
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    fclose(f);
}

/* The on-device build's tools (#4900) are found only all together: every program in the tool
 * folder (libnk_python.so, libnk_cc.so, libnk_make.so, and libnk_clang.so, libnk_lld.so,
 * libnk_ld.so and libSDL3.so behind them) and, in the toolchain folder, the build tree's
 * nk_cli.py, both SDL3 header folders, the sysroot, clang's resource folder and Python's
 * library. Each one missing makes the whole set unavailable, so the player never offers a
 * build that would stop for want of a tool. A host with no bundled tool folder (this test's)
 * can always offer a build. Failing before: nothing looked for the device's tools. */
static void test_device_tools_found_only_together(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: the on-device tools are found only together\n");
    char tool_dir[NK_MAX_PATH];
    char toolchain_dir[NK_MAX_PATH];
    const char *root = native_test_get_root();
    assert(root && root[0]);
    assert_formatted(snprintf(tool_dir, sizeof(tool_dir), "%s/device-tools/lib", root),
                     sizeof(tool_dir));
    assert_formatted(snprintf(toolchain_dir, sizeof(toolchain_dir), "%s/device-tools/toolchain",
                              root),
                     sizeof(toolchain_dir));
    static const char *const programs[] = {
        "libnk_python.so", "libnk_cc.so", "libnk_make.so", "libnk_clang.so", "libnk_lld.so",
        "libnk_ld.so", "libSDL3.so",
    };
    static const char *const toolchain_files[] = {
        "build-tree/source/tools/nk_cli.py", "sdl3-include/SDL3/SDL_version.h",
        "sdl3-include/SDL3_ttf/SDL_ttf.h", "sdl3-include/SDL3_ttf/SDL_textengine.h",
        "sysroot/usr/include/stdio.h",
        "clang-resource/include/stddef.h", "python/lib/python3.15/os.py",
    };
    for (size_t i = 0; i < sizeof(programs) / sizeof(programs[0]); ++i) {
        device_tools_touch(tool_dir, programs[i]);
    }
    for (size_t i = 0; i < sizeof(toolchain_files) / sizeof(toolchain_files[0]); ++i) {
        device_tools_touch(toolchain_dir, toolchain_files[i]);
    }

    PackageDeviceTools tools;
    assert(package_builder_device_tools_at(tool_dir, toolchain_dir, &tools));
    char expected[NK_MAX_PATH + 64];
    assert_formatted(snprintf(expected, sizeof(expected), "%s/libnk_python.so", tool_dir), sizeof(expected));
    assert(strcmp(tools.python_path, expected) == 0);
    assert_formatted(snprintf(expected, sizeof(expected), "%s/libnk_cc.so", tool_dir), sizeof(expected));
    assert(strcmp(tools.cc_path, expected) == 0);
    assert_formatted(snprintf(expected, sizeof(expected), "%s/libnk_make.so", tool_dir), sizeof(expected));
    assert(strcmp(tools.make_path, expected) == 0);
    assert_formatted(snprintf(expected, sizeof(expected), "%s/build-tree/source/tools/nk_cli.py", toolchain_dir), sizeof(expected));
    assert(strcmp(tools.cli_path, expected) == 0);
    assert_formatted(snprintf(expected, sizeof(expected), "%s/sdl3-include", toolchain_dir), sizeof(expected));
    assert(strcmp(tools.sdl3_include, expected) == 0);
    assert(strcmp(tools.sdl3_libdir, tool_dir) == 0);

    /* Each piece missing on its own: the set is unavailable and *out is cleared. */
    char path[NK_MAX_PATH + 64];
    for (size_t i = 0; i < sizeof(programs) / sizeof(programs[0]); ++i) {
        assert_formatted(snprintf(path, sizeof(path), "%s/%s", tool_dir, programs[i]),
                         sizeof(path));
        assert(nk_remove_utf8(path) == 0);
        assert(!package_builder_device_tools_at(tool_dir, toolchain_dir, &tools));
        assert(tools.cc_path[0] == '\0' && tools.cli_path[0] == '\0');
        device_tools_touch(tool_dir, programs[i]);
        assert(package_builder_device_tools_at(tool_dir, toolchain_dir, &tools));
    }
    for (size_t i = 0; i < sizeof(toolchain_files) / sizeof(toolchain_files[0]); ++i) {
        assert_formatted(snprintf(path, sizeof(path), "%s/%s", toolchain_dir,
                                  toolchain_files[i]),
                         sizeof(path));
        assert(nk_remove_utf8(path) == 0);
        /* The three folders count as present while they exist, so empty them too. */
        char *slash = strchr(path + strlen(toolchain_dir) + 1u, '/');
        bool folder_rule = strncmp(toolchain_files[i], "sysroot/", 8) == 0 ||
                           strncmp(toolchain_files[i], "clang-resource/", 15) == 0 ||
                           strncmp(toolchain_files[i], "python/", 7) == 0;
        if (folder_rule) {
            char folder[NK_MAX_PATH + 64];
            assert_formatted(snprintf(folder, sizeof(folder), "%s/%.*s", toolchain_dir,
                                      (int)(slash - (path + strlen(toolchain_dir) + 1u)),
                                      path + strlen(toolchain_dir) + 1u),
                             sizeof(folder));
            assert(nk_platform_remove_tree(folder, NULL));
        }
        assert(!package_builder_device_tools_at(tool_dir, toolchain_dir, &tools));
        device_tools_touch(toolchain_dir, toolchain_files[i]);
        assert(package_builder_device_tools_at(tool_dir, toolchain_dir, &tools));
    }
    assert(!package_builder_device_tools_at(NULL, toolchain_dir, &tools));
    assert(!package_builder_device_tools_at(tool_dir, "", &tools));
    assert(!package_builder_device_tools_at(tool_dir, NULL, &tools));
    assert(!package_builder_device_tools_at(tool_dir, toolchain_dir, NULL));

    /* The screens' decision: an Android host builds only on the device, with its own tools;
       a PC simulating one never does, whatever tools the PC has (#4869). */
    assert(package_builder_can_build_on(NK_HOST_WINDOWS, NK_HOST_WINDOWS, false));
    assert(package_builder_can_build_on(NK_HOST_LINUX, NK_HOST_LINUX, false));
    assert(package_builder_can_build_on(NK_HOST_ANDROID, NK_HOST_ANDROID, true));
    assert(!package_builder_can_build_on(NK_HOST_ANDROID, NK_HOST_ANDROID, false));
    assert(!package_builder_can_build_on(NK_HOST_ANDROID, NK_HOST_WINDOWS, true));
    assert(!package_builder_can_build_on(NK_HOST_ANDROID, NK_HOST_LINUX, true));

    /* Whether a build is possible at all: a computer always says yes, Android only with every
       tool found. A library folder that was not found is no yes there, and no kept no. */
    assert(package_builder_build_here(NK_HOST_WINDOWS, "", NULL) == PACKAGE_BUILD_HERE_YES);
    assert(package_builder_build_here(NK_HOST_LINUX, NULL, NULL) == PACKAGE_BUILD_HERE_YES);
    assert(package_builder_build_here(NK_HOST_ANDROID, "", toolchain_dir) == PACKAGE_BUILD_HERE_UNKNOWN);
    assert(package_builder_build_here(NK_HOST_ANDROID, NULL, toolchain_dir) == PACKAGE_BUILD_HERE_UNKNOWN);
    assert(package_builder_build_here(NK_HOST_ANDROID, tool_dir, toolchain_dir) == PACKAGE_BUILD_HERE_YES);
    assert(package_builder_build_here(NK_HOST_ANDROID, tool_dir, NULL) == PACKAGE_BUILD_HERE_NO);
    assert_formatted(snprintf(path, sizeof(path), "%s/libnk_lld.so", tool_dir), sizeof(path));
    assert(nk_remove_utf8(path) == 0);
    assert(package_builder_build_here(NK_HOST_ANDROID, tool_dir, toolchain_dir) == PACKAGE_BUILD_HERE_NO);
    device_tools_touch(tool_dir, "libnk_lld.so");

    /* This host has no bundled tool folder: a build is offered, and no device tools exist. */
    char host_tool_dir[NK_MAX_PATH];
    if (!nk_platform_get_tool_dir(host_tool_dir, sizeof(host_tool_dir))) {
        assert(package_builder_build_available_here());
        assert(!package_builder_device_tools(&tools));
    } else {
        puts("[PACKAGE_BUILDER_TEST] SKIP build offered without a tool folder: this host has "
             "a bundled tool folder (Android), checked above through the folder rule");
        s_not_run_checks++;
    }
}

static bool session_output_has(const PackageBuildSession *session, const char *needle) {
    for (int i = 0; i < PACKAGE_BUILD_MAX_OUTPUT_LINES; i++) {
        if (strstr(session->output_lines[i], needle) != NULL) return true;
    }
    return false;
}

/* Audit 2026-11-17: the progress reader used a 1 KiB fgets buffer and took any longer
 * line for one still being written, so it stopped on it at every poll: a FAIL with a long
 * detail never set the failure, and every later event (a PASS included) was lost. Failing
 * before: failure_boundary stayed empty and current_message never reached "after giant".
 * A long line is now read whole, one over the reader's cap is skipped with a visible
 * PROGRESS_LINE_TOO_LONG note, and only an unterminated line waits for the next poll. */
static void test_long_progress_lines_are_consumed(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: progress lines over 1 KiB are consumed\n");
    PackageBuildSession session;
    package_builder_init_session(&session, "TEST80010", "Long Progress Fixture");
    int n = snprintf(session.progress_file_path, sizeof(session.progress_file_path),
                     "%s%clong-lines.progress", native_test_get_root(),
                     nk_platform_path_separator());
    assert(n > 0 && (size_t)n < sizeof(session.progress_file_path));
    FILE *progress = nk_fopen_utf8(session.progress_file_path, "wb");
    assert(progress != NULL);
    fputs("{\"stage\": \"compile\", \"status\": \"FAIL\", \"message\": \"BOUNDARY_LONG: ", progress);
    for (int i = 0; i < 1500; i++) fputc('d', progress);
    fputs("\", \"detail\": \"", progress);
    for (int i = 0; i < 1500; i++) fputc('e', progress);
    fputs("\"}\n", progress);
    /* Over the reader's cap: skipped by name, not parsed. */
    fputs("{\"stage\": \"compile\", \"status\": \"RUNNING\", \"message\": \"", progress);
    for (int i = 0; i < 300 * 1024; i++) fputc('g', progress);
    fputs("\"}\n", progress);
    fputs("{\"stage\": \"compile\", \"status\": \"RUNNING\", \"message\": \"after giant\"}\n",
          progress);
    const char *partial = "{\"stage\": \"package\", \"status\": \"PASS\", ";
    fputs(partial, progress);
    assert(fclose(progress) == 0);
    int64_t size = nk_platform_get_file_size(session.progress_file_path);
    assert(size > 0);

    session.is_building = true;
    package_builder_poll(&session, 1000u);
    assert(session.is_failed);
    assert(strncmp(session.failure_boundary, "BOUNDARY_LONG: ddd", 18) == 0);
    /* Read after the failure: its line is in the log (the live message keeps the
       failure's words, #4674). */
    assert(session_output_has(&session, "[compile] RUNNING: after giant"));
    assert(session_output_has(&session, "PROGRESS_LINE_TOO_LONG"));
    /* The unterminated line is left for the next poll. */
    assert(session.progress_file_offset == size - (int64_t)strlen(partial));

    progress = nk_fopen_utf8(session.progress_file_path, "ab");
    assert(progress != NULL);
    fputs("\"message\": \"Runtime package cached\"}\n", progress);
    assert(fclose(progress) == 0);
    package_builder_poll(&session, 1100u);
    assert(session_output_has(&session, "[package] PASS: Runtime package cached"));
    assert(session.progress_file_offset ==
           nk_platform_get_file_size(session.progress_file_path));
    (void)nk_remove_utf8(session.progress_file_path);
}

/* #4649: keep the head of oversized plain text, discard its remainder and read the
 * next event in the same poll. */
static void test_oversized_non_json_line_keeps_its_head(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: an oversized non-JSON progress line keeps its head\n");
    PackageBuildSession session;
    package_builder_init_session(&session, "TEST80012", "Oversized Text Fixture");
    int n = snprintf(session.progress_file_path, sizeof(session.progress_file_path),
                     "%s%coversized-text.progress", native_test_get_root(),
                     nk_platform_path_separator());
    assert(n > 0 && (size_t)n < sizeof(session.progress_file_path));
    FILE *progress = nk_fopen_utf8(session.progress_file_path, "wb");
    assert(progress != NULL);
    fputs("HEADTEXT ", progress);
    for (int i = 0; i < 300 * 1024; i++) fputc('t', progress);
    fputs(" TAILTEXT\n", progress);
    fputs("{\"stage\": \"compile\", \"status\": \"START\", \"message\": \"after text\"}\n",
          progress);
    assert(fclose(progress) == 0);

    session.is_building = true;
    package_builder_poll(&session, 1000u);
    assert(session_output_has(&session, "PROGRESS_LINE_TOO_LONG"));
    assert(strncmp(package_builder_get_output_line(&session, 0), "HEADTEXT ", 9) == 0);
    assert(session_output_has(&session, "\xE2\x80\xA6"));
    assert(!session_output_has(&session, "TAILTEXT"));
    assert(strcmp(session.current_message, "after text") == 0);
    assert(session.output_line_count == 3);
    assert(strcmp(package_builder_get_output_line(&session, 2), "[compile] START: after text") == 0);
    assert(session.progress_file_offset == nk_platform_get_file_size(session.progress_file_path));
    (void)nk_remove_utf8(session.progress_file_path);
}

/* #4674: after a FAIL, a later event of a helper that has not ended yet kept the failed
 * stage but replaced the live message, so the Build screen read "Package ready." under a
 * failed compile until the card came. The failure's message now stays with its stage. */
static void test_late_pass_keeps_the_failure_message(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: a late PASS keeps the failure's message\n");
    PackageBuildSession session;
    package_builder_init_session(&session, "TEST80013", "Late Pass Fixture");
    int n = snprintf(session.progress_file_path, sizeof(session.progress_file_path),
                     "%s%clate-pass.progress", native_test_get_root(),
                     nk_platform_path_separator());
    assert(n > 0 && (size_t)n < sizeof(session.progress_file_path));
    FILE *progress = nk_fopen_utf8(session.progress_file_path, "wb");
    assert(progress != NULL);
    fputs("{\"stage\":\"compile\",\"status\":\"FAIL\",\"message\":\"Compiler missing.\"}\n"
          "{\"stage\":\"package\",\"status\":\"PASS\",\"message\":\"Package ready.\"}\n",
          progress);
    assert(fclose(progress) == 0);

    session.is_building = true; /* no child: the poll reads the lines and nothing ends */
    package_builder_poll(&session, 1000u);
    assert(session.is_building);
    assert(session.is_failed && !session.is_complete);
    assert(session.current_stage == PACKAGE_BUILD_STAGE_FAILED);
    assert(strcmp(session.current_stage_name, "compile") == 0);
    if (strcmp(session.current_message, "Compiler missing.") != 0) {
        fprintf(stderr, "live message: %s\n", session.current_message);
    }
    assert(strcmp(session.current_message, "Compiler missing.") == 0);
    assert(strcmp(session.failure_boundary, "Compiler missing.") == 0);
    /* The log still shows what the helper wrote. */
    assert(session_output_has(&session, "[package] PASS: Package ready."));
    (void)nk_remove_utf8(session.progress_file_path);
}

/* Audit 2026-11-17: allowed_hosts that join to more than the 256-byte field made the
 * manifest load fail with an empty error, so callers showed "Out of memory." or a
 * generic text. Failing before: error stayed empty. The failure now names the manifest
 * problem. */
static void test_allowed_hosts_overflow_is_named(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: allow-listed hosts overflow is named\n");
    char root[NATIVE_TEST_PATH_MAX];
    int n = snprintf(root, sizeof(root), "%s%chosts_overflow", native_test_get_root(),
                     nk_platform_path_separator());
    assert(n > 0 && (size_t)n < sizeof(root));
    bundle_test_write(root, "source/tools/nk_cli.py", "# synthetic CLI\n");
    char host[101];
    memset(host, 'h', 96);
    memcpy(host + 96, ".org", 5);
    char manifest[2048];
    n = snprintf(manifest, sizeof(manifest),
        "{\"schema_version\": 1, \"total_download_bytes\": 100, \"artifacts\": [\n"
        " {\"id\": \"cpython-embed-amd64\", \"name\": \"Synthetic CPython\", \"version\": \"3.15.1\",\n"
        "  \"url\": \"https://www.python.org/ftp/synthetic.zip\",\n"
        "  \"allowed_hosts\": [\"www.python.org\", \"%s\", \"%s\", \"%s\"],\n"
        "  \"filename\": \"synthetic.zip\", \"size_bytes\": 100,\n"
        "  \"sha256\": \"1111111111111111111111111111111111111111111111111111111111111111\",\n"
        "  \"license\": \"PSF-2.0\", \"status\": \"ready\"}\n"
        "]}\n", host, host, host);
    assert(n > 0 && (size_t)n < sizeof(manifest));
    bundle_test_write(root, "source/assets/prereq_manifest.json", manifest);
    char cli_path[NATIVE_TEST_PATH_MAX];
    bundle_test_path(cli_path, sizeof(cli_path), root, "source/tools/nk_cli.py");
    static PackagePrerequisiteList list;
    char error[256] = "";
    assert(!package_builder_load_prerequisites(cli_path, &list, error, sizeof(error)));
    printf("   error=%s\n", error);
    assert(strcmp(error, "PREREQUISITE_MANIFEST_INVALID: the allow-listed hosts are too long.") == 0);
}

/* #5540: the words a failed WinHTTP request leaves for the developer log, by its error number, so
 * that a certificate that is not accepted reads differently from a missing network. The numbers
 * are Microsoft's; the Windows build checks them against winhttp.h, and every host the words. */
static void test_winhttp_failure_words(void) {
    static const struct {
        uint32_t error;
        const char *words;
    } k_cases[] = {
        {12002u, "the request timed out"},
        {12007u, "the host name was not found"},
        {12029u, "the connection was refused or the host could not be reached"},
        {12030u, "the connection was closed"},
        {12037u, "the host's certificate was not accepted"}, /* out of date */
        {12038u, "the host's certificate was not accepted"}, /* another host's */
        {12045u, "the host's certificate was not accepted"}, /* an unknown issuer */
        {12057u, "the host's certificate was not accepted"}, /* revocation not checked */
        {12169u, "the host's certificate was not accepted"},
        {12170u, "the host's certificate was not accepted"}, /* revoked */
        {12175u, "the host's certificate was not accepted"},
        {12179u, "the host's certificate was not accepted"}, /* not for a server */
        {12152u, "WinHTTP error 12152"},
        {12157u, "WinHTTP error 12157"},
        {0u, "WinHTTP error 0"},
        {UINT32_MAX, "WinHTTP error 4294967295"},
    };
    PackageHttpResponse response;
    printf("[PACKAGE_BUILDER_TEST] Subtest: a failed WinHTTP request names its reason\n");
    for (size_t i = 0; i < sizeof(k_cases) / sizeof(k_cases[0]); i++) {
        memset(&response, 0, sizeof(response));
        const char *words = package_http_winhttp_failure(k_cases[i].error, response.failure_text,
                                                         sizeof(response.failure_text));
        printf("   %lu: %s\n", (unsigned long)k_cases[i].error, words);
        assert(strcmp(words, k_cases[i].words) == 0);
    }
    assert(strcmp(package_http_winhttp_failure(12152u, NULL, 0u), "WinHTTP failed") == 0);
}

/* #5540: what such a request leaves in its response: a cancel, else the status of an answer that
 * can't be used, else the error's words, and only one of the three. */
static void test_winhttp_open_failure_says_one_reason(void) {
    static const struct {
        bool cancelled;
        int http_status;
        uint32_t error;
        const char *refused;
        int status;
        const char *failure;
    } k_cases[] = {
        {true, 0, 12017u, NULL, 0, "the request was cancelled"},
        {true, 302, 0u, NULL, 0, "the request was cancelled"},
        {false, 302, 0u, NULL, 302, NULL},
        {false, 302, 12005u, NULL, 302, NULL}, /* the address a redirect names is not usable */
        {false, 0, 12175u, NULL, 0, "the host's certificate was not accepted"},
        {false, 0, 12152u, NULL, 0, "WinHTTP error 12152"},
    };
    printf("[PACKAGE_BUILDER_TEST] Subtest: a failed WinHTTP request says one reason\n");
    for (size_t i = 0; i < sizeof(k_cases) / sizeof(k_cases[0]); i++) {
        PackageHttpResponse response;
        memset(&response, 0, sizeof(response));
        package_http_winhttp_open_failure(&response, k_cases[i].cancelled, k_cases[i].http_status,
                                          k_cases[i].error);
        printf("   %s, status %d, %s\n", response.refused ? response.refused : "(not refused)",
               response.http_status, response.failure ? response.failure : "(no failure)");
        assert(!response.refused == !k_cases[i].refused);
        assert(!response.refused || strcmp(response.refused, k_cases[i].refused) == 0);
        assert(response.http_status == k_cases[i].status);
        assert(!response.failure == !k_cases[i].failure);
        assert(!response.failure || strcmp(response.failure, k_cases[i].failure) == 0);
    }
}

#if defined(_WIN32) || defined(_WIN64)
/* Review 2026-11-20: the WinHTTP user agent was a 64-unit buffer while nk_ach_user_agent
 * writes up to NK_ACH_USER_AGENT_MAX - 1 bytes, so a long RetroAchievements user agent failed
 * to convert, and the request came back as an unnamed failure the player answered as a retry.
 * Nothing here is sent: the session is opened and closed, and every request below is refused
 * before a session exists (its host is in no allow-list). */
static void test_native_transport_user_agent_limit(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: the native transport carries the longest user agent\n");
    char longest[NK_ACH_USER_AGENT_MAX];
    char too_long[NK_ACH_USER_AGENT_MAX + 1u];
    char carried[NK_ACH_USER_AGENT_MAX * 2u];
    for (size_t i = 0; i + 1u < sizeof longest; i++) longest[i] = (char)('a' + (int)(i % 26u));
    /* Ends in a two-byte character, so the whole of a UTF-8 agent is converted. */
    memcpy(longest + sizeof longest - 3u, "\xc3\xa9", 2u);
    longest[sizeof longest - 1u] = '\0';
    assert(strlen(longest) == NK_ACH_USER_AGENT_MAX - 1u);
    memset(too_long, 'b', sizeof too_long - 1u);
    too_long[sizeof too_long - 1u] = '\0';

    PackageHttpOptions options = {longest, NULL};
    const char *refused = package_builder_native_session_user_agent(&options, carried,
                                                                    sizeof carried);
    printf("   longest (%u bytes): %s\n", (unsigned)strlen(longest), refused ? refused : "carried");
    assert(!refused);
    assert(strcmp(carried, longest) == 0);

    options.user_agent = too_long;
    refused = package_builder_native_session_user_agent(&options, carried, sizeof carried);
    printf("   one byte over: %s\n", refused ? refused : "carried");
    assert(refused && strcmp(refused,
                             "refused: the user agent is longer than the transport carries") == 0);
    assert(carried[0] == '\0');

    options.user_agent = "NakagawaRecomp/0.1.0 \xff";
    refused = package_builder_native_session_user_agent(&options, carried, sizeof carried);
    printf("   not UTF-8: %s\n", refused ? refused : "carried");
    assert(refused && strcmp(refused, "refused: the user agent is not UTF-8") == 0);

    /* The request path names the same refusal in its response. */
    PackageHttpResponse response;
    options.user_agent = too_long;
    assert(!package_builder_native_transport_request(&options, "https://example.invalid/", "",
                                                     "GET", NULL, NULL, 0u, &response));
    assert(response.refused && strcmp(response.refused,
                                      "refused: the user agent is longer than the transport "
                                      "carries") == 0);
    options.user_agent = longest;
    assert(!package_builder_native_transport_request(&options, "https://example.invalid/", "",
                                                     "GET", NULL, NULL, 0u, &response));
    assert(!response.refused); /* refused for its host, which names no user agent */
}

/* #5540: the native transport names its failure. The address passes the host's check but is not
 * UTF-8, so WinHTTP's session opens and the request ends before it connects: nothing is sent. */
static void test_native_transport_names_its_failure(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: a failed native request names its reason\n");
    PackageHttpResponse response;
    assert(!package_builder_native_transport_request(NULL, "https://example.invalid/\xff",
                                                     "example.invalid", "GET", NULL, NULL, 0u,
                                                     &response));
    printf("   an address that can't be used: %s\n",
           response.failure ? response.failure : "(none)");
    assert(response.failure && strcmp(response.failure, "WinHTTP error 12005") == 0);
    assert(!response.refused && response.http_status == 0);
    assert(!response.context && !response.read && !response.close);
}

/* Audit F-32444050: the player's shutdown waited for a RetroAchievements request on its way,
 * up to WinHTTP's timeouts. A cancel ends the request using it (its own thread sees the cancel
 * and closes it) and refuses every later one before anything is opened. Nothing can be sent
 * here: no request names an allowed host, so the refusal's text tells the cancel's check, which
 * comes first, from the host's. A request that waits for the network is canceled further down,
 * against this test's own server. */
static void test_native_transport_cancel(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: a cancelled native request is refused unsent\n");
    PackageHttpCancel *cancel = package_http_cancel_create();
    assert(cancel != NULL);
    PackageHttpOptions options = {"NakagawaRecomp/0.0.0 (test) rcheevos/0.0.0", cancel};
    PackageHttpResponse response;
    assert(!package_builder_native_transport_request(&options, "https://example.invalid/", "",
                                                     "GET", NULL, NULL, 0u, &response));
    assert(!response.refused); /* before the cancel: refused for its host only */
    package_http_cancel(cancel);
    package_http_cancel(cancel); /* a second cancel changes nothing */
    assert(!package_builder_native_transport_request(&options, "https://example.invalid/", "",
                                                     "POST", "application/x-www-form-urlencoded",
                                                     "r=ping", 6u, &response));
    printf("   after the cancel: %s\n", response.refused ? response.refused : "(none)");
    assert(response.refused &&
           strcmp(response.refused, "refused: the request was canceled") == 0);
    assert(!response.context && !response.read && !response.close && response.http_status == 0);
    package_http_cancel_destroy(cancel);
    package_http_cancel(NULL);
    package_http_cancel_destroy(NULL);
}

/* Review of #2890: the cancel closed the request's handle and the worker went on calling WinHTTP
 * with it, a value Windows may since have given another request. Review of the launcher bundle,
 * finding 8: closing it during a call was no better, as the close could come before the call
 * had taken the handle. The transport's protocol, with a fake handle: the cancel closes no
 * handle, no call starts after a cancel, and each handle is closed once, by its request. */
typedef struct {
    int closes;
    int calls;
    char order[64];
} FakeHandleLog;

static FakeHandleLog s_fake_handle_log;

static void fake_handle_close(void *handle) {
    FakeHandleLog *log = (FakeHandleLog *)handle;
    log->closes++;
    strncat(log->order, "x", sizeof log->order - strlen(log->order) - 1u);
}

/* #5540: a call that failed keeps Windows' own number, and one that worked keeps none, with and
 * without a cancel object. */
static void test_native_transport_call_keeps_its_error(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: a failed call on a request keeps its error\n");
    for (int with_cancel = 0; with_cancel < 2; with_cancel++) {
        PackageHttpCancel *cancel = with_cancel ? package_http_cancel_create() : NULL;
        assert(!with_cancel || cancel != NULL);
        memset(&s_fake_handle_log, 0, sizeof s_fake_handle_log);
        PackageHttpCallSlot slot = {&s_fake_handle_log, fake_handle_close, false};
        uint32_t error = 1u;
        assert(package_http_call_begin(cancel, &slot));
        SetLastError(12029u);
        assert(!package_http_call_finish(cancel, &slot, false, &error));
        assert(error == 12029u);
        assert(package_http_call_begin(cancel, &slot)); /* the call before has ended */
        SetLastError(12029u);
        assert(package_http_call_finish(cancel, &slot, true, &error));
        assert(error == 0u);
        if (cancel) {
            /* It worked, but a cancel came during it: no call follows. */
            assert(package_http_call_begin(cancel, &slot));
            package_http_cancel(cancel);
            assert(!package_http_call_finish(cancel, &slot, true, &error));
        }
        package_http_call_release(cancel, &slot);
        assert(s_fake_handle_log.closes == 1);
        package_http_cancel_destroy(cancel);
    }
}

/* One call on the slot, as the transport makes it: the cancel may come during it. */
static bool fake_call(PackageHttpCancel *cancel, PackageHttpCallSlot *slot, bool cancel_during) {
    if (!package_http_call_begin(cancel, slot)) return false;
    FakeHandleLog *log = (FakeHandleLog *)slot->handle;
    assert(log->closes == 0); /* a call never starts on a closed handle */
    log->calls++;
    strncat(log->order, "c", sizeof log->order - strlen(log->order) - 1u);
    if (cancel_during) {
        package_http_cancel(cancel); /* the other thread, while this call waits */
        /* The cancel is a flag: it closed nothing under the call. */
        assert(log->closes == 0 && !slot->closed_by_cancel);
    }
    return package_http_call_end(cancel, slot);
}

static void test_native_transport_cancel_ordering(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: a cancel closes no handle; its request closes it, "
           "once\n");
    for (int when = 0; when < 4; when++) {
        /* 0: no cancel; 1: before the first call; 2: during the second; 3: after the second */
        PackageHttpCancel *cancel = package_http_cancel_create();
        assert(cancel != NULL);
        memset(&s_fake_handle_log, 0, sizeof s_fake_handle_log);
        PackageHttpCallSlot slot = {&s_fake_handle_log, fake_handle_close, false};
        if (when == 1) package_http_cancel(cancel);
        bool open = fake_call(cancel, &slot, false);
        if (open) open = fake_call(cancel, &slot, when == 2);
        if (when == 3) package_http_cancel(cancel);
        if (open) open = fake_call(cancel, &slot, false);
        const bool more = fake_call(cancel, &slot, false);
        package_http_call_release(cancel, &slot);
        package_http_call_release(cancel, &slot); /* a second release closes nothing */
        printf("   cancel %s: %s\n",
               when == 0 ? "never" : when == 1 ? "first" : when == 2 ? "in a call" : "between",
               s_fake_handle_log.order);
        static const char *const k_order[] = {"ccccx", "x", "ccx", "ccx"};
        assert(strcmp(s_fake_handle_log.order, k_order[when]) == 0);
        assert(s_fake_handle_log.closes == 1);
        assert(more == (when == 0));
        assert(slot.handle == NULL && !slot.closed_by_cancel);
        package_http_cancel_destroy(cancel);
    }
    /* No cancel object: the slot is the request's own. */
    memset(&s_fake_handle_log, 0, sizeof s_fake_handle_log);
    PackageHttpCallSlot own = {&s_fake_handle_log, fake_handle_close, false};
    assert(fake_call(NULL, &own, false));
    package_http_call_release(NULL, &own);
    assert(strcmp(s_fake_handle_log.order, "cx") == 0);
    assert(!package_http_call_begin(NULL, &own)); /* released: no handle */

    /* One cancel belongs to a batch, not one request's in-progress call. */
    PackageHttpCancel *batch = package_http_cancel_create();
    FakeHandleLog first = {0};
    FakeHandleLog second = {0};
    PackageHttpCallSlot slots[] = {
        {&first, fake_handle_close, false},
        {&second, fake_handle_close, false},
    };
    assert(batch != NULL);
    assert(package_http_call_begin(batch, &slots[0]));
    assert(package_http_call_begin(batch, &slots[1]));
    package_http_cancel(batch);
    for (size_t i = 0; i < 2; i++) {
        assert(!package_http_call_end(batch, &slots[i]));
        package_http_call_release(batch, &slots[i]);
        assert(!package_http_call_begin(batch, &slots[i]));
    }
    assert(first.closes == 1 && second.closes == 1);
    package_http_cancel_destroy(batch);
}

/* Review of the launcher bundle, finding 8: a cancel ended a request by closing its handle from
 * the thread that canceled, while the request's own thread was inside a synchronous WinHTTP
 * call on it. Microsoft's page on WinHttpCloseHandle says never to do that: the close can come
 * before the call has taken the handle, and the call then runs on a value WinHTTP may have given
 * to another request. The requests are asynchronous now. Their own thread waits for WinHTTP in
 * short steps, sees the cancel between them and closes the handle itself.
 *
 * The cases below run the real transport against a server of their own on 127.0.0.1 that stalls
 * where each one says (package_builder_test_http_loopback sends every request there, without
 * TLS). Nothing leaves this computer. */
typedef enum {
    LOOPBACK_STALL_CONNECT, /* the connection is never taken up */
    LOOPBACK_STALL_HEADERS, /* the request is read, and no answer comes */
    LOOPBACK_STALL_BODY,    /* the headers and the first bytes come, then nothing */
    LOOPBACK_ANSWER,        /* the whole answer */
    LOOPBACK_REDIRECT       /* a redirect to another address, which gives the whole answer */
} LoopbackMode;

#define LOOPBACK_BODY_SIZE 200000u
#define LOOPBACK_FIRST_BYTES 1000u
/* What "at once" means for a cancel: the request's thread looks every 100 ms. */
#define LOOPBACK_PROMPT_MS 1000u

typedef struct {
    SOCKET listener;
    unsigned short port;
    LoopbackMode mode;
    HANDLE thread;
    HANDLE stalled; /* set once the server has reached the point where it sends no more */
    HANDLE release; /* set by the test: the server ends */
    int requests;
    char request[2048]; /* the head of the request it read last */
} LoopbackServer;

static unsigned char loopback_byte(size_t index) {
    return (unsigned char)(index * 31u + 7u);
}

static bool loopback_read_head(SOCKET peer, char *head, size_t size) {
    size_t used = 0;
    head[0] = '\0';
    while (used + 1u < size) {
        int got = recv(peer, head + used, (int)(size - 1u - used), 0);
        if (got <= 0) return false;
        used += (size_t)got;
        head[used] = '\0';
        const char *end = strstr(head, "\r\n\r\n");
        if (end) {
            /* With a body, all of it: the test compares what was sent. */
            const char *length = strstr(head, "\r\nContent-Length: ");
            const size_t body = length && length < end ? (size_t)atoi(length + 18) : 0u;
            if (used >= (size_t)(end + 4 - head) + body) return true;
        }
    }
    return false;
}

static void loopback_send(SOCKET peer, const char *bytes, size_t size) {
    while (size > 0) {
        int sent = send(peer, bytes, (int)(size > 65536u ? 65536u : size), 0);
        if (sent <= 0) return;
        bytes += sent;
        size -= (size_t)sent;
    }
}

static void loopback_send_body(SOCKET peer, size_t count) {
    static char body[LOOPBACK_BODY_SIZE];
    for (size_t i = 0; i < count; i++) body[i] = (char)loopback_byte(i);
    loopback_send(peer, body, count);
}

/* Says that all was sent, waits for the other side to close, and closes. */
static void loopback_finish(SOCKET peer) {
    char rest[256];
    DWORD wait_ms = 2000;
    (void)shutdown(peer, SD_SEND);
    (void)setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, (const char *)&wait_ms, sizeof wait_ms);
    while (recv(peer, rest, sizeof rest, 0) > 0) {
    }
    closesocket(peer);
}

static DWORD WINAPI loopback_server_thread(void *context) {
    LoopbackServer *server = (LoopbackServer *)context;
    char head[256];
    if (server->mode == LOOPBACK_STALL_CONNECT) {
        /* SO_CONDITIONAL_ACCEPT: nothing answers a connection until accept is called, and it
           never is. */
        SetEvent(server->stalled);
        WaitForSingleObject(server->release, INFINITE);
        return 0;
    }
    for (;;) {
        SOCKET peer = INVALID_SOCKET;
        while (peer == INVALID_SOCKET) {
            fd_set readable;
            struct timeval step = {0, 50000};
            FD_ZERO(&readable);
            FD_SET(server->listener, &readable);
            if (select(0, &readable, NULL, NULL, &step) > 0) {
                peer = accept(server->listener, NULL, NULL);
                if (peer == INVALID_SOCKET) return 1;
            } else if (WaitForSingleObject(server->release, 0) == WAIT_OBJECT_0) {
                return 0;
            }
        }
        if (!loopback_read_head(peer, server->request, sizeof server->request)) {
            closesocket(peer);
            return 1;
        }
        server->requests++;
        if (server->mode == LOOPBACK_STALL_HEADERS) {
            SetEvent(server->stalled);
            WaitForSingleObject(server->release, INFINITE);
            closesocket(peer);
            return 0;
        }
        if (server->mode == LOOPBACK_REDIRECT && server->requests == 1) {
            static const char moved[] =
                "HTTP/1.1 302 Found\r\nLocation: https://example.invalid/whole\r\n"
                "Content-Length: 0\r\nConnection: close\r\n\r\n";
            loopback_send(peer, moved, sizeof moved - 1u);
            loopback_finish(peer);
            continue;
        }
        int length = snprintf(head, sizeof head,
                              "HTTP/1.1 200 OK\r\nContent-Length: %u\r\nConnection: close\r\n\r\n",
                              (unsigned)LOOPBACK_BODY_SIZE);
        loopback_send(peer, head, (size_t)length);
        if (server->mode == LOOPBACK_STALL_BODY) {
            loopback_send_body(peer, LOOPBACK_FIRST_BYTES);
            SetEvent(server->stalled);
            WaitForSingleObject(server->release, INFINITE);
            closesocket(peer);
            return 0;
        }
        loopback_send_body(peer, LOOPBACK_BODY_SIZE);
        loopback_finish(peer);
        SetEvent(server->stalled);
        return 0;
    }
}

static void loopback_start(LoopbackServer *server, LoopbackMode mode) {
    WSADATA winsock;
    struct sockaddr_in address;
    int address_size = (int)sizeof address;
    memset(server, 0, sizeof *server);
    server->mode = mode;
    assert(WSAStartup(MAKEWORD(2, 2), &winsock) == 0);
    server->listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    assert(server->listener != INVALID_SOCKET);
    if (mode == LOOPBACK_STALL_CONNECT) {
        BOOL conditional = TRUE;
        assert(setsockopt(server->listener, SOL_SOCKET, SO_CONDITIONAL_ACCEPT,
                          (const char *)&conditional, sizeof conditional) == 0);
    }
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(server->listener, (const struct sockaddr *)&address, sizeof address) == 0);
    assert(listen(server->listener, 4) == 0);
    assert(getsockname(server->listener, (struct sockaddr *)&address, &address_size) == 0);
    server->port = ntohs(address.sin_port);
    server->stalled = CreateEventW(NULL, TRUE, FALSE, NULL);
    server->release = CreateEventW(NULL, TRUE, FALSE, NULL);
    assert(server->stalled && server->release);
    server->thread = CreateThread(NULL, 0, loopback_server_thread, server, 0, NULL);
    assert(server->thread != NULL);
    package_builder_test_http_loopback(server->port);
}

static void loopback_stop(LoopbackServer *server) {
    package_builder_test_http_loopback(0);
    SetEvent(server->release);
    assert(WaitForSingleObject(server->thread, 10000) == WAIT_OBJECT_0);
    CloseHandle(server->thread);
    CloseHandle(server->stalled);
    CloseHandle(server->release);
    closesocket(server->listener);
    WSACleanup();
}

/* One request by the native transport on a thread of its own, as the player makes them. */
typedef struct {
    PackageHttpCancel *cancel;
    HANDLE thread;
    HANDLE reading; /* set once the first bytes of the body were read */
    bool post;      /* one POST with a body, as a RetroAchievements request is sent */
    DWORD thread_id;
    bool opened;
    bool read_failed;
    bool body_matches;
    bool has_content_length;
    uint64_t content_length;
    int http_status;
    size_t received;
    char refused[64];
    char failure[64];
    char final_url[128];
} LoopbackClient;

static DWORD WINAPI loopback_client_thread(void *context) {
    LoopbackClient *client = (LoopbackClient *)context;
    PackageHttpOptions options = {NULL, client->cancel};
    PackageHttpResponse response;
    static unsigned char buffer[8192];
    client->thread_id = GetCurrentThreadId();
    if (client->post) {
        /* The body is the caller's for the length of the call only: the transport keeps its own. */
        char body[8] = "r=ping";
        client->opened = package_builder_native_transport_request(
            &options, "https://example.invalid/file", "example.invalid", "POST",
            "application/x-www-form-urlencoded", body, 6u, &response);
        memset(body, 'x', sizeof body);
    } else {
        client->opened = package_builder_native_transport()(
            &options, "https://example.invalid/file", "example.invalid", &response);
    }
    snprintf(client->refused, sizeof client->refused, "%s", response.refused ? response.refused : "");
    snprintf(client->failure, sizeof client->failure, "%s", response.failure ? response.failure : "");
    client->http_status = response.http_status;
    if (!client->opened) return 0;
    snprintf(client->final_url, sizeof client->final_url, "%s",
             response.final_url ? response.final_url : "");
    client->has_content_length = response.has_content_length;
    client->content_length = response.content_length;
    client->body_matches = true;
    for (;;) {
        size_t got = 0;
        if (!response.read(response.context, buffer, sizeof buffer, &got)) {
            client->read_failed = true;
            break;
        }
        if (got == 0) break;
        for (size_t i = 0; i < got; i++) {
            if (buffer[i] != loopback_byte(client->received + i)) client->body_matches = false;
        }
        client->received += got;
        if (client->received >= LOOPBACK_FIRST_BYTES) SetEvent(client->reading);
    }
    response.close(response.context);
    return 0;
}

static void loopback_client_start(LoopbackClient *client, PackageHttpCancel *cancel, bool post) {
    memset(client, 0, sizeof *client);
    client->cancel = cancel;
    client->post = post;
    client->reading = CreateEventW(NULL, TRUE, FALSE, NULL);
    assert(client->reading != NULL);
    (void)package_builder_test_winhttp_close_thread(); /* forget the requests before */
    client->thread = CreateThread(NULL, 0, loopback_client_thread, client, 0, NULL);
    assert(client->thread != NULL);
}

/* Waits for the client's thread. False when it has not ended within limit_ms. */
static bool loopback_client_join(LoopbackClient *client, DWORD limit_ms) {
    const bool ended = WaitForSingleObject(client->thread, limit_ms) == WAIT_OBJECT_0;
    if (ended) {
        CloseHandle(client->thread);
        CloseHandle(client->reading);
    }
    return ended;
}

/* What every request shares with WinHTTP is given back once WinHTTP has let go of the handle. */
static void loopback_assert_nothing_left(void) {
    for (int tries = 0; tries < 300 && package_builder_test_winhttp_calls_alive() != 0; tries++) {
        Sleep(10);
    }
    assert(package_builder_test_winhttp_calls_alive() == 0);
}

static void test_winhttp_loopback_answers(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: the native transport reads a whole answer and "
           "follows a redirect\n");
    for (int kind = 0; kind < 3; kind++) {
        const bool redirect = kind == 1;
        const bool post = kind == 2;
        LoopbackServer server;
        LoopbackClient client;
        loopback_start(&server, redirect ? LOOPBACK_REDIRECT : LOOPBACK_ANSWER);
        loopback_client_start(&client, NULL, post);
        assert(loopback_client_join(&client, 20000));
        const unsigned long closed_by = package_builder_test_winhttp_close_thread();
        loopback_stop(&server);
        printf("   %s: status %d, %u of %u bytes, %d request(s)\n",
               redirect ? "redirect" : post ? "POST" : "answer", client.http_status,
               (unsigned)client.received, (unsigned)LOOPBACK_BODY_SIZE, server.requests);
        assert(client.opened && client.http_status == 200 && !client.read_failed);
        assert(client.has_content_length && client.content_length == LOOPBACK_BODY_SIZE);
        assert(client.received == LOOPBACK_BODY_SIZE && client.body_matches);
        assert(server.requests == (redirect ? 2 : 1));
        assert(strcmp(client.final_url, redirect ? "https://example.invalid/whole"
                                                 : "https://example.invalid/file") == 0);
        assert(strstr(server.request, redirect ? "GET /whole HTTP/1.1\r\n"
                                      : post ? "POST /file HTTP/1.1\r\n"
                                             : "GET /file HTTP/1.1\r\n") == server.request);
        if (post) {
            const char *sent = strstr(server.request, "\r\n\r\n");
            assert(sent != NULL && strcmp(sent + 4, "r=ping") == 0);
            assert(strstr(server.request,
                          "\r\nContent-Type: application/x-www-form-urlencoded\r\n"));
            assert(strstr(server.request, "\r\nContent-Length: 6\r\n"));
        }
        assert(strstr(server.request, "\r\nUser-Agent: NakagawaRecomp/PrerequisiteBootstrap\r\n"));
        assert(closed_by == client.thread_id);
        loopback_assert_nothing_left();
    }
}

static void test_winhttp_cancel_at_each_stage(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: a cancel ends a stalled request at once, and its "
           "own thread closes it\n");
    static const struct {
        LoopbackMode mode;
        const char *name;
    } stages[] = {
        {LOOPBACK_STALL_CONNECT, "connecting"},
        {LOOPBACK_STALL_HEADERS, "waiting for the headers"},
        {LOOPBACK_STALL_BODY, "in the body"},
    };
    /* Every stage runs before the first one is judged, so that a run that fails says how each
       of them went. */
    LoopbackClient clients[sizeof stages / sizeof stages[0]];
    ULONGLONG took[sizeof stages / sizeof stages[0]];
    unsigned long closed_by[sizeof stages / sizeof stages[0]];
    bool ended[sizeof stages / sizeof stages[0]];
    for (size_t i = 0; i < sizeof stages / sizeof stages[0]; i++) {
        LoopbackServer server;
        LoopbackClient *client = &clients[i];
        PackageHttpCancel *cancel = package_http_cancel_create();
        assert(cancel != NULL);
        loopback_start(&server, stages[i].mode);
        loopback_client_start(client, cancel, false);
        assert(WaitForSingleObject(server.stalled, 10000) == WAIT_OBJECT_0);
        if (stages[i].mode == LOOPBACK_STALL_BODY) {
            assert(WaitForSingleObject(client->reading, 10000) == WAIT_OBJECT_0);
        }
        Sleep(400); /* the request's thread is waiting for the server now */
        assert(WaitForSingleObject(client->thread, 0) == WAIT_TIMEOUT);

        const ULONGLONG asked = GetTickCount64();
        package_http_cancel(cancel);
        package_http_cancel(cancel); /* a second cancel changes nothing */
        ended[i] = loopback_client_join(client, 60000);
        took[i] = GetTickCount64() - asked;
        closed_by[i] = package_builder_test_winhttp_close_thread();
        printf("   %s: ended %s%u ms after the cancel; the handle was closed by %s\n",
               stages[i].name, ended[i] ? "" : "not within ", (unsigned)took[i],
               closed_by[i] == client->thread_id ? "the request's own thread"
               : closed_by[i] == GetCurrentThreadId() ? "THE THREAD THAT CANCELED"
                                                      : "another thread");
        fflush(stdout);
        assert(ended[i]);
        loopback_stop(&server);
        loopback_assert_nothing_left();
        package_http_cancel_destroy(cancel);
    }
    for (size_t i = 0; i < sizeof stages / sizeof stages[0]; i++) {
        const LoopbackClient *client = &clients[i];
        assert(took[i] < LOOPBACK_PROMPT_MS);
        assert(closed_by[i] == client->thread_id);
        if (stages[i].mode == LOOPBACK_STALL_BODY) {
            assert(client->opened && client->http_status == 200 && client->read_failed);
            assert(client->received >= LOOPBACK_FIRST_BYTES &&
                   client->received < LOOPBACK_BODY_SIZE);
            assert(client->body_matches);
        } else {
            /* The request may already have been sent, so a cancel here is no refusal. */
            assert(!client->opened && client->http_status == 0 && client->refused[0] == '\0');
            assert(strcmp(client->failure, "the request was cancelled") == 0);
        }
    }
}

/* Go offline uses no per-request cancel, including while a body read is stalled. Every
 * request must end promptly, and only its worker may close its WinHTTP handle. */
static void test_winhttp_go_offline_ends_stalled_download(void) {
    static const LoopbackMode stages[] = {LOOPBACK_STALL_HEADERS, LOOPBACK_STALL_BODY};
    for (size_t i = 0; i < sizeof stages / sizeof stages[0]; i++) {
        LoopbackServer server;
        LoopbackClient client;
        loopback_start(&server, stages[i]);
        loopback_client_start(&client, NULL, false);
        assert(WaitForSingleObject(server.stalled, 10000) == WAIT_OBJECT_0);
        if (stages[i] == LOOPBACK_STALL_BODY)
            assert(WaitForSingleObject(client.reading, 10000) == WAIT_OBJECT_0);
        assert(WaitForSingleObject(client.thread, 0) == WAIT_TIMEOUT);
        const ULONGLONG asked = GetTickCount64();
        nk_offline_force_for_test(true);
        package_http_end_all();
        const bool ended = loopback_client_join(&client, 10000);
        const ULONGLONG took = GetTickCount64() - asked;
        const unsigned long closed_by = package_builder_test_winhttp_close_thread();
        nk_offline_force_for_test(false);
        loopback_stop(&server);
        assert(ended && took < LOOPBACK_PROMPT_MS);
        assert(closed_by == client.thread_id);
        if (stages[i] == LOOPBACK_STALL_BODY) {
            assert(client.opened && client.read_failed &&
                   client.received < LOOPBACK_BODY_SIZE);
        } else {
            assert(!client.opened && client.http_status == 0);
            assert(strcmp(client.refused, PACKAGE_HTTP_REFUSED_OFFLINE) == 0);
        }
        loopback_assert_nothing_left();
    }
    puts("[PACKAGE_BUILDER_TEST] Go offline ends stalled WinHTTP downloads: PASS");
}

/* The build tools' own download had no cancel at all: Cancel and closing the launcher set a flag
 * that was read between two reads, so a download that had stalled kept both waiting until
 * WinHTTP's own limit of 30 seconds ran out. */
static void test_bootstrap_download_cancel_is_prompt(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: Cancel ends a stalled build tools download at once\n");
    static PackageBootstrapSession session;
    LoopbackServer server;
    PackagePrerequisite item;
    char data_root[NK_MAX_PATH];
    char code[48];
    char message[512];
    bool finished = false;
    bool succeeded = true;
    int n = snprintf(data_root, sizeof data_root, "%s\\bootstrap-cancel", native_test_get_root());
    assert(n > 0 && (size_t)n < sizeof data_root);
    assert(nk_platform_mkdir_p(data_root));
    memset(&item, 0, sizeof item);
    snprintf(item.id, sizeof item.id, "cpython-embed-amd64");
    snprintf(item.name, sizeof item.name, "Synthetic Python");
    snprintf(item.filename, sizeof item.filename, "python.zip");
    snprintf(item.url, sizeof item.url, "https://example.invalid/python.zip");
    snprintf(item.host, sizeof item.host, "example.invalid");
    snprintf(item.allowed_hosts, sizeof item.allowed_hosts, "example.invalid");
    snprintf(item.sha256, sizeof item.sha256, "%064d", 0);
    item.size_bytes = LOOPBACK_BODY_SIZE;

    loopback_start(&server, LOOPBACK_STALL_BODY);
    memset(&session, 0, sizeof session);
    assert(package_builder_bootstrap_python_start(&session, &item, data_root));
    assert(WaitForSingleObject(server.stalled, 10000) == WAIT_OBJECT_0);
    Sleep(400); /* the download is waiting for bytes that never come */
    assert(package_builder_bootstrap_python_poll(&session, NULL, &finished, &succeeded, code,
                                                 sizeof code, message, sizeof message));
    assert(!finished);

    const ULONGLONG asked = GetTickCount64();
    package_builder_bootstrap_python_cancel(&session);
    package_builder_bootstrap_python_close(&session); /* as closing the launcher does */
    const ULONGLONG took = GetTickCount64() - asked;
    loopback_stop(&server);
    assert(package_builder_bootstrap_python_poll(&session, NULL, &finished, &succeeded, code,
                                                 sizeof code, message, sizeof message));
    printf("   ended %u ms after Cancel: %s: %s\n", (unsigned)took, code, message);
    fflush(stdout);
    assert(finished && !succeeded);
    assert(took < LOOPBACK_PROMPT_MS);
    assert(strcmp(code, "INSTALL_CANCELLED") == 0);
    assert(strcmp(message, "The download was canceled. Temporary bytes were discarded.") == 0);
    assert(!nk_platform_file_exists(session.archive_path));
    loopback_assert_nothing_left();
}
#endif

/* Audit 2026-11-17: the build tools' fetch start reset a running session and spawned
 * into its process slot, orphaning the live child, where package_builder_start refuses.
 * Failing before: the start cleared is_building and returned a manifest error. It now
 * refuses a running session and leaves it untouched. */
/* #5103: the host keeps a running build going (Android: a foreground service whose notification
 * shows the title and percent) and stops when it ends. It is told the build's state only when
 * something it shows changes, and a session that is not building reads as no build at all. */
static void test_host_state_follows_the_build(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: the host is told when a build starts, moves and ends\n");
    PackageBuildSession session;
    PackageBuildHostState idle, state, again;
    package_builder_init_session(&session, "TEST80012", "Host State Fixture");
    package_builder_host_state(&session, &idle);
    assert(!idle.running && idle.percent == 0 && idle.process_id == 0 && idle.title[0] == '\0');
    package_builder_host_state(NULL, &state);
    assert(!package_builder_host_state_changed(&idle, &state));

    /* Running, before the compile stage counts its parts: no percent yet. */
    session.is_building = true;
    session.process.process_id = 4242;
    package_builder_host_state(&session, &state);
    assert(state.running && state.percent == -1 && state.process_id == 4242);
    assert(strcmp(state.title, "Host State Fixture") == 0);
    assert(package_builder_host_state_changed(&idle, &state));

    /* Parts done move the percent; the same state is no change. */
    session.parts_total = 8u;
    session.parts_completed = 6u;
    package_builder_host_state(&session, &again);
    assert(again.percent == 75);
    assert(package_builder_host_state_changed(&state, &again));
    package_builder_host_state(&session, &state);
    assert(!package_builder_host_state_changed(&again, &state));
    /* A count past the total reads as done, never more. */
    session.parts_completed = 9u;
    package_builder_host_state(&session, &state);
    assert(state.percent == 100);

    /* Any end (done, failed, cancelled, or a cancelled child still ending) is one change to
       idle. */
    session.is_building = false;
    session.stop_pending = true;
    session.is_cancelled = true;
    package_builder_host_state(&session, &again);
    assert(!again.running && again.process_id == 0 && again.title[0] == '\0');
    assert(package_builder_host_state_changed(&state, &again));
    assert(!package_builder_host_state_changed(&idle, &again));
    printf("[PACKAGE_BUILDER_TEST] the host is told when a build starts, moves and ends PASS\n");
}

/* #5665: closing the player waited for the build tools' fetcher without a limit, so one stuck on its
 * connection kept the window open. This child never looks at the cancel file; the stop leaves the
 * signal, ends the child after its grace and returns. 10 seconds is the grace, the terminate wait
 * and room for a busy PC; the child itself would wait CHILD_RELEASE_WAIT_MS. */
static void test_prerequisite_stop_ends_a_fetch_that_ignores_the_cancel(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: closing ends a build tools fetch that is stuck\n");
    char ready[NK_MAX_PATH];
    char release[NK_MAX_PATH];
    const char *root = native_test_get_root();
    char sep = nk_platform_path_separator();
    int n = snprintf(ready, sizeof(ready), "%s%cstuck-fetch.ready", root, sep);
    assert(n > 0 && (size_t)n < sizeof(ready));
    n = snprintf(release, sizeof(release), "%s%cstuck-fetch.release", root, sep);
    assert(n > 0 && (size_t)n < sizeof(release));
    (void)remove(ready);
    (void)remove(release);
    const char *child_argv[] = { s_self_executable, "--child-wait-for-release", ready, release,
                                 NULL };
    PackageBuildSession session;
    package_builder_init_session(&session, "TEST80014", "Stuck Fetch Fixture");
    n = snprintf(session.cancel_file_path, sizeof(session.cancel_file_path),
                 "%s%cstuck-fetch.signal", root, sep);
    assert(n > 0 && (size_t)n < sizeof(session.cancel_file_path));
    (void)remove(session.cancel_file_path);
    assert(nk_platform_spawn_tool(s_self_executable, child_argv, NULL, NULL, NULL,
                                  &session.process));
    session.is_building = true;
    assert(wait_for_path(ready, 10000));

    uint64_t before = route_now_ms();
    package_builder_stop_prerequisite_fetch(&session);
    assert(route_now_ms() - before < 10000u);
    assert(nk_platform_file_exists(session.cancel_file_path));
    assert(!session.is_building && session.is_cancelled && !session.stop_pending);
    assert(!session.process.is_active);

    /* One that ends by itself within the grace is reaped with its own result, not ended. */
    (void)remove(ready);
    package_builder_init_session(&session, "TEST80015", "Ending Fetch Fixture");
    assert(touch_path(release));
    assert(nk_platform_spawn_tool(s_self_executable, child_argv, NULL, NULL, NULL,
                                  &session.process));
    session.is_building = true;
    package_builder_stop_prerequisite_fetch(&session);
    assert(!session.is_building && !session.is_cancelled && session.exit_code == 0);
}

static void test_prerequisite_fetch_refuses_a_running_session(void) {
    printf("[PACKAGE_BUILDER_TEST] Subtest: build tools fetch refuses a running session\n");
    PackageBuildSession session;
    package_builder_init_session(&session, "TEST80011", "Running Session Fixture");
    session.is_building = true;
    snprintf(session.current_message, sizeof(session.current_message), "child running");
    NkResult result = package_builder_start_prerequisite_fetch(
        &session, "missing-python", "missing/tools/nk_cli.py", native_test_get_root(),
        native_test_get_root(), false);
    assert(result == NK_ERROR_ALREADY_EXISTS);
    assert(session.is_building);
    assert(strcmp(session.current_message, "child running") == 0);
    assert(session.failure_code[0] == '\0');
}

/* tools/test_native_host_backends.py owns both loopback ports. The second is bound
   but never listens. Plain HTTP exercises the client, not certificate validation. */
static void test_native_http(unsigned short port, unsigned short closed) {
    const char *url = "https://one.invalid/file";
    const char *hosts = "one.invalid;two.invalid";
    char plain[32]; /* the same address without the s */
    PackageHttpOptions options = {"NakagawaRecomp/Test", package_http_cancel_create()};
    PackageHttpResponse r;
    unsigned char data[8];
    size_t got;
    assert(port && closed && options.cancel);
    package_builder_test_http_loopback(closed);
    assert(!package_builder_native_transport_request(&options, url, hosts, "GET", NULL, NULL, 0, &r));
    assert(r.failure && !r.refused);
    package_builder_test_http_loopback(port);
    assert(!package_builder_native_transport_request(&options, url, "two.invalid", "GET", NULL, NULL, 0, &r));
    snprintf(plain, sizeof plain, "%.4s%s", url, url + strlen("https"));
    assert(!package_builder_native_transport_request(&options, plain, hosts, "GET", NULL, NULL, 0, &r));
#if defined(__linux__)
    assert(!package_builder_native_transport_request(&options, url, hosts, "POST",
                                                      "application/x-www-form-urlencoded", "a=b", 3, &r));
#endif
    /* A single request returns the redirect itself, even to an allowed host. */
    assert(package_builder_native_transport_request(&options, url, hosts, "GET", NULL, NULL, 0, &r));
    assert(r.http_status == 302 && strcmp(r.final_url, url) == 0);
    r.close(r.context);
    assert(package_builder_native_transport_get_following(&options, url, hosts, &r));
    assert(r.http_status == 200 && strcmp(r.final_url, "https://two.invalid/answer") == 0);
    assert(r.has_content_length && r.content_length == 1);
    assert(r.read(r.context, data, sizeof data, &got) && got == 1 && data[0] == 'x');
    assert(r.read(r.context, data, sizeof data, &got) && got == 0);
    r.close(r.context);
    /* The rejected destination is reported for the caller's final-URL check. */
    assert(package_builder_native_transport_get_following(&options, url, "one.invalid", &r));
    assert(r.http_status == 302 && strcmp(r.final_url, "https://two.invalid/answer") == 0);
    assert(!package_builder_url_allowed(r.final_url, "one.invalid"));
    r.close(r.context);
    /* A short body can fail during open, on read or at the caller's length check. */
    if (package_builder_native_transport_request(&options, "https://one.invalid/short", hosts,
                                                  "GET", NULL, NULL, 0, &r)) {
        assert(r.http_status == 200 && r.has_content_length && r.content_length == 2);
        size_t total = 0;
        while (r.read(r.context, data, sizeof data, &got) && got) total += got;
        assert(total < r.content_length);
        r.close(r.context);
    } else {
        assert(r.failure && !r.refused);
    }
    assert(!package_builder_native_transport_request(&options, "https://one.invalid/slow", hosts,
                                                      "GET", NULL, NULL, 0, &r));
    assert(r.failure && !r.refused);
    assert(package_builder_native_transport_request(&options, "https://one.invalid/cancel", hosts,
                                                     "GET", NULL, NULL, 0, &r));
    assert(r.read(r.context, data, sizeof data, &got) && got == 1 && data[0] == 'x');
    package_http_cancel(options.cancel);
    assert(!r.read(r.context, data, sizeof data, &got));
    r.close(r.context);
    package_http_cancel_destroy(options.cancel);
    package_builder_test_http_loopback(0);
}

int main(int argc, char *argv[]) {
    /* As the player does: a route test passes folders the PC's code page can't hold (#5618). */
    (void)nk_platform_init_utf8_main(&argc, &argv);
    if (argc == 2 && strcmp(argv[1], "--child-exit-zero") == 0) return 0;
    if (argc == 2 && strcmp(argv[1], "--child-exit-three") == 0) return 3;
    if (argc == 4 && strcmp(argv[1], "--native-http") == 0) {
        native_test_create_root("native-http");
        native_test_isolate_user_data_roots();
        if (!package_builder_can_download()) {
            puts("SKIP native HTTP needs WinHTTP or system libcurl");
            return 77;
        }
        test_native_http((unsigned short)atoi(argv[2]), (unsigned short)atoi(argv[3]));
        return 0;
    }
#if defined(_WIN32) || defined(_WIN64)
    if ((argc == 2 || argc == 3) && strcmp(argv[1], "--winhttp-cancel") == 0) {
        /* The native transport's cancel alone, against this test's own server on 127.0.0.1;
           with a second word, one part of it. */
        const char *part = argc == 3 ? argv[2] : "";
        native_test_create_root("winhttp-cancel");
        native_test_isolate_user_data_roots();
        if (!part[0] || strcmp(part, "protocol") == 0) {
            test_native_transport_call_keeps_its_error();
            test_native_transport_cancel();
            test_native_transport_cancel_ordering();
        }
        if (!part[0] || strcmp(part, "answers") == 0) test_winhttp_loopback_answers();
        if (!part[0] || strcmp(part, "stages") == 0) test_winhttp_cancel_at_each_stage();
        if (!part[0] || strcmp(part, "offline") == 0)
            test_winhttp_go_offline_ends_stalled_download();
        if (!part[0] || strcmp(part, "tools") == 0) test_bootstrap_download_cancel_is_prompt();
        puts("[PACKAGE_BUILDER_TEST] the native transport's cancel PASS");
        return 0;
    }
#endif
    if (argc == 5 && strcmp(argv[1], "--child-hold-build-lock") == 0) {
        return run_child_hold_build_lock(argv[2], argv[3], argv[4]);
    }
#if !defined(_WIN32) && !defined(_WIN64) && !defined(__ANDROID__)
    if (argc == 4 && strcmp(argv[1], "--child-outlive-stop") == 0) {
        return run_child_outlive_stop(argv[2], argv[3]);
    }
#endif
    if (argc == 4 && strcmp(argv[1], "--child-wait-for-release") == 0) {
        return child_wait_for_release(argv[2], argv[3]);
    }
    static const char *const failed_build_modes[] = {
        "--interrupted-build", "--reported-failure", "--disk-full-build",
        "--errno-28-build", "--disk-full-oserror-build", "--disk-full-make-build",
        "--disk-full-period-build", "--disk-full-warning-build",
        "--disk-full-warning-last-build", "--disk-full-filename-build",
        "--disk-full-error-path-build", "--disk-full-winerror-build",
        "--disk-full-make-stop-build", "--disk-full-localized-build",
        "--disk-full-helper-code-build", "--disk-full-continuing-build",
        "--disk-full-cut-tail-build", "--winerror-112-build",
        "--disk-full-warning-name-build", "--disk-full-localized-winerror-build",
        "--disk-full-two-names-build", "--disk-full-hash-error-build",
        "--disk-full-hash-error-phrase-build", "--disk-full-word-after-build",
        "--disk-full-ignored-build", "--disk-full-localized-warning-build",
        "--disk-full-open-quote-build", "--disk-full-open-quote-colon-build"
    };
    if (argc > 2) {
        for (size_t m = 0u; m < sizeof(failed_build_modes) / sizeof(failed_build_modes[0]); ++m) {
            if (strcmp(argv[1], failed_build_modes[m]) == 0) return run_failed_build(argc, argv);
        }
    }
    if (argc > 2 && (strcmp(argv[1], "--typed-disk-full-build") == 0 ||
                     strcmp(argv[1], "--pass-then-exit-three-build") == 0)) {
        return run_one_event_build(argc, argv);
    }
    if (argc > 2 && strcmp(argv[1], "--build-speed-probe") == 0) {
        return run_build_speed_probe(argc, argv);
    }
    if ((argc == 3 && strcmp(argv[1], "-c") == 0) || (argc == 4 && strcmp(argv[2], "-c") == 0))
        return run_python_probe_stub(argc, argv);
    s_self_executable = argv[0];
    /* Child of test_build_path_leads_with_ucrt64: stands in for python and reports
     * the PATH package_builder_start gave it (argv[1] is the cli_path slot). */
    if (argc >= 3 && strcmp(argv[1], "--print-child-path") == 0 &&
        strcmp(argv[2], "build-package") == 0) {
        static char child_path[32767u * 3u + 1u]; /* in UTF-8 (#5558) */
        const char *child_vulkan = getenv("VULKAN_SDK");
        const char *child_vk_path = getenv("VK_SDK_PATH");
        (void)nk_platform_env_utf8("PATH", child_path, sizeof(child_path));
        printf("CHILD_PATH=%s\n", child_path);
        /* test_build_vulkan_selection (#4199, #4205). */
        printf("CHILD_VULKAN_SDK=%s\n", child_vulkan ? child_vulkan : "(unset)");
        printf("CHILD_VK_SDK_PATH=%s\n", child_vk_path ? child_vk_path : "(unset)");
        fflush(stdout);
        return 0;
    }
    if (argc == 3 && strcmp(argv[1], "--find-cli") == 0) {
        char cli_path[NK_MAX_PATH];
        if (!package_builder_find_cli(argv[2], cli_path, sizeof(cli_path))) {
            puts("PACKAGE_BUILDER_CLI status=FAIL reason=not-found");
            return 1;
        }
        printf("PACKAGE_BUILDER_CLI status=PASS path=%s\n", cli_path);
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "--packed-tools") == 0) {
        native_test_create_root("packed-tools");
        native_test_isolate_user_data_roots();
        native_test_assert_cache_root_isolated();
        native_test_assert_config_root_isolated();
        test_packed_tools();
        return 0;
    }
    if (argc == 4 && strcmp(argv[1], "--unpack-tools") == 0) {
        return run_unpack_route(argv[2], argv[3]);
    }
    if (argc == 6 && strcmp(argv[1], "--build-package") == 0) {
        return run_build_package_route(argv[2], argv[3], argv[4], argv[5]);
    }
    /* Per-run cache isolation (#735 item 8): the fixtures below resolve their
     * cache paths inside a temporary root. The modes above return before any
     * fixture is written, and their child processes inherit this isolation. */
    /* Short on purpose: a Windows build refuses a data folder of over 104 characters (#6050). */
    native_test_create_root("pb");
    native_test_isolate_user_data_roots();
    native_test_assert_cache_root_isolated();
    native_test_assert_config_root_isolated();

    test_progress_line_parsing();
    test_compile_part_count();
    test_elapsed_time_advances_while_building();
    test_reused_session_restarts_the_clock();
    test_state_machine_transitions();
    test_clean_exit_without_completion_is_a_failure();
    test_poll_ends_a_session_whose_child_was_already_reaped();
#if !defined(_WIN32) && !defined(_WIN64) && !defined(__ANDROID__)
    test_cancel_keeps_a_build_that_has_not_ended();
#else
    puts("[PACKAGE_BUILDER_TEST] SKIP a cancelled build that has not ended: the case asks "
         "kill() whether the child lives and is reaped, which only the POSIX desktop has");
#endif
#if defined(NK_TB_HAS_KILL_WRAP)
    test_cancel_keeps_a_build_whose_stop_was_refused();
    test_cancel_ends_a_build_whose_request_was_refused();
#else
    puts("[PACKAGE_BUILDER_TEST] SKIP a cancelled build whose stop was refused, and one whose "
         "request to end was refused: the cases "
         "wrap kill at link time (-Wl,--wrap=kill), which this build or host does not do");
#endif
    test_failed_build_reason();
    test_reused_session_forgets_the_last_failure();
    test_failure_code_is_typed();
    test_pass_then_failed_exit_is_not_complete();
    test_install_complete_is_not_a_package_build();
    test_long_progress_lines_are_consumed();
    test_oversized_non_json_line_keeps_its_head();
    test_late_pass_keeps_the_failure_message();
    test_allowed_hosts_overflow_is_named();
    test_prerequisite_fetch_refuses_a_running_session();
    test_prerequisite_stop_ends_a_fetch_that_ignores_the_cancel();
    test_download_storage_failure_names_its_cause();
    test_build_tools_folder_failure_names_its_cause();
#if defined(_WIN32) || defined(_WIN64)
    test_bootstrap_start_refuses_a_running_worker();
#endif
    test_build_speed_reaches_the_child();
    test_android_export_reaches_the_child();
    test_device_build_reaches_the_child();
    test_device_tools_found_only_together();
    test_output_line_circular_buffer();
    test_output_line_keeps_whole_event();
    test_output_marks_come_from_the_event();
    test_compiler_failure_reason_reaches_the_player_whole();
    test_event_names_are_read_whole();
    test_message_cut_at_a_nul_is_marked();
    test_counted_warning_stays_in_the_log();
    test_failed_exit_reason_comes_from_progress();
    test_python_candidate_validation();
#if !defined(_WIN32) && !defined(_WIN64) && !defined(__ANDROID__)
    test_python_versioned_names();
#else
    puts("[PACKAGE_BUILDER_TEST] SKIP versioned CPython names: the python3.15/python3.14 "
         "names and bare-PYTHON PATH lookup are the Linux/POSIX search; Windows searches "
         "python3.exe/python.exe and Android only the app's libnk_python.so");
#endif
    test_python_and_cli_discovery();
    test_session_cancellation();
    test_cli_search_order_and_guidance();
    test_toolchain_preflight();
    test_build_path_leads_with_ucrt64();
#if defined(_WIN32) || defined(_WIN64)
    test_build_path_keeps_non_english_folders();
#endif
    test_build_vulkan_selection();
    test_pinned_prerequisite_manifest();
    test_remove_downloaded_tools_preserves_other_app_data();
    test_remove_tools_refuses_a_build_lock_held_elsewhere();
    test_remove_tools_lock_scan_sees_every_entry();
    test_clear_shared_library_cache_keeps_other_caches();
    test_bundled_prerequisites();
    test_packed_tools();
#if !defined(__ANDROID__)
    test_replacing_a_tree_never_leaves_none();
    test_release_install_runs_only_its_own_python();
#else
    puts("[PACKAGE_BUILDER_TEST] SKIP release-install Python search (#3749): Android runs only "
         "the app's own libnk_python.so, which the Python probe cases above cover");
#endif
    test_prereq_package_record_required();
    test_prereq_lookup_refused_is_not_missing();
    test_gcc_folder_reads_the_pinned_version();
    test_host_state_follows_the_build();
    test_winhttp_failure_words();
    test_winhttp_open_failure_says_one_reason();
#if defined(_WIN32) || defined(_WIN64)
    test_native_download_verification();
    test_native_transport_user_agent_limit();
    test_native_transport_names_its_failure();
    test_native_transport_call_keeps_its_error();
    test_native_transport_cancel();
    test_native_transport_cancel_ordering();
    test_winhttp_loopback_answers();
    test_winhttp_cancel_at_each_stage();
    test_winhttp_go_offline_ends_stalled_download();
    test_bootstrap_download_cancel_is_prompt();
#else
    puts("[PACKAGE_BUILDER_TEST] SKIP native WinHTTP/SHA-256 transport tests (non-Windows host)");
#endif

    native_test_assert_real_config_untouched();
    if (s_not_run_checks > 0) {
        printf("ALL PACKAGE BUILDER TESTS PASSED, %d check(s) NOT_RUN on this host (see SKIP)\n",
               s_not_run_checks);
    } else {
        printf("ALL PACKAGE BUILDER TESTS PASSED\n");
    }
    return 0;
}
