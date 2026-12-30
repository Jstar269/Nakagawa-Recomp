# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""tools/linux_portable.py: the portable Linux archive and its launcher (#4257).

The unit tests stage fake installs and run the launcher with stand-in system tools on
``PATH``. ``NK_LINUX_PORTABLE_BUILD=1`` also runs ``make linux-portable`` on this checkout
(it needs the pinned SDL3 and SDL3_ttf, as ``make player`` does), unpacks the archive and
checks its contents, every library need against the bundled files and the host allow-list,
and ``./nakagawa-recomp --portable-selftest``.
"""

from __future__ import annotations

import contextlib
import hashlib
import io
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest import mock
from typing import Any

TOOLS = Path(__file__).resolve().parent
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

import linux_portable  # noqa: E402
import package_notices  # noqa: E402
import stage_install  # noqa: E402

ROOT = TOOLS.parent
POSIX = os.name != "nt" and shutil.which("sh") is not None


def _elf(machine: int = 62, interpreter: bytes | None = b"/lib64/ld-linux-x86-64.so.2") -> bytes:
    """A minimal 64-bit little-endian ELF header with one program header (PT_INTERP or PT_LOAD)."""
    phoff, phentsize = 64, 56
    payload_offset = phoff + phentsize
    payload = (interpreter or b"") + b"\0"
    header = bytearray(64)
    header[:4] = b"\x7fELF"
    header[4], header[5], header[6] = 2, 1, 1
    struct.pack_into("<HHI", header, 16, 2, machine, 1)
    struct.pack_into("<Q", header, 32, phoff)
    struct.pack_into("<HH", header, 54, phentsize, 1)
    program = bytearray(phentsize)
    struct.pack_into("<I", program, 0, 3 if interpreter is not None else 1)
    struct.pack_into("<Q", program, 8, payload_offset)
    struct.pack_into("<Q", program, 32, len(payload))
    return bytes(header + program + payload)


_OBJDUMP = """
Dynamic Section:
  NEEDED               libc.so.6

Version definitions:
1 0x01 0x0ab1ab21 libSDL3.so.0
2 0x00 0x0d8a8cd0 SDL3_0.0.0

Version References:
  required from libm.so.6:
    0x06969194 0x00 05 GLIBC_2.29
  required from libc.so.6:
    0x06969198 0x00 03 GLIBC_{newest}
    0x0d696914 0x00 02 GLIBC_2.4
"""


def _objdump(newest: str):
    def run(command):
        return subprocess.CompletedProcess(command, 0, _OBJDUMP.format(newest=newest), "")
    return run


class ArchiveNameTests(unittest.TestCase):
    def test_name_holds_the_commit_and_arch(self) -> None:
        name = linux_portable.archive_name("ab" * 20, "x64")
        self.assertEqual(name, "nakagawa-recomp-portable-abababababab-linux-x64.tar.gz")

    def test_release_contract_refuses_the_name(self) -> None:
        """A local archive is never mistaken for the release's Linux player archive."""
        name = linux_portable.archive_name("ab" * 20, "x64")
        release = ["nakagawa-recomp-0.1.0-windows-x64.zip", "nakagawa-recomp-0.1.0-windows-x64.zip.sha256",
                   "nakagawa-recomp-0.1.0-prerequisite-sources.zip",
                   "nakagawa-recomp-0.1.0-prerequisite-sources.zip.sha256"]
        self.assertEqual(stage_install.check_release_assets(release), [])
        problems = stage_install.check_release_assets([*release, name])
        self.assertTrue(any(name in problem for problem in problems), problems)

    def test_short_commit_is_refused(self) -> None:
        with self.assertRaisesRegex(linux_portable.PortableError, "LINUX_PORTABLE_COMMIT_INVALID"):
            linux_portable.archive_name("abc123", "x64")


class ElfFactsTests(unittest.TestCase):
    def _facts(self, data: bytes):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "player"
            path.write_bytes(data)
            return linux_portable.elf_facts(path)

    def test_x86_64_player(self) -> None:
        self.assertEqual(self._facts(_elf()), ("x86_64", "x64", "/lib64/ld-linux-x86-64.so.2"))

    def test_aarch64_player(self) -> None:
        self.assertEqual(self._facts(_elf(183, b"/lib/ld-linux-aarch64.so.1")),
                         ("aarch64", "arm64", "/lib/ld-linux-aarch64.so.1"))

    def test_refusals(self) -> None:
        cases = [
            (b"#!/bin/sh\n" + b"\0" * 80, "LINUX_PORTABLE_PLAYER_NOT_ELF"),
            (_elf(machine=40), "LINUX_PORTABLE_ARCH_UNKNOWN"),
            (_elf(interpreter=None), "LINUX_PORTABLE_PLAYER_NO_INTERPRETER"),
            (_elf(interpreter=b"/lib64/ld'x.so"), "LINUX_PORTABLE_PLAYER_NO_INTERPRETER"),
        ]
        for data, code in cases:
            with self.subTest(code=code), self.assertRaisesRegex(linux_portable.PortableError, code):
                self._facts(data)


class GlibcNeededTests(unittest.TestCase):
    def test_release_check_includes_nested_programs_and_reports_every_file(self) -> None:
        # Ubuntu 22.04 amd64 libc6, libgcc-s1 and libstdc++6 version definitions (#5866).
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            demo = root / "demos" / "packages" / "TEST00007" / "scene"
            demo.parent.mkdir(parents=True)
            demo.write_bytes(_elf())
            (root / "nakagawa_player").write_bytes(_elf())
            (root / "libSDL3.so.0").write_bytes(_elf())
            (root / "README").write_text("GLIBC_9.99", encoding="ascii")

            def run(command):
                name = Path(command[-1]).name
                version = {"scene": "2.100", "nakagawa_player": "2.35", "libSDL3.so.0": "2.38"}[name]
                return _objdump(version)(command)

            output = io.StringIO()
            with contextlib.redirect_stdout(output), self.assertRaisesRegex(
                    linux_portable.PortableError, "GLIBC_2.35") as error:
                linux_portable.check_bundle(root, run)
            for need in ("demos/packages/TEST00007/scene needs GLIBC_2.100", "libSDL3.so.0 needs GLIBC_2.38"):
                self.assertIn(need, str(error.exception))
            for line in ("demos/packages/TEST00007/scene: GLIBC_2.100", "nakagawa_player: GLIBC_2.35",
                         "libSDL3.so.0: GLIBC_2.38"):
                self.assertIn(line, output.getvalue())

    def test_release_check_requires_an_elf_player_and_libraries(self) -> None:
        for name, reason in (("nakagawa_player", "PLAYER_NOT_ELF"), ("libbad.so", "LIBRARY_NOT_ELF"),
                             ("libbad.so.1", "LIBRARY_NOT_ELF"), (".git", "STAGE_INVALID")):
            with self.subTest(name=name), tempfile.TemporaryDirectory() as folder:
                root = Path(folder)
                (root / "nakagawa_player").write_bytes(_elf())
                (root / "libgood.so.1").write_bytes(_elf())
                (root / name).write_bytes(b"text")
                with self.assertRaisesRegex(linux_portable.PortableError, "LINUX_PORTABLE_" + reason) as error:
                    linux_portable.check_bundle(root, _objdump("2.35"))
                self.assertIn(name, str(error.exception))

    def test_check_bin_names_an_unreadable_stage(self) -> None:
        with tempfile.TemporaryDirectory() as folder, contextlib.redirect_stderr(io.StringIO()) as error:
            self.assertEqual(linux_portable.main(["--check-bin", str(Path(folder) / "missing")]), 1)
            self.assertIn("LINUX_PORTABLE_STAGE_INVALID", error.getvalue())

    def test_check_bin_accepts_the_limits_and_uses_english_objdump_output(self) -> None:
        # docs/LINUX_DEVELOPMENT.md, Building for glibc 2.35.
        needs = "2.35 GLIBCXX_3.4.30 CXXABI_1.3.13 GCC_12.0.0"
        with tempfile.TemporaryDirectory() as folder, mock.patch.dict(os.environ, LC_ALL="other"), \
                mock.patch.object(subprocess, "run", return_value=_objdump(needs)([])) as run, \
                mock.patch.object(linux_portable, "build_portable", side_effect=AssertionError("unexpected build")), \
                contextlib.redirect_stdout(io.StringIO()) as output:
            player = Path(folder) / "nakagawa_player"
            player.write_bytes(_elf())
            self.assertEqual(linux_portable.main(["--check-bin", folder]), 0)
            run.assert_called_once()
            self.assertEqual(run.call_args.args[0], ["objdump", "-p", str(player)])
            self.assertEqual(run.call_args.kwargs.get("env", os.environ)["LC_ALL"], "C")
            self.assertIn("nakagawa_player: GLIBC_" + needs, output.getvalue())

    def test_release_check_rejects_new_compiler_libraries_and_unknown_versions(self) -> None:
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / "nakagawa_player").write_bytes(_elf())
            for need in ("GLIBC_2.36", "GLIBCXX_3.4.31", "CXXABI_1.3.14", "GCC_12.0.1", "GCC_13.0.0",
                         "GLIBC_ABI_DT_RELR", "GLIBC_PRIVATE"):
                with self.subTest(need=need), self.assertRaisesRegex(linux_portable.PortableError, need):
                    linux_portable.check_bundle(root, _objdump("2.35\n    0x1234 0x00 05 " + need))

    def test_newest_version_compares_numerically(self) -> None:
        paths = [Path("a"), Path("b")]
        outputs = {"a": "2.34", "b": "2.4"}

        def run(command):
            return subprocess.CompletedProcess(command, 0, _OBJDUMP.format(newest=outputs[Path(command[-1]).name]), "")
        self.assertEqual(linux_portable.glibc_needed(paths, run), "2.34")

    def test_version_definitions_are_not_needs(self) -> None:
        text = "Version definitions:\n1 0x01 0x0 GLIBC_9.99\n"
        run = lambda command: subprocess.CompletedProcess(command, 0, text, "")  # noqa: E731
        with self.assertRaisesRegex(linux_portable.PortableError, "LINUX_PORTABLE_GLIBC_UNKNOWN"):
            linux_portable.glibc_needed([Path("a")], run)

    def test_objdump_failure_is_named(self) -> None:
        run = lambda command: subprocess.CompletedProcess(command, 1, "", "bad")  # noqa: E731
        with self.assertRaisesRegex(linux_portable.PortableError, "LINUX_PORTABLE_OBJDUMP_FAILED"):
            linux_portable.glibc_needed([Path("a")], run)

    def test_missing_objdump_is_named(self) -> None:
        def run(command):
            raise FileNotFoundError("objdump")
        with self.assertRaisesRegex(linux_portable.PortableError, "LINUX_PORTABLE_OBJDUMP_MISSING"):
            linux_portable.glibc_needed([Path("a")], run)


class LauncherTextTests(unittest.TestCase):
    def test_values_that_would_break_the_script_are_refused(self) -> None:
        for value in ("2.38'", "2.38\n", "$(id)", ""):
            with self.subTest(value=value), self.assertRaises(linux_portable.PortableError):
                linux_portable.launcher_script(machine="x86_64", interpreter="/lib64/ld.so", glibc=value)


def _head_commit() -> str:
    return subprocess.run(["git", "-C", str(ROOT), "rev-parse", "HEAD"], capture_output=True, text=True,
                          check=True).stdout.strip()


@unittest.skipUnless(POSIX and shutil.which("git"), "the archive keeps POSIX execute bits; needs git")
class BuildPortableTests(unittest.TestCase):
    def setUp(self) -> None:
        self.folder = Path(tempfile.mkdtemp(prefix="nk-test-linux-portable-"))
        self.addCleanup(shutil.rmtree, self.folder, True)
        self.player = self.folder / "nakagawa_player"
        self.player.write_bytes(_elf())
        self.player.chmod(0o755)
        self.sdk = self.folder / "sdk"
        headers = self.sdk / "include" / "SDL3"
        headers.mkdir(parents=True)
        for name in ("SDL.h", "SDL_vulkan.h", "SDL_version.h"):
            (headers / name).write_text("/* fixture */", encoding="ascii")
        (self.sdk / "lib").mkdir()
        (self.sdk / "lib" / "libSDL3.so").write_bytes(_elf())
        self.enterContext(mock.patch.dict(os.environ, SDL3_DIR=str(self.sdk)))
        self.commit = _head_commit()
        self.staged: list[Path] = []

    def _stage(self, dest: Path, player: Path, *, repo: Path) -> dict:
        self.staged.append(dest)
        bin_dir = dest / "bin"
        (bin_dir / "assets" / "fonts" / "ui").mkdir(parents=True)
        shutil.copy2(player, bin_dir / player.name)
        (bin_dir / "libSDL3.so.0").write_bytes(_elf())
        (bin_dir / "libSDL3_ttf.so.0").write_bytes(_elf())
        (bin_dir / "assets" / "fonts" / "ui" / "font.ttf").write_bytes(b"font")
        (dest / "source").mkdir()
        (dest / "source" / "README.md").write_text("source\n", encoding="utf-8")
        (dest / "nakagawa.ico").write_bytes(b"ico")
        (dest / stage_install.MARKER).write_text("{}", encoding="utf-8")
        return {"source_commit": self.commit}

    def _build(self, out: Path, **overrides: Any) -> dict[str, Any]:
        options: dict[str, Any] = {"stage": self._stage, "verify_runtime": None, "run": _objdump("2.35"),
                   "source_date_epoch": "1700000000"}
        options.update(overrides)
        summary: dict[str, Any] = linux_portable.build_portable(self.player, out, **options)
        return summary

    def test_archive_layout_modes_and_sums(self) -> None:
        summary = self._build(self.folder / "out")
        archive = Path(summary["archive"])
        self.assertEqual(archive.name, linux_portable.archive_name(self.commit, "x64"))
        self.assertEqual(summary["glibc_needed"], "2.35")
        self.assertEqual(summary["machine"], "x86_64")
        root = archive.name.removesuffix(".tar.gz")
        with tarfile.open(archive, "r:gz") as tar:
            members = {member.name: member for member in tar.getmembers()}
            launcher = tar.extractfile(f"{root}/nakagawa-recomp").read().decode("utf-8")  # type: ignore[union-attr]
            readme = tar.extractfile(f"{root}/README.txt").read().decode("utf-8")  # type: ignore[union-attr]
            sums = tar.extractfile(f"{root}/SHA256SUMS.txt").read().decode("utf-8")  # type: ignore[union-attr]
            licence = tar.extractfile(f"{root}/LICENSE").read()  # type: ignore[union-attr]
            hashes = {name.removeprefix(f"{root}/"): hashlib.sha256(tar.extractfile(member).read()).hexdigest()  # type: ignore[union-attr]
                      for name, member in members.items() if member.isfile()}
        self.assertTrue(all(name == root or name.startswith(f"{root}/") for name in members), members)
        for name in ("nakagawa-recomp", "README.txt", "LICENSE", "NOTICE.md", "CREDITS.md", "SHA256SUMS.txt",
                     "bin/nakagawa_player", "bin/libSDL3.so.0", "bin/libSDL3_ttf.so.0",
                     "bin/include/SDL3/SDL.h", "bin/include/SDL3/SDL_vulkan.h",
                     "bin/assets/fonts/ui/font.ttf", "source/README.md"):
            self.assertIn(f"{root}/{name}", members)
        self.assertNotIn(f"{root}/{stage_install.MARKER}", members)
        self.assertEqual(members[f"{root}/nakagawa-recomp"].mode, 0o755)
        self.assertEqual(members[f"{root}/bin/nakagawa_player"].mode, 0o755)
        self.assertEqual(members[f"{root}/LICENSE"].mode, 0o644)
        self.assertEqual(members[f"{root}/bin"].mode, 0o755)
        self.assertTrue(all(member.uid == 0 and member.gid == 0 and member.mtime == 1700000000
                            for member in members.values()))
        self.assertEqual(licence, (ROOT / "LICENSE").read_bytes())
        self.assertEqual(hashes.get("bin/include/SDL3/SDL_version.h"), hashlib.sha256(b"/* fixture */").hexdigest())
        self.assertIn("NK_GLIBC_NEEDED='2.35'", launcher)
        self.assertIn("NK_INTERPRETER='/lib64/ld-linux-x86-64.so.2'", launcher)
        for tool in ("GCC 4.9 or newer", "GNU Make 4.0 or newer", "CPython 3.14 or 3.15"):
            self.assertIn(tool, " ".join(readme.split()))
        listed = {name: digest for digest, name in (line.split("  ", 1) for line in sums.splitlines())}
        self.assertEqual(set(listed), set(hashes) - {"SHA256SUMS.txt"})
        self.assertTrue(all(listed[name] == hashes[name] for name in listed))
        self.assertTrue(all(not path.exists() for path in self.staged), "the staging folder was left behind")

    def test_a_newer_library_sets_the_archives_minimum(self) -> None:
        """A developer's archive may need a newer system than a release: its launcher says which."""
        def run(command):
            return _objdump("2.38" if command[-1].endswith("libSDL3_ttf.so.0") else "2.34")(command)

        self.assertEqual(self._build(self.folder / "out", run=run)["glibc_needed"], "2.38")

    def test_headers_must_be_present_and_regular(self) -> None:
        with mock.patch.dict(os.environ, SDL3_DIR=str(self.folder / "absent")):
            with self.assertRaisesRegex(linux_portable.PortableError, "LINUX_PORTABLE_HEADERS"):
                self._build(self.folder / "out")
        provider = linux_portable.nk_doctor_checks.discover_sdl3_provider()
        headers = provider.include_dir / "SDL3"
        with mock.patch.object(linux_portable.nk_doctor_checks, "discover_sdl3_provider", return_value=provider):
            for name in ("SDL.h", "SDL_vulkan.h"):
                with self.subTest(name=name):
                    header = headers / name
                    header.unlink()
                    with self.assertRaisesRegex(linux_portable.PortableError, "LINUX_PORTABLE_HEADERS: missing"):
                        self._build(self.folder / "out")
                    header.touch()
            link = headers / "link.h"
            link.symlink_to(headers / "SDL.h")
            with self.assertRaisesRegex(linux_portable.PortableError, "expected a regular file.*link.h"):
                self._build(self.folder / "out")
            link.unlink()
            (headers / "folder.h").mkdir()
            with self.assertRaisesRegex(linux_portable.PortableError, "expected a regular file.*folder.h"):
                self._build(self.folder / "out")
            (headers / "folder.h").rmdir()
            provider.import_lib.unlink()
            with self.assertRaisesRegex(linux_portable.PortableError, "LINUX_PORTABLE_HEADERS"):
                self._build(self.folder / "out")

    def test_headers_must_match_the_staged_library(self) -> None:
        (self.sdk / "lib" / "libSDL3.so").write_bytes(b"different build")
        with self.assertRaisesRegex(linux_portable.PortableError, "LINUX_PORTABLE_HEADERS"):
            self._build(self.folder / "out")

    def test_archive_bytes_are_reproducible_and_replace_an_older_copy(self) -> None:
        first = Path(self._build(self.folder / "one")["archive"]).read_bytes()
        second_summary = self._build(self.folder / "two")
        self.assertEqual(first, Path(second_summary["archive"]).read_bytes())
        again = self._build(self.folder / "two")
        self.assertEqual(again["sha256"], second_summary["sha256"])
        self.assertEqual(sorted(path.name for path in (self.folder / "two").iterdir()),
                         [Path(second_summary["archive"]).name])

    def test_refusals_are_named(self) -> None:
        def failing(dest, player, *, repo):
            raise stage_install.InstallError("INSTALL_RUNTIME_STAGE_FAILED: no SDL3")
        cases: list[tuple[dict[str, Any], str]] = [
            ({"is_windows": True}, "LINUX_PORTABLE_HOST"),
            ({"stage": failing}, "LINUX_PORTABLE_STAGE_FAILED: INSTALL_RUNTIME_STAGE_FAILED"),
            ({"source_date_epoch": "soon"}, "LINUX_PORTABLE_EPOCH"),
        ]
        for overrides, code in cases:
            with self.subTest(code=code), self.assertRaisesRegex(linux_portable.PortableError, code):
                self._build(self.folder / "refused", **overrides)
        self.assertFalse((self.folder / "refused").exists() and any((self.folder / "refused").iterdir()))
        with self.assertRaisesRegex(linux_portable.PortableError, "LINUX_PORTABLE_PLAYER_MISSING"):
            linux_portable.build_portable(self.folder / "absent", self.folder / "out", stage=self._stage)


_PLAYER = """#!/bin/sh
case $1 in
    --version) echo "Nakagawa Recomp v0.0.0 (commit 0000000)" ;;
    --help) echo "Usage: nakagawa_player [options]" ;;
    --user-data-root)
        [ -n "${FAKE_SCREENSHOT_FAIL:-}" ] && { echo "LAUNCHER_UNAVAILABLE: no SDL3_ttf"; exit 4; }
        [ "$SDL_VIDEODRIVER" = offscreen ] || exit 9
        printf 'BMfake' > "$4" ;;
    *) echo "PLAYER_STARTED $*" ;;
esac
"""


@unittest.skipUnless(POSIX, "the launcher is a POSIX shell script")
class LauncherTests(unittest.TestCase):
    """The launcher run against stand-in system tools: each case is one system it must describe."""

    def setUp(self) -> None:
        self.folder = Path(tempfile.mkdtemp(prefix="nk-test-launcher-"))
        self.addCleanup(shutil.rmtree, self.folder, True)
        self.archive = self.folder / "archive"
        (self.archive / "bin").mkdir(parents=True)
        self.player = self.archive / "bin" / "nakagawa_player"
        self.player.write_text(_PLAYER, encoding="utf-8")
        self.player.chmod(0o755)
        (self.archive / "bin" / "libSDL3.so.0").write_bytes(b"sdl3")
        self.loader = self.folder / "ld-linux-x86-64.so.2"
        self.loader.write_bytes(b"")
        self.fake = self.folder / "fake-bin"
        self.fake.mkdir()
        self.icd = self.folder / "share"
        (self.icd / "vulkan" / "icd.d").mkdir(parents=True)
        (self.icd / "vulkan" / "icd.d" / "lvp_icd.json").write_text("{}", encoding="utf-8")
        self.system(machine="x86_64", glibc="2.39", ldd="\tlibc.so.6 => /lib/libc.so.6 (0x1)\n",
                    ldconfig="\tlibvulkan.so.1 (libc6,x86-64) => /lib/libvulkan.so.1\n")
        self.write_launcher("2.38")

    def write_launcher(self, glibc: str, interpreter: Path | None = None) -> None:
        text = linux_portable.launcher_script(machine="x86_64", interpreter=str(interpreter or self.loader),
                                              glibc=glibc)
        launcher = self.archive / "nakagawa-recomp"
        launcher.write_text(text, encoding="utf-8")
        launcher.chmod(0o755)

    def tool(self, name: str, output: str) -> None:
        path = self.fake / name
        path.write_text("#!/bin/sh\ncat <<'EOF'\n" + output + "EOF\n", encoding="utf-8")
        path.chmod(0o755)

    def system(self, *, machine: str, glibc: str, ldd: str, ldconfig: str) -> None:
        self.tool("uname", machine + "\n")
        self.tool("getconf", f"glibc {glibc}\n")
        self.tool("ldd", ldd)
        self.tool("ldconfig", ldconfig)

    def launch(self, *arguments: str, icd: bool = True, **extra: str) -> subprocess.CompletedProcess[str]:
        env = {"PATH": f"{self.fake}{os.pathsep}{os.environ.get('PATH', '/usr/bin:/bin')}",
               "HOME": str(self.folder / "home"), "TMPDIR": str(self.folder),
               "XDG_CONFIG_DIRS": str(self.folder / "no-config"),
               "XDG_DATA_DIRS": str(self.icd if icd else self.folder / "no-data"), **extra}
        return subprocess.run(["sh", str(self.archive / "nakagawa-recomp"), *arguments], capture_output=True,
                              text=True, env=env, timeout=60, check=False)

    def test_check_passes_on_a_complete_system(self) -> None:
        result = self.launch("--portable-check")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("OK glibc 2.39 (needs 2.38 or newer)", result.stderr)
        self.assertIn("LINUX_PORTABLE_CHECK: PASS\n", result.stderr)
        self.assertNotIn("WARNING", result.stderr)

    def test_start_passes_the_arguments_to_the_player(self) -> None:
        result = self.launch("--iso", "my game.iso")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, "PLAYER_STARTED --iso my game.iso\n")
        self.assertEqual(result.stderr, "")

    def test_old_glibc_is_named_and_the_player_is_not_started(self) -> None:
        self.tool("getconf", "glibc 2.35\n")
        for arguments in (("--portable-check",), ("--portable-selftest",), ("--iso", "x.iso")):
            with self.subTest(arguments=arguments):
                result = self.launch(*arguments)
                self.assertEqual(result.returncode, linux_portable.LAUNCHER_MISSING_EXIT, result.stderr)
                self.assertIn("LINUX_PORTABLE_GLIBC_TOO_OLD: this system has glibc 2.35; the player needs "
                              "glibc 2.38 or newer", result.stderr)
                self.assertNotIn("PLAYER_STARTED", result.stdout)
                self.assertNotIn("PASS", result.stderr)

    def test_glibc_versions_compare_numerically(self) -> None:
        cases = [("2.4", "2.34", True), ("2.34", "2.4", False), ("2.100", "2.39", False), ("2.39", "2.39", True),
                 ("2.38", "2.38.1", True), ("2.38.1", "2.38", False), ("2.99", "3.0", True), ("3.0", "2.99", False)]
        for needed, have, ok in cases:
            with self.subTest(needed=needed, have=have):
                self.write_launcher(needed)
                self.tool("getconf", f"glibc {have}\n")
                result = self.launch("--portable-check")
                self.assertEqual(result.returncode == 0, ok, result.stderr)

    def test_no_glibc_loader_is_named(self) -> None:
        self.write_launcher("2.38", interpreter=self.folder / "absent" / "ld-linux-x86-64.so.2")
        result = self.launch("--portable-check")
        self.assertEqual(result.returncode, linux_portable.LAUNCHER_MISSING_EXIT)
        self.assertIn("LINUX_PORTABLE_GLIBC_MISSING", result.stderr)

    def test_other_architecture_is_named(self) -> None:
        self.tool("uname", "aarch64\n")
        result = self.launch("--iso", "x.iso")
        self.assertEqual(result.returncode, linux_portable.LAUNCHER_MISSING_EXIT)
        self.assertIn("LINUX_PORTABLE_ARCH: this archive holds a x86_64 player; this machine is aarch64",
                      result.stderr)
        self.assertNotIn("PLAYER_STARTED", result.stdout)

    def test_missing_library_is_named(self) -> None:
        self.tool("ldd", "\tlibdecor-0.so.0 => not found\n\tlibc.so.6 => /lib/libc.so.6 (0x1)\n")
        result = self.launch("--portable-check")
        self.assertEqual(result.returncode, linux_portable.LAUNCHER_MISSING_EXIT)
        self.assertIn("LINUX_PORTABLE_LIBRARY_MISSING: libdecor-0.so.0, which bin/nakagawa_player needs, is not "
                      "on this system", result.stderr)

    def test_missing_symbol_version_is_named(self) -> None:
        self.tool("ldd", "bin/x: /lib/libstdc++.so.6: version `GLIBCXX_3.4.32' not found (required by bin/x)\n")
        result = self.launch("--portable-check")
        self.assertEqual(result.returncode, linux_portable.LAUNCHER_MISSING_EXIT)
        self.assertIn("LINUX_PORTABLE_LIBRARY_VERSION_MISSING: bin/nakagawa_player needs GLIBCXX_3.4.32",
                      result.stderr)

    @unittest.skipIf(any(Path("/etc/vulkan/icd.d").glob("*.json")), "this host has a driver in /etc/vulkan")
    def test_missing_vulkan_is_a_warning(self) -> None:
        self.tool("ldconfig", "\tlibc.so.6 (libc6,x86-64) => /lib/libc.so.6\n")
        result = self.launch("--portable-check", icd=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("WARNING LINUX_PORTABLE_VULKAN_LOADER_MISSING", result.stderr)
        self.assertIn("WARNING LINUX_PORTABLE_VULKAN_DRIVER_MISSING", result.stderr)
        self.assertIn("LINUX_PORTABLE_CHECK: PASS with warnings", result.stderr)
        started = self.launch("--iso", "x.iso", icd=False)
        self.assertEqual(started.stdout, "PLAYER_STARTED --iso x.iso\n")

    def test_driver_named_by_the_environment_counts(self) -> None:
        result = self.launch("--portable-check", icd=False,
                             VK_DRIVER_FILES=str(self.icd / "vulkan" / "icd.d" / "lvp_icd.json"))
        self.assertIn("OK a Vulkan driver", result.stderr)

    def test_selftest_runs_the_players_headless_checks(self) -> None:
        result = self.launch("--portable-selftest")
        self.assertEqual(result.returncode, 0, result.stderr)
        for line in ("PASS --version: Nakagawa Recomp v0.0.0", "PASS --help", "PASS --screenshot",
                     "LINUX_PORTABLE_SELFTEST: PASS"):
            self.assertIn(line, result.stderr)
        self.assertEqual([path.name for path in self.folder.glob("nakagawa-selftest.*")], [],
                         "the selftest left its temporary folder")

    def test_selftest_failure_is_reported(self) -> None:
        result = self.launch("--portable-selftest", FAKE_SCREENSHOT_FAIL="1")
        self.assertEqual(result.returncode, 1)
        self.assertIn("FAIL --screenshot", result.stderr)
        self.assertIn("LAUNCHER_UNAVAILABLE: no SDL3_ttf", result.stderr)
        self.assertIn("LINUX_PORTABLE_SELFTEST: FAIL", result.stderr)

    def test_missing_player_is_named(self) -> None:
        self.player.unlink()
        result = self.launch("--portable-check")
        self.assertEqual(result.returncode, linux_portable.LAUNCHER_MISSING_EXIT)
        self.assertIn("LINUX_PORTABLE_PLAYER_MISSING", result.stderr)


_BUILD_SWITCH = "NK_LINUX_PORTABLE_BUILD"


@unittest.skipUnless(os.environ.get(_BUILD_SWITCH) == "1",
                     f"LINUX_PORTABLE_BUILD_NOT_RUN: set {_BUILD_SWITCH}=1 to build the archive with make "
                     "(needs the pinned SDL3 and SDL3_ttf)")
class BuiltArchiveTests(unittest.TestCase):
    """``make linux-portable`` on this checkout, unpacked and started."""

    folder: Path
    archive: Path
    names: list[str]
    root: Path

    @classmethod
    def setUpClass(cls) -> None:
        cls.folder = Path(tempfile.mkdtemp(prefix="nk-test-linux-portable-build-"))
        make = shutil.which("make")
        if make is None:
            raise unittest.SkipTest("LINUX_PORTABLE_BUILD_NOT_RUN: GNU Make is not on PATH")
        out = cls.folder / "out"
        # A scratch BUILD_ROOT: the player is rebuilt there, so nothing is written to the checkout's build/.
        result = subprocess.run([make, "--no-print-directory", "linux-portable", f"PYTHON={sys.executable}",
                                 f"BUILD_ROOT={cls.folder / 'build'}", f"LINUX_PORTABLE_OUT={out}"], cwd=ROOT,
                                capture_output=True, text=True, timeout=3600, check=False)
        if result.returncode != 0:
            shutil.rmtree(cls.folder, True)
            raise AssertionError(f"make linux-portable failed:\n{result.stdout[-4000:]}\n{result.stderr[-4000:]}")
        archives = list(out.glob("*.tar.gz"))
        if len(archives) != 1:
            shutil.rmtree(cls.folder, True)
            raise AssertionError(f"expected one archive in {out}: {archives}")
        cls.archive = archives[0]
        with tarfile.open(cls.archive, "r:gz") as tar:
            cls.names = tar.getnames()
            tar.extractall(cls.folder / "unpacked", filter="data")
        cls.root = cls.folder / "unpacked" / cls.archive.name.removesuffix(".tar.gz")

    @classmethod
    def tearDownClass(cls) -> None:
        shutil.rmtree(cls.folder, True)

    def test_contents(self) -> None:
        root = self.root.name
        for name in ("nakagawa-recomp", "README.txt", "LICENSE", "NOTICE.md", "CREDITS.md", "SHA256SUMS.txt",
                     "bin/nakagawa_player", "bin/libSDL3.so.0", "bin/libSDL3_ttf.so.0",
                     "bin/runtime-manifest.json", "bin/NOTICE.md", "bin/CREDITS.md", "bin/SOURCE.txt",
                     "bin/RELINK.md", "source/LICENSE"):
            self.assertIn(f"{root}/{name}", self.names)
        self.assertTrue(any(name.startswith(f"{root}/bin/THIRD_PARTY_NOTICES") for name in self.names))
        self.assertTrue(any(re.match(rf"{re.escape(root)}/bin/assets/fonts/ui/.+\.(ttf|otf)$", name)
                            for name in self.names))
        self.assertNotIn(f"{root}/{stage_install.MARKER}", self.names)
        self.assertTrue(os.access(self.root / "nakagawa-recomp", os.X_OK))

    def test_every_library_need_is_bundled_or_on_the_allow_list(self) -> None:
        """``ldd`` of the player (no ``LD_LIBRARY_PATH``: its run path is ``$ORIGIN``) and of each bundled
        library (which find each other in ``bin/``, as the loaded player provides them) resolves every
        need to ``bin/`` or to a name in ``host_library_patterns`` (the C library family, its loader,
        ``libgcc_s.so.1``, ``libstdc++.so.6``, ``libvulkan.so.1``) or the kernel's ``linux-vdso.so.1``."""
        bin_dir = (self.root / "bin").resolve()
        files = [bin_dir / "nakagawa_player", *sorted(bin_dir.glob("*.so*"))]
        for path in files:
            env = dict(os.environ)
            env.pop("LD_LIBRARY_PATH", None)
            if path.name != "nakagawa_player":
                env["LD_LIBRARY_PATH"] = str(bin_dir)
            result = subprocess.run(["ldd", str(path)], capture_output=True, text=True, env=env, check=False)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertNotIn("not found", result.stdout + result.stderr)
            for line in result.stdout.splitlines():
                match = re.match(r"\s*(\S+)(?: => (\S+))?", line)
                if not match:
                    continue
                name, resolved = match.group(1), match.group(2)
                bundled = resolved is not None and Path(resolved).resolve().parent == bin_dir
                allowed = package_notices.is_host_library(Path(name).name) or name == "linux-vdso.so.1"
                with self.subTest(file=path.name, need=name):
                    self.assertTrue(bundled or allowed, f"{path.name} needs {line.strip()}, which is neither in "
                                    "bin/ nor on the host allow-list")

    def test_sums_match(self) -> None:
        for line in (self.root / "SHA256SUMS.txt").read_text(encoding="utf-8").splitlines():
            digest, name = line.split("  ", 1)
            self.assertEqual(hashlib.sha256((self.root / name).read_bytes()).hexdigest(), digest, name)

    def test_launcher_selftest_passes(self) -> None:
        result = subprocess.run(["./nakagawa-recomp", "--portable-selftest"], cwd=self.root, capture_output=True,
                                text=True, timeout=300, check=False)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("LINUX_PORTABLE_SELFTEST: PASS", result.stderr)
        self.assertIn("PASS --screenshot", result.stderr)


if __name__ == "__main__":
    unittest.main()
