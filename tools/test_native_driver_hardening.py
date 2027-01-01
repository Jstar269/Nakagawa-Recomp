# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Malformed-input regression tests for the native runtime driver (src/rt/driver.c)."""

from pathlib import Path
import itertools
import os
import re
import shutil
import struct
import subprocess
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import scratch_dir  # noqa: E402
import title_runtime_config  # noqa: E402
from test_iso_parity import build_custom_param_sfo, create_custom_sfo_iso  # noqa: E402


ROOT = Path(__file__).resolve().parent.parent
DRIVER_C = ROOT / "src" / "rt" / "driver.c"
RT_DIR = ROOT / "src" / "rt"
CC = shutil.which("gcc") or shutil.which("cc") or shutil.which("clang") or shutil.which("g++") or shutil.which("c++")


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestNativeDriverHardening(unittest.TestCase):
    def check_authentic_limits(self, exe, image, line):
        # PSP-GE-RASTER-001 and PSP-GE-FAMILY-001 in HARDWARE_ORACLE.md. The player guide
        # and the actual driver log must both name every window the Vulkan tests allow to differ.
        header = (RT_DIR / "gpu_sdl3vk/ge_gpu.h").read_text(encoding="utf-8")
        cells = []
        drawing = ["AUTHENTIC: Vulkan colours can differ by 1 or 2 steps per channel."]
        for table, step in (("k_gr_vk_divergent", "Blending and texture colours"),
                            ("k_gf_vk_near", "Highlights"), ("k_dxt_vk_near", "DXT alpha")):
            block = header.split(f"{table}[] = {{", 1)[1].split("};", 1)[0]
            names = re.findall(r'"([a-z0-9-]+)"', block)
            cells.extend(names)
            for i in range(0, len(names), 5):
                drawing.append(f"AUTHENTIC: {step}: " + " ".join(names[i:i + 5]))
        page = (ROOT / "docs/YOUR_OWN_GAMES.md").read_text(encoding="utf-8")
        section = page.split("## Authentic limits", 1)[1].split("\n## ", 1)[0]
        self.assertEqual(re.findall(r"`([a-z0-9-]+)`", section), cells)

        for spec, timing in (("off", "0"), ("off", "1"), ("off", "10"),
                             (f"{line};tier=enhanced", "0"), (f"{line};tier=ace", "1")):
            with self.subTest(mode=spec, ge_timing=timing):
                run = subprocess.run([str(exe), "image_valid", str(image)], capture_output=True,
                                     text=True, env=dict(os.environ, SR_ACE=spec, SR_GE_TIMING=timing))
                self.assertEqual(run.returncode, 0, run.stderr)
                notes = [s for s in run.stderr.splitlines() if s.startswith("AUTHENTIC:")]
                if spec != "off":
                    self.assertIn("ACE_MODE: on", run.stderr)
                    self.assertEqual(notes, [])
                    continue
                self.assertEqual(len(notes), 10)
                self.assertEqual(notes, drawing + [
                    "AUTHENTIC: The CPU follows host time.",
                    "AUTHENTIC: The GE uses the PSP timing model." if timing == "1" else
                    "AUTHENTIC: The GE follows host time unless SR_GE_TIMING=1.",
                    "AUTHENTIC: Memory Stick reads are immediate. Disc read times are estimates.",
                ])
        run = subprocess.run([str(exe), "image_valid", str(image)], capture_output=True, text=True,
                             env=dict(os.environ, SR_ACE="off", TEST_TIMING_PACKAGE="1"))
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertNotIn("AUTHENTIC:", run.stderr, "60 FPS game logic is not Authentic")

    def check_vsh_launch(self, desktop, compact, directory):
        # PSP Developer Wiki, https://www.psdevwiki.com/psp/Hardware (RAM Memory).
        # The installed image header is Nakagawa's. No firmware or console data.
        image = directory / "menu.bin"
        registry = directory / "system.json"
        registry.write_bytes(b"{}\n")
        env = dict(os.environ, SR_SYSTEM_REGISTRY=str(registry))
        for name in ("SR_BOOT_PATH", "SR_PARTITION_TOP", "SR_HEAP_BASE", "SR_QUIET"):
            env.pop(name, None)

        def launch(exe, selected, installed, mib, refusal=None, *, entry=0x08000010, magic=b"NKVSH1",
                   size=256, **settings):
            data = struct.pack("<8s5I", magic, installed, mib << 20, 0x08000000, entry, size) + bytes(256)
            image.write_bytes(data)
            args = [f"--vsh=PSP-{selected}", image] if selected else [
                "--image", image, "08000000", "08000010", "none", "none", "--sched"]
            with self.subTest(selected=selected, installed=installed, ram=mib, refusal=refusal):
                result = subprocess.run([exe, "vsh", *args], env=env | settings, capture_output=True, text=True)
                self.assertEqual(registry.read_bytes(), b"{}\n")
                self.assertEqual(image.read_bytes(), data)
                if refusal:
                    self.assertIn("model=0 init=0 loads=0 register=0 calls=0", result.stderr)
                    self.assertEqual(result.returncode, 2, result.stderr)
                    self.assertIn(refusal, result.stderr)
                else:
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertIn(f"model={selected} init=1 loads=1 register=1 calls=1", result.stderr)
                    if "SR_BOOT_PATH" in settings:
                        self.assertIn("path=" + settings["SR_BOOT_PATH"], result.stderr)
                    else:
                        self.assertIn("args=0 ptr=0", result.stderr)

        launch(desktop, None, 2000, 64, "VSH_MODEL_REQUIRED")
        launch(compact, 1000, 1000, 32)
        launch(desktop, 2000, 2000, 64)
        launch(desktop, 2000, 2000, 64, SR_BOOT_PATH="flash0:/vsh/module/menu.prx")
        launch(desktop, 2000, 2000, 64, "VSH_MEMORY_OVERRIDE", SR_PARTITION_TOP="0c000000")
        launch(compact, 1000, 1000, 64, "PSP-1000 needs 32 MiB")
        launch(desktop, 2000, 2000, 32, "PSP-2000 needs 64 MiB")
        launch(desktop, 2000, 1000, 32, "VSH_MODEL_MISMATCH")
        launch(desktop, 3000, 3000, 64, "VSH_MODEL_UNSUPPORTED")
        launch(compact, 2000, 2000, 64, "VSH_RUNTIME_RAM_MISMATCH")
        launch(desktop, 1000, 1000, 32, "VSH_RUNTIME_RAM_MISMATCH")
        launch(desktop, 2000, 2000, 64, "VSH_METADATA_INVALID", magic=b"")
        launch(desktop, 2000, 2000, 64, "VSH_IMAGE_INVALID", entry=0x08000100)
        launch(desktop, 2000, 2000, 64, "VSH_IMAGE_INVALID", size=257)

    def check_compact_loads(self, exe, directory, image):
        # The launcher's entry point, with the same registration/scheduling mocks as the flat
        # desktop tests below. A refused launch must never initialize RAM or load a segment.
        sfo = directory / "PARAM.SFO"
        env = dict(os.environ)
        env.pop("PSP_ISO", None)

        def launch(args, status, diagnostic):
            mode = "compact_launch" if status == 0 else "compact_refusal"
            result = subprocess.run([str(exe), mode, *args, "none", "none"], env=env,
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, status, result.stderr)
            self.assertIn(diagnostic, result.stderr)

        def write_sfo(value):
            header = struct.pack("<8sIII", b"\0PSF\1\1\0\0", 36, 44, 1)
            row = struct.pack("<HHIII", 0, 0x0404, 4, 4, 0)
            sfo.write_bytes(header + row + b"MEMSIZE\0" + struct.pack("<I", value))

        def write_elf(path, address, memory_size, entry=0x08000010):
            header = bytearray(52)
            header[:4] = b"\x7fELF"
            struct.pack_into("<II", header, 24, entry, 52)
            struct.pack_into("<HH", header, 42, 32, 1)
            ph = struct.pack("<8I", 1, 84, address, address, 4, memory_size, 5, 4)
            path.write_bytes(header + ph + bytes(4))

        elf = directory / "sample.elf"
        write_elf(elf, 0x09fffffc, 8)
        launch([elf], 2, "LITE_64M_RAM_REQUIRED")
        for entry, reason in ((0x0a000000, "LITE_64M_RAM_REQUIRED"),
                              (0x06000000, "LITE_ENTRY_INVALID"),
                              (0x08000011, "LITE_ENTRY_INVALID")):
            write_elf(elf, 0x08000010, 32, entry)
            launch([elf], 2, reason)
            launch(["--image", image, "0x08000000", hex(entry)], 2, reason)
        write_elf(elf, 0x48000010, 32)
        launch([elf], 0, "HARNESS_LOADED_END=08000030")
        flat = ["--image", image, "0x08000000", "0x08000010"]
        launch(flat, 2, "LITE_METADATA_UNREADABLE")
        launch(["--image", image, "0x49fffffc", "0x08000010"], 2, "LITE_64M_RAM_REQUIRED")
        for value in (1, 2):
            write_sfo(value)
            launch([elf], 2, "LITE_64M_RAM_REQUIRED")
            launch(flat, 2, "LITE_64M_RAM_REQUIRED")
        write_sfo(0)
        launch(flat, 0, "BOOT_EVENT phase=image_loaded")
        sfo.write_bytes(sfo.read_bytes()[:-1])
        launch([elf], 2, "LITE_METADATA_UNREADABLE")
        sfo.unlink()

    def check_lite_disc_load(self, standalone, title, directory, image):
        disc = directory / "fixture.iso"
        env = dict(os.environ, PSP_ISO=str(disc))
        env.pop("SR_BOOT_PATH", None)

        def write_disc(disc_id, memsize):
            sfo = build_custom_param_sfo([
                ("DISC_ID", 0x0204, disc_id + b"\0"),
                ("MEMSIZE", 0x0404, struct.pack("<I", memsize)),
            ])
            create_custom_sfo_iso(disc, sfo)

        def launch(binary, status, diagnostic, program=image):
            mode = "compact_launch" if status == 0 else "compact_refusal"
            result = subprocess.run(
                [str(binary), mode, "--image", str(program), "0", "10", "none", "none"],
                env=env, capture_output=True, text=True,
            )
            self.assertEqual(result.returncode, status, result.stderr)
            self.assertIn(diagnostic, result.stderr)

        write_disc(b"TEST01234", 0)
        launch(standalone, 2, "LITE_ENTRY_INVALID")
        launch(title, 0, "BOOT_EVENT phase=image_loaded entry=0x00000010")
        wrong_size = directory / "wrong-size.bin"
        wrong_size.write_bytes(image.read_bytes()[:-1])
        launch(title, 2, "LITE_TITLE_IMAGE_SIZE_MISMATCH", wrong_size)
        write_disc(b"TEST00001", 0)
        launch(title, 2, "LITE_METADATA_UNREADABLE")
        create_custom_sfo_iso(disc, build_custom_param_sfo([
            ("MEMSIZE", 0x0404, struct.pack("<I", 0)),
        ]))
        launch(title, 2, "LITE_METADATA_UNREADABLE")
        write_disc(b"TEST01234", 1)
        launch(title, 2, "LITE_64M_RAM_REQUIRED")

    def test_native_driver_malformed_inputs(self):
        assert CC is not None

        driver_code = DRIVER_C.read_text(encoding="utf-8")
        ph_count = driver_code.count("(uint64_t)e_phoff + (uint64_t)i * phentsize")
        self.assertGreaterEqual(
            ph_count, 2, f"Expected 64-bit ph_offset calculation in both Pass 1 and Pass 2, found {ph_count}"
        )
        self.assertNotIn("elf + e_phoff + (uint32_t)i * phentsize", driver_code)

        source = f'''\\
#define _CRT_SECURE_NO_WARNINGS
#define SR_SELFTEST_ONLY
#include "{DRIVER_C.as_posix()}"
#include <wchar.h>

static uint8_t g_mock_ram[SR_GUEST_RAM_END];
uint8_t *g_mem = g_mock_ram + 0x08000000;
SrVshModel sr_vsh_model;
static int g_registrations, g_module_calls;
static int g_mem_init_calls = 0;
static int g_segment_loads = 0;
static uint32_t g_segment_address;
static int g_check_all_or_nothing = 0;
static unsigned g_mock_alloc_calls = 0;
static uint32_t g_module_start_arglen = 0;
static uint32_t g_module_start_argp = 0;
static char g_module_start_arg[128];
static int g_direct_stack_below_args = 0;
static uint32_t g_host_entry_ra = 0;
static uint32_t g_host_entry_fcr31 = 0;
/* The host audio opens (sr_audio_init below), and how many had happened when the guest's
 * first instruction ran, by either boot: the scheduler's or the direct entry's; when the
 * scheduler thread was raised (sched_preempt_timer_start); and at the latest sched_run, of
 * g_sched_runs (a LoadExec restart runs it again). */
static int g_audio_init_calls = 0;
static int g_audio_init_calls_at_guest_start = -1;
static int g_audio_init_calls_at_timer_start = -1;
static int g_audio_init_calls_at_last_sched_run = -1;
static int g_sched_runs = 0;
/* The scheduler thread's end (sched_host_thread_end): how often it ran, and at which run. */
static int g_thread_ends = 0;
static int g_sched_runs_at_thread_end = -1;
/* FCR31 of the first state each of the first two sched_run calls gets. */
static uint32_t g_sched_run_fcr31[2];
static void note_guest_start(void) {{
    if (g_audio_init_calls_at_guest_start < 0) g_audio_init_calls_at_guest_start = g_audio_init_calls;
}}
/* LoadExec restarts the harness's take still reports: 0 unless a mode arms one. */
static int g_loadexec_restarts = 0;
static int g_loadexec_armed = 0;
/* An armed restart whose replacement module the boot refuses (driver.c returns 2). */
static int g_loadexec_boot_refused = 0;
/* The run's ordered teardown (driver.c): how often each ran, and whether the presenter was
 * shut down when the trace closed. */
static int g_gui_shutdown_calls = 0;
/* Both scheduler threads must end before the presenter shuts down. */
static int g_timer_stop_calls = 0;
static int g_worker_stop_calls = 0;
static int g_threads_stopped_at_gui_shutdown = 0;
static int g_trace_close_calls = 0;

uint32_t g_sr_debug = 0;
int sr_hit_hle = 0;
int g_sr_metadata_watch = 0;
int g_hle_depth = 0;
CpuState *s_cpu = NULL;
SrAotReturnBoundary *sr_aot_return_boundary_top = NULL;
int sr_aot_return_boundary_begin(CpuState *s, uint32_t resume_pc,
                                 uint32_t call_pc, uint32_t has_resume_pc) {{
    (void)s; (void)resume_pc; (void)call_pc; (void)has_resume_pc; return 0;
}}
int sr_aot_return_boundary_end(CpuState *s) {{ (void)s; return 0; }}
void sr_aot_return_boundaries_reset(void) {{ sr_aot_return_boundary_top = NULL; }}
volatile int g_sr_vram_read_pending = 0;
void sr_ge_vram_read_prepare(uint32_t address, uint32_t bytes) {{
    (void)address; (void)bytes;
}}
void sr_ge_vram_write_prepare(uint32_t address, uint32_t bytes) {{
    (void)address; (void)bytes;
}}
void sr_ge_vram_write_commit(uint32_t address, uint32_t bytes) {{
    (void)address; (void)bytes;
}}
void sr_oor(uint32_t address, uint32_t value, int store) {{
    (void)address; (void)value; (void)store;
}}
uint32_t sr_get_ge_status(void) {{ return 0; }}
uint32_t sched_current_uid(void) {{ return 0; }}
void sr_debug_init_watches(void) {{}}
int sr_debug_streams_init(void) {{ return 0; }}
void sr_profile_init(void) {{}}
void sr_register_all(void) {{
    g_registrations++;
    if (getenv("TEST_TIMING_PACKAGE")) g_timing_package_on = 1;  /* as a build with a timing package does */
}}
/* The package's file patches (contract 9.6.1): HARNESS_FILE_PATCHES is what checking them answers. */
int sr_file_patches_start(int wanted) {{
    const char *answer = getenv("HARNESS_FILE_PATCHES");
    fprintf(stderr, "HARNESS_FILE_PATCHES wanted=%d\\n", wanted);
    return wanted && answer ? atoi(answer) : 0;
}}
/* The #855 TAIL protocol lives in guest_interp.c, which this harness does not link.
 * The harness's host entry drains through sr_call_body; its bodies record no transfer. */
SrTailTransfer sr_tail_transfer;
void sr_tail_fatal(const char *what, uint32_t target) {{ (void)what; (void)target; abort(); }}
void sr_tail_drain(CpuState *s) {{ (void)s; abort(); }}
static void synthetic_module_start(uint32_t args, uint32_t argp);
/* The plain driver's HLE boundary (recomp.c, hle.c): with no scheduler, an unregistered NID
 * sets sr_hit_hle and longjmps to g_hle_jmp. A mode arms g_unregistered_nid_stop to make the
 * entry body do that, the way sr_syscall does. */
jmp_buf g_hle_jmp;
static int g_unregistered_nid_stop = 0;
static unsigned g_nested_release_all_calls = 0;
unsigned sr_nested_frame_release_all(void) {{ g_nested_release_all_calls++; return 0; }}
/* #3320: on x86-64 MinGW the stop's jump buffer must carry no SEH frame, so longjmp restores
 * the registers and never runs the Windows unwinder. image_unregistered_nid checks that before
 * it jumps, on every run wherever the stack sits; a frame-bearing buffer is named, and the body
 * returns without jumping, so the run does not end with the stop's status. */
static int g_check_jump_frame = 0;
static int jump_frame_ok(void) {{
#if defined(__MINGW32__) && defined(__x86_64__)
    _JUMP_BUFFER saved;
    _Static_assert(sizeof(saved) <= sizeof(g_hle_jmp), "_JUMP_BUFFER fits jmp_buf");
    memcpy(&saved, g_hle_jmp, sizeof(saved));
    if (saved.Frame != 0) {{
        fprintf(stderr, "SETJMP_FRAME_BEARING: g_hle_jmp records frame 0x%llx\\n",
                (unsigned long long)saved.Frame);
        return 0;
    }}
#endif
    return 1;
}}
static void dummy_recomp_fn(CpuState *s) {{
    if (g_unregistered_nid_stop) {{
        if (g_check_jump_frame && !jump_frame_ok()) return;
        sr_hit_hle = 1;
        longjmp(g_hle_jmp, 1);
    }}
    const char *boot_path = getenv("SR_BOOT_PATH");
    if (!boot_path || !boot_path[0] || s->r[29] < 16u) return;
    uint32_t prologue_sp = s->r[29] - 16u;
    g_direct_stack_below_args = prologue_sp + 16u <= s->r[5];
    for (uint32_t i = 0; i < 16u; i++) *(SR_HOST(prologue_sp + i)) = 0xa5u;
    synthetic_module_start(s->r[4], s->r[5]);
}}
RecompFn sr_lookup(uint32_t addr) {{
#ifdef SR_LITE_TITLE_DISC_ID
    if (addr == 0x10u) return dummy_recomp_fn;
#endif
    if (addr == 0x08000010u || addr == (0x08000010u & 0x01ffffffu)) return dummy_recomp_fn;
    return NULL;
}}
/* driver.c's direct boot enters through the host entry (recomp.c, #1375); the harness runs
 * the registered body as that entry's native path does. */
void dispatch_from_host(CpuState *s, uint32_t entry) {{
    note_guest_start();
    g_host_entry_ra = s->r[31];
    g_host_entry_fcr31 = s->fcr31;
    RecompFn fn = sr_lookup(entry);
    if (fn) sr_call_body(fn, s);
}}
int sr_trace_open(const char *path, const char *title, uint32_t entry) {{ (void)path; (void)title; (void)entry; return 0; }}
void sr_trace_close(void) {{ g_trace_close_calls++; }}
static char g_caption[SR_WINDOW_TITLE_CAP];   /* the caption gui_init got */
void gui_init(const char *title) {{ snprintf(g_caption, sizeof(g_caption), "%s", title); }}
/* #4545: gui_init refused the display (the "display_refused" mode sets it). */
static int g_display_refused = 0;
int gui_display_refused(void) {{ return g_display_refused; }}
/* #5083: no presenter could open the window a launch needed (the "window_refused" mode sets it). */
static int g_window_refused = 0;
int gui_window_refused(void) {{ return g_window_refused; }}
unsigned gui_graphics_losses(const char **last) {{ if (last) *last = ""; return 0u; }}
/* Headless title-acceptance seam (gui.c, sched.c): this harness never requests an acceptance launch. */
int gui_headless_acceptance_requested(void) {{ return 0; }}
int gui_headless_acceptance_ready(void) {{ return 0; }}
int gui_headless_acceptance_complete(void) {{ return 0; }}
uint32_t gui_headless_acceptance_presented_frames(void) {{ return 0u; }}
/* No window, so no pause presenter (gui.c): driver.c installs none of its callbacks, but for the
 * "pause_host" mode. */
static int g_pause_presenter = 0;
int gui_pause_presenter(void) {{ return g_pause_presenter; }}
int gui_pause_busy_reason(void) {{ return 0; }}
void gui_pause_enter(void) {{}}
SrPauseFrame gui_pause_frame(void) {{ return SR_PAUSE_FRAME_RESUME; }}
void gui_pause_leave(void) {{}}
int gui_running_menu_open(SrPauseSource source) {{ (void)source; return 0; }}
void gui_running_menu_frame(void) {{}}
/* No ad hoc session (hle_network.c), so no room, but for the "pause_host" mode. */
static int g_in_room = 0;
int sr_net_in_room(void) {{ return g_in_room; }}
static int g_rooms_over = 0;
int sr_net_rooms_over(void) {{ return g_rooms_over; }}
/* No window to quit and no GE capture to finish (gui.c, ge.c): nothing stops a scheduler run. */
int gui_stop_requested(void) {{ return 0; }}
int gui_quit_requested(void) {{ return 0; }}
void gui_shutdown(void) {{
    g_gui_shutdown_calls++;
    g_threads_stopped_at_gui_shutdown = g_timer_stop_calls == 1 && g_worker_stop_calls == 1;
}}
int ge_capture_exit_due(void) {{ return 0; }}
int g_ge_thread_busy;
void ge_thread_gate_slow(GeThreadWait why) {{ (void)why; }}
void ge_capture_exit_set_deferred(int deferred) {{ (void)deferred; }}
/* No GE, so no texture dump to finish where the run ends (ge.c, ge_shared.h). */
void sr_texdump_exit_finish(void) {{}}
/* No cheat file is loaded (sr_cheats_init is gui.c's): nothing to translate, and no hold counts at the end. */
bool sr_cheats_patch_ready(void) {{ return true; }}
void sr_cheats_run_end(void) {{}}
void sr_mods_start(void) {{}}
int (*sr_sched_stop_requested)(void) = NULL;
const SrPauseHost *sr_sched_pause_host = NULL;
void sr_audio_pause_enter(void) {{}}
void sr_audio_pause_leave(void) {{}}
int sr_audio_pause_script_ready(void) {{ return 1; }}
/* A held window pump stops and restarts the device (#4335); no device here. */
int sr_audio_host_hold(void) {{ return 0; }}
void sr_audio_set_rate(double rate) {{ (void)rate; }}
int sr_audio_host_release(void) {{ return 1; }}
/* No network code, so a paused run has nothing to leave (#4959). */
void sr_net_paused_look(void) {{}}
/* No audio backend in this harness: Ace Mode's peak=limit is refused (driver.c never confirms it). */
int sr_audio_set_true_peak_limiter(int on) {{ (void)on; return 0; }}
int sr_audio_true_peak_stats(uint64_t *pushes_wide, uint64_t *frames_wide, uint64_t *frames_limited,
                             double *min_gain) {{
    (void)pushes_wide; (void)frames_wide; (void)frames_limited; (void)min_gain;
    return 0;
}}
/* Host audio seam (audio_sdl3.c, #2361): counts the opens. HARNESS_AUDIO_OPEN_FAILS=1 answers
 * -1, as sr_audio_init does on a host with no audio device; the driver discards the answer. */
int sr_audio_init(void) {{
    g_audio_init_calls++;
    const char *fails = getenv("HARNESS_AUDIO_OPEN_FAILS");
    return fails && strcmp(fails, "1") == 0 ? -1 : 0;
}}
uint32_t sr_newlib_malloc(uint32_t size, uint32_t guest_ra) {{
    (void)guest_ra;
    if (size > sizeof(g_module_start_arg)) return 0;
    g_mock_alloc_calls++;
    return 0x0a000010u;
}}
void sched_init(CpuState *cpu) {{ s_cpu = cpu; }}
/* driver.c's main() hands the scheduler's clock to the real run recorder (videorec.c, linked
   below). This harness runs no scheduler, so the clock is the paced one, and a requested
   recording is refused for needing SR_DETERMINISTIC_CLOCK=1. */
int sched_clock_deterministic(void) {{ return 0; }}
/* The scheduler thread's priority raise (sched.c) happens here. */
void sched_preempt_timer_start(void) {{ g_audio_init_calls_at_timer_start = g_audio_init_calls; }}
/* The thread leaves its MMCSS task here (#4275): once, after the last run, before the teardown. */
void sched_host_thread_end(void) {{
    g_thread_ends++;
    g_sched_runs_at_thread_end = g_gui_shutdown_calls ? -1 : g_sched_runs;
}}
void sched_preempt_timer_stop(void) {{ g_timer_stop_calls++; }}
void sched_host_work_stop(void) {{ g_worker_stop_calls++; }}
/* sceKernelLoadExec restart seam (driver.c --sched loop). Unless a mode arms a restart, take
 * reports none and the loop ends, and the rest refuse instead of pretending a replacement
 * program booted. An armed restart boots the same synthetic entry again, with no arguments. */
int sr_hle_loadexec_take(SrLoadExecRequest *out) {{
    if (g_loadexec_restarts <= 0) return 0;
    g_loadexec_restarts--;
    memset(out, 0, sizeof(*out));
    strcpy(out->guest_path, "disc0:/PSP_GAME/SYSDIR/NEXT.BIN");
    return 1;
}}
void sr_hle_loadexec_release(SrLoadExecRequest *request) {{ (void)request; }}
void sr_hle_loadexec_reset_guest_state(void) {{}}
int sr_hle_loadexec_boot_module(const char *guest_path, uint32_t *entry_out, uint32_t *gp_out) {{
    (void)guest_path;
    if (!g_loadexec_armed || g_loadexec_boot_refused) return 0;
    *entry_out = 0x08000010u;
    *gp_out = 0u;
    return 1;
}}
void sr_hle_loadexec_finish(void) {{}}
int sched_reset_for_loadexec(void) {{ return g_loadexec_armed; }}
void sched_set_guest_process_gp(uint32_t gp) {{ (void)gp; }}
void sr_mem_reset(void) {{}}
/* The scheduler's half runs in sched_selftest and hle_thread_selftest --memory-profile. */
static char g_root_args[4096];
static uint32_t g_root_args_size;
int sched_set_root_arguments(const void *bytes, uint32_t size) {{
    if (!bytes || !size || size > sizeof(g_root_args)) return 0;
    memcpy(g_root_args, bytes, size);
    g_root_args_size = size;
    return 1;
}}
static uint32_t mock_loaded_end;
uint32_t sr_loaded_end(void) {{ return mock_loaded_end; }}
void sr_loaded_end_set(uint32_t end) {{ mock_loaded_end = end; }}
static void synthetic_module_start(uint32_t args, uint32_t argp) {{
    g_module_calls++;
    g_module_start_arglen = args;
    g_module_start_argp = argp;
    if (args == 0 || argp == 0 || args > sizeof(g_module_start_arg)) return;
    for (uint32_t i = 0; i < args; i++) {{
        g_module_start_arg[i] = (char)MEM_R8(argp + i);
        if (g_module_start_arg[i] == '\\0') return;
    }}
}}
/* HARNESS_SCHED_RUN_FAILS=1 answers as sched_run does when the module_start thread cannot be
 * created: no guest thread ran. */
int sched_run(uint32_t entry, uint32_t arglen, uint32_t argp) {{
    note_guest_start();
    if (g_sched_runs < 2) g_sched_run_fcr31[g_sched_runs] = s_cpu->fcr31;
    s_cpu->fcr31 = 0x01000003u;   /* the guest's own word: a LoadExec restart must not see it */
    g_sched_runs++;
    g_audio_init_calls_at_last_sched_run = g_audio_init_calls;
    const char *fails = getenv("HARNESS_SCHED_RUN_FAILS");
    if (fails && strcmp(fails, "1") == 0) return SCHED_RUN_NO_ENTRY_THREAD;
    /* HARNESS_SCHED_RUN_DEADLOCK=1 answers as sched_run does when the run ended in a
     * GUEST_DEADLOCK (#3382), and counts each call so a test sees no LoadExec restart follow. */
    const char *deadlock = getenv("HARNESS_SCHED_RUN_DEADLOCK");
    if (deadlock && strcmp(deadlock, "1") == 0) {{
        fprintf(stderr, "HARNESS_SCHED_RUN_DEADLOCK call=%d\\n", g_sched_runs);
        return SCHED_RUN_GUEST_DEADLOCK;
    }}
    if (entry == 0x08000010u) synthetic_module_start(arglen, argp);
    return 0;
}}
/* Extracted-data preparation seam: this harness links driver.c without hle.c,
 * so the headless stub records that boot called it exactly once and reports a
 * terminal DISABLED state. */
static int g_data_prepare_calls = 0;
int sr_host_data_prepare(void) {{
    g_data_prepare_calls++;
    return 4; /* SR_DATA_STATE_DISABLED */
}}
size_t sr_host_data_entry_count(void) {{ return 0; }}
/* The launcher's game title (hle.c reads it as UTF-8): unset unless the "caption" mode names one. */
static const char *g_game_title = NULL;
int sr_utf8_env_alloc(const wchar_t *name, char **value_out, int *present_out) {{
    *value_out = NULL;
    *present_out = g_game_title && wcscmp(name, L"SR_GAME_TITLE") == 0;
    if (!*present_out) return 1;
    *value_out = malloc(strlen(g_game_title) + 1);
    return *value_out && strcpy(*value_out, g_game_title);
}}
/* No SAS mixer in this harness: Ace Mode's sas=sinc is refused (driver.c never confirms it). */
int sr_hle_sas_set_band_limited(int on) {{ (void)on; return 0; }}
int sr_hle_sas_set_wide_mix(int on) {{ (void)on; return 0; }}
/* No GE in this harness: finer patches (#2053) stay at the PSP's division. */
int ge_patch_tess_init(int factor) {{ (void)factor; return 1; }}
/* No software renderer here, so no twin allocation for driver.c's refusal report to hear about (#2150). */
void ge_set_twin_refusal_report(void (*report)(void)) {{ (void)report; }}

static void report_vsh(void) {{
    fprintf(stderr, "model=%u init=%d loads=%d register=%d calls=%d args=%u ptr=%u path=%s\\n",
            (unsigned)sr_vsh_model, g_mem_init_calls, g_segment_loads, g_registrations,
            g_module_calls, g_module_start_arglen, g_module_start_argp, g_module_start_arg);
}}

static void check_all_or_nothing_on_exit(void) {{
    if (g_check_all_or_nothing) {{
        if (g_mem_init_calls != 0 || g_segment_loads != 0) {{
            fprintf(stderr, "ALL_OR_NOTHING_FAILED: sr_mem_init_calls=%d sr_segment_loads=%d\\n",
                    g_mem_init_calls, g_segment_loads);
            _Exit(99);
        }}
    }}
}}

void sr_mem_init(void) {{
    g_mem_init_calls++;
    memset(g_mock_ram, 0, sizeof(g_mock_ram));
}}

void sr_load_segment(uint32_t vaddr, const void *data, uint32_t len) {{
    g_segment_loads++;
    g_segment_address = vaddr;
    uint32_t phys = (uint32_t)(vaddr & 0x1fffffff);
    if (phys < 0x0c000000u && len <= 0x0c000000u - phys) {{
        memcpy(g_mock_ram + phys, data, len);
    }}
    /* The occupied end as recomp.c keeps it. */
    if (phys + len > mock_loaded_end) mock_loaded_end = phys + len;
}}

static void wr16(uint8_t *v, size_t off, uint16_t x) {{
    memcpy(v + off, &x, sizeof(x));
}}
static void wr32(uint8_t *v, size_t off, uint32_t x) {{
    memcpy(v + off, &x, sizeof(x));
}}
static void make_base_elf(uint8_t *elf, size_t size) {{
    memset(elf, 0, size);
    memcpy(elf, "\\x7f" "ELF", 4);
    wr32(elf, 24, 0x08000010u); /* entry */
}}

#ifdef _WIN32
/* #3320: an HLE stop longjmps to g_hle_jmp, armed in driver_main. Run driver_main on a fiber
 * whose first frame is within 512 bytes of the top of its stack, and keep the 64 KiB above that
 * stack unreadable: an unwind that reads above driver_main's frame faults on every run, not
 * only on the runs where Windows happened to start the main stack close to its top. */
static char **g_stack_top_argv;
static int g_stack_top_argc;
static int g_stack_top_result = -1;
static int g_stack_top_placed = 0;
static void *g_stack_top_return_fiber;
static __attribute__((noinline)) int reserve_above_stack(const volatile char *frame) {{
    char *base = (char *)((NT_TIB *)NtCurrentTeb())->StackBase;
    MEMORY_BASIC_INFORMATION above;
    if (base - (const char *)frame > 0x200) return 0;   /* not near the top: not placed */
    if (VirtualQuery(base, &above, sizeof(above)) != sizeof(above)) return 0;
    if (above.State == MEM_RESERVE) return 1;
    if (above.State != MEM_FREE) return 0;
    return VirtualAlloc(base, 0x10000, MEM_RESERVE, PAGE_NOACCESS) == base;
}}
static VOID CALLBACK stack_top_fiber(LPVOID unused) {{
    volatile char frame = 0;
    (void)unused;
    g_stack_top_placed = reserve_above_stack(&frame);
    if (g_stack_top_placed) g_stack_top_result = driver_main(g_stack_top_argc, g_stack_top_argv);
    SwitchToFiber(g_stack_top_return_fiber);   /* a fiber routine never returns */
}}
#endif

int main(int argc, char **argv) {{
    if (argc < 2) return 90;
    const char *mode = argv[1];
    if (strcmp(mode, "vsh") == 0) {{
        atexit(report_vsh);
        return driver_main(argc - 1, argv + 1);
    }}
    if (strcmp(mode, "compact_launch") == 0 || strcmp(mode, "compact_refusal") == 0) {{
        if (strcmp(mode, "compact_refusal") == 0) {{
            g_check_all_or_nothing = 1;
            atexit(check_all_or_nothing_on_exit);
        }}
        int status = driver_main(argc - 1, argv + 1);
        fprintf(stderr, "HARNESS_LOADED_END=%08x\\n", mock_loaded_end);
        return status;
    }}

    if (strcmp(mode, "seed_valid") == 0) {{
        if (argc < 3) return 91;
        CpuState s;
        memset(&s, 0, sizeof(s));
        for (int i = 0; i < 32; i++) {{ s.r[i] = 0x11110000u + (uint32_t)i; s.fi[i] = 0x22220000u + (uint32_t)i; }}
        s.hi = 0xaaaaaaaau; s.lo = 0xbbbbbbbbu; s.fcr31 = 0xccccccccu;
        seed_from_init(argv[2], &s);
        if (s.r[0] != 0x00000000u || s.r[31] != 0x12345678u) return 1;
        if (s.fi[0] != 0x22220000u || s.fi[31] != 0x89abcdefu) return 2;
        if (s.hi != 0x11111111u || s.lo != 0x22222222u || s.fcr31 != 0x33333333u) return 3;
        if (s.r[1] != 0x11110001u || s.r[2] != 0x11110002u || s.r[3] != 0x11110003u) return 4;
        return 0;
    }}

    if (strcmp(mode, "seed_malformed") == 0) {{
        if (argc < 3) return 92;
        uint32_t val = 0, idx = 0;
        if (!parse_hex32("00000000", &val) || val != 0u) return 101;
        if (!parse_hex32("ffffffff", &val) || val != 0xffffffffu) return 102;
        if (!parse_hex32("0x08000000", &val) || val != 0x08000000u) return 103;
        if (parse_hex32("100000000", &val)) return 104;
        if (parse_hex32("ffffffffffffffff", &val)) return 105;
        if (parse_hex32("100000000000000000000", &val)) return 106;
        if (parse_hex32("0x08000000junk", &val)) return 107;
        if (parse_hex32("+0x08000000", &val)) return 110;
        if (parse_hex32("0x+1234", &val)) return 111;
        if (parse_hex32("0x-0", &val)) return 112;
        if (parse_hex32("0x 1234", &val)) return 113;
        if (parse_hex32(" 1234", &val)) return 114;
        if (parse_hex32("+1234", &val)) return 115;
        if (parse_indexed_register("r+1", 'r', &idx)) return 108;
        if (parse_indexed_register("r-1", 'r', &idx)) return 109;

        CpuState s;
        memset(&s, 0, sizeof(s));
        for (int i = 0; i < 32; i++) {{ s.r[i] = 0x11110000u + (uint32_t)i; s.fi[i] = 0x22220000u + (uint32_t)i; }}
        seed_from_init(argv[2], &s);
        for (int i = 0; i < 32; i++) {{
            if (s.r[i] != (0x11110000u + (uint32_t)i)) return 10 + i;
            if (s.fi[i] != (0x22220000u + (uint32_t)i)) return 50 + i;
        }}
        return 0;
    }}

    if (strcmp(mode, "read_missing") == 0) {{
        size_t len = 999;
        uint8_t *d = read_file("non_existent_file_12345.bin", &len);
        (void)d;
        return 0; /* Expected to exit(2) */
    }}

    if (strcmp(mode, "read_zero") == 0) {{
        if (argc < 3) return 93;
        size_t len = 999;
        uint8_t *d = read_file(argv[2], &len);
        if (len != 0 || !d) return 1;
        free(d);
        return 0;
    }}

    if (strcmp(mode, "elf_truncated_hdr") == 0) {{
        uint8_t elf[40]; make_base_elf(elf, sizeof(elf));
        load_elf(elf, sizeof(elf)); return 10;
    }}

    if (strcmp(mode, "elf_phbounds") == 0) {{
        uint8_t elf[52]; make_base_elf(elf, sizeof(elf));
        wr32(elf, 28, 50); wr16(elf, 42, 32); wr16(elf, 44, 1);
        load_elf(elf, sizeof(elf)); return 11;
    }}

    if (strcmp(mode, "elf_phentsize") == 0) {{
        uint8_t elf[84]; make_base_elf(elf, sizeof(elf));
        wr32(elf, 28, 52); wr16(elf, 42, 4); wr16(elf, 44, 1);
        load_elf(elf, sizeof(elf)); return 12;
    }}

    if (strcmp(mode, "elf_ph_table_out_of_range") == 0) {{
        uint8_t elf[84]; make_base_elf(elf, sizeof(elf));
        wr32(elf, 28, 52); wr16(elf, 42, 65535); wr16(elf, 44, 65535);
        load_elf(elf, sizeof(elf)); return 13;
    }}

    if (strcmp(mode, "elf_segbounds") == 0) {{
        uint8_t elf[84]; make_base_elf(elf, sizeof(elf));
        wr32(elf, 28, 52); wr16(elf, 42, 32); wr16(elf, 44, 1);
        wr32(elf, 52, 1); wr32(elf, 56, 80); wr32(elf, 60, 0x08000010u); wr32(elf, 68, 8); wr32(elf, 72, 8);
        load_elf(elf, sizeof(elf)); return 14;
    }}

    if (strcmp(mode, "elf_filesz") == 0) {{
        uint8_t elf[100]; make_base_elf(elf, sizeof(elf));
        wr32(elf, 28, 52); wr16(elf, 42, 32); wr16(elf, 44, 1);
        wr32(elf, 52, 1); wr32(elf, 56, 84); wr32(elf, 60, 0x08000010u); wr32(elf, 68, 16); wr32(elf, 72, 8);
        load_elf(elf, sizeof(elf)); return 15;
    }}

    if (strcmp(mode, "elf_guest_boundary") == 0) {{
        uint8_t elf[100]; make_base_elf(elf, sizeof(elf));
        wr32(elf, 28, 52); wr16(elf, 42, 32); wr16(elf, 44, 1);
        wr32(elf, 52, 1); wr32(elf, 56, 84); wr32(elf, 60, 0x0bfffff8u); wr32(elf, 68, 16); wr32(elf, 72, 16);
        load_elf(elf, sizeof(elf)); return 16;
    }}

    if (strcmp(mode, "elf_near_uint32_max") == 0) {{
        uint8_t elf[100]; make_base_elf(elf, sizeof(elf));
        wr32(elf, 28, 52); wr16(elf, 42, 32); wr16(elf, 44, 1);
        wr32(elf, 52, 1); wr32(elf, 56, 84); wr32(elf, 60, 0xffffff00u); wr32(elf, 68, 0x200u); wr32(elf, 72, 0x200u);
        load_elf(elf, sizeof(elf)); return 17;
    }}

    if (strcmp(mode, "image_end") == 0) {{
        /* ELF gABI PT_LOAD includes zero fill. #6278 and #6282 give the partition ends. The same
         * RAM is occupied whichever alias the program is linked at. */
        const uint32_t linked = !strcmp(argv[3], "uncached") ? 0x48800000u : 0x08800000u;
        uint8_t elf[100]; make_base_elf(elf, sizeof(elf));
        wr32(elf, 24, linked);
        wr32(elf, 28, 52); wr16(elf, 42, 32); wr16(elf, 44, 1);
        wr32(elf, 52, 1); wr32(elf, 56, 84); wr32(elf, 60, linked); wr32(elf, 64, linked);
        wr32(elf, 68, 16); wr32(elf, 72, 8192);
        load_elf(elf, sizeof(elf));
        if (sr_loaded_end() != 0x08802000u) return 22;
        if (g_segment_address != linked) return 28;  /* recomp.c keeps the alias for the module calls */
        CpuState state = {{0}};
        state.r[29] = SR_USER_RAM_END - 0x100000u;
        /* Exactly the first thread's 256 KiB stack is left. */
        if (SR_GAME_RAM_MIB > 32) sr_loaded_end_set(SR_USER_RAM_END - 0x40000u);
        if (!strcmp(argv[2], "boot")) {{
            if (!sr_driver_seed_boot_arguments(&state)) return 23;
            if (SR_GAME_RAM_MIB == 32 && state.r[5] != 0x09effff0u) return 24;
            /* A run without the scheduler reads the block here. */
            if (state.r[5] < sr_loaded_end() || memcmp(SR_HOST(state.r[5]), "test", 5)) return 27;
        }} else {{
            SrLoadExecRequest req = {{0}};
            req.args = (uint8_t *)"test";
            req.arglen = 5;
            if (!sr_driver_seed_loadexec_arguments(&state, &req, 1, 2)) return 25;
            if (state.r[5]) return 26;
        }}
        return state.r[4] != 5 || g_root_args_size != 5 || memcmp(g_root_args, "test", 5);
    }}
    if (strcmp(mode, "elf_valid") == 0) {{
        /* p_paddr == p_vaddr: no module info, so the PSP starts at e_entry. */
        uint8_t elf[88]; make_base_elf(elf, sizeof(elf));
        wr32(elf, 28, 52); wr16(elf, 42, 32); wr16(elf, 44, 1);
        wr32(elf, 52, 1); wr32(elf, 56, 84); wr32(elf, 60, 0x08000010u); wr32(elf, 64, 0x08000010u);
        wr32(elf, 68, 4); wr32(elf, 72, 8);
        elf[84]=0xAA; elf[85]=0xBB; elf[86]=0xCC; elf[87]=0xDD;
        uint32_t entry = load_elf(elf, sizeof(elf));
        if (entry != 0x08000010u) return 20;
        if (sr_loaded_end() != 0x08000018u) return 22;  /* Include the zero-filled tail. */
        if (g_mock_ram[0x08000010] != 0xAA || g_mock_ram[0x08000011] != 0xBB ||
            g_mock_ram[0x08000012] != 0xCC || g_mock_ram[0x08000013] != 0xDD) return 21;
        return 0;
    }}

    if (strcmp(mode, "elf_start_entry_refused") == 0) {{
        /* p_paddr 0 names module info at file offset 0, the ELF header itself: its
         * export range is not file data, so the start entry is refused before any
         * guest RAM changes. */
        g_mem_init_calls = 0;
        g_segment_loads = 0;
        g_check_all_or_nothing = 1;
        atexit(check_all_or_nothing_on_exit);
        uint8_t elf[88]; make_base_elf(elf, sizeof(elf));
        wr32(elf, 28, 52); wr16(elf, 40, 52); wr16(elf, 42, 32); wr16(elf, 44, 1);
        wr32(elf, 52, 1); wr32(elf, 56, 84); wr32(elf, 60, 0x08000010u); wr32(elf, 68, 4); wr32(elf, 72, 8);
        load_elf(elf, sizeof(elf));
        return 31;
    }}

    if (strcmp(mode, "elf_all_or_nothing") == 0) {{
        g_mem_init_calls = 0;
        g_segment_loads = 0;
        g_check_all_or_nothing = 1;
        atexit(check_all_or_nothing_on_exit);

        /* Two segments: segment 0 is valid, segment 1 is malformed (source beyond EOF) */
        uint8_t elf[120]; make_base_elf(elf, sizeof(elf));
        wr32(elf, 28, 52); wr16(elf, 42, 32); wr16(elf, 44, 2);
        /* Segment 0: vaddr 0x08000020, filesz 4, memsz 4, off 116 */
        wr32(elf, 52, 1); wr32(elf, 56, 116); wr32(elf, 60, 0x08000020u); wr32(elf, 68, 4); wr32(elf, 72, 4);
        elf[116]=0x11; elf[117]=0x22; elf[118]=0x33; elf[119]=0x44;
        /* Segment 1: vaddr 0x08000030, filesz 8, memsz 8, off 200 (BEYOND EOF) */
        wr32(elf, 84, 1); wr32(elf, 88, 200); wr32(elf, 92, 0x08000030u); wr32(elf, 100, 8); wr32(elf, 104, 8);

        /* Expect load_elf to reject second segment in Pass 1 and exit(2) without calling sr_mem_init or loading segment 0 */
        load_elf(elf, sizeof(elf));
        return 30;
    }}

    if (strcmp(mode, "image_invalid_base") == 0) {{
        if (argc < 3) return 94;
        char *argv_fake[] = {{ "driver", "--image", argv[2], "zzzz", "0x08000010", "none", "none" }};
        driver_main(7, argv_fake);
        return 40;
    }}

    if (strcmp(mode, "image_invalid_entry") == 0) {{
        if (argc < 3) return 95;
        char *argv_fake[] = {{ "driver", "--image", argv[2], "0x08000000", "zzzz", "none", "none" }};
        driver_main(7, argv_fake);
        return 41;
    }}

    if (strcmp(mode, "image_trailing_junk") == 0) {{
        if (argc < 3) return 96;
        char *argv_fake[] = {{ "driver", "--image", argv[2], "0x08000000junk", "0x08000010", "none", "none" }};
        driver_main(7, argv_fake);
        return 42;
    }}

    if (strcmp(mode, "image_overflow") == 0) {{
        if (argc < 3) return 97;
        char *argv_fake[] = {{ "driver", "--image", argv[2], "100000000", "0x08000010", "none", "none" }};
        driver_main(7, argv_fake);
        return 43;
    }}

    if (strcmp(mode, "image_invalid_span") == 0) {{
        if (argc < 3) return 98;
        char *argv_fake[] = {{ "driver", "--image", argv[2], "0x0bfffff0", "0x08000010", "none", "none" }};
        driver_main(7, argv_fake);
        return 44;
    }}

    if (strcmp(mode, "image_valid") == 0) {{
        if (argc < 3) return 99;
        char *argv_fake[] = {{ "driver", "--image", argv[2], "0x08000000", "0x08000010", "none", "none" }};
        return driver_main(7, argv_fake);
    }}

    if (strcmp(mode, "image_unregistered_nid") == 0) {{
        /* The trace-comparison run (no --sched) reaches an unregistered NID: the stop returns
         * to the driver, which reclaims nested frames, still checks its expectations and ends
         * with the named unsupported-import status instead of a jump through an unset jmp_buf. */
        if (argc < 3) return 126;
        g_unregistered_nid_stop = 1;
        g_check_jump_frame = 1;
        char *argv_fake[] = {{
            "driver", "--image", argv[2], "0x08000000", "0x08000010", "none", "none",
            "--expect-u32=0x08000020:0x12345678"
        }};
        int result = driver_main(8, argv_fake);
        if (g_nested_release_all_calls != 1u) {{
            fprintf(stderr, "nested frames reclaimed %u times, expected 1\\n",
                    g_nested_release_all_calls);
            return 127;
        }}
        return result;
    }}

    if (strcmp(mode, "image_unregistered_nid_stack_top") == 0) {{
        /* The same stop with driver_main at the top of its thread's stack (#3320). */
#ifdef _WIN32
        if (argc < 3) return 130;
        g_unregistered_nid_stop = 1;
        char *argv_fake[] = {{
            "driver", "--image", argv[2], "0x08000000", "0x08000010", "none", "none",
            "--expect-u32=0x08000020:0x12345678"
        }};
        g_stack_top_argv = argv_fake;
        g_stack_top_argc = 8;
        g_stack_top_return_fiber = ConvertThreadToFiber(NULL);
        if (!g_stack_top_return_fiber) return 131;
        /* Windows starts each new stack at a random offset below its top. A fiber that starts
         * too far down runs nothing and is replaced; the stop runs once, on the first fiber
         * placed at the top. */
        for (int attempt = 0; attempt < 64 && !g_stack_top_placed; attempt++) {{
            void *fiber = CreateFiber(0, stack_top_fiber, NULL);
            if (!fiber) return 131;
            SwitchToFiber(fiber);
            DeleteFiber(fiber);
        }}
        if (!g_stack_top_placed) {{
            fprintf(stderr, "STACK_TOP_UNPLACEABLE: the fiber frame is not at the top of its stack, "
                            "or the region above the stack is mapped\\n");
            return 132;
        }}
        if (g_nested_release_all_calls != 1u) {{
            fprintf(stderr, "nested frames reclaimed %u times, expected 1\\n",
                    g_nested_release_all_calls);
            return 127;
        }}
        return g_stack_top_result;
#else
        return 133;
#endif
    }}

    if (strcmp(mode, "image_entry_ra") == 0) {{
        /* #1375: the direct entry's $ra is the host return address unless the reference
         * trace recorded one. Its FCR31 is the PSP's thread-entry word without a trace, and with
         * one the word the trace names, or 0. argv: image, reference trace (or none), expected
         * $ra, expected FCR31. */
        if (argc < 6) return 116;
        char *argv_fake[] = {{ "driver", "--image", argv[2], "0x08000000", "0x08000010", argv[3], "none" }};
        int result = driver_main(7, argv_fake);
        if (result != 0) return result;
        uint32_t expected = 0;
        if (!parse_hex32(argv[4], &expected)) return 117;
        if (g_host_entry_ra != expected) {{
            fprintf(stderr, "entry $ra 0x%08x, expected 0x%08x\\n", g_host_entry_ra, expected);
            return 118;
        }}
        if (!parse_hex32(argv[5], &expected)) return 117;
        if (g_host_entry_fcr31 != expected) {{
            fprintf(stderr, "entry FCR31 0x%08x, expected 0x%08x\\n", g_host_entry_fcr31, expected);
            return 134;
        }}
        return 0;
    }}

    if (strcmp(mode, "image_boot_args") == 0) {{
        if (argc < 3) return 108;
        char *argv_fake[] = {{
            "driver", "--image", argv[2], "0x08000000", "0x08000010", "none", "none", "--sched"
        }};
        int result = driver_main(8, argv_fake);
        if (result != 0) return result;
        uint32_t expected_arglen = strlen("disc0:/PSP_GAME/SYSDIR/SYNTHETIC.BIN") + 1u;
        uint32_t expected_argp = 0x09f00000u - ((expected_arglen + 15u) & ~15u);
        if (g_module_start_arglen != expected_arglen) return 109;
        if (g_module_start_argp != expected_argp || g_mock_alloc_calls != 0u) return 110;
        /* The first thread's own copy. */
        if (g_root_args_size != expected_arglen ||
            strcmp(g_root_args, "disc0:/PSP_GAME/SYSDIR/SYNTHETIC.BIN") != 0) return 140;
        if (strcmp(g_module_start_arg, "disc0:/PSP_GAME/SYSDIR/SYNTHETIC.BIN") != 0) return 111;
        return 0;
    }}

    if (strcmp(mode, "image_boot_args_direct") == 0) {{
        if (argc < 3) return 112;
        char *argv_fake[] = {{
            "driver", "--image", argv[2], "0x08000000", "0x08000010", "none", "none"
        }};
        int result = driver_main(7, argv_fake);
        if (result != 0) return result;
        uint32_t expected_arglen = strlen("disc0:/PSP_GAME/SYSDIR/SYNTHETIC.BIN") + 1u;
        uint32_t expected_argp = 0x09f00000u - ((expected_arglen + 15u) & ~15u);
        if (!g_direct_stack_below_args) return 113;
        if (g_module_start_arglen != expected_arglen || g_module_start_argp != expected_argp)
            return 114;
        if (strcmp(g_module_start_arg, "disc0:/PSP_GAME/SYSDIR/SYNTHETIC.BIN") != 0)
            return 115;
        return 0;
    }}

    if (strcmp(mode, "loadexec_refused_teardown") == 0) {{
        /* A LoadExec restart the driver cannot carry out ("reset": the old threads are not
         * retired; "boot": the replacement module does not boot), or a first run whose
         * module_start thread could not be created ("sched_run", with HARNESS_SCHED_RUN_FAILS=1),
         * still ends through the run's ordered teardown: the presenter shut down and the trace
         * closed, then status 2. */
        if (argc < 4) return 128;
        g_loadexec_restarts = 1;
        g_loadexec_armed = strcmp(argv[3], "boot") == 0;
        g_loadexec_boot_refused = g_loadexec_armed;
        char *argv_fake[] = {{
            "driver", "--image", argv[2], "0x08000000", "0x08000010", "none", "none", "--sched"
        }};
        int result = driver_main(8, argv_fake);
        if (g_gui_shutdown_calls != 1 || g_trace_close_calls != 1) {{
            fprintf(stderr, "teardown before the LoadExec refusal returned: gui_shutdown %d, "
                            "sr_trace_close %d, expected 1 each\\n",
                    g_gui_shutdown_calls, g_trace_close_calls);
            return 129;
        }}
        if (!g_threads_stopped_at_gui_shutdown) {{
            fprintf(stderr, "a scheduler thread still ran when the presenter shut down\\n");
            return 137;
        }}
        return result;
    }}

    if (strcmp(mode, "display_refused") == 0 || strcmp(mode, "window_refused") == 0) {{
        /* #4545: a window launch (--gui) whose display gui_init refused ends with status 2
         * before the game starts: no scheduler run, no audio open, no guest instruction, and the
         * run's ordered teardown once. "usable": the same launch on a display gui_init took runs
         * the game. #5083: a launch that needed a window no presenter could open ends the same
         * way ("window_refused" mode). */
        if (argc < 4) return 134;
        if (strcmp(mode, "window_refused") == 0) g_window_refused = strcmp(argv[3], "refused") == 0;
        else g_display_refused = strcmp(argv[3], "refused") == 0;
        char *argv_fake[] = {{
            "driver", "--image", argv[2], "0x08000000", "0x08000010", "none", "none", "--gui"
        }};
        int result = driver_main(8, argv_fake);
        if (g_display_refused || g_window_refused) {{
            if (g_sched_runs != 0 || g_audio_init_calls != 0 ||
                g_audio_init_calls_at_guest_start >= 0 || g_gui_shutdown_calls != 1 ||
                g_trace_close_calls != 1) {{
                fprintf(stderr, "refused %s: %d scheduler run(s), %d audio open(s), guest "
                                "started %d, gui_shutdown %d, sr_trace_close %d (want 0, 0, 0, "
                                "1, 1)\\n", mode, g_sched_runs, g_audio_init_calls,
                        g_audio_init_calls_at_guest_start >= 0, g_gui_shutdown_calls,
                        g_trace_close_calls);
                return 135;
            }}
        }} else if (g_sched_runs != 1) {{
            fprintf(stderr, "usable (%s): %d scheduler run(s), want 1\\n", mode, g_sched_runs);
            return 136;
        }}
        return result;
    }}

    if (strcmp(mode, "caption") == 0) {{
        /* #5636: the title the launcher hands over reaches the window whole, and a launch
         * without one gets the plain name. */
        if (argc < 4) return 137;
        const int titled = strcmp(argv[3], "titled") == 0;
        const char *want = titled ? "Nakagawa Recomp - Ast\\xc3\\xa9rix" : "Nakagawa Recomp";
        if (titled) g_game_title = "Ast\\xc3\\xa9rix";
        char *argv_fake[] = {{
            "driver", "--image", argv[2], "0x08000000", "0x08000010", "none", "none", "--gui"
        }};
        int result = driver_main(8, argv_fake);
        if (strcmp(g_caption, want) != 0) {{
            fprintf(stderr, "gui_init got the caption [%s], want [%s]\\n", g_caption, want);
            return 138;
        }}
        return result;
    }}

    if (strcmp(mode, "pause_host") == 0) {{
        /* #5853: with a presenter the scheduler's host has the menu over a running game, and the
         * game goes on in a room, and only there: a menu left open after it asks for a pause. */
        if (argc < 3) return 137;
        g_pause_presenter = 1;
        char *argv_fake[] = {{
            "driver", "--image", argv[2], "0x08000000", "0x08000010", "none", "none", "--gui"
        }};
        int result = driver_main(8, argv_fake);
        if (result != 0) return result;
        const SrPauseHost *host = sr_sched_pause_host;
        if (!host || host->menu_open != gui_running_menu_open ||
            host->menu_frame != gui_running_menu_frame || !host->game_goes_on ||
            !host->online_session || !host->online_session()) {{
            fprintf(stderr, "the pause host lacks the menu over a running game or the online session\\n");
            return 138;
        }}
        g_rooms_over = 1;
        if (host->online_session()) {{
            fprintf(stderr, "a lost lobby still blocks a background pause\\n");
            return 138;
        }}
        for (g_in_room = 0; g_in_room < 2; g_in_room++) {{
            if (!host->game_goes_on() != !g_in_room) {{
                fprintf(stderr, "game_goes_on is wrong: in a room %d\\n", g_in_room);
                return 139;
            }}
        }}
        return 0;
    }}

    if (strcmp(mode, "audio_open_sched") == 0) {{
        /* #2361: the scheduler path opens the host audio device once, after the scheduler
         * thread is raised (sched_preempt_timer_start), before the guest's first instruction,
         * and outside the LoadExec loop. With "loadexec" the guest asks for one LoadExec
         * restart, so sched_run runs twice and the second run must find no second open. */
        if (argc < 3) return 119;
        const int loadexec = argc > 3 && strcmp(argv[3], "loadexec") == 0;
        g_loadexec_restarts = loadexec ? 1 : 0;
        g_loadexec_armed = loadexec;
        const int expected_runs = loadexec ? 2 : 1;
        char *argv_fake[] = {{
            "driver", "--image", argv[2], "0x08000000", "0x08000010", "none", "none", "--sched"
        }};
        int result = driver_main(8, argv_fake);
        if (result != 0) return result;
        if (g_audio_init_calls_at_timer_start != 0) {{
            fprintf(stderr, "audio opens before the scheduler thread was raised: %d, expected 0\\n",
                    g_audio_init_calls_at_timer_start);
            return 124;
        }}
        if (g_audio_init_calls_at_guest_start != 1) {{
            fprintf(stderr, "audio opens before the guest started: %d, expected 1\\n",
                    g_audio_init_calls_at_guest_start);
            return 120;
        }}
        if (g_sched_runs != expected_runs || g_audio_init_calls_at_last_sched_run != 1) {{
            fprintf(stderr, "sched_run ran %d times (expected %d); audio opens at its last run: %d, "
                            "expected 1\\n", g_sched_runs, expected_runs,
                    g_audio_init_calls_at_last_sched_run);
            return 125;
        }}
        /* The program's first state and a LoadExec replacement's: PSP-FPU-001 fpu-boot-fcr31. */
        for (int run = 0; run < expected_runs; run++) {{
            if (g_sched_run_fcr31[run] != 0x00000e00u) {{
                fprintf(stderr, "sched_run %d started with FCR31 0x%08x, expected 0x00000e00\\n",
                        run + 1, g_sched_run_fcr31[run]);
                return 135;
            }}
        }}
        if (g_audio_init_calls != 1) {{
            fprintf(stderr, "audio opens by the driver: %d, expected 1\\n", g_audio_init_calls);
            return 121;
        }}
        if (g_thread_ends != 1 || g_sched_runs_at_thread_end != expected_runs) {{
            fprintf(stderr, "sched_host_thread_end ran %d times, after run %d; expected once, after "
                            "run %d and before the teardown\\n", g_thread_ends,
                    g_sched_runs_at_thread_end, expected_runs);
            return 137;
        }}
        return 0;
    }}

    if (strcmp(mode, "audio_open_direct") == 0) {{
        /* A run without the scheduler opens nothing at start: its first audio call opens the
         * device, as before #2361. */
        if (argc < 3) return 122;
        char *argv_fake[] = {{
            "driver", "--image", argv[2], "0x08000000", "0x08000010", "none", "none"
        }};
        int result = driver_main(7, argv_fake);
        if (result != 0) return result;
        if (g_audio_init_calls_at_guest_start != 0 || g_audio_init_calls != 0) {{
            fprintf(stderr, "the direct boot opened audio: %d before the guest, %d in all\\n",
                    g_audio_init_calls_at_guest_start, g_audio_init_calls);
            return 123;
        }}
        return 0;
    }}

    if (strcmp(mode, "image_expect_valid") == 0) {{
        if (argc < 3) return 100;
        char *argv_fake[] = {{
            "driver", "--image", argv[2], "0x08000000", "0x08000010", "none", "none",
            "--expect-u32=0x08000020:0x12345678"
        }};
        return driver_main(8, argv_fake);
    }}

    if (strcmp(mode, "image_expect_multiple") == 0) {{
        if (argc < 3) return 106;
        char *argv_fake[] = {{
            "driver", "--image", argv[2], "0x08000000", "0x08000010", "none", "none",
            "--expect-u32=0x08000020:0x12345678",
            "--expect-u32=0x08000024:0xaabbccdd"
        }};
        return driver_main(9, argv_fake);
    }}

    if (strcmp(mode, "image_expect_capacity") == 0) {{
        if (argc < 3) return 107;
        char *argv_fake[] = {{
            "driver", "--image", argv[2], "0x08000000", "0x08000010", "none", "none",
            "--expect-u32=0x08000020:0x00000000",
            "--expect-u32=0x08000024:0x00000000",
            "--expect-u32=0x08000028:0x00000000",
            "--expect-u32=0x0800002c:0x00000000",
            "--expect-u32=0x08000030:0x00000000",
            "--expect-u32=0x08000034:0x00000000",
            "--expect-u32=0x08000038:0x00000000",
            "--expect-u32=0x0800003c:0x00000000",
            "--expect-u32=0x08000040:0x00000000",
            "--expect-u32=0x08000044:0x00000000",
            "--expect-u32=0x08000048:0x00000000",
            "--expect-u32=0x0800004c:0x00000000",
            "--expect-u32=0x08000050:0x00000000",
            "--expect-u32=0x08000054:0x00000000",
            "--expect-u32=0x08000058:0x00000000",
            "--expect-u32=0x0800005c:0x00000000",
            "--expect-u32=0x08000060:0x00000000"
        }};
        return driver_main((int)(sizeof(argv_fake) / sizeof(argv_fake[0])), argv_fake);
    }}

    if (strcmp(mode, "image_expect_mismatch") == 0) {{
        if (argc < 3) return 101;
        char *argv_fake[] = {{
            "driver", "--image", argv[2], "0x08000000", "0x08000010", "none", "none",
            "--expect-u32=0x08000020:0x87654321"
        }};
        return driver_main(8, argv_fake);
    }}

    if (strcmp(mode, "image_expect_malformed") == 0) {{
        if (argc < 3) return 102;
        char *argv_fake[] = {{
            "driver", "--image", argv[2], "0x08000000", "0x08000010", "none", "none",
            "--expect-u32=0x08000020"
        }};
        return driver_main(8, argv_fake);
    }}

    if (strcmp(mode, "image_expect_out_of_range") == 0) {{
        if (argc < 3) return 103;
        char *argv_fake[] = {{
            "driver", "--image", argv[2], "0x08000000", "0x08000010", "none", "none",
            "--expect-u32=0xffffffff:0x12345678"
        }};
        return driver_main(8, argv_fake);
    }}

    if (strcmp(mode, "image_expect_unaligned") == 0) {{
        if (argc < 3) return 104;
        char *argv_fake[] = {{
            "driver", "--image", argv[2], "0x08000000", "0x08000010", "none", "none",
            "--expect-u32=0x08000021:0x12345678"
        }};
        return driver_main(8, argv_fake);
    }}

    if (strcmp(mode, "image_expect_duplicate") == 0) {{
        if (argc < 3) return 105;
        char *argv_fake[] = {{
            "driver", "--image", argv[2], "0x08000000", "0x08000010", "none", "none",
            "--expect-u32=0x08000020:0x12345678",
            "--expect-u32=0x08000020:0x12345678"
        }};
        return driver_main(9, argv_fake);
    }}

    return 99;
}}
'''
        with scratch_dir.TemporaryDirectory(prefix="native_driver_harden_") as tmp:
            tmpdir = Path(tmp)
            src = tmpdir / "harness.c"
            exe = tmpdir / "harness.exe"
            valid_trace = tmpdir / "valid.trace"
            malformed_trace = tmpdir / "malformed.trace"
            zero_file = tmpdir / "zero.bin"
            sample_img = tmpdir / "sample.bin"

            src.write_text(source, encoding="utf-8")
            valid_trace.write_text(
                "# init r0=00000000 f0=22220000 r31=12345678 f31=89abcdef hi=11111111 lo=22222222 "
                "fcr31=33333333 r1=11110001 r2=11110002 r3=11110003\n",
                encoding="ascii",
            )
            malformed_trace.write_text(
                "# init r32=deadbeef f32=feedface r999=12345678 f999=87654321 "
                "r-1=55555555 r1junk=77777777 r2=zzzz r3=100000000\n",
                encoding="ascii",
            )
            zero_file.write_bytes(b"")
            sample_bytes = bytearray(256)
            sample_bytes[0x20:0x24] = (0x12345678).to_bytes(4, "little")
            sample_bytes[0x24:0x28] = (0xaabbccdd).to_bytes(4, "little")
            sample_img.write_bytes(sample_bytes)

            # driver.c reads its fallback entry from the generic title configuration.
            # Build against the generic (no-title) configuration so this harness keeps
            # asserting the unconfigured driver behavior and nothing title-specific.
            title_runtime_config.write_if_changed(
                tmpdir / "sr_title_config.h",
                title_runtime_config.render_header(
                    title_runtime_config.bindings_from_manifest(None)
                ),
            )

            def build_harness(binary, flags, *extra_sources):
                compiled = subprocess.run(
                    [CC, *flags, "-std=c11", "-O2", f"-I{RT_DIR}", f"-I{ROOT / 'src' / 'core'}",
                     f"-I{tmpdir}", "-Wall", "-Wextra", "-Werror",
                     str(src), str(ROOT / "src" / "core" / "nk_shared_helpers.c"),
                     str(RT_DIR / "title_config.c"), str(RT_DIR / "perf.c"),
                     str(RT_DIR / "ace.c"), str(RT_DIR / "videorec.c"), *extra_sources, "-o", str(binary)],
                    capture_output=True, text=True,
                )
                self.assertEqual(compiled.returncode, 0, compiled.stderr)

            build_harness(exe, [])
            for mib in (32, 64, 76):
                image = exe if mib == 32 else tmpdir / f"driver{mib}.exe"
                if mib != 32:
                    build_harness(image, [f"-DSR_GAME_RAM_MIB={mib}"])
                for route, linked in itertools.product(("boot", "loadexec"), ("cached", "uncached")):
                    with self.subTest(mib=mib, route=route, linked=linked):
                        run = subprocess.run([image, "image_end", route, linked], capture_output=True,
                                             text=True, env=dict(os.environ, SR_BOOT_PATH="test"))
                        self.assertEqual(run.returncode, 0, run.stderr)
            lite = tmpdir / "lite.exe"
            build_harness(lite, ["-DSR_LITE_COMPACT_MEMORY"])
            self.check_vsh_launch(exe, lite, tmpdir)
            self.check_compact_loads(lite, tmpdir, sample_img)
            lite_title = tmpdir / "lite-title.exe"
            layout = tmpdir / "title-layout.h"
            layout.write_text(
                '#define SR_LITE_TITLE_DISC_ID "TEST01234"\n'
                "#define SR_LITE_TITLE_IMAGE_BYTES 256\n"
                "#define SR_LITE_FLAT_IMAGE_BYTES 4096\n",
                encoding="ascii",
            )
            build_harness(lite_title, ["-DSR_LITE_COMPACT_MEMORY", "-include", str(layout)],
                          str(RT_DIR / "iso_public.c"), str(RT_DIR / "iso_dir_walk.c"),
                          str(RT_DIR / "iso_mods.c"))
            self.check_lite_disc_load(lite, lite_title, tmpdir, sample_img)

            # 1. Valid seed trace
            seed_valid = subprocess.run([str(exe), "seed_valid", str(valid_trace)], capture_output=True, text=True)
            self.assertEqual(seed_valid.returncode, 0, seed_valid.stderr + seed_valid.stdout)

            # 2. Malformed seed trace (must not index OOB or mutate invalid regs)
            seed_malformed = subprocess.run([str(exe), "seed_malformed", str(malformed_trace)], capture_output=True, text=True)
            self.assertEqual(seed_malformed.returncode, 0, seed_malformed.stderr + seed_malformed.stdout)

            # 3. Read file tests
            read_missing = subprocess.run([str(exe), "read_missing"], capture_output=True, text=True)
            self.assertEqual(read_missing.returncode, 2, read_missing.stderr + read_missing.stdout)

            read_zero = subprocess.run([str(exe), "read_zero", str(zero_file)], capture_output=True, text=True)
            self.assertEqual(read_zero.returncode, 0, read_zero.stderr + read_zero.stdout)

            # 4. Valid ELF load
            valid_elf = subprocess.run([str(exe), "elf_valid"], capture_output=True, text=True)
            self.assertEqual(valid_elf.returncode, 0, valid_elf.stderr + valid_elf.stdout)

            # 5. Malformed ELF cases must exit(2)
            for mode in (
                "elf_truncated_hdr",
                "elf_phbounds",
                "elf_phentsize",
                "elf_ph_table_out_of_range",
                "elf_segbounds",
                "elf_filesz",
                "elf_guest_boundary",
                "elf_near_uint32_max",
                "elf_all_or_nothing",
                "elf_start_entry_refused",
            ):
                result = subprocess.run([str(exe), mode], capture_output=True, text=True)
                self.assertEqual(result.returncode, 2, f"{mode} expected exit code 2, got {result.returncode}.\nStderr: {result.stderr}\nStdout: {result.stdout}")
                self.assertEqual("ELF start entry cannot be read" in result.stderr,
                                 mode == "elf_start_entry_refused", f"{mode}: {result.stderr}")

            # 6. Valid --image load
            valid_img = subprocess.run([str(exe), "image_valid", str(sample_img)], capture_output=True, text=True)
            self.assertEqual(valid_img.returncode, 0, valid_img.stderr + valid_img.stdout)

            line = "v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off"
            self.check_authentic_limits(exe, sample_img, line)

            # 6a. files=patch (contract 11.3.15): the patches are asked for only by a valid Ace line
            # that says so, and a run that asked never goes on without them.
            for spec, answer, wanted, status in (
                (None, "-1", 0, 0), ("off", "-1", 0, 0), (f"{line};tier=ace", "-1", 0, 0),
                (f"{line};tier=ace;files=patch", "1", 1, 0),
                (f"{line};tier=ace;files=patch", "-1", 1, 1),
                (f"{line};files=patch", "1", 0, 1),            # refused: files needs tier=ace
            ):
                with self.subTest(file_patches=spec, answer=answer):
                    patch_env = {k: v for k, v in os.environ.items() if k != "SR_ACE"}
                    patch_env["HARNESS_FILE_PATCHES"] = answer
                    if spec is not None:
                        patch_env["SR_ACE"] = spec
                    patched = subprocess.run([str(exe), "image_valid", str(sample_img)],
                                             capture_output=True, text=True, timeout=60, env=patch_env)
                    self.assertEqual(patched.returncode, status, patched.stderr + patched.stdout)
                    self.assertIn(f"HARNESS_FILE_PATCHES wanted={wanted}\n", patched.stderr)
                    self.assertEqual("ENHANCEMENT_DATA_MISMATCH" in patched.stderr, status == 1, patched.stderr)
                    self.assertEqual("done (hit_hle=" in patched.stderr, status == 0, patched.stderr)

            unregistered = subprocess.run(
                [str(exe), "image_unregistered_nid", str(sample_img)],
                capture_output=True, text=True, timeout=60,
            )
            self.assertNotIn("SETJMP_FRAME_BEARING", unregistered.stderr)
            self.assertEqual(unregistered.returncode, 7, unregistered.stderr + unregistered.stdout)
            self.assertIn("done (hit_hle=1)", unregistered.stderr)
            self.assertIn("status=PASS", unregistered.stderr)
            self.assertIn("HLE_BOUNDARY_STOP", unregistered.stderr)

            # #3320: the same stop with driver_main at the top of a fiber stack whose next
            # 64 KiB are unreadable. An unwind that reads above the frame faults here every time.
            with self.subTest(stop="image_unregistered_nid_stack_top"):
                if sys.platform != "win32":
                    self.skipTest("WINDOWS_ONLY: the stack-top placement uses a Win32 fiber")
                stack_top = subprocess.run(
                    [str(exe), "image_unregistered_nid_stack_top", str(sample_img)],
                    capture_output=True, text=True, timeout=60,
                )
                if stack_top.returncode == 132:
                    self.skipTest("STACK_TOP_UNPLACEABLE: the fiber frame is not at the top of its stack")
                self.assertEqual(stack_top.returncode, 7, stack_top.stderr + stack_top.stdout)
                self.assertIn("done (hit_hle=1)", stack_top.stderr)
                self.assertIn("status=PASS", stack_top.stderr)
                self.assertIn("HLE_BOUNDARY_STOP", stack_top.stderr)

            for refusal in ("reset", "boot", "sched_run"):
                with self.subTest(loadexec_refusal=refusal):
                    refusal_env = os.environ.copy()
                    if refusal == "sched_run":
                        refusal_env["HARNESS_SCHED_RUN_FAILS"] = "1"
                    refused = subprocess.run(
                        [str(exe), "loadexec_refused_teardown", str(sample_img), refusal],
                        capture_output=True, text=True, timeout=60, env=refusal_env,
                    )
                    self.assertEqual(refused.returncode, 2, refused.stderr + refused.stdout)

            # 6b. The direct entry's $ra (#1375): the host return address unless the
            # reference trace recorded one, as the reference runner starts too. Its FCR31 is the
            # PSP's thread-entry word, but an init line that leaves it out means 0, because the
            # trace writer leaves out registers that are zero.
            unrecorded_ra = tmpdir / "unrecorded-ra.trace"
            unrecorded_ra.write_text("# init r29=09f00000\n", encoding="ascii", newline="\n")
            recorded_ra = tmpdir / "recorded-ra.trace"
            recorded_ra.write_text("# init r29=09f00000 r31=08812340\n", encoding="ascii", newline="\n")
            recorded_fcr31 = tmpdir / "recorded-fcr31.trace"
            recorded_fcr31.write_text("# init r29=09f00000 fcr31=01000003\n", encoding="ascii", newline="\n")
            for trace, expected_ra, expected_fcr31 in (
                    ("none", "fffffff0", "00000e00"), (str(unrecorded_ra), "fffffff0", "00000000"),
                    (str(recorded_ra), "08812340", "00000000"),
                    (str(recorded_fcr31), "fffffff0", "01000003")):
                entry_ra = subprocess.run(
                    [str(exe), "image_entry_ra", str(sample_img), trace, expected_ra,
                     expected_fcr31],
                    capture_output=True, text=True,
                )
                self.assertEqual(entry_ra.returncode, 0,
                                 f"{trace}: {entry_ra.stderr}{entry_ra.stdout}")

            boot_args_env = os.environ.copy()
            boot_args_env["SR_BOOT_PATH"] = "disc0:/PSP_GAME/SYSDIR/SYNTHETIC.BIN"
            boot_args = subprocess.run(
                [str(exe), "image_boot_args", str(sample_img)],
                capture_output=True, text=True, env=boot_args_env,
            )
            self.assertEqual(boot_args.returncode, 0, boot_args.stderr + boot_args.stdout)

            direct_boot_args = subprocess.run(
                [str(exe), "image_boot_args_direct", str(sample_img)],
                capture_output=True, text=True, env=boot_args_env,
            )
            self.assertEqual(
                direct_boot_args.returncode, 0,
                direct_boot_args.stderr + direct_boot_args.stdout,
            )

            # 6c. #2361: the scheduler path opens the host audio device once, after the
            # scheduler thread's priority raise and before the guest starts, and a LoadExec
            # restart does not open it again; the direct boot opens nothing. With the open
            # answering -1 (a host with no device) the run must still reach sched_run and end
            # as a normal run (exit 0): the driver does not depend on the open succeeding.
            for fails in ("0", "1"):
                for restart in ([], ["loadexec"]):
                    audio_env = os.environ.copy()
                    audio_env["HARNESS_AUDIO_OPEN_FAILS"] = fails
                    audio_sched = subprocess.run(
                        [str(exe), "audio_open_sched", str(sample_img), *restart],
                        capture_output=True, text=True, env=audio_env,
                    )
                    self.assertEqual(audio_sched.returncode, 0,
                                     f"open fails={fails} {restart}: "
                                     f"{audio_sched.stderr}{audio_sched.stdout}")
            # 6c'. #4545: a window launch whose display gui_init refused (no picture mode the
            # window can show the game, its pause menu and its HUD in) ends with status 2 before
            # the game starts, after the run's ordered teardown; on a usable display the same
            # launch runs the game and ends as a normal run.
            # #5083: so does a launch that needed a window no presenter could open.
            for mode in ("display_refused", "window_refused"):
                for display, status in (("refused", 2), ("usable", 0)):
                    with self.subTest(mode=mode, display=display):
                        shown = subprocess.run(
                            [str(exe), mode, str(sample_img), display],
                            capture_output=True, text=True, timeout=60,
                        )
                        self.assertEqual(shown.returncode, status, shown.stderr + shown.stdout)
            for title in ("titled", "untitled"):
                with self.subTest(caption=title):
                    caption = subprocess.run(
                        [str(exe), "caption", str(sample_img), title],
                        capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=60,
                    )
                    self.assertEqual(caption.returncode, 0, caption.stderr + caption.stdout)
            # 6c''. #5853: the driver hands the scheduler the menu over a running game.
            pause_host = subprocess.run(
                [str(exe), "pause_host", str(sample_img)], capture_output=True, text=True, timeout=60,
            )
            self.assertEqual(pause_host.returncode, 0, pause_host.stderr + pause_host.stdout)
            # 6d. A scheduler run whose module_start thread could not be created ran no guest
            # thread: the driver ends it with status 2, never as a run that returned (exit 0).
            no_entry_env = os.environ.copy()
            no_entry_env["HARNESS_SCHED_RUN_FAILS"] = "1"
            no_entry = subprocess.run(
                [str(exe), "audio_open_sched", str(sample_img)],
                capture_output=True, text=True, env=no_entry_env,
            )
            self.assertEqual(no_entry.returncode, 2, no_entry.stderr + no_entry.stdout)
            # 6e. #3382: a scheduler run that ended in a GUEST_DEADLOCK ends with status 12,
            # never as a run that returned (exit 0), and boots no queued LoadExec program.
            deadlock_env = os.environ.copy()
            deadlock_env["HARNESS_SCHED_RUN_DEADLOCK"] = "1"
            for restart in ([], ["loadexec"]):
                deadlocked = subprocess.run(
                    [str(exe), "audio_open_sched", str(sample_img), *restart],
                    capture_output=True, text=True, env=deadlock_env,
                )
                self.assertEqual(deadlocked.returncode, 12,
                                 f"{restart}: {deadlocked.stderr}{deadlocked.stdout}")
                self.assertEqual(deadlocked.stderr.count("HARNESS_SCHED_RUN_DEADLOCK call="), 1,
                                 deadlocked.stderr)
            audio_direct = subprocess.run(
                [str(exe), "audio_open_direct", str(sample_img)], capture_output=True, text=True
            )
            self.assertEqual(audio_direct.returncode, 0, audio_direct.stderr + audio_direct.stdout)

            expected_img = subprocess.run(
                [str(exe), "image_expect_valid", str(sample_img)], capture_output=True, text=True
            )
            self.assertEqual(expected_img.returncode, 0, expected_img.stderr + expected_img.stdout)
            self.assertIn(
                "DRIVER_EXPECT_U32 addr=0x08000020 got=0x12345678 expected=0x12345678 status=PASS",
                expected_img.stderr,
            )

            multiple_img = subprocess.run(
                [str(exe), "image_expect_multiple", str(sample_img)], capture_output=True, text=True
            )
            self.assertEqual(multiple_img.returncode, 0, multiple_img.stderr + multiple_img.stdout)
            self.assertEqual(multiple_img.stderr.count("DRIVER_EXPECT_U32"), 2)
            self.assertIn(
                "DRIVER_EXPECT_U32 addr=0x08000024 got=0xaabbccdd expected=0xaabbccdd status=PASS",
                multiple_img.stderr,
            )

            capacity_img = subprocess.run(
                [str(exe), "image_expect_capacity", str(sample_img)], capture_output=True, text=True
            )
            self.assertEqual(capacity_img.returncode, 2, capacity_img.stderr + capacity_img.stdout)
            self.assertIn("invalid or duplicate --expect-u32 option", capacity_img.stderr)
            self.assertNotIn("DRIVER_EXPECT_U32", capacity_img.stderr)

            mismatched_img = subprocess.run(
                [str(exe), "image_expect_mismatch", str(sample_img)], capture_output=True, text=True
            )
            self.assertEqual(mismatched_img.returncode, 3, mismatched_img.stderr + mismatched_img.stdout)
            self.assertIn("status=FAIL", mismatched_img.stderr)

            for mode in (
                "image_expect_malformed",
                "image_expect_out_of_range",
                "image_expect_unaligned",
                "image_expect_duplicate",
            ):
                result = subprocess.run([str(exe), mode, str(sample_img)], capture_output=True, text=True)
                self.assertEqual(
                    result.returncode,
                    2,
                    f"{mode} expected exit code 2, got {result.returncode}.\n"
                    f"Stderr: {result.stderr}\nStdout: {result.stdout}",
                )

            # 7. Malformed --image cases must exit(2)
            for mode in (
                "image_invalid_base",
                "image_invalid_entry",
                "image_trailing_junk",
                "image_overflow",
                "image_invalid_span",
            ):
                result = subprocess.run([str(exe), mode, str(sample_img)], capture_output=True, text=True)
                self.assertEqual(result.returncode, 2, f"{mode} expected exit code 2, got {result.returncode}.\nStderr: {result.stderr}\nStdout: {result.stdout}")

            # Quiet mode deliberately checks both freopen results.  The null
            # device exists on supported hosts, so this exercises the success
            # path while the strict compile above guards the warning path.
            quiet_env = os.environ.copy()
            quiet_env["SR_QUIET"] = "1"
            quiet = subprocess.run(
                [str(exe), "image_invalid_base", str(sample_img)],
                capture_output=True,
                text=True,
                env=quiet_env,
            )
            self.assertEqual(quiet.returncode, 2, quiet.stderr + quiet.stdout)


class TestRuntimeSetjmp(unittest.TestCase):
    """#3320: the runtime arms its non-local exits with sr_setjmp (recomp.h), never setjmp."""

    def test_runtime_arms_no_bare_setjmp(self):
        comment = re.compile(r"/\*.*?\*/|//[^\n]*", re.S)
        bare = re.compile(r"(?<![\w])setjmp\s*\(")
        found = []
        for path in sorted(RT_DIR.glob("*.[ch]")):
            code = comment.sub("", path.read_text(encoding="utf-8", errors="replace"))
            for line in code.splitlines():
                if bare.search(line) and not line.lstrip().startswith("#define sr_setjmp"):
                    found.append(f"{path.name}: {line.strip()}")
        self.assertEqual(found, [], "use sr_setjmp (recomp.h) for a runtime setjmp")
        header = (RT_DIR / "recomp.h").read_text(encoding="utf-8")
        self.assertIn("#define sr_setjmp(buffer) _setjmp((buffer), NULL)", header)


if __name__ == "__main__":
    unittest.main()
