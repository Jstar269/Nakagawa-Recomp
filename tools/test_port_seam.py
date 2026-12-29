# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""A port's own code (#3400): NK_PORT_SOURCES in the Makefile, src/rt/nk_port.h and nk_port.c.

Everything here is synthetic: the "port" is a few lines of C written by the test, and no game or
guest program is built. The whole path, a port linked into a title and started, is
``make production-smoke NK_PORT_API=1 NK_PORT_SOURCES=<file>``.
"""

from __future__ import annotations

import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import hle_sources  # noqa: E402
from nk_core import package_cache  # noqa: E402

CC = shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")
MAKE = shutil.which("mingw32-make") or shutil.which("make")

PORT = '#include "nk_port.h"\nint nk_port_start(const NkPort *port) { (void)port; return 0; }\n'

#: The runtime's side of nk_port.c: guest memory, and calls that stay on this stack.
HARNESS = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "recomp.h"
#include "nk_port.h"
uint8_t *g_mem;
static unsigned s_moved;
void flash0_user_data_root(char *out, size_t size) {
    snprintf(out, size, "%s", getenv("SR_USER_DATA_ROOT"));
}
void sr_coro_call_on_thread_stack(void (*fn)(void *arg), void *arg) { s_moved++; fn(arg); }
int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "tool") == 0) return 0;   /* a run that starts no game */
    uint8_t *arena = (uint8_t *)calloc(1u, SR_GUEST_ARENA_SIZE);   /* laid out as sr_mem_init does */
    if (!arena) return 77;
    g_mem = arena + SR_RAM_BASE;
    if (argc > 1 && strcmp(argv[1], "direct") == 0) { nk_port_refuse_direct_run(); return 2; }
    const int started = nk_port_run_start();
    if (started != 0) return 40 + started;
#ifdef MENU_TEST
    extern void exercise(const char *mode);
    exercise(argc > 1 ? argv[1] : "");
#endif
    nk_port_event(NK_PORT_MODULE_LOADED, 0x08900000u, 0x4000u, "libexample.prx");
    nk_port_event(NK_PORT_MOVIE_CREATED, 0x08a00000u, 0u, NULL);
    for (int i = 2; i < argc; i++) nk_port_event(NK_PORT_CODE_BOUND, 0x08804000u, 0u, argv[i]);
    if (argc > 1) {
        char accents[80] = "xxxxx";   /* 30 characters of two bytes, so a cut at 63 bytes halves one */
        for (int i = 0; i < 30; i++) strcat(accents, "\xc3\xa9");
        nk_port_event(NK_PORT_CODE_BOUND, 0x08804000u, 0u, strcat(accents, ".prx"));
    }
    printf("moved %u, memory %u\n", s_moved, (unsigned)g_mem[16]);
    return 0;
}
"""

#: What the tests' ports do. Two listeners: the first one tries to change what it was given.
LISTENERS = r"""
#include <stdio.h>
#include <string.h>
#include "nk_port.h"
extern unsigned char *g_mem;
static const NkPort *s_kept;
static void first(const NkPortEvent *event, void *user) {
    NkPortEvent *mine = (NkPortEvent *)event;
    printf("first %s %u %08x %x %s\n", (const char *)user, (unsigned)event->kind, (unsigned)event->address,
           (unsigned)event->bytes, event->name);
    printf("late listen %d\n", s_kept->listen(first, 0));
    memset(mine, 0xff, sizeof *mine);
#ifdef WRITES
    g_mem[(long)(WRITES) - 0x08000000l] = 7;   /* a guest address */
#endif
}
static void second(const NkPortEvent *event, void *user) {
    (void)user;
    printf("second %u %u %s\n", (unsigned)event->kind, (unsigned)event->size, event->name);
}
int nk_port_start(const NkPort *port) {
    static NkPort kept;
    kept = *port;
    s_kept = &kept;
    printf("start api %u\n", (unsigned)port->api);
#ifdef REFUSES
    return 3;
#endif
#ifdef WRITES_AT_START
    g_mem[4] = 7;
#endif
#ifdef MANY
    int joined = 0;
    for (int i = 0; i < NK_PORT_LISTENERS_MAX + 1; i++) joined += port->listen(second, 0);
    printf("joined %d\n", joined);
    return 0;
#endif
    if (!port->listen(first, (void *)"a") || !port->listen(second, 0) || port->listen(0, 0)) return 1;
    return 0;
}
"""


# Host menu contract (#5999, docs/PORTING.md). No PSP behaviour is modelled.
MENU = r"""
#include "nk_port.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static NkPort kept;
static void change(unsigned page, unsigned row, int value) {
    printf("change %u %u %d\n", page, row, value);
#ifdef NK_PORT_MENU
    assert(!strcmp(kept.page(NULL), "PORT_MENU_CLOSED"));
    assert(!strcmp(nk_port_change(1, 0), "PORT_MENU_BUSY"));
#endif
#ifdef WRITES
    extern unsigned char *g_mem;
    g_mem[4] = 1;
#endif
}
static const NkPortPage sample = {
    .name = "sample", .id = 1, .title = "Pictures", .count = 5, .changed = change,
    .rows = {
        {.id=1, .kind=NK_PORT_TEXT, .label="This port"},
        {.id=2, .kind=NK_PORT_TOGGLE, .label="Stars"},
        {.id=3, .kind=NK_PORT_CHOICE, .label="Sky", .count=2, .choices={"Day", "Night"}},
        {.id=4, .kind=NK_PORT_NUMBER, .label="Clouds", .min=-2, .max=2, .step=2},
        {.id=5, .kind=NK_PORT_ACTION, .label="Go"}
    }
};
int nk_port_start(const NkPort *port) {
    NkPortPage p = sample;
    kept = *port;
    const char *why = port->page(&p);
    if (why) { puts(why); return 0; }
    printf("start %d %d %d\n", p.rows[1].value, p.rows[2].value, p.rows[3].value);
    memset(&p, 0, sizeof p);
#ifdef NK_PORT_MENU
    assert(!strcmp(nk_port_change(1, 0), "PORT_MENU_BUSY"));
#define BAD(field, reason) do { p = sample; p.id++; strcpy(p.title, "Other"); field; \
    assert(!strcmp(port->page(&p), "PORT_" #reason)); assert(nk_port_pages(NULL) == 1); } while (0)
    BAD(p.changed = NULL, PAGE_INVALID);
    BAD(strcpy(p.name, "../"), NAME_INVALID);
    BAD(strcpy(p.name, "other"), NAME_INVALID);
    BAD(p.id = 1, PAGE_DUPLICATE);
    BAD(p.title[0] = 0, TITLE_INVALID);
    BAD(p.text = NK_PORT_INK, LOW_CONTRAST);
    BAD(p.heading = (NkPortColour)-1, COLOUR_INVALID);
    BAD(p.count = NK_PORT_ROWS + 1, ROW_COUNT);
    BAD(p.rows[4].id = 0, ROW_INVALID);
    BAD(p.rows[4].kind = (NkPortKind)99, ROW_INVALID);
    BAD(p.rows[4].id = 1, ROW_DUPLICATE);
    BAD(memset(p.rows[4].label, 'x', NK_PORT_LABEL), LABEL_INVALID);
    BAD(p.rows[2].count = NK_PORT_CHOICES + 1, CHOICE_COUNT);
    BAD(p.rows[2].choices[1][0] = '\n', CHOICE_INVALID);
    BAD(strcpy(p.rows[2].choices[1], "Day"), CHOICE_DUPLICATE);
    BAD(p.rows[3].step = 0, RANGE_INVALID);
    BAD(p.rows[3].max = 1, RANGE_INVALID);
    BAD(p.rows[3].value = 1, DEFAULT_INVALID);
    BAD(p.rows[2].value = 2, DEFAULT_INVALID);
    BAD(p.rows[1].value = -1, DEFAULT_INVALID);
    BAD(p.rows[4].value = 1, DEFAULT_INVALID);
    for (unsigned i = 2; i <= NK_PORT_PAGES; ++i) {
        p = sample; p.id = i;
        snprintf(p.title, sizeof p.title, "Page %u", i);
        assert(!port->page(&p));
    }
    assert(!strcmp(port->page(&p), "PORT_PAGES_FULL"));
#endif
    return 0;
}
void exercise(const char *mode) {
    (void)mode;
#ifdef NK_PORT_MENU
    const NkPortPage *pages;
    if (!nk_port_pages(&pages)) return;
    assert(!strcmp(pages[0].rows[2].choices[1], "Night"));
    assert(!strcmp(nk_port_change(0, 0), "PORT_INPUT_INVALID"));
    assert(!strcmp(nk_port_change(~0u, 0), "PORT_INPUT_INVALID"));
    if (!strcmp(mode, "edit")) {
        for (unsigned i = 1; i < 5; ++i) assert(!nk_port_change(i, 0));
        assert(!nk_port_change(3, 1));
    }
    if (!strcmp(mode, "reset"))
        for (unsigned i = 1; i < 4; ++i) assert(!nk_port_change(i, -1));
#endif
}
"""


class PortFiles(unittest.TestCase):
    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory(prefix="nk-port-seam-")
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)

    def write(self, name: str, text: str) -> Path:
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
        return path


@unittest.skipUnless(MAKE, "TOOLCHAIN_MISSING: no make on PATH")
class PortMakeTests(PortFiles):
    def make(self, *assignments: str, goal: str = "compile", only_say: bool = True) -> tuple[int, str]:
        """`make compile` for a title, by default only what it would run."""
        environment = {key: value for key, value in os.environ.items() if not key.startswith("NK_PORT_")}
        done = subprocess.run(
            [str(MAKE), *(["-n"] if only_say else []), goal, "GAME_NAME=synthetic", "GAME_ELF=synthetic.elf",
             f"BUILD_ROOT={(self.root / 'build').as_posix()}", *assignments],
            cwd=ROOT, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300,
            env=environment)
        return done.returncode, done.stdout + done.stderr

    def test_a_port_that_does_not_fit_stops_the_build_by_name(self) -> None:
        """Before anything is compiled, so nobody waits for a game's build to hear it."""
        port = self.write("my_port.c", PORT).as_posix()
        twin = self.write("other/my_port.c", PORT).as_posix()
        capital = self.write("third/My_Port.c", PORT).as_posix()
        header = self.write("my_port.h", "").as_posix()
        version = package_version()
        for assignments, named in (
            ((f"NK_PORT_SOURCES={port}",), "NK_PORT_API_MISMATCH"),
            ((f"NK_PORT_SOURCES={port}", f"NK_PORT_API={version + 1}"), "NK_PORT_API_MISMATCH"),
            ((f"NK_PORT_API={version}",), "NK_PORT_SOURCES_MISSING"),
            ((f"NK_PORT_SOURCES={port}x.c", f"NK_PORT_API={version}"), "NK_PORT_SOURCE_NOT_FOUND"),
            ((f"NK_PORT_SOURCES={header}", f"NK_PORT_API={version}"), "NK_PORT_SOURCE_NOT_C"),
            ((f"NK_PORT_SOURCES={self.root.as_posix()}/none/*.c", f"NK_PORT_API={version}"), "NK_PORT_SOURCE_NOT_FOUND"),
            ((f"NK_PORT_SOURCES={self.root.as_posix()}/my_port*", f"NK_PORT_API={version}"), "NK_PORT_SOURCE_NOT_C"),
            ((f"NK_PORT_SOURCES={port} {twin}", f"NK_PORT_API={version}"), "NK_PORT_SOURCES_SAME_NAME"),
            ((f"NK_PORT_SOURCES={port} {capital}", f"NK_PORT_API={version}"), "NK_PORT_SOURCES_SAME_NAME"),
        ):
            with self.subTest(assignments=[item.split("=")[0] for item in assignments], named=named):
                status, said = self.make(*assignments)
                self.assertNotEqual(status, 0)
                self.assertIn(f"*** {named}: ", said)
                self.assertNotIn(" -c ", said)

    def test_menu_build(self) -> None:
        source = self.write("menu.c", PORT)
        for api in (1, 2):
            status, said = self.make(f"NK_PORT_SOURCES={source.as_posix()}", f"NK_PORT_API={api}")
            self.assertEqual(status, 0, said[-1000:])
            self.assertIn(f"-DNK_PORT_API={api} ", said)

    def test_the_version_is_one_number(self) -> None:
        makefile = (ROOT / "mk" / "runtime_sources.mk").read_text(encoding="utf-8")
        found = re.search(r"^NK_PORT_API_VERSION := (\d+)$", makefile, re.MULTILINE)
        assert found is not None
        self.assertEqual(int(found.group(1)), package_version())

    def test_only_a_build_that_names_sources_knows_a_port(self) -> None:
        """Without the variable no command of the build names one. With it each file is one object of
        its own beside the runtime's, and every runtime file learns that there is a port."""
        status, plain = self.make()
        self.assertEqual(status, 0, plain[-2000:])
        self.assertNotRegex(plain, r"NK_PORT|nk_port|port_")
        # Make writes the list the linker reads also when it only says what it would run.
        folder = self.root / "build" / "synthetic"
        self.assertNotIn("port", linked(folder))
        port = self.write("my_port.c", PORT).as_posix()
        status, ported = self.make(f"NK_PORT_SOURCES={port}", f"NK_PORT_API={package_version()}")
        self.assertEqual(status, 0, ported[-2000:])
        compiled = [line for line in ported.splitlines() if " -c " in line]
        for name in ("nk_port.o", "port_my_port.o"):
            self.assertEqual(sum(line.endswith(f"/{name}") for line in compiled), 1, name)
            self.assertIn(name, linked(folder), "and it is linked")
        network = next(line for line in compiled if line.endswith("/hle_network.o"))
        self.assertIn(f"-DNK_PORT_API={package_version()}", network)
        self.assertNotIn("NK_PORT_CHECK", ported)
        status, checked = self.make(f"NK_PORT_SOURCES={port}", f"NK_PORT_API={package_version()}", "NK_PORT_CHECK=1")
        self.assertEqual(status, 0, checked[-2000:])
        for name in ("nk_port.o", "port_my_port.o"):
            line = next(line for line in checked.splitlines() if line.endswith(f"/{name}"))
            self.assertIn("-DNK_PORT_CHECK", line)

    def test_a_pattern_stands_for_every_file_it_finds(self) -> None:
        """Failing before: only the first file was compiled, into an object named port_*.o."""
        self.write("port/start.c", PORT)
        self.write("port/zz_more.c", "int more;\n")
        status, said = self.make(f"NK_PORT_SOURCES={self.root.as_posix()}/port/*.c", f"NK_PORT_API={package_version()}")
        self.assertEqual(status, 0, said[-2000:])
        self.assertEqual(re.findall(r" -c \S+/port/(\w+)\.c -o \S+/port_(\w+)\.o", said),
                         [("start", "start"), ("zz_more", "zz_more")])
        names = linked(self.root / "build" / "synthetic").split()
        self.assertEqual([name for name in names if name.startswith("port_")], ["port_start.o", "port_zz_more.o"])

    @unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
    def test_the_object_is_always_the_code_that_was_asked_for(self) -> None:
        """Really compiled. A changed file is compiled again, and so is a file of the same name in
        another folder, although it is older than the object there. Unchanged files are not.

        Failing before: the other folder's file was "up to date" and the old port stayed."""
        first = self.write("a/start.c", 'const char *const port_text = "the first port";\n')
        other = self.write("b/start.c", 'const char *const port_text = "the other port";\n')
        os.utime(other, (1_700_000_000, 1_700_000_000))
        built = self.root / "build" / "synthetic" / "port_start.o"

        def compile_port(source: Path) -> int:
            status, said = self.make(f"NK_PORT_SOURCES={source.as_posix()}", f"NK_PORT_API={package_version()}",
                                     f"CC={Path(str(CC)).stem}", goal=built.as_posix(), only_say=False)
            self.assertEqual(status, 0, said[-2000:])
            return sum(line.endswith("/port_start.o") and " -c " in line for line in said.splitlines())

        self.assertEqual(compile_port(first), 1)
        self.assertIn(b"the first port", built.read_bytes())
        self.assertEqual(compile_port(first), 0, "nothing changed")
        self.assertEqual(compile_port(other), 1)
        self.assertIn(b"the other port", built.read_bytes())
        self.assertEqual(compile_port(first), 1)
        self.assertIn(b"the first port", built.read_bytes())
        first.write_text('const char *const port_text = "a changed port";\n', encoding="utf-8")
        later = built.stat().st_mtime + 5
        os.utime(first, (later, later))
        self.assertEqual(compile_port(first), 1)
        self.assertIn(b"a changed port", built.read_bytes())


def linked(folder: Path) -> str:
    """The names of the objects the title's link takes, without their folder."""
    return " ".join(Path(name).name for name in (folder / "link-objects.rsp").read_text(encoding="utf-8").split())


class PortEventTests(unittest.TestCase):
    def test_each_event_is_told_behind_its_work(self) -> None:
        """The runtime tells a listener what it did, so the call stands behind the work it names."""
        header = (ROOT / "src" / "rt" / "nk_port.h").read_text(encoding="utf-8")
        listed = header[header.index("typedef enum {"):header.index("} NkPortEventKind;")]
        kinds = re.findall(r"^    (NK_PORT_\w+)", listed, re.MULTILINE)
        self.assertEqual(len(kinds), 8)
        source = [text for _, text in hle_sources.sources()]
        source += [(ROOT / "src" / "rt" / f"{name}.c").read_text(encoding="utf-8")
                   for name in ("guest_interp", "mpeg")]
        places = {
            "NK_PORT_MODULE_LOADED": "sr_flight_prx_load(image, 0u",
            "NK_PORT_MODULE_UNLOADED": "unload_prx_image(mod->image_base);",
            "NK_PORT_CODE_BOUND": '"CODE_OVERLAY_BOUND: ',
            "NK_PORT_CODE_UNBOUND": "sr_module_code_unbind(code);",
            "NK_PORT_MOVIE_CREATED": "ctx->used = 1; ctx->handle = h;",
            "NK_PORT_MOVIE_DELETED": "mpeg_audio_close(",
            "NK_PORT_PLAYER_CREATED": "MEM_W32(A0, A0);",
            "NK_PORT_PLAYER_DELETED": "psmf_media_reset(p);",
        }
        self.assertEqual(sorted(places), sorted(kinds))
        for kind, work in places.items():
            with self.subTest(kind=kind):
                call = f"NK_PORT_EVENT({kind}, "
                found = [text[:at.start()] for text in source for at in re.finditer(re.escape(call), text)]
                self.assertEqual(len(found), 1)
                for before in found:
                    self.assertIn(work, before[-1100:], "it stands right behind the work")

    def test_every_movie_release_reports_deletion(self) -> None:
        mpeg = (ROOT / "src" / "rt" / "mpeg.c").read_text(encoding="utf-8")
        release = mpeg.split("static void mpeg_release(Mpeg *ctx, const char *reason) {", 1)[1].split("\n}", 1)[0]
        self.assertIn("NK_PORT_EVENT(NK_PORT_MOVIE_DELETED, ctx->guestAddr,", release)
        for name, call in (
            ("finish", 'if (s_mpeg[i].used) mpeg_release(&s_mpeg[i], "finish");'),
            ("delete", 'mpeg_release(ctx, "delete");'),
            ("create", 'mpeg_release(ctx, "re-create");'),
        ):
            body = mpeg.split(f"uint32_t mpeg_{name}(", 1)[1].split("\n}", 1)[0]
            self.assertIn(call, body)


def package_version() -> int:
    header = (ROOT / "src" / "rt" / "nk_port.h").read_text(encoding="utf-8")
    found = re.search(r"^#define NK_PORT_API_VERSION (\d+)$", header, re.MULTILINE)
    assert found is not None
    return int(found.group(1))


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class PortRuntimeTests(PortFiles):
    def build(self, *defines: str, port: str = LISTENERS, api: int | None = None) -> subprocess.CompletedProcess[str]:
        harness = self.write("harness.c", HARNESS)
        mine = self.write("mine.c", port)
        core = ROOT / "src" / "core"
        host = "win32" if os.name == "nt" else "posix"
        libs = ["-lshell32", "-lole32", "-luuid", "-ladvapi32"] if os.name == "nt" else []
        return subprocess.run(
            [str(CC), "-std=gnu11", f"-I{core}", "-Wall", "-Wextra", "-Werror", "-Wno-cast-qual", f"-I{ROOT / 'src' / 'rt'}",
             f"-DNK_PORT_API={package_version() if api is None else api}", *defines, str(harness), str(mine), str(ROOT / "src" / "rt" / "nk_port.c"),
             str(core / f"nk_platform_{host}.c"), str(core / "nk_shared_helpers.c"), *libs,
             "-o", str(self.root / "port.exe")],
            capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300)

    def run_port(self, *arguments: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run([str(self.root / "port.exe"), *arguments], capture_output=True, text=True,
                              encoding="utf-8", errors="replace", timeout=60,
                              env={**os.environ, "SR_USER_DATA_ROOT": str(self.root)})

    def build_menu(self, *defines: str) -> None:
        built = self.build("-DMENU_TEST", *defines, port=MENU)
        self.assertEqual(built.returncode, 0, built.stderr)

    def menu(self, mode: str = "", disc: str = "ABCD12345", accept: str = "") -> subprocess.CompletedProcess[str]:
        with mock.patch.dict(os.environ, SR_DISC_ID=disc, SR_HEADLESS_ACCEPT_PRESENTED_FRAMES=accept):
            run = self.run_port(mode)
        self.assertEqual(run.returncode, 0, run.stderr)
        return run

    def test_menu_changes(self) -> None:
        self.build_menu()
        run = self.menu("edit", "ABCD-12345")
        self.assertEqual(re.findall(r"change .*", run.stdout),
                         ["change 1 2 1", "change 1 3 1", "change 1 4 2", "change 1 5 0"])
        for reason in re.findall(r"BAD\(.*?, ([A-Z_]+)\);", MENU):
            self.assertIn("PORT_" + reason, run.stderr)
        self.assertEqual(run.stderr.count("PORT_MENU_CLOSED"), 4)
        self.assertEqual(run.stderr.count("PORT_MENU_BUSY"), 5)
        self.assertNotIn("PORT_SAVE_FAILED", run.stderr)
        self.assertIn("start 1 1 2", self.menu().stdout)
        self.assertIn("start 0 0 0", self.menu(disc="ABCD12346").stdout)
        self.assertIn("PORT_MENU_DISABLED", self.menu(accept="1").stdout)
        self.menu("reset")
        self.assertEqual((self.root / "port-ABCD12345-sample-1.ini").read_bytes(), b"NK1\nend\n")
        self.build_menu("-DSR_LITE_PROFILE")
        self.assertIn("PORT_MENU_DISABLED", self.menu().stdout)
        self.build_menu("-DNK_PORT_CHECK", "-DWRITES")
        with mock.patch.dict(os.environ, SR_DISC_ID="ABCD12345", SR_HEADLESS_ACCEPT_PRESENTED_FRAMES=""):
            run = self.run_port("edit")
        self.assertEqual(run.returncode, 1)
        self.assertIn("during a menu change", run.stderr)

    def test_menu_values(self) -> None:
        self.build_menu()
        path = self.root / "port-ABCD12345-sample-1.ini"
        good = b"NK1\n2 1 1\nend\n"
        for bad in (b"", b"NK0\nend\n", good[:-1], good + b"x", good + b"\0", b"X" * 1000000,
                    b"NK1\n2 1 1\n2 1 0\nend\n", b"NK1\n2 2 1\nend\n", b"NK1\n99 1 1\nend\n",
                    b"NK1\n1 0 0\nend\n", b"NK1\n4 3 99999999999999999999\nend\n"):
            path.write_bytes(bad)
            run = self.menu()
            self.assertIn("start 0 0 0", run.stdout)
            self.assertEqual(run.stderr.count("PORT_VALUES_INVALID"), 1)
        path.write_bytes(b"NK1\n2 1 1\n3 2 -1\n4 3 1\nend\n")
        run = self.menu()
        self.assertIn("start 1 0 0", run.stdout)
        self.assertEqual(run.stderr.count("PORT_VALUE_RANGE"), 2)
        for disc in ("", "../", "CON", "D:/a", "ABCD12345/..", "ABCD123456"):
            self.assertIn("PORT_NO_STORAGE", self.menu(disc=disc).stderr)
        if os.name != "nt":
            path.unlink()
            target = self.root / "outside"
            target.write_bytes(good)
            for link in (path.symlink_to, path.hardlink_to, lambda _: os.mkfifo(path)):
                link(target)
                run = self.menu("edit")
                self.assertIn("PORT_VALUES_INVALID", run.stderr)
                self.assertIn("PORT_SAVE_FAILED", run.stderr)
                self.assertEqual(target.read_bytes(), good)
                path.unlink()
            Path(str(path) + ".tmp").symlink_to(target)
            self.assertIn("PORT_SAVE_FAILED", self.menu("edit").stderr)
            self.assertFalse(path.exists())
            self.assertEqual(target.read_bytes(), good)

    def test_menu_version_and_old_port(self) -> None:
        self.assertEqual(package_version(), 2)
        built = self.build(api=1)
        self.assertEqual(built.returncode, 0, built.stderr)
        run = self.run_port()
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertIn("start api 1", run.stdout)
        self.assertIn("first a 1", run.stdout)

    def test_a_listener_hears_what_happened_and_can_change_nothing(self) -> None:
        """Each listener gets its own copy: the first one overwrites all of it, and the second still
        reads what the runtime said. The start function runs once, and listeners join only there."""
        built = self.build()
        self.assertEqual(built.returncode, 0, built.stderr)
        exact, longer = "a" * 59 + ".prx", "disc0:/PSP_GAME/USRDIR/A_LONG_FOLDER_NAME/ANOTHER_LONG_FOLDER/SECOND.PRX"
        run = self.run_port("game", exact, "b" + exact, longer)
        self.assertEqual(run.returncode, 0, run.stderr)
        size = re.findall(r"^second \d+ (\d+) ", run.stdout, re.MULTILINE)
        self.assertEqual(len(set(size)), 1)
        # A name that is too long keeps its end, where the file is, from a whole character on.
        self.assertEqual((len(exact), len(longer) > 63), (63, True))
        told = [exact, exact, longer[-63:], "\u00e9" * 29 + ".prx"]
        self.assertEqual(run.stdout.splitlines(), [
            f"start api {package_version()}",
            "first a 1 08900000 4000 libexample.prx", "late listen 0", f"second 1 {size[0]} libexample.prx",
            "first a 5 08a00000 0 ", "late listen 0", f"second 5 {size[0]} ",
            *(line for name in told for line in (
                f"first a 3 08804000 0 {name}", "late listen 0", f"second 3 {size[0]} {name}")),
            "moved 13, memory 0"])
        self.assertIn("PORT_CODE: this build has a port's own code", run.stderr)

    def test_a_run_that_starts_no_game_runs_no_port(self) -> None:
        self.assertEqual(self.build().returncode, 0)
        run = self.run_port("tool")
        self.assertEqual((run.returncode, run.stdout, run.stderr), (0, "", ""))
        # The driver's one call stands behind every check of the start, in the part that runs the game.
        driver = (ROOT / "src" / "rt" / "driver.c").read_text(encoding="utf-8")
        self.assertEqual(driver.count("nk_port_run_start("), 1)
        call = driver.index("nk_port_run_start(")
        self.assertLess(driver.index("(void)sr_audio_init();"), call)
        self.assertRegex(driver[call:], r"\A[^{]*\{\n            driver_run_teardown\(\);\n            return driver_run_end"
                                        r"\(2, [^;]*;\n        \}\n"
                                        r"#ifdef NK_PORT_MENU\n        if \(nk_port_pages\(NULL\)\) \{\n"
                                        r"            sr_flight_note_port_menu\(\);\n"
                                        r'            sr_driver_boot_event\("BOOT_EVENT phase=port_menu"\);\n'
                                        r'        \}\n#endif\n#endif\n        for \(;;\) \{\n'
                                        r"            sr_driver_boot_event\(\"BOOT_EVENT phase=guest_start mode=scheduler")

    def test_a_direct_run_ends_by_name(self) -> None:
        """A run without the scheduler can't start a port, so it doesn't start the game without it."""
        self.assertEqual(self.build().returncode, 0)
        run = self.run_port("direct")
        self.assertEqual((run.returncode, run.stdout), (2, ""))
        self.assertIn("PORT_NEEDS_SCHEDULER: ", run.stderr)
        driver = (ROOT / "src" / "rt" / "driver.c").read_text(encoding="utf-8")
        self.assertRegex(driver, r"\n    \} else \{\n#ifdef NK_PORT_API\n(?:        /\*.*\*/\n)?        nk_port_refuse_direct_run"
                                 r"\(\);\n        driver_run_teardown\(\);\n        return driver_run_end\(2, ")

    def test_a_port_that_refuses_ends_the_run_by_name(self) -> None:
        self.assertEqual(self.build("-DREFUSES").returncode, 0)
        run = self.run_port()
        self.assertEqual(run.returncode, 43)
        self.assertIn("PORT_START_REFUSED: the port's nk_port_start gave 3", run.stderr)
        self.assertNotIn("first", run.stdout)

    def test_the_check_build_stops_a_port_that_writes_to_the_game(self) -> None:
        """A C program can reach any memory of its process, so the author's build looks: with
        NK_PORT_CHECK a write to guest memory from a listener ends the run and says where."""
        for where in ("0x08000010", "0x0bffffff", "0x04000000", "0x041fffff", "0x00010000", "0x00013fff"):
            with self.subTest(where=where):
                self.assertEqual(self.build(f"-DWRITES={where}", "-DNK_PORT_CHECK").returncode, 0)
                run = self.run_port()
                self.assertEqual(run.returncode, 1)
                self.assertIn(f"PORT_WROTE_GUEST_MEMORY: the port's code changed guest memory at {where} "
                              "during an event", run.stderr)
                self.assertNotIn("second", run.stdout, "it stops at the listener that wrote")
        self.assertEqual(self.build("-DWRITES_AT_START", "-DNK_PORT_CHECK").returncode, 0)
        run = self.run_port()
        self.assertEqual(run.returncode, 1)
        self.assertIn("changed guest memory at 0x08000004 during nk_port_start", run.stderr)
        self.assertEqual(self.build("-DNK_PORT_CHECK").returncode, 0)
        self.assertEqual(self.run_port().returncode, 0, "a port that only reads passes the check")

    def test_there_is_room_for_eight_listeners(self) -> None:
        self.assertEqual(self.build("-DMANY").returncode, 0)
        run = self.run_port()
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertIn("\njoined 8\n", run.stdout)
        self.assertEqual(run.stdout.count("second 1 "), 8)

    def test_the_header_refuses_another_version_and_a_port_without_a_start(self) -> None:
        other = self.build(api=package_version() + 1)
        self.assertNotEqual(other.returncode, 0)
        self.assertIn("NK_PORT_API_MISMATCH", other.stderr)
        empty = self.build(port="typedef int nothing;\n")
        self.assertNotEqual(empty.returncode, 0)
        self.assertIn("nk_port_start", empty.stderr)

    def test_a_build_with_a_port_never_goes_online(self) -> None:
        """#5841: the runtime's two functions that decide it and say why, compiled as they are.
        A port is refused also with 60 FPS game logic and cheats off; without one nothing changes."""
        source = hle_sources.text()
        parts = [re.search(rf"^static {kind}{name}\(void\) \{{\n.*?^\}}\n", source, re.MULTILINE | re.DOTALL)
                 for kind, name in (("const char \\*", "adhoc_stock_only_refusal"), ("void ", "adhoc_stock_only_toast"))]
        functions = "\n".join(part.group(0) for part in parts if part is not None)
        self.assertEqual(functions.count("static "), 2, "both functions were found")
        self.assertIn("const char *stock_only = adhoc_stock_only_refusal();", source)
        program = self.write("online.c", f"""
#include <stdio.h>
#include "ace.h"
#include "nk_port.h"
int g_timing_package_on;
static AceConfig s_ace;   /* no game switch is on (#4964) */
const AceConfig *ace_requested(void) {{ return &s_ace; }}
static int s_cheats;
static int sr_cheats_used(void) {{ return s_cheats; }}
typedef struct {{ unsigned files; }} IsoModsState;   /* no mod is on (#6047) */
static void iso_mods_state(IsoModsState *out) {{ out->files = 0u; }}
static void gui_toast(const char *head, const char *text) {{ printf("%s|%s\\n", head, text); }}
{functions}
int main(void) {{
    const char *why = adhoc_stock_only_refusal();
    printf("%s\\n", why ? why : "may go online");
    adhoc_stock_only_toast();
    g_timing_package_on = 1; s_cheats = 1;
    printf("%d\\n", adhoc_stock_only_refusal() != 0);
    g_timing_package_on = 0; s_cheats = 0; s_ace.tweaks[0] = 'a';
    printf("%s\\n", adhoc_stock_only_refusal());
    adhoc_stock_only_toast();
    return 0;
}}
""")
        said = {}
        for name, defines in (("plain", []), ("port", [f"-DNK_PORT_API={package_version()}"])):
            executable = self.root / f"online-{name}.exe"
            built = subprocess.run([str(CC), "-std=gnu11", "-w", f"-I{ROOT / 'src' / 'rt'}", *defines, str(program),
                                    "-o", str(executable)], capture_output=True, text=True, timeout=300)
            self.assertEqual(built.returncode, 0, built.stderr)
            said[name] = subprocess.run([str(executable)], capture_output=True, text=True, timeout=60).stdout.splitlines()
        self.assertEqual(said["plain"], [
            "may go online",
            "Can't play online|Turn off 60 FPS and cheats for this game, then start it again. Online, everyone "
            "plays the original game.", "1", "a game switch is on",
            "Can't play online|Turn off this game's switches in Ace, then start it again."])
        self.assertEqual(said["port"], [
            "this build has a port's own code",
            "Can't play online|This version of the game has its own changes. Online, everyone plays the original "
            "game.", "1", said["port"][0], said["port"][1]])

    def test_a_build_with_a_port_takes_no_direct_save_state(self) -> None:
        """A port keeps state of its own, which no save state holds (#2146), so a run that asks for one ends by name.
        The runtime's own lines, up to where it sets the mode up; without a port they go on."""
        source = (ROOT / "src" / "rt" / "state_direct.c").read_text(encoding="utf-8")
        checks = source.split("\nvoid sr_direct_state_install(void) {\n", 1)[1].split("    sr_hle_init();", 1)[0]
        program = self.write("state.c", f"""
#include <stdio.h>
#include <stdlib.h>
static int s_config;
static int sr_direct_state_config(int *config) {{ (void)config; return 1; }}
static unsigned sr_resume_body_count(void) {{ return 1u; }}
static int sr_stale_enabled(void) {{ return 0; }}
static void install(void) {{
{checks}
    puts("goes on");
}}
int main(void) {{ install(); return 0; }}
""")
        ended = {}
        for name, defines in (("plain", []), ("port", [f"-DNK_PORT_API={package_version()}"])):
            executable = self.root / f"state-{name}.exe"
            built = subprocess.run([str(CC), "-std=gnu11", "-w", *defines, str(program), "-o", str(executable)],
                                   capture_output=True, text=True, timeout=300)
            self.assertEqual(built.returncode, 0, built.stderr)
            done = subprocess.run([str(executable)], capture_output=True, text=True, timeout=60)
            ended[name] = (done.returncode, done.stdout.strip(), done.stderr.strip())
        self.assertEqual(ended["plain"], (0, "goes on", ""))
        self.assertEqual(ended["port"], (1, "", "DIRECTSTATE_REFUSED reason=missing-exporter frame=start detail=this "
                                                "game has a port's own code, and its state has no exporter"))


class PortPackageTests(unittest.TestCase):
    def test_a_package_refuses_a_ports_sources(self) -> None:
        """A package's identity doesn't know them, so a build with a port's code would be kept and
        started as the plain one. Both routes ask, for the environment and for Make's own flags."""
        for environment, named in (
            ({"NK_PORT_SOURCES": "my_port.c"}, "NK_PORT_SOURCES"),
            ({"NK_PORT_API": "1"}, "NK_PORT_API"),
            ({"MAKEFLAGS": "-j4 -- NK_PORT_SOURCES=my_port.c"}, "NK_PORT_SOURCES"),
            ({"GNUMAKEFLAGS": "NK_PORT_SOURCES=my_port.c NK_PORT_API=1"}, "NK_PORT_SOURCES"),
            ({"GNUMAKEFLAGS": "-j4 NK_PORT_API=1", "MAKEFLAGS": "-j4"}, "NK_PORT_API"),
            ({"MAKEFLAGS": "NK_PORT_SOURCES:=my_port.c"}, "NK_PORT_SOURCES"),
            ({"MAKEFLAGS": "--eval=NK_PORT_API=1"}, "NK_PORT_API"),
            ({"NK_PORT_SOURCES": "$(HIDDEN)"}, "NK_PORT_SOURCES"),
            ({"MAKEFLAGS": "NK_PORT_SOURCES!=type\\ port.txt"}, "NK_PORT_SOURCES"),
            ({"NK_PORT_SOURCES": " ", "MAKEFLAGS": "-j4"}, None),
            ({}, None),
        ):
            with self.subTest(environment=environment):
                self.assertEqual(package_cache.ambient_port_sources(environment), named)
        import nk_cli
        import title_codegen_plan

        with mock.patch.dict(os.environ, {"NK_PORT_SOURCES": "my_port.c"}):
            with self.assertRaises(title_codegen_plan.PackageRouteError) as route:
                title_codegen_plan.build_package({}, manifest_path=ROOT / "none.json", game_elf=ROOT / "none.elf",
                                                 output_dir=ROOT / "build" / "none")
        self.assertEqual(route.exception.code, "PACKAGE_PORT_SOURCES_UNSUPPORTED")
        with self.assertRaisesRegex(nk_cli.PackageBuildError, "NK_PORT_SOURCES is set"):
            nk_cli._select_enhancement_package(
                ROOT, "TEST00001", title_id="synthetic", executable_sha256="0" * 64, enhancement_package=None,
                experimental_60hz=False, environment={"NK_PORT_SOURCES": "my_port.c"})


if __name__ == "__main__":
    unittest.main()
