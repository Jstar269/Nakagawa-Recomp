# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors
"""The on-device toolchain's own code (#360): the build driver and the ld launcher.

tools/android_toolchain.py's LLVM build takes about an hour; the tests cover the decisions
around it: the pinned input, the configure options and the NDK check.

android/toolchain/nk_ld_launcher.c is built with the host compiler and started next to a
stand-in libnk_lld.so and libnk_clang.so, small C programs that record the argv they were given
and exit with the status the test asks for. The launcher reads /proc/self/exe, so this runs on
Linux (WSL included) and is skipped elsewhere; the launcher's text is checked everywhere.

tools/android_toolchain.py's second mode, --build-tree, writes the archives a device builds a
package from; BuildTreeTests runs it on small git repositories made for the test.
"""

from __future__ import annotations

import contextlib
import dataclasses
import hashlib
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
from collections.abc import Callable
from pathlib import Path
from typing import Any
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
LAUNCHER = ROOT / "android" / "toolchain" / "nk_ld_launcher.c"

sys.path.insert(0, str(ROOT / "tools"))

import android_toolchain as toolchain  # noqa: E402

STAND_IN = r"""
#include <stdio.h>
#include <stdlib.h>
int main(int argc, char **argv) {
    FILE *record = fopen(getenv("NK_LD_RECORD"), "w");
    if (record == NULL) return 99;
    for (int i = 0; i < argc; i++) fprintf(record, "%s\n", argv[i]);
    fclose(record);
    return atoi(getenv("NK_LD_STATUS"));
}
"""


@unittest.skipUnless(sys.platform.startswith("linux"), "the launcher reads /proc/self/exe")
class LdLauncherTests(unittest.TestCase):
    _tmp: tempfile.TemporaryDirectory[str]
    folder: Path
    launcher: Path
    stand_in: Path

    @classmethod
    def setUpClass(cls) -> None:
        compiler = shutil.which(os.environ.get("CC", "cc")) or shutil.which("gcc")
        if compiler is None:
            raise unittest.SkipTest("TOOLCHAIN_MISSING: no C compiler")
        cls._tmp = tempfile.TemporaryDirectory(prefix="nk-ld-launcher-")
        root = Path(cls._tmp.name)
        cls.folder = root / "lib" / "arm64"
        cls.folder.mkdir(parents=True)
        cls.launcher = cls.folder / "libnk_ld.so"
        flags = ["-std=c11", "-D_DEFAULT_SOURCE", "-Wall", "-Wextra", "-Werror"]
        subprocess.run([compiler, *flags, "-o", str(cls.launcher), str(LAUNCHER)], check=True)
        # The same bytes under the other role's name, and under a name no role has.
        for name in ("libnk_cc.so", "libnk_other.so"):
            shutil.copy2(cls.launcher, cls.folder / name)
        (root / "stand_in.c").write_bytes(STAND_IN.encode())
        cls.stand_in = root / "stand_in"
        subprocess.run([compiler, *flags, "-o", str(cls.stand_in), str(root / "stand_in.c")], check=True)

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def setUp(self) -> None:
        self.record = self.folder / "record.txt"
        self.record.unlink(missing_ok=True)
        self.lld = self.folder / "libnk_lld.so"
        self.lld.unlink(missing_ok=True)
        self.clang = self.folder / "libnk_clang.so"
        self.clang.unlink(missing_ok=True)

    def install_stand_in(self) -> None:
        shutil.copy2(self.stand_in, self.lld)

    def run_launcher(self, *args: str, status: int = 0, cwd: Path | None = None,
                     name: str = "libnk_ld.so", toolchain_dir: str | None = None) -> subprocess.CompletedProcess[str]:
        env = dict(os.environ, NK_LD_RECORD=str(self.record), NK_LD_STATUS=str(status))
        env.pop("NK_ANDROID_TOOLCHAIN_DIR", None)
        if toolchain_dir is not None:
            env["NK_ANDROID_TOOLCHAIN_DIR"] = toolchain_dir
        return subprocess.run(
            [str(self.folder / name), *args], env=env, cwd=cwd, capture_output=True, text=True, check=False
        )

    def recorded(self) -> list[str]:
        return self.record.read_text().split("\n")[:-1]

    def test_lld_starts_as_ld_lld_with_every_argument_unchanged(self) -> None:
        self.install_stand_in()
        args = ("-o", "out file", "--version-script=a.map", "", "x.o")
        result = self.run_launcher(*args)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.recorded(), ["ld.lld", *args])

    def test_lld_is_found_beside_the_launcher_from_any_working_directory(self) -> None:
        self.install_stand_in()
        result = self.run_launcher("x.o", cwd=Path(self._tmp.name))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.recorded(), ["ld.lld", "x.o"])

    def test_the_exit_status_is_lld_s(self) -> None:
        self.install_stand_in()
        self.assertEqual(self.run_launcher("x.o", status=3).returncode, 3)

    def test_a_missing_lld_returns_127_and_names_it(self) -> None:
        result = self.run_launcher("x.o")
        self.assertEqual(result.returncode, 127)
        self.assertIn(f"libnk_ld: cannot start {self.lld}", result.stderr)
        self.assertFalse(self.record.exists())

    def test_ld_ignores_the_toolchain_folder(self) -> None:
        self.install_stand_in()
        result = self.run_launcher("x.o", toolchain_dir="/somewhere")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.recorded(), ["ld.lld", "x.o"])

    def install_clang(self) -> None:
        shutil.copy2(self.stand_in, self.clang)

    def test_cc_starts_clang_with_the_toolchain_options_before_every_argument(self) -> None:
        self.install_clang()
        args = ("-c", "a b.c", "-o", "", "-DX=1")
        result = self.run_launcher(*args, name="libnk_cc.so", toolchain_dir="/data/tc")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.recorded(), [
            "clang", "--sysroot=/data/tc/sysroot", "-resource-dir=/data/tc/clang-resource",
            "-fuse-ld=lld", f"--ld-path={self.folder}/libnk_ld.so", "-Qunused-arguments", *args])

    def test_cc_without_arguments_gets_only_its_options(self) -> None:
        self.install_clang()
        result = self.run_launcher(name="libnk_cc.so", toolchain_dir="/data/tc")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(len(self.recorded()), 6)

    def test_cc_finds_clang_beside_itself_from_any_working_directory(self) -> None:
        self.install_clang()
        result = self.run_launcher("-c", "x.c", name="libnk_cc.so", toolchain_dir="/t", cwd=Path(self._tmp.name))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.recorded()[0], "clang")

    def test_the_cc_exit_status_is_clang_s(self) -> None:
        self.install_clang()
        self.assertEqual(self.run_launcher("x.c", name="libnk_cc.so", toolchain_dir="/t", status=4).returncode, 4)

    def test_cc_without_the_toolchain_folder_returns_127_and_says_so(self) -> None:
        self.install_clang()
        message = "libnk_cc: NK_ANDROID_TOOLCHAIN_DIR is not set: the app has no complete toolchain unpack"
        for value in (None, ""):
            result = self.run_launcher("x.c", name="libnk_cc.so", toolchain_dir=value)
            self.assertEqual(result.returncode, 127)
            self.assertIn(message, result.stderr)
            self.assertFalse(self.record.exists())

    def test_cc_with_an_overlong_toolchain_folder_returns_127(self) -> None:
        self.install_clang()
        result = self.run_launcher("x.c", name="libnk_cc.so", toolchain_dir="/" + "a" * 5000)
        self.assertEqual(result.returncode, 127)
        self.assertIn("is too long", result.stderr)
        self.assertFalse(self.record.exists())

    def test_a_missing_clang_returns_127_and_names_it(self) -> None:
        result = self.run_launcher("x.c", name="libnk_cc.so", toolchain_dir="/t")
        self.assertEqual(result.returncode, 127)
        self.assertIn(f"libnk_cc: cannot start {self.clang}", result.stderr)

    def test_any_other_name_returns_127_and_names_the_file(self) -> None:
        self.install_stand_in()
        self.install_clang()
        result = self.run_launcher("x.o", name="libnk_other.so", toolchain_dir="/t")
        self.assertEqual(result.returncode, 127)
        self.assertIn(f"{self.folder}/libnk_other.so", result.stderr)
        self.assertFalse(self.record.exists())


class LauncherSourceTests(unittest.TestCase):
    """The launcher's text, which every host can check (the tests above need Linux)."""

    source = LAUNCHER.read_text(encoding="utf-8")

    def test_it_serves_the_two_names_the_build_stages(self) -> None:
        for name in toolchain.LAUNCHER_NAMES:
            self.assertIn(f'"{name}"', self.source)
        self.assertEqual(toolchain.LAUNCHER_NAMES, ("libnk_ld.so", "libnk_cc.so"))

    def test_cc_inserts_the_toolchain_options_after_argv0(self) -> None:
        for option in ('"--sysroot=%s/sysroot"', '"-resource-dir=%s/clang-resource"', '"-fuse-ld=lld"',
                       '"--ld-path=%s/%s"', '"-Qunused-arguments"', "NK_ANDROID_TOOLCHAIN_DIR",
                       "NK_CC_TARGET", "libnk_clang.so"):
            self.assertIn(option, self.source)
        self.assertIn("calloc((size_t)argc + NK_CC_EXTRA + 1", self.source)
        self.assertIn("#define NK_CC_EXTRA 5", self.source)

    def test_every_snprintf_is_checked_and_every_buffer_bounded(self) -> None:
        calls = re.findall(r"\bsnprintf\(", self.source)
        checks = re.findall(r"snprintf\([^;]*;\s*if \(written < 0 \|\| \(size_t\)written >= sizeof\(", self.source)
        self.assertEqual(len(calls), 5)
        self.assertEqual(len(checks), len(calls))
        for unsafe in ("sprintf(", "strcpy(", "strcat(", "gets("):
            self.assertNotIn(unsafe, self.source.replace("snprintf(", ""))

    def test_the_header_documents_both_roles(self) -> None:
        header = self.source.split("#if", 1)[0]
        for text in ("libnk_ld.so", "libnk_cc.so", "libnk_lld.so", "libnk_clang.so", "ld.lld",
                     "NK_ANDROID_TOOLCHAIN_DIR", "127"):
            self.assertIn(text, header)
        self.assertTrue(self.source.startswith("/* SPDX-License-Identifier: GPL-3.0-or-later */\n"
                                               "/* Copyright (C) 2026 the Nakagawa Recomp authors */\n"))


def _config(work: Path) -> toolchain.Config:
    return toolchain.Config(
        llvm_tarball=work / "llvm.tar.xz", bionic=work / "bionic", extra=work / "extra",
        work=work, cmake="cmake", ninja="ninja", jobs=3, host_cc="gcc", host_cxx="g++",
        make_tarball=work / "make.tar.gz", sh="sh", python_tarball=work / "python.tar.gz")


class PinTests(unittest.TestCase):
    def test_the_tarball_must_match_the_pinned_sha256(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            tarball = Path(tmp) / "llvm.tar.xz"
            with self.assertRaisesRegex(toolchain.ToolchainError, "missing"):
                toolchain.verify_tarball(tarball)
            tarball.write_bytes(b"not llvm")
            with self.assertRaisesRegex(toolchain.ToolchainError, "pinned"):
                toolchain.verify_tarball(tarball)
            toolchain.verify_tarball(tarball, hashlib.sha256(b"not llvm").hexdigest())

    def test_the_source_is_extracted_only_from_a_checked_tarball(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            cfg = _config(Path(tmp))
            cfg.llvm_tarball.write_bytes(b"not llvm")
            with self.assertRaisesRegex(toolchain.ToolchainError, "pinned"):
                toolchain.extract_source(cfg, cfg.identities())
            self.assertFalse(cfg.src.exists())

    def test_the_pin_names_one_release(self) -> None:
        self.assertEqual(toolchain.LLVM_TARBALL, "llvm-project-23.1.8.src.tar.xz")
        self.assertRegex(toolchain.LLVM_SHA256, r"^[0-9a-f]{64}$")
        self.assertIn(f"llvmorg-{toolchain.LLVM_VERSION}/", toolchain.LLVM_URL)
        self.assertTrue(toolchain.LLVM_URL.endswith(toolchain.LLVM_TARBALL))


class HostPrebuiltTests(unittest.TestCase):
    """Synthetic LLVM release layout and verifier. See llvmorg-23.1.8 and #4934, December 18."""

    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory(prefix="nk-host-")
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.archive = self.root / "LLVM-23.1.8-Linux-X64.tar.xz"
        self.bundle = Path(f"{self.archive}.jsonl")
        self.bundle.write_bytes(b"signed")
        self.cfg = dataclasses.replace(_config(self.root), host_prebuilt=self.archive)
        self.folder = self.cfg.build / "host"
        self.enterContext(mock.patch("platform.system", return_value="Linux"))
        self.enterContext(mock.patch("platform.machine", return_value="x86_64"))
        self.enterContext(mock.patch.object(toolchain, "EXE", ""))
        self.build_command = self.enterContext(mock.patch.object(toolchain, "_run"))
        self.verify = self.enterContext(mock.patch.object(subprocess, "run", side_effect=self.command))

    def command(self, command: list[str], **kwargs: Any) -> subprocess.CompletedProcess[str]:
        program = Path(command[0]).name.removesuffix(".exe")
        banner = {"clang": "clang version 23.1.8", "ld.lld": "LLD 23.1.8"}.get(program, "")
        return subprocess.CompletedProcess(command, 0, banner, "")

    def release(self, *, missing: str = "", extra: str = "", link: str = "") -> None:
        programs = ("clang-23", "clang++", "ld.lld", "lld", "llvm-ar", "llvm-ranlib", "llvm-readobj",
                    "llvm-objcopy", "llvm-nm", "llvm-strip", "llvm-readelf")
        with tarfile.open(self.archive, "w:xz") as tar:
            root = self.archive.name.removesuffix(".tar.xz")
            files = [f"bin/{p}{toolchain.EXE}" for p in programs]
            if not link:
                files.append(f"bin/clang{toolchain.EXE}")
            for name in [*files, "lib/clang/23/include/stddef.h", extra]:
                if name and name != missing:
                    member = tarfile.TarInfo(f"{root}/{name}")
                    member.size = 1
                    member.mode = 0o755
                    tar.addfile(member, io.BytesIO(b"x"))
            if link:
                member = tarfile.TarInfo(f"{root}/bin/clang")
                member.type, member.linkname = tarfile.SYMTYPE, link
                tar.addfile(member)
        self.pin = (self.archive.name, toolchain.sha256_file(self.archive), toolchain.sha256_file(self.bundle))
        self.enterContext(mock.patch.dict(toolchain.HOST_PREBUILTS, {toolchain.platform.system(): self.pin}))

    def build(self) -> None:
        toolchain.stage_host(self.cfg, self.cfg.identities())

    def test_only_tablegen_is_built_and_switching_routes_clears_the_host(self) -> None:
        self.release(link="clang-23" if os.name != "nt" else "")
        self.build()
        self.assertEqual(self.build_command.call_args.args[0][4:], ["llvm-min-tblgen", "llvm-tblgen", "clang-tblgen"])
        check = self.verify.call_args_list[0].args[0]
        self.assertEqual(check[:4], ["gh", "attestation", "verify", str(self.archive)])
        self.assertIn(str(self.bundle), check)
        self.assertIn("llvm/llvm-project", check)
        self.assertIn("https://github.com/llvm/llvm-project/.github/workflows/release-binaries.yml"
                      "@refs/tags/llvmorg-23.1.8", check)
        self.assertEqual((self.cfg.host_bin / "clang").read_bytes(), b"x")
        self.assertTrue(os.access(self.cfg.host_bin / "clang", os.X_OK))
        self.assertTrue((self.cfg.host_bin.parent / "lib/clang/23/include/stddef.h").is_file())
        self.assertIn(f"-DLLVM_NATIVE_TOOL_DIR={self.folder / 'bin'}", toolchain.device_configure(self.cfg))
        self.build()
        self.assertEqual(self.build_command.call_count, 2)
        source = _config(self.root)
        with mock.patch.dict(toolchain.HOST_PREBUILTS, clear=True):
            toolchain.stage_host(source, source.identities())
        self.assertFalse((self.cfg.host_bin / "clang").exists())
        self.assertEqual(self.build_command.call_args.args[0][4:], list(toolchain.HOST_TOOLS))

    def test_host_pins_and_inventory_reach_every_consumer(self) -> None:
        self.release()
        original = self.cfg.identities()
        for change in (mock.patch.dict(toolchain.HOST_PREBUILTS, Linux=(self.pin[0], "a", self.pin[2])),
                       mock.patch.dict(toolchain.HOST_PREBUILTS, Linux=(*self.pin[:2], "b")),
                       mock.patch.object(toolchain, "HOST_PROGRAMS", ("clang",)),
                       mock.patch.object(toolchain, "HOST_TABLEGEN", ("llvm-tblgen",))):
            with change:
                changed = self.cfg.identities()
                self.assertEqual({k for k in changed if original[k] != changed[k]}, FROM_HOST)

    def test_wrong_compiler_version_stops_before_cmake(self) -> None:
        self.release()
        self.verify.side_effect = [subprocess.CompletedProcess([], 0, "", ""),
                                   subprocess.CompletedProcess([], 0, "clang version 23.1.7", "")]
        with self.assertRaisesRegex(toolchain.ToolchainError, "expected clang version 23.1.8"):
            self.build()
        self.build_command.assert_not_called()

    def test_damaged_download_can_be_replaced_and_retried(self) -> None:
        self.release()
        good = self.archive.read_bytes()
        for bad in (good[:40], good[:-1] + bytes([good[-1] ^ 1])):
            self.archive.write_bytes(bad)
            with self.assertRaisesRegex(toolchain.ToolchainError, "sha256"):
                self.build()
            self.verify.assert_not_called()
            self.assertFalse((self.folder / ".done").exists())
        self.archive.write_bytes(good)
        self.build()
        self.assertTrue(toolchain._done(self.folder, self.cfg.identities()["host"]))

    def test_verification_is_required_before_extraction(self) -> None:
        self.release()
        for failure in (FileNotFoundError("gh"), subprocess.CompletedProcess([], 1, "", "bad signature")):
            self.verify.side_effect = [failure]
            with self.assertRaisesRegex(toolchain.ToolchainError, "attestation"):
                self.build()
            self.assertFalse(self.cfg.host_bin.exists())
        self.bundle.write_bytes(b"wrong")
        with self.assertRaisesRegex(toolchain.ToolchainError, "jsonl.*sha256"):
            self.build()
        self.bundle.unlink()
        with self.assertRaisesRegex(toolchain.ToolchainError, "jsonl.*missing"):
            self.build()

    def test_incomplete_or_unsafe_archive_cannot_finish(self) -> None:
        for args, reason in [({"missing": "bin/llvm-ar"}, "llvm-ar"),
                             ({"missing": "lib/clang/23/include/stddef.h"}, "headers"),
                             ({"extra": "lib/clang/23/include/../../../../../../outside"}, "unsafe"),
                             ({"link": "../../../../outside"}, "unsafe")]:
            with self.subTest(args):
                self.release(**args)
                with self.assertRaisesRegex(toolchain.ToolchainError, reason):
                    self.build()
                self.assertFalse((self.folder / ".done").exists())
                self.assertFalse(list(self.root.rglob("outside")))

    def test_no_windows_x64_pin_or_other_architecture(self) -> None:
        with mock.patch("platform.system", return_value="Windows"), mock.patch("platform.machine", return_value="AMD64"):
            with self.assertRaisesRegex(toolchain.ToolchainError, "Windows.*23.1.8"):
                self.build()
        with mock.patch("platform.machine", return_value="arm64"):
            with self.assertRaisesRegex(toolchain.ToolchainError, "arm64"):
                self.build()

    def test_windows_layout_with_a_synthetic_pin(self) -> None:
        with mock.patch("platform.system", return_value="Windows"), mock.patch("platform.machine", return_value="AMD64"), \
                mock.patch.object(toolchain, "EXE", ".exe"):
            self.archive = self.root / "clang+llvm-23.1.8-x86_64-pc-windows-msvc.tar.xz"
            self.bundle = Path(f"{self.archive}.jsonl")
            self.bundle.write_bytes(b"signed")
            self.cfg = dataclasses.replace(self.cfg, host_prebuilt=self.archive)
            self.release()
            self.build()
            self.assertTrue(Path(self.cfg.tool("ld.lld")).is_file())


class ConfigureTests(unittest.TestCase):
    def setUp(self) -> None:
        self.cfg = _config(Path("/w"))

    def test_every_llvm_build_is_aarch64_only_and_links_one_at_a_time(self) -> None:
        for command in (toolchain.host_configure(self.cfg), toolchain.device_configure(self.cfg)):
            self.assertIn("-DLLVM_TARGETS_TO_BUILD=AArch64", command)
            self.assertIn("-DLLVM_PARALLEL_LINK_JOBS=1", command)
            self.assertIn("-DLLVM_ENABLE_ZLIB=OFF", command)

    def test_build_paths_are_mapped_out_of_the_binaries(self) -> None:
        maps = self.cfg.prefix_maps()
        self.assertIn("=/llvm-src", maps)
        self.assertIn("=/llvm-build", maps)
        for command in (toolchain.host_configure(self.cfg), toolchain.runtimes_configure(self.cfg),
                        toolchain.device_configure(self.cfg)):
            self.assertTrue(any(maps in option for option in command if option.startswith("-DCMAKE_C_FLAGS=")))

    def test_the_source_and_build_folders_do_not_nest(self) -> None:
        # Nested folders would match both prefix maps, and which one clang applies would then
        # decide the paths in the binaries.
        self.assertFalse(self.cfg.build.is_relative_to(self.cfg.src))
        self.assertFalse(self.cfg.src.is_relative_to(self.cfg.build))
        for folder in (self.cfg.sysroot, self.cfg.resource, self.cfg.host_bin):
            self.assertTrue(folder.is_relative_to(self.cfg.build), folder)

    def test_the_device_build_uses_only_the_project_runtimes(self) -> None:
        command = toolchain.device_configure(self.cfg)
        link = next(o for o in command if o.startswith("-DCMAKE_EXE_LINKER_FLAGS="))
        for flag in ("-rtlib=compiler-rt", "-unwindlib=libunwind", "-stdlib=libc++", "-static-libstdc++"):
            self.assertIn(flag, link)
        self.assertIn(f"-DCMAKE_SYSROOT={self.cfg.sysroot}", command)
        self.assertIn(f"-DLLVM_NATIVE_TOOL_DIR={self.cfg.host_bin}", command)
        compilers = [o for o in command if o.startswith("-DCMAKE_C") and "COMPILER=" in o]
        self.assertTrue(compilers)
        for option in compilers:
            self.assertIn(str(self.cfg.host_bin), option)
        self.assertFalse(any("ndk" in option.lower() for option in command))

    def test_the_runtimes_are_static(self) -> None:
        command = toolchain.runtimes_configure(self.cfg)
        for library in ("LIBUNWIND", "LIBCXXABI", "LIBCXX"):
            self.assertIn(f"-D{library}_ENABLE_SHARED=OFF", command)
        self.assertIn("-DLIBCXX_STATICALLY_LINK_ABI_IN_STATIC_LIBRARY=ON", command)

    def test_libraries_android_lacks_are_not_linked(self) -> None:
        # A static-library try-compile finds every library, so libc++.a would carry
        # dependent-library entries for pthread and rt, which no Android link can resolve.
        command = toolchain.runtimes_configure(self.cfg)
        for option in ("LIBCXX_HAS_PTHREAD_LIB", "LIBCXX_HAS_RT_LIB", "LIBCXX_HAS_ATOMIC_LIB",
                       "LIBCXXABI_HAS_PTHREAD_LIB", "LIBUNWIND_HAS_PTHREAD_LIB",
                       "COMPILER_RT_HAS_GCC_LIB"):
            self.assertIn(f"-D{option}=OFF", command)


class NdkCheckTests(unittest.TestCase):
    def test_a_binary_with_the_ndk_libcxx_is_refused(self) -> None:
        data = b"\x7fELF...NSt3__112system_errorE\0...NSt6__ndk112bad_weak_ptrE\0"
        with self.assertRaisesRegex(toolchain.ToolchainError, "1 names from the NDK"):
            toolchain.check_no_ndk_runtime(data, "clang")

    def test_a_binary_without_the_project_libcxx_is_refused(self) -> None:
        with self.assertRaisesRegex(toolchain.ToolchainError, "no std::__1"):
            toolchain.check_no_ndk_runtime(b"\x7fELF...main\0", "clang")

    def test_a_binary_with_the_project_libcxx_passes(self) -> None:
        toolchain.check_no_ndk_runtime(b"\x7fELF...NSt3__112system_errorE\0", "clang")

    def test_the_device_binaries_are_linked_without_a_symbol_table(self) -> None:
        # lld writes .symtab differently from link to link; see DEVICE_LINK.
        self.assertIn("-Wl,--strip-all", toolchain.DEVICE_LINK)
        self.assertIn("-Wl,--build-id=sha1", toolchain.DEVICE_LINK)


class ThirdPartyNoticeTests(unittest.TestCase):
    def write_sources(self, src: Path, *, drop: str | None = None) -> None:
        for relative, _first, last, marker in toolchain.LLVM_THIRD_PARTY_EXCERPTS:
            lines = [f"line {n}" for n in range(1, last + 6)]
            if relative != drop:
                lines[last - 1] = f"line {last} {marker}"
            (src / relative).parent.mkdir(parents=True, exist_ok=True)
            (src / relative).write_text("\n".join(lines) + "\n", encoding="utf-8")

    def test_each_header_notice_is_copied_with_its_source_path_and_lines(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            src = Path(tmp)
            self.write_sources(src)
            text = toolchain.third_party_notices(src)
            for relative, first, last, marker in toolchain.LLVM_THIRD_PARTY_EXCERPTS:
                self.assertIn(f"==== {relative}, lines {first}-{last} ====", text)
                self.assertIn(f"line {last} {marker}", text)
                self.assertNotIn(f"line {last + 1}\n", text.split(f"==== {relative},")[1].split("====")[1])

    def test_a_notice_that_moved_is_refused(self) -> None:
        relative = toolchain.LLVM_THIRD_PARTY_EXCERPTS[0][0]
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            self.write_sources(Path(tmp), drop=relative)
            with self.assertRaisesRegex(toolchain.ToolchainError, "no longer hold"):
                toolchain.third_party_notices(Path(tmp))

    def test_the_known_third_party_code_is_covered(self) -> None:
        covered = {path for path, *_ in toolchain.LLVM_THIRD_PARTY_EXCERPTS}
        covered.update(toolchain.LLVM_THIRD_PARTY_FILES)
        for path in ("llvm/lib/Support/COPYRIGHT.regex", "llvm/lib/Support/BLAKE3/LICENSE",
                     "llvm/lib/Support/xxhash.cpp", "llvm/lib/Support/ConvertUTF.cpp",
                     "llvm/lib/Support/MD5.cpp", "libcxx/src/ryu/d2s.cpp"):
            self.assertIn(path, covered)


def _elf(machine: int = 183, kind: int = 3) -> bytes:
    return b"ELF" + bytes(9) + kind.to_bytes(2, "little") + machine.to_bytes(2, "little") + bytes(44)


class MakeTests(unittest.TestCase):
    def setUp(self) -> None:
        self.cfg = _config(Path(tempfile.gettempdir()) / "nk-tc-make")

    def test_make_is_built_from_its_pinned_release(self) -> None:
        self.assertRegex(toolchain.MAKE_SHA256, r"^[0-9a-f]{64}$")
        self.assertTrue(toolchain.MAKE_URL.startswith("https://ftp.gnu.org/gnu/make/"))
        self.assertTrue(toolchain.MAKE_URL.endswith(f"/make-{toolchain.MAKE_VERSION}.tar.gz"))

    def test_an_unchecked_make_tarball_is_refused_before_extraction(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            cfg = _config(Path(tmp))
            cfg.make_tarball.write_bytes(b"not make")
            with self.assertRaisesRegex(toolchain.ToolchainError, "pinned"):
                toolchain.stage_make(cfg, cfg.identities())
            self.assertFalse(cfg.make_src.exists())

    def test_make_is_configured_for_the_device_with_the_project_clang(self) -> None:
        command, env = toolchain.make_configure(self.cfg)
        self.assertEqual(command[0], "sh")
        self.assertEqual(command[1], "../../src/make-4.4.1/configure")
        cc = next(arg for arg in command if arg.startswith("CC="))
        self.assertIn(Path(self.cfg.tool("clang")).as_posix(), cc)
        self.assertIn(f"--target={toolchain.TRIPLE}", cc)
        self.assertIn(f"--sysroot={self.cfg.sysroot.as_posix()}", cc)
        self.assertNotIn("\\", cc)
        self.assertIn("--host=aarch64-linux-android", command)
        self.assertIn("CFLAGS=-O2 -ffile-prefix-map=../../src/make-4.4.1=/make-src", command)
        self.assertIn("-Wl,--strip-all", next(arg for arg in command if arg.startswith("LDFLAGS=")))
        self.assertEqual(env, {"MSYS2_ARG_CONV_EXCL": "*"})

    def test_configure_runs_with_the_tools_beside_the_given_shell(self) -> None:
        shell = Path(tempfile.gettempdir()) / "posix" / "bin" / "sh"
        cfg = toolchain.Config(**{**self.cfg.__dict__, "sh": str(shell)})
        _command, env = toolchain.make_configure(cfg)
        self.assertTrue(env["PATH"].startswith(f"{shell.parent}{os.pathsep}"))

    def test_make_does_not_use_posix_spawn(self) -> None:
        # Bionic has no confstr(), which make's posix_spawn path needs.
        self.assertIn("--disable-posix-spawn", toolchain.MAKE_CONFIGURE)

    def test_the_device_make_must_be_a_pie_aarch64_elf(self) -> None:
        work = Path(tempfile.gettempdir()) / "nk-tc-work"
        toolchain.check_device_executable(_elf(), "make", work)
        for bad in (_elf(machine=62), _elf(kind=2), b"MZ" + bytes(62)):
            with self.assertRaisesRegex(toolchain.ToolchainError, "AArch64"):
                toolchain.check_device_executable(bad, "make", work)

    def test_the_device_make_must_not_name_the_build_folder(self) -> None:
        work = Path(tempfile.gettempdir()) / "nk-tc-work"
        with self.assertRaisesRegex(toolchain.ToolchainError, "build path"):
            toolchain.check_device_executable(_elf() + work.as_posix().encode() + b"/x.c", "make", work)


def _python_release(path: Path, *, extra: dict[str, bytes] | None = None, link: str | None = None) -> str:
    """A tarball in the CPython Android release layout; returns its SHA-256."""
    files = {
        "prefix/lib/libpython3.15.so": b"libpython",
        "prefix/lib/libpython3.so": b"stable abi stub",
        "prefix/lib/libssl_python.so": b"ssl",
        "prefix/lib/libcrypto.so": b"plain crypto",
        "prefix/lib/pkgconfig/python3.pc": b"pc",
        "prefix/include/python3.15/Python.h": b"/* Python.h */",
        "prefix/lib/python3.15/LICENSE.txt": b"PSF licence",
        "prefix/lib/python3.15/os.py": b"# os",
        "prefix/lib/python3.15/__pycache__/os.cpython-315.pyc": b"pyc",
        "prefix/lib/python3.15/lib-dynload/_ssl.cpython-315-aarch64-linux-android.so": b"elf",
        "README.md": b"readme",
        **(extra or {}),
    }
    with tarfile.open(path, "w:gz") as tar:
        for name, data in files.items():
            info = tarfile.TarInfo(name)
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
        if link is not None:
            info = tarfile.TarInfo(link)
            info.type = tarfile.SYMTYPE
            info.linkname = "elsewhere"
            tar.addfile(info)
    return hashlib.sha256(path.read_bytes()).hexdigest()


class PythonTests(unittest.TestCase):
    def test_python_is_the_pinned_official_release(self) -> None:
        self.assertRegex(toolchain.PYTHON_SHA256, r"^[0-9a-f]{64}$")
        self.assertEqual(toolchain.PYTHON_URL, "https://www.python.org/ftp/python/3.15.3/"
                         "python-3.15.3-aarch64-linux-android.tar.gz")
        for _name, digest, url in toolchain.PYTHON_NOTICES:
            self.assertRegex(digest, r"^[0-9a-f]{64}$")
            self.assertTrue(url.startswith("https://"))

    def test_an_unchecked_python_release_is_refused(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            tarball = Path(tmp) / "python.tar.gz"
            _python_release(tarball)
            with self.assertRaisesRegex(toolchain.ToolchainError, "pinned"):
                toolchain.read_python_package(tarball)

    def test_the_apk_takes_libpython_its_libraries_and_the_stdlib(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            tarball = Path(tmp) / "python.tar.gz"
            package = toolchain.read_python_package(tarball, _python_release(tarball))
        self.assertEqual(sorted(package.libraries), ["libpython3.15.so", "libssl_python.so"])
        self.assertEqual(list(package.headers), ["include/python3.15/Python.h"])
        self.assertEqual(sorted(package.stdlib), [
            "lib/python3.15/LICENSE.txt",
            "lib/python3.15/lib-dynload/_ssl.cpython-315-aarch64-linux-android.so",
            "lib/python3.15/os.py"])
        self.assertTrue(package.stdlib[
            "lib/python3.15/lib-dynload/_ssl.cpython-315-aarch64-linux-android.so"].executable)
        self.assertFalse(package.stdlib["lib/python3.15/os.py"].executable)
        self.assertEqual(package.license, b"PSF licence")

    def test_a_link_where_a_file_belongs_is_refused(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            tarball = Path(tmp) / "python.tar.gz"
            digest = _python_release(tarball, link="prefix/lib/python3.15/site.py")
            with self.assertRaisesRegex(toolchain.ToolchainError, "not a regular file"):
                toolchain.read_python_package(tarball, digest)

    def test_a_different_layout_is_refused(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            tarball = Path(tmp) / "python.tar.gz"
            with tarfile.open(tarball, "w:gz") as tar:
                info = tarfile.TarInfo("prefix/lib/libpython3.14.so")
                tar.addfile(info, io.BytesIO(b""))
            digest = hashlib.sha256(tarball.read_bytes()).hexdigest()
            with self.assertRaisesRegex(toolchain.ToolchainError, "release layout"):
                toolchain.read_python_package(tarball, digest)

    def test_the_launcher_finds_the_release_libraries_beside_itself(self) -> None:
        cfg = _config(Path(tempfile.gettempdir()) / "nk-tc-py")
        command = toolchain.python_launcher_command(cfg, ["libcrypto_python.so", "libpython3.15.so"])
        self.assertIn("-Wl,-rpath,$ORIGIN", command)
        # Each prefix map is its own argument; joined, clang reads one map with a garbage value.
        self.assertIn(f"-ffile-prefix-map={cfg.src}=/llvm-src", command)
        self.assertIn(f"-ffile-prefix-map={cfg.build}=/llvm-build", command)
        self.assertFalse([option for option in command if option.count("-ffile-prefix-map=") > 1])
        # Every library is linked, used or not, so the extension modules find it loaded.
        start = command.index("-Wl,--no-as-needed")
        self.assertEqual(command[start + 1:start + 4],
                         ["-l:libcrypto_python.so", "-l:libpython3.15.so", "-Wl,--as-needed"])

    def test_a_licence_file_that_changed_is_refused(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            path = Path(tmp) / "LICENSE"
            path.write_bytes(b"changed")
            with self.assertRaisesRegex(toolchain.ToolchainError, "pinned"):
                toolchain.read_pinned(path, hashlib.sha256(b"original").hexdigest(), "https://example.invalid/")
            self.assertEqual(toolchain.read_pinned(path, hashlib.sha256(b"changed").hexdigest(), "u"), b"changed")


class MakeNoticeTests(unittest.TestCase):
    """make's notices in the APK: its licence and where its corresponding source is."""

    reference = {"repository": "https://example.invalid/nakagawa", "commit": "0123abc", "local_changes": False}

    def test_the_staged_notices_say_where_make_s_source_is(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            source = Path(tmp) / "make-src"
            source.mkdir()
            (source / "COPYING").write_bytes(b"GPL-3.0 text")
            toolchain.stage_make_notices(source, Path(tmp) / "NOTICES", self.reference)
            folder = Path(tmp) / "NOTICES" / "make"
            self.assertEqual(sorted(path.name for path in folder.iterdir()), ["COPYING", "SOURCE.txt"])
            self.assertEqual((folder / "COPYING").read_bytes(), b"GPL-3.0 text")
            text = (folder / "SOURCE.txt").read_text(encoding="utf-8")
        for expected in (toolchain.MAKE_TARBALL, toolchain.MAKE_URL, toolchain.MAKE_SHA256,
                         "tools/android_toolchain.py", "tools/android_sysroot.py",
                         "https://example.invalid/nakagawa", "0123abc", *toolchain.MAKE_CONFIGURE):
            self.assertIn(expected, text)
        self.assertNotIn("local changes", text)

    def test_a_build_with_local_changes_says_so(self) -> None:
        text = toolchain.make_source_notice({**self.reference, "local_changes": True})
        self.assertIn("local changes", text)

    def test_stage_output_stages_them(self) -> None:
        # stage_output needs a full toolchain build; it must use this step, not copy COPYING alone.
        source = Path(toolchain.__file__).read_text(encoding="utf-8")
        body = source[source.index("def stage_output("):source.index("def main(")]
        self.assertIn('stage_make_notices(cfg.make_src, assets / "NOTICES"', body)


class ProjectNoticeTests(unittest.TestCase):
    """The APK carries the desktop packages' notice bundle, and refuses to stage without it."""

    def test_the_bundle_holds_the_project_pages_and_component_texts(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            toolchain.stage_project_notices(Path(tmp) / "NOTICES")
            folder = Path(tmp) / "NOTICES" / "project"
            names = {path.name for path in folder.iterdir()}
            self.assertLessEqual({"NOTICE.md", "CREDITS.md", "THIRD_PARTY_NOTICES.txt", "THIRD_PARTY_NOTICES", "SOURCE.txt"}, names)
            texts = {path.name for path in (folder / "THIRD_PARTY_NOTICES").iterdir()}
            for notice in ("rcheevos.txt", "JPCSP.txt", "uOFW.txt", "PSPSDK.txt"):
                self.assertIn(notice, texts)

    def test_a_tree_without_the_pages_stops_the_stage(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            root = Path(tmp) / "repo"
            (root / "assets").mkdir(parents=True)
            shutil.copy2(Path(toolchain.__file__).resolve().parent.parent / "assets" / "third_party_components.json",
                         root / "assets" / "third_party_components.json")
            with self.assertRaises(Exception) as caught:
                toolchain.stage_project_notices(Path(tmp) / "NOTICES", repo_root=root)
            self.assertIn("LICENSE_TEXT_MISSING", str(caught.exception))
            self.assertFalse((Path(tmp) / "NOTICES" / "project").exists())

    def test_stage_output_stages_them(self) -> None:
        source = Path(toolchain.__file__).read_text(encoding="utf-8")
        body = source[source.index("def stage_output("):source.index("def main(")]
        self.assertIn('stage_project_notices(assets / "NOTICES")', body)


class GradleWiringTests(unittest.TestCase):
    """The app bundles the staged toolchain only when nk.toolchain names a staged folder."""

    gradle = (Path(__file__).resolve().parent.parent / "android" / "app" / "build.gradle.kts").read_text(
        encoding="utf-8")

    def test_the_staged_folders_are_the_app_s_sources(self) -> None:
        self.assertIn('findProperty("nk.toolchain")', self.gradle)
        # stage_output writes jniLibs/arm64-v8a/ and assets/toolchain/ under --out.
        self.assertIn('jniLibs.directories.add(File(toolchain, "jniLibs").path)', self.gradle)
        self.assertIn('assets.directories.add(File(toolchain, "assets").path)', self.gradle)

    def test_a_folder_that_was_not_staged_is_refused(self) -> None:
        self.assertIn('File(dir, "toolchain-manifest.json").isFile', self.gradle)

    def test_a_bundled_title_without_its_image_or_package_is_refused(self) -> None:
        # stageBundledAssets is a Sync, which skips a missing source file without an error
        # (audit F-6fa82be1), so the nk.titles parse checks both files before any task runs.
        parse = re.search(r'val titles: List<BundledTitle> = .*?\n    }\n', self.gradle, re.S)
        self.assertIsNotNone(parse, "build.gradle.kts parses nk.titles")
        assert parse is not None
        self.assertIn('readPackage("nk.titles \'$id\'", dir)', parse.group(0))
        self.assertIn("require(image.isFile)", parse.group(0))
        self.assertIn('from(title.image) { into("app/titles/${title.id}")', self.gradle)
        self.assertIn('from(File(title.dir, "package.json")) { into("app/titles/${title.id}") }',
                      self.gradle)

    def test_the_toolchain_is_bundled_for_arm64_only(self) -> None:
        self.assertIn('require(abis == listOf("arm64-v8a"))', self.gradle)

    def test_native_libraries_stay_extracted_so_they_can_run(self) -> None:
        self.assertIn("useLegacyPackaging = true", self.gradle)

    def test_the_apk_ships_the_staged_bytes(self) -> None:
        # AGP's NDK strip rewrites .shstrtab even in a binary linked --strip-all.
        self.assertIn('File(dir, "jniLibs/arm64-v8a").listFiles()?.forEach { keepDebugSymbols += "**/${it.name}" }',
                      self.gradle)


JAVA_SOURCES = Path(__file__).resolve().parent.parent / "android" / "app" / "src" / "main" / "java"
ARCHIVE_JAVA = JAVA_SOURCES / "io" / "github" / "jstar269" / "nakagawa" / "ToolchainArchive.java"
#: Runs ToolchainArchive.unpack(<archive>, <folder>) and prints the file count, or REFUSED and why.
ARCHIVE_MAIN = """package io.github.jstar269.nakagawa;
public final class ArchiveMain {
    public static void main(String[] args) throws Exception {
        try (java.io.InputStream in = new java.io.FileInputStream(args[0])) {
            System.out.println("FILES " + (args.length == 1 ? ToolchainArchive.count(in)
                : ToolchainArchive.unpack(in, new java.io.File(args[1]))));
        } catch (java.io.IOException e) {
            System.out.println("REFUSED " + e.getMessage());
            System.exit(3);
        }
    }
}
"""


@unittest.skipIf(shutil.which("javac") is None or shutil.which("java") is None, "needs a JDK")
class ToolchainArchiveTests(unittest.TestCase):
    """The app's unpacker for assets/toolchain/*.tar, run on archives the staging step writes."""

    classes: Path
    _tmp: tempfile.TemporaryDirectory[str]

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="nk-tc-java-")
        root = Path(cls._tmp.name)
        main = root / "src" / "io" / "github" / "jstar269" / "nakagawa" / "ArchiveMain.java"
        main.parent.mkdir(parents=True)
        main.write_text(ARCHIVE_MAIN, encoding="utf-8")
        cls.classes = root / "classes"
        subprocess.run(["javac", "--release", "17", "-Xlint:all", "-Werror", "-d", str(cls.classes),
                        str(ARCHIVE_JAVA), str(main)], check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def unpack(self, archive: Path, target: Path) -> subprocess.CompletedProcess[str]:
        return subprocess.run(["java", "-cp", str(self.classes), "io.github.jstar269.nakagawa.ArchiveMain",
                               str(archive), str(target)], capture_output=True, text=True, check=False)

    def count(self, archive: Path) -> subprocess.CompletedProcess[str]:
        return subprocess.run(["java", "-cp", str(self.classes), "io.github.jstar269.nakagawa.ArchiveMain",
                               str(archive)], capture_output=True, text=True, check=False)

    def test_a_staged_archive_unpacks_to_the_same_files(self) -> None:
        long_name = "lib/python3.15/" + "/".join(["deep"] * 30) + "/module.py"  # past ustar's 100 bytes
        entries = {
            "usr/include/stdio.h": toolchain.android_sysroot.Entry(b"/* stdio */\n"),
            "lib/python3.15/lib-dynload/_ssl.so": toolchain.android_sysroot.Entry(b"\x7fELF", executable=True),
            long_name: toolchain.android_sysroot.Entry(b"x = 1\n" * 300),
            "empty.txt": toolchain.android_sysroot.Entry(b""),
        }
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            archive = Path(tmp) / "a.tar"
            toolchain.android_sysroot.write_archive(entries, archive)
            result = self.unpack(archive, Path(tmp) / "out")
            self.assertEqual(result.stdout.strip(), "FILES 4", result.stdout + result.stderr)
            for name, entry in entries.items():
                self.assertEqual((Path(tmp) / "out" / name).read_bytes(), entry.data, name)
            if os.name != "nt":
                self.assertTrue(os.access(Path(tmp) / "out" / "lib/python3.15/lib-dynload/_ssl.so", os.X_OK))
                self.assertFalse(os.access(Path(tmp) / "out" / "usr/include/stdio.h", os.X_OK))

    def refused(self, build: object, written: frozenset[str] = frozenset()) -> str:
        """Unpacks the archive ``build`` writes and returns the refusal line.

        Nothing may land anywhere but the target folder, and in it only ``written`` (the folders
        and files an archive cut short leaves behind): a refusal comes before any write.
        """
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            archive = Path(tmp) / "a.tar"
            assert callable(build)
            build(archive)
            target = Path(tmp) / "out" / "target"
            result = self.unpack(archive, target)
            self.assertEqual(result.returncode, 3, result.stdout + result.stderr)
            self.assertEqual(sorted(p.name for p in Path(tmp).iterdir()), ["a.tar", "out"])
            self.assertEqual(sorted(p.name for p in (Path(tmp) / "out").iterdir()), ["target"])
            self.assertEqual({p.relative_to(target).as_posix() for p in target.rglob("*")}, set(written))
            return result.stdout

    @staticmethod
    def _tar(archive: Path, *infos: tuple[tarfile.TarInfo, bytes]) -> None:
        with tarfile.open(archive, "w", format=tarfile.PAX_FORMAT) as tar:
            for info, data in infos:
                info.size = len(data) if info.isreg() else 0
                tar.addfile(info, io.BytesIO(data) if info.isreg() else None)

    @staticmethod
    def _header(name: bytes, size: int | bytes, kind: bytes) -> bytes:
        """One ustar header with a right checksum; a ``size`` of bytes is the field as it stands."""
        block = bytearray(512)
        block[0:len(name)] = name
        block[100:124] = b"0000644\0" b"0000000\0" b"0000000\0"
        block[124:136] = size if isinstance(size, bytes) else b"%011o\0" % size
        block[136:148] = b"00000000000\0"
        block[156:157] = kind
        block[257:265] = b"ustar\x0000"
        block[148:156] = b" " * 8
        block[148:156] = b"%06o\0 " % sum(block)
        return bytes(block)

    def refused_blocks(self, *blocks: bytes, written: frozenset[str] = frozenset()) -> str:
        """As ``refused``, for an archive of ``blocks``, each filled up to 512 bytes."""
        data = b"".join(block + bytes(-len(block) % 512) for block in blocks)
        return self.refused(lambda archive: archive.write_bytes(data), written)

    def test_a_link_is_refused(self) -> None:
        link = tarfile.TarInfo("usr/lib/libc.so")
        link.type, link.linkname = tarfile.SYMTYPE, "/system/lib64/libc.so"
        self.assertIn("is not a folder or a file", self.refused(lambda a: self._tar(a, (link, b""))))

    def test_a_path_out_of_the_folder_is_refused(self) -> None:
        # relativePath refuses each name before resolve() could say ": outside": no name reaches it.
        refusals = {
            "../evil": ": not a plain relative path",
            "usr/../../evil": ": not a plain relative path",
            "/evil": ": not a relative path",
            "usr//evil": ": not a plain relative path",
            "./evil": ": not a plain relative path",
        }
        for name, reason in refusals.items():
            with self.subTest(name=name):
                out = self.refused(lambda a, n=name: self._tar(a, (tarfile.TarInfo(n), b"x")))
                self.assertEqual(out.strip(), f"REFUSED {name}{reason}")

    def test_a_name_that_comes_twice_is_refused(self) -> None:
        # A second file would replace the first unseen; the others clash as a file and a folder.
        cases = {
            ("a", "a"): "a: a second entry of that name",
            ("a", "a/b"): "a/b: a is a file, not a folder",
            ("a/b", "a"): "a: a second entry of that name",
        }
        for (first, second), reason in cases.items():
            with self.subTest(first=first, second=second):
                out = self.refused(lambda a, n=(first, second): self._tar(
                    a, *((tarfile.TarInfo(name), b"x") for name in n)), frozenset({"a", first}))
                self.assertEqual(out.strip(), f"REFUSED {reason}")

    def test_an_entry_does_not_go_through_a_link_out_of_the_folder(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            archive, target, outside = Path(tmp) / "a.tar", Path(tmp) / "target", Path(tmp) / "outside"
            target.mkdir()
            outside.mkdir()
            try:
                (target / "usr").symlink_to(outside, target_is_directory=True)
            except OSError as error:
                self.skipTest(f"no symbolic links here: {error}")
            self._tar(archive, (tarfile.TarInfo("usr/evil"), b"x"))
            result = self.unpack(archive, target)
            self.assertEqual(result.returncode, 3, result.stdout + result.stderr)
            self.assertIn("usr/evil: outside ", result.stdout)
            self.assertEqual(list(outside.iterdir()), [])
            # Folders that are not there yet, and an entry whose own name is a link, to a file or to nothing.
            (outside / "kept").write_bytes(b"kept")
            (target / "file").symlink_to(outside / "kept")
            (target / "nothing").symlink_to(outside / "new")
            for name in ("usr/new/deep/evil", "file", "nothing"):
                with self.subTest(name=name):
                    self._tar(archive, (tarfile.TarInfo(name), b"x"))
                    result = self.unpack(archive, target)
                    self.assertEqual(result.returncode, 3, result.stdout + result.stderr)
                    self.assertEqual([path.name for path in outside.iterdir()], ["kept"])
                    self.assertEqual((outside / "kept").read_bytes(), b"kept")

    def test_a_folder_reached_through_a_link_takes_the_archive(self) -> None:
        # Android's /data/user/0 can be such a link. What is inside is judged by the real folder.
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            archive, real, link = Path(tmp) / "a.tar", Path(tmp) / "real", Path(tmp) / "link"
            real.mkdir()
            try:
                link.symlink_to(real, target_is_directory=True)
            except OSError as error:
                self.skipTest(f"no symbolic links here: {error}")
            self._tar(archive, (tarfile.TarInfo("usr/lib/file"), b"x"))
            for target in (link, link / "toolchain"):
                with self.subTest(target=target.name):
                    result = self.unpack(archive, target)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertEqual((target / "usr" / "lib" / "file").read_bytes(), b"x")

    def test_a_name_the_system_cannot_use_is_refused(self) -> None:
        record = b"12 path=a\0b\n"
        self.assertEqual(len(record), 12)
        self.assertIn("not a file name here", self.refused_blocks(
            self._header(b"pax", len(record), b"x"), record, self._header(b"f", 0, b"0"), bytes(1024)))

    def test_a_size_past_the_limits_is_refused_before_it_is_written(self) -> None:
        end = bytes(1024)
        self.assertIn("f: larger than 256 MiB",
                      self.refused_blocks(self._header(b"f", (256 << 20) + 1, b"0"), end))
        self.assertIn("f: larger than 256 MiB",
                      self.refused_blocks(self._header(b"f", b"7" * 12, b"0"), end))    # the field's largest
        self.assertIn("a PAX header larger than 1 MiB",
                      self.refused_blocks(self._header(b"pax", b"7" * 12, b"x"), end))
        # GNU tar's binary form, here -1, is no size of the form the staging step writes.
        self.assertIn("bad octal field", self.refused_blocks(self._header(b"f", b"\xff" * 12, b"0"), end))
        name = b"n" * 1025
        self.assertIn("a name longer than 1024", self.refused_blocks(
            self._header(b"pax", len(name) + 11, b"x"), b"%d path=%s\n" % (len(name) + 11, name),
            self._header(b"f", 0, b"0"), end))

    def test_a_whole_past_the_limits_is_refused(self) -> None:
        # Four files of 256 MiB are the limit; counted from a sparse file, so nothing is stored.
        def build(archive: Path) -> None:
            with archive.open("wb") as out:
                for number in range(4):
                    out.write(self._header(b"f%d" % number, 256 << 20, b"0"))
                    out.seek(256 << 20, os.SEEK_CUR)
                out.write(self._header(b"last", 1, b"0") + bytes(512) + bytes(1024))
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            archive = Path(tmp) / "a.tar"
            build(archive)
            self.assertEqual(self.count(archive).stdout.strip(), "REFUSED the archive holds more than 1024 MiB")
            folders = Path(tmp) / "folders.tar"
            folders.write_bytes(b"".join(self._header(b"d%d" % n, 0, b"5") for n in range(65537)) + bytes(1024))
            self.assertEqual(self.count(folders).stdout.strip(),
                             "REFUSED the archive holds more than 65536 files and folders")

    def test_a_pax_size_is_refused(self) -> None:
        # It replaces the header's size, which would otherwise be read as if it were right.
        self.assertIn("a PAX header with a size", self.refused_blocks(
            self._header(b"pax", 9, b"x"), b"9 size=1\n", self._header(b"f", 0, b"0"), bytes(1024)))

    def test_a_pax_header_without_its_entry_is_refused(self) -> None:
        pax = (self._header(b"pax", 9, b"x"), b"9 path=a\n")
        self.assertIn("a PAX header without its entry", self.refused_blocks(*pax, bytes(1024)))
        self.assertIn("a PAX header without its entry",
                      self.refused_blocks(*pax, *pax, self._header(b"f", 0, b"0"), bytes(1024)))

    def test_anything_after_the_end_is_refused(self) -> None:
        # One zeroed header must not end the archive early and pass for all of it.
        first, second = self._header(b"a", 0, b"0"), self._header(b"b", 0, b"0")
        written = frozenset({"a"})
        self.assertIn("ends without its end blocks",
                      self.refused_blocks(first, bytes(512), second, bytes(1024), written=written))
        self.assertIn("ends without its end blocks", self.refused_blocks(first, bytes(512), written=written))
        self.assertIn("data after its end", self.refused_blocks(first, bytes(1024), second, written=written))

    def test_a_damaged_header_is_refused(self) -> None:
        def build(archive: Path) -> None:
            self._tar(archive, (tarfile.TarInfo("usr/a.h"), b"a"))
            data = bytearray(archive.read_bytes())
            data[0] ^= 0x01
            archive.write_bytes(bytes(data))
        self.assertIn("checksum", self.refused(build))

    def test_an_archive_cut_short_is_refused(self) -> None:
        def build(archive: Path) -> None:
            self._tar(archive, (tarfile.TarInfo("usr/a.h"), b"a" * 2000))
            archive.write_bytes(archive.read_bytes()[:1024])
        # The file was being written when the archive ended; nothing else was.
        self.assertIn("ends inside a file", self.refused(build, frozenset({"usr", "usr/a.h"})))

    def test_a_pax_record_length_that_overflows_is_refused(self) -> None:
        # The second record's length, added to its offset, passes Integer.MAX_VALUE; the bound
        # check must refuse it with an IOException, not index the array with the wrapped sum.
        data = b"6 a=b\n" b"2147483647 path=x\n"
        self.assertIn("bad PAX record", self.refused_blocks(
            self._header(b"pax", len(data), b"x"), data, self._header(b"f", 0, b"0"), bytes(1024)))


#: Runs one ToolchainArchive.Install scenario on a.tar and b.tar in <archives> with <work> as the
#: files folder, and prints what it saw as "key value" lines.
INSTALL_MAIN = """package io.github.jstar269.nakagawa;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InterruptedIOException;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicInteger;
public final class InstallMain {
    static final String[][] ARCHIVES = {{"a.tar", "a"}, {"b.tar", "b"}};
    static File archives;
    static File work;
    static final AtomicInteger opens = new AtomicInteger();
    static final Set<String> threads = ConcurrentHashMap.newKeySet();
    /** b.tar's open number (1 counts, 2 unpacks) that gets bad.tar instead; 0 for none. */
    static volatile int badOpen;
    /** b.tar's open number at which the process dies, as one killed part way does; 0 for none. */
    static volatile int dieOpen;
    static final CountDownLatch release = new CountDownLatch(1);
    static volatile boolean gated;
    static final AtomicInteger bOpens = new AtomicInteger();

    static InputStream open(String name) throws IOException {
        opens.incrementAndGet();
        threads.add(Thread.currentThread().getName());
        if (gated) {
            try {
                release.await();
            } catch (InterruptedException e) {
                throw new InterruptedIOException();
            }
        }
        String file = name;
        int bOpen = name.equals("b.tar") ? bOpens.incrementAndGet() : 0;
        if (bOpen != 0 && bOpen == dieOpen) Runtime.getRuntime().halt(9);
        if (bOpen != 0 && bOpen == badOpen) file = "bad.tar";
        return new FileInputStream(new File(archives, file));
    }

    static ToolchainArchive.Install install(String stamp) {
        return new ToolchainArchive.Install(InstallMain::open, ARCHIVES, new File(work, "toolchain"),
            new File(work, ".toolchain-unpacked"), new File(work, ".toolchain.lock"), stamp);
    }

    static void print(String key, Object value) {
        System.out.println(key + " " + value);
    }

    /** What LauncherActivity.main() does: awaitReady(set the variables, hand them to native code). */
    static Thread waiter(ToolchainArchive.Install install, List<String> actions, String key) {
        Thread waiter = new Thread(() -> {
            try {
                boolean ready = install.awaitReady(
                    () -> actions.add("set " + install.status().state + " complete=" + install.isComplete()),
                    () -> actions.add("import"));
                print(key, ready + " " + actions);
            } catch (InterruptedException e) {
                print(key, "interrupted");
            }
        });
        waiter.start();
        while (waiter.isAlive() && waiter.getState() != Thread.State.WAITING) Thread.onSpinWait();
        return waiter;
    }

    public static void main(String[] args) throws Exception {
        archives = new File(args[0]);
        work = new File(args[1]);
        ExecutorService executor = Executors.newSingleThreadExecutor(r -> new Thread(r, "unpack-worker"));
        List<ToolchainArchive.Status> seen = Collections.synchronizedList(new ArrayList<>());
        try {
            switch (args[2]) {
                case "background": {
                    gated = true;
                    ToolchainArchive.Install install = install("v1");
                    install.setListener(seen::add);
                    print("started", install.start(executor));
                    // The unpack is held at its first open, so start() has returned while it runs.
                    print("state-after-start", install.status().state);
                    print("second-start", install.start(executor));
                    release.countDown();
                    print("end", install.await());
                    List<String> actions = Collections.synchronizedList(new ArrayList<>());
                    waiter(install, actions, "ready").join();
                    print("skip-when-done", install.skip());
                    print("third-start", install.start(executor));
                    print("threads", threads);
                    print("opens", opens.get());
                    print("complete", install.isComplete());
                    boolean ordered = true;
                    int last = 0;
                    for (ToolchainArchive.Status s : seen) {
                        if (s.done > 0 && (s.total == 0 || s.done > s.total || s.done < last)) ordered = false;
                        last = s.done;
                    }
                    print("progress-ordered", ordered);
                    print("last-seen", seen.get(seen.size() - 1));
                    break;
                }
                case "failure": {
                    badOpen = 2;  // b.tar counts clean, then is damaged when unpacked, after a/
                    ToolchainArchive.Install install = install("v1");
                    print("started", install.start(executor));
                    ToolchainArchive.Status failed = install.await();
                    print("failed", failed);
                    print("folder-after-failure", new File(work, "toolchain").exists());
                    print("stamp-after-failure", new File(work, ".toolchain-unpacked").exists());
                    print("complete-after-failure", install.isComplete());
                    print("complete-for-a-new-start", install("v1").isComplete());
                    List<String> actions = Collections.synchronizedList(new ArrayList<>());
                    Thread waiter = waiter(install, actions, "waiter");
                    print("waiter-waits-on-failed", waiter.getState() + " " + install.status().state);
                    print("retry", install.start(executor));
                    waiter.join();
                    print("after-retry", install.status());
                    print("complete-after-retry", install.isComplete());
                    break;
                }
                case "no-thread": {
                    ToolchainArchive.Install install = install("v1");
                    try {
                        install.start(task -> {
                            throw new OutOfMemoryError("unable to create native thread");
                        });
                    } catch (OutOfMemoryError e) {
                        print("thrown", e.getMessage());
                    }
                    print("state", install.status());
                    print("retry", install.start(executor));
                    print("end", install.await());
                    print("complete", install.isComplete());
                    break;
                }
                case "listener": {
                    ToolchainArchive.Install install = install("v1");
                    install.setListener(status -> {
                        if (status.state == ToolchainArchive.Status.State.DONE) throw new IllegalStateException("shown");
                    });
                    List<Thread> worker = new ArrayList<>();
                    install.start(task -> {
                        Thread thread = new Thread(task);
                        thread.setUncaughtExceptionHandler((t, e) -> print("thrown", e.getMessage()));
                        worker.add(thread);
                        thread.start();
                    });
                    worker.get(0).join();
                    print("state", install.status());
                    ToolchainArchive.Install early = install("v1");
                    early.setListener(status -> {
                        throw new IllegalStateException("not shown");
                    });
                    try {
                        early.start(executor);
                    } catch (IllegalStateException e) {
                        print("early-thrown", e.getMessage());
                    }
                    print("early-state", early.status());
                    break;
                }
                case "hold": {  // holds the lock, part way, until a line comes in
                    gated = true;
                    ToolchainArchive.Install install = install("v1");
                    install.start(executor);
                    while (opens.get() == 0) Thread.onSpinWait();
                    print("holding", true);
                    if (System.in.read() < 0) throw new IOException("no line");
                    release.countDown();
                    print("end", install.await());
                    break;
                }
                case "die": {
                    dieOpen = 2;  // after a/ is unpacked, while b/ is about to be
                    ToolchainArchive.Install install = install("v1");
                    install.start(executor);
                    install.await();
                    print("survived", install.status());
                    break;
                }
                case "redo": {
                    // What a run that died part way leaves: some files and no matching stamp.
                    ToolchainArchive.Install install = install("v1");
                    print("complete-before", install.isComplete());
                    print("started", install.start(executor));
                    print("end", install.await());
                    print("threads", threads);
                    print("leftover", new File(work, "toolchain/a/leftover.h").exists());
                    print("complete", install.isComplete());
                    break;
                }
                case "complete": {
                    ToolchainArchive.Install install = install("v1");
                    print("complete-before", install.isComplete());
                    print("started", install.start(executor));
                    print("end", install.await());
                    print("opens", opens.get());
                    break;
                }
                case "skip": {
                    badOpen = 2;
                    ToolchainArchive.Install install = install("v1");
                    install.start(executor);
                    print("failed", install.await().state);
                    List<String> actions = Collections.synchronizedList(new ArrayList<>());
                    Thread waiter = waiter(install, actions, "player");
                    print("waiter-waits-on-failed", waiter.getState() + " " + install.status().state);
                    print("skip", install.skip());  // Continue without the build tools
                    waiter.join();
                    print("skip-again", install.skip());
                    print("start-after-skip", install.start(executor));  // held until the next process
                    print("state", install.status().state);
                    print("folder", new File(work, "toolchain").exists());
                    print("stamp", new File(work, ".toolchain-unpacked").exists());
                    print("complete-after-skip", install.isComplete());
                    // The next start, a new process: the unpack runs again.
                    ToolchainArchive.Install next = install("v1");
                    print("next-complete-before", next.isComplete());
                    print("next-started", next.start(executor));
                    print("next-end", next.await());
                    print("complete", next.isComplete());
                    break;
                }
                case "unknown-version": {
                    // The work folder holds a complete unpack stamped v1.
                    ToolchainArchive.Install install = install(null);
                    print("complete-before", install.isComplete());
                    install.start(executor);
                    ToolchainArchive.Status end = install.await();
                    print("end", end.state);
                    print("error", end.error);
                    print("opens", opens.get());
                    print("left-as-is", new File(work, "toolchain/a/a.h").isFile()
                        && ToolchainArchive.readText(new File(work, ".toolchain-unpacked")).equals("v1"));
                    print("complete-for-v1", install("v1").isComplete());
                    break;
                }
                default:
                    throw new IllegalArgumentException(args[2]);
            }
        } finally {
            executor.shutdown();
        }
    }
}
"""


@unittest.skipIf(shutil.which("javac") is None or shutil.which("java") is None, "needs a JDK")
class ToolchainInstallTests(unittest.TestCase):
    """The app's whole-toolchain unpack (ToolchainArchive.Install), which runs off the UI thread."""

    classes: Path
    _tmp: tempfile.TemporaryDirectory[str]

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="nk-tc-java-")
        root = Path(cls._tmp.name)
        main = root / "src" / "io" / "github" / "jstar269" / "nakagawa" / "InstallMain.java"
        main.parent.mkdir(parents=True)
        main.write_text(INSTALL_MAIN, encoding="utf-8")
        cls.classes = root / "classes"
        subprocess.run(["javac", "--release", "17", "-Xlint:all", "-Werror", "-d", str(cls.classes),
                        str(ARCHIVE_JAVA), str(main)], check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def run_scenario(self, scenario: str, prepare: object = None) -> dict[str, str]:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            archives, work = Path(tmp) / "archives", Path(tmp) / "files"
            archives.mkdir()
            work.mkdir()
            entry = toolchain.android_sysroot.Entry
            toolchain.android_sysroot.write_archive({"a.h": entry(b"a"), "sub/a2.h": entry(b"a2")},
                                                    archives / "a.tar")
            toolchain.android_sysroot.write_archive({"b.h": entry(b"b"), "c.h": entry(b"c"),
                                                     "sub/d.h": entry(b"d")}, archives / "b.tar")
            bad = bytearray((archives / "b.tar").read_bytes())
            bad[0] ^= 0x01
            (archives / "bad.tar").write_bytes(bytes(bad))
            if prepare is not None:
                assert callable(prepare)
                prepare(work)
            result = subprocess.run(["java", "-cp", str(self.classes), "io.github.jstar269.nakagawa.InstallMain",
                                     str(archives), str(work), scenario],
                                    capture_output=True, text=True, check=False, timeout=120)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            seen: dict[str, str] = {}
            for line in result.stdout.splitlines():
                key, _, value = line.partition(" ")
                seen[key] = value
            if seen.get("complete") == "true" or seen.get("complete-after-retry") == "true":
                for name, data in (("a/a.h", b"a"), ("a/sub/a2.h", b"a2"), ("b/b.h", b"b"), ("b/sub/d.h", b"d")):
                    self.assertEqual((work / "toolchain" / name).read_bytes(), data, name)
                self.assertEqual((work / ".toolchain-unpacked").read_text(encoding="utf-8"), "v1")
            return seen

    def test_the_unpack_runs_on_the_worker_and_once(self) -> None:
        seen = self.run_scenario("background")
        self.assertEqual(seen["started"], "true")
        self.assertEqual(seen["state-after-start"], "RUNNING")   # start() did not wait for it
        self.assertEqual(seen["second-start"], "false")          # a second start runs nothing
        self.assertEqual(seen["third-start"], "false")           # nor one after it is done
        self.assertEqual(seen["end"], "DONE 5/5")
        # Once done: the variables are set (with the unpack complete), then handed to native code.
        self.assertEqual(seen["ready"], "true [set DONE complete=true, import]")
        self.assertEqual(seen["skip-when-done"], "false")
        self.assertEqual(seen["threads"], "[unpack-worker]")     # never on the caller's thread
        self.assertEqual(seen["opens"], "4")                     # one count and one unpack each
        self.assertEqual(seen["complete"], "true")
        self.assertEqual(seen["progress-ordered"], "true")       # the total is known before any file
        self.assertEqual(seen["last-seen"], "DONE 5/5")

    def test_a_failed_unpack_leaves_no_stamp_and_can_be_retried(self) -> None:
        seen = self.run_scenario("failure")
        # It failed after writing a/'s two files, and deleted them.
        self.assertEqual(seen["failed"], "FAILED 2/5 tar header checksum does not match")
        self.assertEqual(seen["folder-after-failure"], "false")
        self.assertEqual(seen["stamp-after-failure"], "false")
        self.assertEqual(seen["complete-after-failure"], "false")
        self.assertEqual(seen["complete-for-a-new-start"], "false")
        self.assertEqual(seen["waiter-waits-on-failed"], "WAITING FAILED")  # a failure does not release main()
        self.assertEqual(seen["retry"], "true")
        self.assertEqual(seen["waiter"], "true [set DONE complete=true, import]")
        self.assertEqual(seen["after-retry"], "DONE 5/5")
        self.assertEqual(seen["complete-after-retry"], "true")

    def test_continuing_without_the_toolchain_leaves_it_unset_and_the_next_start_retries(self) -> None:
        seen = self.run_scenario("skip")
        self.assertEqual(seen["failed"], "FAILED")
        self.assertEqual(seen["waiter-waits-on-failed"], "WAITING FAILED")
        self.assertEqual(seen["skip"], "true")
        self.assertEqual(seen["player"], "false []")             # the player starts; nothing is set
        self.assertEqual(seen["skip-again"], "false")
        self.assertEqual(seen["start-after-skip"], "false")      # Continue holds in this process
        self.assertEqual(seen["state"], "SKIPPED")
        self.assertEqual(seen["folder"], "false")                # the partial folder is gone
        self.assertEqual(seen["stamp"], "false")
        self.assertEqual(seen["complete-after-skip"], "false")
        self.assertEqual(seen["next-complete-before"], "false")
        self.assertEqual(seen["next-started"], "true")
        self.assertEqual(seen["next-end"], "DONE 5/5")
        self.assertEqual(seen["complete"], "true")

    def test_a_run_that_died_part_way_is_done_again(self) -> None:
        for stamp in (None, "v0"):
            with self.subTest(stamp=stamp):
                def prepare(work: Path, stamp: str | None = stamp) -> None:
                    (work / "toolchain" / "a").mkdir(parents=True)
                    (work / "toolchain" / "a" / "leftover.h").write_bytes(b"partial")
                    if stamp is not None:
                        (work / ".toolchain-unpacked").write_text(stamp, encoding="utf-8")
                seen = self.run_scenario("redo", prepare)
                self.assertEqual(seen["complete-before"], "false")
                self.assertEqual(seen["started"], "true")
                self.assertEqual(seen["end"], "DONE 5/5")
                self.assertEqual(seen["threads"], "[unpack-worker]")
                self.assertEqual(seen["leftover"], "false")
                self.assertEqual(seen["complete"], "true")

    def test_a_process_killed_part_way_leaves_no_stamp_and_the_next_start_redoes_it(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            archives, work = Path(tmp) / "archives", Path(tmp) / "files"
            archives.mkdir()
            work.mkdir()
            entry = toolchain.android_sysroot.Entry
            toolchain.android_sysroot.write_archive({"a.h": entry(b"a")}, archives / "a.tar")
            toolchain.android_sysroot.write_archive({"b.h": entry(b"b")}, archives / "b.tar")
            (work / ".toolchain-unpacked").write_text("v0", encoding="utf-8")   # an earlier APK's

            def run(scenario: str) -> subprocess.CompletedProcess[str]:
                return subprocess.run(["java", "-cp", str(self.classes), "io.github.jstar269.nakagawa.InstallMain",
                                       str(archives), str(work), scenario],
                                      capture_output=True, text=True, check=False, timeout=120)
            died = run("die")
            self.assertEqual(died.returncode, 9, died.stdout + died.stderr)
            self.assertTrue((work / "toolchain" / "a" / "a.h").is_file())        # it died part way
            self.assertFalse((work / ".toolchain-unpacked").exists())             # the stamp went first
            again = run("redo")
            self.assertIn("complete-before false", again.stdout, again.stdout + again.stderr)
            self.assertIn("complete true", again.stdout)
            self.assertEqual((work / ".toolchain-unpacked").read_text(encoding="utf-8"), "v1")

    def test_a_second_process_waits_for_the_first_and_hears_its_death(self) -> None:
        entry = toolchain.android_sysroot.Entry
        for killed in (False, True):
            with self.subTest(killed=killed), tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
                archives, work = Path(tmp) / "archives", Path(tmp) / "files"
                archives.mkdir()
                work.mkdir()
                for name in ("a", "b"):
                    toolchain.android_sysroot.write_archive({f"{name}.h": entry(b"x")}, archives / f"{name}.tar")
                command = ["java", "-cp", str(self.classes), "io.github.jstar269.nakagawa.InstallMain",
                           str(archives), str(work)]
                with subprocess.Popen([*command, "hold"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                      text=True) as first:
                    assert first.stdin is not None and first.stdout is not None
                    try:
                        self.assertEqual(first.stdout.readline(), "holding true\n")
                        with subprocess.Popen([*command, "complete"], stdout=subprocess.PIPE, text=True) as second:
                            assert second.stdout is not None
                            try:
                                self.assertEqual(second.stdout.readline(), "complete-before false\n")
                                self.assertEqual(second.stdout.readline(), "started true\n")
                                if killed:
                                    first.kill()
                                else:
                                    first.stdin.write("\n")
                                    first.stdin.flush()
                                    self.assertEqual(first.stdout.readline(), "end DONE 2/2\n")
                                # It finds the first one's unpack, or does all of it itself.
                                rest = second.communicate(timeout=120)[0]
                                self.assertEqual(rest, "end DONE 2/2\nopens 4\n" if killed
                                                 else "end DONE 0/0\nopens 0\n")
                            finally:
                                second.kill()
                    finally:
                        first.kill()
                self.assertEqual((work / ".toolchain-unpacked").read_text(encoding="utf-8"), "v1")

    def test_a_lock_file_that_cannot_be_made_fails_and_touches_nothing(self) -> None:
        def prepare(work: Path) -> None:
            (work / ".toolchain.lock").mkdir()
            (work / "toolchain" / "a").mkdir(parents=True)
            (work / "toolchain" / "a" / "leftover.h").write_bytes(b"partial")
        seen = self.run_scenario("redo", prepare)
        self.assertRegex(seen["end"], r"^FAILED 0/0 .*\.toolchain\.lock")
        self.assertEqual(seen["leftover"], "true")     # another process may be at work in it
        self.assertEqual(seen["complete"], "false")

    def test_a_run_that_cannot_start_is_a_failure_not_an_endless_wait(self) -> None:
        seen = self.run_scenario("no-thread")
        self.assertEqual(seen["thrown"], "unable to create native thread")
        self.assertEqual(seen["state"], "FAILED 0/0 cannot start the unpack: unable to create native thread")
        self.assertEqual(seen["retry"], "true")
        self.assertEqual(seen["end"], "DONE 5/5")

    def test_a_listener_s_failure_does_not_change_the_result(self) -> None:
        seen = self.run_scenario("listener")
        self.assertEqual(seen["state"], "DONE 5/5")
        self.assertEqual(seen["thrown"], "shown")               # nor is it swallowed
        self.assertEqual(seen["early-state"], "FAILED 0/0 cannot start the unpack: not shown")
        self.assertEqual(seen["early-thrown"], "not shown")

    def test_a_finished_unpack_is_not_done_again(self) -> None:
        seen = self.run_scenario("complete", lambda work: (work / ".toolchain-unpacked").write_text(
            "v1", encoding="utf-8"))
        self.assertEqual(seen["complete-before"], "true")
        self.assertEqual(seen["end"], "DONE 0/0")
        self.assertEqual(seen["opens"], "0")

    def test_an_unknown_app_version_fails(self) -> None:
        def prepare(work: Path) -> None:   # a complete unpack from an earlier start
            (work / ".toolchain-unpacked").write_text("v1", encoding="utf-8")
            (work / "toolchain" / "a").mkdir(parents=True)
            (work / "toolchain" / "a" / "a.h").write_bytes(b"a")
        seen = self.run_scenario("unknown-version", prepare)
        self.assertEqual(seen["complete-before"], "false")
        self.assertEqual(seen["end"], "FAILED")
        self.assertEqual(seen["error"], "the app's version cannot be read")
        self.assertEqual(seen["opens"], "0")
        # Not knowing the version is no evidence against the toolchain: it is left as it is.
        self.assertEqual(seen["left-as-is"], "true")
        self.assertEqual(seen["complete-for-v1"], "true")


#: Runs ToolchainArchive.removeUnbundled(<files folder>, <the APK's assets/app children>) and
#: prints the folders it deleted, one per line; "-" alone stands for an APK with no assets/app.
UNBUNDLED_MAIN = """package io.github.jstar269.nakagawa;
public final class UnbundledMain {
    public static void main(String[] args) throws Exception {
        String[] bundled = args.length == 2 && args[1].equals("-")
            ? null : java.util.Arrays.copyOfRange(args, 1, args.length);
        for (String name : ToolchainArchive.removeUnbundled(new java.io.File(args[0]), bundled)) {
            System.out.println("REMOVED " + name);
        }
    }
}
"""


@unittest.skipIf(shutil.which("javac") is None or shutil.which("java") is None, "needs a JDK")
class BundledFoldersTests(unittest.TestCase):
    """An update to an APK without nk.demos (or nk.titles) removes the demos/ (titles/) an earlier
    APK unpacked; otherwise the launcher keeps listing those demos and Play loads their old
    libraries against the new app (NakagawaHost.prepare, #360)."""

    classes: Path
    _tmp: tempfile.TemporaryDirectory[str]

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="nk-bundled-java-")
        root = Path(cls._tmp.name)
        main = root / "src" / "io" / "github" / "jstar269" / "nakagawa" / "UnbundledMain.java"
        main.parent.mkdir(parents=True)
        main.write_text(UNBUNDLED_MAIN, encoding="utf-8")
        cls.classes = root / "classes"
        subprocess.run(["javac", "--release", "17", "-Xlint:all", "-Werror", "-d", str(cls.classes),
                        str(ARCHIVE_JAVA), str(main)], check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    #: What a demo APK followed by an nk.titles APK leaves in the files folder, and the user's own.
    FILES = ("demos/packages/TEST00007/libshowcase-scene.so", "demos/images/TEST00007.iso",
             "titles/showcase-scene-v1/showcase-scene-v1_image.bin", "assets/fonts/ui/a.ttf",
             "Nakagawa/settings.json", "toolchain/sysroot/a.h", ".unpacked")

    def run_update(self, *bundled: str) -> tuple[list[str], set[str]]:
        with tempfile.TemporaryDirectory(prefix="nk-bundled-test-") as tmp:
            files = Path(tmp) / "files"
            for name in self.FILES:
                (files / name).parent.mkdir(parents=True, exist_ok=True)
                (files / name).write_bytes(b"x")
            result = subprocess.run(["java", "-cp", str(self.classes), "io.github.jstar269.nakagawa.UnbundledMain",
                                     str(files), *bundled], capture_output=True, text=True, check=False)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            left = {p.relative_to(files).as_posix() for p in files.rglob("*") if p.is_file()}
            return result.stdout.splitlines(), left

    def test_an_update_without_the_demos_removes_them(self) -> None:
        # The launcher-only APK (hosted CI's artifact) installed over a demo APK.
        removed, left = self.run_update("assets")
        self.assertEqual(removed, ["REMOVED demos", "REMOVED titles"])
        self.assertEqual(left, {"assets/fonts/ui/a.ttf", "Nakagawa/settings.json", "toolchain/sysroot/a.h",
                                ".unpacked"})

    def test_a_folder_the_apk_still_bundles_is_left_to_the_copy(self) -> None:
        removed, left = self.run_update("assets", "demos")
        self.assertEqual(removed, ["REMOVED titles"])
        self.assertIn("demos/packages/TEST00007/libshowcase-scene.so", left)
        removed, left = self.run_update("assets", "demos", "titles")
        self.assertEqual(removed, [])
        self.assertEqual(left, set(self.FILES))

    def test_an_apk_with_no_bundled_files_removes_both(self) -> None:
        removed, left = self.run_update("-")
        self.assertEqual(removed, ["REMOVED demos", "REMOVED titles"])
        self.assertNotIn("demos/images/TEST00007.iso", left)
        self.assertIn("Nakagawa/settings.json", left)

    def test_prepare_removes_them_before_it_copies_on_a_new_apk(self) -> None:
        host = (JAVA_SOURCES / "io" / "github" / "jstar269" / "nakagawa" / "NakagawaHost.java").read_text(
            encoding="utf-8")
        unpack = host[host.index("if (!stamp.equals(ToolchainArchive.readText(stampFile)))"):]
        unpack = unpack[:unpack.index("ToolchainArchive.writeText(stampFile, stamp)")]
        self.assertIn("ToolchainArchive.removeUnbundled(app, bundled)", unpack)
        self.assertLess(unpack.index("ToolchainArchive.removeUnbundled(app, bundled)"),
                        unpack.index("copyAssetTree("))
        # The old stamp goes before anything else: a copy that ends part way must not leave a
        # stamp that a later start could match.
        self.assertIn("ToolchainArchive.deleteTree(stampFile);", unpack)
        self.assertLess(unpack.index("ToolchainArchive.deleteTree(stampFile);"),
                        unpack.index("ToolchainArchive.removeUnbundled(app, bundled)"))


class StampTests(unittest.TestCase):
    def test_a_finished_stage_is_not_run_again(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            cfg = _config(Path(tmp))
            (cfg.build / "host").mkdir(parents=True)
            toolchain._mark(cfg.build / "host", cfg.identities()["host"])
            self.assertEqual(self._run_host(cfg), [])

    def _run_host(self, cfg: toolchain.Config) -> list[str]:
        ran: list[str] = []
        with mock.patch.object(toolchain, "_run", lambda command, log, what, *a, **k: ran.append(what)):
            toolchain.stage_host(cfg, cfg.identities())
        return ran

    def test_a_stage_another_build_finished_is_cleared_and_built_again(self) -> None:
        # A pin bump that reuses --work: the stage folder is not versioned, so a bare stamp
        # would let the old binaries ship under the manifest's new versions.
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            cfg = _config(Path(tmp))
            folder = cfg.build / "host"
            (folder / "bin").mkdir(parents=True)
            (folder / "bin" / "clang").write_bytes(b"built from the old pins")
            old = cfg.identities()["host"]
            toolchain._mark(folder, old)
            with mock.patch.object(toolchain, "LLVM_VERSION", "99.0.0"):
                self.assertNotEqual(cfg.identities()["host"], old)
                self.assertEqual(self._run_host(cfg), ["host configure", "host build"])
                self.assertEqual((folder / ".done").read_text(encoding="utf-8"), cfg.identities()["host"])
            self.assertFalse((folder / "bin" / "clang").exists())

    def test_a_stamp_that_records_no_identity_is_built_again(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            cfg = _config(Path(tmp))
            folder = cfg.build / "host"
            folder.mkdir(parents=True)
            # A bare stamp, and one in the form that held one identity for the whole build.
            for old in ("done\n", json.dumps({"host_cc": "gcc", "llvm": [toolchain.LLVM_VERSION]}) + "\n"):
                (folder / ".done").write_text(old, encoding="utf-8")
                self.assertEqual(self._run_host(cfg), ["host configure", "host build"])

    def test_an_interrupted_stage_of_the_same_build_keeps_its_files(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            cfg = _config(Path(tmp))
            folder = cfg.build / "host"
            toolchain._start(folder, cfg.identities()["host"])
            (folder / "half-built.o").write_bytes(b"o")
            self.assertEqual(self._run_host(cfg), ["host configure", "host build"])
            self.assertTrue((folder / "half-built.o").is_file())

    def test_the_runtimes_stage_resumes_after_a_failure_past_the_libcxx_headers(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            cfg = _config(Path(tmp))
            (cfg.build / "host" / "lib" / "clang" / toolchain.CLANG_MAJOR / "include").mkdir(parents=True)
            (cfg.sysroot / toolchain.SYSROOT_LIB).mkdir(parents=True)
            install = cfg.build / "rt-install"
            libcxx = {"present": False}

            def run(command: list[str], log: Path, what: str, *args: object, **kwargs: object) -> None:
                if what != "runtimes build":
                    return
                (cfg.build / "rt" / "lib").mkdir(parents=True, exist_ok=True)
                (cfg.build / "rt" / "lib" / "libclang_rt.builtins-aarch64.a").write_bytes(b"a")
                (install / "include" / "c++" / "v1").mkdir(parents=True, exist_ok=True)
                (install / "include" / "c++" / "v1" / "vector").write_bytes(b"h")
                (install / "lib").mkdir(parents=True, exist_ok=True)
                (install / "lib" / "libunwind.a").write_bytes(b"a")
                if libcxx["present"]:
                    (install / "lib" / "libc++.a").write_bytes(b"a")

            with mock.patch.object(toolchain, "_run", run):
                with self.assertRaises(FileNotFoundError):   # libc++.a missing: after the headers
                    toolchain.stage_runtimes(cfg, cfg.identities())
                libcxx["present"] = True
                toolchain.stage_runtimes(cfg, cfg.identities())
            self.assertTrue(toolchain._done(cfg.build / "rt", cfg.identities()["runtimes"]))
            self.assertTrue((cfg.sysroot / "usr" / "include" / "c++" / "v1" / "vector").is_file())

    @mock.patch("platform.system", lambda: "Linux")   # the only system with a release of the host tools
    @mock.patch("platform.machine", lambda: "x86_64")
    def test_the_runtimes_take_the_headers_of_the_compiler_in_use(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            cfg = dataclasses.replace(_config(Path(tmp)), host_prebuilt=Path(tmp) / "llvm.tar.xz")
            headers = Path("lib") / "clang" / toolchain.CLANG_MAJOR / "include"
            for folder, text in ((cfg.host_bin.parent, "release"), (cfg.build / "host", "built here")):
                (folder / headers).mkdir(parents=True)
                (folder / headers / "stddef.h").write_text(text)
            with mock.patch.object(toolchain, "_run", side_effect=toolchain.ToolchainError("stop")), \
                    self.assertRaises(toolchain.ToolchainError):
                toolchain.stage_runtimes(cfg, cfg.identities())
            self.assertEqual((cfg.resource / "include" / "stddef.h").read_text(), "release")


NOTHING: frozenset[str] = frozenset()
FROM_PYTHON = frozenset({"python"})
FROM_MAKE = frozenset({"make"})
FROM_DEVICE = frozenset({"device"})
FROM_RUNTIMES = frozenset({"runtimes", "device", "make", "python"})
FROM_SYSROOT = FROM_RUNTIMES | {"sysroot"}
FROM_HOST = FROM_SYSROOT | {"host"}
FROM_LLVM = FROM_HOST | {"llvm-source"}

#: Every upper-case name in tools/android_toolchain.py, with the stages a change to it alone
#: builds again. A new one fails the test until it has a row here.
CONSTANT_STAGES = {
    "HOST_PREBUILTS": NOTHING, "HOST_PROGRAMS": NOTHING, "HOST_TABLEGEN": NOTHING,  # prebuilt only
    "LLVM_VERSION": FROM_LLVM, "LLVM_SHA256": FROM_LLVM, "LLVM_COMMON": FROM_HOST, "HOST_TOOLS": FROM_HOST,
    "RUNTIMES": FROM_RUNTIMES, "SYSROOT_LIB": FROM_RUNTIMES,
    "DEVICE_LINK": FROM_DEVICE, "DEVICE_TARGETS": FROM_DEVICE,
    "MAKE_VERSION": FROM_MAKE | {"make-source"}, "MAKE_SHA256": FROM_MAKE | {"make-source"},
    "MAKE_CONFIGURE": FROM_MAKE,
    "PYTHON_VERSION": FROM_PYTHON, "PYTHON_SHA256": FROM_PYTHON, "PYTHON_LAUNCHER": FROM_PYTHON,
    "PYTHON_MINOR": FROM_PYTHON,
    "API": FROM_SYSROOT,
    # LLVM_COMMON and RUNTIMES took their copy of the triple on import, so a real edit of it
    # (or of API, which it is made from) reaches the host tools through LLVM_COMMON.
    "TRIPLE": FROM_RUNTIMES,
    # The suffix of the host tools' names; a different host also has other compilers.
    "EXE": FROM_RUNTIMES,
    # Made from the versions above, or only where a checked input is found.
    "CLANG_MAJOR": NOTHING, "LLVM_TARBALL": NOTHING, "LLVM_URL": NOTHING, "MAKE_TARBALL": NOTHING,
    "MAKE_URL": NOTHING, "PYTHON_TARBALL": NOTHING, "PYTHON_URL": NOTHING,
    # Read by stage_output, which always runs.
    "PYTHON_NOTICES": NOTHING, "LAUNCHER": NOTHING, "LLVM_LICENSED": NOTHING,
    "LLVM_THIRD_PARTY_FILES": NOTHING, "LLVM_THIRD_PARTY_EXCERPTS": NOTHING, "MANIFEST": NOTHING,
    "PARTIAL": NOTHING, "LAUNCHER_NAMES": NOTHING,
    "STAGE_READS": NOTHING,   # the table itself
    # Read by --build-tree, which runs none of the stages.
    "BUILD_TREE_SOURCE": NOTHING, "BUILD_TREE_ROOT": NOTHING, "BUILD_TREE_SDL": NOTHING,
    "BUILD_TREE_FILES": NOTHING, "BUILD_TREE_FOLDERS": NOTHING, "BUILD_TREE_THIRD_PARTY": NOTHING,
    "INSTALL_RECORD": NOTHING, "INSTALL_SCHEMA_VERSION": NOTHING, "HLE_EVIDENCE_TABLE": NOTHING,
}
#: The same for every field of Config.
FIELD_STAGES = {
    "host_prebuilt": FROM_HOST,
    "work": FROM_HOST, "cmake": FROM_HOST, "ninja": FROM_HOST, "host_cc": FROM_HOST, "host_cxx": FROM_HOST,
    "sh": FROM_MAKE,
    # Checked against a pin that a stage names, so where they are changes nothing.
    "llvm_tarball": NOTHING, "bionic": NOTHING, "extra": NOTHING, "make_tarball": NOTHING,
    "python_tarball": NOTHING,
    "jobs": NOTHING,   # how fast, not what
}


class StageInputTests(unittest.TestCase):
    """A change rebuilds the stages built from it, and no others (#4930)."""

    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory(prefix="nk-tc-test-")
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        # Stand-ins for the host's programs, so that nothing depends on what this PC has.
        self.programs = {name: self.root / "tools" / f"{name}{toolchain.EXE}"
                         for name in ("cmake", "ninja", "host_cc", "host_cxx", "sh")}
        for path in self.programs.values():
            path.parent.mkdir(exist_ok=True)
            path.write_bytes(path.name.encode())
            path.chmod(0o755)
        self.cfg = toolchain.Config(**{**_config(self.root / "work").__dict__,
                                       **{name: str(path) for name, path in self.programs.items()}})
        self.folders = {
            "llvm-source": self.cfg.src, "host": self.cfg.build / "host", "sysroot": self.cfg.sysroot,
            "runtimes": self.cfg.build / "rt", "device": self.cfg.build / "android",
            "make-source": self.cfg.make_src, "make": self.cfg.build / "make", "python": self.cfg.build / "python"}
        for folder in self.folders.values():
            folder.mkdir(parents=True)
        self.finish_every_stage()

    def finish_every_stage(self) -> None:
        for stage, identity in self.cfg.identities().items():
            toolchain._mark(self.folders[stage], identity)

    def rebuilt(self, cfg: toolchain.Config | None = None) -> set[str]:
        """The stages whose finished folder no longer matches."""
        return {stage for stage, identity in (cfg or self.cfg).identities().items()
                if not toolchain._done(self.folders[stage], identity)}

    def changed(self, value: object) -> object:
        if isinstance(value, Path):
            other = self.root / "other" / value.name
            other.parent.mkdir(exist_ok=True)
            other.write_bytes(b"something else")
            return other
        if isinstance(value, tuple):
            return (*value, "-DNEW=ON")
        if isinstance(value, dict):
            return dict(value)
        return value + 1 if isinstance(value, int) else f"{value}x"

    def test_nothing_is_built_again_without_a_change(self) -> None:
        self.assertEqual(self.rebuilt(), set())

    def test_each_pin_and_flag_rebuilds_its_stages(self) -> None:
        names = {name for name in vars(toolchain) if re.fullmatch(r"[A-Z][A-Z0-9_]*", name)}
        self.assertEqual(names, set(CONSTANT_STAGES), "give each pin or flag a row in CONSTANT_STAGES")
        for name, stages in CONSTANT_STAGES.items():
            with self.subTest(name), \
                    mock.patch.object(toolchain, name, self.changed(getattr(toolchain, name))):
                self.assertEqual(self.rebuilt(), set(stages))

    @mock.patch("platform.system", lambda: "Linux")
    @mock.patch("platform.machine", lambda: "x86_64")
    def test_each_config_field_rebuilds_its_stages(self) -> None:
        names = {field.name for field in dataclasses.fields(toolchain.Config)}
        self.assertEqual(names, set(FIELD_STAGES), "give each field a row in FIELD_STAGES")
        for name, stages in FIELD_STAGES.items():
            with self.subTest(name):
                changed = toolchain.Config(**{**self.cfg.__dict__, name: self.changed(getattr(self.cfg, name))})
                self.assertEqual(self.rebuilt(changed), set(stages))

    def test_a_program_updated_under_the_same_name_rebuilds_its_stages(self) -> None:
        for name, path in self.programs.items():
            with self.subTest(name):
                before = path.read_bytes()
                path.write_bytes(before + b" updated")
                self.assertEqual(self.rebuilt(), set(FIELD_STAGES[name]))
                path.write_bytes(before)
        real = shutil.which
        with mock.patch.object(shutil, "which", lambda name: None if name == "git" else real(name)):
            self.assertEqual(self.rebuilt(), set() if real("git") is None else set(FROM_SYSROOT))

    def test_a_sysroot_change_leaves_the_host_tools_alone(self) -> None:
        sysroot = toolchain.android_sysroot
        pins = sysroot.load_pins()
        name = min(pins)
        script = self.root / "android_sysroot.py"
        script.write_bytes(b"# another layout")
        changes: dict[str, contextlib.AbstractContextManager[object]] = {
            "a new header": mock.patch.object(sysroot, "load_pins", lambda: {**pins, "new.h": "0" * 64}),
            "a changed pin": mock.patch.object(sysroot, "load_pins", lambda: {**pins, name: "0" * 64}),
            "bionic": mock.patch.object(sysroot, "BIONIC_COMMIT", "0" * 40),
            "the sysroot script": mock.patch.object(sysroot, "__file__", str(script)),
            "the stub script": mock.patch.object(sysroot.android_stubgen, "__file__", str(script)),
        }
        for what, change in changes.items():
            with self.subTest(what), change:
                self.assertEqual(self.rebuilt(), set(FROM_SYSROOT))

    def test_the_launcher_source_rebuilds_only_python(self) -> None:
        source = self.root / "nk_python_launcher.c"
        source.write_bytes(b"int main(void) { return 0; }")
        with mock.patch.object(toolchain, "PYTHON_LAUNCHER", source):
            self.finish_every_stage()
            source.write_bytes(b"int main(void) { return 1; }")
            self.assertEqual(self.rebuilt(), set(FROM_PYTHON))

    def test_each_stage_reads_its_own_stamp(self) -> None:
        class Started(Exception):
            pass

        functions = {"llvm-source": toolchain.extract_source, "host": toolchain.stage_host,
                     "sysroot": toolchain.stage_sysroot, "runtimes": toolchain.stage_runtimes,
                     "device": toolchain.stage_device, "make-source": toolchain.stage_make,
                     "make": toolchain.stage_make, "python": toolchain.stage_python}
        self.assertEqual(set(functions), set(toolchain.STAGE_READS))
        identities = self.cfg.identities()
        with mock.patch.object(toolchain, "_start", side_effect=Started) as start, \
                mock.patch.object(toolchain, "verify_tarball"), \
                mock.patch.object(toolchain, "read_python_package"):
            for function in functions.values():
                function(self.cfg, identities)   # finished: starts nothing
            for stage, function in functions.items():
                with self.subTest(stage):
                    (self.folders[stage] / ".done").unlink()
                    if stage == "make-source":   # unpacked only when make is built
                        (self.folders["make"] / ".done").unlink()
                    with self.assertRaises(Started):
                        function(self.cfg, identities)
                    start.assert_called_with(self.folders[stage], identities[stage])
                    self.finish_every_stage()

    def test_a_folder_cleared_half_way_is_not_finished(self) -> None:
        # Other inputs start the stage, the clearing stops (a file in use), and the old inputs are back.
        folder = self.folders["host"]
        old = self.cfg.identities()["host"]
        toolchain._start(folder, old)
        toolchain._mark(folder, old)
        with mock.patch.object(shutil, "rmtree", side_effect=OSError("in use")), \
                self.assertRaisesRegex(OSError, "in use"):
            toolchain._start(folder, "other inputs")
        self.assertFalse(toolchain._done(folder, old))
        (folder / "left-over.o").write_bytes(b"o")
        toolchain._start(folder, old)
        self.assertFalse((folder / "left-over.o").exists())

    def test_a_cleared_sysroot_gets_its_libcxx_again(self) -> None:
        # Pins A built everything, pins B stopped inside the sysroot, and A is back: the
        # runtimes' own stamp still names A, but the libc++ they put into the sysroot is gone.
        with mock.patch.object(toolchain.android_sysroot, "BIONIC_COMMIT", "0" * 40), \
                mock.patch.object(toolchain.android_sysroot, "read_bionic", side_effect=OSError("stopped")), \
                self.assertRaisesRegex(OSError, "stopped"):
            toolchain.stage_sysroot(self.cfg, self.cfg.identities())
        self.assertEqual(self.rebuilt(), {"sysroot", "runtimes"})

    def test_the_docstring_table_is_the_one_in_use(self) -> None:
        text = toolchain.__doc__ or ""
        lines = text[text.index("    stage        its own inputs"):text.index("After a semicolon")].splitlines()
        column = lines[0].index("reads")
        table: dict[str, list[str]] = {}
        stage = ""
        for line in lines[2:]:
            stage = line[4:17].strip() or stage
            if line.strip():
                table.setdefault(stage, []).extend(line[column:].split())
        self.assertEqual({name: tuple(read for read in reads if read != "-") for name, reads in table.items()},
                         toolchain.STAGE_READS)


class ChangeDuringBuildTests(unittest.TestCase):
    """main() with its external steps stubbed: an input that changes under a build is never stamped as built."""

    AFTER_SYSROOT = ["sysroot", "runtimes", "device", "make", "python"]

    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory(prefix="nk-tc-test-")
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.build = self.root / "work" / "build"
        self.script = self.root / "android_sysroot.py"
        self.script.write_bytes(b"# the script")
        self.launcher = self.root / "nk_python_launcher.c"
        self.launcher.write_bytes(b"int main(void) { return 0; }")
        self.programs = {}
        for name in ("cmake", "ninja", "host-cc", "host-cxx", "sh"):
            self.programs[name] = self.root / f"{name}{toolchain.EXE}"
            self.programs[name].write_bytes(name.encode())
            self.programs[name].chmod(0o755)
        for archive, name in (("llvm.tar.xz", f"llvm-project-{toolchain.LLVM_VERSION}.src/llvm/CMakeLists.txt"),
                              ("make.tar.gz", f"make-{toolchain.MAKE_VERSION}/configure")):
            with tarfile.open(self.root / archive, "w") as tar:
                tar.addfile(tarfile.TarInfo(name))
        self.pins = {"include/a.h": "0" * 64}
        self.ran: list[str] = []
        self.changes: dict[str, Callable[[], object]] = {}
        sysroot = toolchain.android_sysroot
        package = toolchain.PythonPackage({}, {}, {}, b"psf")
        patch: Any
        for patch in (
                mock.patch.object(toolchain, "_run", self._run),
                mock.patch.object(toolchain, "verify_tarball"),
                mock.patch.object(toolchain, "check_no_ndk_runtime"),
                mock.patch.object(toolchain, "check_device_executable"),
                mock.patch.object(toolchain, "read_python_package", lambda _tarball: package),
                mock.patch.object(toolchain, "PYTHON_LAUNCHER", self.launcher),
                mock.patch.object(toolchain, "stage_output", lambda _cfg, _out: {}),
                mock.patch.object(sysroot, "__file__", str(self.script)),
                mock.patch.object(sysroot, "load_pins", lambda: dict(self.pins)),
                mock.patch.object(sysroot, "read_bionic", lambda _bionic: {}),
                mock.patch.object(sysroot, "read_extra", lambda _root, _pins: {}),
                mock.patch.object(sysroot, "extra_header_entries", lambda _extra: {}),
                mock.patch.object(sysroot, "header_entries", lambda _files, _extra: {}),
                mock.patch.object(sysroot, "stub_inputs", lambda _files, _extra: []),
                mock.patch.object(sysroot, "notice_entries", lambda _files, _extra: {}),
                mock.patch.object(sysroot, "build_objects", self._build_objects)):
            patch.start()
            self.addCleanup(patch.stop)

    def _step(self, stage: str) -> None:
        self.ran.append(stage)
        self.changes.pop(stage, lambda: None)()

    def _build_objects(self, *_args: object) -> dict[str, object]:
        self._step("sysroot")
        return {f"{toolchain.SYSROOT_LIB}/crt1.o": toolchain.android_sysroot.Entry(b"o")}

    def _run(self, _command: list[str], _log: Path, what: str, *_args: object) -> None:
        stage = {"host build": "host", "runtimes build": "runtimes", "device build": "device",
                 "make build": "make", "building the python launcher": "python"}.get(what)
        outputs = {"host": [f"host/lib/clang/{toolchain.CLANG_MAJOR}/include/a.h"],
                   "runtimes": ["rt/libclang_rt.builtins-aarch64.a", "rt-install/include/c++/v1/vector",
                                "rt-install/lib/libunwind.a", "rt-install/lib/libc++.a"],
                   "device": ["android/bin/clang", "android/bin/lld"],
                   "make": ["make/make"], "python": ["python/libnk_python.so"]}
        if stage is None:
            return
        for name in outputs[stage]:
            (self.build / name).parent.mkdir(parents=True, exist_ok=True)
            (self.build / name).write_bytes(b"built")
        self._step(stage)

    def main(self, status: int = 0) -> list[str]:
        """The stages one run builds; *status* is the exit code it must have."""
        self.ran = []
        errors = io.StringIO()
        paths = {"llvm-tarball": "llvm.tar.xz", "make-tarball": "make.tar.gz", "python-tarball": "python.tar.gz",
                 "bionic": "bionic", "extra": "extra", "work": "work", "out": "out"}
        argv = [f"--{name}={self.root / path}" for name, path in paths.items()]
        argv += [f"--{name}={path}" for name, path in self.programs.items()]
        with contextlib.redirect_stderr(errors):
            self.assertEqual(toolchain.main(argv), status, errors.getvalue())
        self.errors = errors.getvalue()
        return self.ran

    def test_a_second_run_builds_nothing(self) -> None:
        self.assertEqual(self.main(), ["host", *self.AFTER_SYSROOT])
        self.assertEqual(self.main(), [])

    def test_a_pin_changed_after_the_sysroot_rebuilds_what_reads_it(self) -> None:
        self.changes["device"] = lambda: self.pins.update({"include/b.h": "1" * 64})
        self.assertEqual(self.main(), ["host", *self.AFTER_SYSROOT])
        self.assertEqual(self.main(), self.AFTER_SYSROOT)
        self.assertEqual(self.main(), [])

    def test_a_script_changed_before_its_stage_stops_the_build_there(self) -> None:
        # The running tool holds the old script: it must not be stamped as the new one.
        self.changes["host"] = lambda: self.script.write_bytes(b"# another layout")
        self.assertEqual(self.main(status=1), ["host"])
        self.assertIn("sysroot: inputs changed while the build ran (scripts)", self.errors)
        self.assertEqual(self.main(), self.AFTER_SYSROOT)

    def test_a_program_updated_under_its_stage_leaves_no_stamp(self) -> None:
        ninja = self.programs["ninja"]
        self.changes["device"] = lambda: ninja.write_bytes(b"updated")
        self.assertEqual(self.main(status=1), ["host", "sysroot", "runtimes", "device"])
        self.assertIn("device: inputs changed while the build ran (programs)", self.errors)
        # Put back, the inputs are the recorded ones again, but the folder is not built from them.
        ninja.write_bytes(b"ninja")
        left_over = self.build / "android" / "left-over.o"
        left_over.write_bytes(b"o")
        self.assertEqual(self.main(), ["device", "make", "python"])
        self.assertFalse(left_over.exists())

    def test_every_stage_checks_its_inputs_before_and_after(self) -> None:
        # No stage may start from, or stamp, inputs that are not the recorded ones.
        checked: list[str] = []
        real = toolchain.check_inputs

        def check(cfg: toolchain.Config, stage: str, identity: str) -> None:
            checked.append(stage)
            self.assertEqual(json.loads(identity)["stage"], stage)
            real(cfg, stage, identity)

        with mock.patch.object(toolchain, "check_inputs", check):
            self.main()
        self.assertEqual(checked, [stage for stage in ("host", *self.AFTER_SYSROOT) for _ in range(2)])


COMPILER_STAGES = ("source", "host", "rt", "device")


class StageOutputTests(unittest.TestCase):
    """stage_output writes --out from scratch, so nothing from an earlier run ships or is listed."""

    def _build(self, cfg: toolchain.Config) -> None:
        """The stage folders stage_output copies from, with stand-in bytes."""
        files = {
            cfg.build / "android" / "bin" / "clang": b"clang",
            cfg.build / "android" / "bin" / "lld": b"lld",
            cfg.build / "android" / "lib" / "clang" / toolchain.CLANG_MAJOR / "include" / "a.h": b"h",
            cfg.build / "make" / "make": b"make",
            cfg.build / "python" / "lib" / f"libpython{toolchain.PYTHON_MINOR}.so": b"py",
            cfg.build / "python" / "libnk_python.so": b"launcher",
            cfg.build / "python" / "python-stdlib.tar": b"tar",
            cfg.build / "python" / "LICENSE.txt": b"psf",
            cfg.build / "sysroot.tar": b"tar",
            cfg.resource / "lib" / "linux" / "libclang_rt.builtins-aarch64-android.a": b"a",
            cfg.make_src / "COPYING": b"gpl",
        }
        files.update({cfg.src / project / "LICENSE.TXT": b"licence" for project in toolchain.LLVM_LICENSED})
        files.update({cfg.src / relative: b"notice" for relative in toolchain.LLVM_THIRD_PARTY_FILES})
        for path, data in files.items():
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)

    def _stage(self, cfg: toolchain.Config, out: Path) -> dict[str, str]:
        def run(command: list[str], log: Path, what: str, *args: object, **kwargs: object) -> None:
            Path(command[command.index("-o") + 1]).write_bytes(b"ld launcher")

        import package_notices
        reference = {"repository": "https://example.invalid/nakagawa", "commit": "0123abc", "local_changes": False}
        with mock.patch.object(toolchain, "_run", run), \
                mock.patch.object(toolchain, "read_pinned", lambda *args: b"notice"), \
                mock.patch.object(toolchain, "third_party_notices", lambda src: "notices\n"), \
                mock.patch.object(package_notices, "source_reference", lambda *args: reference):
            staged: dict[str, str] = toolchain.stage_output(cfg, out)
        return staged

    def test_manifest_names_the_release_only_when_used(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp, \
                mock.patch("platform.system", return_value="Linux"), mock.patch("platform.machine", return_value="x86_64"):
            cfg = _config(Path(tmp) / "work")
            self._build(cfg)
            out = Path(tmp) / "out"
            self._stage(dataclasses.replace(cfg, host_prebuilt=Path(tmp) / "host.tar.xz"), out)
            manifest = out / toolchain.MANIFEST
            self.assertEqual(json.loads(manifest.read_text(encoding="utf-8"))["host_prebuilt"],
                             list(toolchain.host_pin()))
            self._stage(cfg, out)
            self.assertNotIn("host_prebuilt", json.loads(manifest.read_text(encoding="utf-8")))

    def test_files_an_earlier_run_left_are_neither_shipped_nor_listed(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            cfg = _config(Path(tmp) / "work")
            self._build(cfg)
            out = Path(tmp) / "out"
            stale = out / "jniLibs" / "arm64-v8a" / "libold_python.so"   # an earlier CPython pin's
            stale.parent.mkdir(parents=True)
            stale.write_bytes(b"old")
            (out / "toolchain-manifest.json").write_text("{}\n", encoding="utf-8")
            manifest = self._stage(cfg, out)
            self.assertFalse(stale.exists())
            self.assertNotIn("jniLibs/arm64-v8a/libold_python.so", manifest)
            self.assertIn(f"jniLibs/arm64-v8a/libpython{toolchain.PYTHON_MINOR}.so", manifest)
            self.assertFalse((out / toolchain.PARTIAL).exists())
            listed = json.loads((out / "toolchain-manifest.json").read_text(encoding="utf-8"))["files"]
            on_disk = sorted(path.relative_to(out).as_posix() for path in out.rglob("*")
                             if path.is_file() and path.name != "toolchain-manifest.json")
            self.assertEqual(sorted(listed), on_disk)

    def test_the_launcher_is_staged_under_both_names_with_the_same_bytes(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            cfg = _config(Path(tmp) / "work")
            self._build(cfg)
            out = Path(tmp) / "out"
            manifest = self._stage(cfg, out)
            libs = out / "jniLibs" / "arm64-v8a"
            self.assertEqual((libs / "libnk_cc.so").read_bytes(), b"ld launcher")
            self.assertEqual((libs / "libnk_cc.so").read_bytes(), (libs / "libnk_ld.so").read_bytes())
            for name in toolchain.LAUNCHER_NAMES:
                self.assertEqual(manifest[f"jniLibs/arm64-v8a/{name}"], toolchain.sha256_file(libs / name))
            listed = json.loads((out / "toolchain-manifest.json").read_text(encoding="utf-8"))["files"]
            self.assertEqual(listed["jniLibs/arm64-v8a/libnk_cc.so"], listed["jniLibs/arm64-v8a/libnk_ld.so"])

    def test_an_interrupted_stage_output_is_cleared(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            cfg = _config(Path(tmp) / "work")
            self._build(cfg)
            out = Path(tmp) / "out"
            out.mkdir()
            (out / toolchain.PARTIAL).write_text("x\n", encoding="utf-8")
            (out / "left-over").write_bytes(b"x")
            self.assertNotIn("left-over", self._stage(cfg, out))
            self.assertFalse((out / "left-over").exists())

    def test_a_folder_this_tool_did_not_write_is_refused(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-tc-test-") as tmp:
            cfg = _config(Path(tmp) / "work")
            self._build(cfg)
            out = Path(tmp) / "out"
            out.mkdir()
            (out / "keep.txt").write_bytes(b"someone else's")
            with self.assertRaisesRegex(toolchain.ToolchainError, "refusing to clear"):
                self._stage(cfg, out)
            self.assertEqual((out / "keep.txt").read_bytes(), b"someone else's")


def _git(repo: Path, *args: str) -> None:
    subprocess.run(["git", "-c", "user.name=Test", "-c", "user.email=test@example.invalid",
                    "-c", "commit.gpgsign=false", "-C", str(repo), *args],
                   check=True, capture_output=True)


#: One tracked file under every rule build_tree_selected has, so a synthetic tree passes the
#: check that each rule matched something.
TREE_IN = (
    *toolchain.BUILD_TREE_FILES,
    "tools/nk_cli.py", "tools/nk_core/launcher.py", "mk/pipeline.mk", "src/rt/recomp.h",
    "src/rt/gpu_sdl3vk/shaders/a.comp", "src/core/nk_x.c", "src/ui/nk_ui.c", "assets/vfpu/a.json",
    "assets/titles/t.json", "assets/fonts/ui/f.ttf", "tests/fixtures/fonts/liberation/L.ttf",
    "tests/fixtures/fonts/notosansjp/N.otf", "tests/fixtures/fonts/mplus1p/M.ttf",
    "tests/fixtures/fonts/gowundodum/G.ttf", "third_party/libchdr/a.c", "third_party/clay/clay.h",
    "third_party/fidelityfx_sdk/a.h", "third_party/portable-snippets/a.h", "third_party/stb/a.h",
    "third_party/xbrz/xbrz.c", "third_party/licenses/sdl3/LICENSE.txt",
    "third_party/rcheevos/LICENSE", "third_party/kenney/input-prompts/License.txt",
    "third_party/monocypher/LICENCE.md", "third_party/spdx/LICENSE", "tools/hle_registry_meta.py",
)
TREE_OUT = (
    "tools/test_nk_cli.py", "tools/nk_core/test_launcher.py", "tools/notes.txt", "tools/psp_oracle/x.py",
    "tools/ghidra_scripts/a.py", "mk/readme.txt", "mk/sub/a.mk", "third_party/rcheevos/src/rc_client.c",
    "third_party/rcheevos/include/rc_client.h", "third_party/monocypher/monocypher.c",
    "third_party/dr_libs/dr_wav.h", "third_party/kenney/input-prompts/kbd_d.png",
    "third_party/anime4k/Anime4K_Upscale_CNN_x2_M.glsl", "tests/native/test_x.c",
    "tests/fixtures/fonts/other/O.ttf", "src/player/main.c", "src/ref/selftest.cpp",
    "docs/README.md", "docs/cleanroom/other.md", "assets/music/a.ogg", "assets/redump/a.zip",
    "android/app/build.gradle.kts", ".github/workflows/ci.yml", "build/x.c", "place_game_here/g.iso",
)
SDL_HEADERS = {"SDL3": ("SDL.h", "SDL_version.h"), "SDL3_ttf": ("SDL_ttf.h", "SDL_textengine.h")}
#: The HLE metadata the title build checks the evidence of (android_toolchain.HLE_EVIDENCE_TABLE).
HLE_TABLE = "tools/hle_registry_meta.py"


class BuildTreeTests(unittest.TestCase):
    """--build-tree: build-tree.tar (the tracked files the title build needs) and sdl3-include.tar."""

    components = json.dumps({"native": {"rcheevos": {"license_texts": [{"file": "third_party/rcheevos/LICENSE"}]}}})
    #: tools/hle_registry_meta.py: the HLE metadata, which cites no file here.
    hle_evidence = "HANDLER_EVIDENCE = {}\n"

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="nk-tc-tree-")
        self.addCleanup(self._tmp.cleanup)
        self.root = Path(self._tmp.name)
        self.repo = self.root / "repo"
        self.repo.mkdir()
        _git(self.repo, "init", "-q")
        for path in (*TREE_IN, *TREE_OUT):
            self._write(path, path.encode())
        self._write("assets/third_party_components.json", self.components.encode())
        self._write(HLE_TABLE, self.hle_evidence.encode())
        (self.repo / ".gitignore").write_text("ignored.txt\n", encoding="utf-8")
        _git(self.repo, "add", "-A")
        _git(self.repo, "commit", "-q", "-m", "tree")
        for name, files in SDL_HEADERS.items():
            for file in files:
                header = self.root / "inc" / name / file
                header.parent.mkdir(parents=True, exist_ok=True)
                header.write_bytes(f"/* {name}/{file} */\n".encode())
        (self.root / "inc" / "SDL3" / "notes.txt").write_bytes(b"not a header")
        self.out = self.root / "out"

    def _write(self, path: str, data: bytes) -> None:
        target = self.repo / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)

    def _head(self) -> str:
        return subprocess.run(["git", "-C", str(self.repo), "rev-parse", "HEAD"], check=True,
                              capture_output=True, text=True).stdout.strip()

    def _run(self, out: Path | None = None) -> dict[str, tuple[int, str]]:
        inc = self.root / "inc"
        written: dict[str, tuple[int, str]] = toolchain.write_build_tree(
            out or self.out, self.repo, inc, inc)
        return written

    @staticmethod
    def _names(archive: Path) -> dict[str, tarfile.TarInfo]:
        with tarfile.open(archive) as tar:
            return {member.name: member for member in tar.getmembers() if not member.isdir()}

    def test_the_listed_paths_are_in_and_the_rest_is_out(self) -> None:
        licences = frozenset({"third_party/rcheevos/LICENSE"})
        for path in TREE_IN:
            self.assertIsNotNone(toolchain.build_tree_selected(path, licences), path)
        for path in TREE_OUT:
            self.assertIsNone(toolchain.build_tree_selected(path, licences), path)

    def test_a_component_licence_text_is_in_wherever_it_is(self) -> None:
        self.assertIsNone(toolchain.build_tree_selected("docs/odd/TERMS.txt"))
        self.assertEqual(toolchain.build_tree_selected("docs/odd/TERMS.txt", frozenset({"docs/odd/TERMS.txt"})),
                         "licence text")

    def test_the_files_the_hle_metadata_cites_go_in_wherever_they_are(self) -> None:
        """Every title build checks that each file the HLE metadata cites as evidence exists
        (hle_manifest.validate_meta). Failing before: the first build on a Retroid stopped with
        "handler 'h_SetCompiledSdkVersion' cites non-existent evidence file
        'tests/native/sdkver_selftest.c'"."""
        self._write(HLE_TABLE, (
            'HANDLER_EVIDENCE = {"h_a": ["tests/native/a_selftest.c:h_a", "PSP SDK documentation: sceA"],\n'
            '                    "h_b": ["tools/test_b.py", "tests/fixtures/psp_oracle/probe.c:probe_b"]}\n'
        ).encode())
        cited = ("tests/native/a_selftest.c", "tools/test_b.py", "tests/fixtures/psp_oracle/probe.c")
        for path in cited:
            self._write(path, path.encode())
        _git(self.repo, "add", "-A")
        _git(self.repo, "commit", "-q", "-m", "evidence")
        self._run()
        names = set(self._names(self.out / "build-tree.tar"))
        for path in cited:
            self.assertIn(f"source/{path}", names)
        self.assertNotIn("source/tests/native/test_x.c", names)
        self.assertEqual(toolchain.build_tree_selected("tools/test_b.py", evidence=frozenset(cited)),
                         "HLE evidence")
        self.assertIsNone(toolchain.build_tree_selected("tools/test_b.py"))

    def test_hle_metadata_that_cannot_be_read_is_refused_by_name(self) -> None:
        for text in ("HANDLER_EVIDENCE = {\n", "OTHER = 1\n"):
            with self.subTest(text=text):
                self._write(HLE_TABLE, text.encode())
                with self.assertRaisesRegex(toolchain.ToolchainError, "hle_registry_meta.py: cannot read"):
                    toolchain.build_tree_source(self.repo)
        (self.repo / HLE_TABLE).unlink()
        with self.assertRaisesRegex(toolchain.ToolchainError, "no HLE metadata"):
            toolchain.build_tree_source(self.repo)

    def test_third_party_keeps_licence_texts_of_what_it_leaves_out(self) -> None:
        for path in ("third_party/rcheevos/LICENSE", "third_party/dr_libs/LICENSE.txt",
                     "third_party/kenney/interface-sounds/License.txt", "third_party/spdx/NOTICE.md",
                     "third_party/libchdr/deps/zstd-1.5.7/COPYING"):
            self.assertIsNotNone(toolchain.build_tree_selected(path), path)
        self.assertIsNone(toolchain.build_tree_selected("third_party/rcheevos/src/rhash/md5.c"))

    def test_the_source_archive_holds_only_tracked_files_of_the_selection(self) -> None:
        self._write("untracked.py", b"x")
        self._write("tools/untracked.py", b"x")
        self._write("ignored.txt", b"x")
        self._write("src/rt/untracked.c", b"x")
        self._run()
        names = set(self._names(self.out / "build-tree.tar"))
        self.assertEqual(names, {*(f"source/{path}" for path in TREE_IN), ".nakagawa-install.json"})
        with tarfile.open(self.out / "build-tree.tar") as tar:
            for path in TREE_IN:
                expected = {"assets/third_party_components.json": self.components.encode(),
                            HLE_TABLE: self.hle_evidence.encode()}.get(path, path.encode())
                member = tar.extractfile(f"source/{path}")
                assert member is not None
                self.assertEqual(member.read(), expected, path)

    def test_the_archives_have_fixed_metadata_and_regular_members_only(self) -> None:
        self._run()
        for name in ("build-tree.tar", "sdl3-include.tar"):
            with tarfile.open(self.out / name) as tar:
                members = tar.getmembers()
            for member in members:
                self.assertTrue(member.isfile() or member.isdir(), member.name)
                self.assertEqual((member.mtime, member.uid, member.gid, member.uname, member.gname),
                                 (0, 0, 0, "", ""), member.name)
                self.assertEqual(member.mode, 0o755 if member.isdir() else 0o644, member.name)
            files = [member.name for member in members if member.isfile()]
            self.assertEqual(files, sorted(files))

    def test_the_sdl_archive_holds_the_headers_of_both_libraries(self) -> None:
        written = self._run()
        names = self._names(self.out / "sdl3-include.tar")
        self.assertEqual(sorted(names), ["SDL3/SDL.h", "SDL3/SDL_version.h",
                                         "SDL3_ttf/SDL_textengine.h", "SDL3_ttf/SDL_ttf.h"])
        self.assertEqual(written["sdl3-include.tar"][0], 4)

    def test_the_install_record_is_the_one_the_installed_player_reads(self) -> None:
        import package_notices
        import stage_install
        self._run()
        install = self.root / "install"
        with tarfile.open(self.out / "build-tree.tar") as tar:
            tar.extractall(install, filter="data")
        record = json.loads((install / ".nakagawa-install.json").read_text(encoding="utf-8"))
        self.assertEqual(record["source_commit"], self._head())
        self.assertEqual(record["schema_version"], stage_install.SCHEMA_VERSION)
        self.assertLessEqual(set(stage_install.MARKER_REQUIRED_KEYS), set(record))
        self.assertTrue((install / "source" / "Makefile").is_file())
        self.assertEqual(stage_install._read_marker(install), record)
        self.assertEqual(package_notices.runtime_source_commit(install / "source")["commit"], self._head())

    def test_two_runs_give_the_same_bytes(self) -> None:
        first = self._run()
        second = self._run(self.root / "again")
        self.assertEqual(first, second)
        for name, (_count, digest) in first.items():
            self.assertEqual((self.out / name).read_bytes(), (self.root / "again" / name).read_bytes())
            self.assertEqual(hashlib.sha256((self.out / name).read_bytes()).hexdigest(), digest)
        # A later checkout time changes nothing: the archive carries no file times.
        os.utime(self.repo / "Makefile", (1_900_000_000, 1_900_000_000))
        self.assertEqual(self._run(self.root / "third"), first)

    def test_a_change_to_a_selected_file_changes_the_archive(self) -> None:
        first = self._run()
        self._write("src/core/nk_x.c", b"changed")
        self.assertNotEqual(self._run(self.root / "again")["build-tree.tar"], first["build-tree.tar"])
        self.assertEqual(self._run(self.root / "again")["sdl3-include.tar"], first["sdl3-include.tar"])

    def test_a_folder_that_is_not_a_git_checkout_is_refused(self) -> None:
        (self.root / "plain").mkdir()
        with self.assertRaisesRegex(toolchain.ToolchainError, "git rev-parse HEAD"):
            toolchain.write_build_tree(self.out, self.root / "plain", self.root / "inc", self.root / "inc")
        self.assertFalse(self.out.exists())

    def test_a_checkout_missing_a_rule_s_files_is_refused(self) -> None:
        _git(self.repo, "rm", "-q", "-r", "mk")
        _git(self.repo, "commit", "-q", "-m", "no mk")
        with self.assertRaisesRegex(toolchain.ToolchainError, r"no tracked file for .*mk/\*\.mk"):
            self._run()

    def test_a_tracked_file_missing_from_the_working_tree_is_refused(self) -> None:
        (self.repo / "Makefile").unlink()
        with self.assertRaisesRegex(toolchain.ToolchainError, "not a regular file"):
            self._run()

    def test_a_licence_text_the_inventory_names_but_git_lacks_is_refused(self) -> None:
        self._write("assets/third_party_components.json", json.dumps(
            {"native": {"x": {"license_texts": [{"file": "docs/missing/LICENSE"}]}}}).encode())
        _git(self.repo, "commit", "-q", "-a", "-m", "inventory")
        with self.assertRaisesRegex(toolchain.ToolchainError, "docs/missing/LICENSE are not tracked"):
            self._run()

    def test_sdl_headers_must_be_where_they_are_named(self) -> None:
        with self.assertRaisesRegex(toolchain.ToolchainError, "no SDL3/ folder"):
            toolchain.write_build_tree(self.out, self.repo, self.root / "nowhere", self.root / "inc")
        # The text engine's header too: without it the title has no pause menu or dialog text.
        textengine = self.root / "inc" / "SDL3_ttf" / "SDL_textengine.h"
        kept = textengine.read_bytes()
        textengine.unlink()
        with self.assertRaisesRegex(toolchain.ToolchainError, "no SDL_textengine.h"):
            self._run()
        textengine.write_bytes(kept)
        (self.root / "inc" / "SDL3_ttf" / "SDL_ttf.h").unlink()
        with self.assertRaisesRegex(toolchain.ToolchainError, "no SDL_ttf.h"):
            self._run()

    def _cli(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run([sys.executable, "-I", str(Path(toolchain.__file__)), *args],
                              capture_output=True, text=True, check=False)

    def test_the_command_line_prints_one_line_per_archive(self) -> None:
        inc = str(self.root / "inc")
        result = self._cli("--build-tree", str(self.out), "--repo", str(self.repo),
                           "--sdl3-include", inc, "--sdl3-ttf-include", inc)
        self.assertEqual(result.returncode, 0, result.stderr)
        written = self._run(self.root / "again")
        self.assertEqual(result.stdout.splitlines(), [
            f"android_toolchain: {written[name][1]}  {name}  {written[name][0]} files"
            for name in ("build-tree.tar", "sdl3-include.tar")])

    def test_the_command_line_reports_a_refusal_and_exits_1(self) -> None:
        inc = str(self.root / "inc")
        result = self._cli("--build-tree", str(self.out), "--repo", str(self.root / "nowhere"),
                           "--sdl3-include", inc, "--sdl3-ttf-include", inc)
        self.assertEqual(result.returncode, 1)
        self.assertIn("android_toolchain: ", result.stderr)

    def test_the_build_tree_mode_needs_its_own_arguments_not_the_toolchain_ones(self) -> None:
        result = self._cli("--build-tree", str(self.out))
        self.assertEqual(result.returncode, 2)
        self.assertIn("--repo", result.stderr)
        self.assertNotIn("--llvm-tarball", result.stderr)

    def test_the_toolchain_mode_still_asks_for_its_arguments(self) -> None:
        result = self._cli("--repo", str(self.repo))
        self.assertEqual(result.returncode, 2)
        self.assertIn("--llvm-tarball", result.stderr)


if __name__ == "__main__":
    unittest.main()
