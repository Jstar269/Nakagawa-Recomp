# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Unit tests for package third-party notice generation, licensing gates, and relink materials."""

from __future__ import annotations

import hashlib
import importlib.util
import io
import json
from io import StringIO
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import package_notices
from title_codegen_plan import PackageRouteError
from makefile_text import read_makefile  # noqa: E402


class TestPackageNotices(unittest.TestCase):
    def setUp(self) -> None:
        self.tmpdir = tempfile.TemporaryDirectory()
        self.pkg_dir = Path(self.tmpdir.name)
        # Hermetic: the host's own toolchain never feeds these synthetic packages.
        self.no_toolchain = self.pkg_dir / "missing-toolchain"

    def tearDown(self) -> None:
        self.tmpdir.cleanup()

    def test_failed_import_copy_leaves_no_partial_dll(self) -> None:
        name = "libgcc_s_seh-1.dll"
        (self.pkg_dir / "player.exe").write_bytes(synthetic_pe(name))
        toolchain = self.pkg_dir / "toolchain"
        (toolchain / "bin").mkdir(parents=True)
        (toolchain / "bin" / name).write_bytes(synthetic_pe())

        def interrupt(source, destination):
            Path(destination).write_bytes(b"MZ")
            raise OSError("interrupted import")

        with mock.patch.object(shutil, "copyfile", interrupt), self.assertRaisesRegex(OSError, "interrupted import"):
            package_notices.generate_package_notices(self.pkg_dir, toolchain_root=toolchain)
        self.assertFalse((self.pkg_dir / name).exists())
        self.assertEqual(list(self.pkg_dir.glob("*.tmp")), [])

    def test_packaging_fails_when_bundled_binary_lacks_license_record(self) -> None:
        """Gate: packaging fails with named error when any bundled binary lacks a license record."""
        # Create a synthetic package with a dummy unlicensed DLL
        (self.pkg_dir / "unlicensed_component.dll").write_bytes(b"MZ\0\0dummy")

        with self.assertRaises(PackageRouteError) as ctx:
            package_notices.generate_package_notices(
                self.pkg_dir, repo_root=ROOT, toolchain_root=self.no_toolchain
            )

        self.assertEqual(ctx.exception.code, "PACKAGE_LICENSE_RECORD_MISSING")
        self.assertIn("unlicensed_component.dll", str(ctx.exception))
        self.assertIn("lacks a license record", str(ctx.exception))

    def test_packaging_fails_when_bundled_unlicensed_dll_alongside_licensed_binary(self) -> None:
        """Gate: even if valid binaries exist, an extra unlicensed binary fails closed."""
        (self.pkg_dir / "game.exe").write_bytes(b"MZ\0\0dummy-exe")
        (self.pkg_dir / "SDL3.dll").write_bytes(b"MZ\0\0dummy-sdl3")
        (self.pkg_dir / "rogue.dll").write_bytes(b"MZ\0\0dummy-rogue")

        with self.assertRaises(PackageRouteError) as ctx:
            package_notices.generate_package_notices(
                self.pkg_dir, repo_root=ROOT, toolchain_root=self.no_toolchain
            )

        self.assertEqual(ctx.exception.code, "PACKAGE_LICENSE_RECORD_MISSING")
        self.assertIn("rogue.dll", str(ctx.exception))

    def test_packaging_fails_when_lgpl_text_missing(self) -> None:
        """Gate: fails with LICENSE_TEXT_MISSING when ATRAC3+ LGPL text is missing."""
        (self.pkg_dir / "game.exe").write_bytes(b"MZ\0\0dummy-exe")
        with tempfile.TemporaryDirectory() as empty_repo:
            fake_repo = Path(empty_repo)
            (fake_repo / "LICENSE").write_text("Project GPL", encoding="utf-8")
            (fake_repo / "src" / "rt" / "atrac3p").mkdir(parents=True)
            # Deliberately do not create LICENSE.LGPLv2.1.txt

            with self.assertRaises(PackageRouteError) as ctx:
                package_notices.generate_package_notices(
                    self.pkg_dir, repo_root=fake_repo, toolchain_root=self.no_toolchain
                )

            self.assertEqual(ctx.exception.code, "PACKAGE_LICENSE_TEXT_MISSING")
            self.assertIn("LICENSE_TEXT_MISSING", str(ctx.exception))
            self.assertIn("FFmpeg ATRAC3+", str(ctx.exception))

    def test_packaging_fails_when_one_required_linked_license_text_is_missing(self) -> None:
        """A missing additional notice fails even when another FFmpeg text is present."""
        inventory = package_notices.load_component_inventory()
        ffmpeg = next(
            component for component in inventory["native"]["linked_components"]
            if component["id"] == "ffmpeg-atrac3p"
        )
        required_notice = "third_party/licenses/FFMPEG_MIPS_FFT.txt"
        self.assertIn(required_notice, [entry["file"] for entry in ffmpeg["license_texts"]])

        with tempfile.TemporaryDirectory() as fake_repo_dir:
            fake_repo = Path(fake_repo_dir)
            (fake_repo / "LICENSE").write_text("Project GPL text", encoding="utf-8")
            for entry in ffmpeg["license_texts"]:
                if entry["file"] == required_notice:
                    continue
                source = ROOT / entry["file"]
                target = fake_repo / entry["file"]
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(source.read_bytes())

            (self.pkg_dir / "game.exe").write_bytes(
                b"MZ" + bytes((0, 0)) + b"dummy-exe"
            )
            with self.assertRaises(PackageRouteError) as ctx:
                package_notices.generate_package_notices(
                    self.pkg_dir, repo_root=fake_repo, toolchain_root=self.no_toolchain
                )

        self.assertEqual(ctx.exception.code, "PACKAGE_LICENSE_TEXT_MISSING")
        self.assertIn(required_notice, str(ctx.exception))
        self.assertIn("FFmpeg ATRAC3+ subset", str(ctx.exception))

    def test_malformed_copyright_notices_fail_closed(self) -> None:
        """A copyright_notices value that is not a list of strings is a named failure, not garbled notices."""
        (self.pkg_dir / "mygame.exe").write_bytes(b"MZ\0\0exe")
        real = package_notices.load_component_inventory()
        for bad in ("Copyright (c) PPSSPP Project", {"line": "x"}, ["ok", 3]):
            inventory = json.loads(json.dumps(real))
            linked = next(c for c in inventory["native"]["linked_components"] if c.get("copyright_notices"))
            linked["copyright_notices"] = bad
            with self.subTest(bad=bad), \
                    mock.patch.object(package_notices, "load_component_inventory", return_value=inventory):
                with self.assertRaises(PackageRouteError) as ctx:
                    package_notices.generate_package_notices(
                        self.pkg_dir, repo_root=ROOT, toolchain_root=self.no_toolchain
                    )
                self.assertIn("LICENSE_RECORD_MALFORMED", str(ctx.exception))

    def test_project_notice_and_credits_are_staged_into_the_package(self) -> None:
        """NOTICE.md and CREDITS.md travel with every package, next to the generated notice bundle."""
        (self.pkg_dir / "mygame.exe").write_bytes(b"MZ\0\0exe")
        package_notices.generate_package_notices(
            self.pkg_dir, repo_root=ROOT, toolchain_root=self.no_toolchain
        )
        self.assertEqual(package_notices.PROJECT_NOTICE_FILES, ("NOTICE.md", "CREDITS.md"))
        for name in package_notices.PROJECT_NOTICE_FILES:
            with self.subTest(name=name):
                staged = (self.pkg_dir / name).read_bytes()
                self.assertEqual(staged, (ROOT / name).read_bytes().replace(b"\r\n", b"\n"))

    def test_package_without_the_project_notice_pages_fails_closed(self) -> None:
        """A source tree lacking NOTICE.md or CREDITS.md cannot produce a package."""
        (self.pkg_dir / "mygame.exe").write_bytes(b"MZ\0\0exe")
        with tempfile.TemporaryDirectory() as temp:
            fake_repo = Path(temp)
            for tree in ("third_party", "src/rt/xr", "src/rt/atrac3p", "src/rt/minimp3", "src/rt/h264_ffmpeg_sub"):
                shutil.copytree(ROOT / tree, fake_repo / tree)
            shutil.copytree(ROOT / "assets/fonts/ui", fake_repo / "assets/fonts/ui", ignore=shutil.ignore_patterns("*.ttf"))
            shutil.copy2(ROOT / "assets" / "third_party_components.json", fake_repo / "assets" / "third_party_components.json")
            shutil.copy2(ROOT / "LICENSE", fake_repo / "LICENSE")
            shutil.copy2(ROOT / "Makefile", fake_repo / "Makefile")
            with self.assertRaises(PackageRouteError) as ctx:
                package_notices.generate_package_notices(
                    self.pkg_dir, repo_root=fake_repo, toolchain_root=self.no_toolchain
                )
        self.assertEqual(ctx.exception.code, "PACKAGE_LICENSE_TEXT_MISSING")
        self.assertIn("NOTICE.md", str(ctx.exception))

    def test_freetype_credit_reaches_the_notices(self) -> None:
        """The FTL's binary-distribution credit is stated in THIRD_PARTY_NOTICES.txt, not only implied."""
        (self.pkg_dir / "mygame.exe").write_bytes(b"MZ\0\0exe")
        (self.pkg_dir / "libfreetype-6.dll").write_bytes(b"MZ\0\0freetype")

        result = package_notices.generate_package_notices(
            self.pkg_dir, repo_root=ROOT, toolchain_root=self.no_toolchain
        )

        freetype = next(c for c in result["components"] if c.get("binary") == "libfreetype-6.dll")
        self.assertIn(
            "This software is based in part on the work of the FreeType Team.",
            freetype.get("copyright_notices", []),
        )
        combined = (self.pkg_dir / "THIRD_PARTY_NOTICES.txt").read_text(encoding="utf-8")
        section = combined.split("Component: FreeType", 1)[1].split("The FreeType Project LICENSE", 1)[0]
        self.assertIn("based in part on the work of the FreeType Team", section)
        self.assertIn("The FreeType Project (https://freetype.org)", section)

    def test_malformed_bundled_copyright_notices_fail_closed(self) -> None:
        """A bundled DLL record's copyright_notices must also be a list of strings."""
        (self.pkg_dir / "libfreetype-6.dll").write_bytes(b"MZ\0\0freetype")
        real = package_notices.load_component_inventory()
        for bad in ("Portions copyright The FreeType Project", ["ok", 3]):
            inventory = json.loads(json.dumps(real))
            inventory["native"]["dlls"]["libfreetype-6.dll"]["copyright_notices"] = bad
            record = inventory["native"]["dlls"]["libfreetype-6.dll"]
            with self.subTest(bad=bad), \
                    mock.patch.object(package_notices, "load_component_inventory", return_value=inventory), \
                    mock.patch.dict(package_notices.KNOWN_RUNTIME_DLLS, {"libfreetype-6.dll": record}):
                with self.assertRaises(PackageRouteError) as ctx:
                    package_notices.generate_package_notices(
                        self.pkg_dir, repo_root=ROOT, toolchain_root=self.no_toolchain
                    )
                self.assertIn("LICENSE_RECORD_MALFORMED", str(ctx.exception))
                self.assertIn("libfreetype-6.dll", str(ctx.exception))

    def test_notices_bundle_generation_with_in_tree_license_texts(self) -> None:
        """Bundle generation reads the checked-in texts, not a host toolchain."""
        # Synthetic package contents
        (self.pkg_dir / "mygame.exe").write_bytes(b"MZ\0\0exe")
        (self.pkg_dir / "SDL3.dll").write_bytes(b"MZ\0\0sdl")
        (self.pkg_dir / "libwinpthread-1.dll").write_bytes(b"MZ\0\0pthread")

        result = package_notices.generate_package_notices(
            self.pkg_dir, repo_root=ROOT, toolchain_root=self.no_toolchain
        )

        self.assertEqual(result["schema_version"], 1)
        self.assertEqual(result["bundle_type"], "native_package_third_party_notices")
        comp_names = [c["name"] for c in result["components"]]
        self.assertIn("FFmpeg ATRAC3+ subset", comp_names)
        self.assertIn("SDL3", comp_names)
        self.assertIn("winpthreads", comp_names)

        # Check files created on disk
        notices_dir = self.pkg_dir / "THIRD_PARTY_NOTICES"
        self.assertTrue(notices_dir.is_dir())
        self.assertTrue((notices_dir / "index.json").is_file())
        self.assertTrue((notices_dir / "SDL3.txt").is_file())
        self.assertTrue((notices_dir / "FFmpeg-ATRAC3P.txt").is_file())
        self.assertTrue((notices_dir / "winpthreads.txt").is_file())
        self.assertTrue((notices_dir / "RELINK.md").is_file())

        self.assertTrue((self.pkg_dir / "RELINK.md").is_file())
        # Every package names the exact source it was built from.
        self.assertTrue((self.pkg_dir / "SOURCE.txt").is_file())
        self.assertTrue((notices_dir / "SOURCE.txt").is_file())
        self.assertEqual(result["source"]["repository"], package_notices.PROJECT_REPOSITORY_URL)
        self.assertTrue((self.pkg_dir / "THIRD_PARTY_NOTICES.txt").is_file())

        # The in-tree text is authoritative, so the emitted source_path is the
        # repository-relative third_party/licenses/ path and never a host path.
        index_json = json.loads((notices_dir / "index.json").read_text(encoding="utf-8"))
        for comp in index_json["components"]:
            self.assertNotIn(":", comp["source_path"])  # No drive letters / absolute paths
            self.assertNotIn("\\", comp["source_path"])  # POSIX forward slashes
            self.assertTrue((notices_dir / comp["license_file"]).is_file())

        ffmpeg = next(
            c for c in index_json["components"]
            if c["name"] == "FFmpeg ATRAC3+ subset"
        )
        mips_notice_name = "FFmpeg-ATRAC3P-FFMPEG_MIPS_FFT.txt"
        self.assertEqual(ffmpeg["spdx_id"], "LGPL-2.1-or-later")
        self.assertEqual(ffmpeg["additional_license_files"], [mips_notice_name])
        mips_notice = notices_dir / mips_notice_name
        self.assertEqual(
            mips_notice.read_text(encoding="utf-8").strip(),
            (ROOT / "third_party" / "licenses" / "FFMPEG_MIPS_FFT.txt")
            .read_text(encoding="utf-8").strip(),
        )

        sdl = next(c for c in index_json["components"] if c.get("binary") == "SDL3.dll")
        self.assertEqual(sdl["source_path"], "third_party/licenses/sdl3/LICENSE.txt")
        self.assertEqual(
            (notices_dir / "SDL3.txt").read_text(encoding="utf-8").strip(),
            (ROOT / "third_party" / "licenses" / "sdl3" / "LICENSE.txt").read_text(encoding="utf-8").strip(),
        )

        # Check RELINK.md content
        relink_text = (self.pkg_dir / "RELINK.md").read_text(encoding="utf-8")
        self.assertIn("FFmpeg ATRAC3+", relink_text)
        self.assertIn("LGPL-2.1", relink_text)
        self.assertIn("runtime-objects", relink_text)
        self.assertNotRegex(relink_text, r"(?i)\b[a-z]:[\\/]")
        self.assertNotIn("atrac3p-objects", relink_text)
        self.assertIn("compile", relink_text)
        self.assertIn("atrac3p_bridge.o", relink_text)
        self.assertIn("atrac3p_libavcodec/atrac3plus.o", relink_text)

        # Check THIRD_PARTY_NOTICES.txt contains the verbatim license texts
        combined_text = (self.pkg_dir / "THIRD_PARTY_NOTICES.txt").read_text(encoding="utf-8")
        self.assertIn("Sam Lantinga", combined_text)
        self.assertIn("GNU LESSER GENERAL PUBLIC LICENSE", combined_text)
        self.assertIn("MIPS Technologies, Inc.", combined_text)
        self.assertIn("mingw-w64 project", combined_text)
        # The PPSSPP lineage records (N10) are named, with their copyright lines.
        self.assertIn("Component: sal063 / PPSSPP lineage runtime code", combined_text)
        self.assertIn("Component: PPSSPP VFPU lookup tables", combined_text)
        self.assertIn("Copyright: Copyright (c) 2012- PPSSPP Project and contributors", combined_text)
        self.assertIn("GNU GENERAL PUBLIC LICENSE", combined_text)
        self.assertIn("Credits and Third-Party Attribution", combined_text)

    def test_repository_only_components_never_enter_the_notice_bundle(self) -> None:
        """A component recorded as repository-only (test data such as the SPDX 2.3 schema) is never shipped."""
        inventory = json.loads((ROOT / "assets" / "third_party_components.json").read_text(encoding="utf-8"))
        repository_only = inventory["native"].get("repository_components", [])
        self.assertIn("spdx-2.3-json-schema", [record["id"] for record in repository_only])
        (self.pkg_dir / "mygame.exe").write_bytes(b"MZ\0\0exe")
        result = package_notices.generate_package_notices(
            self.pkg_dir, repo_root=ROOT, toolchain_root=self.no_toolchain
        )
        names = {component["name"] for component in result["components"]}
        bundle = "\n".join(
            path.read_text(encoding="utf-8", errors="replace")
            for path in (self.pkg_dir / "THIRD_PARTY_NOTICES").rglob("*") if path.is_file()
        )
        for record in repository_only:
            with self.subTest(component=record["id"]):
                self.assertEqual(record["disposition"], "repository_test_data")
                self.assertNotIn(record["name"], names)
                self.assertNotIn(record["name"], bundle)

    def test_source_notice_offers_corresponding_sources_for_staged_lgpl_dlls(self) -> None:
        records = package_notices.load_component_inventory()["native"]["dlls"]
        versions = {
            "glib2": "2.90.1-1",
            "gettext-runtime": "1.0-1",
            "libiconv": "1.19-1",
            "libgcc": "16.2.0-6",
            "libstdc++": "16.2.0-6",
        }
        msys_root = self.pkg_dir / "synthetic-msys64"
        toolchain_root = msys_root / "ucrt64"
        local_db = msys_root / "var" / "lib" / "pacman" / "local"
        for package, version in versions.items():
            entry = local_db / f"mingw-w64-ucrt-x86_64-{package}-{version}"
            entry.mkdir(parents=True)
            (entry / "desc").write_text(
                f"%NAME%\nmingw-w64-ucrt-x86_64-{package}\n\n%VERSION%\n{version}\n",
                encoding="utf-8",
            )
        for dll_name, record in records.items():
            if record.get("pacman_package") not in versions:
                continue
            (self.pkg_dir / dll_name).write_bytes(b"synthetic staged DLL")
            for license_entry in record["license_texts"]:
                source = ROOT / license_entry["file"]
                target = toolchain_root / license_entry["toolchain_license_rel"]
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(source.read_bytes())

        package_notices.generate_package_notices(
            self.pkg_dir, repo_root=ROOT, toolchain_root=toolchain_root
        )
        source_notice = (self.pkg_dir / "SOURCE.txt").read_text(encoding="utf-8")
        package_notice = (self.pkg_dir / "THIRD_PARTY_NOTICES.txt").read_text(encoding="utf-8")
        for _dll_name, record in records.items():
            package = record.get("pacman_package")
            if package not in versions:
                continue
            version = versions[package]
            self.assertIn(record["name"], source_notice)
            self.assertIn(f"MSYS2 package: {package} {version}", source_notice)
            self.assertIn(record["upstream_origin"], source_notice)
            self.assertIn(f"MSYS2 package: {package} {version}", package_notice)
            self.assertIn(record["upstream_origin"], package_notice)
        self.assertIn("written request", source_notice.lower())
        self.assertIn(
            "https://github.com/Jstar269/Nakagawa-Recomp/discussions/categories/help",
            source_notice,
        )

    def test_h264_notice_and_relink_section_follow_the_build_feature(self) -> None:
        for enabled in (False, True):
            with self.subTest(h264_enabled=enabled), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                repo_root = root / "repo"
                package_dir = root / "package"
                repo_root.mkdir()
                package_dir.mkdir()
                (repo_root / "Makefile").write_text(
                    "H264_SUB_SRCS := src/rt/h264_ffmpeg_sub/libavcodec/h264dec.c \\\n "
                    "\tsrc/rt/h264_ffmpeg_sub/libavutil/utils.c\n",
                    encoding="utf-8",
                )
                if enabled:
                    objects = repo_root / "build" / "synthetic"
                    objects.mkdir(parents=True)
                    (objects / "h264sub_fixture.o").write_bytes(b"synthetic object")
                h264_license = "third_party/licenses/ffmpeg-h264.txt"
                project_license = "LICENSE"
                (repo_root / h264_license).parent.mkdir(parents=True)
                (repo_root / h264_license).write_text("synthetic LGPL text", encoding="utf-8")
                (repo_root / project_license).write_text("synthetic GPL text", encoding="utf-8")
                (repo_root / "NOTICE.md").write_text("synthetic notice", encoding="utf-8")
                (repo_root / "CREDITS.md").write_text("synthetic credits", encoding="utf-8")
                inventory = {
                    "native": {
                        "dlls": {},
                        "system_dll_patterns": [],
                        "project_output": {
                            "name": "Nakagawa Recomp",
                            "spdx_id": "GPL-3.0-or-later",
                            "disposition": "project_output",
                            "license_texts": [{"file": project_license}],
                        },
                        "linked_components": [{
                            "id": "ffmpeg-h264",
                            "name": "FFmpeg H.264 decoder subset",
                            "spdx_id": "LGPL-2.1-or-later",
                            "upstream_origin": "https://github.com/FFmpeg/FFmpeg",
                            "upstream_revision": "n4.4 / synthetic revision",
                            "disposition": "statically_linked_subset",
                            "notice_file": "FFmpeg-H264.txt",
                            "object_globs": ["build/*/h264sub_*.o"],
                            "relink_doc": "RELINK.md",
                            "license_texts": [{"file": h264_license}],
                        }],
                    }
                }
                (package_dir / "synthetic.exe").write_bytes(b"synthetic executable")
                with mock.patch.object(
                    package_notices, "load_component_inventory", return_value=inventory
                ), mock.patch.dict(
                    package_notices.os.environ, {"H264_FFMPEG": "1" if enabled else "0"}
                ):
                    result = package_notices.generate_package_notices(
                        package_dir, repo_root=repo_root, toolchain_root=root / "missing-toolchain"
                    )

                names = [component["name"] for component in result["components"]]
                relink = (package_dir / "RELINK.md").read_text(encoding="utf-8")
                if enabled:
                    self.assertIn("FFmpeg H.264 decoder subset", names)
                    self.assertIn("src/rt/h264_ffmpeg_sub/libavcodec/h264dec.c", relink)
                    self.assertIn("build/*/h264sub_*.o", relink)
                    self.assertIn("FFmpeg H.264 decoder subset", (package_dir / "SOURCE.txt")
                                  .read_text(encoding="utf-8"))
                else:
                    self.assertNotIn("FFmpeg H.264 decoder subset", names)
                    self.assertNotIn("H.264", relink)

    def test_known_runtime_dlls_uses_the_selected_repository_inventory(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            repo_root = Path(temp)
            inventory_path = repo_root / package_notices.COMPONENTS_IDENTITY
            inventory_path.parent.mkdir(parents=True)
            inventory_path.write_text(json.dumps({
                "native": {"dlls": {"fixture.dll": {"name": "Fixture"}}}
            }), encoding="utf-8")

            known = package_notices.known_runtime_dlls(repo_root)

        self.assertIn("fixture.dll", known)

    def test_component_inventory_is_cached_by_resolved_path(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "components.json"
            path.write_text(json.dumps({
                "native": {"dlls": {"fixture.dll": {"name": "Fixture"}}}
            }), encoding="utf-8")

            first = package_notices.load_component_inventory(path)
            second = package_notices.load_component_inventory(path)

        self.assertIs(first, second)

    def test_module_import_defers_component_inventory_loading(self) -> None:
        spec = importlib.util.spec_from_file_location(
            "package_notices_import_probe", ROOT / "tools" / "package_notices.py"
        )
        self.assertIsNotNone(spec)
        assert spec is not None and spec.loader is not None
        module = importlib.util.module_from_spec(spec)
        with mock.patch.object(
            package_notices.json,
            "loads",
            side_effect=AssertionError("inventory parsing is lazy"),
        ):
            spec.loader.exec_module(module)

        self.assertNotIn("KNOWN_RUNTIME_DLLS", module.__dict__)
        self.assertNotIn("SYSTEM_DLL_PATTERNS", module.__dict__)

    def test_cli_reports_package_route_error_without_traceback(self) -> None:
        package_dir = self.pkg_dir / "package"
        package_dir.mkdir()
        stderr = StringIO()
        with mock.patch.object(
            package_notices,
            "generate_package_notices",
            side_effect=PackageRouteError("PACKAGE_LICENSE_TEXT_MISSING", "synthetic missing license"),
        ), mock.patch("sys.stderr", new=stderr):
            result = package_notices.main([str(package_dir)])

        self.assertEqual(result, 2)
        self.assertEqual(stderr.getvalue().strip(),
                         "PACKAGE_LICENSE_TEXT_MISSING: synthetic missing license")

    def test_toolchain_licenses_are_the_fallback_when_in_tree_text_is_absent(self) -> None:
        """A host whose toolchain is newer than the checked-in text still resolves one."""
        inventory = package_notices.load_component_inventory()
        sdl_record = inventory["native"]["dlls"]["sdl3.dll"]
        with tempfile.TemporaryDirectory() as fake_repo_dir:
            fake_repo = Path(fake_repo_dir)
            for record in [inventory["native"]["project_output"],
                           *inventory["native"].get("linked_components", [])]:
                for license_entry in record["license_texts"]:
                    target = fake_repo / license_entry["file"]
                    target.parent.mkdir(parents=True, exist_ok=True)
                    target.write_text("verbatim text for " + record["name"], encoding="utf-8")
            for license_entry in sdl_record["license_texts"]:
                (fake_repo / license_entry["file"]).parent.mkdir(parents=True, exist_ok=True)
            for project_notice in package_notices.PROJECT_NOTICE_FILES:
                (fake_repo / project_notice).write_text("synthetic " + project_notice, encoding="utf-8")

            with tempfile.TemporaryDirectory() as tc_dir:
                toolchain_root = Path(tc_dir)
                for license_entry in sdl_record["license_texts"]:
                    if "toolchain_license_rel" not in license_entry:
                        # Taken from upstream (yuv2rgb, hidapi): the MSYS2 package never installs
                        # it, so it can only come from the source tree.
                        (fake_repo / license_entry["file"]).write_bytes((ROOT / license_entry["file"]).read_bytes())
                        continue
                    target = toolchain_root / license_entry["toolchain_license_rel"]
                    target.parent.mkdir(parents=True, exist_ok=True)
                    target.write_bytes((ROOT / license_entry["file"]).read_bytes())

                (self.pkg_dir / "SDL3.dll").write_bytes(b"MZ\0\0sdl")
                result = package_notices.generate_package_notices(
                    self.pkg_dir, repo_root=fake_repo, toolchain_root=toolchain_root
                )
            sdl = next(c for c in result["components"] if c.get("binary") == "SDL3.dll")
            # A toolchain-only source must still resolve, and the recorded source
            # path must not leak a host absolute path into the shipped notice.
            self.assertNotIn(":", sdl["source_path"])
            self.assertNotIn("\\", sdl["source_path"])
            combined = (self.pkg_dir / "THIRD_PARTY_NOTICES.txt").read_text(encoding="utf-8")
            self.assertIn(
                (ROOT / sdl_record["license_texts"][0]["file"])
                .read_text(encoding="utf-8").strip(),
                combined,
            )

    def test_toolchain_license_drift_is_named_when_in_tree_text_exists(self) -> None:
        record = package_notices.load_component_inventory()["native"]["dlls"]["sdl3.dll"]
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            repo_root = root / "repo"
            toolchain_root = root / "ucrt64"
            in_tree = repo_root / record["license_texts"][0]["file"]
            in_tree.parent.mkdir(parents=True)
            in_tree.write_bytes((ROOT / record["license_texts"][0]["file"]).read_bytes())
            toolchain_copy = toolchain_root / record["license_texts"][0]["toolchain_license_rel"]
            toolchain_copy.parent.mkdir(parents=True)
            toolchain_copy.write_text("synthetic changed toolchain license", encoding="utf-8")

            with self.assertRaises(PackageRouteError) as ctx:
                package_notices.component_license_sources(record, toolchain_root, repo_root)

        self.assertEqual(ctx.exception.code, "PACKAGE_LICENSE_TEXT_MISSING")
        self.assertIn("LICENSE_TEXT_DRIFT", str(ctx.exception))

    def _run_notices(self, toolchain_root: Path, *, local_build: bool) -> tuple[int, str, str]:
        """The command tools/copy_build_assets.ps1 runs, with or without what the Make targets set."""
        stdout, stderr = StringIO(), StringIO()
        with mock.patch.dict(os.environ), \
                mock.patch.object(package_notices, "resolve_toolchain_root", return_value=toolchain_root), \
                mock.patch.object(package_notices, "get_binary_imports", return_value=[]), \
                mock.patch.object(sys, "stdout", stdout), mock.patch.object(sys, "stderr", stderr):
            os.environ.pop(package_notices.LOCAL_BUILD_ENV, None)
            if local_build:
                os.environ[package_notices.LOCAL_BUILD_ENV] = "1"
            status = package_notices.main([str(self.pkg_dir)])
        return status, stdout.getvalue(), stderr.getvalue()

    def test_a_local_build_carries_the_licence_text_of_its_own_sdl3(self) -> None:
        """#5710: SDL3's licence names the year. A build with an MSYS2 from another year finishes
        and carries that text; the release staging still refuses it."""
        text = package_notices.load_component_inventory()["native"]["dlls"]["sdl3.dll"]["license_texts"][0]
        recorded = (ROOT / text["file"]).read_text(encoding="utf-8")
        older = re.sub(r"1997-\d{4}", "1997-2025", recorded)
        self.assertNotEqual(older, recorded)
        (self.pkg_dir / "SDL3.dll").write_bytes(b"MZ\0\0sdl")
        with tempfile.TemporaryDirectory() as tmp:
            toolchain_root = Path(tmp) / "ucrt64"
            installed = toolchain_root / text["toolchain_license_rel"]
            installed.parent.mkdir(parents=True)
            installed.write_text(older, encoding="utf-8", newline="\n")

            status, _stdout, stderr = self._run_notices(toolchain_root, local_build=False)
            self.assertEqual(status, 2)
            self.assertIn("LICENSE_TEXT_DRIFT", stderr)
            self.assertFalse((self.pkg_dir / "THIRD_PARTY_NOTICES").exists())

            status, stdout, stderr = self._run_notices(toolchain_root, local_build=True)
            self.assertEqual((status, stderr), (0, ""))
            self.assertIn("LICENSE_TEXT_LOCAL: SDL3", stdout)
            notices = self.pkg_dir / "THIRD_PARTY_NOTICES"
            self.assertEqual((notices / "SDL3.txt").read_text(encoding="utf-8").strip(), older.strip())
            self.assertIn("1997-2025", (self.pkg_dir / "THIRD_PARTY_NOTICES.txt").read_text(encoding="utf-8"))
            # The texts only the source tree has stay beside it.
            self.assertTrue((notices / "SDL3-hidapi-LICENSE.txt").is_file())

            # An empty file is no licence text.
            installed.write_text("\n", encoding="utf-8")
            status, _stdout, stderr = self._run_notices(toolchain_root, local_build=True)
            self.assertEqual(status, 2)
            self.assertIn("LICENSE_TEXT_DRIFT", stderr)

    def test_a_local_build_takes_the_licence_of_a_library_msys2_added(self) -> None:
        """#5710: an MSYS2 update can add a library to SDL3_ttf that has no record yet. Only a
        local build, and only a file its own MSYS2 package installed, takes that package's texts."""
        with tempfile.TemporaryDirectory() as tmp:
            toolchain_root = Path(tmp) / "ucrt64"
            (toolchain_root / "bin").mkdir(parents=True)
            (toolchain_root / "bin" / "libnewshape-1.dll").write_bytes(b"MZ\0\0new")
            licences = toolchain_root / "share" / "licenses" / "newshape"
            licences.mkdir(parents=True)
            (licences / "COPYING").write_text("Newshape licence", encoding="utf-8")
            (licences / "AUTHORS").write_text("Newshape authors", encoding="utf-8")
            (licences / "lib").mkdir()
            (licences / "lib" / "AUTHORS").write_text("Newshape library authors", encoding="utf-8")
            entry = Path(tmp) / "var/lib/pacman/local/mingw-w64-ucrt-x86_64-newshape-2.1-1"
            entry.mkdir(parents=True)
            (entry / "desc").write_text(
                "%NAME%\nmingw-w64-ucrt-x86_64-newshape\n\n%VERSION%\n2.1-1\n\n"
                "%URL%\nhttp://newshape.example/\n\n%LICENSE%\nspdx:LGPL-2.1-or-later\ncustom\n",
                encoding="utf-8")
            (entry / "files").write_text(
                "%FILES%\nucrt64/\nucrt64/bin/\nucrt64/bin/libnewshape-1.dll\nucrt64/share/licenses/newshape/\n"
                "ucrt64/share/licenses/newshape/COPYING\nucrt64/share/licenses/newshape/AUTHORS\n"
                "ucrt64/share/licenses/newshape/lib/\nucrt64/share/licenses/newshape/lib/AUTHORS\n",
                encoding="utf-8")
            packaged = self.pkg_dir / "libnewshape-1.dll"
            packaged.write_bytes(b"MZ\0\0new")

            status, _stdout, stderr = self._run_notices(toolchain_root, local_build=False)
            self.assertEqual(status, 2)
            self.assertIn("lacks a license record", stderr)

            status, stdout, stderr = self._run_notices(toolchain_root, local_build=True)
            self.assertEqual((status, stderr), (0, ""))
            self.assertIn("LICENSE_RECORD_LOCAL: libnewshape-1.dll", stdout)
            index = json.loads((self.pkg_dir / "THIRD_PARTY_NOTICES" / "index.json").read_text(encoding="utf-8"))
            component = next(c for c in index["components"] if c.get("binary") == "libnewshape-1.dll")
            self.assertEqual(component["spdx_id"], "(LGPL-2.1-or-later) AND (LicenseRef-MSYS2-custom)")
            self.assertEqual(component["msys2_package_version"], "2.1-1")
            self.assertEqual(component["upstream_origin"],
                             "https://packages.msys2.org/package/mingw-w64-ucrt-x86_64-newshape")
            combined = (self.pkg_dir / "THIRD_PARTY_NOTICES.txt").read_text(encoding="utf-8")
            self.assertIn("Newshape licence", combined)
            self.assertIn("Newshape authors", combined)
            self.assertIn("Newshape library authors", combined)

            packaged.write_bytes(b"MZ\0\0another file of that name")
            status, _stdout, stderr = self._run_notices(toolchain_root, local_build=True)
            self.assertEqual(status, 2)
            self.assertIn("lacks a license record", stderr)

    def test_only_the_builds_for_this_computer_ask_for_local_licence_texts(self) -> None:
        """#5710: the player, its UI test and the package compile set it; the release staging runs
        its tools straight from the workflow, which must not."""
        makefile = read_makefile(ROOT)
        for target in ("player", "$(PLAYER_UI_TEST_EXE)", "compile"):
            with self.subTest(target=target):
                line = f"\n{target}: export {package_notices.LOCAL_BUILD_ENV} := 1\n"
                self.assertTrue(line in makefile, f"missing from the Makefile: {line.strip()}")
        for workflow in (ROOT / ".github" / "workflows").glob("*.yml"):
            with self.subTest(workflow=workflow.name):
                self.assertNotIn(package_notices.LOCAL_BUILD_ENV, workflow.read_text(encoding="utf-8"))

    def test_binary_import_scan_reads_a_program_linked_by_gnu_ld(self) -> None:
        """Its import directory is as long as the import section, not a multiple of 20 bytes, and the scan
        refused such a file when no objdump was there: 118 of the 139 programs and DLLs of the build tools."""
        with tempfile.TemporaryDirectory() as temp, mock.patch.object(
                package_notices.shutil, "which", return_value=None):
            program = Path(temp) / "gcc.exe"
            program.write_bytes(synthetic_pe("libgcc_s_seh-1.dll", "KERNEL32.dll"))
            self.assertEqual(package_notices.get_binary_imports(program), ["KERNEL32.dll", "libgcc_s_seh-1.dll"])

    def test_binary_import_scan_refuses_unparsable_pe_but_accepts_no_import_pe(self) -> None:
        invalid = {
            "non-PE bytes": b"synthetic non-PE executable",
            "bad PE signature": b"MZ" + bytes(64),
        }
        unmapped_import = bytearray(88 + 224)
        unmapped_import[:2] = b"MZ"
        struct.pack_into("<I", unmapped_import, 0x3C, 64)
        unmapped_import[64:68] = b"PE\0\0"
        struct.pack_into("<H", unmapped_import, 64 + 20, 224)
        struct.pack_into("<H", unmapped_import, 64 + 24, 0x10B)
        struct.pack_into("<I", unmapped_import, 64 + 24 + 92, 16)
        struct.pack_into("<I", unmapped_import, 64 + 24 + 96 + 8, 0x1234)
        struct.pack_into("<I", unmapped_import, 64 + 24 + 96 + 12, 20)
        invalid["unmapped import table"] = bytes(unmapped_import)

        valid_no_imports = bytearray(88 + 224)
        valid_no_imports[:2] = b"MZ"
        struct.pack_into("<I", valid_no_imports, 0x3C, 64)
        valid_no_imports[64:68] = b"PE\0\0"
        struct.pack_into("<H", valid_no_imports, 64 + 20, 224)
        struct.pack_into("<H", valid_no_imports, 64 + 24, 0x10B)
        struct.pack_into("<I", valid_no_imports, 64 + 24 + 92, 16)

        with tempfile.TemporaryDirectory() as temp, mock.patch.object(
            package_notices.shutil, "which", return_value=None
        ):
            for label, data in invalid.items():
                with self.subTest(binary=label):
                    path = Path(temp) / f"{label.replace(' ', '-')}.dll"
                    path.write_bytes(data)
                    with self.assertRaises(PackageRouteError) as ctx:
                        package_notices.get_binary_imports(path)
                    self.assertEqual(ctx.exception.code, "PACKAGE_BUILD_FAILED")
                    self.assertIn("cannot parse PE imports", str(ctx.exception))

            valid_path = Path(temp) / "valid-empty-import-table.dll"
            valid_path.write_bytes(valid_no_imports)
            self.assertEqual(package_notices.get_binary_imports(valid_path), [])

    def test_notice_generation_names_the_runtime_dll_it_stages(self) -> None:
        # The title-package route writes notices before tools/nk_cli.py stages the
        # runtime DLLs, so this one-level import staging is what names SDL3.dll there.
        package_dir = self.pkg_dir / "package"
        toolchain_root = self.pkg_dir / "toolchain"
        package_dir.mkdir()
        (package_dir / "synthetic.exe").write_bytes(b"synthetic executable")
        bin_dir = toolchain_root / "bin"
        bin_dir.mkdir(parents=True)
        (bin_dir / "SDL3.dll").write_bytes(b"synthetic runtime DLL")

        def imports_of(binary, _toolchain_root=None):
            return ["SDL3.dll"] if binary.name == "synthetic.exe" else []

        with mock.patch.object(package_notices, "get_binary_imports", side_effect=imports_of):
            package_notices.generate_package_notices(
                package_dir, repo_root=ROOT, toolchain_root=toolchain_root
            )

        self.assertEqual((package_dir / "SDL3.dll").read_bytes(), b"synthetic runtime DLL")
        index = json.loads(
            (package_dir / "THIRD_PARTY_NOTICES" / "index.json").read_text(encoding="utf-8")
        )
        self.assertIn("SDL3.dll", [component.get("binary") for component in index["components"]])

    def test_notice_regeneration_removes_stale_component_notices(self) -> None:
        package_dir = self.pkg_dir / "package"
        package_dir.mkdir()
        (package_dir / "SDL3.dll").write_bytes(b"synthetic runtime DLL")
        notices_dir = package_dir / "THIRD_PARTY_NOTICES"
        notices_dir.mkdir()
        stale = notices_dir / "retired-component.txt"
        stale.write_text("stale synthetic notice", encoding="utf-8")

        package_notices.generate_package_notices(
            package_dir, repo_root=ROOT, toolchain_root=self.pkg_dir / "missing-toolchain"
        )

        self.assertFalse(stale.exists())

    def test_failed_notice_regeneration_preserves_previous_bundle(self) -> None:
        package_dir = self.pkg_dir / "package"
        package_dir.mkdir()
        custom_dll = package_dir / "custom_math.dll"
        custom_dll.write_bytes(b"synthetic custom DLL")
        empty_license = self.pkg_dir / "empty-license.txt"
        empty_license.write_text("", encoding="utf-8")
        notices_dir = package_dir / "THIRD_PARTY_NOTICES"
        notices_dir.mkdir()
        (notices_dir / "previous.txt").write_text("previous bundle", encoding="utf-8")
        previous_root_files = {
            "SOURCE.txt": "previous source",
            "RELINK.md": "previous relink",
            "THIRD_PARTY_NOTICES.txt": "previous combined notices",
        }
        for name, contents in previous_root_files.items():
            (package_dir / name).write_text(contents, encoding="utf-8")
        custom_map = {
            "custom_math.dll": {
                "name": "Custom Math",
                "spdx_id": "Apache-2.0",
                "license_path": str(empty_license),
            }
        }

        with self.assertRaises(PackageRouteError):
            package_notices.generate_package_notices(
                package_dir,
                repo_root=ROOT,
                toolchain_root=self.pkg_dir / "missing-toolchain",
                custom_license_map=custom_map,
            )

        self.assertEqual(sorted(path.name for path in notices_dir.iterdir()), ["previous.txt"])
        self.assertEqual((notices_dir / "previous.txt").read_text(encoding="utf-8"), "previous bundle")
        for name, contents in previous_root_files.items():
            self.assertEqual((package_dir / name).read_text(encoding="utf-8"), contents)

    def test_custom_license_map_resolves_custom_bundled_dll(self) -> None:
        """Custom license map allows explicit declaration of third-party DLLs."""
        custom_lic = self.pkg_dir / "custom_lic.txt"
        custom_lic.write_text("Custom Apache-2.0 License Text", encoding="utf-8")

        (self.pkg_dir / "custom_math.dll").write_bytes(b"MZ\0\0math")
        custom_map = {
            "custom_math.dll": {
                "name": "Custom Math Library",
                "spdx_id": "Apache-2.0",
                "license_path": str(custom_lic),
                "version": "1.0.0",
            }
        }

        result = package_notices.generate_package_notices(
            self.pkg_dir,
            repo_root=ROOT,
            toolchain_root=self.no_toolchain,
            custom_license_map=custom_map,
        )
        comp_names = [c["name"] for c in result["components"]]
        self.assertIn("Custom Math Library", comp_names)
        self.assertTrue((self.pkg_dir / "THIRD_PARTY_NOTICES" / "Custom_Math_Library.txt").is_file())

    def test_source_notice_names_repository_commit_and_local_changes(self) -> None:
        """SOURCE.txt is the relink mechanism: repository, commit, tag, changes."""
        text = package_notices.render_source_notice({
            "repository": package_notices.PROJECT_REPOSITORY_URL,
            "commit": "0123456789abcdef0123456789abcdef01234567",
            "tag": "v0.0.1",
            "local_changes": True,
        })
        self.assertIn("Repository: https://github.com/Jstar269/nakagawa-recomp", text)
        self.assertIn("Commit:     0123456789abcdef0123456789abcdef01234567", text)
        self.assertIn("Tag:        v0.0.1", text)
        self.assertIn("working tree with local changes", text)
        self.assertIn("GNU Lesser General Public", text)
        clean = package_notices.render_source_notice({
            "repository": package_notices.PROJECT_REPOSITORY_URL,
            "commit": None, "tag": None, "local_changes": None,
        })
        self.assertIn("unknown (built without git metadata)", clean)
        self.assertNotIn("Tag:", clean)
        self.assertNotIn("local changes", clean)

    def test_source_reference_names_a_version_tag_and_never_the_moving_nightly(self) -> None:
        # `nightly` moves every night (#5104): a package that named it would soon point at other source.
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)

            def git(*arguments: str) -> None:
                subprocess.run(["git", "-C", temporary, "-c", "user.name=Test", "-c", "user.email=test@example.invalid",
                                "-c", "commit.gpgsign=false", *arguments], check=True, capture_output=True)

            git("init", "-q")
            git("commit", "-q", "--allow-empty", "-m", "test")
            for tag, named in (("nightly", None), ("v9.8.7", "v9.8.7")):
                with self.subTest(tag=tag):
                    git("update-ref", f"refs/tags/{tag}", "HEAD")
                    self.assertEqual(package_notices.source_reference(root)["tag"], named)

    def test_package_licence_statements_name_the_gpl3_only_parts(self) -> None:
        """The project-output row and the package texts do not call the whole package
        GPL-3.0-or-later: they name the project's own code and the GPL-3.0-only parts
        (audit 2026-11-17 finding F-e136ba9a)."""
        native = package_notices.load_component_inventory()["native"]
        xbrz = [c for c in native["linked_components"] if c.get("id") == "xbrz"]
        self.assertEqual([c["spdx_id"] for c in xbrz], ["GPL-3.0-only"])
        project = native["project_output"]
        self.assertEqual(project["spdx_id"], "GPL-3.0-or-later")
        self.assertIn("project code", project["name"])
        for fact in ("project's own code", "GPL-3.0-or-later", "xBRZ", "GPL-3.0-only",
                     "pspdecrypt"):
            self.assertIn(fact, project.get("note", ""))

        source = " ".join(package_notices.render_source_notice({
            "repository": package_notices.PROJECT_REPOSITORY_URL,
            "commit": None, "tag": None, "local_changes": None,
        }).split())
        relink = " ".join(package_notices.render_relink_guide(ROOT, h264_enabled=False).split())
        for text in (source, relink):
            self.assertNotIn("distributed under the GNU General Public License version 3 or later",
                             text)
            self.assertNotIn("whole program is licensed under", text)
            self.assertIn("The project's own code is licensed under the GNU General Public "
                          "License version 3 or later.", text)
            self.assertIn("xBRZ texture scaler, which is licensed under the GNU General Public "
                          "License version 3 only", text)
            self.assertIn("pspdecrypt", text)

    def test_source_reference_reads_this_checkout(self) -> None:
        reference = package_notices.source_reference(ROOT)
        self.assertEqual(reference["repository"], package_notices.PROJECT_REPOSITORY_URL)
        if reference["commit"] is not None:
            self.assertRegex(reference["commit"], r"^[0-9a-f]{40}$")

    def test_runtime_source_commit_reads_the_install_record(self) -> None:
        """An installed tree (<install>/source, no git) takes its commit from the install
        record stage_install.py wrote; it is never re-derived or guessed (#2875)."""
        commit = "0123456789abcdef0123456789abcdef01234567"
        with tempfile.TemporaryDirectory() as tmp:
            install = Path(tmp) / "install"
            source = install / "source"
            source.mkdir(parents=True)
            record = install / package_notices.INSTALL_RECORD_NAME
            record.write_text(json.dumps({"schema_version": 1, "source_commit": commit,
                                          "player_commit": commit}), encoding="utf-8")
            self.assertEqual(package_notices.runtime_source_commit(source),
                             {"commit": commit, "origin": "install-record", "reason": None})
            reference = package_notices.source_reference(source)
            self.assertEqual(reference["commit"], commit)
            self.assertIsNone(reference["tag"])
            self.assertIsNone(reference["local_changes"])
            self.assertIn(f"Commit:     {commit}",
                          package_notices.render_source_notice(reference))

            for bad in ("{", json.dumps({"source_commit": "abc"}),
                        json.dumps({"source_commit": commit.upper()}), json.dumps([commit])):
                record.write_text(bad, encoding="utf-8")
                resolved = package_notices.runtime_source_commit(source)
                self.assertIsNone(resolved["commit"])
                self.assertEqual(resolved["origin"], "unknown")
                self.assertIn("install record", resolved["reason"])

            # The record sits beside source/, so another directory never reads it.
            other = install / "elsewhere"
            other.mkdir()
            record.write_text(json.dumps({"source_commit": commit}), encoding="utf-8")
            resolved = package_notices.runtime_source_commit(other)
            if resolved["origin"] != "git":
                self.assertEqual(resolved["origin"], "unknown")
                self.assertIsNone(resolved["commit"])
                self.assertIn("no install record and no git metadata", resolved["reason"])

    def test_runtime_source_commit_reads_this_checkout(self) -> None:
        resolved = package_notices.runtime_source_commit(ROOT)
        if resolved["origin"] == "git":
            self.assertRegex(resolved["commit"], r"^[0-9a-f]{40}$")
            self.assertIsNone(resolved["reason"])
        else:
            self.assertEqual(resolved["origin"], "unknown")
            self.assertIsNone(resolved["commit"])
            self.assertTrue(resolved["reason"])

    def test_system_dll_detection(self) -> None:
        """Standard Windows system DLLs are recognized; recorded loaders are not system DLLs."""
        self.assertTrue(package_notices.is_system_dll("kernel32.dll"))
        self.assertTrue(package_notices.is_system_dll("KERNEL32.DLL"))
        self.assertTrue(package_notices.is_system_dll("user32.dll"))
        self.assertTrue(package_notices.is_system_dll("api-ms-win-crt-runtime-l1-1-0.dll"))
        self.assertTrue(package_notices.is_system_dll("ext-ms-win-gdi-draw-l1-1-0.dll"))
        self.assertTrue(package_notices.is_system_dll("mfplat.dll"))
        # The player imports both (update check, #324 runtime manifest closure).
        self.assertTrue(package_notices.is_system_dll("bcrypt.dll"))
        self.assertTrue(package_notices.is_system_dll("WINHTTP.dll"))

        self.assertFalse(package_notices.is_system_dll("SDL3.dll"))
        self.assertFalse(package_notices.is_system_dll("libwinpthread-1.dll"))
        self.assertFalse(package_notices.is_system_dll("libgcc_s_seh-1.dll"))
        self.assertFalse(package_notices.is_system_dll("custom.dll"))
        # The Vulkan loader is a recorded host-resolved component, so a loader a
        # user places beside the package receives a named notice rather than
        # being waved through as an operating-system library.
        self.assertFalse(package_notices.is_system_dll("vulkan-1.dll"))
        self.assertIn("vulkan-1.dll", package_notices.KNOWN_RUNTIME_DLLS)

    def test_relink_objects_follow_makefile_sources(self) -> None:
        """RELINK.md lists exactly the ATRAC3+ objects the Makefile builds, plus the bridge."""
        objects = package_notices.atrac3p_object_names(ROOT)
        makefile = read_makefile(ROOT)
        runtime_mk = (ROOT / "mk" / "runtime_sources.mk").read_text(encoding="utf-8")
        pat_match = re.search(
            r"^ATRAC3P_OBJS\s*:=\s*\$\(patsubst\s+([^,]+),([^,]+),\$\(ATRAC3P_SRCS\)\)",
            runtime_mk,
            re.MULTILINE,
        )
        self.assertIsNotNone(pat_match)
        assert pat_match is not None
        src_pat, obj_pat = pat_match.group(1).strip(), pat_match.group(2).strip()
        src_prefix, src_suffix = src_pat.split("%", 1)
        obj_prefix, obj_suffix = obj_pat.split("%", 1)
        srcs_match = re.search(r"^ATRAC3P_SRCS\s*:?=\s*((?:.*\\\n)*.*)$", makefile, re.MULTILINE)
        self.assertIsNotNone(srcs_match)
        assert srcs_match is not None
        srcs = srcs_match.group(1).replace("\\\n", " ").split()
        expected = [
            obj_prefix + src[len(src_prefix):-len(src_suffix)] + obj_suffix
            for src in srcs
            if src.startswith(src_prefix) and src.endswith(src_suffix)
        ] + ["$(BUILD_DIR)/atrac3p_bridge.o"]
        self.assertGreater(len(expected), 1)
        self.assertEqual(objects, expected)

    def test_recorded_relink_globs_match_every_lgpl_object_the_makefile_builds(self) -> None:
        """Each LGPL subset's object_globs find every object its Makefile rule derives, subdirectories included."""
        makefile = read_makefile(ROOT)

        def sources(variable: str) -> list[str]:
            for match in re.finditer(rf"^{variable}\s*:?=\s*((?:.*\\\n)*.*)$", makefile, re.MULTILINE):
                found = match.group(1).replace("\\\n", " ").split()
                if found:
                    return found
            return []

        # mk/runtime_sources.mk: $(patsubst <dir>/%.c,$(BUILD_DIR)/<prefix>%.o,$(<VAR>)).
        rules = {
            "ffmpeg-atrac3p": ("ATRAC3P_SRCS", "src/rt/atrac3p/", "atrac3p_", ["atrac3p_bridge.o"]),
            "ffmpeg-h264": ("H264_SUB_SRCS", "src/rt/h264_ffmpeg_sub/", "h264sub_", []),
        }
        for variable, directory, prefix, _extra in rules.values():
            self.assertIn(
                f"$(patsubst {directory}%.c,$(BUILD_DIR)/{prefix}%.o,$({variable}))",
                (ROOT / "mk" / "runtime_sources.mk").read_text(encoding="utf-8"),
            )
        inventory = package_notices.load_component_inventory()
        by_id = {c.get("id"): c for c in inventory["native"]["linked_components"]}
        for component_id, (variable, directory, prefix, extra) in rules.items():
            with self.subTest(component=component_id):
                srcs = [s for s in sources(variable) if s.startswith(directory) and s.endswith(".c")]
                self.assertGreater(len(srcs), 1)
                expected = {f"build/game/{prefix}{s[len(directory):-2]}.o" for s in srcs}
                expected.update(f"build/game/{name}" for name in extra)
                self.assertTrue(any("/" in o[len("build/game/"):] for o in expected))
                with tempfile.TemporaryDirectory() as tree_dir:
                    tree = Path(tree_dir)
                    for obj in expected:
                        (tree / obj).parent.mkdir(parents=True, exist_ok=True)
                        (tree / obj).write_bytes(b"")
                    globs = by_id[component_id].get("object_globs")
                    self.assertIsInstance(globs, list)
                    matched = {
                        path.relative_to(tree).as_posix()
                        for pattern in globs for path in tree.glob(pattern) if path.is_file()
                    }
                self.assertEqual(matched, expected)

    def test_relink_objects_in_the_package_index_carry_every_recorded_glob(self) -> None:
        (self.pkg_dir / "game.exe").write_bytes(b"MZ\0\0exe")
        result = package_notices.generate_package_notices(
            self.pkg_dir, repo_root=ROOT, toolchain_root=self.no_toolchain
        )
        atrac = next(c for c in result["components"] if c["name"] == "FFmpeg ATRAC3+ subset")
        self.assertEqual(atrac["relink_objects"], ["build/*/atrac3p_*.o", "build/*/atrac3p_*/**/*.o"])

    def test_malformed_relink_globs_fail_closed(self) -> None:
        """A single-string glob (which cannot reach the per-library subdirectories) is a named failure."""
        (self.pkg_dir / "game.exe").write_bytes(b"MZ\0\0exe")
        real = package_notices.load_component_inventory()
        cases: tuple[tuple[str, object], ...] = (
            ("object_glob", "build/*/atrac3p_*.o"),
            ("object_globs", "build/*/atrac3p_*.o"),
            ("object_globs", []),
            ("object_globs", ["build/*/atrac3p_*.o", 3]),
        )
        for key, bad in cases:
            inventory = json.loads(json.dumps(real))
            linked = next(c for c in inventory["native"]["linked_components"] if c["id"] == "ffmpeg-atrac3p")
            linked.pop("object_globs")
            linked[key] = bad
            with self.subTest(key=key, value=bad):
                with mock.patch.object(package_notices, "load_component_inventory", return_value=inventory):
                    with self.assertRaises(PackageRouteError) as ctx:
                        package_notices.generate_package_notices(
                            self.pkg_dir, repo_root=ROOT, toolchain_root=self.no_toolchain
                        )
                self.assertEqual(ctx.exception.code, "PACKAGE_LICENSE_RECORD_MISSING")
                self.assertIn("LICENSE_RECORD_MALFORMED", str(ctx.exception))

    def test_installed_package_version_reads_pacman_database(self) -> None:
        """Component versions come from the toolchain's package database, never a literal."""
        with tempfile.TemporaryDirectory() as msys_dir:
            toolchain_root = Path(msys_dir) / "ucrt64"
            toolchain_root.mkdir()
            local_db = Path(msys_dir) / "var" / "lib" / "pacman" / "local"
            entry = local_db / "mingw-w64-ucrt-x86_64-sdl3-9.8.7-1"
            entry.mkdir(parents=True)
            (entry / "desc").write_text(
                "%NAME%\nmingw-w64-ucrt-x86_64-sdl3\n\n%VERSION%\n9.8.7-1\n", encoding="utf-8"
            )
            self.assertEqual(package_notices.installed_package_version(toolchain_root, "sdl3"), "9.8.7-1")
            self.assertEqual(package_notices.installed_package_version(toolchain_root, "sdl3_ttf"), "unknown")
            self.assertEqual(package_notices.installed_package_version(None, "sdl3"), "unknown")

    def test_gcc_runtime_ships_gplv3_with_exception(self) -> None:
        """GCC runtime DLLs carry both the GPLv3 text and the runtime library exception."""
        (self.pkg_dir / "libgcc_s_seh-1.dll").write_bytes(b"MZ\0\0gcc")
        with tempfile.TemporaryDirectory() as msys_dir:
            msys_root = Path(msys_dir)
            toolchain_root = msys_root / "ucrt64"
            package_version = "16.2.0-6"
            entry = (
                msys_root / "var" / "lib" / "pacman" / "local"
                / f"mingw-w64-ucrt-x86_64-libgcc-{package_version}"
            )
            entry.mkdir(parents=True)
            (entry / "desc").write_text(
                f"%NAME%\nmingw-w64-ucrt-x86_64-libgcc\n\n%VERSION%\n{package_version}\n",
                encoding="utf-8",
            )
            result = package_notices.generate_package_notices(
                self.pkg_dir, repo_root=ROOT, toolchain_root=toolchain_root
            )
        gcc = next(c for c in result["components"] if c.get("binary") == "libgcc_s_seh-1.dll")
        self.assertEqual(gcc["spdx_id"], "GPL-3.0-or-later WITH GCC-exception-3.1")
        self.assertEqual(len(gcc["additional_license_files"]), 1)
        notices_dir = self.pkg_dir / "THIRD_PARTY_NOTICES"
        combined = (self.pkg_dir / "THIRD_PARTY_NOTICES.txt").read_text(encoding="utf-8")
        self.assertIn("GCC RUNTIME LIBRARY EXCEPTION", combined)
        self.assertIn("GNU GENERAL PUBLIC LICENSE", combined)
        # Both texts came from the checked-in third_party/licenses/ copies.
        for name in (gcc["license_file"], gcc["additional_license_files"][0]):
            self.assertTrue((notices_dir / name).is_file())
        self.assertEqual(gcc["source_path"], "third_party/licenses/gcc-libs/COPYING3.txt")
        self.assertEqual(
            gcc["additional_license_files"][0], "gcc-libs-libgcc-COPYING.RUNTIME.txt"
        )

    def test_toolchain_root_requires_license_directory(self) -> None:
        """A gcc without packaged license texts is not accepted as the toolchain root."""
        with tempfile.TemporaryDirectory() as tc_dir:
            bare = Path(tc_dir) / "bare"
            (bare / "bin").mkdir(parents=True)
            (bare / "bin" / "gcc.exe").write_bytes(b"MZ")
            with mock.patch.dict(package_notices.os.environ, {"MINGW_PREFIX": str(bare)}), \
                    mock.patch.object(package_notices.shutil, "which", return_value=None):
                root = package_notices.resolve_toolchain_root()
                self.assertNotEqual(root, bare.resolve())
            (bare / "share" / "licenses").mkdir(parents=True)
            with mock.patch.dict(package_notices.os.environ, {"MINGW_PREFIX": str(bare)}):
                self.assertEqual(package_notices.resolve_toolchain_root(), bare.resolve())

    def test_toolchain_root_uses_explicit_msys_path(self) -> None:
        with tempfile.TemporaryDirectory() as tc_dir:
            root = Path(tc_dir) / "custom-ucrt64"
            msys_bin = root / "bin"
            msys_bin.mkdir(parents=True)
            (msys_bin / "gcc.exe").write_bytes(b"synthetic executable path marker")
            (root / "share" / "licenses").mkdir(parents=True)
            with mock.patch.dict(
                    package_notices.os.environ, {"MSYS_PATH": str(msys_bin)}, clear=True), \
                    mock.patch.object(package_notices.shutil, "which", return_value=None), \
                    mock.patch.object(package_notices, "_prerequisite_toolchain_root", return_value=None):
                self.assertEqual(package_notices.resolve_toolchain_root(), root.resolve())




def synthetic_pe(*imports: str) -> bytes:
    """A minimal PE32+ image that imports the named DLLs, a stand-in for a program or a DLL of the build tools.
    Its import directory is as long as the whole import section, the way GNU ld records it."""
    rva, raw = 0x1000, 0x200
    descriptors, names = b"", b""
    for name in imports:
        descriptors += struct.pack("<IIIII", 1, 0, 0, rva + 20 * (len(imports) + 1) + len(names), 1)
        names += name.encode("ascii") + b"\0"
    section = descriptors + bytes(20) + names + b"lookup tables"
    image = bytearray(raw)
    image[:2] = b"MZ"
    struct.pack_into("<I", image, 0x3C, 64)
    image[64:68] = b"PE\0\0"
    struct.pack_into("<HHIIIHH", image, 68, 0x8664, 1, 0, 0, 0, 240, 0x22)
    struct.pack_into("<H", image, 88, 0x20B)
    struct.pack_into("<I", image, 88 + 108, 16)
    if imports:
        struct.pack_into("<II", image, 88 + 112 + 8, rva, len(section))
    struct.pack_into("<8sIIII", image, 88 + 240, b".idata", len(section), rva, len(section), raw)
    return bytes(image) + section


def _no_import_pe() -> bytes:
    """A minimal PE image with an empty import table: a synthetic stand-in for a DLL."""
    image = bytearray(88 + 224)
    image[:2] = b"MZ"
    struct.pack_into("<I", image, 0x3C, 64)
    image[64:68] = b"PE\0\0"
    struct.pack_into("<H", image, 64 + 20, 224)
    struct.pack_into("<H", image, 64 + 24, 0x10B)
    struct.pack_into("<I", image, 64 + 24 + 92, 16)
    return bytes(image)


class BundledPrerequisiteNoticesTests(unittest.TestCase):
    """#3450: the release ZIP's prereqs/ (and the per-user prerequisite install) unpack the
    pinned MSYS2 packages without pacman, so the notices step must take a copied LGPL DLL's
    package version from the bundle's own record, by the DLL's bytes."""

    DLL = "libiconv-2.dll"
    PACKAGE = "mingw-w64-ucrt-x86_64-libiconv"
    VERSION = "1.19.1-1"

    def setUp(self) -> None:
        self.tmpdir = tempfile.TemporaryDirectory(prefix="nk-bundled-notices-")
        self.root = Path(self.tmpdir.name)
        self.dll_bytes = _no_import_pe() + b"synthetic libiconv stand-in"

    def tearDown(self) -> None:
        self.tmpdir.cleanup()

    def stage_bundle(self, *, pkgname: str | None = None, pkgver: str | None = None) -> Path:
        """Stage a synthetic prereqs/ with the release recipe's own stage_bundle, offline."""
        from nk_core import prereq_fetcher

        members = {
            ".PKGINFO": (f"# Generated by makepkg\npkgname = {pkgname or self.PACKAGE}\n"
                         f"pkgver = {pkgver or self.VERSION}\n").encode(),
            ".BUILDINFO": b"format = 2\n",
            ".MTREE": b"synthetic mtree\n",
            f"ucrt64/bin/{self.DLL}": self.dll_bytes,
            "ucrt64/bin/gcc.exe": synthetic_pe(self.DLL),
        }
        # The package's licence files, with the recorded text the drift check expects.
        record = package_notices.load_component_inventory()["native"]["dlls"][self.DLL]
        for license_entry in record["license_texts"]:
            members[f"ucrt64/{license_entry['toolchain_license_rel']}"] = (
                (ROOT / license_entry["file"]).read_bytes()
            )
        archive = io.BytesIO()
        with tarfile.open(fileobj=archive, mode="w:gz") as package:
            for name, data in members.items():
                info = tarfile.TarInfo(name)
                info.size = len(data)
                package.addfile(info, io.BytesIO(data))
        body = archive.getvalue()
        filename = f"{self.PACKAGE}-{self.VERSION}-any.pkg.tar.gz"
        source = b"synthetic source package\n"
        manifest = {
            "schema_version": 1,
            "artifacts": [{
                "id": self.PACKAGE, "name": self.PACKAGE, "version": self.VERSION,
                "url": f"https://repo.invalid/{filename}", "allowed_hosts": ["repo.invalid"],
                "filename": filename, "size_bytes": len(body),
                "sha256": hashlib.sha256(body).hexdigest(), "license": "LGPL-2.1-or-later",
                "archive_format": "tar.gz", "install_subdir": "msys64",
                "source": "mingw-w64-libiconv", "status": "ready",
            }],
            "sources": [{
                "id": "mingw-w64-libiconv", "name": "mingw-w64-libiconv", "version": self.VERSION,
                "url": "https://repo.invalid/libiconv.src.tar.zst", "allowed_hosts": ["repo.invalid"],
                "filename": "mingw-w64-libiconv.src.tar.zst", "size_bytes": len(source),
                "sha256": hashlib.sha256(source).hexdigest(),
            }],
        }
        base = Path(tempfile.mkdtemp(prefix="stage-", dir=self.root))
        manifest_path = base / "prereq_manifest.json"
        manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
        self.manifest = manifest_path
        cache = base / "cache"
        (cache / self.PACKAGE).mkdir(parents=True)
        # Checked by its pinned size and SHA-256 and reused: nothing is downloaded.
        (cache / self.PACKAGE / filename).write_bytes(body)
        bundle = base / "release" / "prereqs"
        prereq_fetcher.stage_bundle(manifest_path, bundle, cache, required_files=())
        return bundle

    def run_notices_step(self, bundle: Path, dll_bytes: bytes | None = None):
        """Run the notices step the way tools/copy_build_assets.ps1 does in Easy Setup --prepare:
        the script under an isolated interpreter, the bundled toolchain's bin first on PATH."""
        package = self.root / "package"
        package.mkdir(exist_ok=True)
        toolchain_bin = bundle / "msys64" / "ucrt64" / "bin"
        (package / self.DLL).write_bytes(
            (toolchain_bin / self.DLL).read_bytes() if dll_bytes is None else dll_bytes
        )
        env = {key: value for key, value in os.environ.items()
               if key.upper() not in {"MINGW_PREFIX", "MSYS_PATH", "PATH"}}
        env["PATH"] = str(toolchain_bin)
        if os.name != "nt":
            # shutil.which never finds gcc.exe off Windows; the explicit MSYS_PATH names the same root.
            env["MSYS_PATH"] = str(toolchain_bin)
        result = subprocess.run(
            [sys.executable, "-I", str(ROOT / "tools" / "package_notices.py"), str(package)],
            capture_output=True, text=True, env=env, timeout=300,
        )
        return package, result

    def test_notices_step_takes_the_version_from_the_staged_bundle_without_pacman(self) -> None:
        bundle = self.stage_bundle()
        self.assertFalse((bundle / "msys64" / "var").exists())

        package, result = self.run_notices_step(bundle)

        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        # pacman's own metadata files stay out of the shared prefix.
        for metadata in (".PKGINFO", ".BUILDINFO", ".MTREE"):
            self.assertFalse((bundle / "msys64" / metadata).exists(), metadata)
        index = json.loads((package / "THIRD_PARTY_NOTICES" / "index.json").read_text(encoding="utf-8"))
        entry = next(c for c in index["components"] if c.get("binary") == self.DLL)
        self.assertEqual((entry["msys2_package"], entry["msys2_package_version"]), ("libiconv", self.VERSION))
        source_notice = (package / "SOURCE.txt").read_text(encoding="utf-8")
        self.assertIn(f"MSYS2 package: libiconv {self.VERSION}", source_notice)
        self.assertIn(entry["upstream_origin"], source_notice)

    def test_notices_step_refuses_a_dll_the_bundle_record_does_not_describe_by_name(self) -> None:
        bundle = self.stage_bundle()
        package, result = self.run_notices_step(bundle, _no_import_pe() + b"other bytes")

        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("PACKAGE_LICENSE_RECORD_MISMATCH", result.stderr)
        self.assertIn(f"'{self.DLL}' is not the ucrt64/bin/{self.DLL}", result.stderr)
        self.assertIn(f"{self.PACKAGE} {self.VERSION}", result.stderr)
        self.assertFalse((package / "THIRD_PARTY_NOTICES").exists())

    def test_a_bundle_without_package_records_is_refused_by_name(self) -> None:
        bundle = self.stage_bundle()
        record_path = bundle / "installed.json"
        record = json.loads(record_path.read_text(encoding="utf-8"))
        for entry in record["installed"].values():
            entry.pop("package", None)  # a bundle staged before #3450
        record_path.write_text(json.dumps(record), encoding="utf-8")

        _package, result = self.run_notices_step(bundle)

        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn(f"LICENSE_RECORD_INCOMPLETE: '{self.DLL}' needs its exact MSYS2 package version",
                      result.stderr)
        # The refusal says what to do, in the player's own words.
        self.assertIn("open Settings, choose Remove build tools, and build again", result.stderr)
        self.assertIn("extract a newer release zip", result.stderr)

    def test_staging_refuses_a_package_that_is_not_the_pinned_one(self) -> None:
        from nk_core.prereq_fetcher import PrerequisiteFetchError

        with self.assertRaises(PrerequisiteFetchError) as ctx:
            self.stage_bundle(pkgver="1.18-1")
        self.assertIn(f"PACKAGE_METADATA_MISMATCH: {self.PACKAGE} unpacked as {self.PACKAGE} 1.18-1",
                      str(ctx.exception))

    def edit_record(self, bundle: Path, edit) -> None:
        record_path = bundle / "installed.json"
        record = json.loads(record_path.read_text(encoding="utf-8"))
        edit(record["installed"])
        record_path.write_text(json.dumps(record), encoding="utf-8")

    def test_staging_refuses_a_package_with_another_name(self) -> None:
        from nk_core.prereq_fetcher import PrerequisiteFetchError

        other = "mingw-w64-ucrt-x86_64-libiconv-other"
        with self.assertRaises(PrerequisiteFetchError) as ctx:
            self.stage_bundle(pkgname=other)
        self.assertIn(f"PACKAGE_METADATA_MISMATCH: {self.PACKAGE} unpacked as {other} {self.VERSION}",
                      str(ctx.exception))

    def test_bundle_verification_refuses_a_record_naming_another_package_or_version(self) -> None:
        from nk_core.prereq_fetcher import PrerequisiteFetchError, verify_bundle

        for field, value in (("version", "1.18-1"), ("name", "mingw-w64-ucrt-x86_64-zlib")):
            with self.subTest(field=field):
                bundle = self.stage_bundle()
                verify_bundle(self.manifest, bundle, required_files=())

                def change(installed, field=field, value=value):
                    installed[self.PACKAGE]["package"][field] = value

                self.edit_record(bundle, change)
                with self.assertRaises(PrerequisiteFetchError) as ctx:
                    verify_bundle(self.manifest, bundle, required_files=())
                self.assertIn(f"the package record of {self.PACKAGE} does not name the pinned package",
                              str(ctx.exception))

    def test_notices_step_refuses_an_empty_recorded_version(self) -> None:
        bundle = self.stage_bundle()
        self.edit_record(bundle, lambda installed: installed[self.PACKAGE]["package"].__setitem__("version", ""))

        package, result = self.run_notices_step(bundle)

        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("PACKAGE_LICENSE_RECORD_MISMATCH", result.stderr)
        self.assertFalse((package / "THIRD_PARTY_NOTICES").exists())

    def test_another_packages_record_never_supplies_the_version(self) -> None:
        bundle = self.stage_bundle()
        digest = hashlib.sha256(self.dll_bytes).hexdigest()

        def lend(installed):
            # The named package no longer claims the DLL; another package's record does.
            installed[self.PACKAGE]["package"]["dlls"] = {}
            installed["mingw-w64-ucrt-x86_64-zlib"] = {"package": {
                "name": "mingw-w64-ucrt-x86_64-zlib", "version": "9.9-1",
                "dlls": {f"ucrt64/bin/{self.DLL}": digest},
            }}

        self.edit_record(bundle, lend)
        package, result = self.run_notices_step(bundle)

        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn(f"PACKAGE_LICENSE_RECORD_MISMATCH: LICENSE_RECORD_MISMATCH: '{self.DLL}'", result.stderr)
        self.assertNotIn("9.9-1", result.stderr)
        self.assertFalse((package / "THIRD_PARTY_NOTICES").exists())

    def test_bundle_verification_refuses_a_recorded_dll_that_is_not_shipped(self) -> None:
        from nk_core.prereq_fetcher import PrerequisiteFetchError, verify_bundle

        bundle = self.stage_bundle()
        record_path = bundle / "installed.json"
        record = json.loads(record_path.read_text(encoding="utf-8"))
        record["installed"][self.PACKAGE]["package"]["dlls"][f"ucrt64/bin/{self.DLL}"] = "0" * 64
        record_path.write_text(json.dumps(record), encoding="utf-8")

        with self.assertRaises(PrerequisiteFetchError) as ctx:
            verify_bundle(self.manifest, bundle, required_files=())
        self.assertIn(f"msys64/ucrt64/bin/{self.DLL} is not the DLL {self.PACKAGE} installed",
                      str(ctx.exception))


class IsolatedInterpreterTests(unittest.TestCase):
    """tools/copy_build_assets.ps1 runs this script with the release's bundled embeddable Python, whose ._pth
    file keeps the script's folder off sys.path; `-I` gives a normal interpreter the same import path."""

    def test_script_imports_nk_core_without_the_script_folder_on_sys_path(self) -> None:
        import subprocess

        result = subprocess.run(
            [sys.executable, "-I", str(ROOT / "tools" / "package_notices.py"), "--help"],
            capture_output=True,
            text=True,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("usage", result.stdout.lower())


def synthetic_elf(*, soname: str | None = None, needed: tuple[str, ...] = (), elf_class: int = 64,
                  little: bool = True, dynamic: bool = True) -> bytes:
    """A minimal ELF file: one PT_LOAD over the whole file and, with ``dynamic``, a PT_DYNAMIC
    whose DT_STRTAB is an address inside that PT_LOAD (as a linker lays it out). No compiler
    is involved, so every host builds it; it is never meant to be run."""
    order = "<" if little else ">"
    is64 = elf_class == 64
    ehsize, phentsize = (64, 56) if is64 else (52, 32)
    phnum = 2 if dynamic else 1
    base = 0x400000
    strtab = b"\0"
    offsets: dict[str, int] = {}
    for name in ([soname] if soname else []) + list(needed):
        offsets.setdefault(name, len(strtab))
        strtab += name.encode("ascii") + b"\0"
    strtab_off = ehsize + phnum * phentsize
    dyn_off = (strtab_off + len(strtab) + 7) & ~7
    entries = [(1, offsets[name]) for name in needed]
    if soname:
        entries.append((14, offsets[soname]))
    entries += [(5, base + strtab_off), (10, len(strtab)), (0, 0)]
    dyn = b"".join(struct.pack(order + ("qQ" if is64 else "iI"), tag, value) for tag, value in entries)
    total = dyn_off + len(dyn) if dynamic else strtab_off

    def program_header(p_type: int, offset: int, size: int) -> bytes:
        if is64:
            return struct.pack(order + "IIQQQQQQ", p_type, 4, offset, base + offset, base + offset, size, size, 8)
        return struct.pack(order + "IIIIIIII", p_type, offset, base + offset, base + offset, size, size, 4, 4)

    ident = b"\x7fELF" + bytes([2 if is64 else 1, 1 if little else 2, 1]) + bytes(9)
    header_format = order + ("HHIQQQIHHHHHH" if is64 else "HHIIIIIHHHHHH")
    header = ident + struct.pack(header_format, 3, 62 if is64 else 3, 1, 0, ehsize, 0, 0,
                                 ehsize, phentsize, phnum, 0, 0, 0)
    image = header + program_header(1, 0, total)
    if dynamic:
        image += program_header(2, dyn_off, len(dyn))
        image += strtab + bytes(dyn_off - strtab_off - len(strtab)) + dyn
    return image


class ElfReaderTests(unittest.TestCase):
    """parse_elf_dynamic: DT_SONAME and DT_NEEDED of ELF32/ELF64 in both byte orders (#306)."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.root = Path(self._tmp.name)

    def write(self, name: str, data: bytes) -> Path:
        path = self.root / name
        path.write_bytes(data)
        return path

    def test_soname_and_needed_in_every_class_and_byte_order(self) -> None:
        for elf_class in (32, 64):
            for little in (True, False):
                with self.subTest(elf_class=elf_class, little=little):
                    path = self.write(f"lib{elf_class}{int(little)}.so.0", synthetic_elf(
                        soname="libSDL3_ttf.so.0", needed=("libSDL3.so.0", "libm.so.6", "libc.so.6"),
                        elf_class=elf_class, little=little))
                    dynamic = package_notices.parse_elf_dynamic(path)
                    self.assertEqual(dynamic.soname, "libSDL3_ttf.so.0")
                    self.assertEqual(dynamic.needed, ("libSDL3.so.0", "libm.so.6", "libc.so.6"))

    def test_get_binary_imports_reads_an_elf_file_without_objdump(self) -> None:
        path = self.write("nakagawa_player", synthetic_elf(needed=("libSDL3.so.0", "libc.so.6", "libSDL3.so.0")))
        with mock.patch.object(package_notices.shutil, "which", side_effect=AssertionError("objdump consulted")):
            self.assertEqual(package_notices.get_binary_imports(path), ["libSDL3.so.0", "libc.so.6"])

    def test_an_executable_has_no_soname_and_a_static_file_needs_nothing(self) -> None:
        executable = self.write("player", synthetic_elf(needed=("libc.so.6",)))
        self.assertEqual(package_notices.parse_elf_dynamic(executable), (None, ("libc.so.6",)))
        static = self.write("static", synthetic_elf(dynamic=False))
        self.assertEqual(package_notices.parse_elf_dynamic(static), (None, ()))

    # The 64-bit little-endian image of synthetic_elf(soname="libx.so.1", needed=("libc.so.6",)):
    # e_phentsize at 54, e_phnum at 56, the PT_LOAD header at 64 and the PT_DYNAMIC header at 120
    # (its p_filesz at 152), the string table "\0libx.so.1\0libc.so.6\0" at 176, and the dynamic
    # section in the last 80 bytes: DT_NEEDED, DT_SONAME, DT_STRTAB, DT_STRSZ, DT_NULL.
    _STRTAB = 64 + 2 * 56

    def image(self) -> bytearray:
        return bytearray(synthetic_elf(soname="libx.so.1", needed=("libc.so.6",)))

    def dynamic_entry(self, image: bytearray, index: int, tag: int, value: int) -> bytearray:
        struct.pack_into("<qQ", image, len(image) - 80 + 16 * index, tag, value)
        return image

    def assert_elf_failure(self, data: bytes | bytearray, code: str, detail: str) -> None:
        """Each guard is checked by its own detail: a guard that is gone must not pass unseen
        because a later check happens to catch the same file with another message."""
        path = self.write("bad.so.1", bytes(data))
        with self.assertRaisesRegex(PackageRouteError, rf"{code}: .*bad\.so\.1: {re.escape(detail)}") as ctx:
            package_notices.parse_elf_dynamic(path)
        self.assertEqual(ctx.exception.code, "PACKAGE_BUILD_FAILED")

    def test_a_truncated_file_is_a_named_error(self) -> None:
        image = self.image()
        huge_dynamic = self.image()
        struct.pack_into("<Q", huge_dynamic, 120 + 32, 0x10000)
        cases = {
            "identification": (image[:10], "the identification bytes are cut short"),
            "header fields": (image[:40], "the ELF header is cut short"),
            "header": (image[:60], "the ELF header is cut short"),
            "program headers": (image[:80], "the program-header table extends past the end of the file"),
            "load segment": (image[:-4], "a PT_LOAD segment extends past the end of the file"),
            "dynamic segment": (huge_dynamic, "the PT_DYNAMIC segment extends past the end of the file"),
        }
        for label, (data, detail) in cases.items():
            with self.subTest(cut=label):
                self.assert_elf_failure(data, "ELF_TRUNCATED", detail)

    def test_a_malformed_file_is_a_named_error(self) -> None:
        def patched(offset: int, value: bytes) -> bytearray:
            image = self.image()
            image[offset:offset + len(value)] = value
            return image

        cases = {
            "magic": (patched(0, b"MZ\x90\x00"), "the file does not start with the ELF magic"),
            "class": (patched(4, b"\x07"), "unknown ELF class 7"),
            "data encoding": (patched(5, b"\x03"), "unknown ELF data encoding 3"),
            "extended numbering": (patched(56, struct.pack("<H", 0xFFFF)),
                                   "extended program-header numbering is not supported"),
            "entry size": (patched(54, struct.pack("<H", 8)), "program-header entry size 8 is too small"),
            # The PT_LOAD header retyped as a second PT_DYNAMIC.
            "two PT_DYNAMIC": (patched(64, struct.pack("<I", 2)), "the file has more than one PT_DYNAMIC segment"),
            # DT_NULL overwritten with DT_DEBUG: the section never ends.
            "no DT_NULL": (self.dynamic_entry(self.image(), 4, 21, 0),
                           "the dynamic section has no DT_NULL terminator"),
            "no DT_STRTAB": (self.dynamic_entry(self.image(), 2, 21, 0),
                             "DT_NEEDED or DT_SONAME is present without DT_STRTAB"),
            "strtab outside PT_LOAD": (self.dynamic_entry(self.image(), 2, 5, 0x10),
                                       "DT_STRTAB is not file-backed by a PT_LOAD segment"),
            "strsz past PT_LOAD": (self.dynamic_entry(self.image(), 3, 10, 0x10000),
                                   "DT_STRSZ runs past the PT_LOAD segment that holds the string table"),
            "name outside the string table": (self.dynamic_entry(self.image(), 0, 1, 0x7FFF),
                                              "a dynamic name lies outside the string table"),
            # DT_STRSZ one short: libc.so.6 loses its terminating NUL.
            "name without NUL": (self.dynamic_entry(self.image(), 3, 10, 20), "a dynamic name is not NUL-terminated"),
            "name not ASCII": (patched(self._STRTAB + 2, b"\xff"), "a dynamic name is not ASCII"),
            "empty name": (self.dynamic_entry(self.image(), 0, 1, 0), "a dynamic name is empty"),
        }
        for label, (data, detail) in cases.items():
            with self.subTest(case=label):
                self.assert_elf_failure(data, "ELF_MALFORMED", detail)

    def test_host_library_patterns_must_be_a_list_of_non_empty_strings(self) -> None:
        for index, native in enumerate(({}, {"host_library_patterns": "libc"},
                                        {"host_library_patterns": ["", r"libc\.so\.\d+"]},
                                        {"host_library_patterns": [1]})):
            with self.subTest(native=native), \
                    mock.patch.object(package_notices, "load_component_inventory", return_value={"native": native}):
                with self.assertRaisesRegex(PackageRouteError, "LICENSE_RECORD_SOURCE_INCOMPLETE: .*host_library_patterns"):
                    # A path no other call uses, so the cache never answers for it.
                    package_notices._host_library_patterns_for(f"nk-test-306-host-patterns-{index}")

    def test_host_library_patterns_name_the_host_and_not_the_staged_libraries(self) -> None:
        for name in ("libc.so.6", "libm.so.6", "libpthread.so.0", "ld-linux-x86-64.so.2",
                     "ld-linux-aarch64.so.1", "libgcc_s.so.1", "libstdc++.so.6", "libvulkan.so.1"):
            with self.subTest(host=name):
                self.assertTrue(package_notices.is_host_library(name))
        for name in ("libSDL3.so.0", "libSDL3_ttf.so.0", "libfreetype.so.6", "libharfbuzz.so.0",
                     "libc.so", "SDL3.dll", "vulkan-1.dll"):
            with self.subTest(staged=name):
                self.assertFalse(package_notices.is_host_library(name))


class LinuxPackageNoticeTests(unittest.TestCase):
    """generate_package_notices covers ELF binaries: shared objects by name, executables by content."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.pkg_dir = Path(self._tmp.name)
        self.no_toolchain = self.pkg_dir / "missing-toolchain"
        (self.pkg_dir / "nakagawa_player").write_bytes(synthetic_elf(needed=("libSDL3.so.0", "libc.so.6")))
        (self.pkg_dir / "libSDL3.so.0").write_bytes(synthetic_elf(soname="libSDL3.so.0", needed=("libc.so.6",)))
        (self.pkg_dir / "libSDL3_ttf.so.0").write_bytes(
            synthetic_elf(soname="libSDL3_ttf.so.0", needed=("libSDL3.so.0", "libgcc_s.so.1")))

    def test_the_linux_player_and_its_libraries_get_their_notices(self) -> None:
        result = package_notices.generate_package_notices(
            self.pkg_dir, repo_root=ROOT, toolchain_root=self.no_toolchain)
        by_binary = {c["binary"]: c for c in result["components"] if c.get("binary")}
        self.assertEqual(set(by_binary), {"nakagawa_player", "libSDL3.so.0", "libSDL3_ttf.so.0"})
        self.assertEqual(by_binary["nakagawa_player"]["disposition"], "project_output")
        notices = self.pkg_dir / "THIRD_PARTY_NOTICES"
        ttf = by_binary["libSDL3_ttf.so.0"]
        for token in ("Zlib", "FTL", "MIT"):
            self.assertIn(token, ttf["spdx_id"])
        extra = set(ttf["additional_license_files"])
        self.assertIn("libSDL3_ttf-plutosvg-LICENSE.txt", extra)
        self.assertIn("libSDL3_ttf-plutovg-LICENSE.txt", extra)
        self.assertIn("libSDL3_ttf-FTL-VER-2-13-2.txt", extra)
        for name in (ttf["license_file"], *extra):
            self.assertTrue((notices / name).is_file(), name)
        self.assertIn("based in part on the work of the FreeType Team",
                      (self.pkg_dir / "THIRD_PARTY_NOTICES.txt").read_text(encoding="utf-8"))
        sdl = by_binary["libSDL3.so.0"]
        self.assertEqual(sdl["spdx_id"], "Zlib AND BSD-3-Clause")
        self.assertEqual(set(sdl["additional_license_files"]),
                         {"libSDL3-yuv2rgb-LICENSE.txt", "libSDL3-hidapi-LICENSE.txt"})

    def test_an_unrecorded_shared_object_refuses_the_package(self) -> None:
        (self.pkg_dir / "libnkfixture.so.1").write_bytes(synthetic_elf(soname="libnkfixture.so.1"))
        with self.assertRaises(PackageRouteError) as ctx:
            package_notices.generate_package_notices(
                self.pkg_dir, repo_root=ROOT, toolchain_root=self.no_toolchain)
        self.assertEqual(ctx.exception.code, "PACKAGE_LICENSE_RECORD_MISSING")
        self.assertIn("libnkfixture.so.1", str(ctx.exception))

    def test_an_extensionless_file_with_a_soname_is_a_library_not_the_project_executable(self) -> None:
        """Only an ELF file without DT_SONAME counts as the project's own executable; a shared object
        without a .so name still needs its licence record."""
        (self.pkg_dir / "nkfixture").write_bytes(synthetic_elf(soname="libnkfixture.so.1"))
        with self.assertRaises(PackageRouteError) as ctx:
            package_notices.generate_package_notices(
                self.pkg_dir, repo_root=ROOT, toolchain_root=self.no_toolchain)
        self.assertEqual(ctx.exception.code, "PACKAGE_LICENSE_RECORD_MISSING")
        self.assertIn("nkfixture", str(ctx.exception))

    def test_the_title_library_the_build_links_is_the_project_output(self) -> None:
        """#3957 hosted Android run: an Android package's lib<title>.so is linked by the build from the
        project's runtime and the title's generated code, so it is the project's output, not a third-party
        library; the build names it, and an unnamed shared object still needs its record."""
        package = self.pkg_dir / "android"
        package.mkdir()
        title = package / "libshowcase-scene.so"
        title.write_bytes(synthetic_elf(soname="libshowcase-scene.so", needed=("libSDL3.so", "libc.so")))
        with self.assertRaisesRegex(PackageRouteError, r"bundled binary 'libshowcase-scene\.so' lacks a license"):
            package_notices.generate_package_notices(package, repo_root=ROOT, toolchain_root=self.no_toolchain)
        result = package_notices.generate_package_notices(
            package, repo_root=ROOT, toolchain_root=self.no_toolchain, project_outputs=("libshowcase-scene.so",))
        by_binary = {c["binary"]: c for c in result["components"] if c.get("binary")}
        self.assertEqual(set(by_binary), {"libshowcase-scene.so"})
        self.assertEqual(by_binary["libshowcase-scene.so"]["disposition"], "project_output")
        self.assertTrue((package / "THIRD_PARTY_NOTICES" / by_binary["libshowcase-scene.so"]["license_file"]).is_file())
        # Naming the build's output covers that file only; another unrecorded library still refuses.
        (package / "libnkfixture.so.1").write_bytes(synthetic_elf(soname="libnkfixture.so.1"))
        with self.assertRaisesRegex(PackageRouteError, r"bundled binary 'libnkfixture\.so\.1' lacks a license"):
            package_notices.generate_package_notices(
                package, repo_root=ROOT, toolchain_root=self.no_toolchain, project_outputs=("libshowcase-scene.so",))

    def test_a_recorded_third_party_library_cannot_be_named_the_project_output(self) -> None:
        with self.assertRaisesRegex(PackageRouteError, r"PROJECT_OUTPUT_IS_THIRD_PARTY: libSDL3\.so\.0 named"):
            package_notices.generate_package_notices(
                self.pkg_dir, repo_root=ROOT, toolchain_root=self.no_toolchain, project_outputs=("libSDL3.so.0",))


#: One staging step in a process of its own, as each launcher's build runs it, with made-up DLLs
#: and with stops at chosen places so that two steps meet in the worst order every time.
_STAGING_STEP = '''
import sys
import time
from pathlib import Path

tools, package, dlls, marks, role = sys.argv[1:]
sys.path.insert(0, tools)
import package_notices
import stage_runtime_dlls

GRAPH = {"SDL3_ttf.dll": ["SDL3.dll", "libfreetype-6.dll"], "libfreetype-6.dll": ["zlib1.dll"]}


def mark(name):
    (Path(marks) / name).touch()


def wait_for(names, seconds):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if any((Path(marks) / name).exists() for name in names):
            return
        time.sleep(0.01)


move = Path.rename


def stop_between(self, target):
    """The first step stops after the old notices are away and before its own are there."""
    if Path(target).name == "THIRD_PARTY_NOTICES" and Path(target).parent.name == "package":
        mark("between")
        if role == "killed":
            time.sleep(600)
        wait_for(["second-waits", "second-ended"], 120)
        # A lock that locks nothing lets the second step end now.
        wait_for(["second-ended"], 1)
    return move(self, target)


if role in ("copying", "interrupted"):
    copy = stage_runtime_dlls.shutil.copyfile

    def hold_copy(source, destination):
        if Path(source).name == "SDL3_ttf.dll":
            with Path(destination).open("wb") as out:
                out.write(b"MZ")
                out.flush()
                mark("between")
                wait_for(["second-waits", "second-ended"], 120)
                if Path(destination).stat().st_size != 2:
                    raise RuntimeError("the other step overwrote the open DLL")
        return copy(source, destination)

    stage_runtime_dlls.shutil.copyfile = hold_copy
if role in ("first", "killed"):
    Path.rename = stop_between
if role == "second":
    wait_for(["between"], 120)
    lock = getattr(package_notices, "_sole_writer", None)
    if lock is not None:
        def told(folder):
            mark("second-waits")
            return lock(folder)
        package_notices._sole_writer = told
if role in ("interrupted", "retry"):
    stage_runtime_dlls.stage_runtime_dlls(
        Path(package), roots=["SDL3_ttf.dll"], search_dirs=[Path(dlls)], env={},
        imports_of=package_notices.parse_pe_imports, notices=False)
    sys.exit(0)
try:
    stage_runtime_dlls.stage_runtime_dlls(
        Path(package), search_dirs=[Path(dlls)], env={}, imports_of=lambda path: GRAPH.get(path.name, []),
        is_system=lambda name: False, toolchain_root=Path(dlls) / "missing-toolchain",
        include_ui_fonts=True, refresh=True)
finally:
    mark(f"{role}-ended")
'''


class TwoStagingStepsTests(unittest.TestCase):
    """#6229: the normal launcher and the one for the tests are staged into one folder, by one make
    call or by two builds in two windows, and each step replaces the same notices."""

    DLLS = ("SDL3.dll", "SDL3_ttf.dll", "libfreetype-6.dll", "zlib1.dll")

    def setUp(self) -> None:
        tmpdir = tempfile.TemporaryDirectory()
        self.addCleanup(tmpdir.cleanup)
        self.tmp = Path(tmpdir.name).resolve()
        self.dlls = self.tmp / "dlls"
        self.dlls.mkdir()
        for name in self.DLLS:
            (self.dlls / name).write_bytes(b"MZ\0\0synthetic-" + name.encode() * 50_000)

    def _folder(self, name: str) -> Path:
        package = self.tmp / name / "package"
        package.mkdir(parents=True)
        for launcher in ("nakagawa_player.exe", "nakagawa_player_ui_test.exe"):
            (package / launcher).write_bytes(b"MZ\0\0synthetic launcher")
        return package

    def _start(self, package: str | Path, marks: Path, role: str) -> subprocess.Popen[str]:
        marks.mkdir(exist_ok=True)
        step = subprocess.Popen(
            [sys.executable, "-B", "-c", _STAGING_STEP, str(ROOT / "tools"), str(package), str(self.dlls),
             str(marks), role],
            cwd=self.tmp, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding="utf-8",
            errors="replace")

        def stop() -> None:
            if step.poll() is None:
                step.kill()
            if step.stdout is not None and not step.stdout.closed:
                step.communicate()

        self.addCleanup(stop)
        return step

    def _ends_well(self, step: subprocess.Popen[str], what: str) -> None:
        output, _ = step.communicate(timeout=300)
        self.assertEqual(step.returncode, 0, f"{what} failed:\n{output}")

    def _wait_for(self, mark: Path, step: subprocess.Popen[str]) -> None:
        end = time.monotonic() + 120
        while not mark.exists():
            if step.poll() is not None:
                self.fail(f"the step ended and never came to {mark.name!r}:\n{step.communicate()[0]}")
            if time.monotonic() > end:
                self.fail(f"the step did not come to {mark.name!r} in two minutes")
            time.sleep(0.01)

    def _tree(self, package: Path) -> dict[str, str]:
        return {path.relative_to(package).as_posix(): hashlib.sha256(path.read_bytes()).hexdigest()
                for path in self.tmp.rglob("*") if path.is_relative_to(package) and path.is_file()}

    def _alone(self) -> dict[str, str]:
        """Every file that one step on its own leaves."""
        package = self._folder("alone")
        self._ends_well(self._start(package, self.tmp / "marks-alone", "alone"), "one step alone")
        tree = self._tree(package)
        for name in (*self.DLLS, "THIRD_PARTY_NOTICES/index.json", "THIRD_PARTY_NOTICES.txt", "SOURCE.txt",
                     "RELINK.md", *package_notices.PROJECT_NOTICE_FILES):
            self.assertIn(name, tree)
        return tree

    def test_killed_copy_leaves_no_partial_dll_for_default_staging(self) -> None:
        package = self._folder("interrupted")
        marks = self.tmp / "marks"
        (self.dlls / "SDL3_ttf.dll").write_bytes(synthetic_pe("SDL3.dll"))
        (self.dlls / "SDL3.dll").write_bytes(synthetic_pe())
        writer = self._start(package, marks, "interrupted")
        self._wait_for(marks / "between", writer)
        writer.kill()
        writer.communicate(timeout=30)
        self.assertNotEqual(writer.returncode, 0)
        if os.name == "posix":
            self.addCleanup(os.umask, os.umask(0o022))
        self._ends_well(self._start(package, marks, "retry"), "default staging after a killed writer")
        reference = package / "normal-copy"
        shutil.copyfile(self.dlls / "SDL3.dll", reference)
        for name in ("SDL3_ttf.dll", "SDL3.dll"):
            self.assertEqual((package / name).read_bytes(), (self.dlls / name).read_bytes())
            self.assertEqual((package / name).stat().st_mode, reference.stat().st_mode)

    def test_two_steps_on_one_folder_both_end_well(self) -> None:
        alone = self._alone()
        package = self._folder("shared")
        # The first round starts without notices, the others replace the ones of the round before.
        for number in range(3):
            with self.subTest(round=number):
                marks = self.tmp / f"marks-{number}"
                first = self._start(package, marks, "first")
                # Make names the folder relative to its own; another window can name it in full.
                second = self._start(Path("shared") / "package", marks, "second")
                self._ends_well(first, "the first step")
                self._ends_well(second, "the second step")
                self.assertEqual(self._tree(package), alone)

    def test_a_second_step_waits_for_the_open_dll(self) -> None:
        package = self._folder("shared")
        marks = self.tmp / "marks"
        first = self._start(package, marks, "copying")
        self._wait_for(marks / "between", first)
        second = self._start(package, marks, "second")
        self._ends_well(first, "the DLL copy")
        self._ends_well(second, "the waiting step")
        self.assertEqual(self._tree(package), self._alone())

    def test_an_unfinished_neighbour_names_the_possible_writer(self) -> None:
        package = self.tmp / "package"
        package.mkdir()
        (self.dlls / "bin").mkdir()
        with (package / "nakagawa_player_ui_test.exe").open("wb") as out:
            out.write(b"MZ")
            out.flush()
            with self.assertRaisesRegex(package_notices.PackageRouteError,
                                        r"nakagawa_player_ui_test.exe.*another build"):
                package_notices.generate_package_notices(package, toolchain_root=self.dlls)

    def test_a_killed_step_blocks_no_other(self) -> None:
        alone = self._alone()
        package = self._folder("shared")
        marks = self.tmp / "marks"
        killed = self._start(package, marks, "killed")
        self._wait_for(marks / "between", killed)

        elsewhere = self._folder("elsewhere")
        self._ends_well(self._start(elsewhere, self.tmp / "marks-elsewhere", "alone"),
                        "a step on another folder")
        self.assertEqual(self._tree(elsewhere), alone)

        second = self._start(package, marks, "second")
        self._wait_for(marks / "second-waits", second)
        killed.kill()
        killed.wait(timeout=60)
        self._ends_well(second, "the step that waited for the killed one")
        # The killed step can't take its own unfinished copy away.
        left = {name: digest for name, digest in self._tree(package).items()
                if not name.startswith(".package-notices-")}
        self.assertEqual(left, alone)


if __name__ == "__main__":
    unittest.main()
