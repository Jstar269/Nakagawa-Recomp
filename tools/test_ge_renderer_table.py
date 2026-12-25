# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""The opt-in renderer table maps each operation to its own Vulkan function (#3493, R0).

``src/rt/gpu_sdl3vk/ge_renderer_vk.c`` fills ``GeRendererOps`` with the existing ``gegpu_*``
functions and ``ge_get_gpu_hooks``. Two members of the same type can be swapped without a
compiler diagnostic (``note_guest_flip`` and ``replay_stats_reset`` are both ``void (*)(void)``),
and the HLE selftest links its own fixture table in place of the adapter, so only a test that
links the real adapter can see such a swap.

The harness below links the adapter against stand-ins with the exact prototypes of
``ge_gpu.h`` and ``ge_shared.h``. It needs no Vulkan library or device. For each of the 20
members it checks that the member is the expected function and that a call through the
member reaches that function with its arguments and returns its result.

The Make switch is checked too: ``GE_RENDERER_SEAM=1`` adds the adapter and
``-DSR_GE_RENDERER_SEAM`` to the runtime, and the default build carries neither.
"""

from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import hle_sources  # noqa: E402


ROOT = Path(__file__).resolve().parent.parent
ADAPTER_C = ROOT / "src" / "rt" / "gpu_sdl3vk" / "ge_renderer_vk.c"
RENDERER_H = ROOT / "src" / "rt" / "ge_renderer.h"
HLE_SELFTEST_C = ROOT / "tests" / "native" / "hle_thread_selftest.c"
CC = shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")
MAKE = shutil.which("mingw32-make") or shutil.which("make")
ADAPTER_MAKE_PATH = "src/rt/gpu_sdl3vk/ge_renderer_vk.c"
SEAM_DEFINE = "-DSR_GE_RENDERER_SEAM"

# The members of GeRendererOps, in declaration order, each with the function it forwards to.
EXPECTED_MEMBERS = (
    ("init", "gegpu_init"),
    ("shutdown", "gegpu_shutdown"),
    ("hooks", "ge_get_gpu_hooks"),
    ("flush", "gegpu_flush"),
    ("present", "gegpu_present"),
    ("sync_guest_fb", "gegpu_sync_guest_fb"),
    ("note_guest_flip", "gegpu_note_guest_flip"),
    ("fallback_counts", "gegpu_fallback_counts"),
    ("capture_materialize", "gegpu_capture_materialize"),
    ("replay_reset", "gegpu_replay_reset"),
    ("replay_stats_reset", "gegpu_replay_stats_reset"),
    ("replay_stats_get", "gegpu_replay_stats_get"),
    ("cpu_profile_stats_get", "gegpu_cpu_profile_stats_get"),
    ("render_scale_row", "gegpu_render_scale_row"),
    ("set_render_scale", "gegpu_set_render_scale"),
    ("texdump_start", "gegpu_texdump_start"),
    ("texdump_unavailable", "gegpu_texdump_unavailable"),
    ("texdump_stop", "gegpu_texdump_stop"),
    ("texdump_row", "gegpu_texdump_row"),
    ("texdump_status", "gegpu_texdump_status"),
)

# Each stand-in records its own name and the arguments it was given, and returns a value no
# other stand-in returns, so a call routed to the wrong function is seen by name.
HARNESS = r'''
#include "ge_renderer.h"
#include "ge_shared.h"
#include "gpu_sdl3vk/ge_gpu.h"
#include <stdio.h>
#include <string.h>

static const char *s_called;
static const void *s_arg_ptr;
static unsigned s_arg_u[3];
static int s_fails;

#define CALLED(name) (s_called = (name))

int gegpu_init(void) { CALLED("gegpu_init"); return 101; }
void gegpu_shutdown(void) { CALLED("gegpu_shutdown"); }
static const GeGpuHooks k_hooks;
const GeGpuHooks *ge_get_gpu_hooks(void) { CALLED("ge_get_gpu_hooks"); return &k_hooks; }
void gegpu_flush(const char *reason) { CALLED("gegpu_flush"); s_arg_ptr = reason; }
int gegpu_present(unsigned int fbaddr, int fmt, unsigned int stride) {
    CALLED("gegpu_present");
    s_arg_u[0] = fbaddr; s_arg_u[1] = (unsigned)fmt; s_arg_u[2] = stride;
    return 102;
}
int gegpu_sync_guest_fb(const GeGpuFbDescriptor *desc) {
    CALLED("gegpu_sync_guest_fb"); s_arg_ptr = desc; return 103;
}
void gegpu_note_guest_flip(void) { CALLED("gegpu_note_guest_flip"); }
void gegpu_fallback_counts(GeGpuFallbackCounts *out) { CALLED("gegpu_fallback_counts"); s_arg_ptr = out; }
int gegpu_capture_materialize(void) { CALLED("gegpu_capture_materialize"); return 104; }
int gegpu_replay_reset(void) { CALLED("gegpu_replay_reset"); return 105; }
void gegpu_replay_stats_reset(void) { CALLED("gegpu_replay_stats_reset"); }
void gegpu_replay_stats_get(GeGpuReplayStats *out) { CALLED("gegpu_replay_stats_get"); s_arg_ptr = out; }
void gegpu_cpu_profile_stats_get(GeGpuCpuProfileStats *out) {
    CALLED("gegpu_cpu_profile_stats_get"); s_arg_ptr = out;
}
int gegpu_render_scale_row(void) { CALLED("gegpu_render_scale_row"); return 110; }
int gegpu_set_render_scale(int scale, char *err, size_t err_cap) {
    CALLED("gegpu_set_render_scale"); s_arg_ptr = err; s_arg_u[0] = (unsigned)scale; s_arg_u[1] = (unsigned)err_cap;
    return 111;
}
int gegpu_texdump_start(const char *dir, char *err, size_t err_cap) {
    CALLED("gegpu_texdump_start"); s_arg_ptr = dir; s_arg_u[0] = (unsigned)err_cap;
    if (err && err_cap) err[0] = '\0';
    return 106;
}
static const char k_unavailable[] = "texdump stand-in";
const char *gegpu_texdump_unavailable(void) { CALLED("gegpu_texdump_unavailable"); return k_unavailable; }
void gegpu_texdump_stop(void) { CALLED("gegpu_texdump_stop"); }
int gegpu_texdump_row(void) { CALLED("gegpu_texdump_row"); return 107; }
void gegpu_texdump_status(unsigned long long *saved, unsigned long long *changing, const char **stopped) {
    CALLED("gegpu_texdump_status"); s_arg_ptr = saved;
    if (saved) *saved = 108;
    if (changing) *changing = 109;
    if (stopped) *stopped = k_unavailable;
}

static void expect(int ok, const char *member, const char *what) {
    if (!ok) { printf("FAIL %s: %s\n", member, what); s_fails++; }
}

static void expect_reached(const char *fn, const char *member) {
    if (!s_called || strcmp(s_called, fn) != 0) {
        printf("FAIL %s: call did not reach %s (reached %s)\n", member, fn, s_called ? s_called : "nothing");
        s_fails++;
    }
}

#define SAME(member, fn) do { \
    expect(ops->member == (fn), #member, "is not " #fn); \
    printf("MEMBER %s %s\n", #member, #fn); \
} while (0)
#define REACHED(member, fn) expect_reached(#fn, #member)

int main(void) {
    const GeRendererOps *ops = ge_renderer_get();
    if (!ops) { puts("FAIL ge_renderer_get returned NULL"); return 1; }
    if (ge_renderer_get() != ops) { puts("FAIL ge_renderer_get is not one table"); return 1; }

    SAME(init, gegpu_init);
    SAME(shutdown, gegpu_shutdown);
    SAME(hooks, ge_get_gpu_hooks);
    SAME(flush, gegpu_flush);
    SAME(present, gegpu_present);
    SAME(sync_guest_fb, gegpu_sync_guest_fb);
    SAME(note_guest_flip, gegpu_note_guest_flip);
    SAME(fallback_counts, gegpu_fallback_counts);
    SAME(capture_materialize, gegpu_capture_materialize);
    SAME(replay_reset, gegpu_replay_reset);
    SAME(replay_stats_reset, gegpu_replay_stats_reset);
    SAME(replay_stats_get, gegpu_replay_stats_get);
    SAME(cpu_profile_stats_get, gegpu_cpu_profile_stats_get);
    SAME(render_scale_row, gegpu_render_scale_row);
    SAME(set_render_scale, gegpu_set_render_scale);
    SAME(texdump_start, gegpu_texdump_start);
    SAME(texdump_unavailable, gegpu_texdump_unavailable);
    SAME(texdump_stop, gegpu_texdump_stop);
    SAME(texdump_row, gegpu_texdump_row);
    SAME(texdump_status, gegpu_texdump_status);

    /* A call through each member reaches its function, with its arguments and its result. */
    s_called = NULL; expect(ops->init && ops->init() == 101, "init", "result"); REACHED(init, gegpu_init);
    s_called = NULL; if (ops->shutdown) ops->shutdown(); REACHED(shutdown, gegpu_shutdown);
    s_called = NULL; expect(ops->hooks && ops->hooks() == &k_hooks, "hooks", "result"); REACHED(hooks, ge_get_gpu_hooks);
    static const char reason[] = "listend";
    s_called = NULL; s_arg_ptr = NULL; if (ops->flush) ops->flush(reason);
    REACHED(flush, gegpu_flush); expect(s_arg_ptr == reason, "flush", "reason");
    s_called = NULL; memset(s_arg_u, 0, sizeof s_arg_u);
    expect(ops->present && ops->present(0x04000000u, 3, 512u) == 102, "present", "result");
    REACHED(present, gegpu_present);
    expect(s_arg_u[0] == 0x04000000u && s_arg_u[1] == 3u && s_arg_u[2] == 512u, "present", "arguments");
    GeGpuFbDescriptor d = { 0x04000000u, 3u, 512u, 480u, 272u };
    s_called = NULL; s_arg_ptr = NULL;
    expect(ops->sync_guest_fb && ops->sync_guest_fb(&d) == 103, "sync_guest_fb", "result");
    REACHED(sync_guest_fb, gegpu_sync_guest_fb); expect(s_arg_ptr == &d, "sync_guest_fb", "descriptor");
    s_called = NULL; if (ops->note_guest_flip) ops->note_guest_flip(); REACHED(note_guest_flip, gegpu_note_guest_flip);
    GeGpuFallbackCounts counts;
    s_called = NULL; s_arg_ptr = NULL; if (ops->fallback_counts) ops->fallback_counts(&counts);
    REACHED(fallback_counts, gegpu_fallback_counts); expect(s_arg_ptr == &counts, "fallback_counts", "output");
    s_called = NULL; expect(ops->capture_materialize && ops->capture_materialize() == 104, "capture_materialize", "result");
    REACHED(capture_materialize, gegpu_capture_materialize);
    s_called = NULL; expect(ops->replay_reset && ops->replay_reset() == 105, "replay_reset", "result");
    REACHED(replay_reset, gegpu_replay_reset);
    s_called = NULL; if (ops->replay_stats_reset) ops->replay_stats_reset();
    REACHED(replay_stats_reset, gegpu_replay_stats_reset);
    GeGpuReplayStats rs;
    s_called = NULL; s_arg_ptr = NULL; if (ops->replay_stats_get) ops->replay_stats_get(&rs);
    REACHED(replay_stats_get, gegpu_replay_stats_get); expect(s_arg_ptr == &rs, "replay_stats_get", "output");
    GeGpuCpuProfileStats ps;
    s_called = NULL; s_arg_ptr = NULL; if (ops->cpu_profile_stats_get) ops->cpu_profile_stats_get(&ps);
    REACHED(cpu_profile_stats_get, gegpu_cpu_profile_stats_get);
    expect(s_arg_ptr == &ps, "cpu_profile_stats_get", "output");
    char err[16];
    s_called = NULL; expect(ops->render_scale_row && ops->render_scale_row() == 110, "render_scale_row", "result");
    REACHED(render_scale_row, gegpu_render_scale_row);
    s_called = NULL; s_arg_ptr = NULL; memset(s_arg_u, 0, sizeof s_arg_u);
    expect(ops->set_render_scale && ops->set_render_scale(3, err, sizeof err) == 111, "set_render_scale", "result");
    REACHED(set_render_scale, gegpu_set_render_scale);
    expect(s_arg_ptr == err && s_arg_u[0] == 3u && s_arg_u[1] == sizeof err, "set_render_scale", "arguments");

    static const char dir[] = "texdump";
    s_called = NULL; s_arg_ptr = NULL; s_arg_u[0] = 0;
    expect(ops->texdump_start && ops->texdump_start(dir, err, sizeof err) == 106, "texdump_start", "result");
    REACHED(texdump_start, gegpu_texdump_start);
    expect(s_arg_ptr == dir && s_arg_u[0] == sizeof err, "texdump_start", "arguments");
    s_called = NULL;
    expect(ops->texdump_unavailable && ops->texdump_unavailable() == k_unavailable, "texdump_unavailable", "result");
    REACHED(texdump_unavailable, gegpu_texdump_unavailable);
    s_called = NULL; if (ops->texdump_stop) ops->texdump_stop(); REACHED(texdump_stop, gegpu_texdump_stop);
    s_called = NULL; expect(ops->texdump_row && ops->texdump_row() == 107, "texdump_row", "result");
    REACHED(texdump_row, gegpu_texdump_row);
    unsigned long long saved = 0, changing = 0; const char *stopped = NULL;
    s_called = NULL; if (ops->texdump_status) ops->texdump_status(&saved, &changing, &stopped);
    REACHED(texdump_status, gegpu_texdump_status);
    expect(saved == 108 && changing == 109 && stopped == k_unavailable, "texdump_status", "outputs");

    if (s_fails) { printf("renderer table: %d failure(s)\n", s_fails); return 1; }
    puts("renderer table: 20 members map to their Vulkan functions");
    return 0;
}
'''


def _make_database(make: str, *assignments: str) -> str:
    """GNU Make's final database for the root Makefile, read without building anything.

    Make remakes an included fragment it can make (the SDL3 discovery file under BUILD_ROOT)
    and then restarts, printing one database per pass, so only the last one is returned.
    BUILD_ROOT is a temporary folder, so nothing is written into the tree.
    """
    with tempfile.TemporaryDirectory(prefix="nk-renderer-table-make-") as tmp:
        proc = subprocess.run(
            [make, "-pq", f"BUILD_ROOT={Path(tmp).as_posix()}", *assignments,
             "nk-renderer-table-no-such-target"],
            cwd=ROOT, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300,
        )
    # -q exits 1 or 2 for a target that would need making; the database is printed either way.
    marker = "# Make data base, printed on"
    return proc.stdout[proc.stdout.rfind(marker):] if marker in proc.stdout else proc.stdout


def _variable_words(database: str, name: str) -> list[str]:
    """The words of every definition of ``name`` in a Make database (``NAME := ...``)."""
    words: list[str] = []
    for line in database.splitlines():
        for op in (" := ", " = "):
            if line.startswith(name + op):
                words.extend(line[len(name) + len(op):].split())
    return words


class RendererTableHarnessTests(unittest.TestCase):
    def test_header_declares_every_member_and_no_others(self) -> None:
        text = RENDERER_H.read_text(encoding="utf-8")
        body = text[text.index("typedef struct GeRendererOps {"):text.index("} GeRendererOps;")]
        found = [member for member, _ in EXPECTED_MEMBERS if f"(*{member})(" in body]
        self.assertEqual(found, [member for member, _ in EXPECTED_MEMBERS])
        self.assertEqual(body.count("(*"), len(EXPECTED_MEMBERS),
                         "GeRendererOps gained or lost a member: update EXPECTED_MEMBERS and the harness")

    def test_harness_names_every_member(self) -> None:
        for member, fn in EXPECTED_MEMBERS:
            self.assertIn(f"SAME({member}, {fn});", HARNESS)
            self.assertIn(f"REACHED({member}, {fn})", HARNESS)

    def test_hle_fixture_table_fills_every_member_the_display_hle_calls(self) -> None:
        # The HLE selftest links its own table in place of the adapter. A member the runtime
        # HLE calls through ge_renderer_get() but the fixture leaves NULL would crash the opt-in
        # selftest without a name, so this names it first.
        called = set(re.findall(r"ge_renderer_get\(\)->(\w+)", hle_sources.text()))
        self.assertTrue(called, "no runtime HLE source calls through ge_renderer_get() any more")
        text = HLE_SELFTEST_C.read_text(encoding="utf-8")
        start = text.index("const GeRendererOps *ge_renderer_get(void) {")
        fixture = text[start:text.index("return &renderer;", start)]
        filled = set(re.findall(r"\.(\w+)\s*=", fixture))
        self.assertEqual(sorted(called - filled), [],
                         "the HLE fixture's renderer table leaves these display members NULL")

    @unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
    def test_adapter_maps_each_member_to_its_vulkan_function(self) -> None:
        cc = CC
        assert cc is not None  # the skip condition guarantees a compiler
        with tempfile.TemporaryDirectory(prefix="nk-renderer-table-") as tmp:
            harness = Path(tmp) / "renderer_table_harness.c"
            harness.write_text(HARNESS, encoding="utf-8")
            exe = Path(tmp) / "renderer_table_harness.exe"
            cmd = [
                cc, "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror",
                f"-I{ROOT / 'src' / 'rt'}", "-o", str(exe), str(harness), str(ADAPTER_C),
            ]
            build = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
            self.assertEqual(build.returncode, 0, f"harness did not build:\n{build.stdout}{build.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, 0, f"renderer table check failed:\n{run.stdout}{run.stderr}")
            seen = [tuple(line.split()[1:3]) for line in run.stdout.splitlines() if line.startswith("MEMBER ")]
            self.assertEqual(seen, list(EXPECTED_MEMBERS))
            self.assertIn("renderer table: 20 members map to their Vulkan functions", run.stdout)


@unittest.skipUnless(MAKE, "TOOLCHAIN_MISSING: no make on PATH")
class RendererSeamMakeSwitchTests(unittest.TestCase):
    def test_default_build_has_no_adapter(self) -> None:
        make = MAKE
        assert make is not None  # the class skip condition guarantees make
        database = _make_database(make)
        self.assertIn("RT_SRCS", database, "Make printed no database")
        self.assertNotIn(ADAPTER_MAKE_PATH, _variable_words(database, "RT_SRCS"))
        self.assertNotIn(ADAPTER_MAKE_PATH, _variable_words(database, "GEGPU_SRCS"))
        self.assertNotIn(SEAM_DEFINE, _variable_words(database, "CFLAGS"))

    def test_opt_in_build_adds_one_adapter_and_the_define(self) -> None:
        make = MAKE
        assert make is not None  # the class skip condition guarantees make
        database = _make_database(make, "GE_RENDERER_SEAM=1")
        self.assertEqual(_variable_words(database, "RT_SRCS").count(ADAPTER_MAKE_PATH), 1)
        self.assertEqual(_variable_words(database, "GEGPU_SRCS").count(ADAPTER_MAKE_PATH), 1)
        self.assertIn(SEAM_DEFINE, _variable_words(database, "CFLAGS"))


if __name__ == "__main__":
    unittest.main()
