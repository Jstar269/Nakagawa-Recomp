#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""The app icon: the committed ``.ico``, the C drawer and the build wiring agree."""

from __future__ import annotations

import io
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from xml.etree import ElementTree
from unittest.mock import patch
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parent))
import make_app_icon  # noqa: E402
from makefile_text import read_makefile  # noqa: E402
import stage_runtime_dlls  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
WIDGETS_C = ROOT / "src" / "ui" / "nk_ui_widgets.c"

_DUMP_C = r"""
#include "nk_ui_widgets.h"
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    static unsigned char rgba[NK_UI_APP_ICON_MAX * NK_UI_APP_ICON_MAX * 4];
    int size = argc > 2 ? atoi(argv[1]) : 0;
    FILE *out;
    if (!nk_ui_app_icon_rgba(size, rgba, (size_t)size * 4u)) return 2;
    out = fopen(argv[2], "wb");
    if (out == NULL) return 3;
    fwrite(rgba, 1, (size_t)size * (size_t)size * 4u, out);
    return fclose(out) == 0 ? 0 : 4;
}
"""


def _make_list(name: str) -> list[str]:
    """The sources a mk/nk_ui.mk variable names, following $(VAR) references."""
    text = (ROOT / "mk" / "nk_ui.mk").read_text(encoding="utf-8").replace("\\\n", " ")
    match = re.search(rf"^{name} :=(.*)$", text, re.M)
    if match is None:
        raise AssertionError(f"{name} is not in mk/nk_ui.mk")
    sources: list[str] = []
    for word in match.group(1).split():
        reference = re.fullmatch(r"\$\((\w+)\)", word)
        sources += _make_list(reference.group(1)) if reference else [word]
    return sources


class CommittedIconTests(unittest.TestCase):
    def setUp(self) -> None:
        self.images = make_app_icon.read_ico((ROOT / make_app_icon.OUTPUT).read_bytes())

    def test_every_size_is_present_in_the_expected_format(self) -> None:
        self.assertEqual([size for size, _, _ in self.images], list(make_app_icon.SIZES))
        for size, kind, _ in self.images:
            self.assertEqual(kind, "bmp" if size <= make_app_icon.LARGEST_BMP else "png", size)

    def test_committed_icon_is_a_fresh_drawing_of_the_brand_svg(self) -> None:
        for size, _, rgba in self.images:
            self.assertEqual(rgba, make_app_icon.render(size),
                             f"{size} px differs; run python tools/make_app_icon.py")

    def test_the_mark_sits_on_a_rounded_ink_tile(self) -> None:
        size, _, rgba = self.images[make_app_icon.SIZES.index(64)]

        def pixel(x: int, y: int) -> tuple[int, ...]:
            return tuple(rgba[(y * size + x) * 4:(y * size + x) * 4 + 4])

        self.assertEqual(pixel(0, 0)[3], 0, "the rounded corner stays transparent")
        self.assertEqual(pixel(32, 3), (0x10, 0x15, 0x1C, 255), "ink above the mark")
        self.assertEqual(pixel(15, 50), (0x6B, 0x9F, 0xF0, 255), "blue block, bottom left")
        self.assertEqual(pixel(47, 32), (0xF5, 0xF7, 0xFA, 255), "paper bar, right")
        self.assertEqual(pixel(14, 14), (0xF5, 0xF7, 0xFA, 255),
                         "the diagonal crosses the top block, as in the SVG")

    def test_bmp_images_mask_only_transparent_pixels(self) -> None:
        data = (ROOT / make_app_icon.OUTPUT).read_bytes()
        rgba = make_app_icon.render(16)
        self.assertIn(make_app_icon._bmp(16, rgba), data)


def _png_chunk(kind: bytes, payload: bytes) -> bytes:
    return (struct.pack(">I", len(payload)) + kind + payload
            + struct.pack(">I", zlib.crc32(kind + payload) & 0xFFFFFFFF))


def _make_icon_png(width: int, height: int, idat_chunks: list[bytes], *,
                   depth: int = 8, colour: int = 6, comp: int = 0,
                   filt: int = 0, interlace: int = 0, extra_after_iend: bytes = b"") -> bytes:
    ihdr = struct.pack(">IIBBBBB", width, height, depth, colour, comp, filt, interlace)
    png: bytes = (make_app_icon.PNG_SIGNATURE
                  + _png_chunk(b"IHDR", ihdr)
                  + b"".join(_png_chunk(b"IDAT", chunk) for chunk in idat_chunks)
                  + _png_chunk(b"IEND", b"")
                  + extra_after_iend)
    return png


class IconReaderBoundsTests(unittest.TestCase):
    def test_valid_split_idat_and_axis_limit_png_are_accepted(self) -> None:
        rgba = bytes((i * 13) & 0xFF for i in range(16 * 16 * 4))
        raw = b"".join(b"\x00" + rgba[y * 64:(y + 1) * 64] for y in range(16))
        compressed = zlib.compress(raw)
        split_png = _make_icon_png(16, 16, [compressed[:5], compressed[5:]])
        self.assertEqual(make_app_icon._decode_png(split_png), (16, rgba))

        axis = make_app_icon.MAX_PNG_AXIS
        row = b"\x00" + bytes((x * 5 + c) & 0xFF for x in range(axis) for c in range(4))
        packer = zlib.compressobj(1)
        stream = b"".join(packer.compress(row) for _ in range(axis)) + packer.flush()
        at_limit = _make_icon_png(axis, axis, [stream])
        decoded_size, decoded_rgba = make_app_icon._decode_png(at_limit)
        self.assertEqual(decoded_size, axis)
        self.assertEqual(len(decoded_rgba), axis * axis * 4)
        self.assertEqual(decoded_rgba[:axis * 4], row[1:])
        self.assertEqual(decoded_rgba[-axis * 4:], row[1:])

    def test_png_over_axis_limit_is_refused_before_inflating(self) -> None:
        over = make_app_icon.MAX_PNG_AXIS + 1
        data = _make_icon_png(over, over, [])
        with patch.object(make_app_icon.zlib, "decompressobj") as decomp_obj, \
                patch.object(make_app_icon.zlib, "decompress") as decomp:
            with self.assertRaisesRegex(make_app_icon.IconFormatError, "axis limit"):
                make_app_icon._decode_png(data)
        decomp_obj.assert_not_called()
        decomp.assert_not_called()

    def test_png_decompression_bomb_is_refused_with_bounded_inflate(self) -> None:
        bomb = _make_icon_png(1, 1, [zlib.compress(bytes(16 * 1024 * 1024), 9)])
        inflate_calls: list[tuple[int, int]] = []
        real_decompressobj = zlib.decompressobj

        def make_observed():
            real = real_decompressobj()

            class Observed:
                def __getattr__(self, attr: str):
                    return getattr(real, attr)

                def decompress(self, payload: bytes, max_length: int = 0) -> bytes:
                    raw: bytes = real.decompress(payload, max_length)
                    inflate_calls.append((max_length, len(raw)))
                    return raw

            return Observed()

        with patch.object(make_app_icon.zlib, "decompressobj", side_effect=make_observed), \
                patch.object(make_app_icon.zlib, "decompress", side_effect=AssertionError("unbounded decompress")):
            with self.assertRaisesRegex(make_app_icon.IconFormatError, "exceeds the declared 1x1 RGBA image"):
                make_app_icon._decode_png(bomb)
        self.assertTrue(inflate_calls)
        self.assertTrue(all(0 < limit <= 6 for limit, _ in inflate_calls), inflate_calls)
        self.assertLessEqual(sum(got for _, got in inflate_calls), 6)

    def test_ico_file_size_cap_reads_bounded_bytes_and_cli_reports_named_error(self) -> None:
        stream = io.BytesIO(b"\x00" * (make_app_icon.MAX_ICO_BYTES + 1024))
        reads: list[int] = []

        def tracked_read(size: int = -1) -> bytes:
            reads.append(size)
            return io.BytesIO.read(stream, size)

        with patch.object(Path, "open", return_value=stream), \
                patch.object(stream, "read", side_effect=tracked_read):
            with self.assertRaisesRegex(make_app_icon.IconFormatError, "byte limit"):
                make_app_icon.read_ico_file(Path("oversized.ico"))
        self.assertEqual(reads, [make_app_icon.MAX_ICO_BYTES + 1])

        with tempfile.TemporaryDirectory() as tmp:
            bad_ico = Path(tmp) / "oversized.ico"
            bad_ico.write_bytes(b"\x00" * 128)
            err = io.StringIO()
            with patch.object(make_app_icon, "MAX_ICO_BYTES", 64), \
                    patch.object(sys, "stderr", err):
                code = make_app_icon.main(["--check", "--out", str(bad_ico)])
        self.assertEqual(code, 1)
        self.assertIn("byte limit", err.getvalue())

    def test_malformed_png_and_ico_inputs_raise_named_error(self) -> None:
        good_1x1 = zlib.compress(b"\x00\x01\x02\x03\x04")
        cases = {
            "not_png": b"not-a-png",
            "oversized_png": make_app_icon.PNG_SIGNATURE + b"\x00" * make_app_icon.MAX_PNG_BYTES,
            "empty_geometry": _make_icon_png(0, 0, []),
            "non_square": _make_icon_png(2, 1, [zlib.compress(b"\x00" + bytes(8))]),
            "non_rgba": _make_icon_png(1, 1, [zlib.compress(b"\x00" + bytes(3))], colour=2),
            "filtered_row": _make_icon_png(1, 1, [zlib.compress(b"\x01\x01\x02\x03\x04")]),
            "trailing_after_iend": _make_icon_png(1, 1, [good_1x1], extra_after_iend=b"\x00"),
            "missing_zlib_eof": _make_icon_png(1, 1, [good_1x1[:-4]]),
            "trailing_zlib": _make_icon_png(1, 1, [good_1x1, zlib.compress(b"x")]),
            "truncated_chunk": _make_icon_png(1, 1, [good_1x1])[:-5],
            "missing_iend": make_app_icon.PNG_SIGNATURE
                            + _png_chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 6, 0, 0, 0))
                            + _png_chunk(b"IDAT", good_1x1),
            "duplicate_ihdr": make_app_icon.PNG_SIGNATURE
                              + _png_chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 6, 0, 0, 0))
                              + _png_chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 6, 0, 0, 0))
                              + _png_chunk(b"IEND", b""),
        }
        for name, data in cases.items():
            with self.subTest(png_case=name):
                with self.assertRaises(make_app_icon.IconFormatError):
                    make_app_icon._decode_png(data)

        ico_cases = {
            "truncated_header": b"\x00\x00",
            "truncated_dir": struct.pack("<HHH", 0, 1, 2) + b"\x00" * 10,
            "oob_entry": struct.pack("<HHH", 0, 1, 1)
                         + struct.pack("<BBBBHHII", 16, 16, 0, 0, 1, 32, 100, 64),
        }
        for name, data in ico_cases.items():
            with self.subTest(ico_case=name):
                with self.assertRaises(make_app_icon.IconFormatError):
                    make_app_icon.read_ico(data)


class CDrawerTests(unittest.TestCase):
    def test_c_drawer_uses_the_generator_numbers(self) -> None:
        text = WIDGETS_C.read_text(encoding="utf-8")

        def define(name: str) -> str:
            match = re.search(rf"^#define {name} (\S+)$", text, re.M)
            self.assertIsNotNone(match, name)
            assert match is not None
            return match.group(1)

        tile = int(define("NK_UI_APP_ICON_TILE_RGB").rstrip("u"), 16)
        self.assertEqual(tile, int.from_bytes(bytes(make_app_icon.TILE_RGB), "big"))
        self.assertEqual(float(define("NK_UI_APP_ICON_CORNER")), make_app_icon.CORNER_FRACTION)
        self.assertEqual(float(define("NK_UI_APP_ICON_INSET")), make_app_icon.INSET_FRACTION)
        self.assertEqual(int(define("NK_UI_APP_ICON_CORNER_SAMPLES")), make_app_icon.CORNER_SAMPLES)

    def test_c_mark_is_the_brand_svg(self) -> None:
        text = WIDGETS_C.read_text(encoding="utf-8")
        block = text.split("static const NkUiShape g_n1_mark[] = {", 1)[1].split("};", 1)[0]
        shapes = []
        for kind, rgba, numbers in re.findall(
                r"\{NK_UI_SHAPE_(RECT|POLY), (\w+), 0\.0f, \d+u,\s*\{([^}]*)\}\}", block):
            values = [float(v.strip().rstrip("f")) for v in numbers.split(",")]
            if kind == "RECT":
                x, y, w, h = values
                points = [(x, y), (x + w, y), (x + w, y + h), (x, y + h)]
            else:
                points = list(zip(values[0::2], values[1::2], strict=True))
            value = re.search(r"#define " + rgba + r" 0x([0-9A-Fa-f]{6})FFu", text)
            self.assertIsNotNone(value, rgba)
            assert value is not None
            colour = tuple(bytes.fromhex(value.group(1)))
            shapes.append((colour, points))
        _, svg_shapes = make_app_icon.load_mark()
        self.assertEqual(len(shapes), len(svg_shapes))
        for (colour, points), (svg_colour, svg_points) in zip(shapes, svg_shapes, strict=True):
            self.assertEqual(colour, svg_colour)
            for (x, y), (sx, sy) in zip(points, svg_points, strict=True):
                self.assertAlmostEqual(x, sx, places=4)
                self.assertAlmostEqual(y, sy, places=4)

    def test_c_drawer_draws_the_committed_pixels(self) -> None:
        compiler = shutil.which("gcc") or shutil.which("cc")
        if compiler is None:
            self.skipTest("TOOLCHAIN_MISSING: no C compiler on PATH to build the nk_ui drawer")
        sources = [str(ROOT / path) for path in _make_list("NK_UI_NATIVE_CORE_SRCS")]
        with tempfile.TemporaryDirectory() as temp:
            work = Path(temp)
            driver = work / "icon_dump.c"
            driver.write_text(_DUMP_C, encoding="utf-8")
            exe = work / ("icon_dump.exe" if sys.platform == "win32" else "icon_dump")
            subprocess.run([compiler, "-std=c99", "-O1", f"-I{ROOT / 'src' / 'ui'}",
                            f"-I{ROOT / 'third_party' / 'clay'}", *sources, str(driver), "-lm",
                            "-o", str(exe)], check=True, capture_output=True)
            committed = {size: rgba for size, _, rgba in
                         make_app_icon.read_ico((ROOT / make_app_icon.OUTPUT).read_bytes())}
            for size in make_app_icon.SIZES:
                out = work / f"{size}.rgba"
                subprocess.run([str(exe), str(size), str(out)], check=True)
                drawn = out.read_bytes()
                self.assertEqual(len(drawn), len(committed[size]))
                # The C mark stores floats and the SVG decimals, so a channel may round
                # the other way; nothing more.
                worst = max((abs(a - b) for a, b in zip(drawn, committed[size], strict=True)), default=0)
                self.assertLessEqual(worst, 1, f"{size} px")


class BuildWiringTests(unittest.TestCase):
    def test_resource_script_names_the_icon_beside_it(self) -> None:
        script = (ROOT / "assets" / "brand" / "nakagawa.rc").read_text(encoding="utf-8")
        self.assertIn('1 ICON "nakagawa.ico"', script)
        self.assertEqual(Path(make_app_icon.OUTPUT).parent, Path("assets/brand"))

    def test_windows_player_and_titles_link_the_icon(self) -> None:
        makefile = read_makefile(ROOT)
        windows = makefile.split("ifeq ($(NK_TARGET_OS),windows)\nPLAYER_PLATFORM_SRC", 1)[1].split("\nelse\n", 1)
        self.assertIn("PLAYER_ICON_OBJ     := $(BUILD_ROOT)/nakagawa_icon.o", windows[0])
        self.assertIn("TITLE_ICON_OBJ      = $(BUILD_DIR)/nakagawa_icon.o", windows[0])
        self.assertIn("PLAYER_ICON_OBJ     :=\nTITLE_ICON_OBJ      :=\n", windows[1])
        player_rule = makefile.split("\n$(PLAYER_EXE): $(PLAYER_SRCS)", 1)[1].split("\n\n", 1)[0]
        prerequisites, *recipe = player_rule.splitlines()
        self.assertIn("$(PLAYER_ICON_OBJ)", prerequisites.split())
        # The response file carries the player sources. The icon stays on the link command.
        links = [line for line in recipe if line.startswith("\t$(CC) ") and line.endswith(" -o $@")]
        self.assertEqual(len(links), 1, links)
        self.assertIn("@$(PLAYER_LINK_RSP) $(PLAYER_ICON_OBJ) $(NK_SDL_LINK)", links[0])
        link_objects = makefile.split("\nLINK_OBJECTS = ", 1)[1].split("\n", 1)[0].split()
        self.assertIn("$(TITLE_ICON_OBJ)", link_objects)
        self.assertIn("%/nakagawa_icon.o: %/nakagawa_icon.rc assets/brand/nakagawa.rc assets/brand/nakagawa.ico", makefile)
        # When Windows can't load SDL3, the player and a game name different repairs (#6168).
        self.assertIn("$(patsubst -lSDL3,$(NK_SDL_GAME_LINK),$(LIBS))",
                      makefile.split("\ncompile: shader-verify ", 1)[1].split("\n\n", 1)[0])
        self.assertIn("\nNK_SDL_GAME_LINK := -DNK_SDL_STARTUP_GAME $(NK_SDL_LINK)\n", makefile)
        self.assertNotIn("NK_SDL_STARTUP_GAME", makefile.split("\nNK_SDL_LINK := -Isrc/ui", 1)[1].split("\n", 1)[0])
        startup = (ROOT / "src" / "core" / "nk_sdl_startup_win32.c").read_text(encoding="utf-8")
        self.assertIn("#ifdef NK_SDL_STARTUP_GAME\n#define STARTUP_REPAIR NK_SDL_REPAIR_GAME\n"
                      "#else\n#define STARTUP_REPAIR NK_SDL_REPAIR\n#endif\n", startup)
        self.assertEqual(re.findall(r"startup_error\((NK_\w+) STARTUP_REPAIR, (\w+)\)", startup),
                         [("NK_SDL_LOAD_ERROR", "NK_LAUNCH_EXIT_SDL"), ("NK_TTF_LOAD_ERROR", "NK_LAUNCH_EXIT_TTF")])

        cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn("target_sources(nakagawa_player PRIVATE assets/brand/nakagawa.rc)", cmake)
        self.assertIn("tools/make_app_icon.py", cmake)
        self.assertIn('--version-rc "${NK_PLAYER_RC}"', cmake)

    def test_other_systems_set_the_window_icon_at_run_time(self) -> None:
        # The icon is built in the player's host seam; main.c only asks for it.
        host = (ROOT / "src" / "player" / "player_host.c").read_text(encoding="utf-8")
        self.assertIn("nk_ui_app_icon_rgba(sizes[i]", host)
        self.assertIn("SDL_SetWindowIcon(window, icon)", host)
        main = (ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        self.assertIn("    player_host_set_window_icon(window);\n", main)


TITLE_MANIFEST = ROOT / "assets" / "titles" / "hst-ucus98701.json"


# Tracks #2001: the VERSIONINFO that names the executables for Task Manager and Explorer.
class SdlDelayLibraryTests(unittest.TestCase):
    def test_a_library_without_sdl_is_refused(self) -> None:
        with patch.object(stage_runtime_dlls.subprocess, "check_output", return_value=b"TTF_Init\nmy_SDL_Init\n"):
            with self.assertRaisesRegex(stage_runtime_dlls.StageError, "No SDL_Init in lib"):
                stage_runtime_dlls.build_sdl_delay_library(Path("never"), Path("lib"))


@unittest.skipUnless(sys.platform == "win32", "SKIP: only a Windows program has this start check")
class WindowsSdlStartupTests(unittest.TestCase):
    """#6168: a small program and a stand-in SDL3.dll, linked with the library the Makefile makes."""

    folder: Path
    LIBRARY = """
__declspec(dllexport) int SDL_Init(void) { return 101; }
__declspec(dllexport) int SDL_Alpha(void) { return 102; }
#ifndef INCOMPLETE
__declspec(dllexport) int SDL_Zulu(void) { return 103; }
#endif
"""
    PROGRAM = r"""
#include <windows.h>
#include <stdio.h>
static int WINAPI test_box(HWND window, LPCSTR text, LPCSTR caption, UINT type) {
    (void)window; (void)caption; (void)type;
    printf("BOX %s\n", text);
    return IDOK;
}
#define MessageBoxA test_box
/* Where Windows would show its own box for a damaged file, load nothing: no test opens a window. */
static HMODULE WINAPI test_load(LPCWSTR path, HANDLE file, DWORD flags) {
    if (GetThreadErrorMode() & SEM_FAILCRITICALERRORS) return LoadLibraryExW(path, file, flags);
    puts("WINDOWS BOX");
    return NULL;
}
#define LoadLibraryExW test_load
#include "core/nk_sdl_startup_win32.c"
const char *const *nk_ui_ttf_symbols(void) {
    static const char *const names[] = {"TTF_Init", NULL};
    return getenv("TEST_TTF") ? names : NULL;
}
int SDL_Init(void), SDL_Alpha(void), SDL_Zulu(void);
int main(void) {
    if (GetThreadErrorMode()) return 1;
    printf("%d %d %d\n", SDL_Zulu(), SDL_Init(), SDL_Alpha());
    return 0;
}
"""

    @classmethod
    def setUpClass(cls) -> None:
        gcc = shutil.which("gcc")
        if not gcc:
            raise unittest.SkipTest("TOOLCHAIN_MISSING: gcc is needed")
        if not all(shutil.which(tool) for tool in ("nm", "dlltool", "objcopy")):
            raise unittest.SkipTest("NOT_RUN: nm, dlltool and objcopy are needed")
        temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        cls.folder = folder = Path(temp.name)
        (folder / "sdl.c").write_text(cls.LIBRARY, encoding="ascii")
        (folder / "program.c").write_text(cls.PROGRAM, encoding="ascii")

        def build(*arguments: str) -> None:
            subprocess.run([gcc, *arguments], cwd=folder, check=True)

        build("-shared", "sdl.c", "-o", "whole.dll", "-Wl,--out-implib,whole.a")
        build("-shared", "-DINCOMPLETE", "sdl.c", "-o", "incomplete.dll")
        whole = (folder / "whole.dll").read_bytes()
        for name, data in (("empty.dll", b""), ("cut.dll", whole[:2048]), ("noise.dll", b"\xa5" * 4096)):
            (folder / name).write_bytes(data)
        stage_runtime_dlls.build_sdl_delay_library(folder / "delay.a", folder / "whole.a")
        includes = [f"-I{ROOT / name}" for name in ("src", "src/core", "src/ui", "third_party/clay")]
        for name, define in (("game.exe", ["-DNK_SDL_STARTUP_GAME"]), ("player.exe", [])):
            build(*define, *includes, "program.c", "delay.a", "-ldelayimp", "-o", name)

    def start(self, name: str, library: str, variables: dict[str, str]) -> subprocess.CompletedProcess[str]:
        """Start a copy in a folder of its own, with `library` as its SDL3.dll. PATH can hold a real one."""
        with tempfile.TemporaryDirectory() as temp:
            program = shutil.copy2(self.folder / name, temp)
            if library:
                shutil.copy2(self.folder / library, Path(temp) / "SDL3.dll")
            clean = {key: value for key, value in os.environ.items() if not key.startswith(("SR_", "TEST_"))}
            # Without the flag the program takes over whether this process asked Windows for no boxes.
            return subprocess.run([program], env={**clean, **variables}, capture_output=True, text=True,
                                  timeout=60, creationflags=getattr(subprocess, "CREATE_DEFAULT_ERROR_MODE", 0))

    def test_each_function_reaches_its_own_name(self) -> None:
        for name in ("game.exe", "player.exe"):
            with self.subTest(name=name):
                done = self.start(name, "whole.dll", {})
                self.assertEqual((done.returncode, done.stdout, done.stderr), (0, "103 101 102\n", ""))

    def test_a_damaged_file_gets_no_box_of_windows_own(self) -> None:
        """Failing before: Windows' "Bad Image" box came first, also for a game that the launcher started."""
        line = "Windows couldn't load SDL3.dll for this game. Rebuild the game.\n"
        for library in ("empty.dll", "cut.dll", "noise.dll"):
            with self.subTest(library=library):
                done = self.start("game.exe", library, {"SR_BOOT_EVENT_FILE": "run.txt"})
                self.assertEqual((done.returncode, done.stdout, done.stderr), (10, "", line))

    def test_a_game_that_the_launcher_started_opens_no_box(self) -> None:
        """Failing before: the box waited for a click. After 15 seconds the launcher stopped the game,
        and its card said "The game didn't start"."""
        game, player = " for this game. Rebuild the game.", ". Unpack or install Nakagawa again."
        launched, hidden = {"SR_BOOT_EVENT_FILE": "run.txt"}, {"SR_WINDOW_HIDDEN": "1"}
        for name, variables, repair, box in (
                ("game.exe", launched, game, False), ("game.exe", hidden, game, False), ("game.exe", {}, game, True),
                ("player.exe", launched, player, True), ("player.exe", hidden, player, False)):
            for library, text, code, missing in (("", {}, 10, "SDL3.dll"), ("incomplete.dll", {}, 10, "SDL3.dll"),
                                                 ("whole.dll", {"TEST_TTF": "1"}, 11, "SDL3_ttf.dll")):
                with self.subTest(name=name, variables=variables, library=library):
                    line = f"Windows couldn't load {missing}{repair}\n"
                    done = self.start(name, library, {**variables, **text})
                    self.assertEqual((done.returncode, done.stderr), (code, line))
                    self.assertEqual(done.stdout, f"BOX {line}" if box else "")


class VersionInfoScriptTests(unittest.TestCase):
    def test_version_is_the_one_the_about_page_shows(self) -> None:
        version = make_app_icon.read_version()
        header = (ROOT / "src" / "player" / "ui" / "player_ui_nk.h").read_text(encoding="utf-8")
        self.assertIn(f'#define NK_PLAYER_VERSION "{version}"', header)
        manifest = json.loads((ROOT / "assets" / "release_manifest.json").read_text("utf-8"))
        self.assertEqual(manifest["version"], version, "the release manifest and the player disagree")

    def test_the_version_is_read_only_from_one_plain_literal(self) -> None:
        """C joins adjacent literals: `"0.1.0" "-dev"` is the player's 0.1.0-dev, and reading the
        first literal labelled that build 0.1.0 (review of #4019). Expectations written by hand."""
        taken = {
            '#define NK_PLAYER_VERSION "0.1.0"\n': "0.1.0",
            '#define NK_PLAYER_VERSION "0.1.0-dev" /* the next release */\r\n': "0.1.0-dev",
            '/* a */\n#define NK_PLAYER_VERSION\t"0.1.0-rc.2"  // a candidate\n': "0.1.0-rc.2",
        }
        refused = [
            '#define NK_PLAYER_VERSION "0.1.0" "-dev"\n',
            '#define NK_PLAYER_VERSION "0.1.0" NK_SUFFIX\n',
            '#define NK_PLAYER_VERSION "0.1.0" /* a */ "-dev"\n',
            '#define NK_PLAYER_VERSION "0.1.0" \\\n    "-dev"\n',
            '#define NK_PLAYER_VERSION "0.1.0" /* to be\n   continued */\n',
            '#define NK_PLAYER_VERSION "0.1\\x2e0"\n',
            '#define NK_PLAYER_VERSION "0.1.0"\n#define NK_PLAYER_VERSION "0.2.0"\n',
            '#define NK_PLAYER_VERSION "0.1.0-beta.1"\n',
            '#define NK_PLAYER_VERSION_MAJOR 0\n',
            "",
        ]
        with tempfile.TemporaryDirectory() as tmp:
            header = Path(tmp) / "player_ui_nk.h"
            for text, version in taken.items():
                with self.subTest(header=text):
                    header.write_bytes(text.encode("utf-8"))
                    self.assertEqual(make_app_icon.read_version(header), version)
            for text in refused:
                with self.subTest(header=text):
                    header.write_bytes(text.encode("utf-8"))
                    with self.assertRaises(make_app_icon.ResourceError):
                        make_app_icon.read_version(header)

    def test_numeric_version_has_four_fields(self) -> None:
        self.assertEqual(make_app_icon.numeric_version("0.0.2-dev"), (0, 0, 2, 0))
        self.assertEqual(make_app_icon.numeric_version("1.20.300"), (1, 20, 300, 0))
        for bad in ("dev", "1.2", "1.2.70000"):
            with self.assertRaises(make_app_icon.ResourceError, msg=bad):
                make_app_icon.numeric_version(bad)

    def test_player_script_names_every_field(self) -> None:
        text = make_app_icon.render_version_rc("Nakagawa Recomp", "nakagawa_player.exe", "0.0.2-dev")
        for expected in (
            '#include "nakagawa.rc"',
            "1 VERSIONINFO",
            "FILEVERSION 0,0,2,0",
            "PRODUCTVERSION 0,0,2,0",
            'VALUE "FileDescription", "Nakagawa Recomp"',
            'VALUE "ProductName", "Nakagawa Recomp"',
            'VALUE "CompanyName", "the Nakagawa Recomp authors"',
            'VALUE "LegalCopyright", "Copyright (C) 2026 the Nakagawa Recomp authors"',
            'VALUE "OriginalFilename", "nakagawa_player.exe"',
            'VALUE "FileVersion", "0.0.2-dev"',
            'VALUE "ProductVersion", "0.0.2-dev"',
        ):
            self.assertIn(expected, text)
        self.assertIn("FILEFLAGS 0x2L", text, "a -dev build is marked pre-release")
        self.assertIn("FILEFLAGS 0x0L", make_app_icon.render_version_rc("x", "x.exe", "1.0.0"))

    def test_both_manifests_allow_long_paths_only_titles_select_utf8(self) -> None:
        app = "{urn:schemas-microsoft-com:asm.v3}"
        long_paths = "{http://schemas.microsoft.com/SMI/2016/WindowsSettings}longPathAware"
        code_page = "{http://schemas.microsoft.com/SMI/2019/WindowsSettings}activeCodePage"
        for title in (False, True):
            with self.subTest(title=title):
                text = make_app_icon.render_version_rc("x", "x.exe", "1.0.0", utf8_paths=title)
                self.assertEqual(text.count("\n1 24\nBEGIN\n"), 1)
                body = text.split("\n1 24\nBEGIN\n")[1].split("\nEND\n")[0]
                manifest = "".join(json.loads(line) for line in body.splitlines())
                root = ElementTree.fromstring(manifest)
                settings = root.findall(f"{app}application/{app}windowsSettings/*")
                expected = [(long_paths, "true")]
                if title:
                    expected.append((code_page, "UTF-8"))
                self.assertCountEqual([(node.tag, node.text) for node in settings], expected)

    def test_script_is_reproducible_and_holds_no_host_detail(self) -> None:
        first = make_app_icon.render_version_rc("Nakagawa Recomp", "nakagawa_player.exe", "0.0.2-dev")
        self.assertEqual(first, make_app_icon.render_version_rc("Nakagawa Recomp", "nakagawa_player.exe", "0.0.2-dev"))
        first.encode("utf-8")
        self.assertNotIn("\r", first)
        self.assertNotIn(str(ROOT), first, "no absolute path in the script")

    def test_quotes_and_backslashes_are_escaped_and_odd_text_refused(self) -> None:
        self.assertEqual(make_app_icon._rc_string('a "b" c\\d'), '"a ""b"" c\\\\d"')
        for bad in ("", "tab\there", "lone\ud800surrogate"):
            with self.assertRaises(make_app_icon.ResourceError, msg=repr(bad)):
                make_app_icon._rc_string(bad)
        self.assertEqual(make_app_icon._rc_string("café モン"), '"café モン"')

    def test_script_declares_its_utf8_code_page_before_any_string(self) -> None:
        text = make_app_icon.render_version_rc("café (Nakagawa Recomp)", "x.exe", "1.0.0")
        self.assertLess(text.index("#pragma code_page(65001)"), text.index("VALUE"))


class VersionInfoCommandLineTests(unittest.TestCase):
    def run_tool(self, out: Path, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, "-I", str(ROOT / "tools" / "make_app_icon.py"),
             "--version-rc", str(out), *args],
            capture_output=True, text=True, check=False)

    def test_title_description_comes_from_the_manifest(self) -> None:
        display_name = json.loads(TITLE_MANIFEST.read_text("utf-8"))["display_name"]
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "sub" / "nakagawa_icon.rc"
            done = self.run_tool(out, "--manifest", str(TITLE_MANIFEST),
                                 "--original-filename", "hst-ucus98701-v1.exe")
            self.assertEqual(done.returncode, 0, done.stderr)
            text = out.read_text("utf-8")
        self.assertIn(f'VALUE "FileDescription", "{display_name} (Nakagawa Recomp)"', text)
        self.assertIn('VALUE "OriginalFilename", "hst-ucus98701-v1.exe"', text)
        self.assertIn('VALUE "ProductName", "Nakagawa Recomp"', text)
        self.assertIn("activeCodePage", text)

    def test_title_without_a_manifest_uses_the_given_name(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "t.rc"
            self.assertEqual(self.run_tool(out, "--title-name", "mygame",
                                           "--original-filename", "mygame.exe").returncode, 0)
            self.assertIn('"mygame (Nakagawa Recomp)"', out.read_text("utf-8"))

    def test_a_blank_title_name_fails_the_build(self) -> None:
        # The same refusal as a blank manifest display_name: no nameless " (Nakagawa Recomp)".
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "t.rc"
            done = self.run_tool(out, "--title-name", "  ", "--original-filename", "x.exe")
            self.assertEqual(done.returncode, 1)
            self.assertIn("--title-name is blank", done.stderr)
            self.assertFalse(out.exists())

    def test_a_manifest_without_a_name_fails_the_build(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            bad = Path(tmp) / "title.json"
            bad.write_text("{}", encoding="utf-8")
            done = self.run_tool(Path(tmp) / "t.rc", "--manifest", str(bad),
                                 "--original-filename", "x.exe")
            self.assertEqual(done.returncode, 1)
            self.assertIn("no display_name", done.stderr)
            self.assertFalse((Path(tmp) / "t.rc").exists())

    def test_unchanged_script_is_not_rewritten(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "t.rc"
            args = ("--player", "--original-filename", "nakagawa_player.exe")
            self.assertEqual(self.run_tool(out, *args).returncode, 0)
            self.assertNotIn("activeCodePage", out.read_text("utf-8"))
            # Move the first write well away from the filesystem's current timestamp tick.
            # A redundant second write must then change the observed mtime on coarse filesystems too.
            sentinel_mtime_ns = 946_684_800_000_000_000  # 2000-01-01 UTC
            os.utime(out, ns=(sentinel_mtime_ns, sentinel_mtime_ns))
            before = out.stat().st_mtime_ns
            self.assertEqual(self.run_tool(out, *args).returncode, 0)
            self.assertEqual(out.stat().st_mtime_ns, before)


class VersionInfoMakefileTests(unittest.TestCase):
    def test_player_and_titles_get_their_own_generated_script(self) -> None:
        makefile = read_makefile(ROOT)
        self.assertIn("$(BUILD_ROOT)/nakagawa_icon.rc: $(NK_VERSION_RESOURCE_DEPS)", makefile)
        self.assertIn("$(BUILD_DIR)/nakagawa_icon.rc: $(NK_VERSION_RESOURCE_DEPS)", makefile)
        self.assertIn('--version-rc $@ --original-filename "$(notdir $(PLAYER_EXE))" --player', makefile)
        self.assertIn('--manifest "$(strip $(TITLE_MANIFEST))"', makefile)
        self.assertIn('--original-filename "$(GAME_NAME)$(EXE_EXT)"', makefile)
        self.assertIn("%/nakagawa_icon.o: %/nakagawa_icon.rc assets/brand/nakagawa.rc", makefile)
        self.assertIn("--include-dir=assets/brand", makefile)


@unittest.skipUnless(sys.platform == "win32", "SKIP: Windows reads VERSIONINFO; other hosts link no resource")
class VersionInfoWindowsExecutableTests(unittest.TestCase):
    """Compile the generated script and link a tiny program, as the Makefile does."""

    windres: str
    gcc: str
    powershell: str

    @classmethod
    def setUpClass(cls) -> None:
        windres, gcc = shutil.which("windres"), shutil.which("gcc")
        powershell = shutil.which("pwsh") or shutil.which("powershell")
        if not (windres and powershell):
            raise unittest.SkipTest("SKIP: windres and PowerShell are needed")
        if not gcc:
            raise unittest.SkipTest("TOOLCHAIN_MISSING: gcc is needed beside windres")
        cls.windres, cls.gcc, cls.powershell = windres, gcc, powershell

    def build_exe(self, tmp: Path, name: str, *tool_args: str,
                  source: str = "int main(void) { return 0; }\n", extra_args: tuple[str, ...] = ()) -> Path:
        rc, obj, src, exe = (tmp / "nakagawa_icon.rc", tmp / "nakagawa_icon.o",
                             tmp / "main.c", tmp / name)
        subprocess.run([sys.executable, "-I", str(ROOT / "tools" / "make_app_icon.py"),
                        "--version-rc", str(rc), "--original-filename", name, *tool_args], check=True)
        subprocess.run([self.windres, "--input-format=rc", "--output-format=coff",
                        f"--include-dir={ROOT / 'assets' / 'brand'}", "-i", str(rc), "-o", str(obj)],
                       check=True)
        src.write_text(source, encoding="ascii")
        subprocess.run([self.gcc, str(src), str(obj), *extra_args, "-o", str(exe)], check=True)
        return exe

    def version_info(self, exe: Path) -> dict[str, str]:
        command = ("[Console]::OutputEncoding = [Text.Encoding]::UTF8; "
                   "(Get-Item -LiteralPath $env:NK_VI_EXE).VersionInfo | "
                   "Select-Object FileDescription,ProductName,FileVersion,ProductVersion,"
                   "CompanyName,LegalCopyright,OriginalFilename | ConvertTo-Json")
        done = subprocess.run([self.powershell, "-NoProfile", "-Command", command],
                              capture_output=True, text=True, encoding="utf-8", check=True,
                              env={**os.environ, "NK_VI_EXE": str(exe)})
        info: dict[str, str] = json.loads(done.stdout)
        return info

    def test_player_executable_reports_its_friendly_name(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            exe = self.build_exe(Path(tmp), "nakagawa_player.exe", "--player")
            info = self.version_info(exe)
            self.assertEqual(info["FileDescription"], "Nakagawa Recomp")
            self.assertEqual(info["ProductName"], "Nakagawa Recomp")
            self.assertEqual(info["FileVersion"], make_app_icon.read_version())
            self.assertEqual(info["ProductVersion"], make_app_icon.read_version())
            self.assertEqual(info["CompanyName"], "the Nakagawa Recomp authors")
            self.assertEqual(info["OriginalFilename"], "nakagawa_player.exe")

    def test_title_executable_reports_the_title_name(self) -> None:
        display_name = json.loads(TITLE_MANIFEST.read_text("utf-8"))["display_name"]
        with tempfile.TemporaryDirectory() as tmp:
            exe = self.build_exe(Path(tmp), "hst-ucus98701-v1.exe", "--manifest", str(TITLE_MANIFEST))
            info = self.version_info(exe)
        self.assertEqual(info["FileDescription"], f"{display_name} (Nakagawa Recomp)")
        self.assertEqual(info["OriginalFilename"], "hst-ucus98701-v1.exe")

    def test_non_ascii_titles_read_back_exactly(self) -> None:
        for title in ("café", "モンスターハンター", "Tennis éè 🎾"):
            with self.subTest(title=title), tempfile.TemporaryDirectory() as tmp:
                exe = self.build_exe(Path(tmp), "title.exe", "--title-name", title)
                self.assertEqual(self.version_info(exe)["FileDescription"],
                                 f"{title} (Nakagawa Recomp)")

    def test_a_title_opens_files_in_any_folder(self) -> None:
        """#5618: the name in argv and in the environment, through fopen, as the runtime does."""
        source = (
            "#include <stdio.h>\n#include <stdlib.h>\n"
            "static int opens(const char *p) { FILE *f = p ? fopen(p, \"rb\") : 0;\n"
            "    if (f) fclose(f);\n    return f != 0; }\n"
            "int main(int argc, char **argv) {\n"
            "    return argc == 2 && opens(argv[1]) && opens(getenv(\"NK_TEST_FILE\")) ? 0 : 1; }\n")
        # The class runs on Windows only; the check is for type checkers on other systems.
        if sys.platform != "win32" or sys.getwindowsversion().build < 18362:
            self.skipTest("SKIP: Windows reads activeCodePage from version 1903 on")
        with tempfile.TemporaryDirectory() as tmp:
            title = self.build_exe(Path(tmp), "title.exe", "--title-name", "x", source=source)
            for folder in ("Lukas", "José", "Łukasz", "Иван", "山田"):
                with self.subTest(folder=folder):
                    file = Path(tmp) / folder / "image.bin"
                    file.parent.mkdir()
                    file.write_bytes(b"x")
                    done = subprocess.run([str(title), str(file)], check=False,
                                          env={**os.environ, "NK_TEST_FILE": str(file)})
                    self.assertEqual(done.returncode, 0)

    def test_long_paths_follow_windows_policy(self) -> None:
        """Link the player's file operations with each manifest. test_player_state links no resource."""
        from nk_doctor_checks import query_windows_long_paths_enabled

        source = r"""
#include "nk_platform.h"
#include "nk_types.h"

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "failed: %s\n", #expr); return 1; } } while (0)

static bool find_save(const char *name, void *ctx) {
    if (strcmp(name, "slot.sav") == 0) *(bool *)ctx = true;
    return true;
}

int main(int argc, char **argv) {
    char dir[NK_MAX_PATH], temp[NK_MAX_PATH], save[NK_MAX_PATH];
    bool found = false;
    CHECK(argc == 2);
    bool allowed = strcmp(argv[1], "allow") == 0;
    CHECK(nk_platform_env_utf8("NK_TEST_DIR", dir, sizeof(dir)) == 1);
    CHECK(strlen(dir) + sizeof("\\slot.sav") <= sizeof(save));
    snprintf(temp, sizeof(temp), "%s\\slot.tmp", dir);
    snprintf(save, sizeof(save), "%s\\slot.sav", dir);
    CHECK(nk_platform_external_path_too_long(save, false) == !allowed);
    CHECK(!nk_platform_path_exceeds_limit(dir, true));
    CHECK(!nk_platform_path_exceeds_limit(save, false));
    CHECK(nk_platform_mkdir_p(dir));
    FILE *file = nk_fopen_utf8(temp, "wb");
    CHECK(file && fputc('x', file) == 'x' && fclose(file) == 0);
    CHECK(nk_rename_utf8(temp, save) == 0 && nk_platform_path_missing(temp));
    CHECK(nk_platform_list_files(dir, find_save, &found) && found);
    file = nk_fopen_utf8(save, "rb");
    CHECK(file && fgetc(file) == 'x' && fgetc(file) == EOF && fclose(file) == 0);
    CHECK(nk_remove_utf8(save) == 0 && nk_platform_path_missing(save));
    CHECK(nk_platform_remove_empty_dir(dir));
    return 0;
}
"""
        core = ROOT / "src" / "core"
        extra = ("-std=c99", f"-I{core}", str(core / "nk_platform_win32.c"),
                 str(core / "nk_shared_helpers.c"), "-lshell32", "-lole32", "-luuid", "-ladvapi32")
        policy = query_windows_long_paths_enabled()
        for args in (("--player",), ("--title-name", "x")):
            with self.subTest(args=args, policy=policy), tempfile.TemporaryDirectory() as tmp:
                exe = self.build_exe(Path(tmp), "paths.exe", *args, source=source, extra_args=extra)
                parent = Path(tmp) / ("d" * max(1, 149 - len(tmp)))
                deep = parent / ("s" * (299 - len(str(parent))))
                self.assertEqual(len(str(deep)), 300)
                for folder, allowed in ((Path(tmp) / "short", True), (deep, policy)):
                    subprocess.run([str(exe), "allow" if allowed else "refuse"], check=True,
                                   env={**os.environ, "NK_TEST_DIR": str(folder)})

    def test_the_icon_survives_next_to_the_version(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            self.build_exe(Path(tmp), "nakagawa_player.exe", "--player")
            dump = subprocess.run([self.windres, "--input-format=coff", "--output-format=rc",
                                   "-i", str(Path(tmp) / "nakagawa_icon.o")],
                                  capture_output=True, text=True, check=True).stdout
        self.assertIn("RT_GROUP_ICON", dump)
        self.assertIn("VERSIONINFO", dump)


if __name__ == "__main__":
    unittest.main()
