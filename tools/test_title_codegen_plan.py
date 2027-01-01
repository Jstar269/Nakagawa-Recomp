# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

from __future__ import annotations

import contextlib
import copy
import io
import json
import os
from pathlib import Path, PurePosixPath, PureWindowsPath
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import hle_manifest
import title_codegen_plan
import title_manifest
import test_public_title_isolation
from test_build_truth import _make_safe_temp_dir
from test_ci_test_shards import _posix_sh_env
from test_codegen_runtime_modules import OVERLAY_LINK, basic_code_overlay
from test_import_name_safety import build_synthetic_import_prx
from import_fixtures import build_module_elf
import nk_cli
from nk_core import package_cache
from nk_core import plain_names


class AceDeclarationSnapshotTests(unittest.TestCase):
    def test_ace_declarations_and_sidecars_are_snapshotted_for_codegen(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            stage = root / "staged-inputs"
            snapshot_names = set()
            for label in ("enhancement package", "code-hook package"):
                source_dir = root / label.replace(" ", "-")
                source_dir.mkdir()
                source = source_dir / "ace.json"
                source.write_bytes(b'{"id":"selected"}')
                sidecar = source.with_suffix(".symbols.json")
                sidecar.write_bytes(b'{"public_fixture":"original"}')
                snapshot = title_codegen_plan._stage_ace_declaration(source, stage, label)
                self.assertNotEqual(snapshot, source)
                self.assertEqual(snapshot.parent, stage)
                snapshot_names.add(snapshot.name)
                source.write_bytes(b'{"id":"edited"}')
                sidecar.write_bytes(b'{"public_fixture":"edited"}')
                self.assertEqual(snapshot.read_bytes(), b'{"id":"selected"}')
                self.assertEqual(snapshot.with_suffix(".symbols.json").read_bytes(),
                                 b'{"public_fixture":"original"}')
            self.assertEqual(len(snapshot_names), 2)

    def test_reusing_output_does_not_reuse_a_removed_symbol_map(self) -> None:
        class StopAtCacheOptions(Exception):
            pass

        manifest_path = ROOT / "assets" / "titles" / "synthetic.json"
        manifest = title_manifest.load_manifest(manifest_path)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve()
            reused = root / "reused"
            make_root = _make_safe_temp_dir("nk-ace-")
            self.addCleanup(shutil.rmtree, make_root)
            elf = root / "fixture.elf"
            elf.write_bytes(b"synthetic executable")
            declaration = root / "timing.json"
            document = json.dumps({
                "schema_version": 1, "id": "synth.overlay.fps",
                "display_name": "Synthetic Frame Rate Overlay", "version": "1.0.0",
                "category": "presentation_only", "target_title_id": "*",
                "capabilities": ["hud_overlay", "fps_counter"],
            })
            declaration.write_text(document, encoding="utf-8")
            sidecar = declaration.with_suffix(".symbols.json")
            sidecar.write_text('{"fixture":"0x08804000"}', encoding="utf-8")
            expected_map = package_cache.sha256_file(sidecar)
            options: list[dict[str, object]] = []
            snapshots: list[Path] = []
            cache_options = title_codegen_plan._cache_codegen_options

            def observe_cache(*args, **kwargs):
                snapshots.append(kwargs["enhancement_package_path"])
                options.append(cache_options(*args, **kwargs))
                raise StopAtCacheOptions

            with (
                mock.patch.dict(os.environ, {"CC": "gcc", "NK_BUILD_ROOT": str(make_root),
                                            "PATH": os.environ.get("PATH", "")}, clear=True),
                mock.patch.object(title_codegen_plan, "_make_input_images",
                                  return_value=([], {}, [], [])),
                mock.patch.object(title_codegen_plan, "_version_identity",
                                  return_value=("tool", "tool 1")),
                mock.patch.object(title_codegen_plan.shutil, "which", return_value="tool"),
                mock.patch.object(title_codegen_plan, "_cache_codegen_options",
                                  side_effect=observe_cache),
            ):
                for build_number, output in enumerate((reused, reused, root / "fresh")):
                    if build_number == 1:
                        sidecar.unlink()
                    with self.assertRaises(StopAtCacheOptions):
                        title_codegen_plan.build_package(
                            manifest, manifest_path=manifest_path, game_elf=elf,
                            output_dir=output, game_name="synthetic",
                            enhancement_package_path=declaration,
                        )

            key = "enhancement_symbol_map_sha256"
            self.assertEqual(len(options), 3)
            self.assertEqual(options[0][key], expected_map)
            self.assertNotIn(key, options[2])
            self.assertNotIn(key, options[1])
            self.assertEqual(options[1], options[2])
            self.assertEqual(len(set(snapshots)), 3)
            self.assertTrue(all(not path.exists() for path in snapshots))
            self.assertEqual(declaration.read_text(encoding="utf-8"), document)

    def test_explicit_map_snapshot_feeds_cache_and_package_make(self) -> None:
        class StopAtMake(Exception):
            pass

        manifest_path = ROOT / "assets" / "titles" / "synthetic.json"
        manifest = title_manifest.load_manifest(manifest_path)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve()
            output = root / "out"
            make_root = _make_safe_temp_dir("nk-ace-")
            self.addCleanup(shutil.rmtree, make_root)
            elf = root / "fixture.elf"
            elf.write_bytes(b"synthetic executable")
            declaration = root / "timing.json"
            declaration.write_text(json.dumps({
                "schema_version": 1, "id": "synth.overlay.fps",
                "display_name": "Synthetic Frame Rate Overlay", "version": "1.0.0",
                "category": "presentation_only", "target_title_id": "*",
                "capabilities": ["hud_overlay", "fps_counter"],
            }), encoding="utf-8")
            declaration.with_suffix(".symbols.json").write_text("ignored", encoding="utf-8")
            guest_map = root / "selected.map"
            original = b"fixture = 0x08804000;\n"
            guest_map.write_bytes(original)
            digest = package_cache.sha256_file(guest_map)
            snapshots: list[Path] = []
            arguments = f'--symbol-map "{guest_map.as_posix()}" --nan-trap'

            def cache_options(**kwargs):
                snapshot = kwargs["staged_symbol_map"]
                snapshots.append(snapshot)
                guest_map.write_bytes(b"fixture = 0x08804040;\n")
                options = title_codegen_plan._cache_codegen_options(
                    kwargs["plan"], selected_optional=kwargs["selected_optional"],
                    funcs_per_chunk=kwargs["funcs_per_chunk"],
                    enhancement_package_path=kwargs["enhancement_package_path"],
                    staged_symbol_map=snapshot,
                )
                self.assertEqual(options["enhancement_explicit_symbol_map_sha256"], digest)
                self.assertEqual(options["codegen_user_args"], arguments)
                self.assertNotIn("enhancement_symbol_map_sha256", options)
                return {}, options, {}

            run = subprocess.run

            def inspect_make(command, **kwargs):
                if "pipeline" not in command:
                    return run(command, **kwargs)
                snapshot, = snapshots
                self.assertNotEqual(snapshot, guest_map)
                self.assertEqual(snapshot.read_bytes(), original)
                self.assertIn(f"SYMBOL_MAP={snapshot.as_posix()}", command)
                self.assertIn(f"CODEGEN_USER_ARGS={arguments} --symbol-map={snapshot.as_posix()}", command)
                self.assertEqual(command[-1], "pipeline")
                self.assertFalse(Path(kwargs["env"]["ENHANCEMENT_PACKAGE"])
                                 .with_suffix(".symbols.json").exists())
                raise StopAtMake

            with (
                mock.patch.dict(os.environ, {"CC": "gcc", "SYMBOL_MAP": "ignored.map",
                                            "CODEGEN_USER_ARGS": arguments,
                                            "NK_BUILD_ROOT": str(make_root),
                                            "PATH": os.environ.get("PATH", "")}, clear=True),
                mock.patch.object(title_codegen_plan, "_version_identity",
                                  return_value=("tool", "tool 1")),
                mock.patch.object(title_codegen_plan.shutil, "which", return_value="tool"),
                mock.patch.object(title_codegen_plan, "_cache_key_for_build", side_effect=cache_options),
                mock.patch.object(title_codegen_plan.subprocess, "run", side_effect=inspect_make),
            ):
                with self.assertRaises(StopAtMake):
                    title_codegen_plan.build_package(
                        manifest, manifest_path=manifest_path, game_elf=elf,
                        output_dir=output, game_name="synthetic", aot_stage=True,
                        enhancement_package_path=declaration,
                    )
            self.assertEqual(len(snapshots), 1)
            self.assertFalse(snapshots[0].exists())
            self.assertEqual(guest_map.read_bytes(), b"fixture = 0x08804040;\n")

    def test_make_gets_the_shared_build_root_under_a_name_it_can_take(self) -> None:
        """#5697: the folder nk_cli names reaches Make, a space or another letter above it or not."""
        class StopAtMake(Exception):
            pass

        manifest_path = ROOT / "assets" / "titles" / "synthetic.json"
        manifest = title_manifest.load_manifest(manifest_path)
        run = subprocess.run
        plain = _make_safe_temp_dir("nk-shared-")
        self.addCleanup(shutil.rmtree, plain)
        with tempfile.TemporaryDirectory() as directory:
            elf = Path(directory) / "fixture.elf"
            elf.write_bytes(b"synthetic executable")
            for number, (given, expected) in enumerate((
                (str(plain / "data" / "fonts-1"), (plain / "data" / "fonts-1").as_posix()),
                (str(plain / "José's data" / "fonts-1"), (plain / "safe" / "fonts-1").as_posix()),
                ("build/scratch", "build/scratch"),
                (None, None),
            )):
                seen: list[str | None] = []

                def inspect_make(command, seen=seen, **kwargs):
                    if "pipeline" not in command:
                        return run(command, **kwargs)
                    seen.append(kwargs["env"].get("BUILD_ROOT"))
                    raise StopAtMake

                environment = {"CC": "gcc", "NK_BUILD_ROOT": str(plain / "safe"),
                               "PATH": os.environ.get("PATH", "")}
                if given is not None:
                    environment["BUILD_ROOT"] = given
                with (
                    self.subTest(given=given),
                    mock.patch.dict(os.environ, environment, clear=True),
                    mock.patch.object(title_codegen_plan, "_make_input_images",
                                      return_value=([], {}, [], [])),
                    mock.patch.object(title_codegen_plan, "_version_identity",
                                      return_value=("tool", "tool 1")),
                    mock.patch.object(title_codegen_plan.shutil, "which", return_value="tool"),
                    mock.patch.object(title_codegen_plan, "_cache_key_for_build",
                                      return_value=({}, {}, {})),
                    mock.patch.object(title_codegen_plan.subprocess, "run", side_effect=inspect_make),
                ):
                    with self.assertRaises(StopAtMake):
                        title_codegen_plan.build_package(
                            manifest, manifest_path=manifest_path, game_elf=elf,
                            output_dir=plain / f"out-{number}", game_name="synthetic", aot_stage=True,
                        )
                    self.assertEqual(seen, [expected])

    def test_ignored_adjacent_maps_are_not_read_or_copied(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "ace.json"
            source.with_suffix(".symbols.json").write_bytes(b"ignored input")
            for name, declaration, read_map in (
                ("published", '{"published_package":1}', True),
                ("explicit", '{"id":"private"}', False),
            ):
                with self.subTest(name=name):
                    source.write_text(declaration, encoding="utf-8")
                    with mock.patch.object(title_codegen_plan.shutil, "copyfile",
                                           wraps=title_codegen_plan.shutil.copyfile) as copy:
                        staged = title_codegen_plan._stage_ace_declaration(
                            source, root / "stage", name, read_symbol_map=read_map)
                    # Staging resolves the source even when TEMP uses an 8.3 alias.
                    copy.assert_called_once_with(source.resolve(), staged)
                    self.assertFalse(staged.with_suffix(".symbols.json").exists())


class TitleCodegenPlanTests(unittest.TestCase):
    def setUp(self) -> None:
        self.hst_path = ROOT / "assets" / "titles" / "hst-ucus98701.json"
        self.synthetic_path = ROOT / "assets" / "titles" / "synthetic.json"
        self.synthetic = title_manifest.validate_manifest(
            title_manifest.load_manifest(self.synthetic_path)
        )
        # Opt-in by *tracked bytes*, never by directory presence (#335): a
        # developer's gitignored lookalike must not silently stand in for the
        # private fixture, and validating an arbitrary private file in setUp
        # must not error unrelated tests.
        self.hst = (
            title_manifest.validate_manifest(title_manifest.load_manifest(self.hst_path))
            if test_public_title_isolation.is_tracked("assets/titles/hst-ucus98701.json")
            else None
        )

    def plan(self, manifest=None, **overrides):
        values = {
            "game_name": "synthetic",
            "game_elf": Path("tests/fixtures/synthetic.elf"),
            "build_dir": Path("build/synthetic"),
            "module_dir": None,
            "psp_header": None,
            "codegen_profile": None,
            "include_optional_modules": set(),
            "funcs_per_chunk": 2000,
        }
        values.update(overrides)
        selected = self.synthetic if manifest is None else manifest
        return title_codegen_plan.build_plan(selected, **values)

    def test_package_build_command_runs_the_chosen_job_count(self) -> None:
        self.assertEqual(
            title_codegen_plan._make_build_command("mingw32-make", "compile", jobs=6),
            ["mingw32-make", "--no-print-directory", "-j6", "compile"],
        )
        self.assertEqual(
            title_codegen_plan._make_build_command("make", "compile", jobs=3, dry_run=True),
            ["make", "--no-print-directory", "-j3", "-n", "compile"],
        )

    def test_package_build_targets_split_generation_from_compilation(self) -> None:
        targets = title_codegen_plan._make_build_targets
        self.assertEqual(targets(native_only=False), ("pipeline", "compile"))
        self.assertEqual(targets(native_only=True), ("compile",))
        self.assertEqual(targets(native_only=False, aot_stage=True), ("pipeline",))
        self.assertEqual(targets(native_only=True, aot_stage=True), ("pipeline",))

    def test_the_compile_steps_are_read_from_the_files_make_wrote(self) -> None:
        """#4265: one build's log says how long compiling, linking and the fonts took."""
        second = 1_000_000_000
        began = 1_000 * second
        with tempfile.TemporaryDirectory() as temporary:
            build = Path(temporary)
            fonts = build / "project-font"
            fonts.mkdir()

            def write(name: str, after_seconds: float) -> None:
                path = build / name
                path.write_bytes(b"x")
                made = began + int(after_seconds * second)
                os.utime(path, ns=(made, made))

            def steps() -> tuple[dict[str, float], str]:
                found: tuple[dict[str, float], str] = title_codegen_plan._compile_steps(
                    build, build / "game", fonts, began, began + 100 * second)
                return found

            # Nothing linked: the list, the program and the fonts are an earlier build's.
            for name in ("link-objects.rsp", "game", "project-font/old.pgf"):
                write(name, -5)
            self.assertEqual(steps(), ({"compile": 100.0}, "no fonts made"))
            write("link-objects.rsp", 80)
            write("game", 95)
            write("project-font/one.pgf", 20)
            write("project-font/two.pgf", 50.5)
            measured, note = steps()
            self.assertEqual(measured, {"compile": 80.0, "link": 15.0, "copy": 5.0})
            self.assertEqual(note, "2 fonts made beside the compiling, the last after 50.5 s")
        plan = title_codegen_plan.package_build_plan(cpu_count=24, available_bytes=64 * 1024**3)
        self.assertEqual(
            title_codegen_plan._build_times_line({"analysis": 1.0, **measured}, note, plan),
            "PACKAGE_BUILD_TIMES: analysis 1.0 s, compile 80.0 s, link 15.0 s, copy 5.0 s, total 101.0 s; "
            "2 fonts made beside the compiling, the last after 50.5 s; 8 compile jobs (limit: max)")
        plan = title_codegen_plan.package_build_plan(cpu_count=3, available_bytes=64 * 1024**3)
        self.assertTrue(title_codegen_plan._build_times_line(measured, note, plan).endswith(
            "; 3 compile jobs (limit: cpu)"))

    def test_package_build_jobs_follow_memory_and_cpus(self) -> None:
        gib = 1024**3
        jobs = title_codegen_plan.package_build_jobs
        cases = (
            # (logical CPUs, available bytes, expected jobs)
            (24, 22 * gib, 6),          # the measured PC: memory bound
            (24, 28 * gib, 8),          # never above eight jobs
            (24, 64 * gib, 8),
            (4, 64 * gib, 4),           # CPU bound
            (24, 10 * gib, 2),
            (24, 11 * gib, 3),
            (24, 11 * gib - 1, 2),      # floor((11 GiB - 1 - 2 GiB) / 3 GiB) = 2
            (24, 5 * gib, 1),           # exactly one job beside the reserve
            (24, 6 * gib, 1),           # never below one job
            (24, 3 * gib, 1),           # less than the reserve
            (1, 64 * gib, 1),
            (0, 64 * gib, 1),           # an unknown CPU count is one CPU
            (None, 64 * gib, 1),
        )
        for cpus, available, expected in cases:
            with self.subTest(cpus=cpus, available=available):
                chosen, reason = jobs(cpu_count=cpus, available_bytes=available)
                self.assertEqual(chosen, expected)
                self.assertIn("GB memory available", reason)

    def test_package_build_jobs_without_a_memory_reading_keep_two(self) -> None:
        jobs = title_codegen_plan.package_build_jobs
        self.assertEqual(jobs(cpu_count=24, available_bytes=None)[0], 2)
        self.assertEqual(jobs(cpu_count=1, available_bytes=None)[0], 1)
        self.assertIn("unknown", jobs(cpu_count=24, available_bytes=None)[1])

    def test_package_build_jobs_override_is_clamped(self) -> None:
        jobs = title_codegen_plan.package_build_jobs
        gib = 1024**3
        for override, expected in (("3", 3), (" 5 ", 5), ("8", 8), ("32", 8), ("0", 1), ("-4", 1)):
            with self.subTest(override=override):
                chosen, reason = jobs(cpu_count=2, available_bytes=5 * gib, override=override)
                self.assertEqual(chosen, expected)
                self.assertIn("NK_PACKAGE_JOBS=", reason)
        # An empty or unreadable override is ignored, and the log says so.
        self.assertEqual(jobs(cpu_count=24, available_bytes=22 * gib, override="")[0], 6)
        chosen, reason = jobs(cpu_count=24, available_bytes=22 * gib, override="many")
        self.assertEqual(chosen, 6)
        self.assertIn("ignored NK_PACKAGE_JOBS='many'", reason)

    def test_object_key_workers_follow_cpus_within_the_memory_budget(self) -> None:
        workers = title_codegen_plan.object_key_workers
        gib = 1024**3
        reserve = title_codegen_plan.PACKAGE_BUILD_RESERVED_BYTES
        # No fixed ceiling: with the memory for them, a 64-CPU host keys on 64 workers, not 16.
        self.assertFalse(hasattr(title_codegen_plan, "OBJECT_KEY_MAX_WORKERS"))
        for cpus in (1, 4, 6, 24, 64, 256):
            with self.subTest(cpus=cpus):
                self.assertEqual(workers(cpus, available_bytes=reserve + 256 * gib), cpus)
        self.assertEqual(workers(None), 1)
        self.assertEqual(workers(0), 1)

    def test_object_key_workers_keep_the_memory_budget(self) -> None:
        workers = title_codegen_plan.object_key_workers
        gib = 1024**3
        reserve = title_codegen_plan.PACKAGE_BUILD_RESERVED_BYTES
        per_worker = title_codegen_plan.OBJECT_KEY_WORKER_BYTES
        # Many CPUs, little free memory: the memory bounds the workers.
        self.assertEqual(workers(64, available_bytes=reserve + 10 * per_worker), 10)
        self.assertEqual(workers(64, available_bytes=reserve + gib), gib // per_worker)
        self.assertEqual(workers(256, available_bytes=reserve + 3 * per_worker + 1), 3)
        # Not even one worker fits beside the reserve, or memory is below it: still one.
        self.assertEqual(workers(64, available_bytes=reserve), 1)
        self.assertEqual(workers(64, available_bytes=gib), 1)
        # Never more workers than CPUs, whatever the memory.
        self.assertEqual(workers(4, available_bytes=reserve + 100 * gib), 4)
        # No memory reading: the fixed two the job count falls back to.
        self.assertEqual(workers(64, available_bytes=None), 2)
        self.assertEqual(workers(1, available_bytes=None), 1)

    def test_object_key_workers_respect_the_build_speed(self) -> None:
        workers = title_codegen_plan.object_key_workers
        gib = 1024**3
        plenty = title_codegen_plan.PACKAGE_BUILD_RESERVED_BYTES + 256 * gib
        background = title_codegen_plan.PACKAGE_BUILD_BACKGROUND_JOBS
        # Background keeps to its job count however many CPUs and however much memory.
        self.assertEqual(workers(64, available_bytes=plenty, speed="background", jobs=background),
                         background)
        self.assertEqual(workers(64, available_bytes=plenty, speed="background"), background)
        self.assertEqual(workers(64, available_bytes=plenty, speed="background", jobs=1), 1)
        self.assertEqual(workers(1, available_bytes=plenty, speed="background", jobs=2), 1)
        # Balanced and Fastest key on every CPU the memory allows, past their job counts.
        for speed in ("balanced", "fastest", None):
            with self.subTest(speed=speed):
                self.assertEqual(workers(64, available_bytes=plenty, speed=speed, jobs=8), 64)

    def test_package_job_bytes_follow_the_chunk_target(self) -> None:
        job_bytes = title_codegen_plan.package_job_bytes
        gib = 1024**3
        self.assertEqual(job_bytes("4000000"), 768 * 1024**2)  # floor, 1.45x the 531 MiB peak
        self.assertEqual(job_bytes("8000000"), 8_000_000 * 200)
        self.assertEqual(job_bytes("50000000"), 3 * gib)       # ceiling
        for unbounded in (None, "", "0", "-1", "many"):
            with self.subTest(target=unbounded):
                self.assertEqual(job_bytes(unbounded), title_codegen_plan.PACKAGE_BUILD_JOB_BYTES)

    def test_size_bounded_chunks_let_a_loaded_host_run_more_jobs(self) -> None:
        # 7.6 GB free (measured on a busy host): one 3 GB job for count-based chunks, seven
        # 768 MiB jobs for 4 MB chunks.
        jobs = title_codegen_plan.package_build_jobs
        free = int(7.6 * 1024**3)
        self.assertEqual(jobs(cpu_count=24, available_bytes=free)[0], 1)
        self.assertEqual(jobs(cpu_count=24, available_bytes=free,
                              job_bytes=title_codegen_plan.package_job_bytes("4000000"))[0], 7)

    def test_an_oversized_unit_raises_the_compile_job_budget(self) -> None:
        # #1730: a body over the unit budget is a unit of its own; its job is budgeted from
        # its own size, past the 3 GiB cap, so a host runs fewer such jobs at once.
        job_bytes = title_codegen_plan.compile_job_bytes
        per_byte = title_codegen_plan.PACKAGE_BUILD_OVERSIZED_UNIT_BYTES_PER_BYTE
        target = title_codegen_plan.package_job_bytes("4000000")
        self.assertEqual(job_bytes("4000000", 0), target)
        self.assertEqual(job_bytes("4000000", 3_900_000), target)
        # A chunk ends with the function that crosses its target: 4.04 MB is an ordinary unit.
        self.assertEqual(job_bytes("4000000", 4_040_000), target)
        self.assertEqual(job_bytes("4000000", 5_000_000), target)
        self.assertEqual(job_bytes("4000000", 5_000_001), 5_000_001 * per_byte)
        self.assertEqual(job_bytes("4000000", 20_000_000), 20_000_000 * per_byte)
        self.assertGreater(job_bytes("4000000", 20_000_000), title_codegen_plan.PACKAGE_BUILD_JOB_BYTES)
        jobs = title_codegen_plan.package_build_jobs
        free = 16 * 1024**3
        self.assertEqual(jobs(cpu_count=24, available_bytes=free,
                              job_bytes=job_bytes("4000000", 0))[0], 8)
        self.assertEqual(jobs(cpu_count=24, available_bytes=free,
                              job_bytes=job_bytes("4000000", 20_000_000))[0], 2)
        with tempfile.TemporaryDirectory() as temp:
            build = Path(temp)
            (build / "g_recomp_0.c").write_bytes(b"x" * 10)
            (build / "g_recomp_1.c").write_bytes(b"x" * 30)
            (build / "nk_lib_0123456789abcdef_2.c").write_bytes(b"x" * 50)
            (build / "nk_lib_other.c").write_bytes(b"x" * 90)
            (build / "h_recomp_0.c").write_bytes(b"x" * 70)
            self.assertEqual(title_codegen_plan._largest_generated_unit(build, "g"), 50)
            self.assertEqual(title_codegen_plan._largest_generated_unit(build / "none", "g"), 0)

    def test_a_mac_reads_its_free_memory_from_vm_stat(self) -> None:
        """macOS has no /proc/meminfo and no SC_AVPHYS_PAGES (#3390)."""
        report = ("Mach Virtual Memory Statistics: (page size of 16384 bytes)\n"
                  "Pages free:                               100.\n"
                  "Pages active:                            9000.\n"
                  "Pages inactive:                            20.\n"
                  "Pages speculative:                          3.\n"
                  "Pages wired down:                        5000.\n"
                  "Pages purgeable:                            4.\n")
        answers = ((subprocess.CompletedProcess(["vm_stat"], 0, report, ""), 127 * 16384),
                   (subprocess.CompletedProcess(["vm_stat"], 1, "", "no"), None))
        for answer, expected in answers:
            with self.subTest(returncode=answer.returncode), \
                    mock.patch.object(title_codegen_plan.sys, "platform", "darwin"), \
                    mock.patch("builtins.open", side_effect=FileNotFoundError), \
                    mock.patch.object(title_codegen_plan.os, "sysconf", create=True,
                                      side_effect=lambda name: {"SC_PAGE_SIZE": 4096}.get(name) or int(name)), \
                    mock.patch.object(title_codegen_plan.subprocess, "run", return_value=answer):
                self.assertEqual(title_codegen_plan.available_physical_memory(), expected)

    def test_a_mac_builds_with_homebrew_make(self) -> None:
        """macOS ships GNU Make 3.81 as `make`; Homebrew's current one is `gmake` (#3390)."""
        versions = {"/brew/gmake": "GNU Make 4.4.1", "/usr/make": "GNU Make 3.81"}

        def find(tools: dict[str, str], command: str | None = None) -> str:
            with mock.patch.object(title_codegen_plan.sys, "platform", "darwin"), \
                    mock.patch.object(title_codegen_plan.shutil, "which",
                                      side_effect=lambda name, path=None: tools.get(name)), \
                    mock.patch.object(title_codegen_plan, "_version_identity",
                                      side_effect=lambda tool, _label: (tool, versions[tool])):
                result = title_codegen_plan.find_make(command)
            assert isinstance(result, str)
            return result

        # The name find_make falls back to on the computer that runs this test.
        own = "mingw32-make" if os.name == "nt" else "make"
        self.assertEqual(find({"gmake": "/brew/gmake", own: "/usr/make"}), "/brew/gmake")
        self.assertEqual(find({"make": "/usr/make"}, "make"), "/usr/make")
        for tools, found in (({own: "/usr/make"}, "found GNU Make 3.81 at /usr/make"),
                             ({}, "is not available on PATH")):
            with self.subTest(tools=tools), \
                    self.assertRaises(title_codegen_plan.PackageRouteError) as refused:
                find(tools)
            self.assertEqual(refused.exception.code, "PACKAGE_TOOLCHAIN_MISSING")
            self.assertIn(found, str(refused.exception))
            self.assertIn("brew install make", str(refused.exception))

    def test_host_package_build_jobs_reads_the_environment(self) -> None:
        with mock.patch.dict(os.environ, {"NK_PACKAGE_JOBS": "3"}):
            self.assertEqual(title_codegen_plan._host_package_build_jobs()[0], 3)
        available = title_codegen_plan.available_physical_memory()
        if available is not None:
            self.assertGreater(available, 0)
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("NK_PACKAGE_JOBS", None)
            os.environ.pop("NK_PACKAGE_BUILD_SPEED", None)
            chosen, _reason = title_codegen_plan._host_package_build_jobs()
        self.assertGreaterEqual(chosen, 1)
        self.assertLessEqual(chosen, title_codegen_plan.PACKAGE_BUILD_MAX_JOBS)

    def test_planned_compile_objects_reads_a_make_dry_run(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            cwd = Path(temp)
            absolute = (cwd / "absolute path").as_posix()
            listing = "\n".join((
                '"python" tools/shader_embed.py verify',
                "gcc -O2 -MMD -MP -c src/rt/hle.c -o build/x/hle.o",
                f'gcc -O2 -I"{absolute}" -c "{absolute}/game_recomp_0.c" -o "{absolute}/game_recomp_0.o"',
                "gcc -O2 -c src/rt/hle.c -o build/x/hle.o",  # repeated: counted once
                "gcc -O2 -o build/x/game.exe @build/x/link-objects.rsp -lm",  # the link
                "gcc -c src/rt/ge.c -o \"build/x/ge.o\"",
                "gcc -o build/x/reordered.o -c src/rt/reordered.c",
                "gcc -MMD -MP -c src/rt/continued.c \\",
                "  -o build/x/continued.o",
            ))
            objects = title_codegen_plan.planned_compile_objects(listing, cwd)
        self.assertEqual(
            objects,
            [cwd / "build/x/hle.o", Path(absolute) / "game_recomp_0.o", cwd / "build/x/ge.o",
             cwd / "build/x/reordered.o", cwd / "build/x/continued.o"],
        )
        self.assertEqual(title_codegen_plan.planned_compile_objects("make: Nothing to be done", cwd), [])

    def test_compile_progress_counter_counts_written_objects(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            fresh = root / "fresh.o"
            in_flight = root / "in_flight.o"
            stale = root / "stale.o"
            stale.write_bytes(b"old object")
            os.utime(stale, ns=(1_000_000_000, 1_000_000_000))
            counter = title_codegen_plan.CompileProgressCounter([fresh, in_flight, stale])
            self.assertEqual(counter.total, 3)
            self.assertEqual(counter.completed(), 0)
            in_flight.write_bytes(b"")  # created by the assembler, not yet filled
            self.assertEqual(counter.completed(), 0)
            fresh.write_bytes(b"\x7fELF")
            self.assertEqual(counter.completed(), 1)
            stale.write_bytes(b"new object")
            self.assertEqual(counter.completed(), 2)
            in_flight.write_bytes(b"\x7fELF")
            self.assertEqual(counter.completed(), 3)

    def test_make_with_progress_appends_each_new_count(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            objects = [root / f"part{index}.o" for index in range(3)]
            progress = root / "progress.jsonl"
            # A stand-in for Make that writes the objects one at a time.
            script = (
                "import sys, time\n"
                "for path in sys.argv[1:]:\n"
                "    time.sleep(0.2)\n"
                "    open(path, 'wb').write(b'obj')\n"
                "time.sleep(0.2)\n"
            )
            returncode = title_codegen_plan._run_make_with_progress(
                [sys.executable, "-c", script, *map(str, objects)],
                cwd=root,
                env=os.environ.copy(),
                counter=title_codegen_plan.CompileProgressCounter(objects),
                progress_file=progress,
                jobs=4,
                cpus=24,
                poll_seconds=0.05,
            )
            rows = [json.loads(line) for line in progress.read_text(encoding="utf-8").splitlines()]
        self.assertEqual(returncode, 0)
        self.assertEqual(rows[0], {"completed": 0, "total": 3, "jobs": 4, "cpus": 24})
        self.assertEqual(rows[-1], {"completed": 3, "total": 3, "jobs": 4, "cpus": 24})
        completed = [row["completed"] for row in rows]
        self.assertEqual(completed, sorted(set(completed)), "each count is written once, in order")
        self.assertTrue(all(row["total"] == 3 for row in rows))

    def test_make_with_progress_records_what_bound_the_job_count(self) -> None:
        gib = 1024**3
        plan = title_codegen_plan.package_build_plan(
            cpu_count=24, available_bytes=4 * gib, job_bytes=title_codegen_plan.package_job_bytes("4000000"))
        self.assertEqual(plan.jobs, 2)
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            progress = root / "progress.jsonl"
            returncode = title_codegen_plan._run_make_with_progress(
                [sys.executable, "-c", "pass"],
                cwd=root,
                env=os.environ.copy(),
                counter=title_codegen_plan.CompileProgressCounter([root / "part.o"]),
                progress_file=progress,
                jobs=plan.jobs,
                cpus=24,
                plan=plan,
                poll_seconds=0.05,
            )
            first = json.loads(progress.read_text(encoding="utf-8").splitlines()[0])
        self.assertEqual(returncode, 0)
        self.assertEqual(first, {"completed": 0, "total": 1, "jobs": 2, "cpus": 24,
                                 "limit": "memory", "speed": "balanced", "free_gb": 4.0})

    def test_make_with_progress_survives_removed_progress_folder(self) -> None:
        # Removing the temporary progress folder mid-compile (or before the first line)
        # must not fail the build or abandon Make: drop unwritable lines, report once in
        # the build log, wait for Make to finish, and return Make's real exit code.
        for label, remove_before, expected_exit in (
            ("removed_after_first_line_ok", False, 0),
            ("removed_after_first_line_fail", False, 7),
            ("removed_before_first_line_ok", True, 0),
        ):
            with self.subTest(case=label), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                progress_dir = root / "nk-compile-progress"
                progress_dir.mkdir()
                progress = progress_dir / "compile-progress.jsonl"
                objects = [root / f"part{index}.o" for index in range(3)]
                done_marker = root / "make_finished.txt"
                if remove_before:
                    shutil.rmtree(progress_dir)
                script = (
                    "from pathlib import Path\n"
                    "import shutil, sys, time\n"
                    "progress_dir = Path(sys.argv[1])\n"
                    "progress_file = Path(sys.argv[2])\n"
                    "done_marker = Path(sys.argv[3])\n"
                    "exit_code = int(sys.argv[4])\n"
                    "objects = [Path(p) for p in sys.argv[5:]]\n"
                    "if progress_dir.exists():\n"
                    "    assert progress_file.is_file()\n"
                    "    assert progress_file.read_text(encoding='utf-8').splitlines()\n"
                    "    shutil.rmtree(progress_dir)\n"
                    "for path in objects:\n"
                    "    path.write_bytes(b'obj')\n"
                    "    time.sleep(0.15)\n"
                    "done_marker.write_text('finished', encoding='utf-8')\n"
                    "sys.exit(exit_code)\n"
                )
                build_log = io.StringIO()
                with contextlib.redirect_stdout(build_log):
                    returncode = title_codegen_plan._run_make_with_progress(
                        [
                            sys.executable, "-c", script,
                            str(progress_dir), str(progress), str(done_marker),
                            str(expected_exit), *map(str, objects),
                        ],
                        cwd=root,
                        env=os.environ.copy(),
                        counter=title_codegen_plan.CompileProgressCounter(objects),
                        progress_file=progress,
                        jobs=4,
                        cpus=24,
                        poll_seconds=0.05,
                    )
                self.assertEqual(returncode, expected_exit)
                self.assertEqual(done_marker.read_text(encoding="utf-8"), "finished")
                self.assertFalse(progress_dir.exists())
                notices = [
                    line for line in build_log.getvalue().splitlines()
                    if line.startswith("COMPILE_PROGRESS:")
                ]
                self.assertEqual(
                    notices,
                    ["COMPILE_PROGRESS: progress updates stopped (FileNotFoundError)."],
                    build_log.getvalue(),
                )
                self.assertNotIn(str(progress_dir), notices[0])

    def test_make_with_progress_handles_broken_stdout_and_non_ascii_path(self) -> None:
        # Printing the progress warning must never fail the build or abandon Make:
        # a non-ASCII temp path with strict ASCII stdout prints a fixed path-free ASCII
        # warning, a stdout that raises on write or flush is tolerated, and any other
        # post-start loop failure still waits for Make before propagating.
        make_script = (
            "from pathlib import Path\n"
            "import shutil, sys, time\n"
            "progress_dir = Path(sys.argv[1])\n"
            "done_marker = Path(sys.argv[2])\n"
            "exit_code = int(sys.argv[3])\n"
            "objects = [Path(p) for p in sys.argv[4:]]\n"
            "if progress_dir.exists():\n"
            "    shutil.rmtree(progress_dir)\n"
            "for path in objects:\n"
            "    path.write_bytes(b'obj')\n"
            "    time.sleep(0.12)\n"
            "done_marker.write_text('finished', encoding='utf-8')\n"
            "sys.exit(exit_code)\n"
        )

        # 1. Non-ASCII folder path + strict ASCII stdout (before Make and mid-compile, exit 0 and 7).
        for label, remove_before, expected_exit in (
            ("non_ascii_before_make_ok", True, 0),
            ("non_ascii_before_make_fail", True, 7),
            ("non_ascii_mid_compile_ok", False, 0),
            ("non_ascii_mid_compile_fail", False, 7),
        ):
            with self.subTest(case=label), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                progress_dir = root / "caf\u00e9-progress"
                progress_dir.mkdir()
                progress = progress_dir / "compile-progress.jsonl"
                objects = [root / f"part{index}.o" for index in range(2)]
                done_marker = root / "make_finished.txt"
                if remove_before:
                    shutil.rmtree(progress_dir)
                raw_out = io.BytesIO()
                strict_ascii = io.TextIOWrapper(raw_out, encoding="ascii", errors="strict")
                with contextlib.redirect_stdout(strict_ascii):
                    returncode = title_codegen_plan._run_make_with_progress(
                        [
                            sys.executable, "-c", make_script,
                            str(progress_dir), str(done_marker), str(expected_exit),
                            *map(str, objects),
                        ],
                        cwd=root,
                        env=os.environ.copy(),
                        counter=title_codegen_plan.CompileProgressCounter(objects),
                        progress_file=progress,
                        jobs=4,
                        cpus=24,
                        poll_seconds=0.05,
                    )
                strict_ascii.flush()
                captured = raw_out.getvalue().decode("ascii")
                self.assertEqual(returncode, expected_exit)
                self.assertEqual(done_marker.read_text(encoding="utf-8"), "finished")
                self.assertEqual(
                    captured.splitlines(),
                    ["COMPILE_PROGRESS: progress updates stopped (FileNotFoundError)."],
                )
                self.assertNotIn("caf", captured)
                self.assertNotIn(str(root), captured)

        # 2. Stdout raising OSError on write or ValueError on flush (before Make and mid-compile).
        class BrokenStdout:
            def __init__(self, *, write_exc: BaseException | None = None,
                         flush_exc: BaseException | None = None) -> None:
                self._write_exc = write_exc
                self._flush_exc = flush_exc

            def write(self, _text: str) -> int:
                if self._write_exc is not None:
                    raise self._write_exc
                return 0

            def flush(self) -> None:
                if self._flush_exc is not None:
                    raise self._flush_exc

        for label, remove_before, expected_exit, stream in (
            ("broken_stdout_before_make_ok", True, 0, BrokenStdout(write_exc=OSError("broken pipe"))),
            ("broken_stdout_before_make_fail", True, 7, BrokenStdout(write_exc=OSError("broken pipe"))),
            ("broken_stdout_mid_compile_ok", False, 0, BrokenStdout(write_exc=OSError("broken pipe"))),
            ("broken_stdout_mid_compile_fail", False, 7, BrokenStdout(write_exc=OSError("broken pipe"))),
            ("closed_stdout_flush_mid_fail", False, 7, BrokenStdout(flush_exc=ValueError("closed"))),
        ):
            with self.subTest(case=label), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                progress_dir = root / "nk-compile-progress"
                progress_dir.mkdir()
                progress = progress_dir / "compile-progress.jsonl"
                objects = [root / f"part{index}.o" for index in range(2)]
                done_marker = root / "make_finished.txt"
                if remove_before:
                    shutil.rmtree(progress_dir)
                with contextlib.redirect_stdout(stream):  # type: ignore[type-var]
                    returncode = title_codegen_plan._run_make_with_progress(
                        [
                            sys.executable, "-c", make_script,
                            str(progress_dir), str(done_marker), str(expected_exit),
                            *map(str, objects),
                        ],
                        cwd=root,
                        env=os.environ.copy(),
                        counter=title_codegen_plan.CompileProgressCounter(objects),
                        progress_file=progress,
                        jobs=4,
                        cpus=24,
                        poll_seconds=0.05,
                    )
                self.assertEqual(returncode, expected_exit)
                self.assertEqual(done_marker.read_text(encoding="utf-8"), "finished")
                self.assertFalse(progress_dir.exists())

        # 3. Any unexpected post-start loop failure still reaps Make before propagating.
        class FailingCounter(title_codegen_plan.CompileProgressCounter):
            def completed(self) -> int:
                raise RuntimeError("counter boom")

        with self.subTest(case="post_start_loop_error_reaps_make"), tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            progress = root / "compile-progress.jsonl"
            done_marker = root / "make_finished.txt"
            slow_make = (
                "from pathlib import Path\n"
                "import sys, time\n"
                "time.sleep(0.25)\n"
                "Path(sys.argv[1]).write_text('finished', encoding='utf-8')\n"
            )
            with self.assertRaisesRegex(RuntimeError, "counter boom"):
                title_codegen_plan._run_make_with_progress(
                    [sys.executable, "-c", slow_make, str(done_marker)],
                    cwd=root,
                    env=os.environ.copy(),
                    counter=FailingCounter([root / "part0.o"]),
                    progress_file=progress,
                    jobs=2,
                    cpus=8,
                    poll_seconds=0.05,
                )
            self.assertEqual(done_marker.read_text(encoding="utf-8"), "finished")

    def test_make_with_progress_stops_writing_after_first_failure_even_if_dir_recreated(self) -> None:
        # Once a progress write fails, stop writing progress for the rest of the run so
        # recreating a folder at the same path while Make is still running never receives
        # a compile-progress file.
        real_write = title_codegen_plan._write_compile_progress

        for label, expected_exit in (("recreated_dir_ok", 0), ("recreated_dir_fail", 7)):
            with self.subTest(case=label), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                progress_dir = root / "nk-compile-progress"
                progress_dir.mkdir()
                progress = progress_dir / "compile-progress.jsonl"
                objects = [root / f"part{index}.o" for index in range(3)]
                failed_marker = root / "write_failed.txt"
                done_marker = root / "make_finished.txt"

                def observe_write(
                    progress_file: Path,
                    completed: int,
                    total: int,
                    load: dict[str, object],
                    _marker: Path = failed_marker,
                ) -> OSError | None:
                    exc: OSError | None = real_write(progress_file, completed, total, load)
                    if exc is not None and not _marker.exists():
                        _marker.write_text("failed", encoding="utf-8")
                    return exc

                script = (
                    "from pathlib import Path\n"
                    "import shutil, sys, time\n"
                    "progress_dir = Path(sys.argv[1])\n"
                    "progress_file = Path(sys.argv[2])\n"
                    "failed_marker = Path(sys.argv[3])\n"
                    "done_marker = Path(sys.argv[4])\n"
                    "exit_code = int(sys.argv[5])\n"
                    "objects = [Path(p) for p in sys.argv[6:]]\n"
                    "assert progress_file.is_file()\n"
                    "assert progress_file.read_text(encoding='utf-8').splitlines()\n"
                    "shutil.rmtree(progress_dir)\n"
                    "objects[0].write_bytes(b'obj0')\n"
                    "deadline = time.monotonic() + 5.0\n"
                    "while not failed_marker.is_file() and time.monotonic() < deadline:\n"
                    "    time.sleep(0.02)\n"
                    "assert failed_marker.is_file(), 'expected first progress write failure before recreating dir'\n"
                    "progress_dir.mkdir()\n"
                    "for path in objects[1:]:\n"
                    "    path.write_bytes(b'obj')\n"
                    "    time.sleep(0.15)\n"
                    "done_marker.write_text('finished', encoding='utf-8')\n"
                    "sys.exit(exit_code)\n"
                )
                build_log = io.StringIO()
                with (
                    mock.patch.object(
                        title_codegen_plan,
                        "_write_compile_progress",
                        side_effect=observe_write,
                    ),
                    contextlib.redirect_stdout(build_log),
                ):
                    returncode = title_codegen_plan._run_make_with_progress(
                        [
                            sys.executable, "-c", script,
                            str(progress_dir), str(progress), str(failed_marker),
                            str(done_marker), str(expected_exit), *map(str, objects),
                        ],
                        cwd=root,
                        env=os.environ.copy(),
                        counter=title_codegen_plan.CompileProgressCounter(objects),
                        progress_file=progress,
                        jobs=4,
                        cpus=24,
                        poll_seconds=0.02,
                    )
                self.assertEqual(returncode, expected_exit)
                self.assertEqual(done_marker.read_text(encoding="utf-8"), "finished")
                self.assertTrue(progress_dir.is_dir())
                self.assertFalse(progress.exists())
                self.assertEqual(list(progress_dir.iterdir()), [])
                notices = [
                    line for line in build_log.getvalue().splitlines()
                    if line.startswith("COMPILE_PROGRESS:")
                ]
                self.assertEqual(
                    notices,
                    ["COMPILE_PROGRESS: progress updates stopped (FileNotFoundError)."],
                    build_log.getvalue(),
                )

    def test_make_with_progress_defers_notice_until_after_make_exits(self) -> None:
        # The progress-stopped notice must never interleave with Make or child stdout:
        # a child writing a diagnostic in two flushed halves with the progress folder
        # removed between them keeps its line unbroken, and the fixed notice is printed
        # once on its own line after Make exits on both failing and succeeding runs.
        planner_dir = str(Path(title_codegen_plan.__file__).resolve().parent)
        tools_dir = str(ROOT / "tools")
        planner_driver = (
            "from pathlib import Path\n"
            "import os, sys\n"
            "sys.path.insert(0, sys.argv[2])\n"
            "sys.path.insert(0, sys.argv[1])\n"
            "import title_codegen_plan\n"
            "root = Path(sys.argv[3])\n"
            "make_path = sys.argv[4]\n"
            "progress_file = Path(sys.argv[5])\n"
            "failed_marker = Path(sys.argv[6])\n"
            "done_marker = Path(sys.argv[7])\n"
            "expected_exit = sys.argv[8]\n"
            "first_half = sys.argv[9]\n"
            "second_half = sys.argv[10]\n"
            "objects = [root / 'part0.o', root / 'part1.o']\n"
            "real_write = title_codegen_plan._write_compile_progress\n"
            "def observe_write(path, completed, total, load):\n"
            "    exc = real_write(path, completed, total, load)\n"
            "    if exc is not None and not failed_marker.exists():\n"
            "        failed_marker.write_text('failed', encoding='utf-8')\n"
            "    return exc\n"
            "title_codegen_plan._write_compile_progress = observe_write\n"
            "rc = title_codegen_plan._run_make_with_progress(\n"
            "    [\n"
            "        sys.executable, make_path,\n"
            "        str(progress_file.parent), str(progress_file),\n"
            "        str(failed_marker), str(done_marker),\n"
            "        expected_exit, first_half, second_half,\n"
            "        *map(str, objects),\n"
            "    ],\n"
            "    cwd=root,\n"
            "    env=os.environ.copy(),\n"
            "    counter=title_codegen_plan.CompileProgressCounter(objects),\n"
            "    progress_file=progress_file,\n"
            "    jobs=2,\n"
            "    cpus=8,\n"
            "    poll_seconds=0.02,\n"
            ")\n"
            "sys.exit(rc)\n"
        )
        fake_make_source = (
            "from pathlib import Path\n"
            "import shutil, sys, time\n"
            "progress_dir = Path(sys.argv[1])\n"
            "progress_file = Path(sys.argv[2])\n"
            "failed_marker = Path(sys.argv[3])\n"
            "done_marker = Path(sys.argv[4])\n"
            "exit_code = int(sys.argv[5])\n"
            "first_half = sys.argv[6]\n"
            "second_half = sys.argv[7]\n"
            "objects = [Path(p) for p in sys.argv[8:]]\n"
            "assert progress_file.is_file()\n"
            "assert progress_file.read_text(encoding='utf-8').splitlines()\n"
            "sys.stdout.write(first_half)\n"
            "sys.stdout.flush()\n"
            "shutil.rmtree(progress_dir)\n"
            "objects[0].write_bytes(b'obj0')\n"
            "deadline = time.monotonic() + 5.0\n"
            "while not failed_marker.is_file() and time.monotonic() < deadline:\n"
            "    time.sleep(0.02)\n"
            "assert failed_marker.is_file(), 'expected progress write failure while child ran'\n"
            "time.sleep(0.1)\n"
            "sys.stdout.write(second_half + '\\n')\n"
            "sys.stdout.flush()\n"
            "done_marker.write_text('finished', encoding='utf-8')\n"
            "sys.exit(exit_code)\n"
        )
        first_half = "part.c:1: err"
        second_half = "or: real compiler diagnostic"
        expected_line = first_half + second_half
        expected_notice = "COMPILE_PROGRESS: progress updates stopped (FileNotFoundError)."

        for label, expected_exit in (("split_diagnostic_exit_7", 7), ("split_diagnostic_exit_0", 0)):
            with self.subTest(case=label), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                progress_dir = root / "nk-compile-progress"
                progress_dir.mkdir()
                progress = progress_dir / "compile-progress.jsonl"
                failed_marker = root / "write_failed.txt"
                done_marker = root / "make_finished.txt"
                driver = root / "planner.py"
                driver.write_text(planner_driver, encoding="utf-8")
                fake_make = root / "fake_make.py"
                fake_make.write_text(fake_make_source, encoding="utf-8")

                proc = subprocess.run(
                    [
                        sys.executable, str(driver), planner_dir, tools_dir,
                        str(root), str(fake_make), str(progress),
                        str(failed_marker), str(done_marker), str(expected_exit),
                        first_half, second_half,
                    ],
                    cwd=root,
                    capture_output=True,
                    text=True,
                    check=False,
                )
                output = proc.stdout
                lines = output.splitlines()
                self.assertEqual(proc.returncode, expected_exit, proc.stderr)
                self.assertEqual(done_marker.read_text(encoding="utf-8"), "finished")
                self.assertIn(expected_line, lines, output)
                notices = [line for line in lines if line.startswith("COMPILE_PROGRESS:")]
                self.assertEqual(notices, [expected_notice], output)
                child_end = output.index(expected_line) + len(expected_line)
                notice_start = output.index(expected_notice)
                self.assertGreater(notice_start, child_end, output)
                self.assertEqual(lines[-1], expected_notice, output)
                if expected_exit != 0:
                    self.assertEqual(nk_cli._first_build_diagnostic(output), expected_line)
                    failure_message = nk_cli._package_build_failure_message(
                        output, expected_exit, None,
                    )
                    self.assertIn(expected_line, failure_message)
                    self.assertNotIn(f"build exited with code {expected_exit}", failure_message)

    def test_each_build_speed_sets_the_job_count(self) -> None:
        # Settings > Build speed: Background at most two jobs, Balanced #2286's sizing
        # (up to eight), Fastest one per CPU; every speed within the free memory.
        gib = 1024**3
        plan = title_codegen_plan.package_build_plan
        job = title_codegen_plan.package_job_bytes("4000000")
        cases = (
            # (speed, cpus, available, jobs, limit)
            ("background", 24, 64 * gib, 2, "background"),
            ("background", 1, 64 * gib, 1, "cpu"),
            ("background", 24, 2 * gib, 1, "memory"),
            ("background", 24, None, 2, "unknown_memory"),
            ("balanced", 24, 64 * gib, 8, "max"),
            ("balanced", 24, 6 * gib, 5, "memory"),
            ("balanced", 4, 64 * gib, 4, "cpu"),
            ("fastest", 24, 64 * gib, 24, "cpu"),
            ("fastest", 24, 12 * gib, 13, "memory"),
            ("fastest", 24, 2 * gib, 1, "memory"),
            ("fastest", 24, None, 2, "unknown_memory"),
            ("fastest", 2, None, 2, "cpu"),
        )
        for speed, cpus, available, jobs, limit in cases:
            with self.subTest(speed=speed, cpus=cpus, available=available):
                chosen = plan(cpu_count=cpus, available_bytes=available, job_bytes=job,
                              speed=speed)
                self.assertEqual((chosen.jobs, chosen.limit, chosen.speed),
                                 (jobs, limit, speed))
                self.assertIn(f"{speed} build speed", chosen.reason)

    def test_no_build_speed_exceeds_the_memory_budget(self) -> None:
        gib = 1024**3
        reserve = title_codegen_plan.PACKAGE_BUILD_RESERVED_BYTES
        for job in (title_codegen_plan.package_job_bytes("4000000"),
                    title_codegen_plan.PACKAGE_BUILD_JOB_BYTES):
            for speed in title_codegen_plan.PACKAGE_BUILD_SPEEDS:
                for cpus in (1, 2, 4, 8, 16, 24, 64, 128):
                    for free_gib in (3, 4, 6, 8, 12, 16, 24, 32, 64, 128):
                        with self.subTest(job=job, speed=speed, cpus=cpus, free_gib=free_gib):
                            chosen = title_codegen_plan.package_build_plan(
                                cpu_count=cpus, available_bytes=free_gib * gib,
                                job_bytes=job, speed=speed)
                            self.assertLessEqual(chosen.jobs, cpus)
                            if not chosen.memory_short:
                                self.assertLessEqual(chosen.jobs * job, free_gib * gib - reserve)

    def test_balanced_is_the_default_and_an_unknown_speed_is_named(self) -> None:
        gib = 1024**3
        job = title_codegen_plan.package_job_bytes("4000000")
        default = title_codegen_plan.package_build_plan(
            cpu_count=24, available_bytes=64 * gib, job_bytes=job)
        balanced = title_codegen_plan.package_build_plan(
            cpu_count=24, available_bytes=64 * gib, job_bytes=job, speed="balanced")
        self.assertEqual(default, balanced)
        unknown = title_codegen_plan.package_build_plan(
            cpu_count=24, available_bytes=64 * gib, job_bytes=job, speed="turbo")
        self.assertEqual((unknown.jobs, unknown.speed), (8, "balanced"))
        self.assertIn("ignored NK_PACKAGE_BUILD_SPEED='turbo'", unknown.reason)

    def test_nk_package_jobs_overrides_every_build_speed_and_says_so(self) -> None:
        gib = 1024**3
        for speed in title_codegen_plan.PACKAGE_BUILD_SPEEDS:
            with self.subTest(speed=speed):
                chosen = title_codegen_plan.package_build_plan(
                    cpu_count=24, available_bytes=64 * gib, override="3", speed=speed)
                self.assertEqual((chosen.jobs, chosen.limit, chosen.speed),
                                 (3, "override", speed))
                self.assertIn(f"NK_PACKAGE_JOBS=3 overrides the {speed} build speed",
                              chosen.reason)

    def test_host_plan_reads_the_build_speed_from_the_environment(self) -> None:
        gib = 1024**3
        with mock.patch.dict(os.environ, {"NK_PACKAGE_BUILD_SPEED": "fastest"}), \
                mock.patch.object(title_codegen_plan.os, "process_cpu_count", return_value=24), \
                mock.patch.object(title_codegen_plan, "available_physical_memory",
                                  return_value=64 * gib):
            os.environ.pop("NK_PACKAGE_JOBS", None)
            chosen = title_codegen_plan._host_package_build_plan("4000000")
        self.assertEqual((chosen.jobs, chosen.speed), (24, "fastest"))

    def test_plan_names_what_bound_the_job_count(self) -> None:
        gib = 1024**3
        plan = title_codegen_plan.package_build_plan
        job = title_codegen_plan.package_job_bytes("4000000")
        cases = (
            # (cpus, available, override, job bytes, jobs, limit)
            (24, 4 * gib, None, job, 2, "memory"),
            (24, 2 * gib, None, job, 1, "memory"),      # not even one job beside the reserve
            (24, 64 * gib, None, job, 8, "max"),
            (4, 64 * gib, None, job, 4, "cpu"),
            (1, 2 * gib, None, job, 1, "cpu"),          # more memory would not add a job
            (1, 64 * gib, None, job, 1, "cpu"),
            (24, None, None, job, 2, "unknown_memory"),
            (2, None, None, job, 2, "cpu"),
            (24, 64 * gib, "1", job, 1, "override"),
            (24, 64 * gib, "99", job, 8, "override"),
        )
        for cpus, available, override, job_bytes, jobs, limit in cases:
            with self.subTest(cpus=cpus, available=available, override=override):
                chosen = plan(cpu_count=cpus, available_bytes=available, override=override,
                              job_bytes=job_bytes)
                self.assertEqual((chosen.jobs, chosen.limit), (jobs, limit))
                self.assertEqual(chosen.cpus, cpus)
                self.assertEqual(chosen.available_bytes, available)
                self.assertEqual((chosen.jobs, chosen.reason),
                                 title_codegen_plan.package_build_jobs(
                                     cpu_count=cpus, available_bytes=available,
                                     override=override, job_bytes=job_bytes))

    def test_a_host_too_short_of_memory_for_one_job_says_so(self) -> None:
        gib = 1024**3
        job = title_codegen_plan.package_job_bytes("4000000")
        short = title_codegen_plan.package_build_plan(
            cpu_count=24, available_bytes=2 * gib, job_bytes=job)
        self.assertTrue(short.memory_short)
        self.assertEqual(short.jobs, 1)
        self.assertIn("one job runs and the compiler may fail if memory runs out", short.reason)
        fits = title_codegen_plan.package_build_plan(
            cpu_count=24, available_bytes=3 * gib, job_bytes=job)
        self.assertFalse(fits.memory_short)
        self.assertNotIn("may fail", fits.reason)

    def test_job_budget_keeps_a_margin_over_the_measured_compile_peak(self) -> None:
        # #2284: cc1 at -O1 on 4 MB generated units peaked at 485 to 531 MiB (commit).
        mib = 1024**2
        measured_peak = 531 * mib
        budget = title_codegen_plan.package_job_bytes("4000000")
        self.assertGreaterEqual(budget, measured_peak * 1.4)
        self.assertLess(budget, 1024 * mib, "the earlier 1 GiB budget was the cause of one job")

    def test_a_loaded_24_cpu_pc_runs_more_than_one_job(self) -> None:
        # #2284: 24 logical CPUs and 4 to 7 GB free planned a single job for 172 parts.
        gib = 1024**3
        job = title_codegen_plan.package_job_bytes("4000000")
        # floor((free - 2 GiB reserve) / 0.75 GiB): 2.2 / 0.75, 3 / 0.75 and 5 / 0.75.
        for free_gb, expected_jobs in ((4.2, 2), (5.0, 4), (7.0, 6)):
            with self.subTest(free_gb=free_gb):
                chosen = title_codegen_plan.package_build_plan(
                    cpu_count=24, available_bytes=int(free_gb * gib), job_bytes=job)
                self.assertEqual(chosen.jobs, expected_jobs)
                self.assertEqual(chosen.limit, "memory")

    def test_a_missing_cpu_count_is_not_reported_as_a_single_processor(self) -> None:
        gib = 1024**3
        plan = title_codegen_plan.package_build_plan
        job = title_codegen_plan.package_job_bytes("4000000")
        for cpus in (None, 0):
            with self.subTest(cpus=cpus, memory="ample"):
                chosen = plan(cpu_count=cpus, available_bytes=64 * gib, job_bytes=job)
                self.assertEqual((chosen.jobs, chosen.limit), (1, "unknown_cpus"))
                self.assertIn("CPU count unknown", chosen.reason)
                self.assertNotIn("1 logical CPUs", chosen.reason)
            with self.subTest(cpus=cpus, memory="unknown"):
                chosen = plan(cpu_count=cpus, available_bytes=None, job_bytes=job)
                self.assertEqual((chosen.jobs, chosen.limit), (1, "unknown_cpus"))
            with self.subTest(cpus=cpus, memory="short"):
                # Memory binds as well, so the user is told about memory.
                chosen = plan(cpu_count=cpus, available_bytes=2 * gib, job_bytes=job)
                self.assertEqual((chosen.jobs, chosen.limit), (1, "memory"))

    def test_build_package_hands_the_compile_phase_its_own_job_plan(self) -> None:
        # The compile phase is sized again once the generated units exist (#2284): a 9 MB
        # unit is over the chunk target, so its budget (256 bytes per byte) allows fewer
        # jobs than the target-only plan, and the plan, not just the count, reaches
        # _run_compile_phase so the progress rows can say what bound it.
        gib = 1024**3
        compile_calls: list[dict] = []

        class Stop(Exception):
            pass

        def record_compile(*args, **kwargs):
            compile_calls.append(kwargs)
            raise Stop

        run = subprocess.run

        def generate(command, **kwargs):
            if "pipeline" not in command:
                return run(command, **kwargs)
            # Make may generate into a workspace separate from the package output.
            build = Path(kwargs["env"]["BUILD_DIR"])
            (build / "synthetic_recomp_0.c").write_bytes(b"x" * 9_000_000)
            return subprocess.CompletedProcess(command, 0)

        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "manifest.json").write_text("{}", encoding="utf-8")
            (root / "game.elf").write_bytes(b"ELF")
            out = root / "out"
            out.mkdir()
            environment = {"CHUNK_TARGET_BYTES": "4000000",
                           title_codegen_plan.COMPILE_PROGRESS_FILE_ENV: str(root / "progress.jsonl")}
            captured = io.StringIO()
            with mock.patch.dict(os.environ, environment),                     mock.patch.object(title_codegen_plan, "_make_input_images",
                                      return_value=({}, {}, [], [])),                     mock.patch.object(title_codegen_plan.subprocess, "run",
                                      side_effect=generate),                     mock.patch.object(title_codegen_plan, "_cache_key_for_build",
                                      return_value=({"key": "synthetic"}, {}, {})),                     mock.patch.object(title_codegen_plan, "_version_identity",
                                      return_value=("tool", "tool 1")),                     mock.patch.object(title_codegen_plan.shutil, "which",
                                      side_effect=lambda name, **_kwargs: name),                     mock.patch.object(title_codegen_plan, "available_physical_memory",
                                      return_value=16 * gib),                     mock.patch.object(title_codegen_plan.os, "process_cpu_count",
                                      return_value=24),                     mock.patch.object(title_codegen_plan, "_run_compile_phase",
                                      side_effect=record_compile),                     contextlib.redirect_stdout(captured):
                os.environ.pop("NK_PACKAGE_JOBS", None)
                with self.assertRaises(Stop):
                    title_codegen_plan.build_package(
                        self.synthetic,
                        manifest_path=root / "manifest.json",
                        game_elf=root / "game.elf",
                        output_dir=out,
                        game_name="synthetic",
                    )
        self.assertEqual(len(compile_calls), 1)
        call = compile_calls[0]
        # 16 GiB free: the target-only plan allows eight jobs, the 9 MB unit allows six.
        self.assertIn("PACKAGE_BUILD_JOBS: 8 (", captured.getvalue())
        self.assertIn("PACKAGE_BUILD_JOBS: 6 for compile, largest unit 9000000 bytes",
                      captured.getvalue())
        self.assertIsInstance(call.get("plan"), title_codegen_plan.PackageBuildPlan)
        self.assertEqual((call["plan"].jobs, call["plan"].limit), (6, "memory"))
        self.assertEqual(call["jobs"], 6)

    def test_android_package_uses_the_shared_library_output_name(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            manifest_path = root / "manifest.json"
            manifest_path.write_text(json.dumps(self.synthetic), encoding="utf-8")
            game_elf = root / "game.elf"
            game_elf.write_bytes(b"synthetic executable")
            output_dir = root / "out"
            output_dir.mkdir()
            cache_options = {"planner_sha256": "synthetic-planner"}
            tool_digests = {
                "planner": "synthetic-planner", "analyzer": "synthetic-analyzer",
                "codegen": "synthetic-codegen",
            }

            def fake_compile(_make_executable, *, build_dir, make_ended, **_kwargs):
                build = Path(build_dir)
                (build / "libsynthetic.so").write_bytes(b"synthetic Android library")
                (build / "synthetic_image.bin").write_bytes(b"synthetic image")
                (build / "synthetic_recomp_funcs.h").write_text(
                    "void f_00001000(CpuState *s);\n", encoding="ascii")
                (build / "synthetic_recomp_stubs.txt").write_text("", encoding="ascii")
                (build / "synthetic_recomp_opt.mk").write_text("# synthetic\n", encoding="ascii")
                (build / "synthetic.map").write_text("synthetic map\n", encoding="ascii")
                make_ended()
                time.sleep(0.3)  # The new objects are stored in the cache after Make.
                return 0

            # An Android build links the APK's libSDL3.so from ANDROID_SDL3_LIBDIR, and its
            # cache key names that library (#3967).
            sdl3 = root / "sdl3"
            sdl3.mkdir()
            (sdl3 / "libSDL3.so").write_bytes(b"synthetic APK SDL3")
            with mock.patch.dict(os.environ, {
                "CC": "android-clang",
                "ANDROID_SDL3_LIBDIR": str(sdl3),
                title_codegen_plan.COMPILE_PROGRESS_FILE_ENV: str(root / "progress.jsonl"),
                package_cache.OBJECT_CACHE_DIR_ENV: str(root / "objects"),
            }), \
                    mock.patch.object(title_codegen_plan, "_make_input_images",
                                      return_value=([], {}, [], [])), \
                    mock.patch.object(title_codegen_plan, "_make_build_targets",
                                      return_value=("compile",)), \
                    mock.patch.object(title_codegen_plan, "_cache_key_for_build",
                                      return_value=({"synthetic": True}, cache_options, tool_digests)), \
                    mock.patch.object(title_codegen_plan, "_cache_codegen_options",
                                      side_effect=AssertionError("cache options must be reused")), \
                    mock.patch.object(title_codegen_plan, "_version_identity",
                                      return_value=("tool", "tool 1")), \
                    mock.patch.object(title_codegen_plan.shutil, "which",
                                      side_effect=lambda name, **_kwargs: f"/fake/{name}"), \
                    mock.patch.object(title_codegen_plan, "_run_compile_phase",
                                      side_effect=fake_compile), \
                    mock.patch.object(package_cache, "cache_metadata",
                                      return_value={"key": "synthetic"}) as cache_metadata, \
                    mock.patch.object(package_cache, "validate_package_cache",
                                      return_value=(True, "ok")), \
                    mock.patch("package_notices.generate_package_notices") as notices:
                # Without the library the build stops by name before Make runs.
                with mock.patch.dict(os.environ, {"ANDROID_SDL3_LIBDIR": str(root)}), \
                        self.assertRaises(title_codegen_plan.PackageRouteError) as missing:
                    title_codegen_plan.build_package(
                        self.synthetic, manifest_path=manifest_path, game_elf=game_elf,
                        output_dir=output_dir, game_name="synthetic", make_command="make",
                        target="android")
                self.assertEqual(missing.exception.code, "PACKAGE_TOOLCHAIN_MISSING")
                self.assertIn("ANDROID_SDL3_LIBDIR", str(missing.exception))
                output = io.StringIO()
                build_began = time.perf_counter()
                with contextlib.redirect_stdout(output):
                    package = title_codegen_plan.build_package(
                        self.synthetic,
                        manifest_path=manifest_path,
                        game_elf=game_elf,
                        output_dir=output_dir,
                        game_name="synthetic",
                        make_command="make",
                        target="android",
                    )
                build_took = time.perf_counter() - build_began
            times = re.search(r"(?m)^PACKAGE_BUILD_TIMES: analysis \S+ s, compile \S+ s, storing objects (\S+) s, "
                              r"checking \S+ s, total (\S+) s; .*; \d+ compile jobs \(limit: \w+\)$", output.getvalue())
            assert times is not None, output.getvalue()
            self.assertGreaterEqual(float(times[1]), 0.3)
            # The time to store counts once: counted in "compile" as well, it would put the
            # total over what the build took. The line rounds the total to 0.1 s.
            self.assertLessEqual(float(times[2]), build_took + 0.05)
            self.assertEqual(package["executable"]["path"], "libsynthetic.so")
            # #3957 hosted Android run: the notices treat the linked title library as the
            # project's output, which the real notice step then accepts without a third-party record.
            self.assertEqual(notices.call_args.kwargs["project_outputs"], ("libsynthetic.so",))
            # #5710: a game is built with the user's own libraries, whose licence texts it takes.
            self.assertIs(notices.call_args.kwargs["local_build"], True)
            import package_notices
            notice_kwargs = {key: value for key, value in notices.call_args.kwargs.items() if key != "repo_root"}
            result = package_notices.generate_package_notices(
                output_dir, repo_root=title_codegen_plan.ROOT, toolchain_root=output_dir / "no-toolchain",
                **notice_kwargs)
            self.assertEqual([(c["binary"], c["disposition"]) for c in result["components"] if c.get("binary")],
                             [("libsynthetic.so", "project_output")])
            self.assertTrue((output_dir / "libsynthetic.so").is_file())
            self.assertEqual(cache_metadata.call_args.args[1], cache_options)
            # Every package reader (package_cache.validate_package_cache, the player's
            # nk_title_manifest_validate_aot_package) takes the runtime image beside the
            # executable as <executable stem>_image.bin, so an Android package that kept
            # Make's synthetic_image.bin would be refused as having no image (#360).
            executable = Path(package["executable"]["path"])
            self.assertEqual((output_dir / f"{executable.stem}_image.bin").read_bytes(),
                             b"synthetic image")
            self.assertFalse((output_dir / "synthetic_image.bin").exists())
            # The library loads SDL3 and Vulkan from the device, never a Windows DLL, even
            # when a Windows PC built it.
            libraries = [asset.get("name", "") for asset in package["required_local_assets"]
                         if asset["kind"] == "host-runtime-library"]
            self.assertTrue(libraries)
            self.assertFalse([name for name in libraries if name.lower().endswith(".dll")],
                             libraries)

    def test_verified_package_build_requests_timing_observation(self) -> None:
        from nk_core import package_cache

        class StopAtMake(Exception):
            pass

        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            manifest = root / "manifest.json"
            manifest.write_text(json.dumps(self.synthetic), encoding="utf-8")
            elf = root / "fixture.elf"
            elf.write_bytes(b"synthetic ELF identity")
            identity = root / "title-input-identity.json"
            identity.write_text(json.dumps(package_cache.build_title_input_identity(
                manifest=self.synthetic,
                executable_name=elf.name,
                executable_sha256=package_cache.sha256_file(elf),
                modules=[],
                disc_id="TEST30340",
                disc_version="1.00",
            )), encoding="utf-8")
            actual = []
            run = title_codegen_plan.subprocess.run

            def inspect_make(argv, **kwargs):
                if Path(argv[0]).name == "fixture-make":
                    actual.append(kwargs["env"]["CODEGEN_USER_ARGS"])
                    raise StopAtMake
                return run(argv, **kwargs)

            with mock.patch.dict(os.environ, {"CODEGEN_USER_ARGS": "--nan-trap"}), \
                    mock.patch.object(title_codegen_plan.shutil, "which",
                                      side_effect=lambda name, **_kwargs: f"/fixture/{name}"), \
                    mock.patch.object(title_codegen_plan, "_version_identity",
                                      return_value=("tool", "tool 1")), \
                    mock.patch.object(title_codegen_plan.subprocess, "run", side_effect=inspect_make):
                for name, supplied in (("verified", identity), ("direct", None)):
                    with self.subTest(name=name), self.assertRaises(StopAtMake):
                        title_codegen_plan.build_package(
                            self.synthetic,
                            manifest_path=manifest,
                            game_elf=elf,
                            output_dir=root / name,
                            game_name="synthetic",
                            make_command="fixture-make",
                            title_input_identity_file=supplied,
                            aot_stage=True,
                        )
            self.assertEqual(actual, [
                "--nan-trap --record-timing-identity=TEST30340:1.00", "--nan-trap",
            ])

    def test_make_runs_the_python_command_it_was_given(self) -> None:
        """The planner hands Make its python_command as PYTHON, over the caller's own (#3505)."""
        class StopAtMake(Exception):
            pass

        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            manifest = root / "manifest.json"
            manifest.write_text(json.dumps(self.synthetic), encoding="utf-8")
            elf = root / "fixture.elf"
            elf.write_bytes(b"synthetic ELF identity")
            interpreter = (root / "interpreters" / "python3.15").as_posix()
            seen = []
            run = title_codegen_plan.subprocess.run

            def inspect_make(argv, **kwargs):
                if Path(argv[0]).name == "fixture-make":
                    seen.append(kwargs["env"]["PYTHON"])
                    raise StopAtMake
                return run(argv, **kwargs)

            with mock.patch.dict(os.environ, {"PYTHON": "python"}), \
                    mock.patch.object(title_codegen_plan.shutil, "which",
                                      side_effect=lambda name, **_kwargs: f"/fixture/{name}"), \
                    mock.patch.object(title_codegen_plan, "_version_identity",
                                      return_value=("tool", "tool 1")), \
                    mock.patch.object(title_codegen_plan.subprocess, "run", side_effect=inspect_make), \
                    self.assertRaises(StopAtMake):
                title_codegen_plan.build_package(
                    self.synthetic,
                    manifest_path=manifest,
                    game_elf=elf,
                    output_dir=root / "package",
                    game_name="synthetic",
                    make_command="fixture-make",
                    python_command=interpreter,
                    aot_stage=True,
                )
            self.assertEqual(seen, [interpreter])

    def test_make_named_by_nk_make_when_no_make_command_is_given(self) -> None:
        """NK_MAKE names the make a caller without --make-command gets (#4900).

        An Android app may run programs only from its native library folder, so its make is
        libnk_make.so there and the player names it in NK_MAKE. An explicit make_command still
        wins. Failing before: the planner looked only for make on PATH and stopped with
        PACKAGE_TOOLCHAIN_MISSING on a device, which has none."""
        class StopAtMake(Exception):
            pass

        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            manifest = root / "manifest.json"
            manifest.write_text(json.dumps(self.synthetic), encoding="utf-8")
            elf = root / "fixture.elf"
            elf.write_bytes(b"synthetic ELF identity")
            seen = []
            run = title_codegen_plan.subprocess.run

            def inspect_make(argv, **kwargs):
                if Path(argv[0]).name in ("libnk_make.so", "fixture-make"):
                    seen.append(Path(argv[0]).name)
                    raise StopAtMake
                return run(argv, **kwargs)

            def which(name, **_kwargs):
                return name if name.endswith("libnk_make.so") else f"/fixture/{name}"

            device_make = (root / "lib" / "libnk_make.so").as_posix()
            with mock.patch.dict(os.environ, {"NK_MAKE": device_make}), \
                    mock.patch.object(title_codegen_plan.shutil, "which", side_effect=which), \
                    mock.patch.object(title_codegen_plan, "_version_identity",
                                      return_value=("tool", "tool 1")), \
                    mock.patch.object(title_codegen_plan.subprocess, "run", side_effect=inspect_make):
                for name, make_command in (("nk-make", None), ("explicit", "fixture-make")):
                    with self.subTest(name=name), self.assertRaises(StopAtMake):
                        title_codegen_plan.build_package(
                            self.synthetic,
                            manifest_path=manifest,
                            game_elf=elf,
                            output_dir=root / name,
                            game_name="synthetic",
                            make_command=make_command,
                            aot_stage=True,
                        )
            self.assertEqual(seen, ["libnk_make.so", "fixture-make"])

    def test_package_inputs_with_the_same_name_keep_distinct_staged_bytes(self) -> None:
        class StopAfterStaging(Exception):
            pass

        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            source = root / "disc inputs"
            manifest_source = source / "manifest"
            elf_source = source / "executable"
            manifest_source.mkdir(parents=True)
            elf_source.mkdir(parents=True)
            manifest_path = manifest_source / "EBOOT.BIN"
            manifest_bytes = json.dumps(self.synthetic).encode("utf-8")
            manifest_path.write_bytes(manifest_bytes)
            game_elf = elf_source / "EBOOT.BIN"
            elf_bytes = b"synthetic executable"
            game_elf.write_bytes(elf_bytes)
            observed: list[tuple[Path, Path, bytes, bytes]] = []

            def inspect_staged_inputs(_manifest, staged_elf, *_args, cheat_variant):
                self.assertFalse(cheat_variant)
                staged_manifest = Path(_manifest_path_seen[0])
                staged_executable = Path(staged_elf)
                observed.append((staged_manifest, staged_executable,
                                 staged_manifest.read_bytes(), staged_executable.read_bytes()))
                raise StopAfterStaging

            _manifest_path_seen: list[Path] = []
            real_stage = title_codegen_plan._stage_for_make

            def capture_manifest_stage(path, stage_dir, label):
                staged = real_stage(path, stage_dir, label)
                if label == "title manifest":
                    _manifest_path_seen.append(staged)
                return staged

            with mock.patch.object(title_codegen_plan, "_stage_for_make",
                                  side_effect=capture_manifest_stage), \
                    mock.patch.object(title_codegen_plan, "_make_input_images",
                                      side_effect=inspect_staged_inputs):
                with self.assertRaises(StopAfterStaging):
                    title_codegen_plan.build_package(
                        self.synthetic,
                        manifest_path=manifest_path,
                        game_elf=game_elf,
                        output_dir=root / "out",
                        game_name="synthetic",
                    )

        staged_manifest, staged_executable, staged_manifest_bytes, staged_elf_bytes = observed[0]
        self.assertNotEqual(staged_manifest, staged_executable)
        self.assertEqual(staged_manifest_bytes, manifest_bytes)
        self.assertEqual(staged_elf_bytes, elf_bytes)

    def test_versioned_manifest_without_game_name_uses_the_catalog_name(self) -> None:
        import title_catalog_codegen
        from nk_core import title_registry

        manifest = copy.deepcopy(self.synthetic)
        manifest.pop("game_name", None)
        expected = "synthetic-allegrex"
        names = (
            title_codegen_plan._package_game_name(manifest, None),
            title_catalog_codegen._manifest_game_name(manifest),
            title_registry._manifest_game_name(manifest),
        )
        self.assertEqual(names, (expected, expected, expected))


    def test_unconfigured_data_root_has_no_invalid_local_asset_record(self) -> None:
        manifest = copy.deepcopy(self.synthetic)
        manifest["filesystem"]["data_root"] = ""
        manifest["runtime_contract"]["resources"] = {
            "mode": "none", "locators": [],
        }

        assets = title_codegen_plan._required_local_assets(
            manifest, set(), {}, Path("build/synthetic"),
        )
        kinds = [asset["kind"] for asset in assets]
        self.assertNotIn("title-data-root", kinds)
        self.assertNotIn("runtime-resource-locator", kinds)

    def test_hst_plan_matches_current_makefile_contract(self) -> None:
        if self.hst is None:
            self.skipTest("PRIVATE_INPUT: private HST title manifest is unavailable in the sanitized public tree")
        plan = self.plan(
            self.hst,
            game_name="hst",
            game_elf=Path("place_game_here/EBOOT.elf"),
            build_dir=Path("build/hst"),
            module_dir=Path("place_game_here/EXTRACTED/decrypted"),
            psp_header=Path("place_game_here/EXTRACTED/PSP_GAME/SYSDIR/EBOOT.BIN"),
            codegen_profile="hst",
        )
        self.assertEqual(plan["game_base"], 0)
        self.assertEqual(plan["game_entry"], 0)
        self.assertEqual(plan["codegen_profile"], "hst")
        # TITLE_EXTRA_SPANS is the sole host-portable planner projection.
        self.assertEqual(plan["environment"]["GAME_BASE"], "0x00000000")
        self.assertEqual(plan["environment"]["GAME_ENTRY"], "0x00000000")
        self.assertEqual(plan["environment"]["TITLE_EXTRA_SPANS"], "0x00303194,0x00306e24")
        self.assertNotIn("HST_EXTRA_SPANS", plan["environment"])
        self.assertEqual(plan["commands"]["prxload"], [
            "python", "tools/prxload.py", "place_game_here/EBOOT.elf", "0x00000000",
            "--psp-header=place_game_here/EXTRACTED/PSP_GAME/SYSDIR/EBOOT.BIN",
            "--out=build/hst/hst_image.bin",
        ])
        self.assertEqual(plan["commands"]["codegen"], [
            "python", "tools/codegen.py", "place_game_here/EBOOT.elf",
            "build/hst/hst_recomp.c", "--base=0x00000000", "--profile=hst",
            "--extra-elf=place_game_here/EXTRACTED/decrypted/libfont.prx@0x09ebfc00",
            "--extra-elf=place_game_here/EXTRACTED/decrypted/scePsmf_library.prx@0x09ed6000",
            "--extra-elf=place_game_here/EXTRACTED/decrypted/scePsmfP_library.prx@0x09ec7f00",
            "--funcs-per-chunk=2000",
        ])
        self.assertEqual(plan["commands"]["imports"], [
            "python", "tools/imports.py", "place_game_here/EBOOT.elf", "0x00000000",
            "--toml=build/hst/hst_imports.toml",
        ])

    def test_generic_plan_explicitly_disables_hst_default_span(self) -> None:
        manifest = copy.deepcopy(self.synthetic)
        manifest["id"] = "synthetic-test-v1"
        manifest["executable"] = {
            "base": 0x08804000,
            "entry": 0x08804128,
            "bss_metadata_source": "elf",
            "extra_executable_spans": [],
        }
        manifest["modules"] = []
        manifest["codegen_profile"] = "none"
        plan = self.plan(
            manifest,
            game_name="synthetic",
            module_dir=None,
            psp_header=None,
            codegen_profile="none",
        )
        self.assertEqual(plan["environment"]["GAME_BASE"], "0x08804000")
        self.assertEqual(plan["environment"]["GAME_ENTRY"], "0x08804128")
        self.assertEqual(plan["environment"]["TITLE_EXTRA_SPANS"], "")
        self.assertNotIn("HST_EXTRA_SPANS", plan["environment"])
        self.assertEqual(plan["codegen_profile"], "none")
        self.assertNotIn("--profile=hst", plan["commands"]["codegen"])

    def test_psp_header_is_required_only_by_manifest_policy(self) -> None:
        psp_manifest = copy.deepcopy(self.synthetic)
        psp_manifest["executable"] = dict(psp_manifest["executable"])
        psp_manifest["executable"]["bss_metadata_source"] = "psp-header"
        with self.assertRaisesRegex(ValueError, "psp_header is required"):
            self.plan(psp_manifest, psp_header=None)
        generic = copy.deepcopy(self.synthetic)
        generic["executable"] = dict(generic["executable"])
        generic["executable"]["bss_metadata_source"] = "elf"
        with self.assertRaisesRegex(ValueError, "incompatible"):
            self.plan(generic, psp_header=Path("unexpected.bin"))

    def test_module_directory_is_required_for_guest_modules(self) -> None:
        manifest = copy.deepcopy(self.synthetic)
        manifest["modules"] = [{
            "name": "required.prx",
            "load_address": 0x08C00000,
            "required": True,
            "role": "guest-prx",
        }]
        with self.assertRaisesRegex(ValueError, "module_dir is required"):
            self.plan(manifest, module_dir=None)

    def test_runtime_placed_modules_translate_position_independently(self) -> None:
        manifest = copy.deepcopy(self.synthetic)
        manifest["modules"] = [
            {"name": "fixed.prx", "load_address": 0x08C00000, "required": True,
             "role": "guest-prx"},
            {"name": "level01.prx", "required": True, "role": "guest-prx",
             "placement": "runtime", "guest_path": "disc0:/PSP_GAME/USRDIR/level01.prx"},
        ]
        plan = self.plan(manifest, module_dir=Path("modules"))
        extra = [arg for arg in plan["commands"]["codegen"] if arg.startswith("--extra-elf=")]
        self.assertEqual(extra, [
            "--extra-elf=modules/fixed.prx@0x08c00000",
            "--extra-elf=modules/level01.prx@runtime",
        ])
        manager = title_codegen_plan.build_manager_plan(
            manifest, game_name="synthetic", game_elf=Path("tests/fixtures/synthetic.elf"),
            build_dir=Path("build/synthetic"), module_dir=Path("modules"))
        self.assertEqual(manager["required_guest_modules"], [
            {"name": "fixed.prx", "load_address": 0x08C00000},
            {"name": "level01.prx", "placement": "runtime"},
        ])

    def test_runtime_placed_module_is_analyzed_in_its_link_space(self) -> None:
        with tempfile.TemporaryDirectory(prefix="title_codegen_link_space_") as temp_dir:
            prx = Path(temp_dir) / "level01.prx"
            prx.write_bytes(b"\x7fELF\x01\x01\x01" + b"\0" * 9 + (0xFFA0).to_bytes(2, "little"))
            image = Path(temp_dir) / "fixed.elf"
            image.write_bytes(b"\x7fELF\x01\x01\x01" + b"\0" * 9 + (2).to_bytes(2, "little"))
            runtime = {"name": "level01.prx", "placement": "runtime"}
            self.assertEqual(title_codegen_plan._analysis_base(runtime, prx), 0)
            self.assertIsNone(title_codegen_plan._analysis_base(runtime, image))
            self.assertEqual(title_codegen_plan._analysis_base(
                {"name": "fixed.prx", "load_address": 0x08C00000}, prx), 0x08C00000)

    def test_package_refuses_a_required_overlay_and_records_an_optional_refusal(self) -> None:
        manifest = copy.deepcopy(self.synthetic)
        manifest["modules"] = [
            {"name": name, "required": True, "role": "guest-prx", "placement": "runtime"}
            for name in ("Bad.ovl", "Good.ovl")
        ]
        base = manifest["executable"]["base"]
        executable, _ = build_synthetic_import_prx(b"sceUntrackedSynthetic", base)
        overlay, _, ctor, _ = basic_code_overlay(constructors_after_data=True)
        slot = ctor + 24
        refused = bytearray(overlay)
        struct.pack_into("<I", refused, slot - OVERLAY_LINK, 0x09000000)
        reason = f"code overlay cannot be translated: MWo3 invalid init-array target 0x09000000 at 0x{slot:08x}"

        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            main = root / "EBOOT.elf"
            main.write_bytes(executable)
            (root / "Bad.ovl").write_bytes(refused)
            (root / "Good.ovl").write_bytes(overlay)

            output = root / "package"
            with self.assertRaises(title_codegen_plan.PackageRouteError) as caught:
                title_codegen_plan.build_package(
                    manifest, manifest_path=self.synthetic_path, game_elf=main, output_dir=output,
                    module_dir=root,
                )
            self.assertEqual(caught.exception.code, "PACKAGE_OVERLAY_REFUSED")
            self.assertEqual(str(caught.exception), f"Bad.ovl: {reason}")
            self.assertFalse((output / "package.json").exists())

            manifest["modules"][0].update(required=False, role="optional-guest-prx")
            log = io.StringIO()
            with contextlib.redirect_stdout(log):
                sources, _summary, _imports, diagnostics = title_codegen_plan._make_input_images(
                    manifest, main, root, None, {"Bad.ovl"}
                )

        self.assertEqual([source["name"] for source in sources], ["executable", "Good.ovl"])
        self.assertIn((ctor, slot), sources[1]["ranges"])
        self.assertIn({"module": "Bad.ovl", "message": reason}, diagnostics)
        self.assertIn(f"Bad.ovl: {reason}", log.getvalue())

    def test_runtime_module_fallbacks_are_attributed_by_name(self) -> None:
        class FakeElf:
            def read_at_vaddr(self, address, size):
                return (0x24020000 | address).to_bytes(4, "little")

        sources = [
            {"name": "executable", "ranges": [(0x0, 0x1000)], "elf": FakeElf()},
            {"name": "level01.prx", "ranges": [(0x0, 0x800)], "elf": FakeElf()},
        ]
        with tempfile.TemporaryDirectory(prefix="title_codegen_fallbacks_") as temp_dir:
            report = Path(temp_dir) / "g_recomp_stubs.txt"
            report.write_text(
                "0x00000100 opcode 0x13 at 0x00000104\n"
                "level01.prx@0x00000100 opcode 0x13 at 0x00000108\n",
                encoding="ascii")
            regions, instructions = title_codegen_plan._read_codegen_fallbacks(report, sources)
            self.assertEqual(sorted((row["module"], row["entry_address"]) for row in regions), [
                ("executable", "0x00000100"), ("level01.prx", "0x00000100")])
            self.assertEqual(sorted((row["module"], row["address"]) for row in instructions), [
                ("executable", "0x00000104"), ("level01.prx", "0x00000108")])
            report.write_text("absent.prx@0x00000100 opcode 0x13\n", encoding="ascii")
            with self.assertRaises(title_codegen_plan.PackageRouteError):
                title_codegen_plan._read_codegen_fallbacks(report, sources)

    def test_hle_capabilities_are_not_passed_as_guest_elf_files(self) -> None:
        manifest = copy.deepcopy(self.synthetic)
        manifest["modules"] = [
            {
                "name": "kernel-capability",
                "load_address": 0x08C00000,
                "required": True,
                "role": "hle-capability",
            }
        ]
        plan = self.plan(manifest, module_dir=None)
        self.assertFalse(any(arg.startswith("--extra-elf=") for arg in plan["commands"]["codegen"]))

    def test_untracked_import_boundary_has_no_issue(self) -> None:
        base = self.synthetic["executable"]["base"]
        elf_bytes, _stub = build_synthetic_import_prx(b"sceUntrackedSynthetic", base)
        with tempfile.TemporaryDirectory(prefix="title_codegen_missing_import_") as temp_dir:
            elf_path = Path(temp_dir) / "synthetic-prx.elf"
            elf_path.write_bytes(elf_bytes)
            _sources, _summary, unsupported_imports, _diagnostics = (
                title_codegen_plan._make_input_images(
                    self.synthetic, elf_path, None, None, set()
                )
            )
        self.assertEqual(unsupported_imports, [{
            "boundary": "PSP import sceUntrackedSynthetic:0x12345678",
            "module": "executable",
            "library": "sceUntrackedSynthetic",
            "nid": "0x12345678",
            "name": None,
            "classification": "missing",
            "status": "in the works",
            "tracking_issue": None,
        }])

    def test_ad_hoc_play_imports_are_counted_for_the_player(self) -> None:
        """#5842: the player offers Play online by this count. It names the calls that open an
        ad hoc socket or a peer search; asking for the connection's state is no ad hoc play."""
        base = self.synthetic["executable"]["base"]
        nids = {row["name"]: int(row["nid"], 16)
                for row in hle_manifest.build_manifest()["registrations"]}
        for name, library, count in (
            ("sceNetAdhocPdpCreate", b"sceNetAdhoc", 1),
            ("sceNetAdhocPtpOpen", b"sceNetAdhoc", 1),
            ("sceNetAdhocPtpListen", b"sceNetAdhoc", 1),
            ("sceNetAdhocMatchingCreate", b"sceNetAdhocMatching", 1),
            ("sceNetAdhocctlGetState", b"sceNetAdhocctl", 0),
            ("sceCtrlReadBufferPositive", b"sceCtrl", 0),
        ):
            with self.subTest(name=name), tempfile.TemporaryDirectory(
                prefix="title_codegen_ad_hoc_"
            ) as temp_dir:
                elf_bytes, _stub = build_synthetic_import_prx(library, base)
                self.assertEqual(elf_bytes.count(struct.pack("<I", 0x12345678)), 1)
                elf_path = Path(temp_dir) / "synthetic-prx.elf"
                elf_path.write_bytes(elf_bytes.replace(
                    struct.pack("<I", 0x12345678), struct.pack("<I", nids[name])))
                _sources, summary, _imports, _diagnostics = title_codegen_plan._make_input_images(
                    self.synthetic, elf_path, None, None, set())
                self.assertEqual(summary["ad_hoc_play_import_count"], count)

    def test_ad_hoc_play_counts_with_the_games_own_ad_hoc_library(self) -> None:
        """#5842: a disc's ad hoc library with an export the runtime does not serve is part of the
        build. The runtime still serves its ad hoc calls, so the game still has ad hoc play.
        Failing before: an import that a module of the build exports was left out of the count."""
        nids = {row["name"]: int(row["nid"], 16)
                for row in hle_manifest.build_manifest()["registrations"]}
        create = nids["sceNetAdhocPdpCreate"]
        manifest = copy.deepcopy(self.synthetic)
        manifest["modules"] = [{"name": "adhoc.prx", "required": True, "role": "guest-prx",
                                "placement": "runtime"}]
        with tempfile.TemporaryDirectory(prefix="title_codegen_ad_hoc_") as temp_dir:
            root = Path(temp_dir)
            main = root / "EBOOT.elf"
            main.write_bytes(build_module_elf(
                [("main", 0x4001, [0x51000001], [])], imports=[("sceNetAdhoc", [create])],
                e_type=2, base_vaddr=manifest["executable"]["base"]))
            (root / "adhoc.prx").write_bytes(build_module_elf(
                [("sceNetAdhoc", 0x4001, [create, 0x52000001], [])],
                imports=[("sceCtrl", [nids["sceCtrlReadBufferPositive"]])]))
            sources, summary, _imports, _diagnostics = title_codegen_plan._make_input_images(
                manifest, main, root, None, set())
        self.assertEqual([source["name"] for source in sources], ["executable", "adhoc.prx"])
        self.assertEqual(summary["ad_hoc_play_import_count"], 1)

    def test_player_and_planner_cache_keys_include_planner_source(self) -> None:
        captured = []

        def capture_cache_key(**kwargs):
            captured.append(kwargs)
            return {}

        with mock.patch.object(
            package_cache, "build_cache_key", side_effect=capture_cache_key
        ), mock.patch.object(
            package_cache, "compiler_identity", return_value="synthetic-compiler"
        ), mock.patch.object(
            package_cache, "compiler_target", return_value="synthetic-target"
        ):
            identity = package_cache.build_title_input_identity(
                manifest={"id": "synthetic-cache-test", "schema_version": 1},
                executable_name="EBOOT.BIN",
                executable_sha256="2" * 64,
                modules=[],
            )
            title_codegen_plan._cache_key_for_build(
                input_hashes={}, title_input_identity=identity, plan=self.plan(),
                selected_optional=set(), funcs_per_chunk=64, public_safe=True,
                compiler_name="gcc",
            )
            nk_cli._current_package_cache_key(
                self.synthetic,
                self.synthetic_path,
                "synthetic-executable-hash",
                None,
                None,
                identity,
                public_safe=True,
            )

        expected = package_cache.sha256_file(ROOT / "tools" / "title_codegen_plan.py")
        self.assertEqual(len(captured), 2)
        for call in captured:
            self.assertEqual(call["codegen_options"].get("planner_sha256"), expected)

    def test_planner_cache_key_returns_reusable_options_and_tool_digests(self) -> None:
        def file_digest(path) -> str:
            name = Path(path).name
            return {"title_codegen_plan.py": "planner-digest",
                    "codegen.py": "codegen-digest"}.get(name, "other-digest")

        with mock.patch.object(package_cache, "build_cache_key",
                               return_value={"key": "synthetic"}) as build_key, \
                mock.patch.object(package_cache, "sha256_file", side_effect=file_digest), \
                mock.patch.object(package_cache, "analyzer_sources_sha256",
                                  return_value="analyzer-digest"), \
                mock.patch.object(package_cache, "compiler_identity", return_value="compiler"), \
                mock.patch.object(package_cache, "compiler_target", return_value="target"), \
                mock.patch.object(package_cache, "source_tree_digest", return_value="runtime"), \
                mock.patch.object(package_cache, "native_compile_flags", return_value=[]):
            result = title_codegen_plan._cache_key_for_build(
                input_hashes={}, title_input_identity={}, plan=self.plan(),
                selected_optional=set(), funcs_per_chunk=2000, compiler_name="gcc",
            )

        self.assertIsInstance(result, tuple)
        key, options, tool_digests = result
        self.assertEqual(key, {"key": "synthetic"})
        self.assertEqual(options["planner_sha256"], "planner-digest")
        self.assertEqual(tool_digests, {
            "planner": "planner-digest", "analyzer": "analyzer-digest", "codegen": "codegen-digest",
        })
        self.assertEqual(build_key.call_args.kwargs["analyzer_sha256"], tool_digests["analyzer"])
        self.assertEqual(build_key.call_args.kwargs["codegen_sha256"], tool_digests["codegen"])

    def test_player_and_planner_hash_a_runtime_placed_module_alike(self) -> None:
        manifest = copy.deepcopy(self.synthetic)
        module = {"name": "level01.prx", "required": True, "role": "guest-prx",
                  "placement": "runtime", "guest_path": "disc0:/PSP_GAME/USRDIR/level01.prx"}
        manifest["modules"] = [module]
        captured = []

        def capture_cache_key(**kwargs):
            captured.append(kwargs)
            return {}

        with tempfile.TemporaryDirectory(prefix="title_codegen_runtime_hash_") as temp_dir:
            module_dir = Path(temp_dir)
            (module_dir / "level01.prx").write_bytes(b"synthetic runtime-placed module")
            game_elf = module_dir / "game.elf"
            game_elf.write_bytes(b"synthetic executable")
            with mock.patch.object(
                package_cache, "build_cache_key", side_effect=capture_cache_key
            ), mock.patch.object(
                package_cache, "compiler_identity", return_value="synthetic-compiler"
            ), mock.patch.object(
                package_cache, "compiler_target", return_value="synthetic-target"
            ):
                nk_cli._current_package_cache_key(
                    manifest, self.synthetic_path, "synthetic-executable-hash",
                    module_dir, None, {}, public_safe=True,
                )
            planned = title_codegen_plan._hash_package_inputs(
                self.synthetic_path, game_elf, [module],
                {"level01.prx": module_dir / "level01.prx"}, None,
            )
        self.assertEqual(len(captured), 1)
        player_modules = captured[0]["input_hashes"]["modules"]
        self.assertEqual(player_modules, planned["modules"])
        self.assertEqual(player_modules[0]["load_address"], "runtime")

    def test_optional_guest_modules_require_explicit_selection(self) -> None:
        manifest = copy.deepcopy(self.synthetic)
        manifest["modules"] = [
            {
                "name": "required.prx",
                "load_address": 0x08C00000,
                "required": True,
                "role": "guest-prx",
            },
            {
                "name": "optional.prx",
                "load_address": 0x08C10000,
                "required": False,
                "role": "optional-guest-prx",
            },
        ]
        default = self.plan(manifest, module_dir=Path("modules"))
        self.assertTrue(any("required.prx@" in arg for arg in default["commands"]["codegen"]))
        self.assertFalse(any("optional.prx@" in arg for arg in default["commands"]["codegen"]))
        selected = self.plan(
            manifest,
            module_dir=Path("modules"),
            include_optional_modules={"optional.prx"},
        )
        self.assertTrue(any("optional.prx@" in arg for arg in selected["commands"]["codegen"]))
        with self.assertRaisesRegex(ValueError, "unknown optional"):
            self.plan(
                manifest,
                module_dir=Path("modules"),
                include_optional_modules={"missing.prx"},
            )

    def test_module_binding_rejects_ambiguous_separator(self) -> None:
        manifest = copy.deepcopy(self.synthetic)
        manifest["modules"] = [{
            "name": "required.prx",
            "load_address": 0x08C00000,
            "required": True,
            "role": "guest-prx",
        }]
        with self.assertRaisesRegex(ValueError, "must not contain '@'"):
            self.plan(manifest, module_dir=Path("private@modules"))

    def test_cheat_patch_before_analysis(self) -> None:
        # Synthetic MIPS words. CWCheat base and types 2 and C from src/core/nk_cheats.h and .c.
        import hashlib
        from import_fixtures import _elf

        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            elf, patch = root / "stock.elf", root / "patch.ini"
            base = 0x08804000
            segment = struct.pack("<3I", 0x03E00008, 0, 0) * 3 + bytes(52)
            elf.write_bytes(_elf(segment, base + 36, base_vaddr=base, extra_sections=[(b".text", base, 8)]))
            stock = elf.read_bytes()
            header = f"# sha256 {hashlib.sha256(stock).hexdigest()}\n_C1 Test\n"
            codes = "_L 0xC0004000 0x03E00008\n_L 0x20004004 0x24020007\n"
            codes += "_L 0x20004000 0x0A201003\n_L 0x2000400C 0x0A201006\n"  # Jump through both caves.
            codes += "_L 0x20004010 0x24020008\n_L 0x2000401C 0x24020009\n"
            patch.write_text(header + codes)
            self.synthetic["executable"].update(base=base, entry=base, extra_executable_spans=[
                {"start": base + i, "end": base + i + 8} for i in (12, 24)])
            manifest_path = root / "manifest.json"
            manifest_path.write_text(json.dumps(self.synthetic))
            out = root / "variant"
            key_for_build = title_codegen_plan._cache_key_for_build
            recorded = {}

            def keep_options(**given):
                key, options, digests = key_for_build(**given)
                recorded.update(options)
                return key, options, digests

            with mock.patch.object(title_codegen_plan, "_cache_key_for_build", keep_options):
                title_codegen_plan.build_package(
                    self.synthetic, manifest_path=manifest_path, game_elf=elf, aot_stage=True,
                    output_dir=out, cheat_patch=patch, python_command=sys.executable,
                )
            # The build's options say that it is patched: that keeps it out of the authentic folder.
            self.assertEqual(recorded["cheat_stock_sha256"], hashlib.sha256(stock).hexdigest())
            generated = (out / "synthetic_recomp.c").read_text()
            self.assertIn("sr_cheats_register_patch();", generated)
            self.assertIn("sr_exec_span_register(0x0880400cu, 0x08804014u)", generated)
            self.assertIn("sr_exec_span_register(0x08804018u, 0x08804020u)", generated)
            image = (out / "synthetic_image.bin").read_bytes()
            self.assertEqual([struct.unpack_from("<I", image, i)[0] for i in (4, 16, 28)],
                             [0x24020007, 0x24020008, 0x24020009])
            self.assertEqual(elf.read_bytes(), stock)
            for bad, why in (("# sha256 " + "0" * 64 + "\n" + codes, "digest"),
                             (header + codes.replace("03E00008", "00000000"), "line 3.*stock"),
                             (header + codes + "_L 0xD0000000 0x10000001", "line 9.*unsupported"),
                             (header + codes.replace("20004004", "20004008"), "line 4.*code")):
                patch.write_text(bad)
                with self.assertRaisesRegex(title_codegen_plan.PackageRouteError, why):
                    title_codegen_plan.build_package(
                        self.synthetic, manifest_path=manifest_path, game_elf=elf,
                        output_dir=root / "bad", cheat_patch=patch,
                    )
                self.assertEqual(elf.read_bytes(), stock)
            with self.assertRaisesRegex(title_codegen_plan.PackageRouteError, "standalone host build"):
                title_codegen_plan.build_package(
                    self.synthetic, manifest_path=manifest_path, game_elf=elf, output_dir=root / "ace",
                    cheat_patch=patch, enhancement_package_path=manifest_path,
                )

    def test_cheat_caves_in_loaded_prx(self) -> None:
        # Synthetic PRX. src/rt/cheats.c (CHEATS_PSP_IMAGE_BASE) and nk_cheats.h give the bases.
        import hashlib
        from import_fixtures import _elf

        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            elf, patch = root / "stock.elf", root / "patch.ini"
            base = 0x08804000
            segment = struct.pack("<3I", 0x03E00008, 0, 0) * 3 + bytes(52)
            stock = _elf(segment, 36, e_type=0xFFA0, base_vaddr=0, extra_sections=[(b".text", 0, 8)])
            elf.write_bytes(stock)
            patch.write_text(f"# sha256 {hashlib.sha256(stock).hexdigest()}\n_C1 Two caves\n"
                             "_L 0x20004000 0x0A201003\n_L 0x2000400C 0x0A201006\n"
                             "_L 0x2000401C 0x24020009\n")
            spans = [{"start": base + i, "end": base + i + 8} for i in (12, 24)]
            self.synthetic["executable"].update(base=base, entry=base, extra_executable_spans=spans)
            manifest = root / "manifest.json"
            manifest.write_text(json.dumps(self.synthetic))
            out = root / "variant"
            title_codegen_plan.build_package(
                self.synthetic, manifest_path=manifest, game_elf=elf, aot_stage=True,
                output_dir=out, cheat_patch=patch, python_command=sys.executable,
            )
            generated = (out / "synthetic_recomp.c").read_text()
            for span in spans:
                self.assertIn(f"sr_exec_span_register({span['start']:#010x}u, {span['end']:#010x}u)", generated)
            self.assertEqual(struct.unpack_from("<I", (out / "synthetic_image.bin").read_bytes(), 28)[0], 0x24020009)
            self.assertEqual(elf.read_bytes(), stock)
            staged, _ = title_codegen_plan._patch_code(elf, patch, self.synthetic["executable"], root)
            _, summary, _, _ = title_codegen_plan._make_input_images(
                self.synthetic, staged, None, None, set(), cheat_variant=True)
            self.assertEqual(summary["executable_regions"], 3)
            moved = dict(self.synthetic["executable"], base=0x08810000)
            with self.assertRaisesRegex(title_codegen_plan.PackageRouteError, "PSP load address"):
                title_codegen_plan._patch_code(elf, patch, moved, root)
            spans[1]["end"] = base + len(segment) + 4
            manifest.write_text(json.dumps(self.synthetic))
            with self.assertRaisesRegex(title_codegen_plan.PackageRouteError, "file-backed"):
                title_codegen_plan.build_package(
                    self.synthetic, manifest_path=manifest, game_elf=elf,
                    output_dir=root / "bad", cheat_patch=patch,
                )

    def test_extra_spans(self) -> None:
        manifest = copy.deepcopy(self.synthetic)
        manifest["executable"] = dict(manifest["executable"])
        manifest["executable"]["extra_executable_spans"] = [
            {"start": 1, "end": 2}, {"start": 3, "end": 4}
        ]
        import analyze

        rendered = self.plan(manifest)["environment"]["TITLE_EXTRA_SPANS"]
        self.assertEqual(analyze.resolve_extra_spans(rendered, {}), [(1, 2), (3, 4)])
        for invalid in (rendered + ":", "1,4:3,5", "3,5:1,4"):
            with self.assertRaises(RuntimeError):
                analyze.parse_extra_spans(invalid)
        manifest["executable"]["extra_executable_spans"] = [{"start": 1, "end": 2}]
        manifest["executable"]["base"] = 0x08804000
        manifest["codegen_profile"] = "none"
        plan = self.plan(manifest, codegen_profile="none")
        self.assertEqual(plan["environment"]["TITLE_EXTRA_SPANS"], "0x00000001,0x00000002")
        manifest["executable"]["extra_executable_spans"] = []
        manifest["codegen_profile"] = "hst"
        with self.assertRaisesRegex(ValueError, "hst codegen profile requires"):
            self.plan(manifest)

    def test_profiles_and_chunk_bounds_fail_closed(self) -> None:
        for profile in ("unknown", " HST", "hst/unsafe", ""):
            with self.subTest(profile=profile):
                with self.assertRaises(ValueError):
                    self.plan(codegen_profile=profile)
        for count in (0, -1, 100001, True):
            with self.subTest(count=count):
                with self.assertRaises(ValueError):
                    self.plan(funcs_per_chunk=count)

    def test_unused_module_binding_and_bad_paths_fail_closed(self) -> None:
        manifest = copy.deepcopy(self.synthetic)
        manifest["modules"] = []
        with self.assertRaisesRegex(ValueError, "no guest modules"):
            self.plan(manifest, module_dir=Path("unused"))
        with self.assertRaisesRegex(ValueError, "control characters"):
            self.plan(game_elf=Path("bad\nelf"))
        with self.assertRaisesRegex(ValueError, "identify a file"):
            self.plan(build_dir=Path("."))
        with self.assertRaisesRegex(ValueError, "must be strings"):
            self.plan(include_optional_modules={1})

    def test_windows_style_bindings_are_rendered_with_forward_slashes(self) -> None:
        manifest = copy.deepcopy(self.synthetic)
        manifest["modules"] = [{
            "name": "required.prx",
            "load_address": 0x08C00000,
            "required": True,
            "role": "guest-prx",
        }]
        plan = self.plan(
            manifest,
            game_elf=Path(r"C:\private\EBOOT.elf"),
            build_dir=Path(r"C:\repo\build\synthetic"),
            module_dir=Path(r"C:\private\modules"),
        )
        rendered = json.dumps(plan)
        self.assertNotIn("\\\\", rendered)
        self.assertIn("C:/private/EBOOT.elf", rendered)
        self.assertIn("C:/repo/build/synthetic/synthetic_recomp.c", rendered)

    def test_plan_json_is_deterministic(self) -> None:
        first = title_codegen_plan.canonical_json(self.plan())
        second = title_codegen_plan.canonical_json(self.plan())
        self.assertEqual(first, second)
        self.assertEqual(json.loads(first)["title_manifest_id"], "synthetic-allegrex-v1")

    def test_manifest_profile_is_authoritative_when_cli_profile_is_omitted(self) -> None:
        plan = title_codegen_plan.build_plan(
            self.synthetic,
            game_name="synthetic",
            game_elf=Path("tests/fixtures/synthetic.elf"),
            build_dir=Path("build/synthetic"),
            module_dir=None,
            psp_header=None,
            codegen_profile=None,
        )
        self.assertEqual(plan["codegen_profile"], "none")
        with self.assertRaisesRegex(ValueError, "conflicts with the manifest"):
            self.plan(codegen_profile="hst")

    def test_cli_emits_json_and_never_executes_codegen(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            build_dir = Path(temp) / "build" / "synthetic"
            out_c = build_dir / "synthetic_recomp.c"
            proc = subprocess.run([
                sys.executable, str(ROOT / "tools" / "title_codegen_plan.py"),
                str(self.synthetic_path), "--game-name=synthetic",
                "--game-elf=tests/fixtures/synthetic.elf", f"--build-dir={build_dir}",
                "--profile=none",
            ], cwd=ROOT, capture_output=True, text=True, check=False)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            plan = json.loads(proc.stdout)
            self.assertEqual(plan["game_name"], "synthetic")
            # out_c is the file the planned codegen command would write, so its absence shows
            # the planner did not run codegen.
            self.assertIn(out_c, [Path(arg) for arg in plan["commands"]["codegen"]])
            self.assertFalse(out_c.exists())

    def test_resolve_make_safe_build_root_priority(self) -> None:
        with tempfile.TemporaryDirectory(prefix="build root ") as temp:
            temp_path = Path(temp)
            spaced_dest = temp_path / "spaced folder" / "output_package"
            spaced_dest.parent.mkdir(parents=True)

            # TEMP itself can contain spaces, even behind an 8.3 alias. The
            # selector only reads these two candidates, so use the drive root
            # (or /) and a mock alias independent of the temporary directory.
            safe_env_root = Path(Path.cwd().anchor)

            class ShortAlias(Path):
                def resolve(self, strict: bool = False):
                    return spaced_dest.parent

            short_mock = ShortAlias(safe_env_root / "SHORTP~1")

            # Priority 1: NK_BUILD_ROOT wins when set and safe
            with mock.patch.dict(os.environ, {"NK_BUILD_ROOT": str(safe_env_root)}):
                with mock.patch("title_codegen_plan._windows_short_path", return_value=short_mock):
                    res = title_codegen_plan._resolve_make_safe_build_root(spaced_dest)
                    self.assertEqual(res, safe_env_root.resolve())

            # Priority 2: When NK_BUILD_ROOT contains spaces, it is skipped and short_path wins
            unsafe_env_root = temp_path / "unsafe env root"
            with mock.patch.dict(os.environ, {"NK_BUILD_ROOT": str(unsafe_env_root)}):
                with mock.patch("title_codegen_plan._windows_short_path", return_value=short_mock):
                    res = title_codegen_plan._resolve_make_safe_build_root(spaced_dest)
                    self.assertEqual(res, short_mock)

            # Priority 3: When NK_BUILD_ROOT is unset, short_path wins
            with mock.patch.dict(os.environ, {}, clear=False):
                os.environ.pop("NK_BUILD_ROOT", None)
                with mock.patch("title_codegen_plan._windows_short_path", return_value=short_mock):
                    res = title_codegen_plan._resolve_make_safe_build_root(spaced_dest)
                    self.assertEqual(res, short_mock)

            # Priority 4: When neither is available, a new folder with a plain path (WorkFolderTests).
            # Priority 5: Without a place for one, fails with actionable PACKAGE_UNSUPPORTED_PATH.
            with mock.patch.dict(os.environ, {}, clear=False):
                os.environ.pop("NK_BUILD_ROOT", None)
                with mock.patch("title_codegen_plan._windows_short_path", return_value=None), \
                        mock.patch.object(plain_names.WORK_FOLDERS, "new", side_effect=PermissionError):
                    with self.assertRaises(title_codegen_plan.PackageRouteError) as caught:
                        title_codegen_plan._resolve_make_safe_build_root(spaced_dest)
                    self.assertEqual(caught.exception.code, "PACKAGE_UNSUPPORTED_PATH")
                    self.assertIn(spaced_dest.as_posix(), str(caught.exception))
                    self.assertIn("its path has a space", str(caught.exception))
                    self.assertIn("to a folder without spaces in its path", str(caught.exception))


class WorkFolderTests(unittest.TestCase):
    """#5707: a build whose output path has a space, on a drive without short names."""

    def setUp(self) -> None:
        self.root = _make_safe_temp_dir("nk-work-")
        self.addCleanup(shutil.rmtree, self.root, ignore_errors=True)
        self.temp = self.root / "temp"
        self.temp.mkdir()
        self.folders = plain_names.WorkFolders()
        for patch in (
            mock.patch.dict(os.environ),
            mock.patch.object(plain_names, "WORK_FOLDERS", self.folders),
            mock.patch.object(title_codegen_plan, "_windows_short_path", return_value=None),
            mock.patch.object(tempfile, "gettempdir", return_value=str(self.temp)),
        ):
            patch.start()
            self.addCleanup(patch.stop)
        os.environ.pop("NK_BUILD_ROOT", None)

    def data(self, *parts: str) -> Path:
        data: Path = self.root.joinpath(*parts)
        data.mkdir(parents=True)
        return data

    def resolve(self, data: Path, needed: int = 0) -> Path:
        folder: Path = title_codegen_plan._resolve_make_safe_build_root(
            data / "cache" / "package", data_root=data, needed_bytes=needed)
        self.addCleanup(self.folders.remove, folder)
        return folder

    def notes(self, data: Path) -> list[str]:
        folder = data.joinpath(*plain_names.WorkFolders.NOTES)
        return sorted(note.name for note in folder.iterdir()) if folder.is_dir() else []

    def test_the_places_in_their_order(self) -> None:
        beside = self.resolve(self.data("Nakagawa data"))
        self.assertEqual(beside.parent, self.root)
        spaced = self.data("My Games", "Nakagawa")
        self.assertEqual(self.resolve(spaced).parent, self.temp)
        # The drive's root comes last, also when the data folder is directly in it.
        drive = self.root / "drive"
        in_root = self.data("drive", "My Games")
        with mock.patch.object(title_codegen_plan, "_drive", return_value=drive):
            self.assertEqual(self.resolve(in_root).parent, self.temp)
            with mock.patch.object(tempfile, "gettempdir", return_value=str(self.data("spaced temp"))):
                self.assertEqual(self.resolve(in_root).parent, drive)

    def test_a_temporary_folder_with_a_space_is_used_by_its_short_name(self) -> None:
        """Drive C: keeps short names where the drive with the data has none."""
        spaced = self.data("Jane Doe", "Temp")
        names = {spaced: self.temp}
        with mock.patch.object(tempfile, "gettempdir", return_value=str(spaced)), \
                mock.patch.object(title_codegen_plan, "_windows_short_path", side_effect=names.get):
            self.assertEqual(self.resolve(self.data("My Games", "Nakagawa")).parent, self.temp)

    def test_a_place_that_cannot_be_written_is_passed_over(self) -> None:
        real = Path.mkdir

        def refused(path: Path, *args, **kwargs) -> None:
            if path.parent == self.root and path.name.startswith(self.folders.PREFIX):
                raise PermissionError(13, "denied")
            real(path, *args, **kwargs)

        data = self.data("Nakagawa data")
        with mock.patch.object(Path, "mkdir", refused):
            folder = self.resolve(data)
        self.assertEqual(folder.parent, self.temp)
        self.assertEqual(self.notes(data), [folder.name])

    def test_two_builds_get_two_folders_and_leave_none(self) -> None:
        data = self.data("Nakagawa data")
        first, second = self.resolve(data), self.resolve(data)
        self.assertNotEqual(first, second)
        self.assertEqual(self.notes(data), sorted((first.name, second.name)))
        self.folders.remove(first)
        self.assertFalse(first.exists())
        self.assertTrue(second.is_dir())
        self.folders.remove(second)
        self.assertFalse(second.exists())
        self.assertEqual(self.notes(data), [])
        # Only what it made: a folder NK_BUILD_ROOT names stays.
        self.folders.remove(self.temp)
        self.assertTrue(self.temp.is_dir())

    def test_a_stopped_build_leaves_no_folder_and_a_running_one_keeps_its_own(self) -> None:
        data = self.data("Nakagawa data")
        running = self.resolve(data)
        code = ("import os, sys, pathlib; sys.path.insert(0, sys.argv[1]); from nk_core import plain_names as p; "
                "f = p.WORK_FOLDERS.new(pathlib.Path(sys.argv[2]), pathlib.Path(sys.argv[3])); "
                "(f / 'unit.o').write_bytes(b'x'); print(f, flush=True); os._exit(9)")
        done = subprocess.run([sys.executable, "-c", code, str(ROOT / "tools"), str(self.root), str(data)],
                              capture_output=True, text=True, check=False)
        self.assertEqual(done.returncode, 9, done.stderr)
        stopped = Path(done.stdout.strip())
        self.assertTrue((stopped / "unit.o").is_file())
        # Notes that name something else: nothing of theirs is removed.
        notes = data.joinpath(*plain_names.WorkFolders.NOTES)
        kept = self.root / "nakagawa-work-00000000"
        kept.mkdir()
        (notes / "nakagawa-work-11111111").write_bytes(os.fsencode(kept))
        (notes / "nakagawa-work-22222222").write_bytes(b"")
        plain_names.WorkFolders.remove_stopped(data)
        self.assertFalse(stopped.exists())
        self.assertTrue(running.is_dir())
        self.assertTrue(kept.is_dir())
        self.assertEqual(self.notes(data),
                         sorted((running.name, "nakagawa-work-11111111", "nakagawa-work-22222222")))

    def test_a_removal_does_not_follow_a_link(self) -> None:
        kept = self.data("kept")
        (kept / "save.bin").write_bytes(b"kept")
        folder = self.resolve(self.data("Nakagawa data"))
        self.assertIsNotNone(title_codegen_plan._directory_link(kept, folder / "data-root"))
        self.assertEqual((folder / "data-root" / "save.bin").read_bytes(), b"kept")
        self.folders.remove(folder)
        self.assertFalse(folder.exists())
        self.assertEqual((kept / "save.bin").read_bytes(), b"kept")

    def usage(self, **free: int):
        """Free bytes by the name of a folder; ``other`` for the rest."""
        return mock.patch.object(title_codegen_plan.shutil, "disk_usage", side_effect=lambda path: (
            mock.Mock(free=free.get(Path(path).name, free["other"]))))

    def test_a_place_without_room_is_passed_over(self) -> None:
        data = self.data("Nakagawa data")
        mib = 1024**2
        with self.usage(cache=900 * mib, temp=900 * mib, other=100 * mib), \
                mock.patch.object(title_codegen_plan, "_drive", side_effect=lambda path: path):
            self.assertEqual(self.resolve(data, 500 * mib).parent, self.temp)

    def test_a_full_drive_is_named(self) -> None:
        data = self.data("My Games", "Nakagawa")
        mib = 1024**2
        drive_c, drive_d = Path("/drive-c"), Path("/drive-d")
        readable = title_codegen_plan._readable_name
        # Both drives are too full, then only C: could be written. A build on D: also needs
        # room for the finished copy there.
        for writable, said in ((True, "3.0 GB of free space on /drive-d"),
                               (False, "1.5 GB of free space on /drive-c")):
            with self.subTest(writable=writable), self.usage(cache=9000 * mib, other=100 * mib), \
                    mock.patch.object(title_codegen_plan, "_drive", side_effect=lambda path: (
                        drive_c if path == self.temp else drive_d)), \
                    mock.patch.object(title_codegen_plan, "_readable_name", side_effect=lambda path, usable=writable: (
                        readable(path) if usable or path != drive_d else None)), \
                    self.assertRaises(title_codegen_plan.PackageRouteError) as caught:
                self.resolve(data, 1536 * mib)
            self.assertEqual(caught.exception.code, "PACKAGE_DISK_FULL")
            self.assertEqual(str(caught.exception).replace("\\", "/"),
                             f"Building this game needs about {said}, and 100 MB is free.")
        # No room for the finished package: no place to build in helps.
        with self.usage(cache=100 * mib, other=9000 * mib), \
                self.assertRaises(title_codegen_plan.PackageRouteError) as caught:
            self.resolve(data, 500 * mib)
        self.assertEqual(caught.exception.code, "PACKAGE_DISK_FULL")
        self.assertIn("500 MB", str(caught.exception))
        self.assertEqual(list(self.temp.iterdir()), [])
        self.assertEqual(self.notes(data), [])

    def test_a_package_that_does_not_fit_is_not_copied(self) -> None:
        folder, target = self.data("built"), self.data("Nakagawa data") / "package"
        (folder / "game.bin").write_bytes(b"x" * 100)
        with mock.patch.object(title_codegen_plan.shutil, "disk_usage", return_value=mock.Mock(free=99)), \
                self.assertRaises(title_codegen_plan.PackageRouteError) as caught:
            title_codegen_plan._require_room_for_package(folder, target)
        self.assertEqual(caught.exception.code, "PACKAGE_DISK_FULL")
        with mock.patch.object(title_codegen_plan.shutil, "disk_usage", return_value=mock.Mock(free=100)):
            title_codegen_plan._require_room_for_package(folder, target)

    def test_the_shared_build_folder_leaves_none_after_a_failed_build(self) -> None:
        """The player's data folder holds BUILD_ROOT too: its work folder goes with the build."""
        class StopAtMake(Exception):
            pass

        data = self.data("Nakagawa data")
        elf = self.root / "fixture.elf"
        elf.write_bytes(b"synthetic ELF identity")
        manifest = ROOT / "assets" / "titles" / "synthetic-title2.json"
        seen: list[Path] = []
        run = subprocess.run

        def stop_at_make(argv, **kwargs):
            if Path(argv[0]).name != "fixture-make":
                return run(argv, **kwargs)
            seen.append(Path(kwargs["env"]["BUILD_ROOT"]))
            self.assertTrue(seen[0].parent.is_dir())
            self.assertEqual(self.notes(data), [seen[0].parent.name])
            raise StopAtMake

        os.environ["BUILD_ROOT"] = str(data / "cache" / "build")
        with mock.patch.object(title_codegen_plan.shutil, "which",
                               side_effect=lambda name, **_kwargs: f"/fixture/{name}"), \
                mock.patch.object(title_codegen_plan, "_version_identity", return_value=("tool", "tool 1")), \
                mock.patch.object(title_codegen_plan.subprocess, "run", side_effect=stop_at_make), \
                self.assertRaises(StopAtMake):
            title_codegen_plan.build_package(
                json.loads(manifest.read_text(encoding="utf-8")), manifest_path=manifest, game_elf=elf,
                output_dir=self.root / "package", game_name="synthetic", make_command="fixture-make",
                aot_stage=True, data_root=data)
        self.assertEqual(len(seen), 1)
        self.assertFalse(title_codegen_plan._make_unsafe(seen[0].as_posix()))
        self.assertFalse(seen[0].parent.exists())
        self.assertEqual(self.notes(data), [])

    def test_linux_package_refuses_old_tools_before_codegen(self) -> None:
        # docs/SETUP.md. Reaching the cache lookup means both tools passed preflight.
        reached_cache = title_codegen_plan.PackageRouteError("CACHE_PROBE", "reached cache")
        manifest = ROOT / "assets" / "titles" / "synthetic.json"
        elf = self.root / "game.elf"
        elf.write_bytes(b"fixture")
        for linux, target, make, gcc, need in (
                (True, "host", "3.82", "11.2.0", "GNU Make 4.0"),
                (True, "host", "4.3", "4.8.5", "GCC 4.9"),
                (True, "host", "3.99", "4.9.0", "GNU Make 4.0"),
                (True, "host", "4.0", "4.9.0", None),
                (False, "host", "3.82", "4.8.5", None),
                (True, "android", "3.82", "4.8.5", None)):
            with self.subTest(linux=linux, target=target, make=make, gcc=gcc), mock.patch.dict(os.environ, CC="gcc"), \
                    mock.patch.object(title_codegen_plan, "_linux_host", return_value=linux), \
                    mock.patch.object(package_cache, "android_sdl3_library_sha256", return_value="a" * 64), \
                    mock.patch.object(title_codegen_plan, "_make_input_images", return_value=([], {}, [], [])), \
                    mock.patch.object(title_codegen_plan.shutil, "which", return_value="tool"), \
                    mock.patch.object(title_codegen_plan, "_version_identity",
                                      side_effect=[("make", f"GNU Make {make}"), ("gcc", f"gcc (GNU) {gcc}")]), \
                    mock.patch.object(title_codegen_plan, "_cache_key_for_build", side_effect=reached_cache):
                with self.assertRaisesRegex(title_codegen_plan.PackageRouteError, need or "reached cache") as error:
                    title_codegen_plan.build_package(
                        title_manifest.load_manifest(manifest), manifest_path=manifest, game_elf=elf,
                        output_dir=self.root / "package", game_name="synthetic", target=target)
                self.assertEqual(error.exception.code, "PACKAGE_TOOLCHAIN_MISSING" if need else "CACHE_PROBE")

    def test_the_linux_library_check_gets_a_build_folder_make_can_read(self) -> None:
        import nk_doctor_checks

        seen: list[Path] = []

        def answer(environ, **_kwargs):
            seen.append(Path(environ["BUILD_ROOT"]))
            self.assertTrue(seen[0].parent.is_dir())
            return mock.Mock(unanswered="", refusal="BUILD_LIBRARIES_MISSING: Vulkan")

        os.environ["BUILD_ROOT"] = str(self.data("Nakagawa data") / "cache" / "build")
        with mock.patch.object(title_codegen_plan, "_linux_host", return_value=True), \
                mock.patch.object(nk_doctor_checks, "linux_build_library_gaps", side_effect=answer), \
                self.assertRaises(title_codegen_plan.PackageRouteError) as caught:
            title_codegen_plan._refuse_missing_build_libraries("host")
        self.assertEqual(caught.exception.code, "BUILD_LIBRARIES_MISSING")
        self.assertFalse(title_codegen_plan._make_unsafe(seen[0].as_posix()))
        self.assertFalse(seen[0].parent.exists())

    def test_a_data_root_with_a_space_is_read_through_a_link(self) -> None:
        """The 60 FPS packages read the game's files in place, below the same data folder."""
        spaced = self.data("Nakagawa data", "titles")
        named = title_codegen_plan._make_safe_directory(spaced, "enhancement data root", link_dir=self.temp)
        self.assertEqual(named.parent, self.temp)
        self.assertTrue(os.path.samefile(named, spaced))


@unittest.skipUnless(sys.platform == "win32", "SKIP: other systems need no other names")
def _junction(target: Path, link: Path) -> None:
    import _winapi

    getattr(_winapi, "CreateJunction")(str(target), str(link))  # noqa: B009 - mypy runs for Linux


@unittest.skipUnless(sys.platform == "win32", "SKIP: only a build on Windows gives folders other names")
class PlainNamesTests(unittest.TestCase):
    """#5618: a build calls every folder by a name GNU Make, cmd.exe and binutils can read."""

    def setUp(self) -> None:
        self.names = plain_names.PlainNames()
        self.addCleanup(self.names.close)
        scratch = tempfile.TemporaryDirectory(prefix="nk-names-")
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)
        self.folders = ["José", "Björn Andersson", "Łukasz", "Иван", "山田", "O'Brien", "R&D, 1",
                        "John(Work)", "Zoë (Work)", "a=b"]
        for name in ["Lukas", *self.folders]:
            (self.root / name).mkdir()
            (self.root / name / "kept.txt").write_text(name, encoding="utf-8")

    def test_every_folder_gets_a_name_make_can_read(self) -> None:
        self.assertEqual(self.names.name(self.root / "Lukas"), self.root / "Lukas")
        for folder in self.folders:
            with self.subTest(folder=folder):
                path = self.root / folder
                self.assertTrue(title_codegen_plan._make_unsafe(path.as_posix()))
                named = self.names.name(path)
                assert named is not None
                self.assertFalse(plain_names.needs_plain_name(named.as_posix()))
                self.assertTrue(os.path.samefile(named, path))
                self.assertEqual(self.names.name(path), named, "one name for one build")

    def test_make_and_the_compiler_run_below_such_a_folder(self) -> None:
        """An installation is below the user folder, its tools and source included."""
        make, compiler = shutil.which("mingw32-make"), shutil.which("gcc")
        if compiler is None:
            self.skipTest("TOOLCHAIN_MISSING: gcc is needed")
        if make is None:
            self.skipTest("SKIP: mingw32-make is needed")

        for folder in self.folders:
            with self.subTest(folder=folder):
                base = self.root / folder
                source, output, temporary = base / "source", base / "output", base / "tmp"
                for made in (source, output, temporary):
                    made.mkdir()
                (source / "main.c").write_text("int main(void) { return 0; }\n", encoding="ascii")
                (source / "Makefile").write_text("$(OUT)/x.exe: main.c\n\tgcc $< -o $@\n", encoding="ascii")
                # Make's folder has the compiler too. The one found first can be a cache's stand-in,
                # alone in a folder of its own, as in hosted CI.
                tools = Path(make).parent
                _junction(tools.parent, base / "tools")
                system = os.path.join(os.environ["SystemRoot"], "System32")
                here = {"PATH": os.pathsep.join([str(base / "tools" / tools.name), system]),
                        "TMP": str(temporary), "TEMP": str(temporary)}
                with mock.patch.dict(os.environ, here), \
                        mock.patch.object(plain_names, "NAMES", self.names):
                    plain_names.use_for_tools()
                    found = shutil.which("mingw32-make")
                    assert found is not None
                    self.assertFalse(plain_names.needs_plain_name(found))
                    out = self.names.name(output)
                    assert out is not None
                    done = subprocess.run([found, f"OUT={out.as_posix()}"], cwd=self.names.name(source),
                                          capture_output=True, text=True, errors="replace", check=False)
                self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
                self.assertTrue((output / "x.exe").is_file())

    def test_make_reads_no_dependency_file_with_the_folders_own_name(self) -> None:
        """GCC writes the shorter of a source's two names into its dependency file, and below
        a user folder called ``Łukasz`` that is the folder's own. The cache's keys write those
        files before Make compiles, so Make then had no rule for a source it could not read
        (#5618)."""
        from nk_core import package_cache

        make, compiler = shutil.which("mingw32-make"), shutil.which("gcc")
        if compiler is None:
            self.skipTest("TOOLCHAIN_MISSING: gcc is needed")
        if make is None:
            self.skipTest("mingw32-make is needed")
        folders = ["Łukasz", "Иван", "O'Brien", "R&D, 1"]
        for folder in folders:
            with self.subTest(folder=folder), \
                    mock.patch.object(self.names, "PREFIX", "nakagawa-build-longer-than-the-folder-"), \
                    mock.patch.object(plain_names, "windows_short_path", return_value=None):
                build = self.names.name(self.root / folder)
                self.assertGreater(len(build.as_posix()), len(str(self.root / folder)))
                (build / "unit.c").write_text("int unit;\n", encoding="ascii")
                makefile = self.root / "Makefile"
                makefile.write_text(
                    f"include {(title_codegen_plan.ROOT / 'mk' / 'build_common.mk').as_posix()}\n"
                    f"compile-inputs: ;\ncompile: {build.as_posix()}/unit.o\n"
                    f"{build.as_posix()}/unit.o: {build.as_posix()}/unit.c\n"
                    f"\tgcc $(DEPFLAGS) -c $< -o $@\n-include {build.as_posix()}/unit.d\n",
                    encoding="ascii")
                done = title_codegen_plan._run_compile_phase(
                    make, env=dict(os.environ), jobs=1, progress_file=None, cwd=self.root,
                    object_cache=package_cache.ObjectCache(self.root / "objects"),
                    build_dir=build.as_posix(), make_overrides=("DEPFLAGS=",))
                self.assertEqual(done, 0)
                self.assertTrue((self.root / folder / "unit.o").is_file())
                self.assertFalse((self.root / folder / "unit.d").exists())

    def test_a_helper_program_gives_make_the_plain_name(self) -> None:
        """The SDL search resolves its folder, which gave Make the folder's own name again (#5682)."""
        import nk_doctor_checks

        for folder in self.folders:
            with self.subTest(folder=folder):
                toolchain = self.root / folder / "My Tools" / "ucrt64"
                for name in ("bin/gcc.exe", "include/SDL3/SDL.h", "include/SDL3_ttf/SDL_ttf.h",
                             "lib/libSDL3.dll.a", "bin/SDL3.dll", "include/vulkan/vulkan.h",
                             "lib/libvulkan-1.dll.a", "lib/gcc/x"):
                    (toolchain / name).parent.mkdir(parents=True, exist_ok=True)
                    (toolchain / name).write_bytes(b"")
                here = {"PATH": str(toolchain / "bin"), "VULKAN_SDK": str(toolchain)}
                with mock.patch.dict(os.environ, here), mock.patch.object(plain_names, "NAMES", self.names):
                    for name in ("SDL3_DIR", "SDL3_PATH", "MSYS_PATH", "CC", "GCC_EXEC_PREFIX"):
                        os.environ.pop(name, None)
                    plain_names.use_for_tools()
                    with mock.patch.object(nk_doctor_checks, "discover_vulkan_sdk",
                                           return_value=toolchain.resolve()), \
                            mock.patch.object(nk_doctor_checks, "_validate_pe_x64", return_value=(True, "")):
                        fragment = nk_doctor_checks.build_discovery_make_fragment(compiler="gcc")
                    prefix = os.environ["GCC_EXEC_PREFIX"]
                    listing = f"gcc -DNK_UI_WITH_SDL3 {fragment}"
                    missed = title_codegen_plan._text_engine_not_used(listing, os.environ)
                    used = title_codegen_plan._text_engine_not_used(
                        listing + "-DNK_UI_WITH_SDL_TTF", os.environ)
                values = dict(line.split(" := ", 1) for line in fragment.splitlines())
                self.assertEqual(values["SDL3_ERROR"], "")
                for key in ("override VULKAN_SDK", "SDL3_DIR", "SDL3_DLL", "SDL3_INC_FLAGS", "SDL3_LDFLAGS"):
                    self.assertFalse(plain_names.needs_plain_name(values[key]), values[key])
                self.assertTrue(os.path.samefile(values["SDL3_DIR"], toolchain))
                self.assertFalse(plain_names.needs_plain_name(prefix), prefix)
                self.assertTrue(os.path.samefile(prefix, toolchain / "lib" / "gcc"))
                assert missed is not None
                self.assertTrue(os.path.samefile(missed, toolchain))
                self.assertIsNone(used)

    def test_junctions_go_and_the_folders_stay(self) -> None:
        # As on a drive without 8.3 names.
        with mock.patch.object(plain_names, "windows_short_path", return_value=None):
            named = [self.names.name(self.root / folder) for folder in self.folders]
        folder = self.names._folder
        assert folder is not None and all(named)
        for source, link in zip(self.folders, named, strict=True):
            assert link is not None
            self.assertEqual((link / "kept.txt").read_text("utf-8"), source)
        self.names.close()
        self.assertFalse(folder.exists())
        for name in self.folders:
            self.assertTrue((self.root / name / "kept.txt").is_file())

    def test_the_folder_of_the_junctions_is_private(self) -> None:
        powershell = shutil.which("pwsh") or shutil.which("powershell")
        if powershell is None:
            self.skipTest("SKIP: PowerShell is needed")
        with mock.patch.object(plain_names, "windows_short_path", return_value=None):
            self.names.name(self.root / self.folders[0])
        assert self.names._folder is not None
        self.assertEqual(self.names._folder.parent, Path(os.environ["ProgramData"]))
        sddl = subprocess.run(
            [powershell, "-NoProfile", "-Command", "(Get-Acl -LiteralPath $env:NK_TEST_FOLDER).Sddl"],
            env={**os.environ, "NK_TEST_FOLDER": str(self.names._folder)},
            capture_output=True, text=True, check=True).stdout.strip()
        # Users, Authenticated Users, Everyone, Interactive: none of them, not even to read.
        self.assertIn("D:P", sddl)
        for group in (";;;BU)", ";;;AU)", ";;;WD)", ";;;IU)"):
            self.assertNotIn(group, sddl)

    def test_no_name_is_a_refusal_that_says_what_to_do(self) -> None:
        """Without a plain name and without a place for a work folder (#5707)."""
        folder = self.root / self.folders[0]
        with mock.patch.object(plain_names, "windows_short_path", return_value=None), \
                mock.patch.object(plain_names, "NAMES", self.names), \
                mock.patch.object(title_codegen_plan, "_new_work_folder", return_value=None), \
                mock.patch.object(tempfile, "mkdtemp", side_effect=PermissionError(13, "denied")):
            with self.assertRaisesRegex(plain_names.PlainNameError, "--user-data-root"):
                self.names.name(folder)
            with self.assertRaises(title_codegen_plan.PackageRouteError) as refused:
                title_codegen_plan._resolve_make_safe_build_root(folder / "output")
        self.assertEqual(refused.exception.code, "PACKAGE_UNSUPPORTED_PATH")
        self.assertIn(self.folders[0], str(refused.exception))

    def test_no_name_builds_in_a_new_work_folder(self) -> None:
        """#5707: a folder that can get no plain name is no reason to refuse a build while another place
        has room. The build works there, and the folder goes when it ends."""
        folder, work = self.root / self.folders[0], plain_names.WorkFolders()
        temporary = _make_safe_temp_dir("nk-work-")
        self.addCleanup(shutil.rmtree, temporary, ignore_errors=True)
        with mock.patch.dict(os.environ), \
                mock.patch.object(plain_names, "windows_short_path", return_value=None), \
                mock.patch.object(plain_names, "NAMES", self.names), \
                mock.patch.object(plain_names, "WORK_FOLDERS", work), \
                mock.patch.object(tempfile, "gettempdir", return_value=str(temporary)), \
                mock.patch.object(tempfile, "mkdtemp", side_effect=PermissionError(13, "denied")):
            os.environ.pop("NK_BUILD_ROOT", None)
            built = title_codegen_plan._resolve_make_safe_build_root(folder / "output")
        self.assertEqual(built.parent, temporary)
        self.assertTrue(built.is_dir())
        self.assertFalse(plain_names.needs_plain_name(built.as_posix()))
        self.assertFalse(title_codegen_plan._make_unsafe(built.as_posix()))
        work.remove(built)
        self.assertFalse(built.exists())
        self.assertEqual((folder / "kept.txt").read_text("utf-8"), self.folders[0])

    def test_a_build_with_plain_names_is_as_before(self) -> None:
        plain = self.root / "Lukas"
        # Windows has this folder on every PATH, brackets and all.
        programs = os.environ.get("ProgramFiles(x86)", str(plain))
        here = {"PATH": os.pathsep.join([str(plain), os.path.join(programs, "Common Files")]), "TMP": str(plain), "TEMP": str(plain), "CC": "gcc"}
        with mock.patch.dict(os.environ, here), mock.patch.object(plain_names, "NAMES", self.names):
            before = dict(os.environ)
            plain_names.use_for_tools()
            self.assertEqual(dict(os.environ), before)
            self.assertIs(self.names.name(plain), plain)
            self.assertEqual(plain_names.program("python"), "python")
        self.assertIsNone(self.names._folder)
        line = f'gcc -I"{plain.as_posix()}/include" -c x.c -o build/x.o'
        self.assertIs(plain_names.real_names(line), line)

    def test_only_the_32_bit_programs_keep_their_brackets(self) -> None:
        programs, beside = self.root / "Programs (x86)", self.root / "Programs (x86) Tools"
        for folder in (programs / "Tool", beside):
            folder.mkdir(parents=True)
        here = {"PATH": os.pathsep.join(map(str, (programs, programs / "Tool", beside))),
                "ProgramFiles(x86)": str(programs)}
        with mock.patch.dict(os.environ, here), mock.patch.object(plain_names, "NAMES", self.names):
            plain_names.use_for_tools()
            path = os.environ["PATH"].split(os.pathsep)
        self.assertEqual(path[:2], [str(programs), str(programs / "Tool")])
        self.assertFalse(plain_names.needs_plain_name(path[2]), path[2])
        self.assertTrue(os.path.samefile(path[2], beside))

    def test_a_cached_object_is_found_again_under_the_next_name(self) -> None:
        folder = self.root / self.folders[0]
        keys, lines = [], []
        with mock.patch.object(plain_names, "windows_short_path", return_value=None):
            for _build in range(2):
                names = plain_names.PlainNames()
                self.addCleanup(names.close)
                tools = names.name(folder)
                line = f"{tools.as_posix()}/bin/gcc -I{tools} -c x.c -o build/x.o"
                lines.append(line)
                keys.append(package_cache.object_cache_key(
                    package_cache.CompileCommand(line=line, argv=(), source="x.c", output="build/x.o"),
                    compiler_identity_text=plain_names.real_names(f"COLLECT_GCC={tools}"),
                    build_dir="", preprocessed=b""))
        self.assertNotEqual(lines[0], lines[1])
        self.assertEqual(keys[0], keys[1])

    def test_which_folders_need_another_name(self) -> None:
        for folder in self.folders:
            self.assertTrue(plain_names.needs_plain_name(f"home/{folder}/AppData"), folder)
        for folder in ("Lukas", "Jane Doe", "a-b_c.d~1", "x+y@home!"):
            self.assertFalse(plain_names.needs_plain_name(f"home/{folder}/AppData"), folder)

    def test_names_go_when_the_process_ends(self) -> None:
        code = ("import sys, pathlib; sys.path.insert(0, sys.argv[1]); from nk_core import plain_names as p; "
                "p.windows_short_path = lambda path: None; "
                "print(p.NAMES.name(pathlib.Path(sys.argv[2])).parent)")
        done = subprocess.run([sys.executable, "-c", code, str(ROOT / "tools"), str(self.root / self.folders[0])],
                              capture_output=True, text=True, check=True)
        folder = Path(done.stdout.strip())
        self.assertTrue(folder.name.startswith(self.names.PREFIX), folder)
        self.assertFalse(folder.exists())

    def noted(self, name: str, *, make: bool = True) -> Path:
        """A folder of names with one junction, noted as a build notes its own."""

        folder = self.root / "Lukas" / name
        if make:
            folder.mkdir()
            _junction(self.root, folder / "0")
        notes = self.root / "nakagawa-build-names"
        notes.mkdir(exist_ok=True)
        (notes / name).write_text(str(folder), encoding="utf-8")
        return folder

    def ended(self) -> int:
        process = subprocess.Popen([sys.executable, "-c", ""])
        process.wait()
        return process.pid

    def test_a_stopped_build_leaves_nothing_for_long(self) -> None:
        with mock.patch.dict(os.environ, {"ProgramData": str(self.root / "Lukas")}), \
                mock.patch.object(tempfile, "gettempdir", return_value=str(self.root)), \
                mock.patch.object(plain_names, "windows_short_path", return_value=None):
            left = self.noted(f"{self.names.PREFIX}{self.ended()}-abc")
            running = self.noted(f"{self.names.PREFIX}{os.getpid()}-abc")
            gone = self.noted(f"{self.names.PREFIX}{self.ended()}-gone", make=False)
            self.names.name(self.root / self.folders[0])
            assert self.names._folder is not None
            notes = {note.name for note in (self.root / "nakagawa-build-names").iterdir()}
            self.assertFalse(left.exists())
            self.assertTrue((running / "0").exists(), "a running build keeps its names")
            self.assertEqual(notes, {running.name, self.names._folder.name})
            self.assertNotIn(gone.name, notes)
            self.names.close()
            self.assertEqual([note.name for note in (self.root / "nakagawa-build-names").iterdir()],
                             [running.name])
        self.assertTrue((self.root / "Lukas" / "kept.txt").is_file())

    def test_only_the_builders_own_folders_are_cleaned_up(self) -> None:
        """A folder it did not note stays, and so does one that is a link or somebody else's."""

        kept = self.root / "kept"
        kept.mkdir()
        _junction(self.root / "Lukas", kept / "link")
        with mock.patch.dict(os.environ, {"ProgramData": str(self.root / "Lukas")}), \
                mock.patch.object(tempfile, "gettempdir", return_value=str(self.root)):
            unnoted = self.noted(f"{self.names.PREFIX}{self.ended()}-unnoted")
            (self.root / "nakagawa-build-names" / unnoted.name).unlink()
            linked = self.noted(f"{self.names.PREFIX}{self.ended()}-linked", make=False)
            _junction(kept, linked)
            for name in ("99999999999999999999-x", "²-x", "4294967296-x", "x"):
                self.noted(f"{self.names.PREFIX}{name}", make=False)
            self.assertEqual(plain_names.left_over(), [linked])
            name = f"{self.names.PREFIX}{self.ended()}-moved"
            note = self.root / "nakagawa-build-names" / name
            for place in (kept / name, self.root / "Lukas" / "other", self.root / "Lukas" / "x" / ".." / name,
                          Path(name)):
                note.write_text(str(place), encoding="utf-8")
                self.assertEqual(plain_names.left_over(), [linked], place)
            note.write_text(str(self.root / "Lukas" / name), encoding="utf-8")
            self.assertIn(self.root / "Lukas" / name, plain_names.left_over())
            note.unlink()
            for folder in plain_names.left_over():
                plain_names._remove(folder)
            self.assertTrue((unnoted / "0").exists())
            self.assertTrue(linked.is_junction())
            self.assertTrue((kept / "link").is_junction(), "a removal went through a link")
        self.assertTrue(plain_names._is_own_folder(unnoted))
        self.assertFalse(plain_names._is_own_folder(linked))
        self.assertFalse(plain_names._is_own_folder(Path(os.environ["SystemRoot"])))
        self.assertFalse(plain_names._is_own_folder(self.root / "missing"))

    def test_a_folder_that_cannot_be_named_does_not_stop_the_next(self) -> None:
        """Windows makes a junction to a network folder and then can't open it."""
        import _winapi

        real = getattr(_winapi, "CreateJunction")  # noqa: B009 - mypy runs for Linux

        def junction(target: str, link: str) -> None:
            if self.folders[0] not in target:
                real(target, link)
                return
            (self.root / "nowhere").mkdir()
            real(str(self.root / "nowhere"), link)
            (self.root / "nowhere").rmdir()

        with mock.patch.object(plain_names, "windows_short_path", return_value=None), \
                mock.patch.object(_winapi, "CreateJunction", junction):
            with self.assertRaises(plain_names.PlainNameError):
                self.names.name(self.root / self.folders[0])
            named = self.names.name(self.root / self.folders[1])
        assert named is not None and self.names._folder is not None
        self.assertTrue(os.path.samefile(named, self.root / self.folders[1]))
        folder = self.names._folder
        self.names.close()
        self.assertFalse(folder.exists())


class FolderNamesTests(unittest.TestCase):
    """#5618, on every system."""

    def test_response_file_backslash_is_unsafe_only_as_a_literal(self) -> None:
        self.assertFalse(title_codegen_plan._make_unsafe(PureWindowsPath(r"C:\Jane\2").as_posix()))
        self.assertTrue(title_codegen_plan._make_unsafe(PurePosixPath(r"/Jane\2").as_posix()))

    def test_other_bytes_in_makes_listing_do_not_stop_a_build(self) -> None:
        """Make writes ``é`` as one byte. Read as UTF-8, that left no listing and a TypeError."""
        listing = [sys.executable, "-c", "import sys; sys.stdout.buffer.write(b'Jos\\xe9 \\x81\\n')"]
        with mock.patch.object(title_codegen_plan, "_make_build_command", return_value=listing), \
                contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(title_codegen_plan._run_compile_phase(
                "make", env=dict(os.environ), jobs=1, progress_file=None, object_cache=None,
                build_dir="build", cwd=ROOT), 0)

    def test_the_log_says_when_sdl3_ttf_is_left_out(self) -> None:
        listing = [sys.executable, "-c", "print('gcc -DNK_UI_WITH_SDL3 -c x.c -o build/x.o')"]
        for toolchain in (Path("toolchain"), None):
            output = io.StringIO()
            with mock.patch.object(title_codegen_plan, "_make_build_command", return_value=listing), \
                    mock.patch.object(title_codegen_plan, "_text_engine_not_used", return_value=toolchain), \
                    contextlib.redirect_stdout(output):
                self.assertEqual(title_codegen_plan._run_compile_phase(
                    "make", env=dict(os.environ), jobs=1, progress_file=None, object_cache=None,
                    build_dir="build", cwd=ROOT), 0)
            self.assertEqual("BUILD_OPTION_MISSING: SDL3_ttf is installed in toolchain" in output.getvalue(),
                             toolchain is not None)

    def test_an_android_build_finds_its_folders_below_any_user_folder(self) -> None:
        """#5728: SDL3's headers, the APK's library and the NDK's compiler are below the user folder.

        The lookup is the Makefile's own. Off Windows a link stands for the 8.3 name or junction
        that Windows gives a folder, so a name outside the PC's code page is only tried there.
        """
        from test_android_build import _isolated_make_environment

        make = shutil.which("mingw32-make") or shutil.which("make")
        if make is None:
            self.skipTest("SKIP: GNU Make is needed")
        scratch = tempfile.TemporaryDirectory(prefix="nk-android-names-")
        self.addCleanup(scratch.cleanup)
        root = Path(scratch.name).resolve()
        if " " in str(root) or not str(root).isascii():
            self.skipTest("SKIP: the temporary folder needs a plain name")
        windows = sys.platform == "win32"
        for number, user in enumerate(("John Doe", "Łukasz", "O'Brien", "José")):
            home, names = root / user, plain_names.PlainNames()
            self.addCleanup(names.close)
            header = home / "SDL" / "include" / "SDL3" / "SDL_version.h"
            library = home / "sdl3" / "libSDL3.so"
            text_headers = [home / "SDL_ttf" / "include" / "SDL3_ttf" / name
                            for name in ("SDL_ttf.h", "SDL_textengine.h")]
            compiler = home / "ndk" / "bin" / f"aarch64-linux-android29-clang{'.cmd' if windows else ''}"
            for path in (header, library, *text_headers, compiler):
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text("", encoding="ascii")
            header.write_text("#define SDL_MAJOR_VERSION 3\n#define SDL_MINOR_VERSION 4\n"
                              "#define SDL_MICRO_VERSION 22\n", encoding="ascii")
            compiler.write_text("@echo compiler ran %1\n" if windows else '#!/bin/sh\necho compiler ran "$1"\n',
                                encoding="ascii")
            compiler.chmod(0o755)
            link = root / f"PLAIN~{number}"
            if not windows:
                link.symlink_to(home, target_is_directory=True)

            def short(path: Path, home: Path = home, link: Path = link) -> Path:
                return link / path.relative_to(home)

            def look(*goals: str, text: bool = True, user: str = user, home: Path = home, compiler: Path = compiler,
                     names: plain_names.PlainNames = names) -> subprocess.CompletedProcess[str]:
                here = {"CC": compiler.as_posix(), "NK_TARGET": "android",
                        "ANDROID_SDL3_INCLUDE": (home / "SDL" / "include").as_posix(),
                        "ANDROID_SDL3_LIBDIR": (home / "sdl3").as_posix(),
                        "BUILD_ROOT": (root / "build").as_posix(),
                        "PYTHON": Path(sys.executable).as_posix()}
                if text:
                    here["ANDROID_SDL3_TTF_INCLUDE"] = (home / "SDL_ttf" / "include").as_posix()
                if not windows:
                    # WSL adds Windows' folders to the PATH. Only Windows has other names for them.
                    here["PATH"] = os.pathsep.join(folder for folder in os.environ["PATH"].split(os.pathsep)
                                                   if folder.isascii() and plain_names._SPECIAL.isdisjoint(folder))
                with contextlib.ExitStack() as stack:
                    stack.enter_context(mock.patch.dict(
                        os.environ, {**_isolated_make_environment(os.environ), **here}, clear=True))
                    stack.enter_context(mock.patch.object(plain_names, "NAMES", names))
                    if not text:
                        os.environ.pop("ANDROID_SDL3_TTF_INCLUDE", None)
                    with contextlib.ExitStack() as other:
                        if not windows:
                            other.enter_context(mock.patch.object(sys, "platform", "win32"))
                            other.enter_context(mock.patch.object(plain_names, "windows_short_path", short))
                        plain_names.use_for_tools()
                    if not windows and user != "John Doe":
                        # $(wildcard) finds these names off Windows, so look at the names themselves.
                        for variable in here:
                            if variable.startswith("ANDROID_SDL3"):
                                self.assertIn("PLAIN~", os.environ[variable], variable)
                    probe = ("nk-names-probe: ; @$(CC) $(or $(SDL3_VERSION),no-header)"
                             "-$(or $(SDL3_TTF_AVAILABLE),no-text)")
                    return subprocess.run([make, "--no-print-directory", f"BUILD_ROOT={os.environ['BUILD_ROOT']}",
                                           "--eval", probe, *goals], cwd=ROOT, capture_output=True,
                                          text=True, errors="replace", check=False)

            with self.subTest(user=user):
                found = look("sdl3-check", "nk-names-probe")
                self.assertEqual(found.returncode, 0, found.stdout + found.stderr)
                self.assertIn("compiler ran 3.4.22-yes", found.stdout)
                if user != "John Doe":
                    continue  # each look reads the whole Makefile, which is slow on Windows
                # Not named, the text engine's headers are looked for beside SDL's.
                found = look("nk-names-probe", text=False)
                self.assertIn("compiler ran 3.4.22-yes", found.stdout, found.stderr)
                # A missing file still stops the build by name.
                for missing, variable in ((library, "ANDROID_SDL3_LIBDIR"), (header, "ANDROID_SDL3_INCLUDE")):
                    missing.unlink()
                    stopped = look("sdl3-check")
                    self.assertNotEqual(stopped.returncode, 0, stopped.stdout)
                    self.assertIn(f"NK_TARGET=android needs {variable}", stopped.stderr)

    def test_other_systems_keep_every_name(self) -> None:
        if sys.platform == "win32":
            self.skipTest("SKIP: Windows gives folders other names")
        names = plain_names.PlainNames()
        path = Path("/srv/José/R&D (1)")
        self.assertIs(names.name(path), path)
        self.assertIs(plain_names.name_in_use(path), path)
        before = dict(os.environ)
        plain_names.use_for_tools()
        self.assertEqual(dict(os.environ), before)


class CompileObjectReuseTests(unittest.TestCase):
    """#1306: the compile phase takes objects from the shared cache and stores new ones."""

    MAKEFILE = (
        "OBJS := $(BUILD_DIR)/a.o $(BUILD_DIR)/b.o $(EXTRA)\n"
        "compile: $(BUILD_DIR)/out.txt\n"
        "compile-inputs: $(BUILD_DIR)/gen.h\n"
        "$(BUILD_DIR)/gen.h:\n"
        "\t@mkdir -p $(BUILD_DIR)\n"
        "\t@echo '#define GENERATED 2' > $@\n"
        "$(BUILD_DIR)/out.txt: $(OBJS)\n"
        "\t@echo linked > $@\n"
        "$(BUILD_DIR)/b.o: $(BUILD_DIR)/gen.h\n"
        "$(BUILD_DIR)/%.o: %.c\n"
        "\t@mkdir -p $(BUILD_DIR)\n"
        "\tgcc $(OPT) -I$(BUILD_DIR) -MMD -MP -MF $(@:.o=.d) -MT $@ -c $< -o $@\n"
        "-include $(OBJS:.o=.d)\n"
    )

    def setUp(self) -> None:
        self.make = shutil.which("mingw32-make") or shutil.which("make")
        if shutil.which("gcc") is None:
            self.skipTest("TOOLCHAIN_MISSING: the compile-phase reuse test needs gcc")
        if self.make is None:
            self.skipTest("the compile-phase reuse test needs make")
        # The recipes call mkdir -p, which mingw32-make runs through sh (cmd.exe otherwise).
        self.sh_env = _posix_sh_env()
        if self.sh_env is None:
            self.skipTest("POSIX_SH_MISSING: no POSIX sh on PATH or in the Git for Windows install; "
                          "the compile-phase recipes use mkdir -p (docs/SETUP.md PATH order)")
        assert self.make is not None
        self.root = _make_safe_temp_dir("nk-object-reuse-")
        self.addCleanup(shutil.rmtree, self.root)
        (self.root / "Makefile").write_text(self.MAKEFILE, encoding="utf-8", newline="\n")
        (self.root / "shared.h").write_text("#define VALUE 1\n", encoding="utf-8")
        (self.root / "a.c").write_text('#include "shared.h"\nint a(void) { return VALUE; }\n',
                                       encoding="utf-8")
        # b.c reads a header the build generates, which compile-inputs writes first.
        (self.root / "b.c").write_text('#include "gen.h"\nint b(void) { return GENERATED; }\n',
                                       encoding="utf-8")
        self.cache = package_cache.ObjectCache(self.root / "cache")

    def compile(self, build: str, opt: str = "-O0", *, extra: str = "",
                library_cache=None, jobs: int = 2, make_ended=None) -> tuple[int, str]:
        build_dir = (self.root / build).as_posix()
        env = dict(self.sh_env, BUILD_DIR=build_dir, OPT=opt,
                   EXTRA=f"{build_dir}/{extra}" if extra else "")
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            returncode = title_codegen_plan._run_compile_phase(
                self.make,
                env=env,
                jobs=jobs,
                progress_file=None,
                object_cache=self.cache,
                library_cache=library_cache,
                build_dir=env["BUILD_DIR"],
                cwd=self.root,
                make_ended=make_ended,
            )
        return returncode, output.getvalue()

    def test_make_has_ended_before_the_objects_are_stored(self) -> None:
        """#4265: the time to store them is not the time of Make's last step."""
        events: list[str] = []
        store = title_codegen_plan.CompiledObjectReuse.store

        def recorded_store(reuse) -> int:
            events.append("store")
            stored: int = store(reuse)
            return stored

        def make_ended() -> None:
            events.append("linked" if (self.root / "one" / "out.txt").is_file() else "not linked")

        with mock.patch.object(title_codegen_plan.CompiledObjectReuse, "store", recorded_store):
            returncode, log = self.compile("one", make_ended=make_ended)
        self.assertEqual(returncode, 0, log)
        self.assertEqual(events, ["linked", "store"])

    def test_a_fresh_build_folder_reuses_every_unchanged_object(self) -> None:
        returncode, log = self.compile("one")
        self.assertEqual(returncode, 0, log)
        self.assertIn("OBJECT_CACHE: reused 0 of 2 objects", log)
        self.assertIn("OBJECT_CACHE: stored 2 objects", log)

        returncode, log = self.compile("two")
        self.assertEqual(returncode, 0, log)
        self.assertIn("OBJECT_CACHE: reused 2 of 2 objects", log)
        self.assertNotIn("OBJECT_CACHE: compiling", log)
        self.assertEqual((self.root / "two" / "a.o").read_bytes(), (self.root / "one" / "a.o").read_bytes())
        # The reused object keeps its dependency record, so Make still follows its header.
        self.assertIn("shared.h", (self.root / "two" / "a.d").read_text(encoding="utf-8"))

        # A changed header recompiles only the object that includes it.
        (self.root / "shared.h").write_text("#define VALUE 3\n", encoding="utf-8")
        returncode, log = self.compile("three")
        self.assertEqual(returncode, 0, log)
        self.assertIn("OBJECT_CACHE: reused 1 of 2 objects", log)
        self.assertIn("OBJECT_CACHE: compiling a.o", log)

        # Another optimization level is another object.
        returncode, log = self.compile("four", opt="-O2")
        self.assertEqual(returncode, 0, log)
        self.assertIn("OBJECT_CACHE: reused 0 of 2 objects", log)

    def test_a_damaged_cached_object_costs_one_compile(self) -> None:
        """#5702: the build that meets it compiles it again, and the next one reuses it."""
        library = "nk_lib_0123456789abcdef"
        (self.root / f"{library}.c").write_text("int l(void) { return 7; }\n", encoding="utf-8")
        libraries = package_cache.ObjectCache(self.root / "libraries")

        def compile(build: str) -> str:
            returncode, log = self.compile(build, extra=f"{library}.o", library_cache=libraries)
            self.assertEqual(returncode, 0, log)
            for name in ("a.o", "b.o", f"{library}.o"):
                self.assertEqual((self.root / build / name).read_bytes(),
                                 (self.root / "one" / name).read_bytes(), name)
            return log

        self.assertNotIn("damaged", compile("one"))

        def zeros(path: Path) -> None:
            path.write_bytes(bytes(path.stat().st_size))

        def cut(path: Path) -> None:
            path.write_bytes(path.read_bytes()[:-1])

        def empty(path: Path) -> None:
            path.write_bytes(b"")

        for damage in (zeros, cut, empty):
            with self.subTest(damage.__name__):
                damage(self.cache.entries()[0])
                log = compile(damage.__name__)
                self.assertIn("OBJECT_CACHE: reused 2 of 3 objects", log)
                self.assertIn("OBJECT_CACHE: replacing 1 damaged object\n", log)
                self.assertIn("OBJECT_CACHE: stored 1 objects", log)
                log = compile(f"{damage.__name__}-next")
                self.assertIn("OBJECT_CACHE: reused 3 of 3 objects", log)
                self.assertNotIn("damaged", log)

        zeros(self.cache.entries()[0])
        zeros(libraries.entries()[0])
        self.assertIn("OBJECT_CACHE: replacing 2 damaged objects\n", compile("both"))

    def test_a_cache_folder_that_cannot_be_listed_never_fails_a_compiled_build(self) -> None:
        returncode, log = self.compile("one")
        self.assertEqual(returncode, 0, log)
        listed = Path.iterdir

        def refused(path: Path):
            if path == self.cache.root:
                raise PermissionError(13, "Permission denied")
            return listed(path)

        with mock.patch.object(Path, "iterdir", refused):
            returncode, log = self.compile("two", opt="-O2")
        self.assertEqual(returncode, 0, log)
        self.assertIn("OBJECT_CACHE: stored 2 objects, pruned 0", log)
        self.assertTrue((self.root / "two" / "out.txt").is_file())

    def test_keys_are_taken_concurrently_when_make_runs_one_job(self) -> None:
        # A key only preprocesses, so a build that memory limits to one Make job still
        # keys its objects on several CPUs: each key here waits for the other one.
        together = threading.Barrier(2, timeout=20)
        take_key = title_codegen_plan.CompiledObjectReuse._key

        def key_together(reuse, command):
            together.wait()
            return take_key(reuse, command)

        with mock.patch.object(title_codegen_plan.CompiledObjectReuse, "_key", key_together),                 mock.patch("title_codegen_plan.os.process_cpu_count", return_value=4):
            returncode, log = self.compile("one", jobs=1)
        self.assertEqual(returncode, 0, log)
        self.assertIn("OBJECT_CACHE: reused 0 of 2 objects", log)
        self.assertIn("OBJECT_CACHE: stored 2 objects", log)
        returncode, log = self.compile("two", jobs=1)
        self.assertEqual(returncode, 0, log)
        self.assertIn("OBJECT_CACHE: reused 2 of 2 objects", log)

    def test_a_second_build_with_clang_reuses_its_objects(self) -> None:
        if shutil.which("clang") is None:
            self.skipTest("clang is not on PATH")
        (self.root / "Makefile").write_text(
            self.MAKEFILE.replace("\tgcc ", "\tclang "), encoding="utf-8", newline="\n")
        returncode, log = self.compile("one")
        self.assertEqual(returncode, 0, log)
        self.assertIn("OBJECT_CACHE: stored 2 objects", log)
        returncode, log = self.compile("two")
        self.assertEqual(returncode, 0, log)
        self.assertIn("OBJECT_CACHE: reused 2 of 2 objects", log)
        self.assertEqual((self.root / "two" / "a.o").read_bytes(), (self.root / "one" / "a.o").read_bytes())
        self.assertIn("shared.h", (self.root / "two" / "a.d").read_text(encoding="utf-8"))
        (self.root / "shared.h").write_text("#define VALUE 3\n", encoding="utf-8")
        returncode, log = self.compile("three")
        self.assertEqual(returncode, 0, log)
        self.assertIn("OBJECT_CACHE: reused 1 of 2 objects", log)

    @unittest.skipIf(sys.platform == "win32", "SKIP: Windows gives such a folder a plain name")
    def test_other_letters_in_a_folder_keep_progress_and_reuse_in_the_c_locale(self) -> None:
        # A process of its own, because Python takes its locale when it starts. The second name is
        # not UTF-8: Linux lets a folder have any bytes.
        driver = self.root / "driver.py"
        driver.write_text(
            "import os, sys\n"
            "from pathlib import Path\n"
            f"sys.path.insert(0, {str(ROOT / 'tools')!r})\n"
            "import title_codegen_plan as plan\n"
            "from nk_core import package_cache\n"
            "folder = Path.cwd()\n"
            "for build in ('one', 'two'):\n"
            "    name = (folder / build).as_posix()\n"
            "    code = plan._run_compile_phase(\n"
            "        sys.argv[1], env=dict(os.environ, BUILD_DIR=name, OPT='-O0', EXTRA=''), jobs=2,\n"
            "        progress_file=folder / f'{build}.jsonl', build_dir=name, cwd=folder,\n"
            "        object_cache=package_cache.ObjectCache(folder / 'cache'))\n"
            "    assert code == 0, code\n", encoding="utf-8")
        assert self.sh_env is not None
        for name in ("jos\u00e9", os.fsdecode(b"jos\xe9")):
            with self.subTest(name=ascii(name)):
                folder = self.root / name
                folder.mkdir()
                for source in ("Makefile", "a.c", "b.c", "shared.h"):
                    shutil.copyfile(self.root / source, folder / source)
                done = subprocess.run(
                    [sys.executable, str(driver), str(self.make)], cwd=folder, capture_output=True,
                    text=True, errors="replace", check=False, env={**self.sh_env, "LC_ALL": "C"})
                self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
                self.assertIn("OBJECT_CACHE: reused 0 of 2 objects", done.stdout)
                self.assertIn("OBJECT_CACHE: reused 2 of 2 objects", done.stdout)
                rows = (folder / "one.jsonl").read_text(encoding="utf-8").splitlines()
                last = json.loads(rows[-1])
                self.assertEqual((last["completed"], last["total"]), (2, 2))

    def test_system_libraries_use_their_own_cache_and_are_named(self) -> None:
        library = "nk_lib_0123456789abcdef"
        (self.root / f"{library}.c").write_text(
            "/* Generated by tools/codegen.py. Do not edit by hand. */\n"
            "/* system library libfont.prx */\nint l(void) { return 7; }\n",
            encoding="utf-8",
        )
        libraries = package_cache.ObjectCache(self.root / "libraries")

        # Sharing off: the library compiles for this game and no cache keeps it.
        returncode, log = self.compile("off", extra=f"{library}.o")
        self.assertEqual(returncode, 0, log)
        self.assertIn("SHARED_LIBRARY: libfont.prx compiled for this game only (sharing is off)", log)
        self.assertEqual(len(self.cache.entries()), 2)
        self.assertEqual(libraries.entries(), [])

        returncode, log = self.compile("one", extra=f"{library}.o", library_cache=libraries)
        self.assertEqual(returncode, 0, log)
        self.assertIn("SHARED_LIBRARY: compiling libfont.prx", log)
        self.assertEqual(len(libraries.entries()), 1)
        self.assertEqual(len(self.cache.entries()), 2, "the library object stays out of the object cache")

        returncode, log = self.compile("two", extra=f"{library}.o", library_cache=libraries)
        self.assertEqual(returncode, 0, log)
        self.assertIn("OBJECT_CACHE: reused 3 of 3 objects", log)
        self.assertIn("SHARED_LIBRARY: reused libfont.prx", log)

        # Clearing the shared library cache leaves the other objects reusable.
        self.assertEqual(libraries.clear(), 1)
        returncode, log = self.compile("three", extra=f"{library}.o", library_cache=libraries)
        self.assertEqual(returncode, 0, log)
        self.assertIn("OBJECT_CACHE: reused 2 of 3 objects", log)
        self.assertIn(f"OBJECT_CACHE: compiling {library}.o", log)

    def test_a_system_library_in_several_units_is_one_library(self) -> None:
        # #1730: codegen cuts a library over its budget into nk_lib_<fnv>_<n>.c units. Each
        # unit is a library object in the library cache, and the log names the library once.
        library = "nk_lib_0123456789abcdef"
        for n in range(2):
            (self.root / f"{library}_{n}.c").write_text(
                "/* Generated by tools/codegen.py. Do not edit by hand. */\n"
                f"/* system library libfont.prx */\nint l{n}(void) {{ return {n}; }}\n",
                encoding="utf-8",
            )
        libraries = package_cache.ObjectCache(self.root / "libraries")

        def units(build: str) -> str:
            return f"{library}_0.o {(self.root / build).as_posix()}/{library}_1.o"

        returncode, log = self.compile("one", extra=units("one"), library_cache=libraries)
        self.assertEqual(returncode, 0, log)
        self.assertEqual(log.count("SHARED_LIBRARY:"), 1, log)
        self.assertIn("SHARED_LIBRARY: compiling libfont.prx", log)
        self.assertEqual(len(libraries.entries()), 2)
        self.assertEqual(len(self.cache.entries()), 2, "the units stay out of the object cache")

        returncode, log = self.compile("two", extra=units("two"), library_cache=libraries)
        self.assertEqual(returncode, 0, log)
        self.assertEqual(log.count("SHARED_LIBRARY:"), 1, log)
        self.assertIn("SHARED_LIBRARY: reused libfont.prx", log)

        libraries.entries()[0].unlink()
        returncode, log = self.compile("three", extra=units("three"), library_cache=libraries)
        self.assertEqual(returncode, 0, log)
        self.assertIn("SHARED_LIBRARY: compiling libfont.prx (1 of 2 units; the rest reused)", log)

    def test_a_fallback_unit_compiles_at_its_own_level(self) -> None:
        # #1730: <game>_recomp_opt.mk gives a unit holding one oversized body codegen's
        # fallback level, after RECOMP_FLAGS, in the real Makefile's command for that object
        # only; the build report gets one row per unit.
        stem = "nk_lib_0123456789abcdef_0"
        build = self.root / "levels"
        build.mkdir()

        def write(text: str) -> Path:
            path: Path = build / "probe_opt.mk"
            path.write_text(text, encoding="ascii")
            return path
        for name in ("g_recomp_0.c", "g_recomp_1.c", f"{stem}.c", "g_recomp_funcs.h"):
            (build / name).write_text("/* generated */\n", encoding="ascii")
        (build / "g_recomp_opt.mk").write_text(
            "# Generated by tools/codegen.py. Do not edit by hand.\n"
            "# unit g_recomp_1 body f_00001000 bytes 5000000\n"
            "RECOMP_UNIT_OPT_g_recomp_1 := -O0\n"
            f"# unit {stem} body l0123456789abcdef_00000000 bytes 4500000\n"
            f"RECOMP_UNIT_OPT_{stem} := -O0\n",
            encoding="ascii",
        )
        objects = [f"{build.as_posix()}/{name}.o" for name in ("g_recomp_0", "g_recomp_1", stem)]
        make = self.make
        assert make is not None
        # Parsing the Makefile writes beneath BUILD_ROOT and LOG_DIR: keep both in scratch.
        proc = subprocess.run(
            [make, "-n", "--no-print-directory", f"BUILD_ROOT={self.root.as_posix()}",
             f"LOG_DIR={(self.root / 'logs').as_posix()}", f"BUILD_DIR={build.as_posix()}",
             "GAME_NAME=g", "RECOMP_OPT=-O2", *objects],
            cwd=ROOT, capture_output=True, text=True,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        commands = {name: next(line for line in proc.stdout.splitlines()
                               if f"{name}.c -o" in line)
                    for name in ("g_recomp_0", "g_recomp_1", stem)}
        self.assertNotIn(" -O0 ", commands["g_recomp_0"])
        for name in ("g_recomp_1", stem):
            command = commands[name]
            self.assertLess(command.index("-O2"), command.index(" -O0 "), command)
        self.assertEqual(
            title_codegen_plan._read_unit_fallbacks(build / "g_recomp_opt.mk"),
            [{"unit": "g_recomp_1", "body": "f_00001000", "bytes": 5000000, "level": "-O0"},
             {"unit": stem, "body": "l0123456789abcdef_00000000", "bytes": 4500000, "level": "-O0"}],
        )
        self.assertEqual(title_codegen_plan._read_unit_fallbacks(write("# Generated.\n")), [])
        self.assertTrue(title_codegen_plan._is_aot_output("g_recomp_opt.mk", "g"))
        self.assertIn("g_recomp_opt.mk", title_codegen_plan._aot_required_outputs("g"))
        self.assertFalse(title_codegen_plan._is_aot_output("g_recomp_extra.mk", "g"))
        # Make executes the file: anything codegen does not write is refused before it runs.
        for text in (
            None,                                                     # missing
            "# unit g_recomp_1 body f bytes 1\n",                     # a row with no level
            "RECOMP_UNIT_OPT_g_recomp_1 := -O0\n",                    # a level with no row
            "# unit g_recomp_1 body f bytes 1\nRECOMP_UNIT_OPT_g_recomp_1 := -O0\n"
            "RECOMP_UNIT_OPT_g_recomp_1 := -O1\n",                    # two levels
            "# unit g_recomp_1 body f bytes 1\nRECOMP_UNIT_OPT_g_recomp_1 := -O0 $(shell x)\n",
            "# unit g_recomp_1 body f bytes 1\nRECOMP_UNIT_OPT_g_recomp_1 := -O0\nall: ; x\n",
            "#unit g_recomp_1 body f bytes 1\n",
        ):
            with self.subTest(text=text):
                path = build / "missing.mk" if text is None else write(text)
                with self.assertRaises(title_codegen_plan.PackageRouteError):
                    title_codegen_plan._read_unit_fallbacks(path)
        # Codegen writes ASCII; bytes it never writes are refused by name, not decoded.
        path = build / "probe_opt.mk"
        path.write_bytes(b"# unit g_recomp_1 body f bytes 1\xff\n")
        with self.assertRaises(title_codegen_plan.PackageRouteError) as raised:
            title_codegen_plan._read_unit_fallbacks(path)
        self.assertEqual(raised.exception.code, "PACKAGE_INVALID_CODEGEN_REPORT")
        self.assertIn("unreadable", str(raised.exception))


class GeneratedUnitTests(unittest.TestCase):
    """Copy and name checks need neither Make nor a Make-safe temporary path."""

    def test_a_reused_copy_leaves_no_earlier_generated_unit_behind(self) -> None:
        # #1730: a package can build in its output folder; an earlier build's single library
        # unit beside the copy's cut units would define the module's bodies twice.
        root = Path(self.enterContext(tempfile.TemporaryDirectory(prefix="reused copy ")))
        source, destination = root / "source", root / "destination"
        source.mkdir()
        destination.mkdir()
        for name in title_codegen_plan._aot_required_outputs("g") | {
                "g_recomp_0.c", "nk_lib_0123456789abcdef_0.c", "nk_lib_0123456789abcdef_1.c"}:
            (source / name).write_text("new\n", encoding="ascii")
        for name in ("nk_lib_0123456789abcdef.c", "g_recomp_7.c", "g_recomp_0.c",
                     "build-report.json", "notes.txt"):
            (destination / name).write_text("old\n", encoding="ascii")
        title_codegen_plan._copy_reusable_aot(source, destination, "g")
        names = {path.name for path in destination.iterdir()}
        self.assertEqual(names, {path.name for path in source.iterdir()} |
                         {"build-report.json", "notes.txt"})
        self.assertEqual((destination / "g_recomp_0.c").read_text(encoding="ascii"), "new\n")

    def test_library_unit_names_are_generated_code_and_one_pattern(self) -> None:
        import codegen

        self.assertEqual(title_codegen_plan.SHARED_LIBRARY_SOURCE_RE.pattern,
                         codegen.SHARED_LIBRARY_SOURCE_RE.pattern)
        for name in ("nk_lib_0123456789abcdef.c", "nk_lib_0123456789abcdef_0.c",
                     "nk_lib_0123456789abcdef_12.c"):
            self.assertTrue(title_codegen_plan._is_aot_output(name, "game"), name)
        for name in ("nk_lib_0123456789abcde.c", "nk_lib_0123456789abcdef_.c",
                     "nk_lib_0123456789abcdef_x.c", "nk_lib_0123456789abcdef_1.o"):
            self.assertFalse(title_codegen_plan._is_aot_output(name, "game"), name)


class ImportsNoSourceExportsTests(unittest.TestCase):
    def test_a_library_the_game_exports_is_not_an_unsupported_import(self) -> None:
        # A game's modules import its executable's library: thousands of rows across many
        # modules, none a function the runtime serves. A NID nothing exports stays reported,
        # even in a library that exports others, and so does an exported NID imported from
        # another library.
        def row(library: str, nid: int) -> dict:
            return {"module": "menu.bin", "library": library, "nid": f"0x{nid:08x}"}

        with tempfile.TemporaryDirectory() as directory:
            executable = Path(directory) / "selected.elf"
            executable.write_bytes(build_module_elf([("main", 0x4001, [0x51000001], [])]))
            module = Path(directory) / "menu.bin"
            module.write_bytes(build_module_elf(
                [("menu", 0x4001, [0x52000001], [])],
                imports=[("main", [0x51000001, 0x51000002])],
            ))
            rows = [row("main", 0x51000001), row("main", 0x51000002), row("sceAudio", 0x51000001)]
            self.assertEqual(
                title_codegen_plan._imports_no_source_exports(
                    rows, [{"path": executable}, {"path": module}]),
                rows[1:],
            )


if __name__ == "__main__":
    unittest.main()
