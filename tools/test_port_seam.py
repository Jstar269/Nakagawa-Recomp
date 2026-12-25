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
void sr_coro_call_on_thread_stack(void (*fn)(void *arg), void *arg) { s_moved++; fn(arg); }
int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "tool") == 0) return 0;   /* a run that starts no game */
    g_mem = (uint8_t *)calloc(1u, SR_GUEST_RAM_SIZE);
    if (!g_mem) return 77;
    const int started = nk_port_run_start();
    if (started != 0) return 40 + started;
    nk_port_event(NK_PORT_MODULE_LOADED, 0x08900000u, 0x4000u, "libexample.prx");
    nk_port_event(NK_PORT_MOVIE_CREATED, 0x08a00000u, 0u, NULL);
    nk_port_event(NK_PORT_PROGRAM_REPLACED, 0x08804000u, 0u,
                  "disc0:/PSP_GAME/USRDIR/A_LONG_FOLDER_NAME/ANOTHER_LONG_FOLDER/SECOND.PRX");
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
    g_mem[16] = 7;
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
    if (!port->listen(first, (void *)"a") || !port->listen(second, 0) || port->listen(0, 0)) return 1;
    return 0;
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
    def make(self, *assignments: str) -> tuple[int, str]:
        """What `make compile` would run for a title, without running it."""
        environment = {key: value for key, value in os.environ.items() if not key.startswith("NK_PORT_")}
        done = subprocess.run(
            [str(MAKE), "-n", "compile", "GAME_NAME=synthetic", "GAME_ELF=synthetic.elf",
             f"BUILD_ROOT={(self.root / 'build').as_posix()}", *assignments],
            cwd=ROOT, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300,
            env=environment)
        return done.returncode, done.stdout + done.stderr

    def test_a_port_that_does_not_fit_stops_the_build_by_name(self) -> None:
        """Before anything is compiled, so nobody waits for a game's build to hear it."""
        port = self.write("my_port.c", PORT).as_posix()
        twin = self.write("other/my_port.c", PORT).as_posix()
        header = self.write("my_port.h", "").as_posix()
        version = package_version()
        for assignments, named in (
            ((f"NK_PORT_SOURCES={port}",), "NK_PORT_API_MISMATCH"),
            ((f"NK_PORT_SOURCES={port}", f"NK_PORT_API={version + 1}"), "NK_PORT_API_MISMATCH"),
            ((f"NK_PORT_API={version}",), "NK_PORT_SOURCES_MISSING"),
            ((f"NK_PORT_SOURCES={port}x.c", f"NK_PORT_API={version}"), "NK_PORT_SOURCE_NOT_FOUND"),
            ((f"NK_PORT_SOURCES={header}", f"NK_PORT_API={version}"), "NK_PORT_SOURCE_NOT_C"),
            ((f"NK_PORT_SOURCES={port} {twin}", f"NK_PORT_API={version}"), "NK_PORT_SOURCES_SAME_NAME"),
        ):
            with self.subTest(assignments=[item.split("=")[0] for item in assignments], named=named):
                status, said = self.make(*assignments)
                self.assertNotEqual(status, 0)
                self.assertIn(f"*** {named}: ", said)
                self.assertNotIn(" -c ", said)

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


def linked(folder: Path) -> str:
    """The names of the objects the title's link takes, without their folder."""
    return " ".join(Path(name).name for name in (folder / "link-objects.rsp").read_text(encoding="utf-8").split())


class PortEventTests(unittest.TestCase):
    def test_each_event_is_told_behind_its_work(self) -> None:
        """The runtime tells a listener what it did, so the call stands behind the work it names."""
        header = (ROOT / "src" / "rt" / "nk_port.h").read_text(encoding="utf-8")
        listed = header[header.index("typedef enum {"):header.index("} NkPortEventKind;")]
        kinds = re.findall(r"^    (NK_PORT_\w+)", listed, re.MULTILINE)
        self.assertEqual(len(kinds), 9)
        source = [text for _, text in hle_sources.sources()]
        source += [(ROOT / "src" / "rt" / f"{name}.c").read_text(encoding="utf-8")
                   for name in ("driver", "guest_interp", "mpeg")]
        places = {
            "NK_PORT_MODULE_LOADED": "sr_flight_prx_load(image, 0u",
            "NK_PORT_MODULE_UNLOADED": "unload_prx_image(mod->image_base);",
            "NK_PORT_CODE_BOUND": '"CODE_OVERLAY_BOUND: ',
            "NK_PORT_CODE_UNBOUND": "sr_module_code_unbind(code);",
            "NK_PORT_MOVIE_CREATED": "ctx->used = 1; ctx->handle = h;",
            "NK_PORT_MOVIE_DELETED": "mpeg_audio_close(",
            "NK_PORT_PLAYER_CREATED": "MEM_W32(A0, A0);",
            "NK_PORT_PLAYER_DELETED": "psmf_media_reset(p);",
            "NK_PORT_PROGRAM_REPLACED": "sr_hle_loadexec_boot_module(request.guest_path",
        }
        self.assertEqual(sorted(places), sorted(kinds))
        for kind, work in places.items():
            with self.subTest(kind=kind):
                call = f"NK_PORT_EVENT({kind}, "
                # A movie also ends with sceMpegFinish, which drops all of them at once.
                places_of = 2 if kind == "NK_PORT_MOVIE_DELETED" else 1
                found = [text[:at.start()] for text in source for at in re.finditer(re.escape(call), text)]
                self.assertEqual(len(found), places_of)
                for before in found:
                    self.assertIn(work, before[-1100:], "it stands right behind the work")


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
        return subprocess.run(
            [str(CC), "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-cast-qual", f"-I{ROOT / 'src' / 'rt'}",
             f"-DNK_PORT_API={package_version() if api is None else api}", *defines, str(harness), str(mine), str(ROOT / "src" / "rt" / "nk_port.c"),
             "-o", str(self.root / "port.exe")],
            capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300)

    def run_port(self, *arguments: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run([str(self.root / "port.exe"), *arguments], capture_output=True, text=True,
                              encoding="utf-8", errors="replace", timeout=60)

    def test_a_listener_hears_what_happened_and_can_change_nothing(self) -> None:
        """Each listener gets its own copy: the first one overwrites all of it, and the second still
        reads what the runtime said. The start function runs once, and listeners join only there."""
        built = self.build()
        self.assertEqual(built.returncode, 0, built.stderr)
        run = self.run_port()
        self.assertEqual(run.returncode, 0, run.stderr)
        size = re.findall(r"^second \d+ (\d+) ", run.stdout, re.MULTILINE)
        self.assertEqual(len(set(size)), 1)
        # A name that is too long keeps its end, where the file is.
        replaced = "disc0:/PSP_GAME/USRDIR/A_LONG_FOLDER_NAME/ANOTHER_LONG_FOLDER/SECOND.PRX"[-63:]
        self.assertEqual(run.stdout.splitlines(), [
            f"start api {package_version()}",
            "first a 1 08900000 4000 libexample.prx", "late listen 0", f"second 1 {size[0]} libexample.prx",
            "first a 5 08a00000 0 ", "late listen 0", f"second 5 {size[0]} ",
            f"first a 9 08804000 0 {replaced}", "late listen 0", f"second 9 {size[0]} {replaced}",
            "moved 7, memory 0"])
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
        self.assertRegex(driver[call:], r"\A[^;]*;\n#endif\n        for \(;;\) \{\n"
                                        r"            sr_driver_boot_event\(\"BOOT_EVENT phase=guest_start mode=scheduler")

    def test_a_port_that_refuses_ends_the_run_by_name(self) -> None:
        self.assertEqual(self.build("-DREFUSES").returncode, 0)
        run = self.run_port()
        self.assertEqual(run.returncode, 43)
        self.assertIn("PORT_START_REFUSED: the port's nk_port_start gave 3", run.stderr)
        self.assertNotIn("first", run.stdout)

    def test_the_check_build_stops_a_port_that_writes_to_the_game(self) -> None:
        """A C program can reach any memory of its process, so the author's build looks: with
        NK_PORT_CHECK a write to guest memory from a listener ends the run and says where."""
        self.assertEqual(self.build("-DWRITES", "-DNK_PORT_CHECK").returncode, 0)
        run = self.run_port()
        self.assertEqual(run.returncode, 1)
        self.assertIn("PORT_WROTE_GUEST_MEMORY: the port's code changed guest memory at offset 0x00000010 "
                      "during an event", run.stderr)
        self.assertNotIn("second", run.stdout, "it stops at the listener that wrote")
        self.assertEqual(self.build("-DNK_PORT_CHECK").returncode, 0)
        self.assertEqual(self.run_port().returncode, 0, "a port that only reads passes the check")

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
static int s_cheats;
static int sr_cheats_used(void) {{ return s_cheats; }}
static void gui_toast(const char *head, const char *text) {{ printf("%s|%s\\n", head, text); }}
{functions}
int main(void) {{
    const char *why = adhoc_stock_only_refusal();
    printf("%s\\n", why ? why : "may go online");
    adhoc_stock_only_toast();
    g_timing_package_on = 1; s_cheats = 1;
    printf("%d\\n", adhoc_stock_only_refusal() != 0);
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
            "plays the original game.", "1"])
        self.assertEqual(said["port"], [
            "this build has a port's own code",
            "Can't play online|This version of the game has its own changes. Online, everyone plays the original "
            "game.", "1"])


class PortPackageTests(unittest.TestCase):
    def test_a_package_refuses_a_ports_sources(self) -> None:
        """A package's identity doesn't know them, so a build with a port's code would be kept and
        started as the plain one. Both routes ask, for the environment and for Make's own flags."""
        for environment, named in (
            ({"NK_PORT_SOURCES": "my_port.c"}, "NK_PORT_SOURCES"),
            ({"NK_PORT_API": "1"}, "NK_PORT_API"),
            ({"MAKEFLAGS": "-j4 -- NK_PORT_SOURCES=my_port.c"}, "NK_PORT_SOURCES"),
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
