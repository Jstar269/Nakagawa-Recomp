#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Behavioral and wiring checks for the private GE fixture format."""

import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from makefile_text import read_makefile  # noqa: E402

from ge_replay_metrics import (  # noqa: E402
    CPU_PHASES, GE_CPU_PHASES, GE_PRIM_PROFILE_PHASES, GE_PROFILE_CHECKS, HIERARCHY_FIELDS,
    WALL_PHASES, parse_cpu_profile, parse_ge_cpu_profile, parse_ge_cpu_validation,
    parse_hierarchy, parse_hook_cpu_profile, parse_primitive_profile, parse_wall_profile,
)

ROOT = Path(__file__).resolve().parent.parent
RT = ROOT / "src" / "rt"
CC = shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestGeCaptureC(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        assert CC is not None
        cls.tmp = Path(tempfile.mkdtemp(prefix="gecapture_"))
        cls.exe = cls.tmp / "ge_capture_selftest.exe"
        result = subprocess.run(
            [CC, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
             f"-I{RT}", "-o", os.fspath(cls.exe),
             os.fspath(ROOT / "tests" / "native" / "ge_capture_selftest.c"),
             os.fspath(RT / "ge_capture.c")],
            capture_output=True, text=True,
        )
        if result.returncode != 0:
            raise AssertionError("GE capture selftest did not compile:\n" + result.stderr)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def test_extended_round_trip(self):
        exe = self.tmp / "extended.exe"
        subprocess.run([CC, "-std=c11", "-DSR_GAME_RAM_MIB=76", f"-I{RT}", "-o", exe,
                        ROOT / "tests/native/ge_capture_selftest.c", RT / "ge_capture.c"], check=True)
        subprocess.run([exe, self.tmp / "extended.ngef"], check=True)

    def test_sparse_round_trip(self):
        fixture = self.tmp / "synthetic.ngef"
        result = subprocess.run(
            [os.fspath(self.exe), os.fspath(fixture)], capture_output=True, text=True,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("ge capture selftest: OK", result.stdout)

    def test_selftest_keeps_its_checks_when_ndebug_is_defined(self):
        # Every production call in the selftest sits inside assert(): a build that defines
        # NDEBUG must still make them and check them, not compile them out.
        exe = self.tmp / "ge_capture_selftest_ndebug.exe"
        build = subprocess.run(
            [CC, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-DNDEBUG",
             f"-I{RT}", "-o", os.fspath(exe),
             os.fspath(ROOT / "tests" / "native" / "ge_capture_selftest.c"),
             os.fspath(RT / "ge_capture.c")],
            capture_output=True, text=True,
        )
        self.assertEqual(build.returncode, 0, build.stderr)
        result = subprocess.run(
            [os.fspath(exe), os.fspath(self.tmp / "ndebug.ngef")], capture_output=True, text=True,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("ge capture selftest: OK", result.stdout)

    def test_gpu_capture_selftest_keeps_its_checks_when_ndebug_is_defined(self):
        # mk/selftests.mk builds gpu_capture_selftest.c with the overridable CFLAGS; its
        # present-mode, plan and scale checks are assert()s that NDEBUG must not remove.
        result = subprocess.run(
            [CC, "-E", "-DNDEBUG", "-DSR_SDL3VK", f"-I{RT}", f"-I{ROOT / 'src' / 'core'}",
             os.fspath(ROOT / "tests" / "native" / "gpu_capture_selftest.c")],
            capture_output=True, text=True,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        main = result.stdout[result.stdout.rindex("int main(void)"):]
        self.assertIn("sdl3vk_pick_present_mode(1, fifo_only, 1) == 2", main)
        self.assertIn('sr_parse_render_scale("2", "4", 4) == 2', main)


class TestGeCaptureWiring(unittest.TestCase):
    def test_runtime_build_contains_capture_but_not_fixture(self):
        makefile = read_makefile(ROOT)
        self.assertIn("src/rt/ge_capture.c", makefile)
        self.assertIn("ge-replay", makefile)
        tracked = subprocess.run(
            ["git", "ls-files", "*.ngef"], cwd=ROOT,
            capture_output=True, text=True, check=True,
        ).stdout.strip()
        self.assertEqual(tracked, "", "private GE fixtures must never be tracked")

    def test_replay_links_production_optimized_ge_object(self):
        makefile = read_makefile(ROOT)
        replay_rule = makefile.split("ge-replay:", 1)[1].split("# selftest", 1)[0]
        # The selftest checks the size of the arena ge_capture_new_arena makes, so a replay may
        # make none of its own.
        replay = (RT / "ge_replay.c").read_text(encoding="utf-8")
        self.assertEqual(len(re.findall(r"uint8_t \*arena = ge_capture_new_arena\(", replay)),
                         len(re.findall(r"\bg_mem = arena \+", replay)))
        self.assertNotRegex(replay, r"arena\s*=\s*\(uint8_t \*\)")
        self.assertIn("$(RT_GE_O)", replay_rule)
        self.assertNotIn("src/rt/ge.c", replay_rule)

    def test_ge_accesses_are_routed_through_first_touch_tracking(self):
        ge = (RT / "ge.c").read_text(encoding="utf-8")
        self.assertIn("g_ge_capture_active ? ge_capture_r32((a))", ge)
        self.assertIn("ge_capture_note_memory(so, src.row_bytes)", ge)
        # The GE's own stores are noted as writes (replayed, so no CPU change), and every
        # other VRAM store commit is a CPU store the begin-time VRAM copy lacks.
        self.assertIn("ge_capture_note_write(dofs, SR_HOST(so), src.row_bytes)", ge)
        self.assertEqual(ge.count("ge_capture_note_write(addr, bytes, "), 2)
        self.assertIn("if (g_ge_capture_active && !s_ge_capture_own_store)\n"
                      "        ge_capture_note_cpu_vram_store(physical_addr, width);", ge)
        transfer = ge.split("ge_capture_note_write(dofs, SR_HOST(so), src.row_bytes)", 1)[1]
        transfer = transfer.split("s_ge_capture_own_store = 0;", 1)[0]
        self.assertIn("s_ge_capture_own_store = 1;", transfer)
        self.assertIn("sr_guest_vram_write_commit_bytes(dofs, dst.row_bytes);", transfer)
        begin = ge.split("static void ge_list_begin(uint32_t list_addr, int resume) {", 1)[1]
        self.assertLess(begin.index("ge_capture_drop_after_cpu_vram_store()"),
                        begin.index("ge_capture_begin("))
        self.assertIn("capture_boundary", ge)
        self.assertIn(
            "ge_capture_begin(s_capture_path, s_ge_frame, list_addr, &ge, s_zbuf)",
            ge,
        )
        self.assertIn("s_ge_frame >= s_capture_frame", ge)
        self.assertIn("s_ge_frame <= s_capture_frame_end", ge)
        self.assertIn("end_value < value", ge)

    def test_ge_rect_can_arm_dynamic_vertex_writer_watches(self):
        ge = (RT / "ge.c").read_text(encoding="utf-8")
        self.assertIn('getenv("SR_GE_ARM_RECT")', ge)
        self.assertIn('sr_add_mem_watch(va0, va0 + stride, "ge_rect_v0")', ge)
        self.assertIn('sr_add_mem_watch(va1, va1 + stride, "ge_rect_v1")', ge)
        self.assertIn("GE_ARM_RECT frame=", ge)
        self.assertIn("GE_RECT_WRITER frame=", ge)
        self.assertIn("sr_find_last_writer", ge)

    def test_async_submit_has_exact_fallback(self):
        gpu = (RT / "gpu_sdl3vk" / "ge_gpu.c").read_text(encoding="utf-8")
        self.assertIn('getenv("SR_GPU_SYNC_SUBMIT")', gpu)
        self.assertIn('getenv("SR_GPU_SUBMIT_BATCH")', gpu)
        self.assertIn("vkWaitForFences(s_dev, count, fences, VK_TRUE", gpu)
        self.assertIn("reason == SR_PERF_GE_SNAPSHOT_COPY", gpu)

    def test_batched_draws_use_distinct_vertex_arena_offsets(self):
        gpu = (RT / "gpu_sdl3vk" / "ge_gpu.c").read_text(encoding="utf-8")
        self.assertIn("VERT_ARENA_VERTS", gpu)
        self.assertIn("s_cmd_slot->vmap + vertex_base", gpu)
        self.assertIn("vertex_base * sizeof(GpuVert)", gpu)
        # With the host twin's own vertices staged after the authentic ones, a draw takes twice
        # its vertex count from the arena, and the arena advances by what was staged.
        self.assertIn("const uint32_t nstaged = s_tvcpu ? 2u * nverts : nverts;", gpu)
        self.assertIn("cmd_batch_begin_tnl(nstaged, ntverts, p1)", gpu)
        self.assertIn("s_cmd_slot->vused += nstaged", gpu)

    def test_mixed_waits_and_transfer_boundaries_are_explicit(self):
        gpu = (RT / "gpu_sdl3vk" / "ge_gpu.c").read_text(encoding="utf-8")
        perf = (RT / "perf.h").read_text(encoding="utf-8")
        self.assertIn("SR_PERF_GE_MIXED_DRAIN", perf)
        self.assertIn("if (!cmd_batch_flush()) return 0;", gpu)
        self.assertIn("Presentation/readback command buffers are submitted outside", gpu)

    def test_replay_reports_exact_boundary_reasons(self):
        gpu = (RT / "gpu_sdl3vk" / "ge_gpu.c").read_text(encoding="utf-8")
        replay = (RT / "ge_replay.c").read_text(encoding="utf-8")
        header = (RT / "gpu_sdl3vk" / "ge_gpu.h").read_text(encoding="utf-8")
        for reason in ("TEXTURE_UPLOAD", "TARGET_UPLOAD", "DEPTH_UPLOAD", "READBACK",
                       "PRESENT", "LIFETIME", "OTHER"):
            self.assertIn(f"GEGPU_BOUNDARY_{reason}", header)
        self.assertIn("replay_note_submit", gpu)
        self.assertIn("replay_note_wait", gpu)
        self.assertIn("GE_REPLAY_BOUNDARY reason=", replay)

    def test_upload_ring_has_fenced_ranges_and_exact_fallback(self):
        gpu = (RT / "gpu_sdl3vk" / "ge_gpu.c").read_text(encoding="utf-8")
        self.assertIn('getenv("SR_GPU_XFER_RING_KB")', gpu)
        self.assertIn("if (value == 0) s_xfer_ring_bytes = 0", gpu)
        self.assertIn("optimalBufferCopyOffsetAlignment", gpu)
        self.assertIn("s_cmd_slot->xfer_used", gpu)
        self.assertIn("out->map = s_cmd_slot->xfer_map + offset", gpu)
        self.assertIn("out->buffer = s_xfer", gpu)
        self.assertIn("upload_ring_fallbacks", gpu)

    def test_cpu_profile_and_texture_shadow_have_exact_fallbacks(self):
        gpu = (RT / "gpu_sdl3vk" / "ge_gpu.c").read_text(encoding="utf-8")
        ge = (RT / "ge.c").read_text(encoding="utf-8")
        replay = (RT / "ge_replay.c").read_text(encoding="utf-8")
        self.assertIn('getenv("SR_GPU_CPU_PROFILE")', gpu)
        self.assertIn('env_enabled("SR_GE_REPLAY_WALL_PROFILE")', replay)
        self.assertIn('getenv("SR_GE_STRIP_CACHE_DISABLE")', ge)
        self.assertIn("strip_prev[0] = strip_prev[1]", ge)
        self.assertIn('getenv("SR_GE_VERTEX_CACHE_DISABLE")', ge)
        self.assertIn("shadow[invalidations=%llu checks=%llu hits=%llu", gpu)
        self.assertIn("stats_emit(1)", gpu)
        self.assertIn('getenv("SR_GPU_TEX_SHADOW_DISABLE")', gpu)
        self.assertIn("TEX_SHADOW_MAX_BYTES", gpu)
        self.assertIn("memcmp(e->shadow + off, src[l], tex_level_bytes(e, l)) == 0", gpu)
        self.assertIn("memcmp(e->shadow_clut, s_ge->clutram", gpu)
        for phase in CPU_PHASES:
            self.assertIn(f'"{phase}"', replay)
        self.assertIn('getenv("SR_GE_PRIM_PROFILE")', ge)
        self.assertIn('getenv("SR_GE_PRIM_PROFILE_STRIDE")', ge)
        self.assertIn('getenv("SR_GE_PRIM_CALIBRATION")', ge)
        self.assertIn("GE_REPLAY_GE_PRIM_PROFILE_TOTAL", replay)
        self.assertIn("GE_REPLAY_GE_PRIM_PROFILE_CONTROL", replay)
        for phase in GE_PRIM_PROFILE_PHASES:
            self.assertIn(f'"{phase}"', replay)

    def test_frontend_profile_is_build_gated_and_exports_sparse_stages(self):
        ge = (RT / "ge.c").read_text(encoding="utf-8")
        makefile = read_makefile(ROOT)
        perf = (RT / "perf.c").read_text(encoding="utf-8")
        self.assertIn("GE_FRONTEND_PROFILE ?= 0", makefile)
        self.assertIn("override GE_CFLAGS += -DSR_GE_FRONTEND_PROFILE", makefile)
        self.assertIn("#ifdef SR_GE_FRONTEND_PROFILE", ge)
        self.assertIn("primitive_profile_draw_setup_begin()", ge)
        self.assertIn("primitive_profile_assembly_eligible", ge)
        # Every accepted-assembly timer end has its eligibility note, or the estimate's
        # eligible count drifts from the samples it scales.
        assembly_ends = ge.count("primitive_profile_end(GE_PRIM_PROFILE_ASSEMBLY")
        self.assertGreater(assembly_ends, 0)
        self.assertEqual(ge.count("primitive_profile_note_assembly();"), assembly_ends)
        self.assertIn("sr_perf_ge_frontend_profile_config(", ge)
        self.assertIn("ge_frontend_%s_estimated_ms", perf)
        self.assertIn("frontend_profile", perf)

    def test_cpu_profile_parser_rejects_merged_or_missing_phases(self):
        lines = [f"GE_REPLAY_CPU phase={phase} calls=2 ns=30 ms=0.000030"
                 for phase in CPU_PHASES]
        lines.append("GE_REPLAY_CPU_COUNTS pipeline_hits=7 pipeline_misses=1")
        phases, counts = parse_cpu_profile("\n".join(lines))
        self.assertEqual(tuple(phases), CPU_PHASES)
        self.assertEqual(counts, {"pipeline_hits": 7, "pipeline_misses": 1})
        with self.assertRaisesRegex(ValueError, "duplicate CPU phase"):
            parse_cpu_profile("\n".join(lines + [lines[0]]))
        with self.assertRaisesRegex(ValueError, "CPU phase mismatch"):
            parse_cpu_profile("\n".join(lines[1:]))
        with self.assertRaisesRegex(ValueError, "CPU phase mismatch"):
            parse_cpu_profile(lines[-1])
        with self.assertRaisesRegex(ValueError, "missing CPU count summary"):
            parse_cpu_profile("\n".join(lines[:-1]))

    def test_wall_profile_parser_rejects_merged_missing_or_misclassified_phases(self):
        lines = [
            f"GE_REPLAY_WALL_PHASE phase={phase} classification={classification} "
            "calls=2 ns=30 ms=0.000030"
            for phase, classification in WALL_PHASES.items()
        ]
        phases = parse_wall_profile("\n".join(lines))
        self.assertEqual(tuple(phases), tuple(WALL_PHASES))
        with self.assertRaisesRegex(ValueError, "duplicate wall phase"):
            parse_wall_profile("\n".join(lines + [lines[0]]))
        with self.assertRaisesRegex(ValueError, "wall phase mismatch"):
            parse_wall_profile("\n".join(lines[1:]))
        bad = lines.copy()
        bad[0] = bad[0].replace("HARNESS-ONLY", "PRODUCTION-RELEVANT")
        with self.assertRaisesRegex(ValueError, "classification mismatch"):
            parse_wall_profile("\n".join(bad))

    def test_ge_cpu_profile_parser_rejects_merged_or_missing_phases(self):
        lines = [f"GE_REPLAY_GE_CPU phase={phase} calls=2 ns=30 ms=0.000030"
                 for phase in GE_CPU_PHASES]
        lines.append("GE_REPLAY_GE_CPU_COUNTS commands=7 primitive_commands=1")
        phases, counts = parse_ge_cpu_profile("\n".join(lines))
        self.assertEqual(tuple(phases), GE_CPU_PHASES)
        self.assertEqual(counts, {"commands": 7, "primitive_commands": 1})
        with self.assertRaisesRegex(ValueError, "duplicate GE CPU phase"):
            parse_ge_cpu_profile("\n".join(lines + [lines[0]]))
        with self.assertRaisesRegex(ValueError, "GE CPU phase mismatch"):
            parse_ge_cpu_profile("\n".join(lines[1:]))

    def test_primitive_profile_parser_rejects_merged_or_missing_phases(self):
        lines = ["GE_REPLAY_GE_PRIM_PROFILE_CONFIG stride=512 timer_pair_ns=12"]
        lines += [
            f"GE_REPLAY_GE_PRIM_PROFILE phase={phase} calls=2 ns=30 ms=0.000030 "
            "eligible=1024 estimated_ns=15360 estimated_ms=0.015360"
            for phase in GE_PRIM_PROFILE_PHASES
        ]
        lines.append(
            "GE_REPLAY_GE_PRIM_PROFILE_COUNTS vertices=1024 "
            "transform_vertices=768 triangle_candidates=512"
        )
        result = parse_primitive_profile("\n".join(lines))
        self.assertEqual(result["config"], {"stride": 512, "timer_pair_ns": 12})
        self.assertEqual(tuple(result["phases"]), GE_PRIM_PROFILE_PHASES)
        self.assertEqual(result["counts"]["vertices"], 1024)
        self.assertIsNone(result["population"])
        self.assertIsNone(result["type_counts"])
        self.assertIsNone(result["calibration"])
        with self.assertRaisesRegex(ValueError, "duplicate primitive profile phase"):
            parse_primitive_profile("\n".join(lines + [lines[1]]))
        with self.assertRaisesRegex(ValueError, "primitive profile phase mismatch"):
            parse_primitive_profile("\n".join(lines[:-2] + [lines[-1]]))
        bad = lines.copy()
        bad[2] = bad[2].replace("calls=2", "calls=2048")
        with self.assertRaisesRegex(ValueError, "samples > eligible"):
            parse_primitive_profile("\n".join(bad))

    def test_primitive_profile_parser_accepts_calibration(self):
        lines = ["GE_REPLAY_GE_PRIM_PROFILE_CONFIG stride=64 timer_pair_ns=12"]
        lines += [
            f"GE_REPLAY_GE_PRIM_PROFILE phase={phase} calls=2 ns=30 ms=0.000030 "
            "eligible=1024 estimated_ns=15360 estimated_ms=0.015360"
            for phase in GE_PRIM_PROFILE_PHASES
        ]
        lines += [
            "GE_REPLAY_GE_PRIM_PROFILE_CALIBRATION enabled=1 adjustment=none",
            "GE_REPLAY_GE_PRIM_PROFILE_CONTROL calls=10 ns=90 ms=0.000090 per_call_ns=9",
            "GE_REPLAY_GE_PRIM_PROFILE_TOTAL calls=5 ns=40 ms=0.000040 eligible=512 "
            "estimated_ns=4096 estimated_ms=0.004096",
            "GE_REPLAY_GE_PRIM_PROFILE_TOTAL_ADJUSTED estimated_ns=4096 estimated_ms=0.004096",
        ]
        lines += [
            f"GE_REPLAY_GE_PRIM_PROFILE_ADJUSTED phase={phase} "
            "estimated_ns=15360 estimated_ms=0.015360"
            for phase in GE_PRIM_PROFILE_PHASES
        ]
        lines += [
            "GE_REPLAY_GE_PRIM_PROFILE_POPULATION commands=28 submitted=90 "
            "vertex_references=72 triangle_vertex_references=48 "
            "non_triangle_vertex_references=24 vertex_uses=60 triangle_vertex_uses=36 "
            "non_triangle_vertex_uses=24 through_vertex_uses=20 "
            "transform_vertex_uses=40 actual_decoded_vertices=60 actual_transformed_vertices=40 "
            "actual_through_vertices=20 strip_cache_commands=2 strip_cache_hits=4 "
            "vertex_cache_hits=3 through_triangle_candidates=20 transform_triangle_candidates=35 "
            "transform_triangles_drawn=5 transform_triangles_clipped=1 "
            "transform_triangles_rejected=2 non_triangle_primitives=35 vertex_rejects=3 "
            "patch_commands=0 patch_control_vertices=0",
            "GE_REPLAY_GE_PRIM_PROFILE_TYPES commands_type0=1 commands_type1=2 "
            "commands_type2=3 commands_type3=4 commands_type4=5 commands_type5=6 "
            "commands_type6=7 commands_type7=0 submitted_type0=10 submitted_type1=10 "
            "submitted_type2=10 submitted_type3=20 submitted_type4=20 submitted_type5=15 "
            "submitted_type6=5 submitted_type7=0",
        ]
        lines.append(
            "GE_REPLAY_GE_PRIM_PROFILE_COUNTS vertices=1024 "
            "transform_vertices=768 triangle_candidates=512"
        )
        result = parse_primitive_profile("\n".join(lines))
        self.assertEqual(result["calibration"]["adjustment"], "none")
        self.assertEqual(result["population"]["vertex_references"], 72)
        self.assertEqual(result["type_counts"]["submitted_type4"], 20)
        self.assertEqual(result["calibration"]["control"]["calls"], 10)
        self.assertEqual(result["calibration"]["sampled_total"]["eligible"], 512)
        self.assertEqual(
            result["calibration"]["sampled_total"]["estimated_ns"],
            result["calibration"]["sampled_total_adjusted"]["estimated_ns"],
        )
        self.assertEqual(
            tuple(result["calibration"]["adjusted_phases"]), GE_PRIM_PROFILE_PHASES
        )

    def test_hook_profile_and_hierarchy_reconcile_strictly(self):
        hook_lines = [f"GE_REPLAY_HOOK_CPU phase={phase} calls=2 ns=30 ms=0.000030"
                      for phase in CPU_PHASES]
        hook_lines.append("GE_REPLAY_HOOK_COUNTS calls=2 submit_ns=3 wait_ns=4")
        phases, counts = parse_hook_cpu_profile("\n".join(hook_lines))
        self.assertEqual(tuple(phases), CPU_PHASES)
        self.assertEqual(counts["calls"], 2)
        with self.assertRaisesRegex(ValueError, "duplicate hook CPU phase"):
            parse_hook_cpu_profile("\n".join(hook_lines + [hook_lines[0]]))

        values = {field: 0 for field in HIERARCHY_FIELDS}
        values.update({
            "list_ns": 100, "command_ns": 10, "primitive_ns": 80,
            "primitive_frontend_ns": 30, "gpu_hook_ns": 50,
            "clut_ns": 5, "flush_ns": 2, "list_residual_ns": 3,
            "hook_renderer_ns": 30, "hook_submit_ns": 10,
            "hook_wait_ns": 5, "hook_residual_ns": 5,
        })
        line = "GE_REPLAY_HIERARCHY " + " ".join(
            f"{field}={values[field]}" for field in sorted(HIERARCHY_FIELDS)
        )
        self.assertEqual(parse_hierarchy(line), values)
        bad = line.replace("list_ns=100", "list_ns=101")
        with self.assertRaisesRegex(ValueError, "does not reconcile"):
            parse_hierarchy(bad)

    def test_ge_cpu_validation_verdict_gates_the_profile_parsers(self):
        profile = [f"GE_REPLAY_GE_CPU phase={phase} calls=2 ns=30 ms=0.000030"
                   for phase in GE_CPU_PHASES]
        profile.append("GE_REPLAY_GE_CPU_COUNTS commands=7 primitive_commands=1")
        self.assertIsNone(parse_ge_cpu_validation("\n".join(profile)))
        passed = ["GE_REPLAY_GE_CPU_VALIDATION status=PASS failed=none"] + profile
        self.assertEqual(parse_ge_cpu_validation("\n".join(passed)),
                         {"status": "PASS", "failed": []})
        self.assertEqual(tuple(parse_ge_cpu_profile("\n".join(passed))[0]), GE_CPU_PHASES)
        failed = ["GE_REPLAY_GE_CPU_VALIDATION status=FAIL "
                  "failed=phase_nesting,triangle_decisions"] + profile
        self.assertEqual(parse_ge_cpu_validation("\n".join(failed))["failed"],
                         ["phase_nesting", "triangle_decisions"])
        for parser in (parse_ge_cpu_profile, parse_primitive_profile, parse_hierarchy):
            with self.assertRaisesRegex(ValueError,
                                        "inconsistent GE CPU profile: phase_nesting,triangle_decisions"):
                parser("\n".join(failed))
        for bad in ("status=PASS failed=phase_nesting", "status=FAIL failed=none",
                    "status=FAIL failed=no_such_check", "status=FAIL failed=use_split,use_split",
                    "status=MAYBE failed=none", "status=PASS"):
            with self.assertRaisesRegex(ValueError, "GE CPU profile validation"):
                parse_ge_cpu_validation("GE_REPLAY_GE_CPU_VALIDATION " + bad)
        with self.assertRaisesRegex(ValueError, "duplicate GE CPU profile validation"):
            parse_ge_cpu_validation("\n".join([passed[0], passed[0]]))

    def test_validation_check_names_match_the_runtime(self):
        ge = (RT / "ge.c").read_text(encoding="utf-8")
        table = ge.split("s_ge_profile_check_names[] = {", 1)[1].split("};", 1)[0]
        self.assertEqual(tuple(re.findall(r'"([a-z_]+)"', table)), GE_PROFILE_CHECKS)
        shared = (RT / "ge_shared.h").read_text(encoding="utf-8")
        enum = shared.split("typedef enum GeProfileCheck {", 1)[1].split("} GeProfileCheck;", 1)[0]
        names = re.findall(r"GE_PROFILE_CHECK_([A-Z_]+)", enum)
        self.assertEqual(names[-1], "COUNT")
        self.assertEqual(tuple(name.lower() for name in names[:-1]), GE_PROFILE_CHECKS)

    def test_profile_validate_selftest_runs_the_production_object(self):
        makefile = read_makefile(ROOT)
        rule = makefile.split("\nge-cpu-profile-validate-selftest:", 1)[1].split("\n\n", 1)[0]
        self.assertIn("$(RT_GE_O)", rule)
        self.assertNotIn("src/rt/ge.c", rule)
        self.assertIn("$(GE_CPU_PROFILE_VALIDATE_SELFTEST) --strip-cache-disabled", rule)
        # The third run: every scene with the per-draw vertex cache off, chosen by argument so
        # a value the caller exported cannot turn the first two runs into the cache-off leg.
        self.assertIn("\n\t$(GE_CPU_PROFILE_VALIDATE_SELFTEST) --vertex-cache-disabled\n", rule + "\n")
        self.assertNotIn("SR_GE_VERTEX_CACHE_DISABLE=", rule)
        self.assertIn("native-core-tests: ge-cpu-profile-validate-selftest ge-vertex-cache-mutants",
                      makefile)
        mutants = makefile.split("\nge-vertex-cache-mutants:", 1)[1].split("\n\n", 1)[0]
        self.assertIn("for m in 1 2 3 4 5; do", mutants)
        self.assertIn("-DSR_GE_VERTEX_CACHE_MUTANT=$$m", mutants)
        self.assertIn("vertex_cache_overwrite\\[wide-vram-target\\]: cache on and off differ", mutants)
        replay = (RT / "ge_replay.c").read_text(encoding="utf-8")
        self.assertIn("ge_cpu_profile_validate(&ge_cpu_stats", replay)
        self.assertIn("return ge_cpu_failed ? 4 : 0;", replay)


class TestGeFirstBadDrawWiring(unittest.TestCase):
    """#2141: the first-bad-draw comparison runs in hosted CI with executed mutants.

    These are checks of the source text (the recipe and the hooks are wired). The behaviour is
    tested by `make ge-first-bad-draw-selftest`, which runs the tool and its mutants."""

    def setUp(self):
        self.makefile = read_makefile(ROOT)
        self.rule = self.makefile.split("ge-first-bad-draw-selftest: ge-replay", 1)[1].split(
            "# selftest", 1)[0]

    def test_selftest_runs_after_the_coherence_selftest(self):
        coherence = self.makefile.split("gpu-coherence-selftest: $(GPU_COHERENCE_BIN)", 1)[1]
        coherence = coherence.split("# gpu-coherence-selftest-snapbar-mutants", 1)[0]
        # Inside gpu-coherence-selftest a skip is a SKIP line, as for its other skipped cases.
        self.assertIn("$(MAKE) --no-print-directory ge-first-bad-draw-selftest GE_FBD_SKIP_STATUS=0",
                      coherence)

    def test_each_mutant_is_built_and_must_name_its_draw(self):
        self.assertIn("for m in 1 2; do", self.rule)
        self.assertIn("-DSR_GE_FBD_MUTANT=$$m", self.rule)
        self.assertIn("for mode in linear bisect; do", self.rule)
        self.assertIn('"result=FIRST_BAD_DRAW index=3 "', self.rule)
        self.assertIn('"result=NO_DIFFERENCE draws=6 "', self.rule)
        # A skip is reported as a skip (exit 77 run alone), never as a pass.
        self.assertIn("GE_FBD_SKIP_STATUS ?= 77", self.makefile)
        self.assertNotIn("exit 77; fi", self.rule)
        # Seven runs can skip: the clean synthetic, the mutants, the overlap, the wide, narrow
        # and stalled captures and the refused cells.
        self.assertEqual(self.rule.count("exit $(GE_FBD_SKIP_STATUS); fi"), 7)
        self.assertIn('echo "SKIP ge-first-bad-draw-selftest wide (no Vulkan device)"; '
                      "exit $(GE_FBD_SKIP_STATUS); fi", self.rule)
        self.assertIn("--fbd-self-check", self.rule)

    def test_wide_capture_is_compared_and_past_512_columns_is_refused(self):
        # #2193: ge.c draws up to a 512 stride, so the 512-wide capture must compare clean and
        # mutant 1's draw right of x 480 must be named; a scissor past 512 columns stays refused.
        self.assertIn("for v in wide narrow past empty many deep; do", self.rule)
        wide = self.rule.split("@log=$(GE_FBD_DIR)/wide.log;", 1)[1].split("@for cell in", 1)[0]
        self.assertIn("$(GE_FBD_DIR)/wide.ngef --first-bad-draw", wide)
        self.assertIn('"result=NO_DIFFERENCE draws=4 "', wide)
        self.assertIn("for m in 1; do", wide)
        self.assertIn("ge_replay_fbd_mutant$$m.exe $(GE_FBD_DIR)/wide.ngef", wide)
        self.assertIn('"result=FIRST_BAD_DRAW index=3 "', wide)
        self.assertIn('"past 5 reason=raster-bound"', self.rule)
        self.assertNotIn('"wide 5 reason=raster-bound"', self.rule)

    def test_narrow_capture_is_compared_up_to_its_stride(self):
        # #2193: both renderers stop at the stride, so a 480 scissor on a 256 stride is compared
        # (not refused as raster-bound) and must be clean: no column past the stride is drawn.
        narrow = self.rule.split("@log=$(GE_FBD_DIR)/narrow.log;", 1)[1].split("@for cell in", 1)[0]
        self.assertIn("$(GE_FBD_DIR)/narrow.ngef --first-bad-draw", narrow)
        self.assertIn('"result=NO_DIFFERENCE draws=4 "', narrow)
        self.assertIn('echo "SKIP ge-first-bad-draw-selftest narrow (no Vulkan device)"; '
                      "exit $(GE_FBD_SKIP_STATUS); fi", narrow)
        self.assertNotIn('"narrow 5 reason=raster-bound"', self.rule)

    def test_usage_and_debugging_guide_list_every_synthetic_capture(self):
        # The usage and docs/DEBUGGING.md name exactly the captures --write-synthetic writes
        # (`narrow` was written but listed in neither).
        replay = (RT / "ge_replay.c").read_text(encoding="utf-8")
        accepted = re.findall(r'if \(strcmp\(variant, "([a-z]+)"\) == 0\)', replay)
        self.assertEqual(len(accepted), len(set(accepted)))
        self.assertIn("narrow", accepted)
        usage = re.findall(r"--write-synthetic <fixture\.ngef> \[([a-z|]+)\]", replay)
        guide = (ROOT / "docs" / "DEBUGGING.md").read_text(encoding="utf-8")
        listed = re.findall(r"ge_replay --write-synthetic <path> \[([a-z|]+)\]", guide)
        self.assertEqual(len(usage), 1)
        self.assertEqual(len(listed), 1)
        self.assertEqual(sorted(usage[0].split("|")), sorted(accepted))
        self.assertEqual(sorted(listed[0].split("|")), sorted(accepted))

    def test_known_overlap_difference_is_pinned(self):
        # #2109: on the snapshot path the generated overlap capture must be found at draw 1, the
        # overlap only; on the interlock path it must be NO_DIFFERENCE, and each leg must have
        # run on the path it asked for.
        self.assertIn("--write-synthetic $(GE_FBD_DIR)/overlap.ngef overlap", self.rule)
        self.assertIn("for path in snapshot interlock; do", self.rule)
        self.assertIn("--dst-read $$path", self.rule)
        self.assertIn('"sdl3vk: destination reads: $$path"', self.rule)
        self.assertIn('"result=FIRST_BAD_DRAW index=1 draws=2 "', self.rule)
        self.assertIn('"bbox=140,100,239,199"', self.rule)
        self.assertIn('"result=NO_DIFFERENCE draws=2 "', self.rule)

    def test_stalled_capture_is_replayed_run_by_run(self):
        # #3476: the capture records each GE run with its stall address and where it stopped,
        # and the replay stops there. The behaviour is the recipe's stall leg, which needs no
        # Vulkan device: it runs before the first leg that can skip.
        ge = (RT / "ge.c").read_text(encoding="utf-8")
        begin = ge.split("static void ge_list_begin(uint32_t list_addr, int resume) {", 1)[1]
        begin = begin.split("\n}\n", 1)[0]
        self.assertIn("resume ? ge_capture_add_resume(list_addr) : ge_capture_add_list(list_addr)",
                      begin)
        self.assertIn("if (ge_capture_active()) ge_capture_note_stall(g_ge_stall_addr);", begin)
        self.assertIn("uint32_t next_addr = ge_run_list_inner(addr, resume);\n"
                      "    if (g_ge_capture_active) ge_capture_note_run_end(next_addr, "
                      "g_ge_list_commands);", ge)
        replay = (RT / "ge_replay.c").read_text(encoding="utf-8")
        self.assertIn("g_ge_stall_addr = run->end_addr ? run->end_addr : run->stall_addr;", replay)
        # Both replay loops go through the one stop and the one check; neither runs a list
        # with no stall address of its own.
        self.assertEqual(replay.count("replay_run(fixture, list)"), 1)
        self.assertEqual(replay.count("replay_run(&fixture, list)"), 1)
        self.assertEqual(replay.count("replay_run_matches("), 3)
        self.assertNotIn("ge_run_list(fixture.list_addrs[list], 0)", replay)
        self.assertNotIn("ge_run_list(fixture->list_addrs[list], 0)", replay)
        # The synthetic capture is made by the runtime's capture, not assembled by the tool.
        stalled = replay.split("static int fbd_capture_stalled(", 1)[1].split("\n}\n", 1)[0]
        self.assertNotIn("ge_capture_begin(", stalled)
        self.assertIn('replay_setenv("SR_GE_CAPTURE_FRAME", "1")', replay)
        self.assertIn("ge_set_frame(2);", stalled)

        leg = self.rule.split("--write-synthetic $(GE_FBD_DIR)/stall.ngef stall", 1)[1]
        leg = leg.split("--write-synthetic $(GE_FBD_DIR)/synthetic.ngef", 1)[0]
        self.assertNotIn("GE_FBD_SKIP_STATUS", leg)
        self.assertIn("for n in 1 2 3; do", leg)
        self.assertIn("--runs --repeat $$repeat", leg)
        self.assertIn("test \"$$(grep -c '^GE_REPLAY_RUN ' $$log)\" -ne 2", leg)
        self.assertIn('"GE_REPLAY_RUN list=0 addr=0x08800000 resume=0 stall=0x08800038 '
                      'end=0x08800038 commands=14"', leg)
        self.assertIn('"GE_REPLAY_RUN list=1 addr=0x08800038 resume=1 stall=0x08800040 '
                      'end=0x08800040 commands=2"', leg)
        self.assertIn('"GE_REPLAY_STALLED list=1 start=0x08800038 addr=0x08800040 '
                      'stall=0x08800040 reason=stall-address-not-moved"', leg)
        self.assertIn('grep -Eq "unhandled command|out-of-range|did not terminate" $$log', leg)
        self.assertIn("$(GE_FBD_DIR)/stall.ngef.live.ppm $(GE_FBD_DIR)/stall-$$n.ppm", leg)
        compared = self.rule.split("@log=$(GE_FBD_DIR)/stall-fbd.log;", 1)[1].split(
            "@for cell in", 1)[0]
        self.assertIn("$(GE_FBD_DIR)/stall.ngef --first-bad-draw", compared)
        self.assertIn('"result=NO_DIFFERENCE draws=4 "', compared)

    def test_each_part_of_a_run_record_is_pinned(self):
        # #3563: four edited copies of the stall and synthetic captures, each pinning one part
        # of the run records that the stall leg alone leaves free. Like the stall leg they need
        # no Vulkan device, so they run before the first leg that can skip.
        legs = self.rule.split('echo "ge-first-bad-draw-selftest: the version 2 capture replays to END"',
                               1)[1]
        legs = legs.split("@for mode in linear bisect; do", 1)[0]
        self.assertNotIn("GE_FBD_SKIP_STATUS", legs)
        # A run the scheduler stopped short of a later stall address stops where it stopped
        # (end_addr, not stall_addr) and is named for it.
        self.assertIn("$(GE_FBD_DIR)/stall.ngef $(GE_FBD_DIR)/stall-end.ngef", legs)
        self.assertIn('"GE_REPLAY_RUN list=1 addr=0x08800038 resume=1 stall=0x08800048 '
                      'end=0x08800040 commands=2"', legs)
        self.assertIn('"GE_REPLAY_STALLED list=1 start=0x08800038 addr=0x08800040 '
                      'stall=0x08800048 reason=run-stopped-at-capture-end"', legs)
        self.assertIn("$(GE_FBD_DIR)/stall.ngef.live.ppm $(GE_FBD_DIR)/stall-end.ppm", legs)
        # A run recorded as reaching its END stays off the stalled list.
        self.assertIn("$(GE_FBD_DIR)/synthetic.ngef $(GE_FBD_DIR)/synthetic-ended.ngef $$commands", legs)
        self.assertIn("grep -q '^GE_REPLAY_STALLED' $$log", legs)
        # A run with nothing recorded must reach END: stopping short exits 3 by name.
        self.assertIn("$(GE_FBD_DIR)/stall.ngef $(GE_FBD_DIR)/stall-unrecorded.ngef", legs)
        self.assertIn('test $$result -ne 3 || ! grep -Fq "ge_replay: list 1 did not terminate" $$log',
                      legs)
        # A resumed run carries the earlier run's call stack (GE_CAPTURE_RUN_RESUME reaches
        # ge_run_list as resume).
        self.assertIn("0x0A800100", legs)
        self.assertIn('"GE_REPLAY_RUN list=1 addr=0x08800104 resume=1 stall=0x08800038 '
                      'end=0x08800038 commands=3"', legs)
        self.assertIn("$(GE_FBD_DIR)/stall.ngef.live.ppm $(GE_FBD_DIR)/stall-call.ppm", legs)

    def test_replay_stops_before_a_draw_and_restores_no_observer(self):
        ge = (RT / "ge.c").read_text(encoding="utf-8")
        self.assertIn("if (s_draw_observer && ge_draw_observed(op, addr, list_addr)) return addr;", ge)
        replay = (RT / "ge_replay.c").read_text(encoding="utf-8")
        self.assertIn("ge_set_draw_observer(fbd_observer, run);", replay)
        self.assertIn("ge_set_draw_observer(NULL, NULL);", replay)
        # The mutants exist only in the test build.
        self.assertIn("#ifdef SR_GE_FBD_MUTANT", replay)


if __name__ == "__main__":
    unittest.main()
