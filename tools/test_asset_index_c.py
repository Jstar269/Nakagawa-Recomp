# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Host-neutral regression for the dynamic extracted-asset index."""

import json
import os
from pathlib import Path
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import hle_sources  # noqa: E402
import package_notices  # noqa: E402
import stage_install  # noqa: E402
from makefile_text import read_makefile  # noqa: E402


ROOT = Path(__file__).resolve().parent.parent
SELFTEST_C = ROOT / "tests" / "native" / "asset_index_selftest.c"
CC = shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")
POWERSHELL = shutil.which("powershell") or shutil.which("pwsh")
MAKE = shutil.which("mingw32-make") or shutil.which("make")


def synthetic_pe(marker: str) -> bytes:
    """A minimal well-formed PE32+ image with no import table, then ``marker``.

    The copy route reads the import table of every DLL and executable it stages and refuses
    a file that is not a PE image, so a stand-in for SDL3.dll, a runtime DLL or a game
    executable carries a DOS header, the PE signature, an x86-64 COFF header and a PE32+
    optional header with sixteen empty data directories. A test that needs imports reports
    them through its synthetic objdump; the marker keeps each stand-in's bytes distinct.
    """
    optional_size = 240
    image = bytearray(64 + 24 + optional_size)
    image[:2] = b"MZ"
    struct.pack_into("<I", image, 0x3C, 64)
    image[64:68] = b"PE\0\0"
    struct.pack_into("<H", image, 64 + 4, 0x8664)  # IMAGE_FILE_MACHINE_AMD64
    struct.pack_into("<H", image, 64 + 20, optional_size)
    struct.pack_into("<H", image, 64 + 22, 0x0022)  # executable image, large-address-aware
    struct.pack_into("<H", image, 64 + 24, 0x20B)  # PE32+
    struct.pack_into("<I", image, 64 + 24 + 108, 16)  # NumberOfRvaAndSizes; all zero
    return bytes(image) + marker.encode("ascii")

CAPTION_HARNESS = r'''
#include <stdlib.h>
/* recomp.h's free of the title it read: the bytes are spoiled, so a use after it shows. */
void title_free(void *value);
#define free(value) title_free(value)
#include "recomp.h"
#undef free
#include <string.h>
#include <wchar.h>
static int fails;
/* hle.c's reader, answering `env_value` for SR_GAME_TITLE alone. */
static const char *env_value;
static char env_bytes[64];
static int env_reads, env_frees;
int sr_utf8_env_alloc(const wchar_t *name, char **value_out, int *present_out) {
    *present_out = env_value && wcscmp(name, L"SR_GAME_TITLE") == 0;
    *value_out = *present_out ? strcpy(env_bytes, env_value) : NULL;
    env_reads += *present_out;
    return 1;
}
void title_free(void *value) {
    if (value == env_bytes) { memset(env_bytes, '!', sizeof env_bytes - 1); env_frees++; }
}
#define EXPECT_ENV(value, want) do { char o[SR_WINDOW_TITLE_GAME_MAX + 1]; env_value = value; \
    size_t n = sr_window_title_from_env(o, sizeof o); \
    if (strcmp(o, want) || n != strlen(want)) { printf("FAIL env %s -> [%s]\n", #value, o); fails++; } } while (0)
#define MONSTER_HUNTER \
    "\xe3\x83\xa2\xe3\x83\xb3\xe3\x82\xb9\xe3\x82\xbf\xe3\x83\xbc\xe3\x83\x8f\xe3\x83\xb3" \
    "\xe3\x82\xbf\xe3\x83\xbc\xe3\x83\x9d\xe3\x83\xbc\xe3\x82\xbf\xe3\x83\x96\xe3\x83\xab"
#define EXPECT(raw, want) do { char o[SR_WINDOW_TITLE_CAP]; sr_window_title_format(raw, o, sizeof o); \
    if (strcmp(o, want)) { printf("FAIL %s -> [%s]\n", #raw, o); fails++; } } while (0)
int main(void) {
    EXPECT("Some Game: Sub", "Nakagawa Recomp - Some Game: Sub");
    EXPECT(NULL, "Nakagawa Recomp");
    EXPECT("", "Nakagawa Recomp");
    EXPECT(" \t\r\n ", "Nakagawa Recomp");
    EXPECT("\x01\x1b[31m\x7f", "Nakagawa Recomp - [31m");
    EXPECT("  A \n\t B  ", "Nakagawa Recomp - A B");
    EXPECT("caf\xc3\xa9 \xe3\x82\xb2\xe3\x83\xbc\xe3\x83\xa0", "Nakagawa Recomp - caf\xc3\xa9 \xe3\x82\xb2\xe3\x83\xbc\xe3\x83\xa0");
    /* #5636: the two titles the report names, whole */
    EXPECT("Ast\xc3\xa9rix & Ob\xc3\xa9lix XXL 2", "Nakagawa Recomp - Ast\xc3\xa9rix & Ob\xc3\xa9lix XXL 2");
    EXPECT(MONSTER_HUNTER " 3rd", "Nakagawa Recomp - " MONSTER_HUNTER " 3rd");
    EXPECT("Ast\xc3", "Nakagawa Recomp - Ast");               /* cut in the middle of a letter */
    EXPECT("Ast\xc3 2", "Nakagawa Recomp - Ast 2");
    EXPECT("\xe3\x83\xa2\xe3\x83", "Nakagawa Recomp - \xe3\x83\xa2");
    EXPECT("bad\xff\xfe" "ok", "Nakagawa Recomp - badok");
    EXPECT("a\xc0\xaf" "b", "Nakagawa Recomp - ab");           /* overlong */
    EXPECT("a\xed\xa0\x80" "b", "Nakagawa Recomp - ab");       /* surrogate */
    EXPECT("a\xe3\x82", "Nakagawa Recomp - a");                /* truncated */
    EXPECT("a\xc2\x85" "b", "Nakagawa Recomp - ab");           /* C1 control */
    char big[400]; memset(big, 'x', sizeof big - 1); big[sizeof big - 1] = 0;
    char o[SR_WINDOW_TITLE_CAP]; size_t n = sr_window_title_format(big, o, sizeof o);
    if (n != strlen("Nakagawa Recomp - ") + SR_WINDOW_TITLE_GAME_MAX || strlen(o) != n) { puts("FAIL bound"); fails++; }
    memset(big, 0, sizeof big);                                /* multibyte never split at the bound */
    for (int i = 0; i < 60; i++) memcpy(big + i * 3, "\xe3\x82\xb2", 3);
    sr_window_title_format(big, o, sizeof o);
    if (sr_window_title_utf8_len((const unsigned char *)o + strlen(o) - 3) != 3) { puts("FAIL split"); fails++; }
    EXPECT_ENV("Ast\xc3\xa9rix", "Ast\xc3\xa9rix");
    EXPECT_ENV("  A\n B", "A B");
    EXPECT_ENV(NULL, "");
    if (env_reads != 2 || env_frees != 2) {
        printf("FAIL %d title(s) read, %d freed\n", env_reads, env_frees); fails++;
    }
    char tiny[8]; sr_window_title_format("abc", tiny, sizeof tiny);
    if (strcmp(tiny, "Nakagaw")) { puts("FAIL tiny"); fails++; }
    return fails;
}
'''


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestAssetIndexSelftestC(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        assert CC is not None
        cls.tmp = tempfile.mkdtemp(prefix="asset_index_")
        cls.exe = os.path.join(cls.tmp, "asset_index_selftest.exe")
        result = subprocess.run(
            [
                CC,
                "-std=c11",
                "-O0",
                "-Wall",
                "-Wextra",
                "-Werror",
                f"-I{ROOT / 'src' / 'rt'}",
                "-o",
                cls.exe,
                str(SELFTEST_C),
            ],
            capture_output=True,
            text=True,
        )
        if result.returncode != 0:
            raise AssertionError("asset_index_selftest.c did not compile:\n" + result.stderr)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def test_short_and_long_host_paths_have_identical_lookup(self):
        result = subprocess.run([self.exe], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("asset index selftest: OK", result.stdout)

    def test_host_filesystem_accepts_the_long_path_fixture(self):
        """The host filesystem and UCRT accept the short and >512-byte fixture roots.

        This checks the fixture and the platform, not the runtime: the inventory is
        Python's ``rglob`` and the Windows step is a bare UCRT ``_wfopen``, so the
        runtime's own directory walk (``data_walk`` in src/rt/hle_data.c) does not
        run here, and ``test_short_and_long_host_paths_have_identical_lookup``
        builds its long-root index in memory. Windows receives an explicit
        ``\\\\?\\`` prefix so the platform whose path handling matters is not
        silently skipped.
        """
        with tempfile.TemporaryDirectory(prefix="asset_tree_") as tmp:
            base = Path(tmp)
            if os.name == "nt":
                base = Path("\\\\?\\" + os.path.abspath(os.fspath(base)))
                if not os.fspath(base).startswith("\\\\?\\"):
                    # mingw/MSYS2 CPython builds render every path with
                    # forward slashes, so pathlib rewrites the verbatim root
                    # to "//?/".  The prefix precondition of this wide-path
                    # check cannot hold on that runtime; skip with the exact
                    # reason instead of asserting a rendering it never yields.
                    self.skipTest(
                        "interpreter renders verbatim paths without the "
                        f"\\\\?\\ prefix ({os.fspath(base)!r} via {sys.executable}); "
                        "the wide-path precondition cannot be asserted here"
                    )
                self.assertTrue(os.fspath(base).startswith("\\\\?\\"))
            short_root = base / "short"
            long_root = base / ("long_" + "x" * 32)
            relative = Path("locale") / "archive.xb.d" / "data" / "menu" / "text"
            for root in (short_root, long_root):
                target = root / relative
                target.mkdir(parents=True)
                (target / "common.to").write_bytes(b"common")
                (target / "other.to").write_bytes(b"other")
            # Add enough nested components to cross both historical limits while
            # keeping every individual component legal on common filesystems.
            deep_relative = Path()
            for i in range(28):
                deep_relative = deep_relative / (f"segment_{i:02d}_" + "y" * 16)
            deep = long_root / deep_relative
            deep.mkdir(parents=True)
            (deep / "deep.to").write_bytes(b"deep")
            short_file = short_root / relative / "common.to"
            long_file = long_root / deep_relative / "deep.to"
            self.assertLess(len(os.fspath(short_file)), 260)
            self.assertGreater(len(os.fspath(long_file)), 512)
            if os.name == "nt":
                # The production PGF/data paths use _wfopen.  Exercise the
                # same UCRT entry point against the >512-character fixture.
                import ctypes

                ucrt = ctypes.CDLL("ucrtbase.dll")
                wfopen = ucrt._wfopen
                wfopen.argtypes = [ctypes.c_wchar_p, ctypes.c_wchar_p]
                wfopen.restype = ctypes.c_void_p
                fclose = ucrt.fclose
                fclose.argtypes = [ctypes.c_void_p]
                fclose.restype = ctypes.c_int
                stream = wfopen(os.fspath(long_file), "rb")
                self.assertTrue(stream)
                self.assertEqual(fclose(stream), 0)

            def inventory(root):
                return {
                    path.relative_to(root).as_posix(): path.read_bytes()
                    for path in root.rglob("*")
                    if path.is_file()
                }

            short_inventory = inventory(short_root)
            long_inventory = inventory(long_root)
            expected_common = {
                "locale/archive.xb.d/data/menu/text/common.to": b"common",
                "locale/archive.xb.d/data/menu/text/other.to": b"other",
            }
            self.assertEqual(short_inventory, expected_common)
            self.assertEqual(
                {key: value for key, value in long_inventory.items() if key in expected_common},
                expected_common,
            )
            self.assertEqual(long_inventory[(deep_relative / "deep.to").as_posix()], b"deep")


class TestProjectFontBuildWiring(unittest.TestCase):
    def test_makefile_uses_one_rule_family_for_all_project_slots(self):
        makefile = read_makefile(ROOT)
        self.assertIn("define PROJECT_FONT_RULE", makefile)
        self.assertIn("PROJECT_FONT_RULE,korean,", makefile)
        # #2005: one Latin face per console Latin index, through the same rule family.
        self.assertIn("$(call PROJECT_FONT_RULE,", makefile)
        self.assertIn("PROJECT_LATIN_FACE_RULE,0,latin,nkltn.pgf,", makefile)
        self.assertIn("PROJECT_LATIN_FACE_RULE,8,latin-small,nkltns.pgf,", makefile)
        # #2005: the Japanese font has its own rule, because it reads a second (fallback) font.
        self.assertIn("$(PROJECT_FONT_GENERATED_DIR)/nkjpn.pgf:", makefile)
        styles = tuple(f"latin-{i}" for i in (1, 2, 3, 4, 5, 6, 7, 9, 10, 11, 12, 13, 14, 15))
        for target in ("japanese", "latin", "latin-small", "korean", *styles):
            self.assertIn(f"project-{target}-font", makefile)
        self.assertIn("project-fonts: $(PROJECT_FONT_SLOT_TARGETS)", makefile)
        self.assertIn("compile: | project-fonts", makefile)


class TestProjectFontPackageContents(unittest.TestCase):
    """#1300: the package's font folder holds what the player's slots use and nothing else, and the
    notices name every source font a shipped font draws from, and no other.

    The release stages ``bin/font`` with ``tools/copy_build_assets.ps1 -ExcludeOptionalFonts``
    (``.github/workflows/provenance-attestation.yml``), which copies exactly the names of its list;
    ``font/README.md`` and the pinned source fonts are not copied."""

    @staticmethod
    def _staged() -> list[str]:
        script = (ROOT / "tools" / "copy_build_assets.ps1").read_text(encoding="utf-8")
        block = script.split("foreach ($name in @(", 1)[1].split("))", 1)[0]
        return re.findall(r"'([^']+)'", block)

    @staticmethod
    def _variable(makefile: str, name: str) -> str:
        match = re.search(rf"^{name} := (.+)$", makefile, re.MULTILINE)
        assert match is not None, name
        return match.group(1).strip().replace("$(UI_FONTS)", "assets/fonts/ui")  # what it is in a checkout

    def _slot_sources(self) -> dict[str, list[str]]:
        """Each generated PGF and the source font files the Makefile converts into it, fallback first-class."""
        makefile = read_makefile(ROOT)
        folders = {"$(LIBERATION)": self._variable(makefile, "LIBERATION"),
                   "$(GEIST)": self._variable(makefile, "GEIST")}
        sources: dict[str, list[str]] = {}
        for output, group in re.findall(r"PROJECT_LATIN_FACE_RULE,\d+,[\w-]+,(nk\w+\.pgf),(\d+),", makefile):
            folder = folders[self._variable(makefile, f"PROJECT_LATIN_{group}_DIR")]
            files = [f"{folder}/{self._variable(makefile, f'PROJECT_LATIN_{group}_FACE')}.ttf"]
            if re.search(rf"^PROJECT_LATIN_{group}_FALLBACK := ", makefile, re.MULTILINE):
                files.append(f"{folders['$(LIBERATION)']}/{self._variable(makefile, f'PROJECT_LATIN_{group}_FALLBACK')}.ttf")
            sources[output] = files
        sources["nkjpn.pgf"] = [f"{self._variable(makefile, 'NOTO_SANS_JP')}/NotoSansJP-Regular.ttf",
                                "tests/fixtures/fonts/mplus1p/MPLUS1p-Regular.ttf"]
        korean = re.search(r"PROJECT_FONT_RULE,korean,(nk\w+\.pgf),([^,]+\.ttf),", makefile)
        assert korean is not None
        sources[korean.group(1)] = [korean.group(2)]
        return sources

    def test_the_package_ships_each_slot_font_with_its_manifest_and_licence_and_nothing_else(self):
        sources = self._slot_sources()
        # The runtime's eighteen slot files (src/core/nk_font.c and nk_font_slots.h).
        runtime = (ROOT / "src" / "core" / "nk_font.c").read_text(encoding="utf-8")
        slots = (ROOT / "src" / "core" / "nk_font_slots.h").read_text(encoding="utf-8")
        named = set(re.findall(r'"(nk\w+\.pgf)"', runtime)) | set(re.findall(r'"(nk\w+\.pgf)"', slots))
        self.assertEqual(set(sources), named)
        self.assertEqual(len(sources), 18)
        expected = {f"{Path(name).stem}{suffix}" for name in sources for suffix in (".pgf", ".json", "-OFL.txt")}
        staged = self._staged()
        self.assertEqual(len(staged), len(set(staged)), "a name is staged twice")
        self.assertEqual(set(staged), expected)

    def test_the_notices_name_exactly_the_sources_of_the_shipped_fonts(self):
        used = {Path(path).parent.as_posix() for files in self._slot_sources().values() for path in files}
        notice = (ROOT / "NOTICE.md").read_text(encoding="utf-8")
        entry = notice.split("**Stand-in PSP font sources", 1)[1].split("\n- **", 1)[0]
        named = set(re.findall(r"`((?:tests/fixtures/fonts|assets/fonts/ui)/[\w-]+)/`", entry))
        # Noto Sans JP is the project UI font, credited under "Project UI fonts" in NOTICE.md.
        self.assertEqual(named | {"assets/fonts/ui/noto-sans-jp"}, used)
        ui_fonts = {item["file"]: item["family"] for item in json.loads(
            (ROOT / "assets" / "fonts" / "ui" / "manifest.json").read_text(encoding="utf-8"))["fonts"]}
        for files in self._slot_sources().values():
            for path in files:
                if path in ui_fonts and not path.startswith("assets/fonts/ui/noto-sans-jp/"):
                    # A shipped UI font (Geist): its record is the UI font list.
                    self.assertIn(ui_fonts[path], entry, f"NOTICE.md names {ui_fonts[path]}, a source of a shipped font")
                    continue
                pin = Path(path).with_suffix(".pin.json")
                if not (ROOT / pin).is_file():
                    pin = Path(path).parent / "PIN.json"
                if not (ROOT / pin).is_file():
                    continue  # Noto Sans JP: its pin is tests/fixtures/fonts/notosansjp/PIN.json.
                family = json.loads((ROOT / pin).read_text(encoding="utf-8"))["family"]
                family = {"M PLUS 1p": "M+ 1p"}.get(family, family)
                self.assertIn(family, entry, f"NOTICE.md names {family}, a source of a shipped font")

    def test_a_font_drawn_from_two_sources_ships_both_licences(self):
        makefile = read_makefile(ROOT)
        rule = makefile.split("define PROJECT_FALLBACK_FONT_RULE", 1)[1].split("endef", 1)[0]
        # The licence copy is the first source's licence text and then the fallback's.
        self.assertIn('--licence "$(5)" --fallback-licence "$(12)" --licence-names "$(13)" "$(14)"', rule)
        self.assertIn("$(LIBERATION)/OFL.txt,Geist,Liberation Sans)", makefile)
        japanese = makefile.split("$(PROJECT_FONT_GENERATED_DIR)/nkjpn.pgf:", 1)[1].split("\n$(eval", 1)[0]
        self.assertIn('--licence "$(NOTO_SANS_JP)/OFL.txt" --fallback-licence tests/fixtures/fonts/mplus1p/OFL.txt '
                      '--licence-names "Noto Sans JP" "M PLUS 1p"', japanese)


@unittest.skipUnless(MAKE, "GNU Make is required")
class TestProjectFontInterruptedBuild(unittest.TestCase):
    """#5695: a build stopped while the shared fonts are made leaves a folder the next build completes.

    Both rules run for a font of two characters (``probe.mk``), with the real converter."""

    FONTS = "tests/fixtures/fonts"
    PROBES = {
        "nkone": f"$(eval $(call PROJECT_FONT_RULE,one,nkone.pgf,{FONTS}/gowundodum/GowunDodum-Regular.ttf,"
                 f"{FONTS}/gowundodum/PIN.json,{FONTS}/gowundodum/OFL.txt,--codes 0x41-0x42,Nakagawa Open Probe,"
                 "--ppem 10,Regular))\n",
        "nktwo": "$(eval $(call PROJECT_FALLBACK_FONT_RULE,two,nktwo.pgf,$(GEIST)/Geist-Regular.ttf,"
                 "$(PROJECT_LATIN_0_PIN),$(GEIST)/OFL.txt,--codes 0x113-0x114,Nakagawa Open Probe,--ppem 10,Regular,"
                 "$(LIBERATION)/LiberationSans-Regular.ttf,$(LIBERATION)/LiberationSans-Regular.pin.json,"
                 "$(LIBERATION)/OFL.txt,Geist,Liberation Sans))\n",
    }
    #: The licence text beside each font: its source's own, or both under their fonts' names.
    LICENCES = {
        "nkone": (("", "tests/fixtures/fonts/gowundodum/OFL.txt"),),
        "nktwo": (("Geist:\n\n", "assets/fonts/ui/geist/OFL.txt"),
                  ("\n\nLiberation Sans (the characters Geist lacks):\n\n", "tests/fixtures/fonts/liberation/OFL.txt")),
    }
    #: Runs the converter and ends the process, as a killed build does, at the n-th rename: argv[1]
    #: is n, argv[2] is whether that rename still happens.
    STOPPER = (
        "import os, runpy, sys\n"
        "left, after, rename = int(sys.argv[1]), sys.argv[2] == 'after', os.replace\n"
        "def stop(source, target):\n"
        "    global left\n"
        "    left -= 1\n"
        "    if left or after:\n"
        "        rename(source, target)\n"
        "    if not left:\n"
        "        os._exit(9)\n"
        "os.replace = stop\n"
        "sys.argv = sys.argv[3:]\n"
        "runpy.run_path(sys.argv[0], run_name='__main__')\n"
    )

    def setUp(self) -> None:
        folder = tempfile.TemporaryDirectory(prefix="project-font-stop-")
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.fonts = self.root / "project-font"
        (self.root / "probe.mk").write_text("".join(self.PROBES.values()), encoding="utf-8")

    def _make(self, *arguments: str) -> str:
        result = subprocess.run(
            [str(MAKE), "--no-print-directory", "-f", "Makefile", "-f", (self.root / "probe.mk").as_posix(),
             "NK_INFO_ONLY=1", "GAME_NAME=probe", f"PYTHON={Path(sys.executable).as_posix()}",
             f"BUILD_ROOT={self.root.as_posix()}", *arguments],
            cwd=ROOT, capture_output=True, text=True, check=False)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result.stdout

    def _files(self) -> dict[str, bytes]:
        return {path.name: path.read_bytes() for path in self.fonts.iterdir() if path.suffix != ".tmp"}

    def test_a_build_stopped_at_any_step_is_completed_by_the_next(self) -> None:
        for stem in self.PROBES:
            target = f"project-{stem[2:]}-font"
            command = next(shlex.split(line) for line in self._make("-n", target).splitlines()
                           if "tools/ttf2pgf.py" in line)
            self._make(target)
            whole = self._files()
            self.assertEqual(set(whole), {f"{stem}.pgf", f"{stem}.json", f"{stem}-OFL.txt"})
            self.assertEqual(
                whole[f"{stem}-OFL.txt"],
                "".join(head + (ROOT / text).read_text(encoding="utf-8")
                        for head, text in self.LICENCES[stem]).encode())
            # Stopped before anything is written, before and after each of the three renames, first in
            # an empty folder and then over a font an older version left without its licence text.
            for old_font in (False, True):
                for step in (1, 2, 3):
                    for moment in ("before", "after"):
                        with self.subTest(font=stem, step=step, moment=moment, old_font=old_font):
                            shutil.rmtree(self.fonts)
                            self.fonts.mkdir()
                            if old_font:
                                (self.fonts / f"{stem}.pgf").write_bytes(whole[f"{stem}.pgf"][:100])
                            stopped = subprocess.run(
                                [command[0], "-c", self.STOPPER, str(step), moment, *command[1:]],
                                cwd=ROOT, capture_output=True, text=True, check=False)
                            self.assertEqual(stopped.returncode, 9, stopped.stdout + stopped.stderr)
                            left = self._files()
                            if f"{stem}.pgf" in left:
                                self.assertEqual(left, whole, "the font is there before all its files are")
                            self._make(target)
                            self.assertEqual(self._files(), whole)
            shutil.rmtree(self.fonts)

    def test_only_a_font_without_its_companions_is_made_again(self) -> None:
        """What v0.0.4 left when it was stopped, for each of the 18 fonts: Make had nothing to do."""
        self.fonts.mkdir()
        outputs = TestProjectFontAssetCopy.OUTPUTS
        for name in outputs:
            (self.fonts / name).write_bytes(b"made")

        def remade() -> list[str]:
            return re.findall(r"tools/ttf2pgf\.py \S*/(nk\w+)\.pgf", self._make("-n", "project-fonts").replace('"', ""))

        self.assertEqual(remade(), [])
        for missing in (".json", "-OFL.txt"):
            lost = [name for name in outputs if name.endswith(missing)]
            # Half of the fonts at a time: the others must stay as they are.
            for names in (lost[::2], lost[1::2]):
                with self.subTest(missing=missing, fonts=names):
                    for name in names:
                        (self.fonts / name).unlink()
                    self.assertEqual(sorted(remade()), sorted(name.removesuffix(missing) for name in names))
                    for name in names:
                        (self.fonts / name).write_bytes(b"made")


@unittest.skipUnless(POWERSHELL, "PowerShell is required to exercise tools/copy_build_assets.ps1")
class TestProjectFontAssetCopy(unittest.TestCase):
    OUTPUTS = (
        "nkjpn.pgf", "nkjpn.json", "nkjpn-OFL.txt",
        "nkltn.pgf", "nkltn.json", "nkltn-OFL.txt",
        "nkltns.pgf", "nkltns.json", "nkltns-OFL.txt",
        "nkltn1.pgf", "nkltn1.json", "nkltn1-OFL.txt",
        "nkltn2.pgf", "nkltn2.json", "nkltn2-OFL.txt",
        "nkltn3.pgf", "nkltn3.json", "nkltn3-OFL.txt",
        "nkltn4.pgf", "nkltn4.json", "nkltn4-OFL.txt",
        "nkltn5.pgf", "nkltn5.json", "nkltn5-OFL.txt",
        "nkltn6.pgf", "nkltn6.json", "nkltn6-OFL.txt",
        "nkltn7.pgf", "nkltn7.json", "nkltn7-OFL.txt",
        "nkltn9.pgf", "nkltn9.json", "nkltn9-OFL.txt",
        "nkltn10.pgf", "nkltn10.json", "nkltn10-OFL.txt",
        "nkltn11.pgf", "nkltn11.json", "nkltn11-OFL.txt",
        "nkltn12.pgf", "nkltn12.json", "nkltn12-OFL.txt",
        "nkltn13.pgf", "nkltn13.json", "nkltn13-OFL.txt",
        "nkltn14.pgf", "nkltn14.json", "nkltn14-OFL.txt",
        "nkltn15.pgf", "nkltn15.json", "nkltn15-OFL.txt",
        "nkkr.pgf", "nkkr.json", "nkkr-OFL.txt",
    )

    def _run_copy(
        self,
        build_dir: Path,
        env: dict[str, str] | None = None,
    ) -> subprocess.CompletedProcess[str]:
        assert POWERSHELL is not None
        return subprocess.run(
            [POWERSHELL, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File",
             str(ROOT / "tools" / "copy_build_assets.ps1"), "-BuildDir", str(build_dir),
             "-ExcludeOptionalFonts"],
            cwd=build_dir.parent,
            env=env,
            capture_output=True,
            text=True,
            check=False,
        )

    def test_all_project_slot_outputs_are_staged_with_their_own_licence(self):
        with tempfile.TemporaryDirectory(prefix="project-font-assets-") as tmp:
            build = Path(tmp) / "build"
            generated = build / "project-font"
            generated.mkdir(parents=True)
            expected = {}
            for name in self.OUTPUTS:
                content = f"synthetic project asset: {name}\n".encode("ascii")
                (generated / name).write_bytes(content)
                expected[name] = content
            result = self._run_copy(build)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            runtime = build / "font"
            self.assertEqual(
                {name: (runtime / name).read_bytes() for name in self.OUTPUTS},
                expected,
            )

    def test_the_script_stages_exactly_the_outputs(self):
        script = (ROOT / "tools" / "copy_build_assets.ps1").read_text(encoding="utf-8")
        self.assertEqual(sorted(re.findall(r"'(nk\w+(?:\.pgf|\.json|-OFL\.txt))'", script)),
                         sorted(self.OUTPUTS))

    def test_explicit_msys_path_supplies_sdl3_when_gcc_is_not_on_path(self):
        with tempfile.TemporaryDirectory(prefix="project-font-msys-path-") as tmp:
            root = Path(tmp)
            build = root / "build"
            generated = build / "project-font"
            generated.mkdir(parents=True)
            for name in self.OUTPUTS:
                (generated / name).write_bytes(f"synthetic project asset: {name}\n".encode("ascii"))

            msys_bin = root / "custom-ucrt64" / "bin"
            msys_bin.mkdir(parents=True)
            sdl = msys_bin / "SDL3.dll"
            sdl.write_bytes(synthetic_pe("synthetic SDL3 runtime"))
            env = os.environ.copy()
            env["MSYS_PATH"] = str(msys_bin)
            env["PATH"] = os.pathsep.join([str(root / "empty-path"), self._interpreter_path_entry(root)])

            result = self._run_copy(build, env)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual((build / "SDL3.dll").read_bytes(), sdl.read_bytes())

    @unittest.skipUnless(os.name == "nt", "the Windows staging route copies DLLs")
    def test_gcc_on_path_wins_over_a_stale_msys_path(self):
        with tempfile.TemporaryDirectory(prefix="project-font-gcc-first-") as tmp:
            root = Path(tmp)
            build = root / "build"
            generated = build / "project-font"
            generated.mkdir(parents=True)
            for name in self.OUTPUTS:
                (generated / name).write_bytes(f"synthetic project asset: {name}\n".encode("ascii"))
            gcc_bin = root / "gcc-bin"
            gcc_bin.mkdir()
            (gcc_bin / "gcc.exe").write_bytes(b"synthetic executable path marker")
            sdl = gcc_bin / "SDL3.dll"
            sdl.write_bytes(synthetic_pe("synthetic SDL3 runtime"))
            stale = root / "stale-msys" / "bin"
            stale.mkdir(parents=True)
            env = os.environ.copy()
            env["MSYS_PATH"] = str(stale)
            env["PATH"] = os.pathsep.join([str(gcc_bin), self._interpreter_path_entry(root)])

            result = self._run_copy(build, env)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual((build / "SDL3.dll").read_bytes(), sdl.read_bytes())

    def _generated_fonts(self, build: Path) -> None:
        generated = build / "project-font"
        generated.mkdir(parents=True)
        for name in self.OUTPUTS:
            (generated / name).write_bytes(f"synthetic project asset: {name}\n".encode("ascii"))

    @staticmethod
    def _interpreter_path_entry(root: Path) -> str:
        """The PATH entry that lets the copy script find ``python``.

        Normally the interpreter's own folder. MSYS2's Python lives in the UCRT64 toolchain's bin, which
        holds gcc and the real SDL3.dll, so that folder would defeat every "no toolchain on PATH" case;
        there a folder holding only a ``python.cmd`` that runs the interpreter stands in.
        """
        folder = Path(sys.executable).parent
        if not (folder / "gcc.exe").exists():
            return str(folder)
        shim = root / "python-on-path"
        shim.mkdir(exist_ok=True)
        (shim / "python.cmd").write_text(f'@"{sys.executable}" %*\r\n', encoding="ascii")
        return str(shim)

    @staticmethod
    def _path_only_environment(root: Path, *path_dirs: Path) -> dict[str, str]:
        """The copy script's environment: ``path_dirs`` and Python alone on PATH, and no MSYS_PATH.

        The copy then finds each DLL only where the test put it. The notice generator the copy
        runs still records every copied MSYS2 runtime's exact package version, read from the
        MSYS2 toolchain this test process resolves (``MINGW_PREFIX`` names it), as a package
        build in that environment does. Without it the generator fell back to C:/msys64/ucrt64,
        which on a hosted runner is not the job's MSYS2 and holds no record of those packages.
        """
        env = os.environ.copy()
        env.pop("MSYS_PATH", None)
        env.pop("MINGW_PREFIX", None)
        toolchain = package_notices.resolve_toolchain_root()
        if toolchain is not None:
            env["MINGW_PREFIX"] = str(toolchain)
        env["PATH"] = os.pathsep.join(
            [*(str(path) for path in path_dirs), TestProjectFontAssetCopy._interpreter_path_entry(root)])
        return env

    @staticmethod
    def _toolchain(root: Path, imports: dict[str, str]) -> Path:
        """A synthetic toolchain bin directory whose objdump reports ``imports`` (binary -> DLL)."""
        gcc_bin = root / "gcc-bin"
        gcc_bin.mkdir()
        (gcc_bin / "gcc.exe").write_bytes(b"synthetic executable path marker")
        lines = ["@echo off"] + [f'if /i "%~nx2"=="{binary}" echo \tDLL Name: {dll}'
                                 for binary, dll in imports.items()]
        (gcc_bin / "objdump.cmd").write_text("\r\n".join(lines) + "\r\n", encoding="ascii")
        return gcc_bin

    def test_a_failed_font_copy_stops_the_script(self):
        with tempfile.TemporaryDirectory(prefix="project-font-copy-fails-") as tmp:
            build = Path(tmp) / "build"
            self._generated_fonts(build)
            # A directory where a font file belongs makes that one copy fail.
            blocker = build / "font" / "nkjpn.pgf"
            blocker.mkdir(parents=True)
            (blocker / "keep").write_bytes(b"synthetic\n")
            result = self._run_copy(build)
            self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("nkjpn.pgf", result.stdout + result.stderr)

    @unittest.skipUnless(os.name == "nt", "the Windows staging route copies DLLs")
    def test_sdl3_import_closure_is_staged_by_the_copy_itself(self):
        # SDL3.dll imports libiconv-2.dll. The gcc here has no share/licenses beside it, so the
        # notice generator's own import copy cannot be what stages it.
        with tempfile.TemporaryDirectory(prefix="project-font-sdl-closure-") as tmp:
            root = Path(tmp)
            build = root / "build"
            self._generated_fonts(build)
            gcc_bin = self._toolchain(root, {"SDL3.dll": "libiconv-2.dll"})
            (gcc_bin / "SDL3.dll").write_bytes(synthetic_pe("synthetic SDL3 runtime"))
            iconv = gcc_bin / "libiconv-2.dll"
            iconv.write_bytes(synthetic_pe("synthetic libiconv runtime"))
            env = self._path_only_environment(root, gcc_bin)

            result = self._run_copy(build, env)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual((build / "libiconv-2.dll").read_bytes(), iconv.read_bytes())

    @unittest.skipUnless(os.name == "nt", "the Windows staging route copies DLLs")
    def test_a_stale_staged_runtime_dll_is_refreshed_with_its_imports(self):
        with tempfile.TemporaryDirectory(prefix="project-font-stale-dll-") as tmp:
            root = Path(tmp)
            build = root / "build"
            self._generated_fonts(build)
            (build / "game.exe").write_bytes(synthetic_pe("synthetic game executable"))
            (build / "libstdc++-6.dll").write_bytes(synthetic_pe("runtime from an older toolchain"))
            gcc_bin = self._toolchain(root, {"game.exe": "libstdc++-6.dll",
                                             "libstdc++-6.dll": "libgcc_s_seh-1.dll"})
            current = gcc_bin / "libstdc++-6.dll"
            current.write_bytes(synthetic_pe("runtime from the current toolchain"))
            libgcc = gcc_bin / "libgcc_s_seh-1.dll"
            libgcc.write_bytes(synthetic_pe("synthetic libgcc runtime"))
            env = self._path_only_environment(root, gcc_bin)

            result = self._run_copy(build, env)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual((build / "libstdc++-6.dll").read_bytes(), current.read_bytes())
            self.assertEqual((build / "libgcc_s_seh-1.dll").read_bytes(), libgcc.read_bytes())

    @unittest.skipUnless(os.name == "nt" and POWERSHELL and Path(POWERSHELL).stem.lower() == "powershell",
                         "the build runs the copy with Windows PowerShell only on Windows")
    def test_a_powershell_7_module_path_does_not_stop_the_runtime_dll_refresh(self):
        # A build started from PowerShell 7 hands its PSModulePath to the Windows PowerShell 5.1 that
        # runs the copy. 5.1 then loads PowerShell 7's Microsoft.PowerShell.Utility manifest in place
        # of its own. That manifest names only the compiled cmdlet assembly, which 5.1 resolves to its
        # own copy, so compiled cmdlets such as Select-String keep working while the script functions
        # of 5.1's module, Get-FileHash among them, are never defined (#3409). The stand-in manifest
        # has the same shape.
        with tempfile.TemporaryDirectory(prefix="project-font-ps7-modules-") as tmp:
            root = Path(tmp)
            build = root / "build"
            self._generated_fonts(build)
            (build / "game.exe").write_bytes(synthetic_pe("synthetic game executable"))
            # Same length as the current DLL, so only the bytes tell the two apart.
            (build / "libstdc++-6.dll").write_bytes(synthetic_pe("runtime from toolchain A"))
            gcc_bin = self._toolchain(root, {"game.exe": "libstdc++-6.dll",
                                             "libstdc++-6.dll": "libgcc_s_seh-1.dll"})
            current = gcc_bin / "libstdc++-6.dll"
            current.write_bytes(synthetic_pe("runtime from toolchain B"))
            libgcc = gcc_bin / "libgcc_s_seh-1.dll"
            libgcc.write_bytes(synthetic_pe("synthetic libgcc runtime"))
            staged_libgcc = build / "libgcc_s_seh-1.dll"
            staged_libgcc.write_bytes(libgcc.read_bytes())
            os.utime(staged_libgcc, (1_000_000_000, 1_000_000_000))
            # A hidden staged DLL is compared like any other.
            subprocess.run(["attrib", "+h", str(staged_libgcc)], check=True)
            utility = root / "powershell-7" / "Modules" / "Microsoft.PowerShell.Utility"
            utility.mkdir(parents=True)
            (utility / "Microsoft.PowerShell.Utility.psd1").write_text(
                "@{\n"
                "ModuleVersion = '7.0.0.0'\n"
                "CompatiblePSEditions = @('Core')\n"
                "NestedModules = @('Microsoft.PowerShell.Commands.Utility.dll')\n"
                "CmdletsToExport = @('Select-String', 'Get-FileHash')\n"
                "FunctionsToExport = @()\n"
                "}\n",
                encoding="ascii",
            )
            env = self._path_only_environment(root, gcc_bin)
            inherited = [env.pop(name) for name in list(env) if name.upper() == "PSMODULEPATH"]
            env["PSModulePath"] = os.pathsep.join([str(utility.parent), *inherited])

            result = self._run_copy(build, env)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual((build / "libstdc++-6.dll").read_bytes(), current.read_bytes())
            # A staged DLL that already matches the toolchain's is left alone, not copied again.
            self.assertEqual(staged_libgcc.read_bytes(), libgcc.read_bytes())
            self.assertEqual(staged_libgcc.stat().st_mtime, 1_000_000_000)

    @staticmethod
    def _compiler_cache_shim(root: Path) -> Path:
        """A directory holding only a ``gcc``, as a compiler cache's masquerade directory does."""
        shim = root / "compiler-cache" / "bin"
        shim.mkdir(parents=True)
        (shim / "gcc.exe").write_bytes(b"synthetic compiler-cache shim marker")
        return shim

    @unittest.skipUnless(os.name == "nt", "the Windows staging route copies DLLs")
    def test_a_compiler_cache_shim_first_on_path_does_not_hide_the_toolchain(self):
        # Hosted CI routes compiles through ccache: the first gcc on PATH is a link in a directory
        # that holds nothing else, and the compiler it runs is the next gcc on PATH. The runtime
        # DLLs and SDL3.dll are that toolchain's, not the shim directory's.
        with tempfile.TemporaryDirectory(prefix="project-font-cache-shim-") as tmp:
            root = Path(tmp)
            build = root / "build"
            self._generated_fonts(build)
            (build / "game.exe").write_bytes(synthetic_pe("synthetic game executable"))
            shim = self._compiler_cache_shim(root)
            gcc_bin = self._toolchain(root, {"SDL3.dll": "libiconv-2.dll",
                                             "game.exe": "libstdc++-6.dll"})
            sdl = gcc_bin / "SDL3.dll"
            sdl.write_bytes(synthetic_pe("synthetic SDL3 runtime"))
            iconv = gcc_bin / "libiconv-2.dll"
            iconv.write_bytes(synthetic_pe("synthetic libiconv runtime"))
            stdcxx = gcc_bin / "libstdc++-6.dll"
            stdcxx.write_bytes(synthetic_pe("synthetic libstdc++ runtime"))
            env = self._path_only_environment(root, shim, gcc_bin)

            result = self._run_copy(build, env)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual((build / "SDL3.dll").read_bytes(), sdl.read_bytes())
            self.assertEqual((build / "libiconv-2.dll").read_bytes(), iconv.read_bytes())
            self.assertEqual((build / "libstdc++-6.dll").read_bytes(), stdcxx.read_bytes())

    @unittest.skipUnless(os.name == "nt", "the Windows staging route copies DLLs")
    def test_an_import_no_toolchain_directory_holds_is_a_named_stop(self):
        # Skipping the shim must not turn the stop into a silent skip: with no gcc directory on
        # PATH holding the DLL, the script names the import and every directory it looked in.
        with tempfile.TemporaryDirectory(prefix="project-font-unresolved-dll-") as tmp:
            root = Path(tmp)
            build = root / "build"
            self._generated_fonts(build)
            (build / "SDL3.dll").write_bytes(synthetic_pe("synthetic SDL3 runtime"))
            shim = self._compiler_cache_shim(root)
            gcc_bin = self._toolchain(root, {"SDL3.dll": "libiconv-2.dll"})
            env = self._path_only_environment(root, shim, gcc_bin)

            result = self._run_copy(build, env)
            output = "".join((result.stdout + result.stderr).split())
            self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("RUNTIME_DLL_UNRESOLVED:SDL3.dllimportslibiconv-2.dll", output)
            for searched in (shim, gcc_bin):
                # The script prints native paths; MSYS2's Python prints a Path with forward slashes.
                self.assertIn("".join(str(searched).replace("/", "\\").split()), output)
            self.assertFalse((build / "libiconv-2.dll").exists())

    @unittest.skipUnless(os.name == "nt", "the Windows staging route copies DLLs")
    def test_the_first_toolchain_directory_holding_a_dll_supplies_it(self):
        # Two gcc directories on PATH both hold libiconv-2.dll: the earlier one on PATH supplies
        # it, as it did when only the first gcc's directory was read. A later directory is used
        # only for a file the earlier ones lack.
        with tempfile.TemporaryDirectory(prefix="project-font-two-holders-") as tmp:
            root = Path(tmp)
            build = root / "build"
            self._generated_fonts(build)
            (build / "SDL3.dll").write_bytes(synthetic_pe("synthetic SDL3 runtime"))
            first = self._compiler_cache_shim(root)
            (first / "libiconv-2.dll").write_bytes(synthetic_pe("synthetic libiconv runtime, first directory"))
            gcc_bin = self._toolchain(root, {"SDL3.dll": "libiconv-2.dll"})
            (gcc_bin / "libiconv-2.dll").write_bytes(synthetic_pe("synthetic libiconv runtime, later directory"))
            env = self._path_only_environment(root, first, gcc_bin)

            result = self._run_copy(build, env)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual((build / "libiconv-2.dll").read_bytes(),
                             (first / "libiconv-2.dll").read_bytes())

    def test_missing_project_slot_output_fails_by_name(self):
        with tempfile.TemporaryDirectory(prefix="project-font-missing-") as tmp:
            build = Path(tmp) / "build"
            generated = build / "project-font"
            generated.mkdir(parents=True)
            for name in self.OUTPUTS:
                if name != "nkkr.pgf":
                    (generated / name).write_bytes(b"synthetic\n")
            result = self._run_copy(build)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("PROJECT_FONT_OUTPUT_INCOMPLETE", result.stdout + result.stderr)
            self.assertIn("nkkr.pgf", result.stdout + result.stderr)

    def test_production_font_policy_has_distinct_configured_and_absent_roots(self):
        hle = hle_sources.text()
        self.assertIn("font_load: SR_FONTDIR is configured but is not a valid absolute path", hle)
        self.assertIn("font_load: no SR_FONTDIR and executable font root could not be resolved", hle)
        self.assertIn("pgf_open_w", hle)
        self.assertNotIn('pgf_open("font/', hle)

    def test_production_data_root_is_wide_and_configured(self):
        hle = hle_sources.text()
        # Title isolation (#308): generic HLE no longer infers a data root beside the executable; the
        # title manifest / launcher must configure SR_DATAROOT, and its absence is refused.
        self.assertNotIn("sr_wide_module_data_root(&root_wide)", hle)
        self.assertNotIn("host_data: executable-relative data root could not be resolved", hle)
        self.assertIn("host_data: extracted-data census requires a configured SR_DATAROOT", hle)
        self.assertIn("host_data: SR_DATAROOT is configured but is not a valid absolute path", hle)
        self.assertIn("sr_wide_env_alloc(L\"SR_DATAROOT\"", hle)
        self.assertIn("sr_wide_configured_root_wide_alloc(configured_root", hle)
        self.assertIn("sr_utf8_env_alloc(L\"SR_FSDIR\"", hle)
        self.assertIn("FindFirstFileW", hle)
        self.assertIn("FindNextFileW", hle)
        self.assertIn("data_walk_push", hle)
        self.assertIn("data_root_validate", hle)
        self.assertIn("sr_stream_size_u32", hle)
        self.assertIn("CreateFileW", hle)
        self.assertIn("host_data: indexed file readability check failed", hle)
        self.assertIn("host_data: indexed asset open failed", hle)
        self.assertIn("GetFullPathNameW", hle)
        self.assertNotIn("data_walk(child_host", hle)
        self.assertNotIn("FindFirstFileA", hle)
        self.assertNotIn("FindNextFileA", hle)

    def test_guest_key_localization_guard_bounds_short_paths(self):
        """Localization parsing must prove the fixed-width prefix exists first.

        ``guest_cstr`` initializes only through the terminator; indexing the
        remainder of a short path would inspect uninitialized stack bytes.

        The compare itself is spelled ``sr_vfs_strnicmp``, the project's own
        per-host case-insensitive compare (vfs_path.h maps it to ``_strnicmp``
        on Windows and ``strncasecmp`` elsewhere), so the same line compiles on
        every host. The pin is the bounds guard in front of the fixed-width
        compare, not one host's CRT spelling.
        """
        hle = hle_sources.text()
        self.assertIn(
            "if (guest_key_length >= 8u && sr_vfs_strnicmp(p, \"data_\", 5) == 0",
            hle,
        )

    def test_cold_census_preparation_precedes_guest_execution(self):
        """The cold extracted-data census must be prepared BEFORE guest execution.

        Pins, by source shape:
        1. driver.c calls sr_host_data_prepare() after entry validation and
           BEFORE gui_init / sched_init / the direct boot entry (dispatch_from_host);
        2. host_data_lookup consumes TERMINAL route states only -- it must not
           begin, resume, or await a census (no lazy construction), so a guest
           HLE lookup can never start the cold walk on the scheduler thread;
        3. the historical lazy trigger inside host_data_lookup stays gone.
        """
        driver = (ROOT / "src" / "rt" / "driver.c").read_text(encoding="utf-8")
        prepare_idx = driver.find("sr_host_data_prepare()")
        self.assertNotEqual(prepare_idx, -1,
                            "driver.c must call sr_host_data_prepare()")
        gui_idx = driver.find("gui_init(caption)")
        sched_idx = driver.find("sched_init(&s)")
        fn_idx = driver.find("dispatch_from_host(&s, entry);")
        boot_begin = driver.find("BOOT_EVENT phase=index_prepare_begin")
        self.assertNotEqual(boot_begin, -1,
                            "driver.c must announce index_prepare_begin")
        self.assertLess(boot_begin, prepare_idx,
                        "preparation is announced before it runs")
        for name, idx in (("gui_init", gui_idx), ("sched_init", sched_idx),
                          ("dispatch_from_host(&s, entry)", fn_idx)):
            self.assertNotEqual(idx, -1, f"driver.c anchor {name} missing")
            self.assertLess(prepare_idx, idx,
                            f"preparation must precede {name} (guest execution seam)")

        hle = hle_sources.text()
        lookup_idx = hle.find("const SrAssetIndexEntry *host_data_lookup")
        self.assertNotEqual(lookup_idx, -1)
        lookup_end = hle.find("\n}\n", lookup_idx)
        lookup_code = hle[lookup_idx:lookup_end]
        self.assertNotIn("sr_host_data_prepare(", lookup_code,
                         "host_data_lookup must never build or resume a census")
        self.assertNotIn("data_walk(", lookup_code,
                         "host_data_lookup must never enumerate")
        self.assertIn("SR_DATA_STATE_READY", lookup_code,
                      "host_data_lookup consumes terminal state only")
        self.assertIn("lookup refused before preparation reached a",
                      hle,
                      "a non-terminal observation fails closed with one bounded diagnostic")


class TestPosixAssetCopyStep(unittest.TestCase):
    """The ``compile`` recipe's own copy step (ASSET_COPY_STEP), as Make expands it.

    ``OS=`` clears Windows' own variable, so the Makefile derives a POSIX build on every host.
    """

    MAKE = shutil.which("mingw32-make") or shutil.which("make")
    OUTPUTS = TestProjectFontAssetCopy.OUTPUTS

    def setUp(self) -> None:
        if not self.MAKE:
            self.skipTest("GNU Make is required")
        folder = tempfile.TemporaryDirectory(prefix="project-font-posix-")
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.build = self.root / "title"

    def _make(self, recipe: str, *variables: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(self.MAKE), "--no-print-directory", "NK_INFO_ONLY=1", "GAME_NAME=probe",
             f"PYTHON={Path(sys.executable).as_posix()}", f"BUILD_ROOT={self.root.as_posix()}",
             f"BUILD_DIR={self.build.as_posix()}", *variables,
             "--eval", f"nkprobe: ; {recipe}", "nkprobe"],
            cwd=ROOT, capture_output=True, text=True, check=False)

    def _step(self, *variables: str) -> str:
        result = self._make("$(info STEP=[$(ASSET_COPY_STEP)])@echo done", *variables)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        match = re.search(r"STEP=\[(.*)\]", result.stdout)
        assert match is not None, result.stdout
        return match.group(1)

    def test_a_posix_build_copies_the_files_the_windows_step_copies(self):
        generated = (self.root / "project-font").as_posix()
        step = self._step("OS=", "HOST_KIND=Linux")
        self.assertEqual(sorted(re.findall(rf'"{re.escape(generated)}/([^"]+)"', step)),
                         sorted(self.OUTPUTS))
        self.assertTrue(step.endswith(f'"{self.build.as_posix()}/font/"'), step)

    def test_an_android_build_copies_nothing(self):
        # The APK unpacks its own copy of the fonts (android/app/build.gradle.kts).
        self.assertEqual(self._step("NK_TARGET=android"), "")

    @unittest.skipIf(os.name == "nt", "the POSIX step runs in a POSIX shell")
    def test_the_step_fills_font_beside_the_executable_or_fails_the_build(self):
        generated = self.root / "project-font"
        generated.mkdir()
        self.build.mkdir()
        for name in self.OUTPUTS:
            (generated / name).write_bytes(f"synthetic project asset: {name}\n".encode("ascii"))
        for run in ("first build", "rebuild"):
            with self.subTest(run=run):
                result = self._make("$(ASSET_COPY_STEP)")
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertEqual(
                    {path.name: path.read_bytes() for path in (self.build / "font").iterdir()},
                    {name: (generated / name).read_bytes() for name in self.OUTPUTS})
        (generated / "nkkr.pgf").unlink()
        result = self._make("$(ASSET_COPY_STEP)")
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("nkkr.pgf", result.stderr)


class PackagedFontSourceTests(unittest.TestCase):
    """A release package holds the player's font files once, in bin/ beside its source/ (#5987)."""

    def test_a_game_build_from_the_package_makes_the_checkouts_fonts(self):
        make = shutil.which("mingw32-make") or shutil.which("make")
        if make is None:
            self.skipTest("TOOLCHAIN_MISSING: no Make on PATH")
        with tempfile.TemporaryDirectory(prefix="nk-packaged-fonts-") as temporary:
            package = Path(temporary) / "a package"
            stage_install.export_source(ROOT, package / "source")
            for script in ("mk/housekeeping.mk", "mk/native_ui_tests.mk"):
                shutil.copyfile(ROOT / script, package / "source" / script)
            fonts = Path("assets") / "fonts" / "ui"
            shutil.copytree(package / "source" / fonts, package / "bin" / fonts)
            for font in (package / "source" / fonts).rglob("*.ttf"):
                font.unlink()
            # Setup keeps a modified old file. It must not select the obsolete source folder.
            (package / "source" / fonts / "geist/Geist-Regular.ttf").write_bytes(b"edited")
            (package / "source" / fonts / "manifest.json").write_bytes(b"edited")
            ui = subprocess.run([make, "-n", "SDL3_TTF_AVAILABLE=yes", "player-ui-tests"],
                                cwd=package / "source", capture_output=True, text=True)
            self.assertEqual(ui.returncode, 0, ui.stderr)
            self.assertIn("../bin/assets/fonts/ui/chakra-petch/ChakraPetch-SemiBold.ttf", ui.stdout)
            self.assertIn("../bin/assets/music/launcher/ChillLofi.ogg", ui.stdout)
            made: dict[str, dict[str, bytes]] = {}
            for name, root in (("checkout", ROOT), ("package", package / "source")):
                build = Path(temporary) / name
                command = [make, "--no-print-directory", f"PYTHON={Path(sys.executable).as_posix()}", "GAME_NAME=ci",
                           f"BUILD_ROOT={build.as_posix()}", f"BUILD_DIR={build.as_posix()}/ci"]
                result = subprocess.run([*command, "project-latin-font"], cwd=root, capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                made[name] = {path.name: path.read_bytes() for path in (build / "project-font").iterdir()}
                # The other fonts find their sources too, the Japanese one among them.
                dry = subprocess.run([*command, "-n", "project-fonts"], cwd=root, capture_output=True, text=True)
                self.assertEqual(dry.returncode, 0, dry.stdout + dry.stderr)
                self.assertIn("NotoSansJP-Regular.ttf", dry.stdout)
                self.assertEqual("../bin/assets/fonts/ui/" in dry.stdout, name == "package")
        self.assertEqual(sorted(made["package"]), ["nkltn-OFL.txt", "nkltn.json", "nkltn.pgf"])
        self.assertEqual(made["package"], made["checkout"])


class TestHleFontSpecTable(unittest.TestCase):
    """The sceFont shim keeps no font table of its own: it reads the measured slots and served headers."""

    def test_shim_reads_metadata_from_the_measured_registry_view(self):
        hle = hle_sources.text()
        # The removed per-index table held model values and hard-coded names; neither may return.
        self.assertNotIn("s_font_specs", hle)
        self.assertNotIn("SrFontSpec", hle)
        # Index map, numeric codes, sizes, resolutions and the name come from flash0's registry view.
        self.assertIn("sr_flash0_font_registry_info(", hle)
        self.assertIn("sr_flash0_font_registry_slot(", hle)
        # Font names reach guest memory only from the served file's header, never from a literal.
        for literal in ("Nakagawa Open Japanese", "Nakagawa Open Latin", "Nakagawa Open Korean"):
            self.assertNotIn(literal, hle)

    @unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler")
    def test_window_caption_format_and_sanitisation(self):
        """Caption is "Nakagawa Recomp - <title>"; no/blank title falls back to the plain name;
        control characters and malformed UTF-8 are stripped and the title is length-bounded."""
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "caption.c"
            exe = Path(td) / "caption.exe"
            src.write_text("#include <stdio.h>\n" + CAPTION_HARNESS, encoding="utf-8")
            subprocess.run([CC, "-Wall", "-Werror", "-I", str(ROOT / "src" / "rt"), str(src),
                            "-o", str(exe)], check=True)
            r = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout)

    def test_window_caption_wiring(self):
        """The launcher hands the title over as Unicode. The narrow getenv would give the PC's code
        page on Windows, whose bytes the sanitiser drops, so the caption and the pause menu both
        take sr_window_title_from_env's UTF-8 value (#5636; test_env_registry refuses a narrow read
        anywhere in the runtime, and test_native_driver_hardening checks the caption gui_init gets)."""
        gui = (ROOT / "src" / "rt" / "gui.c").read_text(encoding="utf-8")
        self.assertRegex(gui, r"\(void\)sr_window_title_from_env\(game_title, sizeof\(game_title\)\);\s+"
                              r"model\.title_name = game_title;")
        launch = (ROOT / "src" / "core" / "nk_launch.c").read_text(encoding="utf-8")
        self.assertIn('"SR_GAME_TITLE=%s", session->game_title', launch)
        self.assertIn('"%s", game->title_name', launch)


if __name__ == "__main__":
    unittest.main()
