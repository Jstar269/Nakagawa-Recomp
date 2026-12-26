# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Tests for the Win32/portability inventory (tools/portability_inventory.py).

Guards the classification contract: PSP semantic core files must surface as
SEMANTIC_CORE_CONTAMINATION, host backends as BACKEND_EXPECTED, canonical manager
files as MANAGER, and the scan must not produce false positives from
Vulkan object handles (VK_NULL_HANDLE) or produce nondeterministic output.
"""

from __future__ import annotations

import contextlib
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import portability_inventory as pi


class ClassificationTests(unittest.TestCase):
    def test_core_files_are_semantic_core(self) -> None:
        self.assertEqual(pi.classify_file("src/rt/hle.c")[1], "SEMANTIC_CORE_CONTAMINATION")
        self.assertEqual(pi.classify_file("src/rt/sched.c")[1], "SEMANTIC_CORE_CONTAMINATION")
        self.assertEqual(pi.classify_file("src/rt/sr_coro.c")[1], "SEMANTIC_CORE_CONTAMINATION")
        self.assertEqual(pi.classify_file("src/rt/recomp.c")[1], "SEMANTIC_CORE_CONTAMINATION")

    def test_hle_private_headers_are_semantic_core(self) -> None:
        """The headers every runtime HLE source includes are HLE core, not the src/rt backend default."""
        import hle_sources

        self.assertTrue(hle_sources.HLE_PRIVATE_HEADERS)
        for header in hle_sources.HLE_PRIVATE_HEADERS:
            with self.subTest(header=header):
                self.assertEqual(pi.classify_file(header), ("CORE", "SEMANTIC_CORE_CONTAMINATION"))

    def test_backend_files_are_backend(self) -> None:
        self.assertEqual(pi.classify_file("src/rt/gpu_sdl3vk/sdl3vk.c")[1], "BACKEND_EXPECTED")
        self.assertEqual(pi.classify_file("src/rt/gpu_sdl3vk/ge_gpu.c")[1], "BACKEND_EXPECTED")
        self.assertEqual(pi.classify_file("src/rt/h264_mf.c")[1], "BACKEND_EXPECTED")
        self.assertEqual(pi.classify_file("src/rt/osk_win.c")[1], "BACKEND_EXPECTED")
        self.assertEqual(pi.classify_file("src/rt/gui.c")[1], "BACKEND_EXPECTED")
        self.assertEqual(pi.classify_file("src/rt/atrac3p/libavcodec/atrac.c")[1], "BACKEND_EXPECTED")

    def test_manager_and_build(self) -> None:
        self.assertEqual(pi.classify_file("tools/nk_manager.ps1")[1], "CANONICAL_MANAGER")
        self.assertEqual(pi.classify_file("nk.ps1")[1], "CANONICAL_MANAGER")
        self.assertEqual(pi.classify_file("Makefile")[1], "BUILD_TOOL_ONLY")
        self.assertEqual(pi.classify_file("tools/codegen.py")[1], "BUILD_TOOL_ONLY")

    def test_selftests_are_test_only(self) -> None:
        self.assertEqual(pi.classify_file("tests/native/sched_selftest.c")[1], "TEST_ONLY")
        self.assertEqual(pi.classify_file("tests/native/hle_thread_selftest.c")[1], "TEST_ONLY")


    def test_host_source_areas_are_backend_not_build_tooling(self) -> None:
        """src/core, src/player, src/ui and the PSP companion are host code, not build tools (audit F-e37a9823)."""
        for path, area in (
            ("src/core/nk_iso.c", "HOST_CORE"),
            ("src/core/nk_platform_win32.c", "HOST_CORE"),
            ("src/player/player_host.c", "PLAYER"),
            ("src/ui/nk_ui.c", "UI"),
            ("src/psp_companion/fontcopy.c", "COMPANION"),
        ):
            with self.subTest(path=path):
                self.assertEqual(pi.classify_file(path), (area, "BACKEND_EXPECTED"))
        self.assertEqual(pi.classify_file("src/psp_companion/Makefile"), ("COMPANION", "BUILD_TOOL_ONLY"))

    def test_uncovered_paths_are_unclassified_not_build(self) -> None:
        self.assertEqual(pi.classify_file("src/newarea/x.c"), ("SRC_UNCLASSIFIED", "UNCLASSIFIED"))
        self.assertEqual(pi.classify_file("elsewhere/x.py"), ("OTHER", "UNCLASSIFIED"))

    def test_mk_and_github_files_are_tools(self) -> None:
        """The mk/ and .github/ rules match their files, not only a bare directory (audit F-2fcfc191)."""
        self.assertEqual(pi.classify_file("mk/rules.mk"), ("TOOLS", "BUILD_TOOL_ONLY"))
        self.assertEqual(pi.classify_file(".github/workflows/ci.yml"), ("TOOLS", "BUILD_TOOL_ONLY"))

    def test_core_headers_and_ge_sources_are_semantic_core(self) -> None:
        """Non-HLE semantic core sources and headers must surface as semantic core, not fall into the src/rt backend default."""
        for path in ("src/rt/ge.c", "src/rt/savedata.c", "src/rt/recomp.h", "src/rt/sr_coro.h"):
            with self.subTest(path=path):
                self.assertEqual(pi.classify_file(path), ("CORE", "SEMANTIC_CORE_CONTAMINATION"))

    def test_backend_headers_classify_as_backend_regardless_of_dir(self) -> None:
        """Explicit backend API headers stay in BACKEND even when referenced outside src/rt."""
        self.assertEqual(pi.classify_file("pgd_api.h"), ("BACKEND", "BACKEND_EXPECTED"))
        self.assertEqual(pi.classify_file("src/core/pgf_api.h"), ("BACKEND", "BACKEND_EXPECTED"))

    def test_ref_non_selftest_and_general_selftest_names(self) -> None:
        """Reference sources classify under REF and any filename containing selftest classifies as TEST_ONLY."""
        self.assertEqual(pi.classify_file("src/ref/ref_decoder.cpp"), ("REF", "BACKEND_EXPECTED"))
        self.assertEqual(pi.classify_file("tests/selftest_audio.py"), ("TESTS", "TEST_ONLY"))

    def test_manager_scripts_and_interface_dashboard_areas(self) -> None:
        """nk_safety.ps1 is a canonical manager, other tools/*.ps1 stay in MANAGER/BUILD_TOOL_ONLY, and interface/ is DASH."""
        self.assertEqual(pi.classify_file("tools/nk_safety.ps1"), ("MANAGER", "CANONICAL_MANAGER"))
        self.assertEqual(pi.classify_file("tools/helper.ps1"), ("MANAGER", "BUILD_TOOL_ONLY"))
        self.assertEqual(pi.classify_file("interface/app.py"), ("DASH", "BUILD_TOOL_ONLY"))


class PatternTests(unittest.TestCase):
    def test_windows_header_match_is_case_insensitive(self) -> None:
        """Win32 builds on case-insensitive filesystems include <Windows.h> in mixed or upper case."""
        for line in ('#include <Windows.h>\n', '#include "WINDOWS.H"\n'):
            with self.subTest(line=line):
                hits = pi.scan_text(line, pi.PATTERNS)
                self.assertTrue(any(h["label"] == "windows_header" for h in hits))

    def test_win32_runtime_api_patterns_are_detected(self) -> None:
        """Portability reports must flag Win32 fibers, Sleep, Media Foundation, and CRT aliases."""
        cases = (
            ("CreateFiber(0, fn, arg);\n", "win32_fiber"),
            ("Sleep(10);\n", "sleep"),
            ("MFStartup(MF_VERSION);\n", "media_foundation"),
            ("if (_stricmp(a, b) == 0) {}\n", "win32_crt_alias"),
        )
        for text, expected_label in cases:
            with self.subTest(label=expected_label):
                hits = pi.scan_text(text, pi.PATTERNS)
                self.assertTrue(any(h["label"] == expected_label for h in hits))

    def test_win32_path_patterns_are_detected(self) -> None:
        """Hardcoded Windows drive-letter paths and Win32 device paths must be flagged as host dependencies."""
        drive_hits = pi.scan_text('const char *p = "C:\\Library\\x";\n', pi.PATTERNS)
        self.assertTrue(any(h["label"] == "drive_letter_path" for h in drive_hits))
        device_hits = pi.scan_text('const char *p = "\\\\\\\\.\\\\pipe";\n', pi.PATTERNS)
        self.assertTrue(any(h["label"] == "device_path" for h in device_hits))


class ScanTextTests(unittest.TestCase):
    def test_scan_text_uses_one_based_lines_and_strips_snippets(self) -> None:
        """Reported line numbers must match editor 1-based lines and strip surrounding indentation."""
        hits = pi.scan_text("int x = 0;\n    #ifdef _WIN32   \n", pi.PATTERNS)
        self.assertEqual(hits, [{"line": 2, "label": "win32_define", "text": "#ifdef _WIN32"}])

    def test_scan_text_truncates_only_lines_over_120_chars(self) -> None:
        """Snippets up to 120 characters stay intact; lines over 120 characters truncate with ellipsis."""
        prefix = "#ifdef _WIN32 // "
        exact_120 = prefix + ("a" * (120 - len(prefix)))
        over_120 = exact_120 + "b"
        self.assertEqual(len(exact_120), 120)
        self.assertEqual(len(over_120), 121)

        hits_120 = pi.scan_text(exact_120 + "\n", pi.PATTERNS)
        self.assertEqual(hits_120[0]["text"], exact_120)

        hits_121 = pi.scan_text(over_120 + "\n", pi.PATTERNS)
        self.assertEqual(hits_121[0]["text"], over_120[:120] + "...")


class ScanFileTests(unittest.TestCase):
    def test_scan_file_filters_extensions_but_allows_makefile(self) -> None:
        """Non-source text files are skipped while extensionless Makefiles are still scanned."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            notes = root / "notes.txt"
            notes.write_text("_WIN32\n", encoding="utf-8")
            makefile = root / "Makefile"
            makefile.write_text("MAKE := mingw32-make\n", encoding="utf-8")
            with mock.patch.object(pi, "ROOT", root):
                self.assertIsNone(pi.scan_file(notes))
                rec = pi.scan_file(makefile)
        self.assertIsNotNone(rec)
        assert rec is not None
        self.assertEqual(rec["path"], "Makefile")
        self.assertEqual(rec["area"], "TOOLS")
        self.assertEqual(rec["class"], "BUILD_TOOL_ONLY")
        self.assertTrue(any(h["label"] == "msys_mingw" for h in rec["hits"]))

    def test_scan_file_returns_none_for_missing_file(self) -> None:
        """A tracked path missing on disk must be skipped cleanly rather than crashing the inventory."""
        with tempfile.TemporaryDirectory() as tmp:
            missing = Path(tmp) / "missing.c"
            self.assertIsNone(pi.scan_file(missing))

    def test_scan_file_handles_paths_outside_root(self) -> None:
        """Direct callers passing a file outside ROOT still receive a normalized record without ValueError."""
        with tempfile.TemporaryDirectory() as tmp:
            outside = Path(tmp) / "probe.c"
            outside.write_text("#ifdef _WIN32\n#endif\n", encoding="utf-8")
            rec = pi.scan_file(outside)
        self.assertIsNotNone(rec)
        assert rec is not None
        self.assertNotIn("\\", rec["path"])
        self.assertTrue(rec["path"].endswith("/probe.c"))

    def test_scan_file_deduplicates_repeated_label_on_same_line(self) -> None:
        """Repeated matches of the same pattern on one line produce a single inventory entry."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            src = root / "tools" / "dup.c"
            src.parent.mkdir()
            src.write_text("#if defined(_WIN32) || defined(_WIN32)\n#endif\n", encoding="utf-8")
            with mock.patch.object(pi, "ROOT", root):
                rec = pi.scan_file(src)
        self.assertIsNotNone(rec)
        assert rec is not None
        self.assertEqual(len(rec["hits"]), 1)
        self.assertEqual(rec["hits"][0]["label"], "win32_define")


class ScanTests(unittest.TestCase):
    _live: list[dict] | None = None

    def test_scan_reads_only_tracked_files(self) -> None:
        """An untracked local file under a scan area is never scanned or quoted (audit F-da671bee)."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            subprocess.run(["git", "init", "-q", str(root)], check=True)
            (root / "tools").mkdir()
            (root / "tools" / "tracked.py").write_text("# _WIN32\n", encoding="utf-8")
            (root / "tools" / "scratch.py").write_text("p = 'Z:/someone/private'\n", encoding="utf-8")
            subprocess.run(["git", "-C", str(root), "add", "tools/tracked.py"], check=True)
            with mock.patch.object(pi, "ROOT", root):
                paths = [rec["path"] for rec in pi.scan()]
        self.assertEqual(paths, ["tools/tracked.py"])

    def test_scan_fails_closed_when_git_fails(self) -> None:
        failed = subprocess.CompletedProcess(args=[], returncode=128, stdout=b"", stderr=b"not a git repository")
        with mock.patch.object(pi.subprocess, "run", return_value=failed):
            with self.assertRaisesRegex(RuntimeError, "not a git repository"):
                pi.scan()

    def test_vulkan_handles_are_not_false_positives(self) -> None:
        text = "VkPipeline p = VK_NULL_HANDLE;\nsr_x(s_dev, VK_NULL_HANDLE, 1, &pci, NULL, &p);\n"
        hits = pi.scan_text(text, pi.PATTERNS)
        self.assertEqual(hits, [], "VK_NULL_HANDLE must not be reported as a Win32 HANDLE")

    def test_real_handle_hit_is_found(self) -> None:
        text = "    HANDLE find;\n"
        hits = pi.scan_text(text, pi.PATTERNS)
        self.assertTrue(any(h["label"] == "handle_type" for h in hits))

    @classmethod
    def _live_scan(cls) -> list[dict]:
        """The scan of this repository, made once for every test that reads it: it takes seconds."""
        if cls._live is None:
            cls._live = pi.scan()
        return cls._live

    def test_live_inventory_has_expected_class_distribution(self) -> None:
        files = self._live_scan()
        classes = {f["class"] for f in files}
        self.assertEqual(classes, {"semantic_core", "backend", "build", "tests", "manager"})
        by_path = {f["path"]: f for f in files}
        self.assertEqual(by_path["src/rt/hle.c"]["class"], "semantic_core")
        self.assertEqual(by_path["src/rt/gpu_sdl3vk/sdl3vk.c"]["class"], "backend")
        self.assertEqual(by_path["tools/nk_manager.ps1"]["class"], "manager")

    def test_live_scan_is_deterministic(self) -> None:
        a = json.dumps(self._live_scan(), sort_keys=True)
        b = json.dumps(pi.scan(), sort_keys=True)
        self.assertEqual(a, b)

    def test_tracked_files_includes_nk_ps1(self) -> None:
        """Top-level nk.ps1 must be part of the tracked scan scope so manager hits are inventoried."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            subprocess.run(["git", "init", "-q", str(root)], check=True)
            (root / "nk.ps1").write_text('Write-Host "ok"\n', encoding="utf-8")
            subprocess.run(["git", "-C", str(root), "add", "nk.ps1"], check=True)
            with mock.patch.object(pi, "ROOT", root):
                tracked = [p.relative_to(root).as_posix() for p in pi.tracked_files()]
                scanned = pi.scan()
        self.assertEqual(tracked, ["nk.ps1"])
        self.assertEqual(len(scanned), 1)
        self.assertEqual(scanned[0]["class"], "manager")

    def test_scan_maps_unclassified_to_other_and_sorts_by_path(self) -> None:
        """Unclassified areas must report as class 'other' and scan output must be path-sorted."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            area = root / "src" / "newarea"
            area.mkdir(parents=True)
            z_file = area / "z.c"
            a_file = area / "a.c"
            z_file.write_text("#ifdef _WIN32\n#endif\n", encoding="utf-8")
            a_file.write_text("#ifdef _WIN32\n#endif\n", encoding="utf-8")
            with mock.patch.object(pi, "ROOT", root), mock.patch.object(
                pi, "tracked_files", return_value=[z_file, a_file]
            ):
                scanned = pi.scan()
        self.assertEqual([r["path"] for r in scanned], ["src/newarea/a.c", "src/newarea/z.c"])
        self.assertEqual([r["class"] for r in scanned], ["other", "other"])


class MainCliTests(unittest.TestCase):
    def test_main_writes_schema_counts_hit_total_and_trailing_newline(self) -> None:
        """CLI must create missing output directories, report exact hit totals and schema, and end JSON with LF."""
        fake_files = [
            {
                "path": "src/rt/ge.c",
                "area": "CORE",
                "class": "semantic_core",
                "hits": [
                    {"line": 1, "label": "win32_define", "text": "#ifdef _WIN32"},
                    {"line": 2, "label": "sleep", "text": "Sleep(1);"},
                ],
            },
            {
                "path": "src/rt/gui.c",
                "area": "BACKEND",
                "class": "backend",
                "hits": [
                    {"line": 3, "label": "hwnd", "text": "HWND w;"},
                ],
            },
        ]
        with tempfile.TemporaryDirectory() as tmp:
            out_path = Path(tmp) / "nested" / "dir" / "inventory.json"
            buf = io.StringIO()
            with mock.patch.object(pi, "scan", return_value=fake_files), contextlib.redirect_stdout(buf):
                rc = pi.main(["--out", str(out_path)])
            raw = out_path.read_bytes()
        self.assertEqual(rc, 0)
        self.assertTrue(raw.endswith(b"\n"))
        self.assertNotIn(b"\r\n", raw)
        doc = json.loads(raw.decode("ascii"))
        self.assertEqual(doc["schema"], pi.SCHEMA)
        self.assertEqual(doc["hit_total"], 3)
        self.assertEqual(doc["counts"], {
            "semantic_core": 1,
            "backend": 1,
            "build": 0,
            "tests": 0,
            "manager": 0,
            "other": 0,
        })
        self.assertEqual(doc["files"], fake_files)


if __name__ == "__main__":
    unittest.main()
