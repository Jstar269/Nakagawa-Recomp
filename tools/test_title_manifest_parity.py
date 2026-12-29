#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Differential parity test between tools/title_manifest.py and nk_title_manifest.c.

Proves Section 2 (Canonical Manifest Parity) and Section 3 (Security Size Limit):
- Both parsers agree on all valid public manifests in assets/titles/
- Both parsers extract identical title identity, entry, base address, and modules
- Both parsers reject hostile mutations, malformed schemas, and security violations identically.
"""

from __future__ import annotations

import json
import os
import re
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import enhancement_package
from nk_core import package_cache
from nk_core.title_registry import TitleRegistry
import scratch_dir
import title_manifest
import test_public_title_isolation


#: The host platform backend, chosen the same way the Makefile chooses it.
#: Hardcoding the Win32 backend made this test compile - and therefore fail -
#: on every non-Windows host.
_WINDOWS = os.name == "nt"
PLATFORM_SRC = "src/core/nk_platform_win32.c" if _WINDOWS else "src/core/nk_platform_posix.c"
EXE_EXT = ".exe" if _WINDOWS else ""

#: tests/native/test_manifest_parser.c --check exits 0 after printing ACCEPT and 1 after
#: printing REJECT; every other exit is a crash or a harness failure.
NATIVE_ACCEPT_EXIT = 0
NATIVE_REJECT_EXIT = 1


class TitleManifestParityTests(unittest.TestCase):
    _temp_dir: tempfile.TemporaryDirectory | None = None
    native_exe: Path
    test_max_executable_bytes: int = 64 * 1024

    @classmethod
    def setUpClass(cls):
        # Ensure native parser binary is compiled and up-to-date with sources
        if shutil.which("gcc") is None:
            raise unittest.SkipTest(
                "TOOLCHAIN_MISSING: gcc is unavailable, so the native parser cannot be built; "
                "reporting SKIP rather than passing without the differential half"
            )
        cls._temp_dir = scratch_dir.TemporaryDirectory(prefix="nk_manifest_parser_")
        cls.native_exe = Path(cls._temp_dir.name) / f"test_manifest_parser{EXE_EXT}"
        cmd = [
            "gcc", "-std=c99", "-Wall", "-Wextra",
            f"-DNK_TITLE_MANIFEST_MAX_EXECUTABLE_BYTES={cls.test_max_executable_bytes}",
            "-Isrc/core", "-Isrc/core/generated",
            "src/core/nk_shared_helpers.c",
            "src/core/nk_iso.c", "src/core/nk_library.c", "src/core/nk_launch.c",
            "src/core/nk_adhoc_relay.c",
            "src/core/nk_title_manifest.c", "src/core/nk_json.c", "src/core/generated/nk_title_catalog.c",
            # nk_launch.c starts a homebrew program from its Memory Stick folder
            # (nk_pbp_homebrew.c), whose package reader reports through the PSP crypto
            # engine (nk_psp_fail), which reads the key store.
            "src/core/nk_pbp_homebrew.c", "src/core/nk_psp_crypto.c", "src/core/nk_psp_keystore.c",
            "src/core/nk_psp_builtin_keys.c",
            # A package launch prepares and locks the shared Memory Stick (#2744).
            "src/core/nk_memstick_layout.c",
            PLATFORM_SRC,
            "tests/native/test_manifest_parser.c",
            *(["-lshell32", "-lole32", "-luuid"] if _WINDOWS else []),
            "-o", str(cls.native_exe)
        ]
        subprocess.check_call(cmd, cwd=ROOT)

    @classmethod
    def tearDownClass(cls):
        if cls._temp_dir is not None:
            cls._temp_dir.cleanup()

    def test_ace_declaration_fingerprint_formats(self) -> None:
        declaration_source = {
            "schema_version": 1,
            "id": "fixture-60hz",
            "target_title_id": "synthetic-allegrex-v1",
            "display_name": "Caf\u00e9 \U0001f600",
            "version": "1.0.0",
            "category": "timing_frame_presentation",
            "game_version": "1.00",
            "executable_sha256": "a" * 64,
            "capabilities": ["count_x2"],
            "rng_policy": {"mode": "subtick_30hz", "reason": 'quote=" slash=/ backslash=\\u0000'},
            "sites": [{
                "id": "F_STORE", "function": "synth_fn", "insn_offset": 4,
                "stock_digest": enhancement_package.compute_stock_words_digest([0xE4820000]),
                "transform": "count_x2", "stock_values": [-2, 1.25, 5e-5, -0.0],
            }],
            "experimental": False,
        }
        compact = json.dumps(declaration_source, separators=(",", ":")).replace("slash=/", r"slash=\/")
        formatted = (
            json.dumps(declaration_source, ensure_ascii=False, sort_keys=True, indent=2)
            .replace("1.25,", "1.2500e0,").replace("5e-05,", "0.00005,").replace("-0.0", "-0e0")
            .replace("\n", "\r\n") + "\r\n"
        )
        expected = "f3bb15e705ca183403bda5e069d16e2a2d4ca6944e3354ff9a5f72c3b12cbed9"
        variants = (
            (compact, expected),
            (formatted, expected),
            *((compact.replace("1.25", "1.25" + "0" * zeros), expected)
              for zeros in (59, 60, 70)),
            (compact.replace("1.25", "1.26" + "0" * 70),
             "46aebfe1f40d196b80541caded736de5db49e6da69801871854b9949ebf3640c"),
            (formatted.replace('"insn_offset": 4', '"insn_offset": 8'),
             "182a475ef66da3c9ccbe6b8f840ac08e66b112f4741794d73774188b43e54804"),
            (formatted.replace("1.2500e0", "1.2600e0"),
             "46aebfe1f40d196b80541caded736de5db49e6da69801871854b9949ebf3640c"),
        )
        with tempfile.TemporaryDirectory() as tmpdir:
            declaration = Path(tmpdir) / "ace.json"
            cmd = [str(self.native_exe), "--ace-declaration-fingerprint",
                   str(declaration), "fixture-60hz", "synthetic-allegrex-v1"]
            for source, expected_digest in variants:
                with self.subTest(digest=expected_digest):
                    declaration.write_bytes(source.encode("utf-8"))
                    options = package_cache.enhancement_package_options({"ENHANCEMENT_PACKAGE": str(declaration)})
                    self.assertEqual(options["enhancement_declaration_sha256_v1"], expected_digest)
                    native = subprocess.run(cmd, capture_output=True, text=True, timeout=10)
                    self.assertEqual((native.returncode, native.stdout.strip()), (0, expected_digest), native.stderr)
            for bad in (
                compact.replace(r'Caf\u00e9', r'Cafe\u0000'),
                compact.replace('"schema_version":1', '"schema_version":1,"schema_version":1'),
                compact.replace("-2,1.25", "9223372036854775808,1.25"),
                compact.replace("5e-05", "1e400"),
            ):
                with self.subTest(refused=bad):
                    declaration.write_bytes(bad.encode("utf-8"))
                    with self.assertRaises(ValueError):
                        parsed = enhancement_package.load_package(declaration, reject_duplicate_keys=True)
                        package_cache.enhancement_declaration_fingerprint(parsed)
                    native = subprocess.run(cmd, capture_output=True, text=True, timeout=10)
                    self.assertEqual((native.returncode, native.stdout.strip()), (1, "DECLARATION_REFUSED"),
                                     native.stderr)

            sidecar = declaration.with_suffix(".symbols.json")
            map_cmd = [cmd[0], "--ace-declaration-symbol-map", *cmd[2:]]
            options_env = {"ENHANCEMENT_PACKAGE": str(declaration)}
            declaration.write_text(compact, encoding="utf-8")
            sidecar.write_bytes(b'{"synth_fn":"0x08804000"}')
            options = package_cache.enhancement_package_options(options_env)
            map_digest = package_cache.sha256_file(sidecar)
            native = subprocess.run(map_cmd, capture_output=True, text=True, timeout=10)
            self.assertEqual((native.returncode, native.stdout.strip()), (0, map_digest), native.stderr)
            self.assertEqual(options["enhancement_symbol_map_sha256"], map_digest)

            published = json.loads(compact)
            del published["sites"][0]["stock_values"]
            published.update(published_package=enhancement_package.PUBLISHED_FORMAT_VERSION,
                             disc_id="TEST00001", disc_version="1.00",
                             digest_scheme=enhancement_package.PUBLISHED_DIGEST_SCHEME,
                             site_map={"synth_fn": "0x08804000"})
            declaration.write_text(json.dumps(published), encoding="utf-8")
            options = package_cache.enhancement_package_options(options_env)
            self.assertNotIn("enhancement_symbol_map_sha256", options)
            sidecar.write_bytes(b'{"synth_fn":"0x08804004"}')
            self.assertEqual(package_cache.enhancement_package_options(options_env), options)
            native = subprocess.run(map_cmd, capture_output=True, text=True, timeout=10)
            self.assertEqual((native.returncode, native.stdout.strip()), (0, ""), native.stderr)

    def test_shipped_packages_native_fingerprint_matches_python(self) -> None:
        """The player's fingerprint of each shipped package file equals Python's, so the values
        test_enhancement_package pins for the shipped packages (#3291) are also the player's."""
        shipped = sorted((ROOT / "assets" / "enhancements").glob("*.json"))
        self.assertTrue(shipped)
        for path in shipped:
            with self.subTest(package=path.name):
                declaration = enhancement_package.load_package(path, reject_duplicate_keys=True)
                expected = package_cache.enhancement_declaration_fingerprint(declaration)
                native = subprocess.run(
                    [str(self.native_exe), "--ace-declaration-fingerprint", str(path),
                     declaration["id"], declaration["target_title_id"]],
                    capture_output=True, text=True, timeout=10)
                self.assertEqual((native.returncode, native.stdout.strip()), (0, expected), native.stderr)

    def test_native_analyzer_sources_are_the_python_ones(self) -> None:
        """The player's list and the build tools' name the same files in the same order (#5696)."""
        source = (ROOT / "src" / "core" / "nk_title_manifest.c").read_text(encoding="utf-8")
        found = re.search(r"PACKAGE_ANALYZER_SOURCES\[\] = \{(.*?)\};", source, re.S)
        assert found is not None
        self.assertEqual(tuple(re.findall(r'"([^"]+)"', found.group(1))), package_cache.ANALYZER_SOURCES)

    def test_a_change_to_any_generator_file_moves_both_digests_alike(self) -> None:
        """Edit each file the generator uses in a copy of the tree: the digests the player and the
        build tools compute both change, and agree. Without the file the player has none (#5696)."""
        own_digest = ("tools/codegen.py", "tools/title_codegen_plan.py")
        with scratch_dir.TemporaryDirectory(prefix="nk_generator_digest_") as scratch:
            root = Path(scratch)
            names = (*package_cache.ANALYZER_SOURCES, *own_digest)
            for name in names:
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(ROOT / name, root / name)

            def native() -> tuple[int, list[str]]:
                run = subprocess.run([str(self.native_exe), "--source-identity", scratch],
                                     capture_output=True, text=True, timeout=30)
                return run.returncode, run.stdout.split()

            def python() -> list[str]:
                return [package_cache.analyzer_sources_sha256(root),
                        *(package_cache.sha256_file(root / name) for name in own_digest)]

            base = python()
            self.assertEqual(native(), (0, base))
            for name in names:
                with self.subTest(name=name):
                    path = root / name
                    original = path.read_bytes()
                    path.write_bytes(original + b"# edited\n")
                    edited = python()
                    changed = own_digest.index(name) + 1 if name in own_digest else 0
                    self.assertEqual([i for i in range(3) if edited[i] != base[i]], [changed])
                    self.assertEqual(native(), (0, edited))
                    path.unlink()
                    self.assertEqual(native(), (1, ["NO_IDENTITY"]))
                    with self.assertRaises(FileNotFoundError):
                        python()
                    path.write_bytes(original)

    def _run_native(self, manifest_path: Path, allow_override: bool = False) -> tuple[bool, str]:
        cmd = [str(self.native_exe), "--check", str(manifest_path)]
        if allow_override:
            cmd.append("--allow-override")
        res = subprocess.run(cmd, capture_output=True, text=True)
        # Only the harness's two documented outcomes count: exit 0 with ACCEPT, or exit 1 with
        # a REJECT line. A crash, an abort or any other exit is a parser defect, never a
        # refusal (the hostile corpus exists to catch exactly those).
        if res.returncode == NATIVE_ACCEPT_EXIT and res.stdout.startswith("ACCEPT: "):
            return True, res.stdout.strip()
        if res.returncode == NATIVE_REJECT_EXIT and res.stdout.startswith("REJECT: "):
            return False, res.stdout.strip()
        self.fail(f"native parser neither accepted nor refused {manifest_path.name} "
                  f"(exit {res.returncode}):\nstdout: {res.stdout}\nstderr: {res.stderr}")

    @staticmethod
    def _validate_python(manifest_path: Path) -> dict:
        validated: dict = title_manifest.validate_manifest(title_manifest.load_manifest(manifest_path))
        return validated

    def _run_python(self, manifest_path: Path) -> tuple[bool, str]:
        # Only the parser's own refusal counts as a rejection; a TypeError, KeyError or other
        # crash propagates and fails the test instead of passing as "rejected".
        try:
            val = self._validate_python(manifest_path)
            return True, f"ACCEPT: id={val['id']}"
        except title_manifest.TitleManifestError as exc:
            return False, f"REJECT: {exc}"

    @staticmethod
    def _native_fields(c_out: str) -> dict:
        """The fields the native harness printed for an accepted manifest."""
        lines = c_out.splitlines()
        head = re.fullmatch(
            r"ACCEPT: id=(\S*) entry=0x([0-9a-f]{8}) base=0x([0-9a-f]{8}) modules=(\d+) "
            r"disc_id=(\S*)", lines[0])
        if head is None:
            raise AssertionError(f"unexpected native ACCEPT line: {lines[0]!r}")
        name_hex = [ln.split("=", 1)[1] for ln in lines if ln.startswith("DISPLAY_NAME_HEX=")]
        modules = []
        for ln in lines:
            match = re.fullmatch(r"MODULE: name=(.*) load_address=0x([0-9a-f]{8}) required=([01])", ln)
            if match:
                modules.append((match.group(1), int(match.group(2), 16), match.group(3) == "1"))
        if len(name_hex) != 1 or len(modules) != int(head.group(4)):
            raise AssertionError(f"native harness output is incomplete:\n{c_out}")
        return {
            "id": head.group(1),
            "entry": int(head.group(2), 16),
            "base": int(head.group(3), 16),
            "disc_id": head.group(5),
            "display_name_hex": name_hex[0],
            "modules": modules,
        }

    @staticmethod
    def _python_fields(val: dict) -> dict:
        """The same fields from title_manifest.validate_manifest's result."""
        return {
            "id": val["id"],
            "entry": val["executable"]["entry"],
            "base": val["executable"]["base"],
            "disc_id": val["disc"]["id"] if "disc" in val else "none",
            "display_name_hex": val["display_name"].encode("utf-8").hex(),
            # A runtime-placed module has no manifest address; the native table holds 0.
            "modules": [(m["name"], m.get("load_address", 0), m["required"]) for m in val["modules"]],
        }

    def test_public_manifests_parity(self):
        """All *tracked* public manifests must be accepted by both parsers.

        Enumerating the directory instead of the git index would let a
        developer's ignored private manifest (hst-ucus98701.json) enter the
        parity sweep and change this test's result (#335).
        """
        manifest_files = test_public_title_isolation.tracked_titles()
        self.assertGreater(len(manifest_files), 0, "Expected at least 1 public manifest")

        for mf in manifest_files:
            py_ok, py_out = self._run_python(mf)
            c_ok, c_out = self._run_native(mf, allow_override=True)
            self.assertTrue(py_ok, f"Python rejected valid manifest {mf.name}: {py_out}")
            self.assertTrue(c_ok, f"Native rejected valid manifest {mf.name}: {c_out}")

            # Verify identical extracted identity, entry, base and modules, field by field.
            raw = json.loads(mf.read_text(encoding="utf-8"))
            self.assertIn(f"id={raw['id']}", c_out)
            self.assertEqual(self._native_fields(c_out),
                             self._python_fields(self._validate_python(mf)),
                             f"parsers disagree on the fields of {mf.name}")

    def test_retired_libfont_readiness_binding_has_named_native_migration_error(self):
        manifest = json.loads((ROOT / "assets" / "titles" / "synthetic.json").read_text(encoding="utf-8"))
        manifest.setdefault("runtime_bindings", {"schema_version": 1})
        manifest["runtime_bindings"]["libfont_ready_flag_addr"] = 0x08905000
        with tempfile.TemporaryDirectory() as tmpdir:
            path = Path(tmpdir) / "legacy-libfont-ready.json"
            path.write_text(json.dumps(manifest), encoding="utf-8")
            py_ok, py_output = self._run_python(path)
            c_ok, c_output = self._run_native(path)
        for accepted, output, parser in (
            (py_ok, py_output, "Python"),
            (c_ok, c_output, "native"),
        ):
            self.assertFalse(accepted, f"{parser} parser accepted a retired readiness binding")
            self.assertIn("LIBFONT_READY_FLAG_RETIRED", output)
            self.assertIn("host readiness injection is not supported yet", output)
            self.assertNotIn("#", output)

    def test_retired_hle_assist_bindings_have_named_native_migration_error(self):
        retired = {
            "frame_ready_latch_addr": 0x08905004,
            "display_bringup": {"malloc_entry": 0x08901000},
            "runtime_sync": {"config_base": 0x08903000},
        }
        for field, value in retired.items():
            with self.subTest(field=field):
                manifest = json.loads((ROOT / "assets" / "titles" / "synthetic.json").read_text(encoding="utf-8"))
                manifest.setdefault("runtime_bindings", {"schema_version": 1})
                manifest["runtime_bindings"][field] = value
                with tempfile.TemporaryDirectory() as tmpdir:
                    path = Path(tmpdir) / f"legacy-{field}.json"
                    path.write_text(json.dumps(manifest), encoding="utf-8")
                    py_ok, py_output = self._run_python(path)
                    c_ok, c_output = self._run_native(path)
                for accepted, output, parser in (
                    (py_ok, py_output, "Python"),
                    (c_ok, c_output, "native"),
                ):
                    self.assertFalse(accepted, f"{parser} parser accepted retired {field}")
                    self.assertIn("HLE_TITLE_ASSIST_RETIRED", output)
                    self.assertIn(field, output)
                    self.assertNotIn("#", output)

    def test_retired_callback_terminators_have_named_native_migration_error(self):
        manifest = json.loads((ROOT / "assets" / "titles" / "synthetic.json").read_text(encoding="utf-8"))
        manifest["runtime_bindings"]["callback_terminators"] = [
            {"sentinel": 0xFFFFFFFF, "pc": 0x08906000, "ra": 0x08906100}]
        with tempfile.TemporaryDirectory() as tmpdir:
            path = Path(tmpdir) / "legacy-callback-terminators.json"
            path.write_text(json.dumps(manifest), encoding="utf-8")
            py_ok, py_output = self._run_python(path)
            c_ok, c_output = self._run_native(path)
        for accepted, output, parser in (
            (py_ok, py_output, "Python"),
            (c_ok, c_output, "native"),
        ):
            self.assertFalse(accepted, f"{parser} parser accepted retired callback_terminators")
            self.assertIn("CALLBACK_TERMINATOR_RETIRED: the runtime no longer reports a "
                          "dispatch target as a completed walk", output)
            self.assertIn("callback_terminators", output)
            self.assertNotIn("#", output)

    def test_loose_root_bindings_and_failures_have_native_python_parity(self):
        base = json.loads((ROOT / "assets" / "titles" / "synthetic.json").read_text(encoding="utf-8"))
        base["filesystem"]["loose_content_roots"] = [
            {"root": "second", "mount": "data", "precedence": 20,
             "skip_primary_root": False},
            {"root": "first", "mount": "data", "precedence": 10,
             "skip_primary_root": False, "exclude": ["packed", "module"]},
        ]
        with tempfile.TemporaryDirectory() as temp_dir:
            path = Path(temp_dir) / "roots.json"
            path.write_text(json.dumps(base), encoding="utf-8")
            py_ok, _ = self._run_python(path)
            c_ok, _ = self._run_native(path, allow_override=True)
            self.assertTrue(py_ok)
            self.assertTrue(c_ok)

            failures = [
                ([{"root": "../outside", "mount": "", "precedence": 1}], "root"),
                ([{"root": "same", "mount": "", "precedence": 1},
                  {"root": "SAME", "mount": "other", "precedence": 2}], "duplicate"),
                ([{"root": "parent", "mount": "", "precedence": 1},
                  {"root": "parent/child", "mount": "", "precedence": 2}], "overlap"),
                ([{"root": "one", "mount": "", "precedence": 1},
                  {"root": "two", "mount": "", "precedence": 1}], "precedence"),
                ([{"root": "one", "mount": "", "precedence": 1, "guess": True}], "unknown"),
                ([{"root": "one", "mount": "", "precedence": 1,
                   "skip_primary_root": True}], "skip_primary_root"),
                ([{"root": ".", "mount": "", "precedence": 1,
                   "skip_primary_root": False}], "skip_primary_root"),
                ([{"root": "one", "mount": "", "precedence": 1,
                   "exclude": ["../escape"]}], "exclude"),
            ]
            for roots, _reason in failures:
                with self.subTest(roots=roots):
                    bad = json.loads(json.dumps(base))
                    bad["filesystem"]["loose_content_roots"] = roots
                    path.write_text(json.dumps(bad), encoding="utf-8")
                    py_ok, py_out = self._run_python(path)
                    c_ok, c_out = self._run_native(path, allow_override=True)
                    self.assertFalse(py_ok, py_out)
                    self.assertFalse(c_ok, c_out)
                    self.assertIn("filesystem.loose_content_roots", py_out)
                    self.assertIn("filesystem.loose_content_roots", c_out)

    def test_load_address_evidence_parity(self):
        """#5740: both parsers allow the four classes on the main executable, and refuse
        documented-psp-default, its own default load address, on a module, as the schema does."""
        base = json.loads((ROOT / "assets" / "titles" / "synthetic.json").read_text(encoding="utf-8"))
        schema = json.loads((ROOT / "assets" / "title_manifest.schema.json").read_text(encoding="utf-8"))
        classes = ("measured-hw", "measured-ppsspp", "provisional", "documented-psp-default")
        self.assertEqual(
            tuple(schema["$defs"]["executable"]["properties"]["load_address_evidence"]["enum"]), classes)
        for where, allowed in (("executable", classes), ("module", classes[:3])):
            self.assertEqual(
                tuple(schema["$defs"][where]["properties"]["load_address_evidence"]["enum"]), allowed)
            field = "$.executable" if where == "executable" else "$.modules[0]"
            for evidence in (*classes, "trust-me"):
                with self.subTest(where=where, evidence=evidence), tempfile.TemporaryDirectory() as tmpdir:
                    manifest = json.loads(json.dumps(base))
                    if where == "executable":
                        manifest["executable"].update(load_address=manifest["executable"]["base"],
                                                      load_address_evidence=evidence)
                    else:
                        manifest["modules"][0]["load_address_evidence"] = evidence
                    path = Path(tmpdir) / "evidence.json"
                    path.write_text(json.dumps(manifest), encoding="utf-8")
                    py_ok, py_out = self._run_python(path)
                    c_ok, c_out = self._run_native(path, allow_override=True)
                    self.assertEqual((py_ok, c_ok), (evidence in allowed,) * 2, f"{py_out} / {c_out}")
                    if evidence not in allowed:
                        for output in (py_out, c_out):
                            self.assertIn(f"{field}.load_address_evidence: unsupported evidence class", output)
                        self.assertIn("allowed: " + ", ".join(allowed), c_out)

    def test_title_tweaks(self):
        # Issue 4964 and Enhancement Contract 10.1. One corpus for both readers.
        base = json.loads((ROOT / "assets/titles/synthetic.json").read_text(encoding="utf-8"))
        row = {"id": "bright_dot", "title": "Bright dot", "description": "Light the dot."}
        eight = [dict(row, id=f"dot{i}") for i in range(8)]
        valid = [[], [row], eight, [dict(row, id="a" * 15, title="x" * 48, description="y" * 160)]]
        invalid = [None, True, {}, "on", [1], [{}], [row, row], [*eight, row],
                   [dict(row, default=False)], [dict(row, default=True)], [dict(row, extra=1)]]
        for key in row:
            invalid.extend([[dict(row, **{key: value})] for value in
                            (None, [], 1, True, "", " x", "x ", "a\nb", "a\0b", "a\x7fb", "a\u202eb", "x" * 10240)])
        source = (ROOT / "src/rt/ace.c").read_text(encoding="utf-8")
        keys = re.findall(r'\{"(\w+)", ACE_KEY_', source)
        self.assertIn("tier", keys)
        invalid.extend([[dict(row, id=name)] for name in
                        (*keys, "tweaks", "1x", "UP", "a,b", "x;y", "a=b", "x" * 16)])
        invalid.extend([[dict(row, title="x" * 49)], [dict(row, description="x" * 161)]])
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "tweaks.json"
            for expected, cases in ((True, valid), (False, invalid)):
                for index, tweaks in enumerate(cases):
                    with self.subTest(expected=expected, index=index):
                        path.write_text(json.dumps(dict(base, tweaks=tweaks)), encoding="utf-8")
                        py, why = self._run_python(path)
                        native, detail = self._run_native(path, allow_override=True)
                        self.assertEqual((py, native), (expected, expected), f"{why} / {detail}")

    def test_input_dead_zone_accepts_and_rejects_with_native_python_parity(self):
        base = json.loads((ROOT / "assets" / "titles" / "synthetic.json").read_text(encoding="utf-8"))
        base["input"] = {"analog_dead_zone": {"shape": "square", "counts": 64}}
        with tempfile.TemporaryDirectory() as temp_dir:
            path = Path(temp_dir) / "input.json"
            for counts in (1, 64, 126):
                with self.subTest(counts=counts):
                    good = json.loads(json.dumps(base))
                    good["input"]["analog_dead_zone"]["counts"] = counts
                    path.write_text(json.dumps(good), encoding="utf-8")
                    py_ok, py_out = self._run_python(path)
                    c_ok, c_out = self._run_native(path, allow_override=True)
                    self.assertTrue(py_ok, py_out)
                    self.assertTrue(c_ok, c_out)
            failures = [
                "not an object",
                {},
                {"analog_dead_zone": {"shape": "round", "counts": 64}},
                {"analog_dead_zone": {"shape": "square", "counts": 0}},
                {"analog_dead_zone": {"shape": "square", "counts": 127}},
                {"analog_dead_zone": {"shape": "square", "counts": 64.5}},
                {"analog_dead_zone": {"shape": "square", "counts": "64"}},
                {"analog_dead_zone": {"shape": "square", "counts": True}},
                {"analog_dead_zone": {"shape": "square"}},
                {"analog_dead_zone": {"shape": "square", "counts": 64, "extra": 1}},
                {"analog_dead_zone": {"shape": "square", "counts": 64}, "extra": 1},
            ]
            for block in failures:
                with self.subTest(block=block):
                    bad = json.loads(json.dumps(base))
                    bad["input"] = block
                    path.write_text(json.dumps(bad), encoding="utf-8")
                    py_ok, py_out = self._run_python(path)
                    c_ok, c_out = self._run_native(path, allow_override=True)
                    self.assertFalse(py_ok, py_out)
                    self.assertFalse(c_ok, c_out)
                    self.assertIn("input", py_out)
                    self.assertIn("input", c_out)

    def test_python_and_nk_launch_encode_identical_loose_root_bytes(self):
        manifest = json.loads(
            (ROOT / "assets" / "titles" / "synthetic.json").read_text(encoding="utf-8")
        )
        manifest["id"] = "loose-encoder-parity-v1"
        manifest["game_name"] = "loose-encoder-parity"
        manifest["display_name"] = "Loose Encoder Parity"
        manifest["filesystem"]["data_root"] = "content/archive"
        manifest["filesystem"]["memory_stick_root"] = "save"
        manifest["filesystem"]["loose_content_roots"] = [
            {"root": "assets_a", "mount": "", "precedence": 10,
             "exclude": ["packed", "module"]},
            {"root": "assets_b", "mount": "data", "precedence": 20,
             "skip_primary_root": False},
        ]
        validated = title_manifest.validate_manifest(manifest)

        with tempfile.TemporaryDirectory(prefix="nk_loose_encoder_") as temporary:
            base = Path(temporary)
            data_root = base / "content" / "archive"
            data_root.mkdir(parents=True)
            (data_root.parent / "assets_a" / "packed").mkdir(parents=True)
            (data_root.parent / "assets_a" / "module").mkdir()
            (data_root.parent / "assets_b").mkdir()
            manifest_path = base / "manifest.json"
            manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
            output_path = base / "native-transport.bin"
            result = subprocess.run(
                [str(self.native_exe), "--launch-loose-roots", str(manifest_path),
                 str(base), manifest["id"], str(output_path)],
                capture_output=True,
                check=False,
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

            native_bytes = output_path.read_bytes()
            python_bytes = title_manifest.encode_loose_content_roots(
                validated, data_root.resolve()
            ).encode("utf-8")
            self.assertEqual(native_bytes, python_bytes)

            manifest["filesystem"]["loose_content_roots"] = [{
                "root": ".", "mount": "", "precedence": 10,
                "skip_primary_root": True, "exclude": ["packed", "module"],
            }]
            validated = title_manifest.validate_manifest(manifest)
            (data_root.parent / "packed").mkdir()
            (data_root.parent / "module").mkdir()
            manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
            result = subprocess.run(
                [str(self.native_exe), "--launch-loose-roots", str(manifest_path),
                 str(base), manifest["id"], str(output_path)],
                capture_output=True,
                check=False,
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            native_bytes = output_path.read_bytes()
            python_bytes = title_manifest.encode_loose_content_roots(
                validated, data_root.resolve()
            ).encode("utf-8")
            self.assertEqual(native_bytes, python_bytes)

    def test_missing_required_fields_parity(self):
        """Both parsers must reject manifests missing required schema fields."""
        required = [
            "schema_version", "id", "display_name", "kind", "executable",
            "modules", "filesystem", "hle_profile", "feature_requirements",
            "verification_profile"
        ]

        valid_base = {
            "schema_version": 1,
            "id": "parity-synth",
            "display_name": "Parity Synthetic",
            "kind": "synthetic",
            "executable": {"base": 0, "entry": 142606336},
            "modules": [{"name": "boot.prx"}],
            "filesystem": {"data_root": "data", "memory_stick_root": "ms"},
            "hle_profile": "standard",
            "feature_requirements": ["allegrex"],
            "verification_profile": "smoke"
        }

        with tempfile.TemporaryDirectory() as tmpdir:
            tmppath = Path(tmpdir)
            for req in required:
                bad = dict(valid_base)
                del bad[req]
                mf = tmppath / f"missing_{req}.json"
                mf.write_text(json.dumps(bad), encoding="utf-8")

                py_ok, _ = self._run_python(mf)
                c_ok, _ = self._run_native(mf)
                self.assertFalse(py_ok, f"Python should reject missing {req}")
                self.assertFalse(c_ok, f"Native should reject missing {req}")

    def test_local_compatibility_record_flag_parity(self):
        manifest = json.loads(
            (ROOT / "assets" / "titles" / "synthetic.json").read_text(encoding="utf-8")
        )
        manifest["kind"] = "retail"
        manifest.pop("profile_zero", None)
        manifest["disc"] = {
            "id": "TEST00001", "region": "OTHER", "revision_policy": "exact-disc-id",
            "require_local_compatibility_record": True,
        }
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "revision-policy.json"
            path.write_text(json.dumps(manifest), encoding="utf-8")
            py_ok, py_message = self._run_python(path)
            c_ok, c_message = self._run_native(path, allow_override=True)
            self.assertTrue(py_ok, py_message)
            self.assertTrue(c_ok, c_message)

            manifest["disc"]["require_local_compatibility_record"] = "true"
            path.write_text(json.dumps(manifest), encoding="utf-8")
            py_ok, py_message = self._run_python(path)
            c_ok, c_message = self._run_native(path, allow_override=True)
            self.assertFalse(py_ok, py_message)
            self.assertFalse(c_ok, c_message)
            self.assertIn("boolean", py_message)
            self.assertIn("boolean", c_message)

    def test_disc_builds_parity(self):
        """disc.builds (#2140): both parsers accept a valid list and refuse every malformed one alike."""
        manifest = json.loads(
            (ROOT / "assets" / "titles" / "synthetic.json").read_text(encoding="utf-8")
        )
        manifest["kind"] = "retail"
        manifest.pop("profile_zero", None)
        good = {
            "executable_sha256": "a" * 64, "status": "supported", "label": "DISC_VERSION 1.00",
        }
        bad_cases = {
            "uppercase digest": [dict(good, executable_sha256="A" * 64)],
            "short digest": [dict(good, executable_sha256="a" * 63)],
            "non-hex digest": [dict(good, executable_sha256="g" * 64)],
            "unknown status": [dict(good, status="mostly-fine")],
            "known-bad without reason": [dict(good, status="known-bad")],
            "empty label": [dict(good, label="")],
            "non-ASCII label": [dict(good, label="v1.00 é")],
            "unknown field": [dict(good, extra=1)],
            "duplicate digest": [good, dict(good, label="again")],
            "empty list": [],
            "too many": [dict(good, executable_sha256=f"{i:064x}") for i in range(17)],
            "not a list": dict(good),
        }
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "builds.json"

            def verdict(builds):
                manifest["disc"] = {
                    "id": "TEST00001", "region": "OTHER",
                    "revision_policy": "exact-disc-id", "builds": builds,
                }
                path.write_text(json.dumps(manifest), encoding="utf-8")
                return self._run_python(path), self._run_native(path, allow_override=True)

            valid = [
                good,
                dict(good, executable_sha256="b" * 64, status="experimental", label="APP_VER 1.01"),
                dict(good, executable_sha256="c" * 64, status="known-bad", label="patched",
                     reason="A patched executable; its addresses differ."),
            ]
            (py_ok, py_message), (c_ok, c_message) = verdict(valid)
            self.assertTrue(py_ok, py_message)
            self.assertTrue(c_ok, c_message)
            for label, builds in bad_cases.items():
                (py_ok, py_message), (c_ok, c_message) = verdict(builds)
                self.assertFalse(py_ok, f"Python accepted {label}: {py_message}")
                self.assertFalse(c_ok, f"Native accepted {label}: {c_message}")

    def test_build_identity_native_matches_python(self):
        """The native identifier names the build a disc holds as the Python prep engine does (#2140)."""
        import hashlib

        from nk_core.prep_engine import identify_build_in
        from test_iso_parity import build_plain_mips_elf, create_test_iso_with_executables

        elf = build_plain_mips_elf()
        digest = hashlib.sha256(elf).hexdigest()
        manifest = json.loads(
            (ROOT / "assets" / "titles" / "synthetic.json").read_text(encoding="utf-8")
        )
        manifest["kind"] = "retail"
        manifest.pop("profile_zero", None)
        listed = {"executable_sha256": digest, "status": "supported", "label": "DISC_VERSION 1.00"}
        other = {"executable_sha256": "1" * 64, "status": "supported", "label": "DISC_VERSION 1.01"}
        bad = {"executable_sha256": digest, "status": "known-bad", "label": "patched copy",
               "reason": "A patched executable; its addresses differ."}
        cases = [
            ("untracked", None, "", ""),
            ("supported", [listed], "DISC_VERSION 1.00", "(supported)"),
            ("experimental", [dict(listed, status="experimental")], "DISC_VERSION 1.00", "(experimental)"),
            ("known-bad", [bad], "patched copy", "addresses differ"),
            ("unlisted", [other], "", "Supported build: DISC_VERSION 1.01"),
        ]
        with tempfile.TemporaryDirectory() as temporary:
            iso = Path(temporary) / "disc.iso"
            create_test_iso_with_executables(iso, elf, disc_id="TEST00001")
            path = Path(temporary) / "builds.json"
            for want, builds, label, fragment in cases:
                disc = {"id": "TEST00001", "region": "OTHER", "revision_policy": "exact-disc-id"}
                if builds is not None:
                    disc["builds"] = builds
                manifest["disc"] = disc
                path.write_text(json.dumps(manifest), encoding="utf-8")
                result = subprocess.run(
                    [str(self.native_exe), "--identify-build", str(path), str(iso), "EBOOT.BIN"],
                    capture_output=True, text=True,
                )
                self.assertEqual(result.returncode, 0, f"{want}: {result.stdout}{result.stderr}")
                status, found_label, sha, text = result.stdout.strip().split("|", 3)
                self.assertEqual(status, want)
                self.assertEqual(found_label, label)
                self.assertIn(fragment, text)
                if builds is not None:
                    self.assertEqual(sha, digest)
                    self.assertEqual(identify_build_in(builds, "EBOOT.BIN", sha)["status"],
                                     "supported" if want == "supported" else
                                     "experimental" if want == "experimental" else
                                     "known-bad" if want == "known-bad" else "unlisted")

    def test_build_identity_size_limit_native_matches_python(self):
        """Review S2: both Python and native build identification refuse an executable over the bound.

        A 512 MiB synthetic ISO fixture is impractical in unit tests; the bound is
        made injectable on both sides (the C test build defines NK_TITLE_MANIFEST_MAX_EXECUTABLE_BYTES
        via -D on the compiler line, and the Python test patches tools.nk_core.iso_inspect.MAX_EXECUTABLE_BYTES).
        An executable at the bound is still hashed by both legs, while an executable
        just over the bound is refused by both legs as unlisted.
        """
        import hashlib
        import nk_core.iso_inspect as iso_inspect
        from nk_core.prep_engine import identify_build_in
        from test_iso_parity import build_plain_mips_elf, create_test_iso_with_executables

        elf = build_plain_mips_elf()
        bound = self.test_max_executable_bytes
        self.assertGreater(bound, len(elf))

        manifest_template = json.loads(
            (ROOT / "assets" / "titles" / "synthetic.json").read_text(encoding="utf-8")
        )
        manifest_template["kind"] = "retail"
        manifest_template.pop("profile_zero", None)

        orig_max = iso_inspect.MAX_EXECUTABLE_BYTES
        try:
            iso_inspect.MAX_EXECUTABLE_BYTES = bound
            with tempfile.TemporaryDirectory() as temporary:
                temp_dir = Path(temporary)
                # Case 1: Exactly at the bound (should be hashed by both legs)
                exact_payload = elf + b"\0" * (bound - len(elf))
                exact_digest = hashlib.sha256(exact_payload).hexdigest()
                exact_iso = temp_dir / "exact.iso"
                create_test_iso_with_executables(exact_iso, exact_payload, disc_id="TEST00001")

                exact_manifest_path = temp_dir / "exact.json"
                exact_manifest = dict(manifest_template)
                exact_manifest["disc"] = {
                    "id": "TEST00001",
                    "region": "OTHER",
                    "revision_policy": "exact-disc-id",
                    "builds": [{"executable_sha256": exact_digest, "status": "supported", "label": "EXACT_BOUND"}],
                }
                exact_manifest_path.write_text(json.dumps(exact_manifest), encoding="utf-8")

                # Python leg at bound
                py_hash_exact = iso_inspect.iso_executable_sha256(exact_iso, "EBOOT.BIN")
                self.assertEqual(py_hash_exact, exact_digest)
                py_id_exact = identify_build_in(exact_manifest["disc"]["builds"], "EBOOT.BIN", py_hash_exact)
                self.assertEqual(py_id_exact["status"], "supported")
                self.assertEqual(py_id_exact["executable_sha256"], exact_digest)

                # Native leg at bound
                res_exact = subprocess.run(
                    [str(self.native_exe), "--identify-build", str(exact_manifest_path), str(exact_iso), "EBOOT.BIN"],
                    capture_output=True, text=True,
                )
                self.assertEqual(res_exact.returncode, 0, f"Native identify failed at bound: {res_exact.stderr}")
                status_exact, label_exact, sha_exact, _ = res_exact.stdout.strip().split("|", 3)
                self.assertEqual(status_exact, "supported")
                self.assertEqual(label_exact, "EXACT_BOUND")
                self.assertEqual(sha_exact, exact_digest)

                # Case 2: Just over the bound (should be refused by both legs)
                over_payload = elf + b"\0" * (bound + 1 - len(elf))
                over_digest = hashlib.sha256(over_payload).hexdigest()
                over_iso = temp_dir / "over.iso"
                create_test_iso_with_executables(over_iso, over_payload, disc_id="TEST00001")

                over_manifest_path = temp_dir / "over.json"
                over_manifest = dict(manifest_template)
                over_manifest["disc"] = {
                    "id": "TEST00001",
                    "region": "OTHER",
                    "revision_policy": "exact-disc-id",
                    "builds": [{"executable_sha256": over_digest, "status": "supported", "label": "OVER_BOUND"}],
                }
                over_manifest_path.write_text(json.dumps(over_manifest), encoding="utf-8")

                # Python leg over bound
                py_hash_over = iso_inspect.iso_executable_sha256(over_iso, "EBOOT.BIN")
                self.assertIsNone(py_hash_over)
                py_id_over = identify_build_in(over_manifest["disc"]["builds"], "EBOOT.BIN", py_hash_over)
                self.assertEqual(py_id_over["status"], "unlisted")
                self.assertEqual(py_id_over["executable_sha256"], "")

                # Native leg over bound
                res_over = subprocess.run(
                    [str(self.native_exe), "--identify-build", str(over_manifest_path), str(over_iso), "EBOOT.BIN"],
                    capture_output=True, text=True,
                )
                self.assertEqual(res_over.returncode, 0, f"Native identify failed over bound: {res_over.stderr}")
                status_over, label_over, sha_over, _ = res_over.stdout.strip().split("|", 3)
                self.assertEqual(status_over, "unlisted")
                self.assertEqual(label_over, "")
                self.assertEqual(sha_over, "")
        finally:
            iso_inspect.MAX_EXECUTABLE_BYTES = orig_max

    def test_hostile_mutations_parity(self):
        """Both parsers must fail closed on hostile mutations."""
        valid_json = {
            "schema_version": 1,
            "id": "parity-synth",
            "display_name": "Parity Synthetic",
            "kind": "synthetic",
            "executable": {
                "base": 0,
                "entry": 142606336,
                "bss_metadata_source": "elf",
                "extra_executable_spans": [],
            },
            "modules": [
                {
                    "name": "boot.prx",
                    "load_address": 146800640,
                    "required": True,
                    "role": "guest-prx",
                }
            ],
            "filesystem": {
                "data_root": "data",
                "memory_stick_root": "ms",
                "device_prefixes": ["host0:"],
            },
            "hle_profile": "standard",
            "feature_requirements": ["allegrex"],
            "verification_profile": "smoke",
        }

        # Verify base is truly valid in both parsers
        with tempfile.TemporaryDirectory() as tmpdir:
            base_mf = Path(tmpdir) / "base.json"
            base_mf.write_text(json.dumps(valid_json), encoding="utf-8")
            py_base_ok, py_msg = self._run_python(base_mf)
            c_base_ok, c_msg = self._run_native(base_mf)
            self.assertTrue(py_base_ok, f"Python rejected base valid_json: {py_msg}")
            self.assertTrue(c_base_ok, f"Native rejected base valid_json: {c_msg}")
            # A display_name of 128 characters is accepted by both, though it is 384 UTF-8
            # bytes: the limit counts characters (audit 2026-11-17).
            wide = json.loads(json.dumps(valid_json))
            wide["display_name"] = "\u65e5" * 128
            wide_mf = Path(tmpdir) / "wide.json"
            wide_mf.write_text(json.dumps(wide, ensure_ascii=False), encoding="utf-8")
            py_wide_ok, py_msg = self._run_python(wide_mf)
            c_wide_ok, c_msg = self._run_native(wide_mf)
            self.assertTrue(py_wide_ok, f"Python rejected a 128-character display_name: {py_msg}")
            self.assertTrue(c_wide_ok, f"Native rejected a 128-character display_name: {c_msg}")
            # A title id of 63 characters, the player's title_id limit, is accepted by both
            # (a 64-character one is a hostile mutation below; audit 2026-11-17).
            longest = json.loads(json.dumps(valid_json))
            longest["id"] = "t" * 63
            longest_mf = Path(tmpdir) / "longest_id.json"
            longest_mf.write_text(json.dumps(longest), encoding="utf-8")
            py_long_ok, py_msg = self._run_python(longest_mf)
            c_long_ok, c_msg = self._run_native(longest_mf)
            self.assertTrue(py_long_ok, f"Python rejected a 63-character id: {py_msg}")
            self.assertTrue(c_long_ok, f"Native rejected a 63-character id: {c_msg}")

        mutations = [
            # 1. Unknown field
            (lambda d: d.update({"evil_extra_field": 123}), "unknown field"),
            # 2. Wrong schema version
            (lambda d: d.update({"schema_version": 99}), "bad schema version"),
            # 3. Wrong schema version type
            (lambda d: d.update({"schema_version": "1"}), "string schema version"),
            # 4. Negative executable entry
            (lambda d: d["executable"].update({"entry": -1}), "negative entry"),
            # 5. Overflow executable entry
            (lambda d: d["executable"].update({"entry": 0x100000000}), "overflow entry"),
            # 6. Malformed hex
            (lambda d: d["executable"].update({"entry": "0xNOT_A_HEX"}), "malformed hex"),
            # 7. The retired dispatch-alias collection (#363), well formed
            (lambda d: d.update({"runtime_bindings": {"schema_version": 1, "dispatch_aliases": [{"from": 0x08802000, "to": 0x08801000}]}}), "retired dispatch aliases"),
            # 8. Duplicate module name, at a distinct valid user-RAM base so only the
            #    case-insensitive name check can refuse it (checked by message below).
            (lambda d: d["modules"].append({"name": "BOOT.PRX", "load_address": 0x08C10000, "required": True, "role": "guest-prx"}), "duplicate module"),
            # 9. Duplicate feature requirement
            (lambda d: d["feature_requirements"].append("allegrex"), "duplicate feature"),
            # 10. Non-retail kind with disc object
            (lambda d: d.update({"disc": {"id": "UCUS98701", "region": "NA", "revision_policy": "exact-disc-id"}}), "non-retail with disc"),
            # 11. Retail kind without disc object
            (lambda d: d.update({"kind": "retail"}), "retail without disc"),
            # 12. Fractional schema version
            (lambda d: d.update({"schema_version": 1.5}), "float schema version"),
            # 13. Uppercase identifier
            (lambda d: d.update({"id": "UPPERCASE_INVALID"}), "uppercase identifier"),
            # 14. Repeated path separator (strtok would otherwise collapse it)
            (lambda d: d["filesystem"].update({"data_root": "data//nested"}), "repeated data-root separator"),
            # 15. Trailing path separator (strtok would otherwise discard it)
            (lambda d: d["filesystem"].update({"data_root": "data/"}), "trailing data-root separator"),
            # 16. Repeated memory-stick separator
            (lambda d: d["filesystem"].update({"memory_stick_root": "ms//nested"}), "repeated memory-stick separator"),
            # 17. Trailing memory-stick separator
            (lambda d: d["filesystem"].update({"memory_stick_root": "ms/"}), "trailing memory-stick separator"),
            # 18. Repeated optional module-directory separator
            (lambda d: d["filesystem"].update({"module_dir": "modules//nested"}), "repeated module-directory separator"),
            # 19. Trailing optional PSP-header separator
            (lambda d: d["filesystem"].update({"psp_header": "boot/"}), "trailing PSP-header separator"),
            # 20. Repeated optional disc-image separator
            (lambda d: d["filesystem"].update({"disc_image": "disc//image.iso"}), "repeated disc-image separator"),
            # 21. Declared executable keeps the Make-safe component rule
            (lambda d: d["filesystem"].update({"executable": "game dir/EBOOT.elf"}), "executable with space"),
            # 22. Disc image may not climb out of the working directory
            (lambda d: d["filesystem"].update({"disc_image": "../disc.iso"}), "disc-image parent component"),
            # 23. Disc image rejects Windows-forbidden characters
            (lambda d: d["filesystem"].update({"disc_image": "bad|name.iso"}), "disc-image forbidden character"),
            # 24. Disc image rejects control characters
            (lambda d: d["filesystem"].update({"disc_image": "bad\x01name.iso"}), "disc-image control character"),
            # 25. Disc image rejects a leading space and a trailing dot
            (lambda d: d["filesystem"].update({"disc_image": " lead/trail."}), "disc-image leading space"),
            # 26. Disc image rejects reserved Windows device names
            (lambda d: d["filesystem"].update({"disc_image": "CON .iso"}), "disc-image reserved name"),
            # 26b. Superscript COM/LPT device names are reserved too (audit 2026-11-17)
            (lambda d: d["filesystem"].update({"disc_image": "COM¹.iso"}), "disc-image superscript COM device"),
            (lambda d: d["filesystem"].update({"disc_image": "dumps/lpt² .iso"}), "disc-image superscript LPT device"),
            (lambda d: d["filesystem"].update({"disc_image": "CONIN$.iso"}), "disc-image console device"),
            # 27. A well-formed hex string is still not an integer address (audit 2026-11-17)
            (lambda d: d["executable"].update({"entry": "0x08804000"}), "well-formed hex string entry"),
            # 28. display_name with a leading space
            (lambda d: d.update({"display_name": " Leading space"}), "display_name leading space"),
            # 29. display_name with a control character
            (lambda d: d.update({"display_name": "Line\nbreak"}), "display_name control character"),
            # 30. display_name over 128 characters
            (lambda d: d.update({"display_name": "\u65e5" * 129}), "display_name 129 characters"),
            # 31. A title id longer than the player's 63-character title_id buffers
            (lambda d: d.update({"id": "t" * 64}), "id of 64 characters"),
        ]

        with tempfile.TemporaryDirectory() as tmpdir:
            tmppath = Path(tmpdir)
            for idx, (mut_fn, label) in enumerate(mutations):
                d = json.loads(json.dumps(valid_json))
                mut_fn(d)
                mf = tmppath / f"mut_{idx}.json"
                mf.write_text(json.dumps(d), encoding="utf-8")

                py_ok, py_err = self._run_python(mf)
                c_ok, c_err = self._run_native(mf)

                self.assertFalse(py_ok, f"Python accepted hostile mutation ({label}): {py_err}")
                self.assertFalse(c_ok, f"Native accepted hostile mutation ({label}): {c_err}")
                if label == "duplicate module":
                    for output in (py_err, c_err):
                        self.assertIn("duplicate module name under case-insensitive comparison",
                                      output)

    def test_runtime_placement_parity(self):
        """Both parsers accept a runtime-placed module without an address, up to the
        256-module discovery cap, and refuse every malformed placement alike."""
        def manifest(modules):
            return {
                "schema_version": 1, "id": "parity-placement", "display_name": "Placement",
                "kind": "synthetic",
                "executable": {"base": 0x08804000, "entry": 0x08804000,
                               "bss_metadata_source": "elf", "extra_executable_spans": []},
                "modules": modules,
                "filesystem": {"data_root": "data", "memory_stick_root": "ms",
                               "device_prefixes": ["host0:"]},
                "hle_profile": "standard", "feature_requirements": ["allegrex"],
                "verification_profile": "smoke",
            }

        def runtime(name, **extra):
            module = {"name": name, "required": True, "role": "guest-prx", "placement": "runtime",
                      "guest_path": f"disc0:/PSP_GAME/USRDIR/{name}"}
            module.update(extra)
            return module

        accepted = [
            ("runtime module", [runtime("level01.prx")]),
            ("fixed and runtime together", [
                runtime("level01.prx"),
                {"name": "libfont.prx", "load_address": 0x09EC7F00, "required": True,
                 "role": "guest-prx", "placement": "fixed"},
            ]),
            ("discovery cap", [runtime(f"o{i:03d}.prx") for i in range(256)]),
        ]
        refused = [
            ("runtime with address", [runtime("a.prx", load_address=0x08900000)]),
            ("runtime with evidence", [runtime("a.prx", load_address_evidence="provisional")]),
            ("runtime capability", [runtime("a.prx", role="hle-capability")]),
            ("unknown placement", [runtime("a.prx", placement="anywhere")]),
            ("fixed without address", [runtime("a.prx", placement="fixed")]),
            ("over the cap", [runtime(f"o{i:03d}.prx") for i in range(257)]),
        ]
        with tempfile.TemporaryDirectory() as tmpdir:
            for index, (label, modules) in enumerate(accepted + refused):
                path = Path(tmpdir) / f"placement_{index}.json"
                path.write_text(json.dumps(manifest(modules)), encoding="utf-8")
                py_ok, py_msg = self._run_python(path)
                c_ok, c_msg = self._run_native(path)
                expected = index < len(accepted)
                self.assertEqual(py_ok, expected, f"Python {label}: {py_msg}")
                self.assertEqual(c_ok, expected, f"Native {label}: {c_msg}")

    def test_null_revisions_and_guest_device_paths_parity(self):
        """#3653: both parsers refuse a null compatible_revisions under exact-disc-id, and a
        guest path whose slash does not follow the device's own colon."""
        base = json.loads((ROOT / "assets" / "titles" / "synthetic.json").read_text(encoding="utf-8"))
        base["id"] = "parity-3653"
        retail = json.loads(json.dumps(base))
        retail.pop("runtime_contract", None)
        retail.pop("profile_zero", None)
        retail.update(kind="retail", disc={
            "id": "ULUS99999", "region": "OTHER", "revision_policy": "exact-disc-id"})
        null_revisions = json.loads(json.dumps(retail))
        null_revisions["disc"]["compatible_revisions"] = None

        def with_path(guest_path):
            manifest = json.loads(json.dumps(retail))
            manifest["modules"] = [{**base["modules"][0], "guest_path": guest_path}]
            return manifest

        cases = (
            ("exact disc", retail, True, ""),
            ("null revisions", null_revisions, False, "compatible_revisions"),
            ("device path", with_path("disc0:/test.prx"), True, ""),
            ("colon before the slash", with_path("disc0:relative:/test.prx"), False, "guest_path"),
            ("unknown device", with_path("disc1:/test.prx"), False, "guest_path"),
        )
        with tempfile.TemporaryDirectory() as tmpdir:
            for label, manifest, accepted, field in cases:
                with self.subTest(label):
                    path = Path(tmpdir) / "manifest.json"
                    path.write_text(json.dumps(manifest), encoding="utf-8")
                    for ok, message in (self._run_native(path), self._run_python(path)):
                        self.assertEqual(ok, accepted, message)
                        self.assertIn(field, message)

    def test_a_folder_loads_the_same_titles_in_the_player_and_the_tools(self):
        """#3653: a later file with the title id of an earlier one replaces it, and both count
        toward the limit of eight. A disc that another title holds is still refused."""
        base = json.loads((ROOT / "assets" / "titles" / "synthetic.json").read_text(encoding="utf-8"))
        base.pop("runtime_contract", None)
        base.pop("profile_zero", None)
        discs = [f"ULUS9000{i}" for i in range(9)]
        nine = {f"m{i}.json": (f"local-{i}", discs[i]) for i in range(8)}
        folders = {
            "a copy takes a place": (
                {"m0 - Copy.json": ("local-0", discs[0]), **nine},
                {disc: f"local-{i}" for i, disc in enumerate(discs[:7])}),
            "the later file wins": (
                {"a.json": ("local-x", discs[0]), "b.json": ("local-x", discs[1])},
                {discs[1]: "local-x"}),
            "the replaced file's disc is free again": (
                {"a.json": ("local-x", discs[0]), "b.json": ("local-x", discs[1]),
                 "c.json": ("local-y", discs[0])},
                {discs[0]: "local-y", discs[1]: "local-x"}),
            "another title's disc": (
                {"a.json": ("local-x", discs[0]), "b.json": ("local-y", discs[1]),
                 "c.json": ("local-x", discs[1])},
                {discs[0]: "local-x", discs[1]: "local-y"}),
            "a built-in title": (
                {"a.json": ("synthetic-allegrex-v1", discs[0])}, {}),
        }
        for label, (files, expected) in folders.items():
            with self.subTest(label), tempfile.TemporaryDirectory() as tmpdir:
                for name, (title_id, disc) in files.items():
                    manifest = {**base, "id": title_id, "kind": "retail", "disc": {
                        "id": disc, "region": "OTHER", "revision_policy": "exact-disc-id"}}
                    (Path(tmpdir) / name).write_text(json.dumps(manifest), encoding="utf-8")
                native = subprocess.run([str(self.native_exe), "--load-dir", tmpdir, *discs],
                                        capture_output=True, text=True, check=True)
                found = dict(line.split("=", 1) for line in native.stdout.splitlines()[1:])
                self.assertEqual({disc: title for disc, title in found.items() if title},
                                 expected, native.stderr)
                registry = TitleRegistry(include_defaults=True)
                registry.load_local_manifests(Path(tmpdir))
                profiles = {disc: registry.lookup_by_disc_id(disc) for disc in discs}
                self.assertEqual({disc: profile.id for disc, profile in profiles.items() if profile},
                                 expected)

    def test_duplicate_json_keys_parity(self):
        """Both parsers must reject duplicate JSON object keys."""
        raw_dup_json = '{"schema_version": 1, "id": "foo", "id": "bar", "display_name": "T", "kind": "synthetic", "executable": {"base": 0, "entry": 0, "bss_metadata_source": "none", "extra_executable_spans": []}, "modules": [], "filesystem": {"data_root": "d", "memory_stick_root": "m", "device_prefixes": ["host0:"]}, "hle_profile": "s", "feature_requirements": [], "verification_profile": "v"}'
        with tempfile.TemporaryDirectory() as tmpdir:
            mf = Path(tmpdir) / "dup_key.json"
            mf.write_text(raw_dup_json, encoding="utf-8")

            py_ok, py_err = self._run_python(mf)
            c_ok, c_err = self._run_native(mf)

            self.assertFalse(py_ok, f"Python should reject duplicate key: {py_err}")
            self.assertFalse(c_ok, f"Native should reject duplicate key: {c_err}")

    def test_leading_zero_numbers_parity(self):
        """Both parsers refuse a number with a leading zero (audit 2026-11-17, F-e31fe5c0).

        The native reader used to accept ``01`` as 1, and cut a zero-padded
        70-digit value to its first 63 bytes, where Python's json refuses both.
        """
        text = (ROOT / "assets" / "titles" / "synthetic.json").read_text(encoding="utf-8")
        compact = json.dumps(json.loads(text))
        self.assertIn('"schema_version": 1,', compact)
        cases = {
            "control": compact,
            "leading-zero": compact.replace('"schema_version": 1,', '"schema_version": 01,', 1),
            "negative-leading-zero": compact.replace(
                '"schema_version": 1,', '"schema_version": -01,', 1),
            "zero-padded-70-digits": compact.replace(
                '"schema_version": 1,', '"schema_version": ' + "0" * 69 + "1,", 1),
        }
        with tempfile.TemporaryDirectory() as tmpdir:
            for name, body in cases.items():
                with self.subTest(case=name):
                    mf = Path(tmpdir) / f"numbers-{name}.json"
                    mf.write_text(body, encoding="utf-8")
                    py_ok, py_msg = self._run_python(mf)
                    c_ok, c_msg = self._run_native(mf, allow_override=True)
                    expected = name == "control"
                    self.assertEqual(py_ok, expected, py_msg)
                    self.assertEqual(c_ok, expected, c_msg)

    def test_declared_input_locations_parity(self):
        """Both parsers accept a declared executable and an ordinary dump-named disc image."""
        base = {
            "schema_version": 1, "id": "parity-inputs", "display_name": "Parity Inputs",
            "kind": "synthetic",
            "executable": {"base": 0, "entry": 142606336, "bss_metadata_source": "elf",
                           "extra_executable_spans": []},
            "modules": [],
            "filesystem": {"data_root": "data", "memory_stick_root": "ms",
                           "device_prefixes": ["host0:"]},
            "hle_profile": "standard", "feature_requirements": ["allegrex"],
            "verification_profile": "smoke",
        }
        cases = [
            {"executable": "inputs/EBOOT.elf"},
            {"disc_image": "hst.iso"},
            {"disc_image": "inputs/ISO/Synthetic Title - Edition™ [ABCD12345].iso"},
            {"disc_image": "a b (1).iso", "executable": "EBOOT.elf"},
        ]
        with tempfile.TemporaryDirectory() as tmpdir:
            for idx, extra in enumerate(cases):
                d = json.loads(json.dumps(base))
                d["filesystem"].update(extra)
                mf = Path(tmpdir) / f"inputs_{idx}.json"
                mf.write_text(json.dumps(d), encoding="utf-8")
                py_ok, py_msg = self._run_python(mf)
                c_ok, c_msg = self._run_native(mf)
                self.assertTrue(py_ok, f"Python rejected {extra}: {py_msg}")
                self.assertTrue(c_ok, f"Native rejected {extra}: {c_msg}")

    def test_trailing_garbage_parity(self):
        """Both parsers must reject trailing garbage after root JSON object."""
        raw_trailing = '{"schema_version": 1, "id": "test", "display_name": "T", "kind": "synthetic", "executable": {"base": 0, "entry": 0, "bss_metadata_source": "none", "extra_executable_spans": []}, "modules": [], "filesystem": {"data_root": "d", "memory_stick_root": "m", "device_prefixes": ["host0:"]}, "hle_profile": "s", "feature_requirements": [], "verification_profile": "v"} GARBAGE_DATA'
        with tempfile.TemporaryDirectory() as tmpdir:
            mf = Path(tmpdir) / "trailing.json"
            mf.write_text(raw_trailing, encoding="utf-8")

            py_ok, py_err = self._run_python(mf)
            c_ok, c_err = self._run_native(mf)

            self.assertFalse(py_ok, f"Python should reject trailing garbage: {py_err}")
            self.assertFalse(c_ok, f"Native should reject trailing garbage: {c_err}")

    def test_unicode_escapes_differential_parity(self):
        """Raw UTF-8 and escaped \\u sequences must yield identical parsed fields."""
        raw_utf8_manifest = {
            "schema_version": 1,
            "id": "unicode-parity",
            "display_name": "\u65e5本語 タイトル Café",
            "kind": "synthetic",
            "executable": {"base": 0, "entry": 142606336, "bss_metadata_source": "elf", "extra_executable_spans": []},
            "modules": [{"name": "main.prx", "load_address": 146800640, "required": True, "role": "guest-prx"}],
            "filesystem": {"data_root": "data", "memory_stick_root": "ms", "device_prefixes": ["host0:"]},
            "hle_profile": "standard",
            "feature_requirements": ["allegrex"],
            "verification_profile": "smoke",
        }
        escaped_json = (
            '{"schema_version": 1, "id": "unicode-parity", '
            '"display_name": "\\u65e5\\u672c\\u8a9e \\u30bf\\u30a4\\u30c8\\u30eb Caf\\u00e9", '
            '"kind": "synthetic", '
            '"executable": {"base": 0, "entry": 142606336, "bss_metadata_source": "elf", "extra_executable_spans": []}, '
            '"modules": [{"name": "main.prx", "load_address": 146800640, "required": true, "role": "guest-prx"}], '
            '"filesystem": {"data_root": "data", "memory_stick_root": "ms", "device_prefixes": ["host0:"]}, '
            '"hle_profile": "standard", "feature_requirements": ["allegrex"], "verification_profile": "smoke"}'
        )

        with tempfile.TemporaryDirectory() as tmpdir:
            f_raw = Path(tmpdir) / "raw.json"
            f_raw.write_text(json.dumps(raw_utf8_manifest, ensure_ascii=False), encoding="utf-8")
            f_esc = Path(tmpdir) / "esc.json"
            f_esc.write_text(escaped_json, encoding="utf-8")

            py_raw_ok, py_raw_out = self._run_python(f_raw)
            py_esc_ok, py_esc_out = self._run_python(f_esc)
            c_raw_ok, c_raw_out = self._run_native(f_raw)
            c_esc_ok, c_esc_out = self._run_native(f_esc)

            self.assertTrue(py_raw_ok and py_esc_ok, f"{py_raw_out} / {py_esc_out}")
            self.assertTrue(c_raw_ok and c_esc_ok, f"{c_raw_out} / {c_esc_out}")

            # Identical parsed fields: each parser decodes both spellings alike, and the two
            # parsers agree with each other and with the intended text, byte for byte.
            py_raw = self._python_fields(self._validate_python(f_raw))
            py_esc = self._python_fields(self._validate_python(f_esc))
            c_raw = self._native_fields(c_raw_out)
            c_esc = self._native_fields(c_esc_out)
            self.assertEqual(py_raw, py_esc)
            self.assertEqual(c_raw, c_esc)
            self.assertEqual(c_raw, py_raw)
            self.assertEqual(c_raw["display_name_hex"],
                             raw_utf8_manifest["display_name"].encode("utf-8").hex())

    def test_executable_entry_vs_fallback_contract(self):
        """Native parser must project executable.entry, NOT runtime_bindings.fallback_entry."""
        diff_manifest = {
            "schema_version": 1,
            "id": "entry-diff-parity",
            "display_name": "Entry Diff Parity",
            "kind": "synthetic",
            "executable": {"base": 0x08800000, "entry": 0x08800000, "bss_metadata_source": "elf", "extra_executable_spans": []},
            "modules": [{"name": "main.prx", "load_address": 146800640, "required": True, "role": "guest-prx"}],
            "filesystem": {"data_root": "data", "memory_stick_root": "ms", "device_prefixes": ["host0:"]},
            "hle_profile": "standard",
            "feature_requirements": ["allegrex"],
            "verification_profile": "smoke",
            "runtime_bindings": {
                "schema_version": 1,
                "fallback_entry": 0x08801000,
            }
        }
        with tempfile.TemporaryDirectory() as tmpdir:
            mf = Path(tmpdir) / "diff.json"
            mf.write_text(json.dumps(diff_manifest), encoding="utf-8")

            c_ok, c_out = self._run_native(mf)
            self.assertTrue(c_ok, f"Native failed to parse valid diff manifest: {c_out}")
            self.assertIn("entry=0x08800000", c_out, "Executable entry was overridden by fallback_entry!")
            self.assertNotIn("entry=0x08801000", c_out)


if __name__ == "__main__":
    unittest.main()
