# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Tests for deterministic checked-in Vulkan shader provenance."""

from __future__ import annotations

import contextlib
from decimal import Decimal, localcontext
from fractions import Fraction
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
from unittest import mock


sys.path.insert(0, str(Path(__file__).resolve().parent))

import shader_embed
from test_ge_nonfinite_vertex import CC, GE_HARNESS_PRELUDE_C, compile_ge_harness  # noqa: E402


class ShaderEmbedTests(unittest.TestCase):
    def _copy_ui_set(self, root: Path) -> Path:
        """The UI set's manifest and every file it names under ``root``; the copied manifest path."""
        (root / "shaders").mkdir(parents=True, exist_ok=True)
        manifest_path = root / "shaders" / "shader_manifest.json"
        shutil.copy2(shader_embed.UI_MANIFEST, manifest_path)
        for _, source, embedded in shader_embed.UI_SHADERS:
            shutil.copy2(shader_embed.UI_DIR / source, root / source)
            shutil.copy2(shader_embed.UI_DIR / embedded, root / embedded)
        return manifest_path

    def test_checked_in_sources_and_embeddings_match_manifest(self) -> None:
        self.assertEqual(shader_embed.verify(shader_embed.GPU_DIR, shader_embed.MANIFEST), [])
        manifest = json.loads(shader_embed.MANIFEST.read_text(encoding="utf-8"))
        self.assertEqual(manifest["compiler"]["target_environment"], "vulkan1.1")
        self.assertTrue(manifest["compiler"]["version"])

    def test_source_or_embedding_change_is_rejected_without_glslc(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nakagawa-shader-test-") as temp_name:
            gpu_dir = Path(temp_name)
            (gpu_dir / "shaders").mkdir()
            shutil.copy2(shader_embed.MANIFEST, gpu_dir / "shader_manifest.json")
            for _, source, embedded in shader_embed.SHADERS:
                shutil.copy2(shader_embed.GPU_DIR / source, gpu_dir / source)
                shutil.copy2(shader_embed.GPU_DIR / embedded, gpu_dir / embedded)

            source = gpu_dir / "shaders" / "psp.frag"
            source.write_text(source.read_text(encoding="utf-8") + "\n// stale test\n")
            errors = shader_embed.verify(gpu_dir, gpu_dir / "shader_manifest.json")
            self.assertTrue(any("source SHA-256 mismatch" in error for error in errors), errors)

            shutil.copy2(shader_embed.GPU_DIR / "shaders" / "psp.frag", source)
            embedded = gpu_dir / "psp_vert.inc"
            embedded.write_text(embedded.read_text(encoding="ascii").replace("0x", "0X", 1))
            errors = shader_embed.verify(gpu_dir, gpu_dir / "shader_manifest.json")
            self.assertTrue(errors)

    def test_embedding_format_round_trips_spirv_bytes(self) -> None:
        data = bytes.fromhex("0302230700000100")
        self.assertEqual(shader_embed.parse_embedding(shader_embed.format_embedding(data)), data)

    def test_embedding_text_is_exact_and_refuses_odd_byte_counts(self) -> None:
        self.assertEqual(
            shader_embed.format_embedding(bytes.fromhex("0302230700000100")),
            "{0x07230203,0x00010000}\n",
        )
        self.assertEqual(
            shader_embed.parse_embedding("\n{\n0x00000001,\n}\n"), b"\x01\x00\x00\x00"
        )
        with self.assertRaises(ValueError):
            shader_embed.format_embedding(b"\x00\x00\x00")
        with self.assertRaises(ValueError):
            shader_embed.parse_embedding("{}")

    def test_embedded_bytes_and_the_recorded_byte_count_are_checked(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nakagawa-ui-set-") as temp:
            root = Path(temp)
            manifest_path = self._copy_ui_set(root)
            embedded = root / "shaders" / "ui_vert.inc"
            text = embedded.read_text(encoding="ascii")
            # Still a valid embedding of the same words, so only the embedded file's digest changes.
            self.assertIn(",", text)
            embedded.write_text(text.replace(",", ", ", 1), encoding="ascii")
            errors, _ = shader_embed.verify_glslc(root, manifest_path, None, shader_embed.UI_SHADERS)
            self.assertTrue(any("embedded SHA-256 mismatch" in error for error in errors), errors)
            self.assertFalse(any("SPIR-V SHA-256 mismatch" in error for error in errors), errors)

            shutil.copy2(shader_embed.UI_DIR / "shaders" / "ui_vert.inc", embedded)
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            manifest["shaders"][0]["spirv_bytes"] += 4
            manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
            errors, _ = shader_embed.verify_glslc(root, manifest_path, None, shader_embed.UI_SHADERS)
            self.assertTrue(any("SPIR-V byte count mismatch" in error for error in errors), errors)

    def test_a_manifest_whose_shader_set_differs_is_refused(self) -> None:
        for change in ("dropped", "extra"):
            with self.subTest(change=change), tempfile.TemporaryDirectory(prefix="nakagawa-ui-set-") as temp:
                root = Path(temp)
                manifest_path = self._copy_ui_set(root)
                manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
                if change == "dropped":
                    manifest["shaders"].pop()
                else:
                    manifest["shaders"].append(
                        dict(manifest["shaders"][0], embedded=manifest["shaders"][1]["embedded"])
                    )
                manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
                errors, skipped = shader_embed.verify_glslc(root, manifest_path, None, shader_embed.UI_SHADERS)
                self.assertIsNone(skipped)
                self.assertIn("shader manifest file set does not match the build contract", errors)

    def test_regenerate_writes_the_schema_one_manifest(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nakagawa-regenerate-") as temp:
            gpu = Path(temp)
            for _, source, _embedded in shader_embed.SHADERS:
                (gpu / source).parent.mkdir(parents=True, exist_ok=True)
                (gpu / source).write_text("// project-authored synthetic source\n", encoding="utf-8")
            with mock.patch.object(shader_embed, "glslc_version", return_value="shaderc test"), \
                    mock.patch.object(shader_embed, "compile_shader", return_value=bytes.fromhex("03022307")):
                shader_embed.regenerate(gpu, gpu / "shader_manifest.json", "glslc")
            manifest = json.loads((gpu / "shader_manifest.json").read_text(encoding="utf-8"))
            self.assertEqual(manifest["schema_version"], 1)
            self.assertEqual(manifest["compiler"]["target_environment"], shader_embed.TARGET_ENV)
            self.assertEqual(len(manifest["shaders"]), len(shader_embed.SHADERS))
            entries = {entry["embedded"]: entry for entry in manifest["shaders"]}
            self.assertEqual(entries["psp_frag_rmw.inc"]["defines"], ["SR_DST_INTERLOCK"])
            self.assertNotIn("defines", entries["psp_frag.inc"])
            self.assertEqual(
                (gpu / "psp_vert.inc").read_text(encoding="ascii"),
                shader_embed.format_embedding(bytes.fromhex("03022307")),
            )

    def test_gl_source_leaves_no_vulkan_declaration(self) -> None:
        """Outside the interlock variant's blocks, nothing GLSL 3.30 and ES 3.00 lack remains."""
        for stage in shader_embed.GL_REWRITES:
            for api, preamble in shader_embed.GL_PREAMBLES.items():
                with self.subTest(stage=stage, api=api):
                    text = shader_embed.gl_shader_source(stage, api)
                    self.assertTrue(text.startswith(preamble))
                    self.assertEqual(text.count("#version"), 1)
                    code = re.sub(r"/\*.*?\*/", " ", text, flags=re.DOTALL)
                    kept, depth = [], [True]   # is the innermost block compiled?
                    for line in code.splitlines():
                        word = line.strip()
                        if word.startswith("#ifdef SR_DST_INTERLOCK"):
                            depth.append(False)
                        elif word.startswith("#ifndef SR_DST_INTERLOCK"):
                            depth.append(True)
                        elif word.startswith("#if"):
                            self.fail(f"a conditional this test does not follow: {word}")
                        elif word.startswith("#else"):
                            depth[-1] = not depth[-1]
                        elif word.startswith("#endif"):
                            depth.pop()
                        elif all(depth):
                            kept.append(line)
                    active = "\n".join(kept)
                    self.assertIn("void main()", active)
                    for word in ("noperspective", "push_constant", "set =", "constant_id", "precise",
                                 "Interlock", "image2D", "#extension", "Fine(", "bitfieldExtract"):
                        self.assertNotIn(word, active)

    def test_gl_source_refuses_a_shader_its_rewrites_no_longer_fit(self) -> None:
        frag = (shader_embed.GPU_DIR / "shaders" / "psp.frag").read_text(encoding="utf-8")
        vert = (shader_embed.GPU_DIR / "shaders" / "psp.vert").read_text(encoding="utf-8")
        edits = (
            ("frag", frag.replace("void main()", "layout(set = 4, binding = 0) uniform sampler2D u_more;\n"
                                  "void main()", 1), "sampler2D"),
            ("frag", frag + "\nfloat more(float v) { return dFdxFine(v); }\n", "Fine"),
            ("frag", frag + "\nint more(int v) { return bitfieldExtract(v, 0, 3); }\n", "bitfieldExtract"),
            ("vert", vert.replace("in_pos.z * (1.0 / 65535.0)", "in_pos.z / 65535.0", 1), "65535"),
        )
        for stage, text, named in edits:
            with self.subTest(named=named), self.assertRaisesRegex(ValueError, f"psp.{stage}: .*{named}"):
                shader_embed.gl_shader_source(stage, "gles-3.0", text)

    def test_ui_shader_sources_and_embeddings_match_manifest(self) -> None:
        self.assertEqual(
            shader_embed.verify(
                shader_embed.UI_DIR, shader_embed.UI_MANIFEST,
                shaders=shader_embed.UI_SHADERS,
            ),
            [],
        )
        manifest = json.loads(shader_embed.UI_MANIFEST.read_text(encoding="utf-8"))
        self.assertEqual(manifest["compiler"]["target_environment"], "vulkan1.1")
        self.assertTrue(manifest["compiler"]["version"])

    def test_ui_shader_embeddings_recompile_with_pinned_tool(self) -> None:
        glslc = shutil.which("glslc")
        if not glslc:
            self.skipTest("glslc is unavailable")
        errors, skipped = shader_embed.verify_glslc(
            shader_embed.UI_DIR, shader_embed.UI_MANIFEST, glslc,
            shader_embed.UI_SHADERS,
        )
        self.assertEqual(errors, [])
        if skipped:
            self.skipTest(skipped)

    def test_ui_shader_set_rejects_stale_source_or_embedding(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nakagawa-ui-shader-test-") as temp_name:
            shader_dir = Path(temp_name)
            (shader_dir / "shaders").mkdir()
            shutil.copy2(shader_embed.UI_MANIFEST, shader_dir / "shaders" / "shader_manifest.json")
            for _, source, embedded in shader_embed.UI_SHADERS:
                shutil.copy2(shader_embed.UI_DIR / source, shader_dir / source)
                shutil.copy2(shader_embed.UI_DIR / embedded, shader_dir / embedded)

            source = shader_dir / "shaders" / "waves.frag"
            source.write_text(source.read_text(encoding="utf-8") + "\n// stale test\n", encoding="utf-8")
            errors = shader_embed.verify(
                shader_dir, shader_dir / "shaders" / "shader_manifest.json",
                shaders=shader_embed.UI_SHADERS,
            )
            self.assertTrue(any("source SHA-256 mismatch" in error for error in errors), errors)

            shutil.copy2(shader_embed.UI_DIR / "shaders" / "waves.frag", source)
            embedded = shader_dir / "shaders" / "ui_vert.inc"
            embedded.write_text(embedded.read_text(encoding="ascii").replace("0x", "0X", 1), encoding="ascii")
            errors = shader_embed.verify(
                shader_dir, shader_dir / "shaders" / "shader_manifest.json",
                shaders=shader_embed.UI_SHADERS,
            )
            self.assertTrue(errors)

    def test_ui_recompile_mismatch_names_a_compiler_version_drift(self) -> None:
        """A different glslc skips byte reproduction by name; the pinned glslc fails on byte drift."""
        recorded = json.loads(shader_embed.UI_MANIFEST.read_text(encoding="utf-8"))
        pinned_summary = shader_embed.glslc_version_summary(recorded["compiler"]["version"])
        compiled: list[Path] = []

        def other_compile(glslc: str, source: Path, output: Path, gpu_dir: Path,
                          defines: tuple[str, ...] = ()) -> bytes:
            compiled.append(source)
            return bytes(20)  # not the embedded module

        with mock.patch.object(
            shader_embed, "glslc_version", return_value="shaderc v1999.1\nTarget: SPIR-V 1.0",
        ), mock.patch.object(shader_embed, "compile_shader", side_effect=other_compile):
            errors, skipped = shader_embed.verify_glslc(
                shader_embed.UI_DIR, shader_embed.UI_MANIFEST, "glslc-under-test",
                shader_embed.UI_SHADERS,
            )
            self.assertEqual(errors, [])
            self.assertIsNotNone(skipped)
            assert skipped is not None
            self.assertIn("manifest pins", skipped)
            self.assertIn(pinned_summary, skipped)
            self.assertIn("shaderc v1999.1", skipped)
            self.assertEqual(compiled, [])
            # verify() has no SKIP channel, so a non-pinned glslc still refuses rather than passing.
            strict_errors = shader_embed.verify(
                shader_embed.UI_DIR, shader_embed.UI_MANIFEST, "glslc-under-test",
                shader_embed.UI_SHADERS,
            )
            self.assertEqual(strict_errors, [skipped])

        # The recorded compiler itself: recompiles and reports byte drift with no compiler-drift note.
        with mock.patch.object(
            shader_embed, "glslc_version", return_value=recorded["compiler"]["version"].strip(),
        ), mock.patch.object(shader_embed, "compile_shader", side_effect=other_compile):
            errors, skipped = shader_embed.verify_glslc(
                shader_embed.UI_DIR, shader_embed.UI_MANIFEST, "glslc-under-test",
                shader_embed.UI_SHADERS,
            )
            self.assertIsNone(skipped)
            self.assertEqual(len(compiled), len(shader_embed.UI_SHADERS))
            self.assertEqual(len(errors), len(shader_embed.UI_SHADERS))
            self.assertTrue(
                all("current glslc output differs from embedded SPIR-V" in error for error in errors),
                errors,
            )
            self.assertFalse(any("manifest pins" in error for error in errors), errors)

    def test_ui_recompile_decision_by_glslc_version(self) -> None:
        """Pinned glslc compares bytes; other glslc skips by name; absent glslc keeps its skip."""
        recorded = json.loads(shader_embed.UI_MANIFEST.read_text(encoding="utf-8"))
        pinned_raw = recorded["compiler"]["version"].strip()
        pinned_summary = shader_embed.glslc_version_summary(pinned_raw)
        other_raw = "shaderc 2023.8-1build1\nspirv-tools 2023.6~rc1-2\nglslang 14.0.0-2\n\nTarget: SPIR-V 1.0"
        embedded_by_source: dict[Path, bytes] = {
            (shader_embed.UI_DIR / src).resolve(): shader_embed.parse_embedding(
                (shader_embed.UI_DIR / emb).read_text(encoding="ascii")
            )
            for _stage, src, emb in shader_embed.UI_SHADERS
        }

        with self.subTest("no glslc keeps existing skip"):
            with mock.patch.object(shutil, "which", return_value=None):
                with self.assertRaises(unittest.SkipTest) as skipped_exc:
                    self.test_ui_shader_embeddings_recompile_with_pinned_tool()
            self.assertIn("glslc is unavailable", str(skipped_exc.exception))

        with self.subTest("other glslc skips by name without compiling"):
            compiled: list[Path] = []

            def fail_if_called(glslc: str, source: Path, output: Path, gpu_dir: Path,
                               defines: tuple[str, ...] = ()) -> bytes:
                compiled.append(source)
                return bytes(20)

            with mock.patch.object(shutil, "which", return_value="fake-glslc"), \
                    mock.patch.object(shader_embed, "glslc_version", return_value=other_raw), \
                    mock.patch.object(shader_embed, "compile_shader", side_effect=fail_if_called):
                with self.assertRaises(unittest.SkipTest) as skipped_exc:
                    self.test_ui_shader_embeddings_recompile_with_pinned_tool()
                self.assertEqual(compiled, [])
                reason = str(skipped_exc.exception)
                self.assertIn("manifest pins", reason)
                self.assertIn(pinned_summary, reason)
                self.assertIn("shaderc 2023.8-1build1", reason)

                stdout = io.StringIO()
                with contextlib.redirect_stdout(stdout):
                    rc = shader_embed.main(["verify", "--shader-set", "ui", "--recompile", "--glslc", "fake-glslc"])
                self.assertEqual(rc, 77)
                self.assertIn("SKIP byte reproduction", stdout.getvalue())
                self.assertIn(pinned_summary, stdout.getvalue())
                self.assertIn("shaderc 2023.8-1build1", stdout.getvalue())

        with self.subTest("pinned glslc compiles and compares bytes"):
            compiled = []

            def matching_compile(glslc: str, source: Path, output: Path, gpu_dir: Path,
                                 defines: tuple[str, ...] = ()) -> bytes:
                compiled.append(source)
                return embedded_by_source[source.resolve()]

            pinned_crlf = pinned_raw.replace("\n", "\r\n") + "\r\n"
            with mock.patch.object(shutil, "which", return_value="fake-glslc"), \
                    mock.patch.object(shader_embed, "glslc_version", return_value=pinned_crlf), \
                    mock.patch.object(shader_embed, "compile_shader", side_effect=matching_compile):
                self.test_ui_shader_embeddings_recompile_with_pinned_tool()
                self.assertEqual(len(compiled), len(shader_embed.UI_SHADERS))

                stdout = io.StringIO()
                with contextlib.redirect_stdout(stdout):
                    rc = shader_embed.main(["verify", "--shader-set", "ui", "--recompile", "--glslc", "fake-glslc"])
                self.assertEqual(rc, 0)
                self.assertIn("plus byte-for-byte compiler reproduction", stdout.getvalue())

    def test_version_comparison_normalises_line_endings_and_padding(self) -> None:
        manifest = {"compiler": {"version": "  shaderc v2026.4\r\nTarget: SPIR-V 1.0\r\n"}}
        self.assertTrue(shader_embed.glslc_is_pinned(manifest, "  shaderc v2026.4\r\nTarget: SPIR-V 1.0  "))
        self.assertTrue(
            shader_embed.glslc_is_pinned(
                {"compiler": {"version": " shaderc v2026.4\nTarget: SPIR-V 1.0 "}},
                "shaderc v2026.4\r\nTarget: SPIR-V 1.0",
            )
        )

    def test_the_version_summary_is_one_line_without_empty_parts(self) -> None:
        summary = shader_embed.glslc_version_summary("shaderc v2026.4\r\n\r\nTarget: SPIR-V 1.0\r\n")
        self.assertEqual(summary, "shaderc v2026.4; Target: SPIR-V 1.0")
        self.assertNotIn("\n", summary)

    def test_an_empty_recorded_version_is_never_pinned(self) -> None:
        self.assertFalse(shader_embed.glslc_is_pinned({"compiler": {"version": "   "}}, ""))
        self.assertFalse(shader_embed.glslc_is_pinned({}, "anything"))

    def test_recompile_passes_the_destination_read_define_to_the_variant(self) -> None:
        recorded = json.loads(shader_embed.MANIFEST.read_text(encoding="utf-8"))
        calls: list[tuple[Path, tuple[str, ...]]] = []

        def fake_compile(glslc: str, source: Path, output: Path, gpu_dir: Path,
                         defines: tuple[str, ...] = ()) -> bytes:
            calls.append((source, tuple(defines)))
            return bytes(4)

        with mock.patch.object(
            shader_embed, "glslc_version", return_value=recorded["compiler"]["version"]
        ), mock.patch.object(shader_embed, "compile_shader", side_effect=fake_compile):
            errors, skipped = shader_embed.verify_glslc(
                shader_embed.GPU_DIR, shader_embed.MANIFEST, "glslc-under-test"
            )
        self.assertIsNone(skipped)
        self.assertEqual(len(calls), len(shader_embed.SHADERS))
        self.assertEqual([defines for source, defines in calls if source.name == "psp.frag"],
                         [(), ("SR_DST_INTERLOCK",)])
        self.assertEqual(len(errors), len(shader_embed.SHADERS))

    def test_a_failing_recompile_is_a_named_error(self) -> None:
        recorded = json.loads(shader_embed.UI_MANIFEST.read_text(encoding="utf-8"))
        with mock.patch.object(
            shader_embed, "glslc_version", return_value=recorded["compiler"]["version"]
        ), mock.patch.object(
            shader_embed, "compile_shader", side_effect=subprocess.CalledProcessError(1, "glslc")
        ):
            errors, skipped = shader_embed.verify_glslc(
                shader_embed.UI_DIR, shader_embed.UI_MANIFEST, "glslc-under-test", shader_embed.UI_SHADERS
            )
        self.assertIsNone(skipped)
        self.assertEqual(len(errors), len(shader_embed.UI_SHADERS))
        self.assertTrue(all("reproducibility compile failed" in error for error in errors), errors)

    def test_stale_source_still_fails_even_with_non_pinned_glslc(self) -> None:
        """A different glslc version must never mask a stale source or embedding as a SKIP."""
        recorded = json.loads(shader_embed.UI_MANIFEST.read_text(encoding="utf-8"))
        pinned_raw = recorded["compiler"]["version"].strip()
        other_raw = "shaderc 2023.8-1build1\nspirv-tools 2023.6~rc1-2\nglslang 14.0.0-2\n\nTarget: SPIR-V 1.0"
        with tempfile.TemporaryDirectory(prefix="nakagawa-ui-stale-") as temp_name:
            shader_dir = Path(temp_name)
            (shader_dir / "shaders").mkdir()
            manifest_path = shader_dir / "shaders" / "shader_manifest.json"
            shutil.copy2(shader_embed.UI_MANIFEST, manifest_path)
            for _, source, embedded in shader_embed.UI_SHADERS:
                shutil.copy2(shader_embed.UI_DIR / source, shader_dir / source)
                shutil.copy2(shader_embed.UI_DIR / embedded, shader_dir / embedded)

            source = shader_dir / "shaders" / "waves.frag"
            source.write_text(source.read_text(encoding="utf-8") + "\n// stale\n", encoding="utf-8")

            for label, version in (("other glslc", other_raw), ("pinned glslc", pinned_raw)):
                with self.subTest(compiler=label), \
                        mock.patch.object(shader_embed, "glslc_version", return_value=version):
                    errors, skipped = shader_embed.verify_glslc(
                        shader_dir, manifest_path, "fake-glslc", shader_embed.UI_SHADERS,
                    )
                    self.assertIsNone(skipped)
                    self.assertTrue(any("source SHA-256 mismatch" in error for error in errors), errors)
                    stderr = io.StringIO()
                    with contextlib.redirect_stderr(stderr):
                        rc = shader_embed.main([
                            "verify", "--shader-set", "ui",
                            "--gpu-dir", str(shader_dir),
                            "--manifest", str(manifest_path),
                            "--recompile", "--glslc", "fake-glslc",
                        ])
                    self.assertEqual(rc, 1)
                    self.assertIn("source SHA-256 mismatch", stderr.getvalue())

    def test_load_manifest_refuses_malformed_sections_by_name(self) -> None:
        for section, bad_value, message in (
            ("shaders", {}, "unsupported or malformed shader manifest"),
            ("compiler", [], "compiler section is malformed"),
        ):
            with self.subTest(section=section), tempfile.TemporaryDirectory(prefix="nakagawa-manifest-") as temp:
                manifest = json.loads(shader_embed.UI_MANIFEST.read_text(encoding="utf-8"))
                manifest[section] = bad_value
                path = Path(temp) / "shader_manifest.json"
                path.write_text(json.dumps(manifest), encoding="utf-8")
                with self.assertRaisesRegex(ValueError, message):
                    shader_embed.load_manifest(path)

    def test_the_cli_requires_glslc_to_regenerate_or_reproduce(self) -> None:
        with mock.patch.object(shutil, "which", return_value=None):
            for argv in (["regenerate"], ["verify", "--recompile"]):
                with self.subTest(argv=argv):
                    stderr = io.StringIO()
                    with contextlib.redirect_stderr(stderr):
                        rc = shader_embed.main(argv)
                    self.assertEqual(rc, 2, stderr.getvalue())
                    self.assertIn("glslc is required", stderr.getvalue())

    def test_the_cli_takes_glslc_from_the_path(self) -> None:
        with mock.patch.object(shutil, "which", return_value="fake-glslc"), mock.patch.object(
            shader_embed, "glslc_version", side_effect=OSError("cannot execute")
        ):
            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                rc = shader_embed.main(["verify", "--shader-set", "ui", "--recompile"])
        self.assertEqual(rc, 1, stderr.getvalue())
        self.assertIn("version check failed", stderr.getvalue())

    def test_shader_set_defaults_to_psp_and_offers_every_set(self) -> None:
        self.assertEqual(shader_embed.parse_args(["verify"]).shader_set, "psp")
        for name in ("psp", "ui", "fsr3", "fsr3fg"):
            self.assertEqual(
                shader_embed.parse_args(["verify", "--shader-set", name]).shader_set, name
            )

    def test_unrunnable_glslc_and_incomplete_manifest_fail_closed(self) -> None:
        with mock.patch.object(shader_embed, "glslc_version", side_effect=OSError("cannot execute")):
            errors, skipped = shader_embed.verify_glslc(
                shader_embed.UI_DIR, shader_embed.UI_MANIFEST, "broken-glslc", shader_embed.UI_SHADERS,
            )
            self.assertIsNone(skipped)
            self.assertTrue(any("version check failed" in error for error in errors), errors)

        for field, bad_value, expected in (
            ("name", "", "does not record compiler name"),
            ("options", ["--target-env=vulkan1.0"], "compiler options do not match"),
            ("version", "", "does not record compiler identity/version"),
        ):
            with self.subTest(field=field), tempfile.TemporaryDirectory(prefix="nakagawa-ui-manifest-") as temp_name:
                shader_dir = Path(temp_name)
                (shader_dir / "shaders").mkdir()
                manifest_path = shader_dir / "shaders" / "shader_manifest.json"
                manifest = json.loads(shader_embed.UI_MANIFEST.read_text(encoding="utf-8"))
                manifest["compiler"][field] = bad_value
                manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
                errors, skipped = shader_embed.verify_glslc(
                    shader_dir, manifest_path, None, shader_embed.UI_SHADERS,
                )
                self.assertIsNone(skipped)
                self.assertTrue(any(expected in error for error in errors), errors)


# ---- schema 2: the FSR 3 sets, compiled by the pinned DXC (third_party/fidelityfx_sdk) -----------


def _fsr3_copy(root: Path, manifest_path: Path = shader_embed.FSR3_MANIFEST) -> Path:
    """A DXC set's manifest and every file it names, under a scratch root; the manifest's new path."""
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    manifest_rel = manifest_path.relative_to(shader_embed.ROOT)
    paths = {manifest_rel.as_posix()}
    for entry in manifest["shaders"]:
        paths |= {entry["source"], entry["embedded"], *(inc["path"] for inc in entry["includes"])}
    for rel in paths:
        (root / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(shader_embed.ROOT / rel, root / rel)
    return root / manifest_rel


class Fsr3ShaderSetTests(unittest.TestCase):
    def test_checked_in_set_matches_its_manifest(self) -> None:
        errors, skipped = shader_embed.verify_dxc(shader_embed.ROOT, shader_embed.FSR3_MANIFEST)
        self.assertEqual(errors, [])
        self.assertIsNone(skipped)
        manifest = json.loads(shader_embed.FSR3_MANIFEST.read_text(encoding="utf-8"))
        self.assertEqual(manifest["schema_version"], 2)
        self.assertEqual(manifest["compiler"]["release"], shader_embed.DXC_RELEASE)
        self.assertTrue(shader_embed.dxc_is_pinned(manifest["compiler"]["version"]))
        for entry in manifest["shaders"]:
            self.assertTrue(entry["includes"], entry["source"])
            for inc in entry["includes"]:
                self.assertTrue(inc["path"].startswith("third_party/fidelityfx_sdk/"), inc["path"])

    def test_a_changed_include_source_or_embedding_is_rejected(self) -> None:
        manifest = json.loads(shader_embed.FSR3_MANIFEST.read_text(encoding="utf-8"))
        first = manifest["shaders"][0]
        cases = (
            (first["includes"][0]["path"], "include", f"include {first['includes'][0]['path']} SHA-256 mismatch"),
            (first["source"], "source", "source SHA-256 mismatch"),
            (first["embedded"], "embedded", "embedded SHA-256 mismatch"),
        )
        for rel, what, expect in cases:
            with self.subTest(changed=what), tempfile.TemporaryDirectory(prefix="nakagawa-fsr3-test-") as temp:
                root = Path(temp)
                manifest_path = _fsr3_copy(root)
                target = root / rel
                if what == "embedded":  # one word changed, still a valid embedding
                    text = target.read_text(encoding="ascii")
                    self.assertIn("0x07230203", text)
                    target.write_text(text.replace("0x07230203", "0x07230202", 1), encoding="ascii")
                else:
                    target.write_bytes(target.read_bytes() + b"\n// changed\n")
                errors, _ = shader_embed.verify_dxc(root, manifest_path)
                self.assertTrue(any(expect in error for error in errors), errors)

    def test_a_changed_build_contract_is_rejected(self) -> None:
        for key, value in (("defines", ["FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH=0"]), ("options", ["-O0"]),
                           ("release", {"tag": "v1.8.2505"})):
            with self.subTest(field=key), tempfile.TemporaryDirectory(prefix="nakagawa-fsr3-test-") as temp:
                manifest_path = _fsr3_copy(Path(temp))
                manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
                manifest["compiler"][key] = value
                manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
                errors, _ = shader_embed.verify_dxc(Path(temp), manifest_path)
                self.assertIn(f"compiler {key} does not match the build contract", errors)

    def test_a_dxc_manifest_without_a_version_or_an_entry_is_refused(self) -> None:
        with self.subTest(field="version"):
            with tempfile.TemporaryDirectory(prefix="nakagawa-fsr3-set-") as temp:
                root = Path(temp)
                manifest_path = _fsr3_copy(root)
                manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
                manifest["compiler"]["version"] = ""
                manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
                errors, _ = shader_embed.verify_dxc(root, manifest_path)
                self.assertIn("manifest does not record the compiler version", errors)
        for change in ("dropped", "extra"):
            with self.subTest(field="file set", change=change):
                with tempfile.TemporaryDirectory(prefix="nakagawa-fsr3-set-") as temp:
                    root = Path(temp)
                    manifest_path = _fsr3_copy(root)
                    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
                    if change == "dropped":
                        manifest["shaders"].pop()
                    else:
                        manifest["shaders"].append(
                            dict(manifest["shaders"][0], embedded=manifest["shaders"][1]["embedded"])
                        )
                    manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
                    errors, _ = shader_embed.verify_dxc(root, manifest_path)
                    self.assertIn("shader manifest file set does not match the build contract", errors)

    def test_dxc_errors_are_never_masked_as_only_a_skip(self) -> None:
        not_pinned = "libdxcompiler.so: 1.8(5512-0badc0de)(1.8.2505.1)"
        with tempfile.TemporaryDirectory(prefix="nakagawa-fsr3-set-") as temp:
            root = Path(temp)
            manifest_path = _fsr3_copy(root)
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            manifest["shaders"][0]["includes"][0]["sha256"] = "0" * 64
            manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
            with mock.patch.object(shader_embed, "dxc_version", return_value=not_pinned):
                errors, skipped = shader_embed.verify_dxc(root, manifest_path, "dxc")
        self.assertTrue(errors)
        self.assertIsNone(skipped)

    def test_a_missing_include_closure_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nakagawa-fsr3-test-") as temp:
            manifest_path = _fsr3_copy(Path(temp))
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            manifest["shaders"][0]["includes"] = []
            manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
            errors, _ = shader_embed.verify_dxc(Path(temp), manifest_path)
            self.assertTrue(any("no include closure recorded" in error for error in errors), errors)

    def test_only_the_pinned_dxc_regenerates_or_reproduces(self) -> None:
        self.assertTrue(shader_embed.dxc_is_pinned(
            "dxcompiler.dll: 1.10(5607-b6a4228f)(1.10.2611.19) - 1.10.2611.19 (b6a4228f9)"
        ))
        self.assertTrue(shader_embed.dxc_is_pinned("libdxcompiler.so: 1.10(5607-b6a4228f)(1.10.2611.19)"))
        self.assertFalse(shader_embed.dxc_is_pinned("dxcompiler.dll: 1.8 - 1.8.2505.1 (b9b7f4e3c)"))
        self.assertFalse(shader_embed.dxc_is_pinned("libdxcompiler.so: 1.9(5512-01b62ad4)(1.9.2609.5)"))
        self.assertFalse(shader_embed.dxc_is_pinned("libdxcompiler.so: 1.10(5607-b6a4228f)(1.10.2611.18)"))
        self.assertFalse(shader_embed.dxc_is_pinned("libdxcompiler.so: 1.10(5607-0badc0de)(1.10.2611.19)"))
        real = shader_embed.dxc_version
        shader_embed.dxc_version = lambda dxc: "dxcompiler.dll: 1.8 - 1.8.2505.1 (b9b7f4e3c)"
        try:
            with tempfile.TemporaryDirectory(prefix="nakagawa-fsr3-test-") as temp:
                manifest_path = _fsr3_copy(Path(temp))
                with self.assertRaises(ValueError):
                    shader_embed.regenerate_dxc(Path(temp), manifest_path, "dxc")
                errors, skipped = shader_embed.verify_dxc(Path(temp), manifest_path, "dxc")
                self.assertEqual(errors, [])
                self.assertIn("not the pinned", skipped or "")
        finally:
            shader_embed.dxc_version = real

    def test_embeddings_recompile_with_the_pinned_dxc(self) -> None:
        dxc = os.environ.get("NK_DXC") or shutil.which("dxc")
        if not dxc:
            self.skipTest("no DXC (set NK_DXC to the pinned release)")
        if not shader_embed.dxc_is_pinned(shader_embed.dxc_version(dxc)):
            self.skipTest(f"{dxc} is not the pinned {shader_embed.DXC_RELEASE['tag']}")
        errors, skipped = shader_embed.verify_dxc(shader_embed.ROOT, shader_embed.FSR3_MANIFEST, dxc)
        self.assertEqual(errors, [])
        self.assertIsNone(skipped)

    # No case may compile: a wrong dispatch would rewrite the checked-in embeddings.
    @mock.patch.object(shader_embed, "compile_shader", side_effect=AssertionError("glslc ran"))
    @mock.patch.object(shader_embed, "compile_dxc", side_effect=AssertionError("dxc ran"))
    def test_dxc_cli_exit_codes_and_dispatch(self, _dxc: mock.Mock, _glslc: mock.Mock) -> None:
        not_pinned = "libdxcompiler.so: 1.8(5512-0badc0de)(1.8.2505.1)"
        with self.subTest(case="regenerate needs --dxc"):
            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                self.assertEqual(shader_embed.main(["regenerate", "--shader-set", "fsr3"]), 2)
            self.assertIn("--dxc", stderr.getvalue())
        with self.subTest(case="recompile needs --dxc"):
            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                self.assertEqual(shader_embed.main(["verify", "--shader-set", "fsr3", "--recompile"]), 2)
            self.assertIn("--dxc", stderr.getvalue())
        with self.subTest(case="a verification error exits 1"):
            with tempfile.TemporaryDirectory(prefix="nakagawa-dxc-manifest-") as temp:
                bad = Path(temp) / "manifest.json"
                bad.write_text(json.dumps({"schema_version": 1, "shaders": []}), encoding="utf-8")
                stderr = io.StringIO()
                with contextlib.redirect_stderr(stderr):
                    rc = shader_embed.main(["verify", "--shader-set", "fsr3", "--manifest", str(bad)])
                self.assertEqual(rc, 1, stderr.getvalue())
        with self.subTest(case="a non-pinned dxc is a SKIP"):
            with mock.patch.object(shader_embed, "dxc_version", return_value=not_pinned):
                stdout = io.StringIO()
                with contextlib.redirect_stdout(stdout):
                    rc = shader_embed.main(
                        ["verify", "--shader-set", "fsr3", "--recompile", "--dxc", "dxc"]
                    )
            self.assertEqual(rc, 77, stdout.getvalue())
            self.assertIn("SKIP byte reproduction", stdout.getvalue())
        with self.subTest(case="regenerate refuses a non-pinned dxc"):
            with mock.patch.object(shader_embed, "dxc_version", return_value=not_pinned):
                stderr = io.StringIO()
                with contextlib.redirect_stderr(stderr):
                    rc = shader_embed.main(["regenerate", "--shader-set", "fsr3", "--dxc", "dxc"])
            self.assertEqual(rc, 2, stderr.getvalue())
        with self.subTest(case="fsr3 verify dispatches to the dxc path"):
            stdout = io.StringIO()
            with contextlib.redirect_stdout(stdout):
                rc = shader_embed.main(["verify", "--shader-set", "fsr3"])
            self.assertEqual(rc, 0, stdout.getvalue())
            self.assertIn("fsr3 shader provenance verified", stdout.getvalue())

    def test_regenerate_dxc_writes_the_schema_two_manifest(self) -> None:
        # Built from the tool's own pin, so a compiler update leaves this test alone.
        release = shader_embed.DXC_RELEASE
        pinned = f"libdxcompiler.so: 1.0(1-{release['commit'][:8]})({release['version']})"
        with tempfile.TemporaryDirectory(prefix="nakagawa-regenerate-dxc-") as temp:
            root = Path(temp)
            for _, source, embedded in shader_embed.FSR3_SHADERS:
                (root / source).parent.mkdir(parents=True, exist_ok=True)
                (root / source).write_text("// project-authored synthetic source\n", encoding="utf-8")
                (root / embedded).parent.mkdir(parents=True, exist_ok=True)
            (root / "third_party/one.h").write_text("// project-authored\n", encoding="utf-8")
            with mock.patch.object(shader_embed, "dxc_version", return_value=pinned), \
                    mock.patch.object(shader_embed, "compile_dxc", return_value=bytes.fromhex("03022307")), \
                    mock.patch.object(shader_embed, "include_closure", return_value=["third_party/one.h"]):
                shader_embed.regenerate_dxc(root, root / "manifest.json", "dxc")
            manifest = json.loads((root / "manifest.json").read_text(encoding="utf-8"))
            self.assertEqual(manifest["schema_version"], 2)
            self.assertEqual(manifest["compiler"]["release"], shader_embed.DXC_RELEASE)
            self.assertEqual(manifest["compiler"]["options"], list(shader_embed.DXC_OPTIONS))
            self.assertEqual(len(manifest["shaders"]), len(shader_embed.FSR3_SHADERS))
            self.assertEqual(manifest["shaders"][0]["includes"][0]["path"], "third_party/one.h")

    def test_compiler_invocations_carry_the_build_contract(self) -> None:
        recorded: list[tuple[list[str], dict[str, object]]] = []

        def fake_run(args: list[str], **kwargs: object) -> subprocess.CompletedProcess:
            recorded.append((list(args), kwargs))
            target = args[args.index("-Fo") + 1] if "-Fo" in args else args[args.index("-o") + 1]
            Path(target).write_bytes(b"rebuilt")
            return subprocess.CompletedProcess(args, 0)

        with tempfile.TemporaryDirectory(prefix="nakagawa-invocation-") as temp:
            root = Path(temp) / "repo"
            (root / "shaders").mkdir(parents=True)
            (root / "shaders" / "x.comp.hlsl").write_text("", encoding="utf-8")
            output = Path(temp) / "x.spv"
            with mock.patch.object(shader_embed.subprocess, "run", side_effect=fake_run):
                self.assertEqual(shader_embed.compile_dxc("dxc", root, Path("shaders/x.comp.hlsl"), output), b"rebuilt")
            argv, kwargs = recorded[-1]
            self.assertEqual(argv[0], "dxc")
            self.assertEqual(kwargs["cwd"], root / "shaders")
            self.assertEqual(argv[argv.index("-Fo") + 1], str(output))
            self.assertEqual(len([a for a in argv if a == "-D"]), len(shader_embed.FSR3_DEFINES))
            self.assertIn("FFX_GPU=1", argv)

            gpu = Path(temp) / "gpu"
            (gpu / "shaders").mkdir(parents=True)
            (gpu / "shaders" / "x.vert").write_text("", encoding="utf-8")
            with mock.patch.object(shader_embed.subprocess, "run", side_effect=fake_run):
                data = shader_embed.compile_shader(
                    "glslc", gpu / "shaders" / "x.vert", Path(temp) / "x.inc", gpu, ("ONE=1",)
                )
            self.assertEqual(data, b"rebuilt")
            argv, kwargs = recorded[-1]
            self.assertEqual(argv[0], "glslc")
            self.assertEqual(argv[1], f"--target-env={shader_embed.TARGET_ENV}")
            self.assertIn("-DONE=1", argv)
            self.assertIn(str(Path("shaders/x.vert")), argv)
            self.assertEqual(kwargs["cwd"], gpu)

    def test_include_closure_excludes_the_source_and_sorts(self) -> None:
        names = [f"third_party/parts/part{i}.h" for i in range(10)]
        with tempfile.TemporaryDirectory(prefix="nakagawa-closure-") as temp:
            root = Path(temp) / "repo"
            (root / "shaders").mkdir(parents=True)
            source_rel = Path("shaders/one.comp.hlsl")
            (root / source_rel).write_text("", encoding="utf-8")

            def fake_preprocess(args: list[str], **_kwargs: object) -> subprocess.CompletedProcess:
                out = Path(args[args.index("-Fi") + 1])
                markers = ['#line 1 "one.comp.hlsl"'] + [f'#line {i} "{name}"' for i, name in enumerate(names)]
                out.write_text("\n".join(markers) + "\n", encoding="utf-8")
                return subprocess.CompletedProcess(args, 0)

            with mock.patch.object(shader_embed.subprocess, "run", side_effect=fake_preprocess):
                closure = shader_embed.include_closure("dxc", root, source_rel, Path(temp))
        self.assertEqual(closure, sorted(f"shaders/{name}" for name in names))
        self.assertNotIn(source_rel.as_posix(), closure)

    def test_include_closure_reads_every_marker_line(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nakagawa-closure-") as temp:
            root = Path(temp) / "repo"
            (root / "shaders").mkdir(parents=True)
            (root / "third_party").mkdir()
            source_rel = Path("shaders/two.comp.hlsl")
            (root / source_rel).write_text("", encoding="utf-8")

            def fake_preprocess(args: list[str], **_kwargs: object) -> subprocess.CompletedProcess:
                out = Path(args[args.index("-Fi") + 1])
                out.write_text(
                    '#line 1 "two.comp.hlsl"\n#line 2 "third_party/first.h"\n'
                    '#line 3 "third_party/later.h"\n',
                    encoding="utf-8",
                )
                return subprocess.CompletedProcess(args, 0)

            with mock.patch.object(shader_embed.subprocess, "run", side_effect=fake_preprocess):
                closure = shader_embed.include_closure("dxc", root, source_rel, Path(temp))
        self.assertEqual(
            closure, ["shaders/third_party/first.h", "shaders/third_party/later.h"]
        )

    def test_an_include_outside_the_repository_is_a_named_error(self) -> None:
        # Under --recompile with the pinned DXC, a #line marker that resolves
        # outside the repository is a named verification error, not a traceback.
        pinned = "libdxcompiler.so: 1.10(5607-b6a4228f)(1.10.2611.19)"
        with tempfile.TemporaryDirectory(prefix="nakagawa-fsr3-test-") as temp:
            root = Path(temp) / "repo"
            root.mkdir()
            manifest_path = _fsr3_copy(root)
            embedded = {
                entry["source"]: entry["embedded"]
                for entry in json.loads(manifest_path.read_text(encoding="utf-8"))["shaders"]
            }

            def fake_compile(_dxc, root_, source_rel, _output, _defines):
                text = (root_ / embedded[source_rel.as_posix()]).read_text(encoding="ascii")
                return shader_embed.parse_embedding(text)

            def fake_preprocess(args, **_kwargs):
                out = Path(args[args.index("-Fi") + 1])
                out.write_text('#line 1 "' + "../" * 16 + 'outside.hlsl"\n', encoding="utf-8")
                return subprocess.CompletedProcess(args, 0)

            with mock.patch.object(shader_embed, "dxc_version", return_value=pinned), \
                    mock.patch.object(shader_embed, "compile_dxc", side_effect=fake_compile), \
                    mock.patch.object(shader_embed.subprocess, "run", side_effect=fake_preprocess):
                errors, skipped = shader_embed.verify_dxc(root, manifest_path, "dxc")
            self.assertIsNone(skipped)
            self.assertTrue(errors)
            for error in errors:
                self.assertIn("include outside the repository", error)


class Fsr3FrameGenerationShaderSetTests(unittest.TestCase):
    """The fsr3fg set: the same compiler and options as fsr3, its own defines, sources and manifest."""

    SET = shader_embed.DXC_SETS["fsr3fg"]

    def test_checked_in_set_matches_its_manifest(self) -> None:
        manifest_path, shaders, defines = self.SET
        errors, skipped = shader_embed.verify_dxc(shader_embed.ROOT, manifest_path, None, shaders, defines)
        self.assertEqual(errors, [])
        self.assertIsNone(skipped)
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        self.assertEqual(manifest["compiler"]["options"], list(shader_embed.DXC_OPTIONS))
        self.assertEqual(manifest["compiler"]["defines"], list(defines))
        self.assertEqual(len(manifest["shaders"]), 17)
        for entry in manifest["shaders"]:
            self.assertTrue(entry["source"].startswith("third_party/fidelityfx_sdk/framegeneration/"), entry)
            self.assertNotIn("debug_view", entry["source"])

    def test_the_upscaler_defines_do_not_verify_the_frame_generation_set(self) -> None:
        manifest_path, shaders, _ = self.SET
        errors, _ = shader_embed.verify_dxc(shader_embed.ROOT, manifest_path, None, shaders)
        self.assertIn("compiler defines does not match the build contract", errors)

    def test_a_changed_callbacks_header_is_rejected(self) -> None:
        manifest_path, shaders, defines = self.SET
        rel = "third_party/fidelityfx_sdk/framegeneration/fsr3/include/gpu/opticalflow/ffx_opticalflow_callbacks_hlsl.h"
        with tempfile.TemporaryDirectory(prefix="nakagawa-fsr3fg-test-") as temp:
            root = Path(temp)
            copied = _fsr3_copy(root, manifest_path)
            target = root / rel
            target.write_bytes(target.read_bytes().replace(b'[[vk::image_format("r32ui")]] ', b"", 1))
            errors, _ = shader_embed.verify_dxc(root, copied, None, shaders, defines)
            self.assertTrue(any(f"include {rel} SHA-256 mismatch" in error for error in errors), errors)

    def test_embeddings_recompile_with_the_pinned_dxc(self) -> None:
        dxc = os.environ.get("NK_DXC") or shutil.which("dxc")
        if not dxc:
            self.skipTest("no DXC (set NK_DXC to the pinned release)")
        if not shader_embed.dxc_is_pinned(shader_embed.dxc_version(dxc)):
            self.skipTest(f"{dxc} is not the pinned {shader_embed.DXC_RELEASE['tag']}")
        manifest_path, shaders, defines = self.SET
        errors, skipped = shader_embed.verify_dxc(shader_embed.ROOT, manifest_path, dxc, shaders, defines)
        self.assertEqual(errors, [])
        self.assertIsNone(skipped)


# ---- ge_powf: one text in src/rt/ge.c and shaders/psp_tnl.vert (#318, #1732) ----------------

GE_C = shader_embed.ROOT / "src" / "rt" / "ge.c"
TNL_VERT = shader_embed.GPU_DIR / "shaders" / "psp_tnl.vert"
POW_BLOCKS = (
    ("/* ---- BEGIN ge_pow helpers", "/* ---- END ge_pow helpers ---- */"),
    ("/* ---- BEGIN ge_powf (shared text) ---- */", "/* ---- END ge_powf ---- */"),
)
POW_TABLES = {"R": 92, "TH": 92, "TL": 92, "EH": 64, "EL": 64}


def _pow_blocks(text: str) -> list[str]:
    blocks = []
    for begin, end in POW_BLOCKS:
        start = text.find(begin)
        stop = text.find(end, start)
        blocks.append(text[start:stop + len(end)] if start >= 0 and stop >= 0 else "")
    return blocks


def _pow_tables(text: str) -> dict[str, list[int]]:
    tables = {}
    for name, body in re.findall(r"GE_POW_(\w+)\[\d+\]\s*=\s*(?:uint\[\d+\]\(|\{)(.*?)(?:\);|\};)",
                                 text, re.S):
        tables[name] = [int(word, 16) for word in re.findall(r"0x([0-9A-Fa-f]+)u", body)]
    return tables


def _f32(bits: int) -> float:
    value: float = struct.unpack("<f", struct.pack("<I", bits))[0]
    return value


def _f32_bits_nearest(value: Fraction) -> int:
    """The float32 nearest a positive value, ties to even, subnormals included."""
    if value == 0:
        return 0
    e = value.numerator.bit_length() - value.denominator.bit_length()
    while Fraction(2) ** e > value:
        e -= 1
    while Fraction(2) ** (e + 1) <= value:
        e += 1
    unit = Fraction(2) ** (max(e, -126) - 23)
    q = value / unit
    n = q.numerator // q.denominator
    rest = q - n
    if rest > Fraction(1, 2) or (rest == Fraction(1, 2) and n & 1):
        n += 1
    if e < -126:
        return n                      # subnormal; 1 << 23 is the smallest normal
    if n == 1 << 24:
        n >>= 1
        e += 1
    if e > 127:
        return 0x7F800000
    return ((e + 127) << 23) | (n & 0x7FFFFF)


def _pow_exact_bits(x_bits: int, y_bits: int) -> int:
    """Correctly rounded x^y for finite x > 0, y > 0: exact for integer y, else to 10^-70."""
    x, y = Fraction(_f32(x_bits)), Fraction(_f32(y_bits))
    if y.denominator == 1 and y <= 4096:
        return _f32_bits_nearest(x ** y.numerator)
    with localcontext() as ctx:
        ctx.prec = 90
        v = (Decimal(y.numerator) / Decimal(y.denominator) * (Decimal(x.numerator) / Decimal(x.denominator)).ln()).exp()
    return _f32_bits_nearest(Fraction(v))


# Inputs with known correctly rounded results: the edges of each range, exact powers, results
# near and below the smallest normal, the GE's float24 coefficients, and seeded random pairs.
POW_CASES = [
    (0x3F000000, 0x3F800000), (0x3F000000, 0x40000000), (0x3E800000, 0x3F000000),
    (0x3F000000, 0x43150000), (0x3F000000, 0x43160000), (0x3F000000, 0x42FD0000),
    (0x00000001, 0x3F800000), (0x0DA24260, 0x3E800000), (0x3F7FFFEF, 0x43800000),
    (0x3F800001, 0x41000000), (0x40000000, 0x40400000), (0x3F7FFFFF, 0x4B7FFFFF),
    (0x3F3504F3, 0x41200000), (0x3F3504F4, 0x41200000), (0x3F7F4FAE, 0x42F44700),
    (0x3F6E147B, 0x41000000), (0x3F733333, 0x42C80000), (0x3C23D70A, 0x40600000),
]
_seed = 0x1732
for _ in range(400):
    _seed = (_seed * 1103515245 + 12345) & 0x7FFFFFFF
    x_bits = 0x30000000 + _seed % 0x0F800000
    _seed = (_seed * 1103515245 + 12345) & 0x7FFFFFFF
    y_bits = (0x3E800000 + _seed % 0x05000000) & 0xFFFFFF00
    POW_CASES.append((x_bits, y_bits))

# The shader's copy compiled as C with the shader's own helper definitions (its 64-bit product
# from 32-bit limbs, as GLSL's umulExtended gives them), linked with the production ge.c.
POW_HARNESS_C = r"""
#define uint uint32_t
#define uvec2 ShV2
#define GE_POW_FN static
typedef struct { uint32_t x, y; } ShV2;
static ShV2 ge_v2(uint32_t h, uint32_t l) { ShV2 v; v.x = h; v.y = l; return v; }
static uint32_t floatBitsToUint(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float uintBitsToFloat(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static int findMSB(uint32_t v) { int n = -1; while (v) { n++; v >>= 1; } return n; }
static int ge_i(uint32_t v) { return (int)v; }
static uint32_t ge_u(int v) { return (uint32_t)v; }
static uint32_t ge_pow_mulhi(uint32_t a, uint32_t b) { return (uint32_t)(((uint64_t)a * b) >> 32); }
@TABLES@
@HELPERS@
static ShV2 ge_pow_mul(ShV2 a, ShV2 b) { return ge_pow_mul_limbs(a, b); }
@POWF@
#undef uvec2
#undef uint

static uint32_t s_seed = 0x1732u;
static uint32_t rnd(void) { s_seed = s_seed * 1664525u + 1013904223u; return s_seed; }

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "cases") == 0) {
        unsigned xb, yb;
        while (scanf("%x %x", &xb, &yb) == 2) {
            float x = uintBitsToFloat(xb), y = uintBitsToFloat(yb);
            printf("%08x %08x %08x %08x\n", xb, yb, floatBitsToUint(ge_pow_selftest_powf(x, y)),
                   floatBitsToUint(ge_powf(x, y)));
        }
        return 0;
    }
    unsigned long n = 2000000ul, differ = 0, mul_differ = 0;
    for (unsigned long k = 0; k < n; k++) {
        uint32_t xb, yb;
        switch (k % 5u) {
        case 0: xb = 0x3F000000u + (rnd() & 0x7FFFFFu); break;          /* [0.5, 1) */
        case 1: xb = 0x3F7F0000u + (rnd() & 0xFFFFu); break;            /* just below 1 */
        case 2: xb = rnd() % 0x3F800000u; break;                        /* (0, 1), subnormals too */
        case 3: xb = 0x3F800000u + (rnd() & 0x00FFFFFFu); break;        /* [1, 4) */
        default: xb = rnd(); break;                                     /* any bits */
        }
        yb = (k & 1u) ? ((0x3E800000u + rnd() % 0x05000000u) & 0xFFFFFF00u) : rnd();
        float x = uintBitsToFloat(xb), y = uintBitsToFloat(yb);
        uint32_t a = floatBitsToUint(ge_pow_selftest_powf(x, y)), b = floatBitsToUint(ge_powf(x, y));
        if (a != b && differ++ == 0)
            printf("FIRST x=%08x y=%08x ge.c=%08x shader=%08x\n", (unsigned)xb, (unsigned)yb,
                   (unsigned)a, (unsigned)b);
        uint32_t ma[2] = { rnd(), rnd() }, mb[2] = { rnd(), rnd() }, out[4];
        if ((k & 7u) == 0u) { ma[0] = 0xFFFFFFFFu; ma[1] = 0xFFFFFFFFu; }
        ge_pow_selftest_mul(ma, mb, out);
        if (out[0] != out[2] || out[1] != out[3]) mul_differ++;
    }
    printf("RANDOM n=%lu differ=%lu mul_differ=%lu\n", n, differ, mul_differ);
    return 0;
}
"""


# SPIR-V opcodes and operands the destination-read checks read (SPIR-V 1.0 with
# SPV_EXT_fragment_shader_interlock).
SPV_OP_CAPABILITY, SPV_OP_EXECUTION_MODE, SPV_OP_DECORATE, SPV_OP_VARIABLE = 17, 16, 71, 59
SPV_OP_BEGIN_INTERLOCK, SPV_OP_END_INTERLOCK = 5364, 5365
SPV_OP_ATOMIC_OR, SPV_OP_ATOMIC_XOR = 241, 242
SPV_CAP_PIXEL_INTERLOCK = 5378
SPV_MODE_EARLY_FRAGMENT_TESTS, SPV_MODE_PIXEL_ORDERED, SPV_MODE_PIXEL_UNORDERED = 9, 5366, 5367
SPV_DECORATION_COHERENT = 23


def spirv_instructions(embedded: str) -> list[tuple[int, tuple[int, ...]]]:
    """(opcode, operands) of every instruction of a checked-in embedding."""
    data = shader_embed.parse_embedding((shader_embed.GPU_DIR / embedded).read_text(encoding="ascii"))
    words = struct.unpack(f"<{len(data) // 4}I", data)
    out = []
    i = 5                                    # after the header
    while i < len(words):
        count = words[i] >> 16
        if count == 0:
            raise ValueError(f"{embedded}: zero-length instruction at word {i}")
        out.append((words[i] & 0xFFFF, tuple(words[i + 1:i + count])))
        i += count
    return out


class DstReadVariantTests(unittest.TestCase):
    """psp.frag's ordered destination-read variant (#2109) and the default module beside it."""

    # The default module, psp.frag built without SR_DST_INTERLOCK: a change meant for the variant
    # alone (an #ifdef) must not change it. A deliberate change to the default fragment stage
    # updates this hash; the last one is a triangle's mip level taken once per 4-pixel span
    # (#5779, v_uvbox as raw bits and v_vtxa), before it the color test's texture function and
    # filter computed in integers as ge.c's are (#3283, flag bit 20, the clamp bits in pc.cfg.y
    # bits 24-25), before that the GE logic operation applied after the blend and the dither (#3285, pc.bl.x
    # bits 24-28), and first the palette lookup of an 8888 render target read as CLUT32
    # (#3216, u_pal in set 3); the module is the same with and without the variant's #ifdef
    # blocks in the source.
    DEFAULT_FRAG_SPIRV_SHA256 = "536818d8bdc6d02d7756b673de7dd5029384061a76b6605fb78c7455cf94c37d"

    def manifest_entry(self, embedded: str) -> dict:
        manifest = shader_embed.load_manifest(shader_embed.MANIFEST)
        entries = [e for e in manifest["shaders"] if e.get("embedded") == embedded]
        self.assertEqual(len(entries), 1, embedded)
        entry: dict = entries[0]
        return entry

    def test_default_module_is_unchanged(self) -> None:
        entry = self.manifest_entry("psp_frag.inc")
        self.assertEqual(entry["spirv_sha256"], self.DEFAULT_FRAG_SPIRV_SHA256)
        self.assertNotIn("defines", entry)
        ops = {op for op, _ in spirv_instructions("psp_frag.inc")}
        self.assertFalse(ops & {SPV_OP_BEGIN_INTERLOCK, SPV_OP_END_INTERLOCK})

    def test_variant_is_ordered_early_and_coherent(self) -> None:
        entry = self.manifest_entry("psp_frag_rmw.inc")
        self.assertEqual(entry["source"], "shaders/psp.frag")
        self.assertEqual(entry["defines"], ["SR_DST_INTERLOCK"])
        ins = spirv_instructions("psp_frag_rmw.inc")
        ops = [op for op, _ in ins]
        self.assertEqual(ops.count(SPV_OP_BEGIN_INTERLOCK), 1)
        self.assertEqual(ops.count(SPV_OP_END_INTERLOCK), 1)
        self.assertLess(ops.index(SPV_OP_BEGIN_INTERLOCK), ops.index(SPV_OP_END_INTERLOCK))
        self.assertIn((SPV_OP_CAPABILITY, (SPV_CAP_PIXEL_INTERLOCK,)), ins)
        modes = {operands[1] for op, operands in ins if op == SPV_OP_EXECUTION_MODE}
        self.assertIn(SPV_MODE_PIXEL_ORDERED, modes)
        self.assertIn(SPV_MODE_EARLY_FRAGMENT_TESTS, modes)
        self.assertNotIn(SPV_MODE_PIXEL_UNORDERED, modes)
        # The one storage image (the target) is Coherent: a store is visible to the next critical
        # section's load without the Vulkan memory model.
        coherent = {operands[0] for op, operands in ins
                    if op == SPV_OP_DECORATE and operands[1] == SPV_DECORATION_COHERENT}
        variables = {operands[1] for op, operands in ins if op == SPV_OP_VARIABLE}
        self.assertEqual(len(coherent & variables), 1)
        # Shader-owned depth (#2109): the packed D16 buffer is read and written only by atomics
        # (two pixels share a word, outside each other's critical sections), and only in the
        # critical section: one atomic read and one atomic XOR, both between begin and end.
        begin, end = ops.index(SPV_OP_BEGIN_INTERLOCK), ops.index(SPV_OP_END_INTERLOCK)
        atomics = [i for i, op in enumerate(ops) if op in (SPV_OP_ATOMIC_OR, SPV_OP_ATOMIC_XOR)]
        self.assertEqual(sorted(ops[i] for i in atomics), [SPV_OP_ATOMIC_OR, SPV_OP_ATOMIC_XOR])
        self.assertTrue(all(begin < i < end for i in atomics))


class GePowfSharedTextTests(unittest.TestCase):
    def test_ge_c_and_the_tnl_shader_carry_one_text(self) -> None:
        ge_blocks = _pow_blocks(GE_C.read_text(encoding="utf-8"))
        vert_blocks = _pow_blocks(TNL_VERT.read_text(encoding="utf-8"))
        for ge_block, vert_block in zip(ge_blocks, vert_blocks, strict=True):
            self.assertTrue(ge_block, "ge.c lacks a ge_powf shared-text block")
            self.assertTrue(vert_block, "psp_tnl.vert lacks a ge_powf shared-text block")
            self.assertEqual(ge_block, vert_block)
        # Integer arithmetic only: no float operation the two languages could round differently.
        for block in ge_blocks:
            code = re.sub(r"/\*.*?\*/", "", block, flags=re.S)
            self.assertIsNone(re.search(r"\b(?:powf?|expf?|logf?|exp2f?|log2f?|fmaf?|sqrtf?)\s*\(", code))
            self.assertIsNone(re.search(r"\b(?:float|double)\s+[a-z_]+\s*=", code))

    def test_both_tables_hold_the_same_numbers(self) -> None:
        ge_tables = _pow_tables(GE_C.read_text(encoding="utf-8"))
        vert_tables = _pow_tables(TNL_VERT.read_text(encoding="utf-8"))
        for name, count in POW_TABLES.items():
            self.assertEqual(len(ge_tables.get(name, [])), count, name)
            self.assertEqual(ge_tables[name], vert_tables.get(name), name)

    @unittest.skipUnless(CC, "no C compiler on PATH")
    def test_shader_copy_gives_ge_c_bits_and_rounds_correctly(self) -> None:
        vert = TNL_VERT.read_text(encoding="utf-8")
        helpers, powf = _pow_blocks(vert)
        tables = "".join(
            f"static const uint32_t GE_POW_{name}[{len(values)}] = {{"
            + ", ".join(f"0x{v:08X}u" for v in values) + "};\n"
            for name, values in _pow_tables(vert).items()
        )
        source = GE_HARNESS_PRELUDE_C + POW_HARNESS_C.replace("@TABLES@", tables) \
            .replace("@HELPERS@", helpers).replace("@POWF@", powf)
        with tempfile.TemporaryDirectory(prefix="nakagawa-ge-powf-") as temp_name:
            exe = compile_ge_harness(Path(temp_name), source, "ge_powf_harness")
            random_run = subprocess.run([os.fspath(exe)], capture_output=True, text=True, check=True)
            cases = "".join(f"{x:08x} {y:08x}\n" for x, y in POW_CASES)
            case_run = subprocess.run([os.fspath(exe), "cases"], input=cases, capture_output=True,
                                      text=True, check=True)
        self.assertIn("RANDOM n=2000000 differ=0 mul_differ=0", random_run.stdout, random_run.stdout)
        lines = case_run.stdout.split()
        self.assertEqual(len(lines), 4 * len(POW_CASES))
        for i, (x_bits, y_bits) in enumerate(POW_CASES):
            ge_bits, shader_bits = int(lines[4 * i + 2], 16), int(lines[4 * i + 3], 16)
            want = _pow_exact_bits(x_bits, y_bits)
            self.assertEqual((ge_bits, shader_bits), (want, want),
                             f"pow({x_bits:08x}, {y_bits:08x}): ge.c {ge_bits:08x} shader {shader_bits:08x}"
                             f" correctly rounded {want:08x}")


if __name__ == "__main__":
    unittest.main()
