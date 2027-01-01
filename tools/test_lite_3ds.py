# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors
"""Exercise the portable parts of the New 3DS presenter and its device log."""

import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import hle_sources  # noqa: E402
import makefile_text  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
CC = shutil.which("gcc")


def _code(path: str) -> str:
    """The file's C code without comments and string literals."""
    text = (ROOT / path).read_text(encoding="utf-8")
    return re.sub(r"""/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\\n])*"|'(?:\\.|[^'\\\n])*'""", " ", text, flags=re.S)


def _make_variables() -> dict[str, str]:
    text = makefile_text.read_makefile() + (ROOT / "mk/lite_3ds.mk").read_text(encoding="utf-8")
    return dict(re.findall(r"^(\w+)\s*:?=\s*(.*)$", text.replace("\\\n", " "), flags=re.M))


def _linked_sources() -> list[str]:
    lists = _make_variables()
    core = " ".join(f"src/core/{name}.c" for name in lists["LITE_CORE"].split())
    files = lists["LITE_SRCS"].replace("$(LITE_CORE)", core)
    while name := re.search(r"\$\((\w+)\)", files):
        files = files.replace(name[0], lists[name[1]])
    return sorted(set(re.findall(r"\bsrc/[\w/]+\.c\b", files)))


def _platform_gaps(sources: dict[str, str]) -> dict[tuple[str, str], set[str]]:
    """Select Lite's branches without needing SDK headers on the PC."""
    assert CC is not None
    variables = _make_variables()
    # The nightly builds use LITE_TITLE=0. vfs_contained.h selects the 3DS backend.

    def defines(key: str) -> list[str]:
        return [re.sub(r"\$\((\w+)\)", lambda m: variables[m[1]], flag)
                for flag in variables[key].split() if flag.startswith("-D")]

    common = defines("LITE_CFLAGS")
    extra = {"src/rt/driver.c": defines("LITE_DRIVER_CFLAGS"), "src/rt/ge.c": defines("LITE_GE_CFLAGS")}
    calls: dict[tuple[str, str], set[str]] = {}
    defined = set()
    for path, source in sources.items():
        if "nk_platform_" not in source:
            continue
        # hle_io.c checks the cluster size against the shared header during preprocessing.
        if path == "src/rt/hle_io.c":
            source = _code("src/core/nk_memstick_layout.h") + "\n" + source
        code = subprocess.check_output(
            [CC, "-E", "-P", "-undef", *common, *extra.get(path, []), "-DSR_CD_BACKEND_3DS", "-x", "c", "-"],
            input=re.sub(r"(?m)^[ \t]*#\s*include\b.*", "", source), text=True)
        defined.update(re.findall(r"^(?!static\b)[A-Za-z_][\w \t*]*?\bnk_platform_(\w+)\s*\([^;{}]*\)\s*\{",
                                  code, flags=re.M))
        # Keep declarations and unmatched calls visible even outside a known function.
        caller = ""
        for token in re.finditer(r"^[A-Za-z_][\w \t*]*?\b(\w+)\s*\([^;{}]*\)\s*\{|"
                                 r"^}|\b(nk_platform_\w+)\s*\(", code, flags=re.M):
            if token[2]:
                calls.setdefault((path, caller), set()).add(token[2].removeprefix("nk_platform_"))
            else:
                caller = token[1] or ""
    return {site: names - defined for site, names in calls.items() if names - defined}


class LiteLinkTests(unittest.TestCase):
    @unittest.skipUnless(CC, "TOOLCHAIN_MISSING: C compiler unavailable")
    def test_platform_link(self) -> None:
        # --gc-sections drops these desktop paths. Keep each exception local to its caller.
        font, profile, xb, archive = (f"src/core/nk_{name}.c" for name in ("font", "input_profile", "xb", "zip"))
        discarded = {
            # Importing fonts and editing input profiles belong to the player.
            (font, "font_folder_has_pgf"): {"list_files"},
            (font, "font_import"): {"file_lock_release", "list_files", "sync_dir"},
            (font, "font_lock_cache"): {"file_lock_acquire"},
            (font, "font_remove_file"): {"remove_empty_dir"},
            (font, "font_replace_manifest"): {"sync_file"},
            (font, "font_write_bytes"): {"sync_file"},
            (font, "nk_font_find_psp_folder"): {"list_drive_roots"},
            (font, "nk_font_remove_imports"): {"file_lock_release", "sync_dir"},
            (profile, "nk_pad_mappings_path"): {"resolve_path"},
            (profile, "nk_pad_mappings_save"): {"sync_file"},
            (profile, "pad_mappings_read"): {"open_regular_file"},
            (profile, "profile_document_write"): {"sync_file"},
            # Lite reads archives in memory. It never extracts or backs them up on the host.
            (xb, "nk_xb_unpack"): {"path_exceeds_limit"},
            (xb, "parent_path_exceeds_limit"): {"path_exceeds_limit"},
            (xb, "xb_check_host_names_distinct"): {"compare_file_names", "paths_fold_case"},
            (xb, "xb_host_name_order"): {"compare_file_names"},
            (archive, "nk_zip_reader_extract"): {"set_file_write_time"},
            (archive, "nk_zip_reader_open_file_with"): {"last_stream_error"},
            (archive, "nk_zip_reader_open_stream_with"): {"last_stream_error"},
            (archive, "nk_zip_writer_add_file"): {"file_write_time"},
            (archive, "nk_zip_writer_open"): {"clear_stream_error"},
            (archive, "zip_confirm_tree_entry"): {"last_os_error", "last_stream_error", "open_regular_file_shared"},
            (archive, "zip_digest_tree_entry"): {"last_os_error", "last_stream_error", "open_regular_file_shared"},
            (archive, "zip_list_folder"): {"list_dir_counted"},
            (archive, "zip_output_fail"): {"last_stream_error", "os_error_is_disk_full"},
            (archive, "zip_sync_file"): {"sync_file"},
            (archive, "zip_sync_folders"): {"sync_dir"},
            (archive, "zip_walk_tree"): {"last_os_error", "list_dir_report_skipped"},
            (archive, "zip_writer_fail"): {"last_stream_error"},
            # No texture dumping or scanning of replacement folders on Lite.
            ("src/rt/fbcap.c", "cap_write_file"): {"process_id"},
            ("src/rt/fbcap.c", "publish_new"): {"process_id"},
            ("src/rt/fbcap.c", "sr_texdump_folder_problem"): {"path_is_absolute"},
            ("src/rt/texrepl.c", "folder_look"): {"list_dir"},
            ("src/rt/texrepl.c", "texrepl_open"): {"list_files"},
        }
        linked = _linked_sources()
        self.assertIn("src/rt/hle_route.c", linked)
        self.assertIn("src/core/nk_platform_n3ds.c", linked)
        self.maxDiff = None
        self.assertEqual(_platform_gaps({path: _code(path) for path in linked}), discarded)

    @unittest.skipUnless(CC, "TOOLCHAIN_MISSING: C compiler unavailable")
    def test_live_calls_in_the_same_file_and_recorder_branch(self) -> None:
        path = "src/core/nk_input_profile.c"
        source = _code(path)
        for call in ("resolve_path", "missing"):
            with self.subTest(call=call):
                extra = f"\n#ifdef SR_FLIGHT_RECORDER_LINKED\nvoid live(void) {{ nk_platform_{call}(); }}\n#endif\n"
                self.assertNotEqual(_platform_gaps({path: source + extra}), _platform_gaps({path: source}))

    def test_nightly_cross_build(self) -> None:
        ci = (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
        job = ci.partition("\n  lite_3ds:\n")[2]
        job = re.split(r"\n  \w+:", job, maxsplit=1)[0]
        self.assertRegex(job, r"devkitpro/devkitarm@sha256:[0-9a-f]{64}\s")
        self.assertIn('docker run --rm --network none -i ', job)
        self.assertIn('echo "60311d7eb782ba4db8dcf29c01c25e04071973a464a31dd96016dcdbe3ec9427  '
                      'build/sdl.tar.gz" | sha256sum --check --strict', job)
        for command in ('-DCMAKE_TOOLCHAIN_FILE="$DEVKITPRO/cmake/3DS.cmake"', "-DSDL_STATIC=ON",
                        "cmake --build", "cmake --install", "wheel/cmake/data:/opt/cmake:ro",
                        'make -j"$(nproc)" -f mk/lite_3ds.mk lite-3ds',
                        "homebrew_corpus.py build gu-cube", "homebrew_corpus.py build controller-basic",
                        "production_smoke/generate.py generate", "build_lite gu-cube build/cube.elf",
                        "build_lite minimal build/minimal/guest.prx", "build_lite controller build/controller.elf",
                        'GAME_ELF="$2"', 'test -s "build/$1/lite-3ds/cube/$1.3dsx"'):
            with self.subTest(command=command):
                self.assertIn(command, job)

    @unittest.skipUnless(CC, "TOOLCHAIN_MISSING: C compiler unavailable")
    def test_missing_platform_link(self) -> None:
        # #6225 hid mkdir_p behind NK_NEWLIB_DATA. A declaration cannot satisfy the link either.
        for definition in ("", "bool nk_platform_mkdir_p(void);", "static bool nk_platform_mkdir_p(void) {}",
                           "#ifdef NK_NEWLIB_DATA\nbool nk_platform_mkdir_p(void) {}\n#endif"):
            with self.subTest(definition=definition):
                gaps = _platform_gaps({
                    "src/core/nk_platform_n3ds.c": definition,
                    "src/rt/hle_route.c": "void open_log(void) { nk_platform_mkdir_p(); }",
                })
                self.assertEqual(gaps.get(("src/rt/hle_route.c", "open_log")), {"mkdir_p"})

        # The fbcap.c exception cannot cover a live call in a different file.
        self.assertEqual(_platform_gaps({
            "src/rt/hle_route.c": "#ifdef __3DS__\nint f(void) { return nk_platform_path_is_absolute(0); }\n#endif",
        }), {("src/rt/hle_route.c", "f"): {"path_is_absolute"}})

    def test_presenter_defines_every_gui_function_the_driver_uses(self) -> None:
        """mk/lite_3ds.mk links driver.c with lite_present.c in place of gui.c."""
        recipe = (ROOT / "mk/lite_3ds.mk").read_text(encoding="utf-8")
        self.assertIn("src/platform/n3ds/lite_present.c", recipe)
        self.assertNotIn("src/rt/gui.c", recipe)
        driver = _code("src/rt/driver.c")
        variables = set(re.findall(r"\b(gui_\w+)\s*=[^=]", driver))
        used = set(re.findall(r"\bgui_\w+", driver)) - variables
        defined = set(re.findall(r"^(?!static\b)[A-Za-z_][\w \t*]*?\b(gui_\w+)\([^;{}]*\)\s*\{",
                                 _code("src/platform/n3ds/lite_present.c"), flags=re.M))
        self.assertIn("gui_init", used)
        self.assertEqual(sorted(used - defined), [], "undefined in the New 3DS link")

    def test_the_runtime_asks_for_no_clock_the_device_lacks(self) -> None:
        """devkitARM's time.h declares timespec_get, and its C library has none."""
        linked = _linked_sources()
        self.assertIn("src/rt/nkstate.c", linked)
        self.assertEqual([path for path in linked if "timespec_get" in _code(path)], [])


class LiteDialogContractTests(unittest.TestCase):
    def test_an_unseen_question_on_the_device_is_answered_no(self) -> None:
        """A person holds the 3DS and Lite draws no dialogs, so its dialog host goes through the
        shared rule that gives an unseen question No (dialog-ui-selftest runs the rule; this file
        cannot be compiled without libctru)."""
        presenter = (ROOT / "src/platform/n3ds/lite_present.c").read_text(encoding="utf-8")
        self.assertIn("int gui_dialog_host(void) { return sr_dialog_ui_host_undrawn(s_ready); }", presenter)
        self.assertEqual(len(re.findall(r"\bint gui_dialog_host\(void\)", presenter)), 1)
        build = (ROOT / "mk/lite_3ds.mk").read_text(encoding="utf-8")
        self.assertIn("src/rt/dialog_ui.c", build)
        rule = (ROOT / "src/rt/dialog_ui.c").read_text(encoding="utf-8")
        body = rule.split("int sr_dialog_ui_host_undrawn(int person) {", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("== DIALOG_UI_UNSHOWN)", body)
        self.assertIn("sr_dialog_ui_abandon(", body)
        self.assertTrue(body.rstrip().endswith("return 0;"))


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: C compiler unavailable")
class LiteHostTests(unittest.TestCase):
    def test_software_ge_is_compiled_for_speed(self) -> None:
        """Check the last -O for each object without a 3DS toolchain."""
        make = shutil.which("mingw32-make") or shutil.which("make")
        if not make:
            self.skipTest("TOOLCHAIN_MISSING: make unavailable")
        with tempfile.TemporaryDirectory(prefix="nk-lite-flags-") as tmp:
            root = Path(tmp).as_posix()
            objects = [f"{root}/lite-3ds/cube/arm/src/rt/{name}.o" for name in ("ge", "sched")]
            command = [make, "-n", "-f", "mk/lite_3ds.mk", f"BUILD_ROOT={root}",
                       f"PYTHON={Path(sys.executable).as_posix()}", *objects]
            builds = [subprocess.run(command + flags, cwd=ROOT, capture_output=True,
                                     text=True, timeout=180, check=True).stdout
                      for flags in ([], ["LITE_GE_CFLAGS=-Os"])]
        for name, level in (("ge", "-O2"), ("sched", "-Os")):
            line = next(line for line in builds[0].splitlines() if f'-c "src/rt/{name}.c"' in line)
            self.assertEqual([word for word in line.split() if word.startswith("-O")][-1], level, name)
        stamps = [re.findall(r"\.lite-compile-[0-9a-f]+", build)[0] for build in builds]
        self.assertNotEqual(stamps[0], stamps[1])

    def test_virtual_pad_latch_ignores_host_pump_order(self) -> None:
        assert CC is not None
        presenter = (ROOT / "src/platform/n3ds/lite_present.c").read_text(encoding="utf-8")
        route = hle_sources.function_text("void sr_ctrl_sample(void) {")
        pump = presenter.split("void gui_pump(void) {", 1)[1].split("\n}\n", 1)[0]
        latch = route.split("void sr_ctrl_sample(void) {", 1)[1].split("/* The left stick.", 1)[0]
        fixture_code = r"""
#include <stdint.h>
#include <string.h>
#define __3DS__ 1
#define LITE_OS_QUIT 2
static int s_ready = 1, s_quit, deterministic = 1, reads;
static uint32_t fresh, held, sampled;
static int aptMainLoop(void) { return 1; }
static int sched_clock_deterministic(void) { return deterministic; }
static int sched_pause_pending(void) { return 0; }
static int sr_replay_pad_skip(int pause) { return pause; }
static void lite_quit(const char *why, int how) { (void)why; (void)how; s_quit = 1; }
static void nk_lite_poll_pad(void) { ++reads; held = fresh; }
static void lite_poll_present(void) {}
"""
        exercise = r"""
int main(void) {
    fresh = 0x4000;
    gui_pump();
    if (reads != 0) return 1;
    sample();
    if (reads != 1 || sampled != 0x4000) return 2;
    fresh = 0;
    gui_pump();
    if (reads != 1) return 3;
    sample();
    if (reads != 2 || sampled != 0) return 4;
    deterministic = 0;
    gui_pump();
    sample();
    return reads != 3;
}
"""
        with tempfile.TemporaryDirectory() as scratch:
            source = Path(scratch) / "pad.c"
            exe = Path(scratch) / "pad.exe"
            source.write_text(
                fixture_code + "void gui_pump(void) {" + pump + "\n}\n"
                + "void sample(void) {" + latch + "\nsampled = held;\n}\n" + exercise,
                encoding="utf-8",
            )
            subprocess.run([CC, "-std=c11", "-Wall", "-Wextra", "-Werror", str(source), "-o", str(exe)],
                           check=True)
            subprocess.run([str(exe)], check=True)

    def test_title_log_flushes_on_period_and_stop(self) -> None:
        assert CC is not None
        code = (ROOT / "src/platform/n3ds/lite_main.c").read_text(encoding="utf-8")
        start = code.index("static void lite_log_flush(")
        flush = code[start:code.index("\n}\n", start) + 3]
        support = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define SYSCLOCK_ARM11 100
typedef int LightLock;
static LightLock card_log_lock;
static void LightLock_Lock(LightLock *lock) { assert((*lock)++ == 0); }
static void LightLock_Unlock(LightLock *lock) { assert(--(*lock) == 0); }
static uint64_t tick, card_log_tick;
static uint64_t svcGetSystemTick(void) { return tick; }
static FILE *card_log;
static char pending_log[16] = "boot";
static size_t pending_log_size = 4, dropped_log_bytes;
static unsigned card_log_batches;
"""
        exercise = r"""
int main(void) {
    card_log = tmpfile();
    assert(card_log);
    tick = 299;
    lite_log_flush(0);
    assert(card_log_batches == 0 && pending_log_size == 4);
    tick = 300;
    lite_log_flush(0);
    assert(card_log_batches == 1 && pending_log_size == 0);
    memcpy(pending_log, "stop", 4);
    pending_log_size = 4;
    tick = 301;
    lite_log_flush(0);
    assert(card_log_batches == 1 && pending_log_size == 4);
    lite_log_flush(1);
    assert(card_log_batches == 2 && pending_log_size == 0);
    rewind(card_log);
    char actual[8];
    assert(fread(actual, 1, sizeof actual, card_log) == sizeof actual);
    assert(memcmp(actual, "bootstop", sizeof actual) == 0);
    fclose(card_log);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as scratch:
            source = Path(scratch) / "lite_log.c"
            exe = source.with_suffix(".exe")
            source.write_text(support + flush + exercise, encoding="utf-8")
            subprocess.run(
                [CC, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", str(source), "-o", str(exe)],
                check=True,
            )
            subprocess.run([str(exe)], check=True)

    def test_random_service_closes_after_each_open(self) -> None:
        assert CC is not None
        code = (ROOT / "src/core/nk_platform_n3ds.c").read_text(encoding="utf-8")
        start = code.index("bool nk_platform_random_bytes(")
        implementation = code[start:code.index("\n}\n", start) + 3]
        support = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
typedef int Result;
#define R_FAILED(result) ((result) < 0)
#define R_SUCCEEDED(result) ((result) >= 0)
static unsigned opens, reads, closes;
static Result open_result, read_result;
static Result psInit(void) { ++opens; return open_result; }
static void psExit(void) { ++closes; }
static Result PS_GenerateRandomBytes(void *out, size_t n) {
    ++reads;
    if (read_result >= 0) memset(out, 42, n);
    return read_result;
}
"""
        exercise = r"""
int main(void) {
    unsigned char bytes[16] = {0};
    assert(nk_platform_random_bytes(NULL, 0) && !nk_platform_random_bytes(NULL, 1));
    assert(opens == 0 && reads == 0 && closes == 0);
    open_result = -1;
    assert(!nk_platform_random_bytes(bytes, sizeof bytes));
    assert(opens == 1 && reads == 0 && closes == 0);
    open_result = 0;
    read_result = -1;
    assert(!nk_platform_random_bytes(bytes, sizeof bytes));
    assert(opens == 2 && reads == 1 && closes == 1);
    read_result = 0;
    assert(nk_platform_random_bytes(bytes, sizeof bytes));
    assert(opens == 3 && reads == 2 && closes == 2);
    for (size_t i = 0; i < sizeof bytes; ++i) assert(bytes[i] == 42);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as scratch:
            source = Path(scratch) / "random.c"
            exe = source.with_suffix(".exe")
            source.write_text(support + implementation + exercise, encoding="utf-8")
            subprocess.run(
                [CC, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", str(source), "-o", str(exe)],
                check=True,
            )
            subprocess.run([str(exe)], check=True)

    def test_frame_scaler_and_pad(self) -> None:
        assert CC is not None
        with tempfile.TemporaryDirectory() as scratch:
            exe = Path(scratch) / ("frame.exe" if os.name == "nt" else "frame")
            subprocess.run(
                [CC, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 str(ROOT / "tests/native/lite_frame_selftest.c"), "-o", str(exe)], check=True,
            )
            subprocess.run([str(exe)], check=True)

    def test_submit_leaves_wait_to_the_next_buffer_write(self) -> None:
        assert CC is not None
        # Compile the real present control flow with an instrumented GSP and a
        # minimal pixel writer. The ARM scaler is tested separately.
        code = (ROOT / "src/platform/n3ds/lite_present.c").read_text(encoding="utf-8")
        def presenter_body(signature: str) -> str:
            start = code.index(signature)
            return code[start:code.index("\n}\n", start) + 3]

        implementation = "".join(presenter_body(signature) for signature in (
            "static void lite_complete_present(void)",
            "static void lite_poll_present(void)",
            "void gui_shutdown(void)",
            "static int lite_wait_for_display(void)",
            "static int lite_submit(",
            "int gui_present(",
        ))
        support = r"""#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define NK_LITE_SCREEN_BYTES 32
#define GSP_SCREEN_TOP 0
#define GFX_TOP 0
#define GSPGPU_EVENT_VBlank0 0
#define LITE_FAILURE 1
#define LITE_OS_QUIT 2
#define R_FAILED(x) ((x) < 0)
static int pending, waits, errors, writes_pending, queued, accepted, presented, s_quit, s_probe_frame;
static int s_display_hooked, s_display_hook, s_hid, s_immediate;
static int flush_failure, apt_open = 1, s_ready = 1, s_gfx = 1;
static int retired_while_pending;
static bool s_present_queued;
static uint8_t screen[NK_LITE_SCREEN_BYTES];
static uint8_t guest[16];
#define SR_HOST(address) (guest + (address))
static int gspIsPresentPending(int screen_id) { (void)screen_id; return pending; }
static int aptMainLoop(void) { return apt_open; }
static void gspWaitForVBlank(void) { ++waits; pending = 0; }
static void lite_quit(const char *msg, int code) { (void)msg; s_quit = s_immediate = code; ++errors; }
static void aptUnhook(int *hook) { (void)hook; }
static void gspSetEventCallback(int event, void (*fn)(void *), void *ctx, bool once) {
    (void)event; (void)fn; (void)ctx; (void)once;
}
static void gfxExit(void) { pending = 0; }
static void hidExit(void) {}
static int GSPGPU_FlushDataCache(uint8_t *data, unsigned size) {
    return data != screen || size != sizeof screen || flush_failure ? -1 : 0;
}
static void gfxScreenSwapBuffers(int screen_id, bool stereo) {
    (void)screen_id; (void)stereo;
    ++queued; pending = 1;
}
static uint64_t svcGetSystemTick(void) { return 7; }
static void nk_lite_display_waited(uint64_t ticks) { (void)ticks; }
static uint32_t nk_lite_frame_bytes(unsigned format, uint32_t stride) { (void)format; return stride; }
static int lite_display_readable(uint32_t addr, uint32_t bytes) { return addr == 0 && bytes == 4; }
static int lite_top_buffer(uint8_t **buffer) { *buffer = screen; return 1; }
static void lite_probe_accepted(const uint8_t *buf, uint32_t addr, int format, uint32_t stride) {
    (void)buf; (void)addr; (void)format; (void)stride; ++s_probe_frame;
}
static void nk_lite_frame_queued(uint64_t start, uint64_t end) {
    if (start == 7 && end == 7) ++accepted;
}
static void nk_lite_frame_retired(void) {
    if (pending) ++retired_while_pending;
    ++presented;
}
static int nk_lite_present_pixels(const uint8_t *src, uint32_t bytes, unsigned fmt,
        uint32_t stride, uint8_t *dst, unsigned cap, uint64_t start,
        int (*submit)(uint8_t *, uint64_t *), void (*record)(uint64_t, uint64_t)) {
    (void)fmt; (void)stride; (void)cap;
    if (pending) ++writes_pending;
    memcpy(dst,src,bytes);
    uint64_t end;
    if (!submit(dst,&end)) return 0;
    record(start,end);
    return 1;
}
"""
        exercise = r"""
int main(void) {
    if (!gui_present(0,3,4) || queued != 1 || accepted != 1 || presented != 0)
        return fprintf(stderr, "queued swap counted before GSP retirement\n"), 8;
    lite_poll_present();
    if (waits != 0 || !pending || presented != 0)
        return fprintf(stderr, "first swap blocked or was counted while pending\n"), 9;
    if (!gui_present(0,3,4) || queued != 2 || accepted != 2 || presented != 1 ||
        waits != 1 || writes_pending || retired_while_pending)
        return fprintf(stderr, "the next buffer write did not respect prior GSP retirement\n"), 10;
    pending = 0;
    lite_poll_present();
    lite_poll_present();
    if (presented != 2 || waits != 1)
        return fprintf(stderr, "a completed swap was dropped, counted twice, or waited on unnecessarily\n"), 11;
    flush_failure = 1;
    if (gui_present(0,3,4) || queued != 2 || accepted != 2 || presented != 2 || errors != 1)
        return fprintf(stderr, "flush failure advanced a frame\n"), 12;
    s_quit = s_immediate = flush_failure = 0;
    if (!gui_present(0,3,4) || queued != 3 || accepted != 3 || presented != 2)
        return fprintf(stderr, "third swap refused or counted before retirement\n"), 13;
    apt_open = 0;
    if (gui_present(0,3,4) || queued != 3 || accepted != 3 || presented != 2 ||
        waits != 1 || writes_pending || retired_while_pending || errors != 2)
        return fprintf(stderr, "APT cancellation advanced the pending frame\n"), 14;
    gui_shutdown();
    lite_poll_present();
    if (presented != 2 || waits != 1 || s_present_queued)
        return fprintf(stderr, "shutdown incorrectly counted or waited for an unconfirmed swap\n"), 15;
    apt_open = s_ready = s_gfx = 1;
    s_quit = s_immediate = 0;
    if (!gui_present(0,3,4) || accepted != 4 || presented != 2)
        return fprintf(stderr, "last swap refused or counted before retirement\n"), 16;
    pending = 0;
    gui_shutdown();
    if (accepted != 4 || presented != 3 || waits != 1 || retired_while_pending)
        return fprintf(stderr, "shutdown failed to record an observed final retirement\n"), 17;
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as scratch:
            source = Path(scratch) / "present.c"
            exe = Path(scratch) / ("present.exe" if os.name == "nt" else "present")
            source.write_text(support + implementation + exercise, encoding="utf-8")
            subprocess.run(
                [CC, "-std=c11", "-Wall", "-Wextra", "-Werror", str(source), "-o", str(exe)],
                check=True,
            )
            subprocess.run([str(exe)], check=True)

    def test_stops_are_named_on_the_bottom_screen(self) -> None:
        assert CC is not None
        harness = r"""
#include "lite_log.h"
#include <assert.h>
#include <string.h>

int main(void) {
    assert(strstr(nk_lite_stop_sentence("LITE_NEW_3DS_REQUIRED"), "New Nintendo 3DS"));
    assert(nk_lite_stop_sentence("LITE_64M_RAM_REQUIRED: PARAM.SFO MEMSIZE=1 requests extended RAM"));
    assert(nk_lite_stop_sentence("LITE_TITLE_IMAGE_SIZE_MISMATCH: expected 4 bytes, found 3"));
    assert(!nk_lite_stop_sentence("LITE_NEW_3DS_REQUIRED_SOON"));
    assert(!nk_lite_stop_sentence("UNKNOWN_CODE") && !nk_lite_stop_sentence(NULL));
    NkLiteNamedLine t = {0};
    const char *log = "LITE_MEMORY commit_limit=1\nordinary text\nUNREGISTERED_NID: sceFoo";
    nk_lite_track_named(&t, log, strlen(log));
    assert(strcmp(t.named, "LITE_MEMORY commit_limit=1") == 0);  /* the last line is not complete */
    nk_lite_track_named(&t, " 0x1234\r\n", 9);
    assert(strcmp(t.named, "UNREGISTERED_NID: sceFoo 0x1234 ") == 0);
    const char *plain = "lower_case: no\nABC: too short\nNOUNDERSCORE: no\n";
    nk_lite_track_named(&t, plain, strlen(plain));
    assert(strcmp(t.named, "UNREGISTERED_NID: sceFoo 0x1234 ") == 0);
    char long_line[400];
    memset(long_line, 'x', sizeof long_line);
    memcpy(long_line, "LITE_LONG_STOP: ", 16);
    long_line[sizeof long_line - 1] = '\n';
    nk_lite_track_named(&t, long_line, sizeof long_line);
    assert(strncmp(t.named, "LITE_LONG_STOP: xxx", 19) == 0 && strlen(t.named) == sizeof t.line - 1u);
    nk_lite_track_named(&t, "LITE_X_Y\n", 9);
    assert(strcmp(t.named, "LITE_X_Y") == 0);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as scratch:
            src = Path(scratch) / "stops.c"
            exe = Path(scratch) / ("stops.exe" if os.name == "nt" else "stops")
            src.write_text(harness, encoding="utf-8")
            subprocess.run(
                [CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I",
                 str(ROOT / "src/platform/n3ds"), str(src), "-o", str(exe)], check=True,
            )
            subprocess.run([str(exe)], check=True)

    def test_preemption_timer_runs_above_the_scheduler(self) -> None:
        # Threads of equal priority on one core of the 3DS never interrupt each other, and there a
        # smaller number is the stronger priority. The function as written, over a libctru stand-in.
        assert CC is not None
        code = (ROOT / "src/rt/sched.c").read_text(encoding="utf-8")
        start = code.index("static int32_t s_sched_thread_priority;")
        timer = code[start:code.index("\n}\n", start) + 3]
        body = code[code.index("static int NK_THREAD_CALL sched_preempt_timer_main("):]
        self.assertIn("sched_preempt_timer_above_scheduler();", body[:body.index("while (!s_preempt_timer_quit)")])
        # The scheduler's priority must be read after it was raised: before that it is the program's
        # own, and the timer would end up weaker than the scheduler. The start's lines as written.
        begin = code.index("#if NK_HOST_THREADS\n", code.index("void sched_preempt_timer_start(void) {"))
        begin = code.index("\n", begin) + 1
        read = code[begin:code.index("    s_preempt_timer_mutex = nk_mutex_create();", begin)]
        harness = r"""
#define __3DS__ 1
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
typedef int32_t s32;
typedef int32_t Result;
typedef uint32_t Handle;
#define CUR_THREAD_HANDLE 0xFFFF8000u
#define R_FAILED(r) ((r) < 0)
static s32 asked;
static Handle asked_for;
static Result svcSetThreadPriority(Handle thread, s32 priority) { asked_for = thread; asked = priority; return 0; }
static s32 scheduler_priority = 0x30;   /* as the program starts */
static int s_host_long_sleep;
static int sched_host_thread_raise(const char *which) { (void)which; scheduler_priority = 0x19; return 1; }
static void sched_mmcss_join(void) {}   /* Windows only (#4275) */
static Result svcGetThreadPriority(s32 *out, Handle thread) { (void)thread; *out = scheduler_priority; return 0; }
""" + timer + "static void scheduler_starts(void) {\n" + read + r"""}
int main(void) {
    scheduler_starts();
    sched_preempt_timer_above_scheduler();
    assert(asked_for == CUR_THREAD_HANDLE && asked == 0x18);
    assert(s_host_long_sleep == 1);   /* the raise's answer is kept */
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as scratch:
            src = Path(scratch) / "timer.c"
            exe = Path(scratch) / ("timer.exe" if os.name == "nt" else "timer")
            src.write_text(harness, encoding="utf-8")
            subprocess.run([CC, "-std=c11", "-Wall", "-Wextra", "-Werror", str(src), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)

    def test_every_failing_exit_reaches_the_stop_screen(self) -> None:
        code = (ROOT / "src/platform/n3ds/lite_main.c").read_text(encoding="utf-8")

        def body(signature: str) -> str:
            start = code.index(signature)
            return code[start:code.index("\n}\n", start) + 3]

        self.assertIn("lite_show_stop(reason);", body("static int fail_start("))
        self.assertIn("lite_show_exit(result);", body("_Noreturn void __wrap_exit("))
        self.assertIn("lite_show_exit(result);", body("_Noreturn void __wrap__Exit("))
        main = body("int main(void)")
        self.assertIn('lite_show_stop("LITE_SD_LOG_UNAVAILABLE");', main)
        self.assertIn('fail_start("LITE_NEW_3DS_REQUIRED")', main)
        self.assertIn("lite_show_exit(result);", main)
        screen = body("static void lite_show_stop(")
        self.assertIn("consoleInit(GFX_BOTTOM, NULL);", screen)
        self.assertIn("KEY_START", screen)
        self.assertIn("aptMainLoop()", screen)
        # The title log device records the last named line for codes the screen does not know.
        self.assertIn("nk_lite_track_named(&named_line, bytes, size);", body("static ssize_t lite_log_write("))

    def test_immediate_exit_stops_host_threads_before_releasing_memory(self) -> None:
        code = (ROOT / "src/platform/n3ds/lite_main.c").read_text(encoding="utf-8")
        start = code.index("_Noreturn void __wrap__Exit(")
        body = code[start:code.index("\n}\n", start)]
        body = re.sub(r"/\*.*?\*/|//[^\n]*", " ", body, flags=re.S)   # a call in a comment is no call
        # _Exit skips atexit. A disc read must also end before finish_log unmounts RomFS.
        self.assertLess(body.index("finish_log();"), body.index("__real__Exit(result);"))
        for call in ("sched_preempt_timer_stop();", "sched_host_work_stop();", "sr_audio_cleanup();"):
            with self.subTest(call=call):
                self.assertIn(call, body)
                self.assertLess(body.index(call), body.index("finish_log();"))

    def test_stop_screen_shows_the_code_and_waits_for_start(self) -> None:
        # lite_show_stop and lite_show_exit as written, over libctru stand-ins that record
        # what reaches the bottom screen and press START on the third frame.
        assert CC is not None
        code = (ROOT / "src/platform/n3ds/lite_main.c").read_text(encoding="utf-8")

        def body(signature: str) -> str:
            start = code.index(signature)
            return code[start:code.index("\n}\n", start) + 3]

        support = r"""
#define SR_LITE_TITLE_DISC_ID "TEST01234"
#include "lite_log.h"
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#define LITE_SD_LOG "sdmc:/3ds/nakagawa-lite/TEST01234/log.txt"
#define GFX_BOTTOM 1
#define KEY_START 8u
typedef int LightLock;
static LightLock card_log_lock;
static void LightLock_Lock(LightLock *lock) { assert((*lock)++ == 0); }
static void LightLock_Unlock(LightLock *lock) { assert(--(*lock) == 0); }
static NkLiteNamedLine named_line;
static NkLiteExit outcome;
static int stop_shown, gfx_active, gfx_inits, gfx_exits, frames, bottom_console;
static char screen[1024];
int nk_lite_gfx_active(void) { return gfx_active; }
static void gfxInitDefault(void) { gfx_inits++; }
static void gfxExit(void) { gfx_exits++; }
static void consoleInit(int screen_id, void *console) { assert(!console); bottom_console = screen_id == GFX_BOTTOM; }
static int aptMainLoop(void) { return 1; }
static void hidScanInput(void) { frames++; }
static unsigned hidKeysDown(void) { return frames == 3 ? KEY_START : 0u; }
static void gfxFlushBuffers(void) {}
static void gfxScreenSwapBuffers(int screen_id, bool stereo) { assert(screen_id == GFX_BOTTOM && !stereo); }
static void gspWaitForVBlank(void) {}
#define printf screen_printf
static int screen_printf(const char *format, ...) {
    va_list args;
    va_start(args, format);
    size_t used = strlen(screen);
    int n = vsnprintf(screen + used, sizeof screen - used, format, args);
    va_end(args);
    return n;
}
"""
        exercise = r"""
#undef printf
static void reset(void) {
    stop_shown = gfx_inits = gfx_exits = frames = bottom_console = 0;
    screen[0] = 0;
    memset(&outcome, 0, sizeof outcome);
}

int main(void) {
    /* A known code: its sentence and the log path, on the bottom screen, until START. */
    reset();
    lite_show_stop("LITE_NEW_3DS_REQUIRED");
    assert(bottom_console && frames == 3 && gfx_inits == 1 && gfx_exits == 1);
    assert(strstr(screen, "LITE_NEW_3DS_REQUIRED") && strstr(screen, "New Nintendo 3DS"));
    assert(strstr(screen, LITE_SD_LOG) && strstr(screen, "Press START to exit."));
    /* Shown once: a second stop in the same run adds nothing. */
    lite_show_stop("LITE_SD_LOG_UNAVAILABLE");
    assert(!strstr(screen, "LITE_SD_LOG_UNAVAILABLE") && frames == 3);
    /* A code the screen does not know shows the runtime's last named line. */
    reset();
    const char *log = "LITE_MEMORY ok=1\nUNREGISTERED_NID: sceFoo 0x1234\n";
    nk_lite_track_named(&named_line, log, strlen(log));
    lite_show_stop("LITE_RUNTIME_STOPPED");
    assert(strstr(screen, "UNREGISTERED_NID: sceFoo 0x1234") && !strstr(screen, "LITE_RUNTIME_STOPPED"));
    /* While the presenter owns gfx, the screen borrows it and leaves it running. */
    reset();
    gfx_active = 1;
    lite_show_stop("LITE_ROMFS_UNAVAILABLE");
    assert(gfx_inits == 0 && gfx_exits == 0 && strstr(screen, "LITE_ROMFS_UNAVAILABLE"));
    gfx_active = 0;
    /* #6288, New 3DS report. A normal end must not repeat a named line from the log. */
    const char *ends[] = { "driver_returned", "sceKernelExitGame", "runtime_immediate_exit" };
    for (unsigned i = 0; i < sizeof ends / sizeof ends[0]; ++i) {
        reset();
        nk_lite_remember_exit(&outcome, ends[i], 0);
        lite_show_exit(0);
        assert(bottom_console && frames == 3 && strstr(screen, "The program finished."));
        assert(strstr(screen, "Press START to exit.") && !strstr(screen, "stopped"));
        assert(!strstr(screen, "UNREGISTERED_NID"));
    }
    const char *quit[] = { "LITE_APT_EXIT", "LITE_START_SELECT_EXIT" };
    for (unsigned i = 0; i < sizeof quit / sizeof quit[0]; ++i) {
        reset();
        nk_lite_remember_exit(&outcome, quit[i], 0);
        nk_lite_remember_exit(&outcome, "sceKernelExitGame", 0);
        lite_show_exit(0);
        assert(!stop_shown && !screen[0] && !frames);
    }
    /* Either a failing status or a remembered failure stops on the screen. */
    reset();
    lite_show_exit(1);
    assert(stop_shown && strstr(screen, "stopped"));
    reset();
    nk_lite_remember_exit(&outcome, "LITE_METADATA_UNREADABLE", 1);
    lite_show_exit(0);
    assert(stop_shown && strstr(screen, "LITE_METADATA_UNREADABLE"));
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as scratch:
            source = Path(scratch) / "stop_screen.c"
            exe = Path(scratch) / ("stop_screen.exe" if os.name == "nt" else "stop_screen")
            source.write_text(support + body("static void lite_show_stop(") +
                              body("static void lite_show_exit(") + exercise, encoding="utf-8")
            build = subprocess.run(
                [CC, "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", "-I",
                 str(ROOT / "src/platform/n3ds"), str(source), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(build.returncode, 0, build.stderr[-4000:])
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("LITE_STOP_SHOWN code=UNREGISTERED_NID: sceFoo 0x1234", run.stderr)

    def test_bottom_screen_names_the_build_its_controls_and_how_to_quit(self) -> None:
        # gui_init and the panel as written, over libctru stand-ins that record the bottom
        # screen. The button rows are compared with the mapping the pad really uses.
        assert CC is not None
        code = (ROOT / "src/platform/n3ds/lite_present.c").read_text(encoding="utf-8")

        def body(signature: str) -> str:
            start = code.index(signature)
            return code[start:code.index("\n}\n", start) + 3]

        names = code[code.index("#ifdef SR_LITE_TITLE_DISC_ID\n#define LITE_PANEL_TITLE"):]
        names = names[:names.index("#endif\n") + len("#endif\n")]
        support = r"""
#include "lite_frame.h"
#include <assert.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#define GFX_BOTTOM 1
#define GSP_BGR8_OES 1
#define GSP_RGB565_OES 2
#define GSPGPU_EVENT_VBlank0 0
#define LITE_FAILURE 1
#define R_FAILED(x) ((x) < 0)
static int s_ready, s_quit, s_hid, s_gfx, s_display_hook, s_display_hooked;
static NkLitePad s_pad;
static int consoles, flushes, bottom_swaps, top_ok = 1, shutdowns;
static uint8_t top[4];
static char screen[2048];
static int hidInit(void) { return 0; }
static void lite_quit(const char *reason, int mode) { (void)reason; s_quit = mode; }
static void gfxInit(int a, int b, bool vram) { assert(a == GSP_BGR8_OES && b == GSP_RGB565_OES && !vram); }
static int lite_top_buffer(uint8_t **buffer) { *buffer = top; return top_ok; }
static void nk_lite_vblank(void *arg) { (void)arg; }
static void gspSetEventCallback(int event, void (*fn)(void *), void *ctx, bool once) {
    (void)event; (void)fn; (void)ctx; (void)once;
}
static void lite_apt_hook(int event, void *arg) { (void)event; (void)arg; }
static void aptHook(int *hook, void (*fn)(int, void *), void *arg) { (void)hook; (void)fn; (void)arg; }
static void gui_shutdown(void) { shutdowns++; }
static void consoleInit(int id, void *console) { assert(id == GFX_BOTTOM && !console && s_gfx); consoles++; }
static void gfxFlushBuffers(void) { assert(screen[0]); flushes++; }
static void gfxScreenSwapBuffers(int id, bool stereo) {
    assert(id == GFX_BOTTOM && !stereo && flushes == 1);
    bottom_swaps++;
}
static int screen_printf(const char *format, ...) {
    va_list args;
    va_start(args, format);
    size_t used = strlen(screen);
    int n = vsnprintf(screen + used, sizeof screen - used, format, args);
    va_end(args);
    return n;
}
#define printf screen_printf
"""
        exercise = r"""
#undef printf
static void row(char key, uint32_t raw, uint32_t psp, const char *name) {
    char line[48];
    assert(nk_lite_buttons(raw) == psp);
    snprintf(line, sizeof line, "\n%-16c%s\n", key, name);
    assert(strstr(screen, line));
}

int main(void) {
    gui_init("caption");
    assert(s_ready && consoles == 1 && flushes == 1 && bottom_swaps == 1);
    assert(strstr(screen, "Nakagawa Lite (Experimental)\n" EXPECTED_TITLE "\n"));
    row('A', 1u << 0, NK_PSP_BTN_CIRCLE_BIT, "Circle");
    row('B', 1u << 1, NK_PSP_BTN_CROSS_BIT, "Cross");
    row('X', 1u << 10, NK_PSP_BTN_TRIANGLE_BIT, "Triangle");
    row('Y', 1u << 11, NK_PSP_BTN_SQUARE_BIT, "Square");
    assert(strstr(screen, "To quit, press START + SELECT together."));
    assert(strstr(screen, "Sound is off in this build."));
    /* libctru's console is 40 columns by 30 rows; a longer line would wrap. */
    size_t rows = 0;
    for (const char *line = screen; *line; ++rows) {
        const char *end = strchr(line, '\n');
        assert(end && end - line <= 40);
        line = end + 1;
    }
    assert(rows < 30);
    /* A second call while running draws nothing more, and a refused start shows no panel. */
    gui_init("caption");
    assert(consoles == 1);
    s_ready = s_gfx = top_ok = 0;
    gui_init("caption");
    assert(s_quit && shutdowns == 1 && consoles == 1);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as scratch:
            source = Path(scratch) / "panel.c"
            exe = Path(scratch) / ("panel.exe" if os.name == "nt" else "panel")
            source.write_text(support + names + body("static void lite_show_panel(void)") +
                              body("void gui_init(") + exercise, encoding="utf-8")
            for flags, title in (([], "GU Cube (PSPSDK sample)"),
                                 (['-DSR_LITE_TITLE_DISC_ID="TEST01234"'], "TEST01234")):
                with self.subTest(title=title):
                    build = subprocess.run(
                        [CC, "-std=c11", "-Wall", "-Wextra", "-Werror", *flags,
                         f'-DEXPECTED_TITLE="{title}"', "-I", str(ROOT / "src/platform/n3ds"),
                         str(source), "-o", str(exe)], capture_output=True, text=True)
                    self.assertEqual(build.returncode, 0, build.stderr[-4000:])
                    run = subprocess.run([str(exe)], capture_output=True, text=True)
                    self.assertEqual(run.returncode, 0, run.stdout + run.stderr)

    def test_only_completed_frame_intervals_are_averaged(self) -> None:
        assert CC is not None
        harness = """\
#include "lite_log.h"
#include <string.h>

int main(void) {
    NkLiteExit exit_state = {0};
    nk_lite_remember_exit(&exit_state, "LITE_START_SELECT_EXIT", 0);
    nk_lite_remember_exit(&exit_state, "sceKernelExitGame", 0);
    if (strcmp(exit_state.reason, "LITE_START_SELECT_EXIT") || nk_lite_status(&exit_state, 0)) return 1;
    nk_lite_remember_exit(&exit_state, "unregistered_nid", 1);
    nk_lite_remember_exit(&exit_state, "driver_refusal", 1);
    if (strcmp(exit_state.reason, "unregistered_nid") || !nk_lite_status(&exit_state, 0) ||
        nk_lite_status(&exit_state, 7) != 7) return 2;
    NkLiteFrameLog stats = {0};
    NkLiteFrameTotals totals = {0};
    uint64_t ticks = 40;
    uint32_t blanks = UINT32_MAX - 1u, suspend = 0;
    nk_lite_ge_enter(&stats, stdout, 0x08800004u, 0);
    nk_lite_ge_return(&stats, stdout, 1000, 0x08800008u, 2);
    for (unsigned frame = 1; frame <= 123; ++frame) {
        ticks += frame == 2 ? 30 : 10;
        blanks += frame < 6 ? frame - 1 : 2;
        suspend += frame == 6;
        totals.present_wait_ticks += 1;
        const NkLiteQueuedFrame queued = {3, stats.ge_calls_returned, stats.ge_total_ticks, totals};
        /* The next list can run before GSP confirms the previous swap. */
        if (frame < 123) {
            nk_lite_ge_enter(&stats, stdout, 0x08800000u + 4u * (frame + 1), 1);
            nk_lite_ge_return(&stats, stdout, 1000, 0x08800008u, 2);
        }
        nk_lite_log_present(&stats, stdout, 1000, ticks, blanks, suspend, &queued);
    }
    nk_lite_ge_enter(&stats, stdout, 0x08801000u, 0);
    nk_lite_ge_return(&stats, stdout, 1000, 0x08801004u, 5);
    nk_lite_ge_enter(&stats, stdout, 0x08801004u, 1);
    nk_lite_log_tail(&stats, stdout, 1000);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as scratch:
            src = Path(scratch) / "timing.c"
            exe = Path(scratch) / ("timing.exe" if os.name == "nt" else "timing")
            src.write_text(harness, encoding="utf-8")
            subprocess.run(
                [CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I",
                 str(ROOT / "src/platform/n3ds"), str(src), "-o", str(exe)], check=True,
            )
            lines = subprocess.check_output([str(exe)], text=True).splitlines()
        self.assertEqual(lines, [
            "LITE_GE_FIRST_ENTER addr=0x08800004 resume=0",
            "LITE_GE_FIRST_RETURN next=0x08800008 ge_ms=2.000",
            "LITE_FIRST_PRESENT frames=1 ge_calls=1 ge_ms=2.000 present_ms=3.000",
            "LITE_FRAME frames=60 window_frames=60 intervals=59 avg_ms=10.339 worst_ms=30.000"
            " ge_avg_ms=2.000 present_avg_ms=2.000 wait_avg_ms=1.000 guest_aot_ms=NOT_MEASURED"
            " vb0=0 vb1=1 vb2=55 vb3=1 vb_more=1 vb_suspend=1",
            "LITE_FRAME frames=120 window_frames=60 intervals=60 avg_ms=10.000 worst_ms=10.000"
            " ge_avg_ms=2.000 present_avg_ms=2.000 wait_avg_ms=1.000 guest_aot_ms=NOT_MEASURED"
            " vb0=0 vb1=0 vb2=60 vb3=0 vb_more=0 vb_suspend=0",
            "LITE_FRAME frames=123 window_frames=3 intervals=3 avg_ms=10.000 worst_ms=10.000"
            " ge_avg_ms=2.000 present_avg_ms=2.000 wait_avg_ms=1.000 guest_aot_ms=NOT_MEASURED"
            " vb0=0 vb1=0 vb2=3 vb3=0 vb_more=0 vb_suspend=0",
            "LITE_GE_SUMMARY calls_entered=125 calls_returned=124 first_addr=0x08800004 last_addr=0x08801004"
            " calls_returned_after_last_present=1 ge_ms_after_last_present=5.000",
        ])
