#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

from __future__ import annotations

from pathlib import Path
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import vulkan_sdk  # noqa: E402
from vulkan_sdk import (  # noqa: E402
    VulkanSdkError, default_ucrt64_prefixes, discover_vulkan_sdk, discover_vulkan_sdk_source,
    is_usable_vulkan_sdk,
)
from makefile_text import read_makefile  # noqa: E402

try:
    from test_build_truth import _scratch_build_root
except ModuleNotFoundError:
    from tools.test_build_truth import _scratch_build_root


def _find_gnu_make() -> str | None:
    if sys.platform == "darwin":
        return shutil.which("mingw32-make") or shutil.which("gmake") or shutil.which("make")
    return shutil.which("mingw32-make") or shutil.which("make")


class VulkanSdkDiscoveryTests(unittest.TestCase):
    def make_sdk(self, root: Path, name: str, *, complete: bool = True) -> Path:
        sdk = root / name
        (sdk / "Include" / "vulkan").mkdir(parents=True)
        (sdk / "Include" / "vulkan" / "vulkan.h").write_text("// synthetic header\n", encoding="ascii")
        if complete:
            (sdk / "Lib").mkdir()
            (sdk / "Lib" / "vulkan-1.lib").write_bytes(b"synthetic import library")
        return sdk

    def test_explicit_override_wins_over_environment_and_scan(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            explicit = self.make_sdk(root, "explicit")
            environment = self.make_sdk(root, "environment")
            self.make_sdk(root, "1.9.0.0")
            self.assertEqual(
                discover_vulkan_sdk(explicit, environment=str(environment), install_root=root),
                explicit.resolve(),
            )

    def test_environment_wins_over_scan(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            environment = self.make_sdk(root, "environment")
            self.make_sdk(root, "9.0.0.0")
            self.assertEqual(
                discover_vulkan_sdk(environment=str(environment), install_root=root),
                environment.resolve(),
            )

    def test_scan_uses_newest_valid_numeric_version(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self.make_sdk(root, "1.10.0.0", complete=False)
            self.make_sdk(root, "1.9.0.0")
            self.make_sdk(root, "not-a-version")
            self.make_sdk(root, "1.8.0.0")
            self.assertEqual(
                discover_vulkan_sdk(environment="", install_root=root),
                (root / "1.9.0.0").resolve(),
            )

    def test_scan_orders_complete_versions_numerically_not_by_name(self) -> None:
        # 1.10 sorts before 1.9 as a string; both are complete, so only numeric
        # ordering picks 1.10.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self.make_sdk(root, "1.9.0.0")
            self.make_sdk(root, "1.10.0.0")
            self.make_sdk(root, "1.8.0.0")
            self.assertEqual(
                discover_vulkan_sdk(environment="", install_root=root),
                (root / "1.10.0.0").resolve(),
            )

    def test_incomplete_and_malformed_installations_are_not_usable(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            incomplete = self.make_sdk(root, "1.10.0.0", complete=False)
            self.make_sdk(root, "garbage")
            self.assertFalse(is_usable_vulkan_sdk(incomplete))
            with self.assertRaisesRegex(VulkanSdkError, "No usable Vulkan SDK"):
                discover_vulkan_sdk(environment="", install_root=root, ucrt64_prefixes=())

    def test_msys2_ucrt64_vulkan_import_archive_is_usable(self) -> None:
        """The pinned UCRT64 loader package provides a GCC import archive, not .lib."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "ucrt64"
            (root / "include" / "vulkan").mkdir(parents=True)
            (root / "include" / "vulkan" / "vulkan.h").write_text("// fixture\n", encoding="ascii")
            (root / "lib").mkdir()
            (root / "lib" / "libvulkan-1.dll.a").write_bytes(b"synthetic import archive")
            self.assertTrue(is_usable_vulkan_sdk(root))
            self.assertEqual(discover_vulkan_sdk(root), root.resolve())

    @staticmethod
    def make_ucrt64(root: Path, name: str = "ucrt64") -> Path:
        prefix = root / name
        (prefix / "include" / "vulkan").mkdir(parents=True)
        (prefix / "include" / "vulkan" / "vulkan.h").write_text("// fixture\n", encoding="ascii")
        (prefix / "lib").mkdir()
        (prefix / "lib" / "libvulkan-1.dll.a").write_bytes(b"synthetic import archive")
        (prefix / "bin").mkdir()
        return prefix

    def test_ucrt64_packages_are_found_after_the_install_root(self) -> None:
        # Failing before: the UCRT64 loader package was accepted only as an explicit path,
        # so a machine set up as docs/SETUP.md says, with no Vulkan SDK install, had none.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            installs = root / "VulkanSDK"
            installs.mkdir()
            prefix = self.make_ucrt64(root)
            prefixes = [root / "absent" / "ucrt64", prefix, self.make_ucrt64(root, "later")]
            self.assertEqual(
                discover_vulkan_sdk_source(environment="", install_root=installs,
                                           ucrt64_prefixes=prefixes),
                (prefix.resolve(), vulkan_sdk.SOURCE_UCRT64),
            )
            self.assertEqual(
                discover_vulkan_sdk(environment="", install_root=installs,
                                    ucrt64_prefixes=prefixes),
                prefix.resolve(),
            )
            # An installed SDK still wins, and each earlier place names itself.
            installed = self.make_sdk(installs, "1.9.0.0")
            self.assertEqual(
                discover_vulkan_sdk_source(environment="", install_root=installs,
                                           ucrt64_prefixes=prefixes),
                (installed.resolve(), vulkan_sdk.SOURCE_INSTALL_ROOT),
            )
            self.assertEqual(
                discover_vulkan_sdk_source(environment=str(installed), install_root=installs,
                                           ucrt64_prefixes=prefixes)[1],
                vulkan_sdk.SOURCE_ENVIRONMENT,
            )
            self.assertEqual(
                discover_vulkan_sdk_source(installed, environment="", install_root=installs,
                                           ucrt64_prefixes=prefixes)[1],
                vulkan_sdk.SOURCE_EXPLICIT,
            )

    def test_a_mac_takes_the_lunarg_folder_then_homebrew(self) -> None:
        """A LunarG SDK keeps its files in macOS/, and Homebrew's packages come last (#3390)."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            installs = root / "VulkanSDK"
            brew = root / "homebrew"
            lunarg = root / "lunarg"
            for prefix, library in ((brew, "libvulkan.dylib"), (lunarg / "macOS", "libvulkan.1.dylib")):
                (prefix / "include" / "vulkan").mkdir(parents=True)
                (prefix / "include" / "vulkan" / "vulkan.h").write_text("// fixture\n", encoding="ascii")
                (prefix / "lib").mkdir()
                (prefix / "lib" / library).write_bytes(b"synthetic loader")
            installs.mkdir()
            self.assertFalse(is_usable_vulkan_sdk(brew))
            with mock.patch.object(vulkan_sdk.sys, "platform", "darwin"), \
                    mock.patch.object(vulkan_sdk, "default_ucrt64_prefixes", return_value=[]), \
                    mock.patch.object(vulkan_sdk, "default_macos_prefixes",
                                      return_value=[root / "absent", brew]):
                self.assertEqual(
                    discover_vulkan_sdk_source(lunarg, environment="", install_root=installs),
                    ((lunarg / "macOS").resolve(), vulkan_sdk.SOURCE_EXPLICIT))
                self.assertEqual(
                    discover_vulkan_sdk_source(environment=str(lunarg), install_root=installs),
                    ((lunarg / "macOS").resolve(), vulkan_sdk.SOURCE_ENVIRONMENT))
                self.assertEqual(
                    discover_vulkan_sdk_source(environment="", install_root=installs),
                    (brew.resolve(), vulkan_sdk.SOURCE_HOMEBREW))
                (brew / "lib" / "libvulkan.dylib").unlink()
                with self.assertRaisesRegex(VulkanSdkError, "brew install vulkan-headers"):
                    discover_vulkan_sdk(environment="", install_root=installs)

    def test_unusable_explicit_or_environment_never_falls_back_to_ucrt64(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            prefixes = [self.make_ucrt64(root)]
            with self.assertRaisesRegex(VulkanSdkError, "VULKAN_SDK points to an unusable"):
                discover_vulkan_sdk(environment=str(root / "missing"), install_root=root,
                                    ucrt64_prefixes=prefixes)
            with self.assertRaisesRegex(VulkanSdkError, "Explicit -vulkan-sdk path is not usable"):
                discover_vulkan_sdk(root / "missing", environment="", install_root=root,
                                    ucrt64_prefixes=prefixes)

    def test_default_ucrt64_prefixes_follow_the_toolchain_order(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            on_path = self.make_ucrt64(root / "path-install")
            from_msys_path = self.make_ucrt64(root / "msys-path-install")
            path = os.pathsep.join([
                str(root / "other" / "mingw64" / "bin"), str(root / "ucrt64"),
                f'"{on_path / "bin"}"', str(root / "tools" / "bin"),
            ])
            environment = {"PATH": path, "MSYS_PATH": str(from_msys_path / "bin")}
            with mock.patch.dict(os.environ, environment):
                prefixes = default_ucrt64_prefixes()
                if os.name != "nt":
                    # No SDK folder by default off Windows: the headers are system headers.
                    self.assertEqual(prefixes, [])
                    return
                self.assertEqual(prefixes[:2], [on_path, from_msys_path])
                self.assertEqual(len(prefixes), 3)
                self.assertEqual(prefixes[2].name, "ucrt64")
                # The production default: no prefix is passed, the environment names it.
                installs = root / "VulkanSDK"
                installs.mkdir()
                self.assertEqual(
                    discover_vulkan_sdk_source(environment="", install_root=installs),
                    (on_path.resolve(), vulkan_sdk.SOURCE_UCRT64),
                )
            with mock.patch.dict(os.environ, {"PATH": str(root / "tools" / "bin"),
                                              "MSYS_PATH": str(from_msys_path)}):
                self.assertEqual(default_ucrt64_prefixes()[0], from_msys_path)

    def test_invalid_environment_fails_with_actionable_error(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaisesRegex(VulkanSdkError, "VULKAN_SDK points to an unusable"):
                discover_vulkan_sdk(environment=str(Path(tmp) / "missing"), install_root=tmp)

    def test_missing_install_root_yields_no_candidates_without_traceback(self) -> None:
        """A missing scan root must not raise FileNotFoundError.

        The scan iterates the root directory inside a guarded try/except OSError.
        Before the fix the generator was constructed inside the guard and
        iterated outside it, so on a non-existent root the FileNotFoundError
        escaped as a traceback while the caller still saw exit 0. The scan must
        instead degrade to zero candidates and raise the normal VulkanSdkError.
        """
        with tempfile.TemporaryDirectory() as tmp:
            missing = Path(tmp) / "does-not-exist"
            self.assertFalse(missing.is_dir())
            with self.assertRaises(VulkanSdkError) as ctx:
                discover_vulkan_sdk(environment="", install_root=missing, ucrt64_prefixes=())
            self.assertNotIsInstance(ctx.exception.__cause__, FileNotFoundError)
            self.assertNotIsInstance(ctx.exception.__cause__, OSError)
            self.assertIn("No usable Vulkan SDK", str(ctx.exception))


class VulkanSdkPowerShellParityTests(unittest.TestCase):
    """tools/vulkan_sdk.ps1 (the Windows manager) accepts what tools/vulkan_sdk.py accepts."""

    PS1 = ROOT / "tools" / "vulkan_sdk.ps1"

    def _ps1_list(self, name: str) -> list[str]:
        text = self.PS1.read_text(encoding="utf-8")
        block = re.search(r"\$" + name + r" = @\((.*?)\n    \)", text, re.DOTALL)
        self.assertIsNotNone(block, name)
        assert block is not None
        return re.findall(r'Join-Path \$resolved "([^"]+)"', block.group(1))

    def test_candidate_lists_match_the_python_discovery(self) -> None:
        import vulkan_sdk

        self.assertEqual(self._ps1_list("headers"), ["\\".join(p) for p in vulkan_sdk.HEADER_CANDIDATES])
        self.assertEqual(self._ps1_list("libraries"), ["\\".join(p) for p in vulkan_sdk.LIBRARY_CANDIDATES])

    def _resolve(self, environment: str, install_root: str, extra: str = "",
                 overrides: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
        shell = shutil.which("pwsh")
        if shell is None:
            self.skipTest("PowerShell 7.6+ (pwsh) is required")
        script = (
            f". '{self.PS1}'; "
            f"Resolve-VulkanSdk -EnvironmentPath '{environment}' -InstallRoot '{install_root}'"
            f"{extra}"
        )
        env = {k: v for k, v in os.environ.items() if k != "VULKAN_SDK"}
        env.update(overrides or {})
        return subprocess.run(
            [shell, "-NoProfile", "-NonInteractive", "-Command", script],
            capture_output=True, text=True, timeout=120, env=env,
        )

    def test_manager_accepts_the_msys2_ucrt64_loader_layout(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "ucrt64"
            (root / "include" / "vulkan").mkdir(parents=True)
            (root / "include" / "vulkan" / "vulkan.h").write_text("// fixture\n", encoding="ascii")
            (root / "lib").mkdir()
            (root / "lib" / "libvulkan-1.dll.a").write_bytes(b"synthetic import archive")
            self.assertTrue(is_usable_vulkan_sdk(root))
            done = self._resolve(str(root), str(Path(tmp) / "none"))
            self.assertEqual(done.returncode, 0, done.stderr)
            self.assertEqual(Path(done.stdout.strip()).resolve(), root.resolve())

    def test_manager_falls_back_to_ucrt64_like_the_python_discovery(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            installs = root / "VulkanSDK"
            installs.mkdir()
            prefix = VulkanSdkDiscoveryTests.make_ucrt64(root)
            absent = root / "absent" / "ucrt64"
            expected = discover_vulkan_sdk(environment="", install_root=installs,
                                           ucrt64_prefixes=[absent, prefix])
            done = self._resolve("", str(installs), f" -Ucrt64Prefix '{absent}','{prefix}'")
            self.assertEqual(done.returncode, 0, done.stderr)
            self.assertEqual(Path(done.stdout.strip()).resolve(), expected)
            # No prefix at all is the old result: nothing usable, by name.
            done = self._resolve("", str(installs), " -Ucrt64Prefix @()")
            self.assertNotEqual(done.returncode, 0, done.stdout)
            self.assertIn("No usable Vulkan SDK found", done.stderr)
            # An unusable VULKAN_SDK is an error before any fallback.
            done = self._resolve(str(root / "missing"), str(installs), f" -Ucrt64Prefix '{prefix}'")
            self.assertNotEqual(done.returncode, 0, done.stdout)
            self.assertIn("VULKAN_SDK points to an unusable", done.stderr)
            # An installed SDK wins over the prefix.
            installed = VulkanSdkDiscoveryTests().make_sdk(installs, "1.9.0.0")
            done = self._resolve("", str(installs), f" -Ucrt64Prefix '{prefix}'")
            self.assertEqual(done.returncode, 0, done.stderr)
            self.assertEqual(Path(done.stdout.strip()).resolve(), installed.resolve())

    @unittest.skipUnless(os.name == "nt", "the MSYS2 UCRT64 prefixes exist only on Windows")
    def test_manager_default_ucrt64_prefixes_match_the_python_discovery(self) -> None:
        shell = shutil.which("pwsh")
        if shell is None:
            self.skipTest("PowerShell 7.6+ (pwsh) is required")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            on_path = VulkanSdkDiscoveryTests.make_ucrt64(root / "path-install")
            from_msys_path = VulkanSdkDiscoveryTests.make_ucrt64(root / "msys-path-install")
            overrides = {
                "PATH": os.pathsep.join([str(root / "ucrt64"), f"{on_path / 'bin'}{os.sep}",
                                         str(root / "tools" / "bin")]),
                "MSYS_PATH": str(from_msys_path),
            }
            with mock.patch.dict(os.environ, overrides):
                expected = [str(prefix) for prefix in default_ucrt64_prefixes()]
                listed = subprocess.run(
                    [shell, "-NoProfile", "-NonInteractive", "-Command",
                     f". '{self.PS1}'; Get-DefaultUcrt64Prefix"],
                    capture_output=True, text=True, timeout=120, env=dict(os.environ),
                )
            self.assertEqual(listed.returncode, 0, listed.stderr)
            self.assertEqual(listed.stdout.split(), expected)
            self.assertEqual(expected[:2], [str(on_path), str(from_msys_path)])
            # With nothing installed, the manager resolves the prefix PATH names.
            installs = root / "VulkanSDK"
            installs.mkdir()
            done = self._resolve("", str(installs), overrides=overrides)
            self.assertEqual(done.returncode, 0, done.stderr)
            self.assertEqual(Path(done.stdout.strip()).resolve(), on_path.resolve())

    def test_manager_scan_orders_versions_like_the_python_discovery(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name in ("1.4.363.1", "1.4.363.1.2", "1.10.0", "1.9.9"):
                (root / name / "Include" / "vulkan").mkdir(parents=True)
                (root / name / "Include" / "vulkan" / "vulkan.h").write_text("// fixture\n", encoding="ascii")
                (root / name / "Lib").mkdir()
                (root / name / "Lib" / "vulkan-1.lib").write_bytes(b"synthetic import library")
            expected = discover_vulkan_sdk(environment="", install_root=root)
            self.assertEqual(expected.name, "1.10.0")
            done = self._resolve("", str(root))
            self.assertEqual(done.returncode, 0, done.stderr)
            self.assertEqual(Path(done.stdout.strip()).resolve(), expected.resolve())
            # A name with more than four parts is a version on both sides.
            (root / "1.10.0" / "Lib" / "vulkan-1.lib").unlink()
            (root / "1.9.9" / "Lib" / "vulkan-1.lib").unlink()
            expected = discover_vulkan_sdk(environment="", install_root=root)
            self.assertEqual(expected.name, "1.4.363.1.2")
            done = self._resolve("", str(root))
            self.assertEqual(done.returncode, 0, done.stderr)
            self.assertEqual(Path(done.stdout.strip()).resolve(), expected.resolve())


class VulkanSdkMakefileWiringTests(unittest.TestCase):
    """The player target must consume the shared VULKAN_SDK resolution, not a
    machine-pinned install path (TD-33).

    Discovery order is explicit override, then VULKAN_SDK, then the newest
    usable install under C:\\VulkanSDK. The Makefile resolves once into
    VULKAN_SDK and every consumer -- CFLAGS, LDFLAGS, and the player's
    PLAYER_VULKAN_INC/LIB -- must derive from that one variable. When nothing
    usable resolved, the player target must fail with a message naming
    VULKAN_SDK rather than a hardcoded fallback or a confusing compiler error.
    """

    @staticmethod
    def make_sdk(root: Path, name: str) -> Path:
        sdk = root / name
        (sdk / "Include" / "vulkan").mkdir(parents=True)
        (sdk / "Include" / "vulkan" / "vulkan.h").write_text("x", encoding="ascii")
        (sdk / "Lib").mkdir()
        (sdk / "Lib" / "vulkan-1.lib").write_bytes(b"x")
        return sdk

    def test_player_has_no_machine_pinned_sdk_path(self) -> None:
        """No *compiler flag* may name a machine's SDK install.

        The fail-closed error hint is allowed to mention the default
        discovery root C:/VulkanSDK in prose; what is forbidden is a
        PLAYER_VULKAN_INC/LIB (or CFLAGS/LDFLAGS) value that points the
        compiler at a pinned version directory.
        """
        makefile = read_makefile(Path(__file__).resolve().parents[1])
        # Every non-comment line, not only continuation lines that start with a
        # flag: an assignment such as `CFLAGS += -IC:/VulkanSDK/1.3.296.0/Include`
        # or a pinned token appended to PLAYER_VULKAN_INC must fail too.
        for line in makefile.splitlines():
            text = line.strip()
            if text.startswith("#"):
                continue
            self.assertNotRegex(text, r"(?i)VulkanSDK[/\\]+(\d+\.){2,}\d+", line)

    def test_player_flags_derive_from_vulkan_sdk(self) -> None:
        # The Vulkan include/library group is platform-conditional: on Windows
        # it is spelled out as -I$(VULKAN_SDK)/Include, on Linux it is the
        # VULKAN_INC_FLAGS group (empty by default, -I$(VULKAN_SDK)/include
        # only when the caller names an explicit VULKAN_SDK). The invariant
        # under test is that the group derives from the shared VULKAN_SDK
        # resolution rather than a machine-pinned version directory, so the
        # assertion accepts both forms and rejects a literal version path.
        makefile = read_makefile(Path(__file__).resolve().parents[1])
        lines = makefile.splitlines()
        for line in lines:
            if re.match(r"\s*PLAYER_VULKAN_(INC|LIB)\s+:?=", line):
                value = line.split("=", 1)[1].strip()
                self.assertTrue(
                    value == ""
                    or "$(VULKAN_SDK)" in line
                    or "$(VULKAN_INC_FLAGS)" in line
                    or "$(VULKAN_LIB_FLAGS)" in line
                    or "VULKAN_ERROR_HINT" in line,
                    line,
                )
        includes = next(
            line for line in lines if line.startswith("PLAYER_INCLUDES :=")
        )
        self.assertIn("$(PLAYER_VULKAN_INC)", includes)

    def test_explicit_vulkan_sdk_override_reaches_the_player_compile_flags(self) -> None:
        # Deliberately a dry run (`make -n`). What is under test is that an explicit
        # VULKAN_SDK reaches the player's include and library flags -- not that a player
        # binary links, which additionally needs SDL3 and so fails on a bare CI runner for
        # reasons that have nothing to do with SDK resolution. Asserting on the printed
        # recipe tests the actual unit and is portable; skipping when SDL3 is absent would
        # leave this asserting nothing exactly where it matters.
        make = _find_gnu_make()
        if not make:
            self.skipTest("GNU Make is required")
        with tempfile.TemporaryDirectory(prefix="td33-vk override-") as tmp:
            sdk = self.make_sdk(Path(tmp), "9.9.9.9")
            env = dict(os.environ)
            env["VULKAN_SDK"] = str(sdk)
            msys_bin = os.environ.get("MSYS_PATH") or r"C:\msys64\ucrt64\bin"
            py_bin = str(Path(sys.executable).parent)
            env["PATH"] = os.pathsep.join(
                [py_bin, msys_bin, env.get("PATH", "")]
            )
            # A scratch BUILD_ROOT: the dry run still parses the Makefile, which writes the
            # SDL3 discovery fragment beneath BUILD_ROOT, and the player's default output
            # derives from it, so nothing lands in the checkout's build/.
            build_root = _scratch_build_root(self, "vulkan-sdk-player")
            proc = subprocess.run(
                [make, "--no-print-directory", "-n", "CC=gcc", "player",
                 f"BUILD_ROOT={build_root.as_posix()}",
                 f"PYTHON={Path(sys.executable).as_posix()}"],
                capture_output=True, text=True, env=env, check=False, cwd=str(ROOT),
            )
            blob = proc.stdout + proc.stderr
            self.assertEqual(proc.returncode, 0, blob)
            root = str(sdk).replace("\\", "/")
            # On Windows the SDK supplies both the include and the import
            # library search path. On Linux the headers live under /usr/include
            # and only the library search path is emitted, so the -I half is
            # asserted only on Windows.
            # Keep the quotes visible in the dry-run: they preserve SDK roots
            # with spaces as a single compiler argument.
            self.assertIn(f'-L"{root}/', blob)
            if os.name == "nt":
                self.assertIn(f'-I"{root}/', blob)

    def test_release_bundle_environment_names_only_the_bundled_vulkan(self) -> None:
        # #4199: a BUILD PACKAGE from the release ZIP gets VULKAN_SDK set to the bundle's
        # MSYS2 UCRT64 prefix and VK_SDK_PATH removed (package_builder_start; the native
        # test_package_builder subtest 7c checks that half). This is the other half: with
        # that environment the Makefile's Vulkan search paths name the bundle alone, even
        # where an installed SDK exists (the decoy here, and a real C:/VulkanSDK on a
        # developer PC, which discovery would otherwise pick).
        make = _find_gnu_make()
        if not make:
            self.skipTest("GNU Make is required")
        build_root = _scratch_build_root(self, "vulkan-sdk-bundle")
        bundle = build_root.parent / "prereqs" / "msys64" / "ucrt64"
        (bundle / "include" / "vulkan").mkdir(parents=True)
        (bundle / "include" / "vulkan" / "vulkan.h").write_text("x", encoding="ascii")
        (bundle / "lib").mkdir()
        (bundle / "lib" / "libvulkan-1.dll.a").write_bytes(b"x")
        decoy = self.make_sdk(build_root.parent / "InstalledVulkanSDK", "1.4.999.0")
        self.assertEqual(vulkan_sdk.vulkan_sdk_build_error(str(bundle)), "")
        env = dict(os.environ)
        env["VULKAN_SDK"] = str(bundle)
        env.pop("VK_SDK_PATH", None)
        msys_bin = os.environ.get("MSYS_PATH") or r"C:\msys64\ucrt64\bin"
        env["PATH"] = os.pathsep.join(
            [str(Path(sys.executable).parent), msys_bin, env.get("PATH", "")]
        )
        # $(info) prints the values exactly as Make holds them, quotes included, and the
        # recipe expands to nothing, so no shell (sh or cmd.exe) ever runs.
        printer = ("nk-print-vulkan-4199: ; $(info VULKAN_INC_FLAGS=$(VULKAN_INC_FLAGS))"
                   "$(info VULKAN_LIB_FLAGS=$(VULKAN_LIB_FLAGS))"
                   "$(info VULKAN_LDFLAGS=$(filter-out $(SDL3_LDFLAGS),$(LDFLAGS)))")
        proc = subprocess.run(
            [make, "--no-print-directory", "CC=gcc", f"BUILD_ROOT={build_root.as_posix()}",
             f"PYTHON={Path(sys.executable).as_posix()}", f"--eval={printer}",
             "nk-print-vulkan-4199"],
            capture_output=True, text=True, env=env, check=False, cwd=str(ROOT),
        )
        blob = proc.stdout + proc.stderr
        self.assertEqual(proc.returncode, 0, blob)
        root = bundle.as_posix()
        names = ("VULKAN_INC_FLAGS", "VULKAN_LIB_FLAGS", "VULKAN_LDFLAGS")
        values = dict(line.split("=", 1) for line in proc.stdout.splitlines()
                      if line.startswith(tuple(f"{name}=" for name in names)))
        self.assertEqual(set(values), set(names), blob)
        search_paths = re.findall(r'-[IL]"([^"]*)"', " ".join(values.values()))
        self.assertTrue(search_paths, blob)
        for path in search_paths:
            self.assertTrue(path.startswith(root + "/"), f"{path} is outside {root}: {blob}")
        self.assertNotIn("VulkanSDK", proc.stdout)
        self.assertNotIn(decoy.as_posix(), proc.stdout)

    @unittest.skipUnless(os.name == "nt", "the Vulkan SDK check runs only in the Windows build")
    def test_unusable_explicit_vulkan_sdk_stops_the_player_by_name(self) -> None:
        # An explicit VULKAN_SDK skips discovery, so a stale one must still stop the
        # player before its compile with the same named reason discovery gives,
        # rather than a missing vulkan/vulkan.h from the compiler. The check runs
        # as the player's order-only prerequisite, probed alone so nothing compiles.
        make = _find_gnu_make()
        if not make:
            self.skipTest("GNU Make is required")
        build_root = _scratch_build_root(self, "vulkan-sdk-stale")
        stale = (build_root.parent / "stale-sdk").as_posix()
        good = self.make_sdk(build_root.parent, "9.9.9.9").as_posix()
        env = dict(os.environ)
        env.pop("VULKAN_SDK", None)
        results = {}
        for label, value in (("stale", stale), ("good", good)):
            results[label] = subprocess.run(
                [make, "--no-print-directory", "player-vulkan-check", f"VULKAN_SDK={value}",
                 f"PYTHON={Path(sys.executable).as_posix()}", f"BUILD_ROOT={build_root.as_posix()}"],
                capture_output=True, text=True, env=env, check=False, cwd=str(ROOT),
            )
        stale_blob = results["stale"].stdout + results["stale"].stderr
        self.assertNotEqual(results["stale"].returncode, 0, stale_blob)
        self.assertIn(f"VULKAN_SDK points to an unusable Vulkan SDK: {stale}", stale_blob)
        self.assertEqual(results["good"].returncode, 0,
                         results["good"].stdout + results["good"].stderr)


if __name__ == "__main__":
    unittest.main()
