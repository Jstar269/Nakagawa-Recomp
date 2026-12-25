# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors
"""Build for 3DS (#4000): finding devkitPro, the size refusals and the folder for the SD card.

The route tests run the real command and the real mk/lite_3ds.mk on a disc made here, with a
stand-in for devkitPro whose programs only write the files they are asked for. They show what the
route does around the compiler. That a real devkitARM accepts the code, and that a console runs
the result, are other checks.
"""

import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import nk_cli  # noqa: E402
from nk_core import n3ds_export  # noqa: E402
import test_iso_parity  # noqa: E402
import test_player_package_route as route  # noqa: E402
from title_codegen_plan import PackageRouteError  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
WINDOWS = os.name == "nt"
EXE = ".exe" if WINDOWS else ""
CC = shutil.which("gcc")
MAKE = shutil.which("mingw32-make" if WINDOWS else "make")
#: Folders with the POSIX tools of an MSYS2, for the stand-in's msys2/usr on Windows.
MSYS2_USR = (Path("C:/devkitPro/msys2/usr"), Path("C:/msys64/usr"))

#: Every program of the stand-in: it answers by the name it was started with.
STAND_IN_TOOL = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int copy_arguments(const char *path, int argc, char **argv) {
    FILE *out = fopen(path, "wb");
    if (!out) return 1;
    for (int i = 1; i < argc; ++i) fprintf(out, "%s\n", argv[i]);
    return fclose(out) != 0;
}

int main(int argc, char **argv) {
    const char *image = getenv("NK_TEST_3DS_IMAGE_BYTES");
    if (strstr(argv[0], "eabi-gcc")) {
        for (int i = 1; i < argc; ++i) {
            if (!strncmp(argv[i], "-print-file-name=", 17)) {
                char folder[4096];
                snprintf(folder, sizeof(folder), "%s", argv[0]);
                for (char *p = folder; *p; ++p) if (*p == '\\') *p = '/';
                *strrchr(folder, '/') = 0;
                printf("%s/%s\n", folder, argv[i] + 17);
                return 0;
            }
            if (!strcmp(argv[i], "-o")) return copy_arguments(argv[i + 1], argc, argv);
        }
        puts("stand-in-gcc 1.0");
        return 0;
    }
    if (strstr(argv[0], "eabi-nm")) {
        printf("00100000 T __start__\n%08lx B __end__\n", 0x100000UL + strtoul(image ? image : "4096", 0, 10));
        puts("00100010 T __sync_synchronize\n00100010 T __sync_synchronize_cp15dmb");
        return 0;
    }
    if (strstr(argv[0], "eabi-size")) {
        puts("   text\t   data\t    bss\t    dec\t    hex\tfilename\n   4096\t      0\t      0\t   4096\t   1000\tx");
        return 0;
    }
    if (strstr(argv[0], "eabi-readelf")) {
        puts("  Tag_CPU_arch: v6K\n  Tag_ARM_ISA_use: Yes\n  Tag_THUMB_ISA_use: Thumb-1\n"
             "  Tag_FP_arch: VFPv2\n  Tag_ABI_VFP_args: VFP registers");
        return 0;
    }
    if (strstr(argv[0], "smdhtool")) return copy_arguments(argv[argc - 1], argc, argv);
    if (strstr(argv[0], "3dsxtool")) return copy_arguments(argv[2], argc, argv);
    return 1;
}
"""


def write_files(folder: Path, names: list[str]) -> None:
    for name in names:
        path = folder / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b"x")


def stand_in_names(windows: bool) -> list[str]:
    exe = ".exe" if windows else ""
    names = [f"devkitARM/bin/arm-none-eabi-{name}{exe}" for name in ("gcc", "nm", "size", "readelf")]
    names += [f"tools/bin/{name}{exe}" for name in ("3dsxtool", "smdhtool")]
    names += ["libctru/include/3ds.h", "libctru/lib/libctru.a", "libctru/default_icon.png"]
    if windows:
        names += [f"msys2/usr/bin/{name}.exe" for name in n3ds_export._SHELL_TOOLS]
    return names


class TemporaryFolderCase(unittest.TestCase):
    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory(prefix="nk-n3ds-")
        self.addCleanup(temporary.cleanup)
        self.work = Path(temporary.name).resolve()
        self.sdl3 = self.work / "sdl3"
        write_files(self.sdl3, ["include/SDL3/SDL.h", "lib/libSDL3.a"])

    def refused(self, code: str) -> "unittest.case._AssertRaisesContext[n3ds_export.N3dsExportError]":
        return self.assertRaisesRegex(n3ds_export.N3dsExportError, f"^{code}: ")


class FindToolchainTests(TemporaryFolderCase):
    """The tools are found by folder; the computer's search path is neither used nor changed."""

    def setUp(self) -> None:
        super().setUp()
        self.devkitpro = self.work / "devkitPro"
        write_files(self.devkitpro, stand_in_names(windows=True))
        write_files(self.devkitpro, stand_in_names(windows=False))

    def find(self, environ: dict[str, str], default: Path | None = None,
             windows: bool = True) -> n3ds_export.Toolchain:
        return n3ds_export.find_toolchain(self.sdl3, environ, windows=windows,
                                          default=default or self.work / "nowhere")

    def test_the_folder_devkitpro_names_is_used(self) -> None:
        found = self.find({"DEVKITPRO": str(self.devkitpro), "PATH": os.environ["PATH"]},
                          windows=WINDOWS)
        self.assertEqual(found.devkitpro, self.devkitpro)

    def test_the_installers_own_value_on_windows_leads_to_its_folder(self) -> None:
        # The Windows installer sets this name, which only its own shell knows.
        found = self.find({"DEVKITPRO": "/opt/devkitpro"}, default=self.devkitpro)
        self.assertEqual(found.devkitpro, self.devkitpro)
        with self.refused("N3DS_DEVKITPRO_MISSING") as caught:
            self.find({"DEVKITPRO": "/opt/devkitpro"})
        self.assertNotIn("opt", str(caught.exception))

    def test_no_devkitpro_is_refused_with_the_folders_looked_at(self) -> None:
        with self.refused("N3DS_DEVKITPRO_MISSING") as caught:
            self.find({"DEVKITPRO": str(self.work / "gone")}, windows=WINDOWS)
        self.assertIn(str(self.work / "gone"), str(caught.exception))
        self.assertIn(str(self.work / "nowhere"), str(caught.exception))

    def test_a_missing_part_is_named(self) -> None:
        for name in ("devkitARM/bin/arm-none-eabi-gcc.exe", "tools/bin/3dsxtool.exe",
                     "libctru/lib/libctru.a", "msys2/usr/bin/awk.exe"):
            with self.subTest(name):
                (self.devkitpro / name).unlink()
                with self.refused("N3DS_DEVKITPRO_INCOMPLETE") as caught:
                    self.find({}, default=self.devkitpro)
                self.assertIn(name, str(caught.exception))
                write_files(self.devkitpro, [name])

    def test_sdl3_is_named_by_option_or_variable(self) -> None:
        with self.refused("N3DS_SDL3_MISSING"):
            n3ds_export.find_toolchain(None, {}, windows=True, default=self.devkitpro)
        found = n3ds_export.find_toolchain(
            None, {n3ds_export.SDL3_ENV: str(self.sdl3)}, windows=True, default=self.devkitpro)
        self.assertEqual(found.sdl3, self.sdl3)
        (self.sdl3 / "lib/libSDL3.a").unlink()
        with self.refused("N3DS_SDL3_MISSING") as caught:
            self.find({}, default=self.devkitpro)
        self.assertIn("lib/libSDL3.a", str(caught.exception))

    def test_only_the_child_gets_devkitpros_shell_first_on_its_path(self) -> None:
        shell = str(self.devkitpro / "msys2" / "usr" / "bin")
        for path in ("C:\\Windows", os.pathsep.join((shell, "C:\\Windows"))):
            with self.subTest(path):
                environ = {"DEVKITPRO": "/opt/devkitpro", "PATH": path, "MAKEFLAGS": "-j9", "CC": "cl"}
                before = dict(environ)
                child = n3ds_export.child_environment(
                    self.find(environ, default=self.devkitpro), environ)
                self.assertEqual(environ, before)
                self.assertEqual(child["PATH"].split(os.pathsep)[0], shell)
                self.assertTrue(child["PATH"].endswith("C:\\Windows"))
                self.assertEqual(child["DEVKITPRO"], self.devkitpro.as_posix())
                self.assertNotIn("MAKEFLAGS", child)
                self.assertNotIn("CC", child)

    @unittest.skipIf(WINDOWS, "a POSIX system's own tools are looked up on its path")
    def test_a_posix_system_needs_its_own_shell_tools(self) -> None:
        environ = {"DEVKITPRO": str(self.devkitpro), "PATH": os.environ["PATH"]}
        found = n3ds_export.find_toolchain(self.sdl3, environ, windows=False)
        self.assertIsNone(found.shell_dir)
        self.assertEqual(n3ds_export.child_environment(found, environ)["PATH"], environ["PATH"])
        with self.refused("N3DS_DEVKITPRO_INCOMPLETE") as caught:
            n3ds_export.find_toolchain(self.sdl3, {**environ, "PATH": str(self.work)}, windows=False)
        self.assertIn("sha256sum", str(caught.exception))


class BuildInputTests(TemporaryFolderCase):
    def test_a_game_for_the_later_psps_memory_is_refused(self) -> None:
        disc = self.work / "disc.iso"
        for memsize, refused in ((None, False), (0, False), (1, True)):
            entries = [("DISC_ID", 0x0204, b"TEST00001\0"), ("TITLE", 0x0204, b"T\0")]
            if memsize is not None:
                entries.append(("MEMSIZE", 0x0404, struct.pack("<I", memsize)))
            test_iso_parity.create_test_iso(
                disc, sfo_bytes=test_iso_parity.build_custom_param_sfo(entries))
            with self.subTest(memsize=memsize):
                if refused:
                    with self.refused("N3DS_PSP_64M_RAM_REQUIRED"):
                        n3ds_export.require_psp_ram(disc)
                else:
                    n3ds_export.require_psp_ram(disc)

    def test_the_title_is_that_of_the_users_own_disc(self) -> None:
        disc = {"id": "TEST00001", "region": "NA", "compatible_revisions": ["TEST00002"]}
        self.assertEqual(n3ds_export.title_for_disc({"id": "x", "disc": disc}, "TEST00002"),
                         {"id": "x", "disc": {"id": "TEST00002", "region": "NA"}})
        self.assertIn("compatible_revisions", disc)
        with self.refused("N3DS_DISC_UNREADABLE"):
            n3ds_export.title_for_disc({"id": "x"}, "TEST00001")

    def test_the_launchers_title_has_no_character_make_or_sh_would_read(self) -> None:
        self.assertEqual(n3ds_export.display_title("Test: $(shell x) \"`Game`\" 2's\u2122", "TEST00001"),
                         "Test: (shell x) Game 2s")
        self.assertEqual(n3ds_export.display_title("\u30c6\u30b9\u30c8", "TEST00001"), "TEST00001")
        self.assertEqual(len(n3ds_export.display_title("x" * 200, "TEST00001")), 63)

    def test_unchanged_code_keeps_its_time_and_a_dropped_unit_goes(self) -> None:
        stage, build = self.work / "stage", self.work / "build"
        write_files(stage, ["g_recomp.c", "g_recomp_0.c", "g_image.bin"])
        n3ds_export.take_generated_code(stage, build)
        write_files(build, ["g_recomp_7.c", "nk_lib_0.c", "made_by_make.h"])
        os.utime(build / "g_recomp.c", (1, 1))
        os.utime(build / "g_recomp_0.c", (1, 1))
        (stage / "g_recomp_0.c").write_bytes(b"y")
        n3ds_export.take_generated_code(stage, build)
        self.assertEqual((build / "g_recomp.c").stat().st_mtime, 1)
        self.assertNotEqual((build / "g_recomp_0.c").stat().st_mtime, 1)
        self.assertEqual(sorted(path.name for path in build.iterdir()),
                         ["g_image.bin", "g_recomp.c", "g_recomp_0.c", "made_by_make.h"])

    def test_the_makefile_and_the_module_agree_on_the_window(self) -> None:
        makefile = (ROOT / "mk/lite_3ds.mk").read_text(encoding="utf-8")
        self.assertIn(f"LITE_CODE_WINDOW_BYTES := {n3ds_export.CODE_WINDOW_BYTES}\n", makefile)

    def test_a_route_refusal_reaches_the_player_with_its_name(self) -> None:
        state = mock.Mock(args=mock.Mock(target="n3ds"))
        refusal = PackageRouteError("PACKAGE_UNSUPPORTED_PATH", "the folder has a space")
        with mock.patch.object(nk_cli, "_run_n3ds_export", side_effect=refusal), \
                self.assertRaisesRegex(nk_cli.PackageBuildError, "^PACKAGE_UNSUPPORTED_PATH: the folder"):
            nk_cli._run_package_build_stages(state)


class SdFolderTests(TemporaryFolderCase):
    def content(self) -> n3ds_export.SdContent:
        source = self.work / "source"
        write_files(source, ["g.3dsx", "disc.iso", "g_image.bin", "fonts/a.pgf", "fonts/a.json",
                             "fonts/a-OFL.txt", "fonts/a.tmp", "modules/m.prx"])
        return n3ds_export.SdContent(
            disc_id="TEST00001", application=source / "g.3dsx", disc_image=source / "disc.iso",
            program=source / "g_image.bin", fonts=source / "fonts", modules=source / "modules")

    def test_every_file_has_its_place_on_the_card(self) -> None:
        destination = self.work / "exports" / "TEST00001"
        size = n3ds_export.write_sd_folder(self.content(), destination)
        files = sorted(path.relative_to(destination).as_posix()
                       for path in destination.rglob("*") if path.is_file())
        self.assertEqual(files, [
            "sd/3ds/TEST00001/TEST00001.3dsx",
            "sd/3ds/nakagawa-lite/TEST00001/disc.iso",
            "sd/3ds/nakagawa-lite/TEST00001/modules/m.prx",
            "sd/3ds/nakagawa-lite/TEST00001/program.bin",
            "sd/3ds/nakagawa-lite/fonts/a-OFL.txt",
            "sd/3ds/nakagawa-lite/fonts/a.json",
            "sd/3ds/nakagawa-lite/fonts/a.pgf",
        ])
        self.assertEqual(size, len(files))
        self.assertEqual([path.name for path in destination.parent.iterdir()], ["TEST00001"])

    def test_a_copy_that_fails_leaves_the_last_export(self) -> None:
        destination = self.work / "exports" / "TEST00001"
        content = self.content()
        n3ds_export.write_sd_folder(content, destination)
        content.disc_image.write_bytes(b"new")
        with mock.patch.object(n3ds_export.shutil, "copyfile", side_effect=OSError(28, "full")):
            with self.assertRaises(OSError):
                n3ds_export.write_sd_folder(content, destination)
        self.assertEqual((destination / "sd/3ds/nakagawa-lite/TEST00001/disc.iso").read_bytes(), b"x")
        self.assertEqual([path.name for path in destination.parent.iterdir()], ["TEST00001"])

    def test_an_export_a_stopped_swap_moved_aside_comes_back(self) -> None:
        destination = self.work / "exports" / "TEST00001"
        content = self.content()
        n3ds_export.write_sd_folder(content, destination)
        os.replace(destination, destination.with_name(".TEST00001.previous"))
        with mock.patch.object(n3ds_export.shutil, "copyfile", side_effect=OSError(28, "full")):
            with self.assertRaises(OSError):
                n3ds_export.write_sd_folder(content, destination)
        self.assertTrue((destination / "sd/3ds/TEST00001/TEST00001.3dsx").is_file())


@unittest.skipUnless(CC and MAKE, "TOOLCHAIN_MISSING: gcc and make are needed")
class ExportRouteTests(TemporaryFolderCase):
    """build-package --target n3ds on a disc made here, through the real makefile."""

    def setUp(self) -> None:
        super().setUp()
        assert CC is not None
        self.devkitpro = self.work / "devkitPro"
        source = self.work / "tool.c"
        source.write_text(STAND_IN_TOOL, encoding="ascii")
        tool = self.work / f"tool{EXE}"
        subprocess.run([CC, "-O0", str(source), "-o", str(tool)], check=True, capture_output=True)
        names = stand_in_names(windows=False)
        write_files(self.devkitpro, ["devkitARM/bin/3dsx_crt0.o", "devkitARM/bin/3dsx.ld",
                                     *(name for name in names if "/bin/" not in name)])
        for name in names:
            if "/bin/" in name:
                target = self.devkitpro / (name + EXE)
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy(tool, target)
        if WINDOWS:
            import _winapi

            usr = next((path for path in MSYS2_USR if (path / "bin" / "sh.exe").is_file()), None)
            if usr is None:
                self.skipTest("TOOLCHAIN_MISSING: no MSYS2 shell")
            (self.devkitpro / "msys2").mkdir()
            link = self.devkitpro / "msys2" / "usr"
            _winapi.CreateJunction(str(usr), str(link))  # type: ignore[attr-defined,unused-ignore]
            # The link itself goes before the folder is cleaned up, never what it leads to.
            self.addCleanup(os.rmdir, link)
        self.user_root = self.work / "user"
        self.user_root.mkdir()
        fixture = mock.Mock(root=self.work, fixture_dir=self.work / "fixture",
                            user_root=self.user_root, assertEqual=self.assertEqual)
        fixture.stage_library = lambda *a: route.TestPlayerPackageRoute.stage_library(fixture, *a)
        route.TestPlayerPackageRoute.generate_fixture(fixture)
        self.iso = fixture.iso_path
        self.export = n3ds_export.export_root(self.user_root, route.DISC_ID)

    def build(self, *options: str, **environment: str) -> "subprocess.CompletedProcess[str]":
        environ = dict(os.environ, NK_PACKAGE_JOBS="2", DEVKITPRO=str(self.devkitpro), **environment)
        for name in ("CC", "NK_BUILD_ROOT", "BUILD_ROOT", n3ds_export.SDL3_ENV):
            environ.pop(name, None)
        return subprocess.run(
            [sys.executable, str(ROOT / "tools" / "nk_cli.py"), "build-package", route.DISC_ID,
             "--user-data-root", str(self.user_root), "--target", "n3ds",
             "--n3ds-sdl3", str(self.sdl3), "--log-file", str(self.work / "build.log"), *options],
            cwd=ROOT, env=environ, capture_output=True, text=True, timeout=1800)

    def test_the_command_writes_the_card_folder_and_refuses_a_too_big_game(self) -> None:
        kept = self.user_root / "packages" / route.DISC_ID / "pc-package"
        kept.parent.mkdir(parents=True)
        kept.write_text("kept", encoding="ascii")

        built = self.build()
        output = built.stdout + built.stderr
        self.assertEqual(built.returncode, 0, output[-4000:])
        self.assertIn(f"N3DS_EXPORT: {self.export / 'sd'}", output)
        card = self.export / "sd" / "3ds"
        game = card / "nakagawa-lite" / route.DISC_ID
        application = card / route.DISC_ID / f"{route.DISC_ID}.3dsx"
        self.assertTrue(application.is_file())
        self.assertEqual((game / "disc.iso").read_bytes(), self.iso.read_bytes())
        self.assertGreater((game / "program.bin").stat().st_size, 0)
        self.assertEqual([path.name for path in (game / "modules").iterdir()], ["fixture.prx"])
        fonts = {path.name for path in (card / "nakagawa-lite" / "fonts").iterdir()}
        self.assertLessEqual({"nkjpn.pgf", "nkltn.pgf", "nkkr.pgf", "nkjpn-OFL.txt"}, fonts)
        self.assertEqual(kept.read_text(encoding="ascii"), "kept")
        self.assertFalse((self.user_root / "exports" / "android").exists())

        # The work folder is kept: nothing changed, so nothing is compiled again.
        again = self.build()
        self.assertEqual(again.returncode, 0, (again.stdout + again.stderr)[-4000:])
        self.assertIn("Compiling ", built.stdout)
        self.assertNotIn("Compiling ", again.stdout)

        self.link_more_objects_than_a_windows_command_line_holds()

        # One page over the room a 3DS program has: refused before the card folder is touched.
        before = application.stat().st_mtime_ns
        too_big = self.build(
            NK_TEST_3DS_IMAGE_BYTES=str(n3ds_export.CODE_WINDOW_BYTES + 1))
        output = too_big.stdout + too_big.stderr
        self.assertEqual(too_big.returncode, 1, output[-4000:])
        self.assertIn("N3DS_CODE_WINDOW_EXCEEDED: this game is too big for a 3DS program", output)
        self.assertEqual(application.stat().st_mtime_ns, before)
        self.assertEqual([path.name for path in self.export.parent.iterdir()], [route.DISC_ID])

    def link_more_objects_than_a_windows_command_line_holds(self) -> None:
        work = n3ds_export.work_root(self.user_root, route.DISC_ID)
        linked = next((work / "lite-3ds").glob("*/*.elf"))
        for number in range(200):
            (work / "generated" / f"nk_lib_{number:03}_{'x' * 70}.c").touch()
        toolchain = n3ds_export.find_toolchain(
            self.sdl3, {"DEVKITPRO": str(self.devkitpro)}, windows=WINDOWS)
        command = n3ds_export.make_command(
            str(MAKE), toolchain, game=linked.stem, work=work, manifest=work / "title.json",
            python=Path(sys.executable).as_posix(), jobs=2, title=route.DISC_ID)
        returncode, output = n3ds_export.build_application(
            command, root=ROOT, environment=n3ds_export.child_environment(toolchain, os.environ),
            log=lambda line: None, compiled=lambda count, name: None)
        self.assertEqual(returncode, 0, output[-4000:])
        objects = linked.with_suffix(".rsp").read_text(encoding="utf-8")
        self.assertGreater(len(objects), 32767)
        self.assertEqual(objects.count("/nk_lib_"), 200)
        arguments = [name.casefold() for name in linked.read_text(encoding="utf-8").splitlines()]
        self.assertIn(f"@{linked.with_suffix('.rsp').as_posix()}".casefold(), arguments)

    def test_an_enhanced_build_and_a_missing_devkitpro_are_refused_first(self) -> None:
        enhanced = self.build("--ace-cull")
        self.assertEqual(enhanced.returncode, 1)
        self.assertIn("N3DS_EXPORT_STOCK_ONLY: ", enhanced.stderr)
        (self.devkitpro / f"tools/bin/3dsxtool{EXE}").unlink()
        missing = self.build()
        self.assertEqual(missing.returncode, 1)
        self.assertIn(f"N3DS_DEVKITPRO_INCOMPLETE: devkitPro in {self.devkitpro} lacks "
                      f"tools/bin/3dsxtool{EXE}", missing.stderr)
        self.assertFalse((self.user_root / "cache").exists())


if __name__ == "__main__":
    unittest.main()
