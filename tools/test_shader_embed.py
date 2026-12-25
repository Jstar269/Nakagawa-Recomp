# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Tests for deterministic checked-in Vulkan shader provenance."""

from __future__ import annotations

import contextlib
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


# ---- ge_light_pow: one text in src/rt/ge.c and shaders/psp_tnl.vert (#318, #5687) -------------

GE_C = shader_embed.ROOT / "src" / "rt" / "ge.c"
TNL_VERT = shader_embed.GPU_DIR / "shaders" / "psp_tnl.vert"
POW_BEGIN, POW_END = "/* ---- BEGIN ge_light_pow", "/* ---- END ge_light_pow ---- */"


def _pow_block(text: str) -> str:
    start = text.find(POW_BEGIN)
    stop = text.find(POW_END, start)
    return text[start:stop + len(POW_END)] if start >= 0 and stop >= 0 else ""


# The shader's copy compiled as C, linked with the production ge.c.
POW_HARNESS_C = r"""
#define GE_POW_FN static
static int floatBitsToInt(float f) { int32_t i; memcpy(&i, &f, 4); return i; }
static float intBitsToFloat(int i) { float f; memcpy(&f, &i, 4); return f; }
static float ge_f(int i) { return (float)i; }
static int ge_i(float f) { return (int)f; }
@POW@

static uint32_t s_seed = 0x5687u;
static uint32_t rnd(void) { s_seed = s_seed * 1664525u + 1013904223u; return s_seed; }

int main(void) {
    unsigned long n = 2000000ul, differ = 0, range = 0;
    for (unsigned long k = 0; k < n; k++) {
        uint32_t xb = (k & 1u) ? 0x3F000000u + (rnd() & 0x7FFFFFu) : rnd() % 0x3F800001u;
        uint32_t eb = 0x20000000u + rnd() % 0x3F800000u;      /* 2^-63 to 2^64 */
        float x = intBitsToFloat((int)xb), e = intBitsToFloat((int)eb);
        if (k % 7u == 0u) e = -e;
        float a = ge_light_pow_for_test(x, e), b = ge_light_pow(x, e);
        if (memcmp(&a, &b, 4) != 0) differ++;
        if (!(a >= 0.0f && a <= 1.0f)) range++;
    }
    printf("RANDOM n=%lu differ=%lu out_of_range=%lu\n", n, differ, range);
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
    # updates this hash; the last one is the partial write mask merged from the destination
    # (#3294, pc.bl.x bit 29, the mask in pc.bl.y bits 8-31), with the texture function in
    # integers under it, before it a triangle's mip level taken once per 4-pixel span
    # (#5779, v_uvbox as raw bits and v_vtxa), before that the color test's texture function and
    # filter computed in integers as ge.c's are (#3283, flag bit 20, the clamp bits in pc.cfg.y
    # bits 24-25), before that the GE logic operation applied after the blend and the dither (#3285, pc.bl.x
    # bits 24-28), and first the palette lookup of an 8888 render target read as CLUT32
    # (#3216, u_pal in set 3); the module is the same with and without the variant's #ifdef
    # blocks in the source.
    DEFAULT_FRAG_SPIRV_SHA256 = "b9a460b5c4f7a0892e2d17246229d81b26030ed734a102a2e0f4bac198618712"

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


class GeLightPowSharedTextTests(unittest.TestCase):
    def test_ge_c_and_the_tnl_shader_carry_one_text(self) -> None:
        ge_block = _pow_block(GE_C.read_text(encoding="utf-8"))
        self.assertTrue(ge_block, "ge.c lacks the ge_light_pow shared text")
        self.assertEqual(ge_block, _pow_block(TNL_VERT.read_text(encoding="utf-8")))
        # No library call, and one float operation (the product): nothing the two languages could
        # round differently or fuse.
        code = re.sub(r"/\*.*?\*/", "", ge_block, flags=re.S)
        self.assertIsNone(re.search(r"\b(?:powf?|expf?|logf?|exp2f?|log2f?|fmaf?|sqrtf?)\s*\(", code))
        self.assertEqual(re.findall(r"\bfloat\s+\w+\s*=[^;]*;", code), ["float p = ge_f(l) * e;"])

    @unittest.skipUnless(CC, "no C compiler on PATH")
    def test_shader_copy_gives_ge_c_bits(self) -> None:
        source = GE_HARNESS_PRELUDE_C + POW_HARNESS_C.replace(
            "@POW@", _pow_block(TNL_VERT.read_text(encoding="utf-8")))
        with tempfile.TemporaryDirectory(prefix="nakagawa-ge-light-pow-") as temp_name:
            exe = compile_ge_harness(Path(temp_name), source, "ge_light_pow_harness")
            run = subprocess.run([os.fspath(exe)], capture_output=True, text=True, check=True)
        self.assertIn("RANDOM n=2000000 differ=0 out_of_range=0", run.stdout, run.stdout)


if __name__ == "__main__":
    unittest.main()
