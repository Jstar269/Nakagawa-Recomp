# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors
"""Build for 3DS (#4000): finding devkitPro, the size refusals and the folder for the SD card.

The route tests run the real command and the real mk/lite_3ds.mk on a disc made here, with a
stand-in for devkitPro whose programs only write the files they are asked for. They show what the
route does around the compiler. That a real devkitARM accepts the code, and that a console runs
the result, are other checks.
"""

import contextlib
import errno
import io
import os
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace
from typing import Any
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import nk_cli  # noqa: E402
from nk_core import n3ds_export, plain_names  # noqa: E402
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
            if (!strcmp(argv[i], "-c") && getenv("NK_TEST_3DS_COMPILE_FAILS")) return 1;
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
        with self.refused("PACKAGE_TOOLCHAIN_MISSING") as caught:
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
                    for mib in (64, 76):
                        with self.refused("N3DS_PSP_64M_RAM_REQUIRED"):
                            n3ds_export.require_psp_ram(disc, mib)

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


class BuildSettingsTests(TemporaryFolderCase):
    """What decides whether a second build compiles again, and what a failed one is called."""

    def test_no_setting_of_an_outer_make_reaches_the_build(self) -> None:
        # GNUMAKEFLAGS=-i would turn every size refusal into a finished export.
        toolchain = n3ds_export.Toolchain(self.work, self.sdl3, None)
        outer = {name: "-i" for name in ("MAKEFLAGS", "GNUMAKEFLAGS", "MFLAGS", "MAKEFILES",
                                         "MAKELEVEL", "CC", "CFLAGS", "LDFLAGS")}
        environment = n3ds_export.child_environment(toolchain, {**outer, "HOME": "h"})
        self.assertEqual(environment, {"HOME": "h", "DEVKITPRO": self.work.as_posix()})

    def test_the_digest_follows_the_content_and_not_the_date(self) -> None:
        root, devkitpro = self.work / "root", self.work / "devkitPro"
        names = {"source": root / "src/platform/n3ds/a.c", "rule": root / "mk/lite_3ds.mk",
                 "third_party": root / "third_party/clay/clay.h",
                 "sdl3": self.sdl3 / "lib/libSDL3.a", "header": self.sdl3 / "include/SDL3/SDL.h",
                 "libctru": devkitpro / "libctru/lib/libctru.a",
                 "C header": devkitpro / "devkitARM/arm-none-eabi/include/stdio.h",
                 "C library": devkitpro / "devkitARM/arm-none-eabi/lib/armv6k/fpu/libc.a",
                 "linker": devkitpro / "devkitARM/arm-none-eabi/bin/ld",
                 "GCC's library": devkitpro / "devkitARM/lib/gcc/arm-none-eabi/1/libgcc.a",
                 "compiler": devkitpro / "devkitARM/libexec/gcc/arm-none-eabi/1/cc1",
                 "driver": devkitpro / "devkitARM/bin/arm-none-eabi-gcc",
                 "driver on Windows": devkitpro / "devkitARM/bin/arm-none-eabi-gcc.exe",
                 "packer": devkitpro / "tools/bin/3dsxtool"}
        for path in names.values():
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"old")
        toolchain = n3ds_export.Toolchain(devkitpro, self.sdl3, None)
        last = n3ds_export.input_digest(root, toolchain)
        self.assertEqual(n3ds_export.input_digest(root, toolchain), last)
        for name, path in names.items():
            with self.subTest(changed=name):
                before = path.stat()
                path.write_bytes(b"new")
                os.utime(path, ns=(before.st_atime_ns, before.st_mtime_ns))
                now = n3ds_export.input_digest(root, toolchain)
                self.assertNotEqual(now, last)
                last = now

    @unittest.skipUnless(WINDOWS, "only a build on Windows gives folders other names")
    def test_a_folder_with_an_accent_has_one_name_in_every_build(self) -> None:
        # The build folder keeps the name in its lists of headers: another one compiles all again.
        user_root, programs = self.work / "Jos\u00e9", self.work / "ProgramData"
        programs.mkdir()
        work = n3ds_export.work_root(user_root, "TEST00001")
        with mock.patch.dict(os.environ, {"ProgramData": str(programs)}), \
                mock.patch.object(plain_names, "windows_short_path", return_value=None):
            os.environ.pop("NK_BUILD_ROOT", None)
            seen = []
            for _build in range(2):
                names = plain_names.PlainNames(kept_for=work)
                self.addCleanup(names.close)
                seen.append(nk_cli._n3ds_work_folder(user_root, "TEST00001", names))
                self.assertTrue(os.path.samefile(seen[-1], work))
                if not _build:  # the second build follows one that was stopped
                    continue
                names.close()
            self.assertEqual(seen[0], seen[1])
            self.assertFalse(plain_names.needs_plain_name(seen[0].as_posix()))
            self.assertEqual(list(programs.iterdir()), [])

            # A folder under that name that is not the builder's own is left alone.
            foreign = programs / seen[0].relative_to(programs).parts[0]
            write_files(foreign, ["theirs"])
            names = plain_names.PlainNames(kept_for=work)
            self.addCleanup(names.close)
            other = nk_cli._n3ds_work_folder(user_root, "TEST00001", names)
            self.assertFalse(other.is_relative_to(foreign))
            self.assertTrue((foreign / "theirs").is_file())
            names.close()

    def test_the_size_refusals_are_known_by_the_makefiles_own_words(self) -> None:
        makefile = (ROOT / "mk" / "lite_3ds.mk").read_text(encoding="utf-8")
        self.assertIn("echo 'LITE_MEMORY_BUDGET_EXCEEDED'", makefile)
        budget = n3ds_export.refusal_from_output("x\nLITE_MEMORY_BUDGET_EXCEEDED\n")
        assert budget is not None
        self.assertEqual(budget.code, "N3DS_MEMORY_BUDGET_EXCEEDED")
        room = n3ds_export.CODE_WINDOW_BYTES
        window = n3ds_export.refusal_from_output(
            f"LITE_CODE_WINDOW_EXCEEDED: {room + 4096} of {room} bytes")
        self.assertIn("needs 66.1 MB and a 3DS program has room for 66.0 MB", str(window))
        self.assertIsNone(n3ds_export.refusal_from_output("src/a.c:1: error: x"))


class RefusedBeforeTheBuildTests(TemporaryFolderCase):
    """What the route can know from the start is refused before the long build."""

    def refusal(self, **changed: object) -> str:
        user_root = self.work / "user"
        user_root.mkdir(exist_ok=True)
        disc = self.work / "disc.iso"
        disc.write_bytes(b"x" * 100)
        devkitpro = self.work / "devkitPro"
        stage = SimpleNamespace(
            reporter=mock.Mock(), disc_id="TEST00001", user_root=user_root, iso_path=disc,
            n3ds_toolchain=n3ds_export.Toolchain(devkitpro, self.sdl3, None),
            manifest={"disc": {"id": "TEST00001"}}, args=SimpleNamespace(),
            metadata=SimpleNamespace(disc_id="TEST00001", title="T"))
        for name, value in changed.items():
            setattr(stage, name, value)
        with mock.patch.object(nk_cli.n3ds_export, "require_psp_ram") as psp_ram, \
                mock.patch.object(nk_cli, "_n3ds_generated_code") as generate:
            if "later_psp" in changed:
                psp_ram.side_effect = n3ds_export.N3dsExportError("N3DS_PSP_64M_RAM_REQUIRED", "x")
            with self.assertRaises((n3ds_export.N3dsExportError, nk_cli.PackageBuildError,
                                    PackageRouteError)) as caught:
                nk_cli._run_n3ds_export(stage)
        generate.assert_not_called()
        return f"{getattr(caught.exception, 'code', '')} {caught.exception}"

    def link(self, name: str) -> None:
        elsewhere, link = self.work / "elsewhere", self.work / "user" / name
        elsewhere.mkdir()
        link.parent.mkdir(parents=True)
        if WINDOWS:
            import _winapi

            _winapi.CreateJunction(str(elsewhere), str(link))  # type: ignore[attr-defined,unused-ignore]
            self.addCleanup(os.rmdir, link)
        else:
            link.symlink_to(elsewhere, target_is_directory=True)

    def test_a_game_for_a_later_psp(self) -> None:
        self.assertIn("N3DS_PSP_64M_RAM_REQUIRED", self.refusal(later_psp=True))

    def test_a_link_in_place_of_the_export_folder(self) -> None:
        self.link("exports/n3ds/TEST00001")
        self.assertIn("exports/n3ds/TEST00001 in the Nakagawa data folder is a link", self.refusal())

    def test_a_link_in_place_of_the_build_folder(self) -> None:
        self.link("cache/n3ds/TEST00001")
        self.assertIn("cache/n3ds/TEST00001 in the Nakagawa data folder is a link", self.refusal())

    def test_a_full_disk(self) -> None:
        with mock.patch.object(nk_cli.shutil, "disk_usage", return_value=SimpleNamespace(free=99)):
            self.assertIn("PACKAGE_DISK_FULL", self.refusal())

    def test_a_disk_without_room_for_the_users_own_files(self) -> None:
        write_files(n3ds_export.export_root(self.work / "user", "TEST00001"), ["sd/save"])
        # The disc image has 100 bytes and the save one.
        with mock.patch.object(nk_cli.shutil, "disk_usage", return_value=SimpleNamespace(free=100)):
            self.assertIn("PACKAGE_DISK_FULL", self.refusal())

    def test_a_folder_name_make_would_cut_in_two(self) -> None:
        for label, folders in {
            "The SDL3 folder": (self.work, self.work / "John Smith"),
            "The devkitPro folder": (self.work / "John Smith", self.sdl3),
        }.items():
            with self.subTest(label):
                toolchain = n3ds_export.Toolchain(*folders, None)
                refusal = self.refusal(n3ds_toolchain=toolchain)
                self.assertIn(f"PACKAGE_UNSUPPORTED_PATH {label}", refusal)
                self.assertIn("John Smith", refusal)


class RouteCallsTests(TemporaryFolderCase):
    """What the route hands to make and to the swap, with the build itself left out."""

    def run_route(self, user_root: Path, reporter: object) -> tuple[list[list[str]], mock.Mock]:
        stage_dir = self.work / "stage"
        user_root.mkdir(exist_ok=True)
        write_files(self.work, ["disc.iso"])
        write_files(stage_dir, ["game_recomp.c", "game_image.bin"])
        commands: list[list[str]] = []

        def build(command: list[str], **_settings: object) -> tuple[int, str]:
            commands.append(command)
            work = n3ds_export.work_root(user_root, "TEST00001")
            write_files(work, ["lite-3ds/game/game.3dsx", "project-font/a.pgf"])
            return 0, ""

        stage = SimpleNamespace(
            reporter=reporter, disc_id="TEST00001", user_root=user_root,
            iso_path=self.work / "disc.iso", module_dir=None, args=SimpleNamespace(),
            n3ds_toolchain=n3ds_export.Toolchain(self.work / "devkitPro", self.sdl3, None),
            manifest={"disc": {"id": "TEST00001"}},
            metadata=SimpleNamespace(disc_id="TEST00001", title="Test: Game"))
        import title_codegen_plan

        with mock.patch.object(n3ds_export, "require_psp_ram"), \
                mock.patch.object(
                    nk_cli, "_n3ds_generated_code", return_value=(0, stage_dir)) as self.generate, \
                mock.patch.object(nk_cli.title_manifest, "render_lite_3ds_layout"), \
                mock.patch.object(nk_cli.title_manifest, "canonical_json", return_value="{}"), \
                mock.patch.object(title_codegen_plan, "_package_game_name", return_value="game"), \
                mock.patch.object(nk_cli.shutil, "which", return_value="make"), \
                mock.patch.object(n3ds_export, "input_digest", return_value="0"), \
                mock.patch.object(n3ds_export, "build_application", side_effect=build), \
                mock.patch.object(nk_cli, "_replace_package_folder", side_effect=os.replace) as rename:
            self.assertEqual(nk_cli._run_n3ds_export(stage), 0)
        return commands, rename

    def test_the_launchers_name_and_the_patient_rename_are_passed(self) -> None:
        user_root = self.work / "user"
        commands, rename = self.run_route(user_root, mock.Mock(is_json_stdout=True))
        self.assertIn("LITE_SMDH_TITLE=Test: Game", commands[0])
        export = n3ds_export.export_root(user_root, "TEST00001")
        self.assertEqual(rename.call_args.args[1], export)
        self.assertTrue((export / "sd/3ds/TEST00001/TEST00001.3dsx").is_file())

    def test_the_code_is_generated_outside_the_programs_own_folder(self) -> None:
        # #5697: Make's BUILD_ROOT defaulted to build/ in the program's own folder here too.
        user_root = self.work / "user"
        user_root.mkdir()
        shared = str(nk_cli.package_cache.shared_build_root(user_root, nk_cli.ROOT))
        for named in (None, "a-callers-own-root"):
            with self.subTest(named=named), mock.patch.dict(os.environ):
                os.environ.pop("BUILD_ROOT", None)
                if named is not None:
                    os.environ["BUILD_ROOT"] = named
                commands, _rename = self.run_route(user_root, mock.Mock(is_json_stdout=True))
                self.assertEqual(self.generate.call_args.args[1].get("BUILD_ROOT"), named or shared)
                # The 3DS build itself keeps its files in this disc's own work folder.
                self.assertIn("/n3ds/TEST00001", next(
                    part for part in commands[0] if part.startswith("BUILD_ROOT=")))

    def test_a_kept_earlier_export_is_named_without_a_log_file(self) -> None:
        user_root = self.work / "user"
        export = n3ds_export.export_root(user_root, "TEST00001")
        kept = export.with_name(".TEST00001.previous-7")
        write_files(export, ["sd/new-save"])
        write_files(kept, ["sd/old-save"])
        with contextlib.redirect_stdout(io.StringIO()), \
                contextlib.redirect_stderr(io.StringIO()) as shown:
            self.run_route(user_root, nk_cli._BuildProgressReporter(None))
        self.assertIn(f"N3DS_EARLIER_EXPORT_KEPT: An earlier export was kept in {kept} (1 B). "
                      "Check it for saves or other files you want before deleting it.\n",
                      shown.getvalue())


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
            "nakagawa-export.json",
            "sd/3ds/TEST00001/TEST00001.3dsx",
            "sd/3ds/nakagawa-lite/TEST00001/disc.iso",
            "sd/3ds/nakagawa-lite/TEST00001/modules/m.prx",
            "sd/3ds/nakagawa-lite/TEST00001/program.bin",
            "sd/3ds/nakagawa-lite/fonts/a-OFL.txt",
            "sd/3ds/nakagawa-lite/fonts/a.json",
            "sd/3ds/nakagawa-lite/fonts/a.pgf",
        ])
        self.assertEqual(size, len(files) - 1)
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
        os.replace(destination, destination.with_name(".TEST00001.previous-7"))
        with mock.patch.object(n3ds_export.shutil, "copyfile", side_effect=OSError(28, "full")):
            with self.assertRaises(OSError):
                n3ds_export.write_sd_folder(content, destination)
        self.assertTrue((destination / "sd/3ds/TEST00001/TEST00001.3dsx").is_file())

    def test_a_stopped_swap_costs_no_save(self) -> None:
        destination = self.work / "exports" / "TEST00001"
        content = self.content()
        save = "sd/3ds/nakagawa-lite/TEST00001/ms0/save"
        moved = destination.with_name(".TEST00001.previous-7")
        write_files(moved, [save])  # put there before the first export, so without its list
        n3ds_export.write_sd_folder(content, destination)
        self.assertTrue((destination / save).is_file())
        self.assertEqual([path.name for path in destination.parent.iterdir()], ["TEST00001"])

        # Now the user makes the folder again before the next build: every build keeps the old one.
        os.replace(destination, moved)
        write_files(destination, ["sd/new-save"])
        for _build in range(3):
            log: list[str] = []
            n3ds_export.write_sd_folder(content, destination, log=log.append)
            self.assertEqual(len(log), 1)
            self.assertTrue(log[0].startswith(
                f"N3DS_EARLIER_EXPORT_KEPT: An earlier export was kept in {moved} ("), log[0])
            self.assertTrue((moved / save).is_file())
            self.assertTrue((destination / "sd/new-save").is_file())
            self.assertEqual({path.name for path in destination.parent.iterdir()},
                             {"TEST00001", moved.name})

    def test_a_half_deleted_export_is_never_put_back(self) -> None:
        destination = self.work / "exports" / "TEST00001"
        content = self.content()
        n3ds_export.write_sd_folder(content, destination)

        def stopped(folder: Path, **_options: object) -> None:
            if ".previous-" in folder.name:
                raise KeyboardInterrupt

        with mock.patch.object(n3ds_export.shutil, "rmtree", side_effect=stopped), \
                self.assertRaises(KeyboardInterrupt):
            n3ds_export.write_sd_folder(content, destination)
        previous = next(destination.parent.glob(".TEST00001.previous-*"))
        self.assertTrue((destination / "sd/3ds/TEST00001/TEST00001.3dsx").is_file())
        write_files(previous, ["sd/half"])
        os.replace(destination, self.work / "card")  # the user moves the finished one away
        n3ds_export.write_sd_folder(content, destination)
        self.assertFalse((destination / "sd/half").exists())
        self.assertEqual([path.name for path in destination.parent.iterdir()], ["TEST00001"])

    def test_a_build_stopped_after_its_swap_leaves_nothing_for_long(self) -> None:
        destination = self.work / "exports" / "TEST00001"
        content = self.content()
        n3ds_export.write_sd_folder(content, destination)
        with mock.patch.object(n3ds_export.shutil, "rmtree", side_effect=KeyboardInterrupt), \
                self.assertRaises(KeyboardInterrupt):
            n3ds_export.write_sd_folder(content, destination)
        self.assertEqual(len(list(destination.parent.glob(".TEST00001.previous-*"))), 1)
        n3ds_export.write_sd_folder(content, destination)
        self.assertEqual([path.name for path in destination.parent.iterdir()], ["TEST00001"])

    def test_an_export_without_a_mark_is_not_deleted(self) -> None:
        # The mark cannot be written, on a full disk for example.
        destination = self.work / "exports" / "TEST00001"
        content = self.content()
        write_files(destination, ["sd/save"])
        with mock.patch.object(n3ds_export.Path, "touch", side_effect=OSError(28, "full")):
            n3ds_export.write_sd_folder(content, destination)
        previous = next(destination.parent.glob(".TEST00001.previous-*"))
        self.assertTrue((previous / "sd/save").is_file())
        self.assertTrue((destination / "sd/save").is_file())

    def test_an_emptied_export_folder_does_not_stop_the_next_build(self) -> None:
        destination = self.work / "exports" / "TEST00001"
        content = self.content()
        application = destination / "sd/3ds/TEST00001/TEST00001.3dsx"
        n3ds_export.write_sd_folder(content, destination)
        os.replace(destination / "sd/3ds", self.work / "card")  # moved to the card, not copied
        n3ds_export.write_sd_folder(content, destination)
        self.assertTrue(application.is_file())
        application.unlink()  # its folder stays, empty
        n3ds_export.write_sd_folder(content, destination)
        self.assertTrue(application.is_file())

    def test_a_folder_in_the_place_of_a_new_file_is_named_and_kept(self) -> None:
        destination = self.work / "exports" / "TEST00001"
        content = self.content()
        place = "sd/3ds/nakagawa-lite/TEST00001/program.bin"
        for own in ("", "/kept"):
            with self.subTest(own):
                n3ds_export.write_sd_folder(content, destination)
                (destination / place).unlink()
                (destination / place).mkdir()
                if own:
                    write_files(destination, [place + own])
                with self.refused("N3DS_EXPORT_FILE_IN_THE_WAY"):
                    n3ds_export.write_sd_folder(content, destination)
                self.assertTrue((destination / (place + own)).exists())
                os.replace(destination, self.work / f"seen{len(own)}")

    def test_a_deleted_list_makes_no_file_of_ours_the_users(self) -> None:
        destination = self.work / "exports" / "TEST00001"
        content = self.content()
        n3ds_export.write_sd_folder(content, destination)
        (destination / n3ds_export.EXPORT_LIST).unlink()
        write_files(destination, ["sd/save"])
        places = [place for _source, place in content.export_files()]
        self.assertEqual(n3ds_export.users_own_size(destination, places), 1)
        n3ds_export.write_sd_folder(content, destination)
        self.assertTrue((destination / "sd/save").is_file())
        self.assertEqual(n3ds_export.users_own(destination), [Path("sd/save")])

    def test_a_read_only_save_leaves_no_old_export_behind(self) -> None:
        destination = self.work / "exports" / "TEST00001"
        content = self.content()
        n3ds_export.write_sd_folder(content, destination)
        save = destination / "sd/save"
        write_files(destination, ["sd/save"])
        save.chmod(0o444)
        self.addCleanup(save.chmod, 0o644)
        for _build in range(2):
            n3ds_export.write_sd_folder(content, destination)
            self.assertFalse(os.access(save, os.W_OK) and WINDOWS)
            self.assertEqual([path.name for path in destination.parent.iterdir()], ["TEST00001"])

    def test_the_users_own_files_go_along_to_the_new_export(self) -> None:
        destination = self.work / "exports" / "TEST00001"
        content = self.content()
        n3ds_export.write_sd_folder(content, destination)
        game = destination / "sd/3ds/nakagawa-lite/TEST00001"
        saves = game / "ms0/PSP/SAVEDATA/X"
        saves.mkdir(parents=True)
        (saves / "DATA.BIN").write_bytes(b"save")
        os.utime(saves / "DATA.BIN", (1_000_000_000, 1_000_000_000))
        (game / "ms0/PSP/GAME").mkdir()
        (destination / "note.txt").write_bytes(b"note")
        assert content.modules is not None
        (content.modules / "m.prx").unlink()  # the game has another module now
        (content.modules / "n.prx").write_bytes(b"x")
        self.assertEqual(n3ds_export.users_own_size(destination), 8)

        for _build in range(2):  # and to the one after that
            n3ds_export.write_sd_folder(content, destination)
            self.assertEqual((saves / "DATA.BIN").read_bytes(), b"save")
            self.assertEqual((saves / "DATA.BIN").stat().st_mtime, 1_000_000_000)
            self.assertTrue((game / "ms0/PSP/GAME").is_dir())
            self.assertEqual((destination / "note.txt").read_bytes(), b"note")
            self.assertEqual([path.name for path in (game / "modules").iterdir()], ["n.prx"])

    def test_a_users_file_in_the_place_of_an_exports_is_named_and_kept(self) -> None:
        destination = self.work / "exports" / "TEST00001"
        content = self.content()
        n3ds_export.write_sd_folder(content, destination)
        own = destination / "sd/3ds/nakagawa-lite/TEST00001/modules/n.prx"
        own.write_bytes(b"mine")
        assert content.modules is not None
        (content.modules / "n.prx").write_bytes(b"x")
        with self.refused("N3DS_EXPORT_FILE_IN_THE_WAY") as caught:
            n3ds_export.write_sd_folder(content, destination)
        self.assertIn(str(own), str(caught.exception))
        self.assertEqual(own.read_bytes(), b"mine")
        self.assertEqual([path.name for path in destination.parent.iterdir()], ["TEST00001"])

    def test_a_link_among_the_users_files_is_named_and_not_followed(self) -> None:
        destination = self.work / "exports" / "TEST00001"
        content = self.content()
        n3ds_export.write_sd_folder(content, destination)
        # In the place of a file of ours, so that its name alone does not tell.
        elsewhere, link = self.work / "elsewhere", destination / "sd/3ds/TEST00001/TEST00001.3dsx"
        write_files(elsewhere, ["kept"])
        link.unlink()
        if WINDOWS:
            import _winapi

            _winapi.CreateJunction(str(elsewhere), str(link))  # type: ignore[attr-defined,unused-ignore]
            self.addCleanup(os.rmdir, link)
        else:
            link.symlink_to(elsewhere / "kept")
        with self.refused("N3DS_EXPORT_FILE_IN_THE_WAY") as caught:
            n3ds_export.write_sd_folder(content, destination)
        self.assertIn(str(link), str(caught.exception))
        self.assertTrue((elsewhere / "kept").is_file())
        self.assertEqual([path.name for path in destination.parent.iterdir()], ["TEST00001"])

    def test_a_build_stopped_before_its_mark_names_the_kept_export_and_its_size(self) -> None:
        destination = self.work / "exports" / "TEST00001"
        content = self.content()
        n3ds_export.write_sd_folder(content, destination)
        (destination / "sd/save").parent.mkdir(parents=True, exist_ok=True)
        (destination / "sd/save").write_bytes(b"s" * 2041)
        with mock.patch.object(n3ds_export.Path, "touch", side_effect=KeyboardInterrupt), \
                self.assertRaises(KeyboardInterrupt):
            n3ds_export.write_sd_folder(content, destination)
        kept = next(destination.parent.glob(".TEST00001.previous-*"))
        log: list[str] = []
        n3ds_export.write_sd_folder(content, destination, log=log.append)
        # Seven files of one byte, the save and the list the first build wrote: over 2 KiB.
        size = 7 + 2041 + (kept / n3ds_export.EXPORT_LIST).stat().st_size
        self.assertEqual(log, [
            f"N3DS_EARLIER_EXPORT_KEPT: An earlier export was kept in {kept} "
            f"({size / 1024:.1f} KiB). "
            "Check it for saves or other files you want before deleting it."])
        self.assertTrue((kept / "sd/save").is_file())

    def test_the_users_files_are_on_the_drive_before_the_old_export_goes(self) -> None:
        destination = self.work / "exports" / "TEST00001"
        content = self.content()
        n3ds_export.write_sd_folder(content, destination)
        write_files(destination, ["sd/3ds/nakagawa-lite/TEST00001/ms0/save"])
        flushed: set[tuple[int, int]] = set()
        at_delete: list[set[tuple[int, int]]] = []
        real_fsync, real_rmtree = os.fsync, shutil.rmtree

        def fsync(descriptor: int) -> None:
            seen = os.fstat(descriptor)
            flushed.add((seen.st_dev, seen.st_ino))
            real_fsync(descriptor)

        def rmtree(folder: Path, *args: Any, **options: Any) -> None:
            if ".previous-" in Path(folder).name:
                at_delete.append(set(flushed))
            real_rmtree(folder, *args, **options)

        with mock.patch.object(n3ds_export.os, "fsync", side_effect=fsync), \
                mock.patch.object(n3ds_export.shutil, "rmtree", side_effect=rmtree):
            n3ds_export.write_sd_folder(content, destination)
        self.assertEqual(len(at_delete), 1)
        for name in ("sd/3ds/nakagawa-lite/TEST00001/ms0/save", n3ds_export.EXPORT_LIST):
            seen = (destination / name).stat()
            self.assertIn((seen.st_dev, seen.st_ino), at_delete[0], name)
        if not WINDOWS:
            for folder in (destination, destination.parent, destination / "sd/3ds/nakagawa-lite/TEST00001/ms0"):
                seen = folder.stat()
                self.assertIn((seen.st_dev, seen.st_ino), at_delete[0], folder)

    @unittest.skipIf(WINDOWS, "Windows does not flush directories")
    def test_four_builds_on_a_drive_that_refuses_folder_writes(self) -> None:
        # #6199: a shared drive can refuse the folder operation but still flush files.
        content = self.content()
        for operation in ("open", "fsync", "mark"):
            for code in sorted({errno.EINVAL, errno.ENOTSUP, errno.EOPNOTSUPP, errno.EIO}):
                with self.subTest(operation=operation, code=code):
                    self.check_folder_error(content, operation, code)

    def check_folder_error(self, content: n3ds_export.SdContent, operation: str, code: int) -> None:
        real_open, real_fsync = os.open, os.fsync
        parent = self.work / f"{operation}-{code}"
        destination = parent / "TEST00001"
        save = destination / "sd/save"

        def open_folder(path: Any, *args: Any, **kwargs: Any) -> int:
            if operation == "open" and path == destination:
                raise OSError(code, "folder open")
            return real_open(path, *args, **kwargs)

        def fsync(fd: int) -> None:
            if stat.S_ISDIR(os.fstat(fd).st_mode) and (
                    operation == "fsync" or
                    (operation == "mark" and any(parent.glob("*.replaced-*")))):
                raise OSError(code, "folder flush")
            real_fsync(fd)

        with mock.patch.object(os, "open", open_folder), mock.patch.object(os, "fsync", fsync):
            for build in range(4):
                log: list[str] = []
                n3ds_export.write_sd_folder(content, destination, log=log.append)
                if not build:
                    save.write_bytes(b"mine")
                self.assertEqual(save.read_bytes(), b"mine")
                kept = list(parent.glob("*.previous-*"))
                # The new export is whole once its mark is there: the old one waits for the next build, unnamed (#6084).
                marked = operation == "mark" and code == errno.EIO
                expected = min(build, 1) if marked else build if code == errno.EIO else 0
                self.assertEqual(len(kept), expected)
                self.assertEqual(len(log), 0 if marked else len(kept))
                for folder in kept:
                    if not marked:
                        self.assertIn(str(folder), "\n".join(log))
                    self.assertEqual((folder / "sd/save").read_bytes(), b"mine")
                self.assertEqual(len(list(parent.glob("*.replaced-*"))), expected if marked else 0)

    def test_every_flush_that_fails_keeps_the_old_export(self) -> None:
        """Each folder on the way to the user's file is flushed, then the mark. While the new export
        is not whole on the drive the old one stays, and this build and the next one name it. When
        only the mark's flush fails, nothing is promised, and the next build deletes it."""
        save = "sd/3ds/title/ms0/save"
        content = self.content()

        log: list[str] = []

        def build(name: str, fail_at: int) -> tuple[Path, list[Path]]:
            destination = self.work / name / "TEST00001"
            n3ds_export.write_sd_folder(content, destination)
            write_files(destination, [save])
            seen: list[Path] = []

            def flush(folder: Path) -> None:
                seen.append(folder)
                if len(seen) == fail_at:
                    raise OSError(5, "I/O error")

            log.clear()
            with mock.patch.object(n3ds_export, "_flush_folder", side_effect=flush):
                n3ds_export.write_sd_folder(content, destination, log=log.append)
            return destination, seen

        destination, seen = build("whole", 0)
        on_the_way = ["", "sd", "sd/3ds", "sd/3ds/title", "sd/3ds/title/ms0"]
        self.assertEqual(sorted(seen[:-1]), sorted([destination.parent, *map(destination.joinpath, on_the_way)]))
        self.assertEqual(seen[-1], destination.parent)
        self.assertEqual([path.name for path in destination.parent.iterdir()], ["TEST00001"])
        self.assertEqual(log, [])
        for fail_at in range(1, len(seen) + 1):
            with self.subTest(flush=fail_at):
                destination, _ = build(f"flush-{fail_at}", fail_at)
                previous = next(destination.parent.glob(".TEST00001.previous-*"))
                self.assertTrue((previous / save).is_file())
                self.assertTrue((destination / save).is_file())
                n3ds_export.write_sd_folder(content, destination, log=log.append)
                self.assertTrue((destination / save).is_file())
                if fail_at == len(seen):
                    self.assertEqual(log, [])
                    self.assertEqual([path.name for path in destination.parent.iterdir()], ["TEST00001"])
                    continue
                self.assertEqual(len(log), 2)
                self.assertEqual(log[0], log[1])
                self.assertIn(f"An earlier export was kept in {previous} (", log[0])

    def test_a_mark_that_fails_keeps_the_old_export_unless_it_is_there(self) -> None:
        """A full drive refuses the mark: the old export stays, and this build and the next one name
        it. A mark that is there although closing it failed lets the old one go, so no build says
        that it was kept."""
        save = "sd/3ds/save"
        content = self.content()
        real_touch = Path.touch
        for made in (False, True):
            with self.subTest(made=made):
                destination = self.work / f"made-{made}" / "TEST00001"
                n3ds_export.write_sd_folder(content, destination)
                write_files(destination, [save])
                log: list[str] = []

                def touch(path: Path, made: bool = made) -> None:
                    if made:
                        real_touch(path)
                    raise OSError(28, "No space left on device")

                with mock.patch.object(Path, "touch", touch):
                    n3ds_export.write_sd_folder(content, destination, log=log.append)
                previous = next(destination.parent.glob(".TEST00001.previous-*"))
                self.assertTrue((previous / save).is_file())
                n3ds_export.write_sd_folder(content, destination, log=log.append)
                self.assertTrue((destination / save).is_file())
                self.assertEqual(previous.exists(), not made)
                self.assertEqual(len(log), 0 if made else 2)
                for line in log:
                    self.assertIn(f"An earlier export was kept in {previous} (", line)

    @staticmethod
    def _link_folder(link: Path, target: Path) -> None:
        if WINDOWS:
            import _winapi

            _winapi.CreateJunction(str(target), str(link))  # type: ignore[attr-defined,unused-ignore]
        else:
            link.symlink_to(target, target_is_directory=True)

    def test_an_export_folder_that_is_a_link_is_moved_aside_as_one(self) -> None:
        """The user may keep the export on another drive. A swap moves the link itself, so after a
        stopped one the link is put back, and once it is replaced only the link is deleted."""
        destination = self.work / "exports" / "TEST00001"
        content = self.content()
        other = self.work / "other" / "TEST00001"
        n3ds_export.write_sd_folder(content, other)
        write_files(other, ["sd/3ds/save"])
        destination.parent.mkdir()
        previous = destination.with_name(".TEST00001.previous-1")
        self._link_folder(previous, other)
        n3ds_export.write_sd_folder(content, destination)
        self.assertEqual([path.name for path in destination.parent.iterdir()], ["TEST00001"])
        self.assertTrue((destination / "sd/3ds/save").is_file())
        # One whose delete was stopped goes with the next build.
        self._link_folder(previous, other)
        n3ds_export._replaced_mark(previous).touch()
        n3ds_export.write_sd_folder(content, destination)
        self.assertEqual([path.name for path in destination.parent.iterdir()], ["TEST00001"])
        self.assertTrue((other / "sd/3ds/save").is_file())

    def test_a_link_in_a_leftover_is_not_gone_below(self) -> None:
        destination = self.work / "exports" / "TEST00001"
        content = self.content()
        n3ds_export.write_sd_folder(content, destination)
        elsewhere = self.work / "elsewhere"
        write_files(elsewhere, ["read-only"])
        (elsewhere / "read-only").chmod(0o444)
        self.addCleanup((elsewhere / "read-only").chmod, 0o644)
        leftover = destination.with_name(".TEST00001.partial-7")
        write_files(leftover, ["sd/x"])
        self._link_folder(leftover / "sd/link", elsewhere)
        n3ds_export.write_sd_folder(content, destination)
        self.assertFalse((elsewhere / "read-only").stat().st_mode & 0o200)
        self.assertTrue((elsewhere / "read-only").is_file())

        # A walk that went below a link would clear the mark of what is behind it. A folder that
        # the link test calls a link stands in for a junction where none can be made.
        inside = self.work / "leftover"
        write_files(inside, ["junction/read-only", "own"])
        for name in ("junction/read-only", "own"):
            (inside / name).chmod(0o444)
            self.addCleanup((inside / name).chmod, 0o644)
        real_is_link = n3ds_export._is_link
        with mock.patch.object(n3ds_export, "_is_link",
                               side_effect=lambda path: path.name == "junction" or real_is_link(path)):
            n3ds_export._make_deletable(inside)
        self.assertFalse((inside / "junction/read-only").stat().st_mode & 0o200)
        self.assertTrue((inside / "own").stat().st_mode & 0o200)

    def test_a_swap_that_fails_puts_the_last_export_back(self) -> None:
        destination = self.work / "exports" / "TEST00001"
        content = self.content()
        n3ds_export.write_sd_folder(content, destination)
        content.disc_image.write_bytes(b"new")

        def locked(source: Path, target: Path) -> None:
            if ".partial-" in source.name:
                raise nk_cli.PackageBuildError("PACKAGE_FOLDER_LOCKED: x")
            os.replace(source, target)

        with self.assertRaises(nk_cli.PackageBuildError):
            n3ds_export.write_sd_folder(content, destination, locked)
        self.assertEqual((destination / "sd/3ds/nakagawa-lite/TEST00001/disc.iso").read_bytes(), b"x")
        self.assertEqual([path.name for path in destination.parent.iterdir()], ["TEST00001"])

    @unittest.skipUnless(WINDOWS, "only Windows keeps an open file in its folder")
    def test_an_open_file_in_an_old_leftover_does_not_stop_a_build(self) -> None:
        destination = self.work / "exports" / "TEST00001"
        content = self.content()
        n3ds_export.write_sd_folder(content, destination)
        leftover = destination.with_name(".TEST00001.previous-7")
        write_files(leftover, ["sd/open"])
        write_files(destination.parent, [".TEST00001.replaced-7"])
        with (leftover / "sd/open").open("rb"):
            n3ds_export.write_sd_folder(content, destination)
        self.assertTrue(leftover.is_dir())
        n3ds_export.write_sd_folder(content, destination)
        self.assertEqual([path.name for path in destination.parent.iterdir()], ["TEST00001"])

    @unittest.skipUnless(WINDOWS, "only Windows keeps an open file in its folder")
    def test_the_route_waits_for_a_file_a_scanner_has_open(self) -> None:
        folder = self.work / "folder"
        write_files(folder, ["scanned"])
        scanner = (folder / "scanned").open("rb")
        self.addCleanup(scanner.close)
        nk_cli._replace_package_folder(folder, self.work / "moved",
                                       sleeper=lambda _seconds: scanner.close(), delays=(0,))
        self.assertTrue((self.work / "moved" / "scanned").is_file())


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: gcc is needed")
@unittest.skipUnless(MAKE, "TOOLCHAIN_MISSING: make is needed")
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
                self.skipTest("no MSYS2 shell")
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

        # A changed library is compiled in although its date is old, and a compiler that fails
        # leaves the last export: no object of the last build passes for a new one.
        application_bytes = application.read_bytes()
        library = self.sdl3 / "lib" / "libSDL3.a"
        library.write_bytes(b"new")
        os.utime(library, (1_000_000_000, 1_000_000_000))
        failed = self.build(NK_TEST_3DS_COMPILE_FAILS="1")
        self.assertEqual(failed.returncode, 1, (failed.stdout + failed.stderr)[-4000:])
        self.assertIn("PACKAGE_BUILD_FAILED", failed.stderr)
        self.assertEqual(application.read_bytes(), application_bytes)

        self.link_more_objects_than_a_windows_command_line_holds(built.stdout.count("Compiling "))

        # One page over the room a 3DS program has: refused before the card folder is touched.
        before = application.stat().st_mtime_ns
        too_big = self.build(
            NK_TEST_3DS_IMAGE_BYTES=str(n3ds_export.CODE_WINDOW_BYTES + 1))
        output = too_big.stdout + too_big.stderr
        self.assertEqual(too_big.returncode, 1, output[-4000:])
        self.assertIn("N3DS_CODE_WINDOW_EXCEEDED: this game is too big for a 3DS program", output)
        self.assertEqual(application.stat().st_mtime_ns, before)
        self.assertEqual([path.name for path in self.export.parent.iterdir()], [route.DISC_ID])

    def link_more_objects_than_a_windows_command_line_holds(self, first_build: int) -> None:
        work = n3ds_export.work_root(self.user_root, route.DISC_ID)
        linked = next((work / "lite-3ds").glob("*/*.elf"))
        for number in range(200):
            (work / "generated" / f"nk_lib_{number:03}_{'x' * 70}.c").touch()
        toolchain = n3ds_export.find_toolchain(
            self.sdl3, {"DEVKITPRO": str(self.devkitpro)}, windows=WINDOWS)
        command = n3ds_export.make_command(
            str(MAKE), toolchain, game=linked.stem, work=work, manifest=work / "title.json",
            python=Path(sys.executable).as_posix(), jobs=2, title=route.DISC_ID,
            inputs=n3ds_export.input_digest(ROOT, toolchain))
        compiled: list[str] = []

        def run() -> tuple[int, str]:
            status, printed = n3ds_export.build_application(
                command, root=ROOT,
                environment=n3ds_export.child_environment(toolchain, os.environ),
                log=lambda line: None, compiled=lambda count, name: compiled.append(name))
            return int(status), str(printed)

        returncode, output = run()
        self.assertEqual(returncode, 0, output[-4000:])
        # Everything again, for the changed library, and the new units.
        self.assertEqual(len(compiled), first_build + 200)
        objects = linked.with_suffix(".rsp").read_text(encoding="utf-8")
        self.assertGreater(len(objects), 32767)
        self.assertEqual(objects.count("/nk_lib_"), 200)
        arguments = [name.casefold() for name in linked.read_text(encoding="utf-8").splitlines()]
        self.assertIn(f"@{linked.with_suffix('.rsp').as_posix()}".casefold(), arguments)

        # A finished program is not up to date without its library (.SECONDARY hides that).
        library = self.sdl3 / "lib" / "libSDL3.a"
        library.rename(library.with_suffix(".away"))
        returncode, output = run()
        library.with_suffix(".away").rename(library)
        self.assertNotEqual(returncode, 0)
        self.assertIn(library.as_posix(), output)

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
