// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

/* The explicit stub set for the focused media build (#307): `make psmf-media-focused-selftest`.
 *
 * That target links tests/native/psmf_media_selftest.c against six HLE files only: hle_mpeg.c
 * (the subsystem under test) and the presentation boundary its A/V measurement drives
 * through the production handlers: hle_display.c, hle_audio.c, hle_audio_codec.c, hle_route.c
 * and hle_input.c. The other twenty HLE files, hle.c among them, are not linked. This file
 * supplies what those six call into the rest of HLE for, and nothing else.
 *
 * Three kinds of definition, each marked below:
 *   - Registry/dispatch/uid pool: hle.c owns the NID table, sr_syscall() and the kernel uid
 *     pool, and hle.c also composes every subsystem, so it cannot be linked without linking
 *     them all. The definitions here are the smallest forms of the same contract: register
 *     rejects a duplicate NID, dispatch runs the registered handler, an unregistered NID
 *     stops the run, and uids count up from 0x110. They are not a second implementation of
 *     the rest of sr_syscall() (flight recorder, logging, register poisoning); the full path
 *     stays covered by the existing selftests, which link all of HLE.
 *   - Answers for a subsystem that is absent: "no VBLANK handler is registered" is true when
 *     no kernel-interrupt code is linked, so the query returns the empty answer.
 *   - Everything else fails loudly: the call prints which subsystem owns the symbol and
 *     aborts. No stub reports success for work it did not do (AGENTS.md Section 6).
 *
 * tools/hle_focus_check.py proves the link is focused: it reads the symbol tables of the
 * linked executable's inputs and fails when any symbol of an excluded HLE file is defined in
 * it, or when a symbol this file stubs is defined by a linked HLE file too. */

#include "hle_internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void focus_fail(const char *symbol, const char *owner) {
    fprintf(stderr, "HLE-FOCUS: %s (%s) was called in the focused media build; "
                    "the call is outside the subsystems this build links\n", symbol, owner);
    fflush(stderr);
    abort();
}

/* ---- registry, dispatch and uid pool (hle.c, hle_kernel_*) ---- */

enum { FOCUS_HLE_CAP = 256 };
static struct { uint32_t nid; const char *name; HleFn fn; uint32_t unsupported_error; } s_focus[FOCUS_HLE_CAP];
static int s_focus_n;
static int s_focus_ready;

static void focus_register(uint32_t nid, const char *name, HleFn fn, uint32_t error) {
    for (int i = 0; i < s_focus_n; i++) {
        if (s_focus[i].nid == nid) {
            fprintf(stderr, "HLE: duplicate NID 0x%08x (%s) rejected; first was %s\n",
                    nid, name, s_focus[i].name);
            return;
        }
    }
    if (s_focus_n >= FOCUS_HLE_CAP) focus_fail("sr_hle_register", "registry full");
    s_focus[s_focus_n].nid = nid;
    s_focus[s_focus_n].name = name;
    s_focus[s_focus_n].fn = fn;
    s_focus[s_focus_n].unsupported_error = error;
    s_focus_n++;
}

void sr_hle_register(uint32_t nid, const char *name, HleFn fn) {
    focus_register(nid, name, fn, 0u);
}

void sr_hle_register_unsupported(uint32_t nid, const char *name, uint32_t error) {
    if (!(error & 0x80000000u)) focus_fail("sr_hle_register_unsupported", "invalid error code");
    focus_register(nid, name, NULL, error);
}

/* The registrations hle.c's sr_hle_init() makes under SR_MPEG_MEDIA_SELFTEST: the same shared
 * function, so this list cannot drift from it. */
static void focus_init(void) {
    if (s_focus_ready) return;
    s_focus_ready = 1;
    hle_register_media_selftest_handlers();
}

/* No guest module is loaded here, so none serves an import. */
int hle_import_is_guest_code(uint32_t nid) { (void)nid; return 0; }

uint32_t sr_syscall(CpuState *s, uint32_t nid) {
    focus_init();
    for (int i = 0; i < s_focus_n; i++) {
        if (s_focus[i].nid != nid) continue;
        sr_last_nid = nid;
        uint32_t ret = s_focus[i].unsupported_error ? s_focus[i].unsupported_error : s_focus[i].fn(s);
        s->r[2] = ret;
        return ret;
    }
    fprintf(stderr, "HLE-FOCUS: unimplemented nid 0x%08x in the focused media build\n", nid);
    fflush(stderr);
    abort();
}

/* hle_host.c owns the record of the NID being dispatched and hle.c the name lookup a stop
 * message uses (hle_import_name(sr_last_nid)); the same contract over this file's registry. */
uint32_t sr_last_nid;
const char *hle_import_name(uint32_t nid) {
    for (int i = 0; i < s_focus_n; i++)
        if (s_focus[i].nid == nid) return s_focus[i].name;
    return "unknown-import";
}

static uint32_t s_focus_uid = 0x110;
uint32_t sr_alloc_uid(void) {
    while (s_focus_uid == 0u || s_focus_uid == SR_ROLE_UID_NONE) s_focus_uid++;
    return s_focus_uid++;
}

int guest_cstr(uint32_t addr, char *out, int max) {
    if (!out || max <= 0) return 0;
    out[0] = '\0';
    if (!addr) return 0;
    for (int i = 0; i < max; i++) {
        uint32_t cur = 0;
        if (!sr_size_add_ok(addr, (uint32_t)i, &cur) || !sr_guest_span_readable(cur, 1u)) {
            out[0] = '\0';
            return 0;
        }
        uint8_t c = MEM_R8(cur);
        if (!c) {
            out[i] = '\0';
            return 1;
        }
        out[i] = (char)c;
    }
    out[max - 1] = '\0';
    return 0;
}

/* hle.c's h_ok marker handler: success for a call that has nothing to do. Registered by the
 * display and audio runs for calls the build accepts and ignores. */
uint32_t h_ok(CpuState *s) { (void)s; return 0; }

/* ---- display timing mirror (hle.c, written by hle_route.c's vblank advance) ---- */

uint32_t s_vcount_fwd;
uint32_t sr_audio_vbl(void) { return s_vcount_fwd; }

/* ---- answers for subsystems that are not linked ---- */

int sr_vblank_subintr(uint32_t no, uint32_t *handler, uint32_t *arg) {
    (void)handler; (void)arg;
    return no >= 16u ? -1 : 0;   /* hle_kernel_interrupt.c: 16 sub-interrupts, none registered */
}
int sr_vblank_dispatch_registered(void) { return 0; }   /* hle_kernel_interrupt.c: none registered */
int sr_thread_has_pending_callbacks(uint32_t thread_uid) { (void)thread_uid; return 0; }
int sr_thread_dispatch_callbacks(void) { return 0; }
void sr_callback_unregister_owner(uint32_t thread_uid) { (void)thread_uid; }  /* none registered */
void sr_hle_release_thread_resources(uint32_t thread_uid) { (void)thread_uid; }  /* none held */
int sr_savedata_pause_busy(void) { return 0; }   /* hle_utility.c: no savedata dialog exists */
int sr_exit_request_stop_due(void) { return 0; }   /* hle_system.c: no quit request can be raised */
int sr_net_refuses_during_session(const char *what) { (void)what; return 0; }   /* hle_network.c: no ad hoc session exists */
int sr_net_rooms_over(void) { return 1; }   /* the same: gui.c asks before it pauses in the background */
int ge_log_on(void) { return 0; }
int audio_stat_on(void) { return 0; }
uint32_t g_sdk_version;   /* hle.c: no compiled SDK version is set; 0 is "unknown" */

/* ---- everything else fails loudly ---- */

/* hle.c: a handler that meets an argument shape the runtime does not model stops the run by
 * name. With no scheduler running (this build has none) the full build prints the line and
 * leaves through the driver's run boundary, g_hle_jmp; this does the same, so the media
 * selftest's boundary (atrac_fuzz_call, or main's) sees the stop. It never returns. */
uint32_t hle_unmodelled_stop(const char *import_name, const char *fmt, ...) {
    char detail[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(detail, sizeof(detail), fmt, ap);
    va_end(ap);
    fprintf(stderr, "UNSUPPORTED_IMPORT: %s %s; the run stops here (#308)\n", import_name, detail);
    fflush(stderr);
    sr_hit_hle = 1;
    longjmp(g_hle_jmp, 1);
}

/* hle.c: the user partition's block allocator. _sceAtracGetContextAddress (hle_audio_codec.c,
 * #322) takes its table of ATRAC contexts from it; no focused test calls that import, and no
 * partition exists in this build, so a call that reaches the allocator names it and aborts. */
uint32_t alloc_block(uint32_t size) {
    (void)size; focus_fail("alloc_block", "hle.c user partition"); return 0xFFFFFFFFu;
}
uint32_t block_addr(uint32_t uid) {
    (void)uid; focus_fail("block_addr", "hle.c user partition"); return 0;
}

uint32_t sr_hle_resolve_late_import(uint32_t nid) {
    (void)nid; focus_fail("sr_hle_resolve_late_import", "hle.c late imports"); return 0;
}
int sr_hle_register_late_import(uint32_t nid, uint32_t target) {
    (void)nid; (void)target; focus_fail("sr_hle_register_late_import", "hle_kernel_module.c"); return 0;
}
/* The guest player module test asks for the loader first; -1 is neither of the loader's own
 * answers and says that this build has none, so the test runs its host-player half alone. */
int load_prx_image(const char *host_path, uint32_t base, const char *name) {
    (void)host_path; (void)base; (void)name; return -1;
}
void mark_module_started(uint32_t entry) {
    (void)entry; focus_fail("mark_module_started", "hle_kernel_module.c");
}
void unload_prx_image(uint32_t base) { (void)base; focus_fail("unload_prx_image", "hle.c module images"); }
void sr_dump_calls(void) { focus_fail("sr_dump_calls", "hle.c"); }
int hle_dispatch_guest_scoped(CpuState *s, uint32_t fn, uint32_t interrupted_sp, const char *owner,
                              uint32_t *fatal_target) {
    (void)s; (void)fn; (void)interrupted_sp; (void)owner; (void)fatal_target;
    focus_fail("hle_dispatch_guest_scoped", "hle.c guest callbacks"); return 0;
}
uint64_t sr_savedata_stamp_tick(void) { focus_fail("sr_savedata_stamp_tick", "hle_rtc.c"); return 0; }
int32_t sr_savedata_console_offset_minutes(void) {
    focus_fail("sr_savedata_console_offset_minutes", "hle_rtc.c"); return 0;
}
int sr_prx_guest_write(uint32_t guest_addr, const void *src, uint32_t n) {
    (void)guest_addr; (void)src; (void)n; focus_fail("sr_prx_guest_write", "hle_kernel_module.c"); return 0;
}
int sr_hle_memstick_free_bytes(uint64_t *free_bytes) {
    (void)free_bytes; focus_fail("sr_hle_memstick_free_bytes", "hle_data.c"); return 0;
}
/* hle_io.c: savedata.c asks whether a new save file fits the card (#3745); no media test saves. */
int io_memstick_card_admits(uint64_t old_end, uint64_t new_end, uint64_t *need_clusters,
                            uint64_t *avail_clusters) {
    (void)old_end; (void)new_end; (void)need_clusters; (void)avail_clusters;
    focus_fail("io_memstick_card_admits", "hle_io.c"); return 0;
}
void io_memstick_changed(void) { focus_fail("io_memstick_changed", "hle_io.c"); }
int io_memstick_has_writer(const char *folder) {
    (void)folder; focus_fail("io_memstick_has_writer", "hle_io.c"); return 0;
}
void flash0_user_data_root(char *dst, size_t capacity) {
    if (capacity) dst[0] = '\0';
    focus_fail("flash0_user_data_root", "hle_host.c (the screenshot key's folder)");
}
/* hle.c: whether a call may wait here (hle_display.c's vblank waits); no media test waits for one. The Windows linker
 * asks for the name even where the function that calls it is left out of the link. */
uint32_t hle_wait_refused(void) { focus_fail("hle_wait_refused", "hle.c"); return 0; }
/* hle.c: the note of an argument nothing was measured for (hle_audio.c's SAS core); no media test starts that core.
 * The Windows linker asks for this name too. */
uint32_t hle_note_error(const char *name, uint32_t value, uint32_t error) {
    (void)name; (void)value; (void)error;
    focus_fail("hle_note_error", "hle.c");
    return 0;
}
/* hle_ge.c: the list signals that wait for the interrupts (hle_route.c's finish path); no media test runs a list. The
 * Windows linker asks for these two names as well. */
int ge_signal_masked_pending(void) { focus_fail("ge_signal_masked_pending", "hle_ge.c"); return 0; }
void ge_signal_deliver_masked(CpuState *s) { (void)s; focus_fail("ge_signal_deliver_masked", "hle_ge.c"); }
/* recomp.h's sr_window_title_from_env, which gui.c's pause menu reads the game's title with. */
int sr_utf8_env_alloc(const wchar_t *name, char **value_out, int *present_out) {
    (void)name;
    *value_out = NULL;
    *present_out = 0;
    focus_fail("sr_utf8_env_alloc", "hle.c (the pause menu's game title)"); return 0;
}
