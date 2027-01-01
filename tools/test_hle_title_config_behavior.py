# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Production-path regressions for the title-qualified HLE bindings.

The positive case generates a temporary validated synthetic manifest and runs
the real ``hle.c`` handlers through the existing executable HLE selftest. The
test does not copy handler logic or mock guest memory. The display bring-up,
runtime-sync and frame-latch assists are retired (#363): no profile arms them,
and a manifest that still names one fails with a named migration error.
"""

from __future__ import annotations

import json
import os
import re
from pathlib import Path
import shutil
import subprocess
import sys
import unittest
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import scratch_dir
import title_runtime_config
import title_manifest
import hle_sources  # noqa: E402
from makefile_text import read_makefile  # noqa: E402

FIXTURE = ROOT / "assets" / "titles" / "synthetic.json"

#: The limit of one build of the production HLE. It only ends a build that hangs: one took over 180 s on a busy
#: computer, which looked like a fault in the change being tested (#6374).
BUILD_SECONDS = 900

#: Shapes the retired assists used to take; a manifest carrying any of them must fail.
RETIRED_ASSIST_VALUES = {
    "display_bringup": {
        "malloc_entry": 0x08901000,
        "vblank_device_init_entry": 0x08901010,
        "render_context_init_entry": 0x08901020,
        "render_context_magic_addr": 0x08902000,
        "render_table_ready_flag_addr": 0x08902004,
        "render_context_word_addr": 0x08902008,
    },
    "runtime_sync": {
        "config_base": 0x08903000,
        "sema_name_ptr": 0x08903020,
        "wrappers": [{"mode": 1, "enter": 0x08904010, "leave": 0x08904014}],
    },
    "frame_ready_latch_addr": 0x08905004,
}


def synthetic_manifest() -> dict:
    manifest = json.loads(FIXTURE.read_text(encoding="utf-8"))
    manifest["runtime_bindings"].update({"expected_data_file_count": 12345})
    returned: dict[str, Any] = manifest
    return returned


def libfont_selftest_manifest(tmp_path: Path) -> Path:
    """A validated synthetic manifest whose only guest module is a libfont PRX and
    which configures no ready-flag binding, so every host readiness write the
    runtime could make would be visible in the run output."""
    (tmp_path / "modules").mkdir(exist_ok=True)
    manifest = json.loads(FIXTURE.read_text(encoding="utf-8"))
    manifest["modules"].insert(0, {
        "name": "libfont.prx",
        "load_address": 0x09F00000,
        "required": True,
        "role": "guest-prx",
        "guest_path": "disc0:/PSP_GAME/SYSDIR/libfont.prx",
        "load_address_evidence": "provisional",
    })
    assert "libfont_ready_flag_addr" not in manifest["runtime_bindings"]
    path = tmp_path / "synthetic-libfont.json"
    path.write_text(json.dumps(manifest), encoding="utf-8")
    return path


def selftest_make() -> str:
    """The make that builds the production-HLE selftest on this host, or a named skip.

    Windows builds it with MSYS2's mingw32-make. Linux and WSL build the same
    ``hle-title-selftest-one`` target with make (CI's Linux native job does), when
    pkg-config finds the SDL3 and Vulkan development files it links. Hosted CI runs
    this module in the core part of the Linux ``native_tools`` job and accepts only a
    bare ``OK``; the ``python_tools`` shards skip it.
    """
    make = shutil.which("mingw32-make")
    if make:
        return make
    if os.name != "nt":
        make = shutil.which("make")
        pkg_config = shutil.which("pkg-config")
        if make and pkg_config and subprocess.run(
            [pkg_config, "--exists", "sdl3", "vulkan"], capture_output=True, timeout=60
        ).returncode == 0:
            return make
    raise unittest.SkipTest(
        "WINDOWS_ONLY: no mingw32-make, and no make with pkg-config sdl3 and vulkan"
    )


def with_toolchain_path(make: str, env: dict[str, str]) -> dict[str, str]:
    """``env`` with MSYS2's toolchain directory (the one holding ``make``) first on PATH,
    so the build's gcc and the selftest's DLLs come from the same installation, wherever
    MSYS2 lives. Other makes leave PATH as it is."""
    if Path(make).stem.lower() != "mingw32-make":
        return env
    return {**env, "PATH": str(Path(make).parent) + os.pathsep + env.get("PATH", "")}


def hle_file_containing(needle: str) -> tuple[str, str]:
    """The one runtime HLE source that contains ``needle``, exactly once, as (path, text)."""
    hits = [(relative, text) for relative, text in hle_sources.sources() if needle in text]
    assert len(hits) == 1, f"{needle!r} is in {len(hits)} runtime HLE sources"
    assert hits[0][1].count(needle) == 1, f"{needle!r} appears more than once in {hits[0][0]}"
    return hits[0]


def run_libfont_selftest(make: str, tmp_path: Path, manifest_path: Path,
                         hle_source: tuple[str, str] | None = None,
                         build_root: Path | None = None,
                         mode: str = "libfont-startup") -> subprocess.CompletedProcess:
    """Build and run the production HLE selftest against a fixed-address
    manifest. ``hle_source`` is (path, text): the text replaces that runtime HLE
    source through a private Makefile, so a mutation is executed in a temporary
    directory rather than described. ``build_root`` (unmutated runs only) is a
    build root shared with other cases that link the same configuration; the
    case's own files (manifest, module directory) stay in ``tmp_path``."""
    tag = "mutant" if hle_source is not None else mode.split("-")[0]
    assert build_root is None or hle_source is None, "a mutant links in its own case's tree"
    root = tmp_path if build_root is None else build_root
    out_dir = root / tag
    out_dir.mkdir(parents=True, exist_ok=True)
    if hle_source is None:
        command_makefile = None
        makefile_arg = []
    else:
        command_makefile = tmp_path / f"Makefile.{tag}"
        makefile_text = read_makefile(ROOT)
        relative, text = hle_source
        assert relative in hle_sources.makefile_hle_srcs(makefile_text), relative
        # The whole assignment, continuation lines included: the mutant replaces one entry in it.
        hle_srcs = re.search(r"(?m)^HLE_SRCS\s*:=(?:[^\n]*\\\n)*[^\n]*$", makefile_text)
        assert hle_srcs is not None
        mutant_source = tmp_path / f"{tag}_{Path(relative).name}"
        mutant_source.write_text(text, encoding="utf-8")
        command_makefile.write_text(
            makefile_text.replace(hle_srcs.group(0), hle_srcs.group(0).replace(relative, mutant_source.as_posix())),
            encoding="utf-8",
        )
        makefile_arg = ["-f", command_makefile.as_posix()]
    header = out_dir / "sr_title_config.h"
    exe = out_dir / f"hle_title_production_selftest_{tag}.exe"
    command = [
        make,
        *makefile_arg,
        "--no-print-directory",
        "hle-title-selftest-one",
        f"HLE_TITLE_CONFIG=synthetic-{tag}",
        f"HLE_TITLE_MANIFEST={manifest_path.as_posix()}",
        f"BUILD_ROOT={root.as_posix()}",
        f"BUILD_DIR={out_dir.as_posix()}",
        f"HLE_TITLE_SELFTEST_DIR={out_dir.as_posix()}",
        f"HLE_TITLE_SELFTEST_HEADER={header.as_posix()}",
        f"HLE_TITLE_SELFTEST_EXE={exe.as_posix()}",
    ]
    env = os.environ.copy()
    env = with_toolchain_path(make, env)
    env["SR_MODULE_DIR"] = str(tmp_path / "modules")
    env["SR_TEST_GUEST_MODULE_LOAD"] = mode
    return subprocess.run(command, cwd=ROOT, capture_output=True, text=True,
                          env=env, timeout=BUILD_SECONDS)


class HleTitleConfigBehaviorTests(unittest.TestCase):
    shared_scratch: scratch_dir.TemporaryDirectory | None = None

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.shared_scratch is not None:
            cls.shared_scratch.cleanup()
            cls.shared_scratch = None

    @classmethod
    def shared_build_root(cls) -> Path:
        """One build root for the cases that link an identical configuration.

        Cases whose manifests have the same content link the same executable from the
        same sources, defines and generated header; in one build root (and one build
        directory per configuration) the second case's make finds it current and only
        runs it (mk/selftests.mk), where a root per case linked the harness again. A
        case that mutates a source or uses a manifest of its own keeps its own tree.
        """
        if cls.shared_scratch is None:
            cls.shared_scratch = scratch_dir.TemporaryDirectory(prefix="nakagawa_hle_shared_")
        return Path(cls.shared_scratch.name)

    def assert_hst_selftest_compiler_log(self, stdout: str, exe: Path, cached: bool) -> None:
        links = [line for line in stdout.splitlines() if f" -o {exe.as_posix()} @" in line]
        self.assertEqual(len(links), 0 if cached else 1, f"unexpected link count for shared HST fixture: {links}")
        if cached:
            compiles = [line for line in stdout.splitlines() if " -c " in line and f" -o {exe.parent.as_posix()}/" in line]
            self.assertEqual(compiles, [], "the second HST case should also reuse its objects")

    def test_legacy_libfont_ready_binding_has_a_named_migration_error(self):
        manifest = synthetic_manifest()
        manifest["runtime_bindings"]["libfont_ready_flag_addr"] = 0x08905000
        with self.assertRaisesRegex(
            ValueError,
            "LIBFONT_READY_FLAG_RETIRED: host readiness injection is not supported yet",
        ):
            title_manifest.validate_manifest(manifest)

    def test_retired_hle_assist_bindings_have_a_named_migration_error(self):
        for field, value in RETIRED_ASSIST_VALUES.items():
            with self.subTest(field=field):
                manifest = synthetic_manifest()
                manifest["runtime_bindings"][field] = value
                with self.assertRaisesRegex(ValueError, "HLE_TITLE_ASSIST_RETIRED"):
                    title_manifest.validate_manifest(manifest)
                required = synthetic_manifest()
                required["required_runtime_bindings"] = [field]
                with self.assertRaisesRegex(ValueError, "HLE_TITLE_ASSIST_RETIRED"):
                    title_manifest.validate_manifest(required)

    def test_libfont_registry_import_is_a_named_issue_299_boundary(self):
        compatibility = (ROOT / "docs" / "COMPATIBILITY.md").read_text(encoding="utf-8")
        heading = "### Issue #299: libfont registry import boundary"
        self.assertTrue(heading in compatibility, "missing the #299 registry-boundary section")
        issue_299 = compatibility.split(heading, 1)[1]
        self.assertIn("sceRegOpenRegistry", issue_299)
        self.assertIn("NID `0x92e41280`, library `sceReg`", issue_299)
        self.assertIn("read/write virtual system registry", issue_299)
        self.assertIn("Unknown keys still fail closed", issue_299)
        self.assertIn("measured on a PSP-3000 running 6.6.1", issue_299)
        self.assertIn("not hardware measured", issue_299)

    def test_stopped_module_restart_refusal_names_its_recording(self):
        """A stopped module is not restartable: the refusal cites the recording that settled it."""
        start = hle_sources.text().split("static uint32_t h_StartModule(CpuState *s) {", 1)[1]
        stopped = start.split("case MODULE_STATE_STOPPED:", 1)[1].split("case MODULE_STATE_STARTED:", 1)[0]
        self.assertIn('startresult.expected "Start after stop"', stopped)
        self.assertIn("SCE_KERNEL_ERROR_ERROR", stopped)
        self.assertNotIn("Inference, not hardware-measured:", stopped)

    def test_generic_header_has_no_migrated_bindings(self):
        config = title_runtime_config.bindings_from_manifest(None)
        self.assertEqual(config["source_id"], "none")
        self.assertEqual(config["codegen_profile"], "none")
        header = title_runtime_config.render_header(config).lower()
        self.assertIn("#define sr_title_config_diagnostics_profile 0", header)
        for address in ("002d132c", "00331b80", "00333138", "002bdf38", "000823f0"):
            self.assertNotIn(address, header)

    def test_configured_header_is_typed_and_disjoint(self):
        config = title_runtime_config.bindings_from_manifest(synthetic_manifest())
        self.assertEqual(config["codegen_profile"], "none")
        header = title_runtime_config.render_header(config).lower()
        self.assertIn("#define sr_title_config_diagnostics_profile 0", header)
        self.assertIn("#define sr_title_config_expected_data_file_count 12345u", header)
        for retired in ("libfont_ready_flag_addr", "frame_ready_latch", "display_bringup",
                        "runtime_sync"):
            self.assertNotIn(retired, header)
        for address in (0x00000BCC, 0x0029A8BC, 0x0001DC00, 0x00331B80):
            self.assertNotIn(f"{address:08x}", header)

    def test_hst_profile_is_the_only_profile_that_emits_the_diagnostic_gate(self):
        manifest = synthetic_manifest()
        manifest["codegen_profile"] = "hst"
        config = title_runtime_config.bindings_from_manifest(manifest)
        self.assertEqual(config["codegen_profile"], "hst")
        header = title_runtime_config.render_header(config).lower()
        self.assertIn("#define sr_title_config_diagnostics_profile 1", header)
        self.assertNotEqual(
            title_runtime_config.config_digest(config),
            title_runtime_config.config_digest(
                title_runtime_config.bindings_from_manifest(synthetic_manifest())
            ),
            "the profile bit must participate in the configuration identity",
        )

    def test_configured_bindings_reach_production_hle(self):
        make = selftest_make()
        with scratch_dir.TemporaryDirectory(prefix="nakagawa_hle_") as tmp:
            tmp_path = Path(tmp)
            manifest = tmp_path / "synthetic-positive.json"
            positive_manifest = synthetic_manifest()
            positive_manifest["codegen_profile"] = "hst"
            manifest.write_text(json.dumps(positive_manifest), encoding="utf-8")
            # test_hst_profile_requires_explicit_diagnostics_opt_in links the same manifest content.
            build_root = self.shared_build_root()
            build_dir = build_root / "hst-synthetic"
            build_dir.mkdir(exist_ok=True)
            header = build_dir / "sr_title_config.h"
            exe = build_dir / "hle_title_production_selftest_hst-synthetic.exe"
            cached = exe.is_file()
            command = [
                make,
                "--no-print-directory",
                "hle-title-selftest-one",
                "HLE_TITLE_CONFIG=hst-synthetic",
                f"HLE_TITLE_MANIFEST={manifest.as_posix()}",
                f"BUILD_ROOT={build_root.as_posix()}",
                f"BUILD_DIR={build_dir.as_posix()}",
                f"HLE_TITLE_SELFTEST_DIR={build_dir.as_posix()}",
                f"HLE_TITLE_SELFTEST_HEADER={header.as_posix()}",
                f"HLE_TITLE_SELFTEST_EXE={exe.as_posix()}",
            ]
            env = {
                **os.environ,
                "SR_HLE_DIAGNOSTICS": "1",
                "SR_EXPECT_HLE_DIAGNOSTICS": "1",
                "SR_REAL_MODULE_START": "0",
                # synthetic_manifest() configures expected_data_file_count=12345.
                "SR_EXPECT_DATA_FILE_COUNT": "12345",
            }
            result = subprocess.run(
                command,
                cwd=ROOT,
                capture_output=True,
                text=True,
                env=env,
                timeout=BUILD_SECONDS,
            )
            # The same executable told to expect another count must fail by name: the
            # check compares the runtime's value, not the expectation with itself.
            wrong_count = subprocess.run(
                [str(exe), "--title-config"],
                cwd=ROOT,
                capture_output=True,
                text=True,
                env=with_toolchain_path(make, {**env, "SR_EXPECT_DATA_FILE_COUNT": "12346"}),
                timeout=60,
            ) if exe.exists() else None
        output = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, output)
        self.assertIn("hle_title_production_selftest:", output)
        self.assertIn("0 failures", output)
        self.assertIn("title_config: expected data-file count 12345", output)
        self.assert_hst_selftest_compiler_log(result.stdout, exe, cached)
        self.assertIsNotNone(wrong_count, "the selftest executable was not built")
        assert wrong_count is not None
        wrong_output = wrong_count.stdout + wrong_count.stderr
        self.assertNotEqual(wrong_count.returncode, 0, wrong_output)
        self.assertIn(
            "FAIL: the configured expected data-file count reaches the runtime accessor",
            wrong_output,
        )
        self.assertIn("DISPLAY_SET_MODE: mode=0 480x272", output)
        # The configured census (12345) is enforced on the production preparation path: a
        # two-file loose root and a four-member archive are both refused by name, never
        # indexed. The generic and fixture profiles run the same case and index both roots.
        self.assertIn("TITLE_CONFIG_DATA_CENSUS: census=12345 loose=refused archive=refused", output)
        self.assertIn("host_data: expected 12345 files but enumerated 2; refusing index", output)
        self.assertIn("host_data: expected 12345 archive members but indexed 4; refusing index", output)
        for retired in ("replaying title display-driver init", "runtime sync callbacks",
                        "seeded frame latch", "GE_FINISH_LATCH_ASSIST"):
            self.assertNotIn(retired, output)

    def test_libfont_guest_startup_routes_exports_without_ready_binding(self):
        make = selftest_make()
        with scratch_dir.TemporaryDirectory(prefix="nakagawa_libfont_startup_") as tmp:
            tmp_path = Path(tmp)
            manifest_path = libfont_selftest_manifest(tmp_path)
            result = run_libfont_selftest(make, tmp_path, manifest_path, build_root=self.shared_build_root())
            policy = "ModuleStartPolicy policy = module_start_policy();"
            relative, source_text = hle_file_containing(policy)
            # Denying every entry is the pre-#652 shape: libfont startup never runs,
            # so only the guest module_start can write the readiness word.
            mutant = run_libfont_selftest(
                make, tmp_path, manifest_path,
                hle_source=(relative, source_text.replace(policy, "ModuleStartPolicy policy = MODULE_START_NONE;", 1)),
            )
        output = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, output)
        self.assertIn("prx image: libfont -> [0x09f00000", output.lower())
        self.assertIn("PRX link:", output)
        self.assertIn("0 failures", output)
        self.assertIn(
            "translated guest libfont startup is not supported yet on this route; "
            "refusing to synthesize readiness",
            output.lower(),
        )
        mutant_output = mutant.stdout + mutant.stderr
        self.assertNotEqual(mutant.returncode, 0, mutant_output)
        self.assertIn(
            "FAIL: guest module_start writes the readiness word exactly once",
            mutant_output,
        )

    def test_libfont_start_respects_the_real_module_start_gate(self):
        """SR_REAL_MODULE_START=0 has to cover libfont. "1" and the unset default run the translated
        entry. The mutant restores the pre-#652 gate, where "0" did not cover libfont."""
        make = selftest_make()
        with scratch_dir.TemporaryDirectory(prefix="nakagawa_libfont_gate_") as tmp:
            tmp_path = Path(tmp)
            manifest_path = libfont_selftest_manifest(tmp_path)
            result = run_libfont_selftest(make, tmp_path, manifest_path, build_root=self.shared_build_root())
            kill_switch = 'if (strcmp(e, "0") == 0) return MODULE_START_NONE;'
            relative, source_text = hle_file_containing(kill_switch)
            mutant = run_libfont_selftest(
                make, tmp_path, manifest_path,
                hle_source=(relative, source_text.replace(
                    kill_switch,
                    'if (strcmp(e, "0") == 0) return MODULE_START_DEFAULT;', 1)),
            )
        output = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, output)
        self.assertIn("0 failures", output)
        self.assertIn("SR_REAL_MODULE_START=0 disabled guest startup", output)
        self.assertIn("entry untranslated", output)
        self.assertIn("already started, refusing re-entry", output)
        self.assertNotIn("module absent", output)
        mutant_output = mutant.stdout + mutant.stderr
        self.assertNotEqual(mutant.returncode, 0, mutant_output)
        self.assertIn(
            "FAIL: SR_REAL_MODULE_START=0 does not execute translated module_start",
            mutant_output,
        )

    def fixed_library_output(self, mode: str) -> str:
        make = selftest_make()
        with scratch_dir.TemporaryDirectory(prefix="nakagawa_fixed_libraries_") as tmp:
            root = Path(tmp)
            (root / "modules").mkdir()
            manifest = synthetic_manifest()
            manifest["modules"][:0] = [{
                "name": name, "role": "guest-prx", "required": True,
                "guest_path": f"disc0:/PSP_GAME/USRDIR/{name}",
                "load_address": base, "load_address_evidence": "provisional",
            } for name, base in (("reader.prx", 0x09F00000), ("library.prx", 0x09F10000))]
            path = root / "fixed.json"
            path.write_text(json.dumps(manifest), encoding="utf-8")
            result = run_libfont_selftest(make, root, path, mode=mode, build_root=self.shared_build_root())
        output: str = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, output)
        self.assertIn("0 failures", output)
        return output

    def test_fixed_library_default(self):
        output = self.fixed_library_output("fixed-default")
        self.assertIn("PRX_MODULE_HOST_SKIPPED_STOP:", output)
        self.assertNotIn("PRX link: scePsmf", output)
        self.assertNotIn("PRX link: sceMpeg", output)

    def test_fixed_library_modules(self):
        """With own, a fixed player takes over Create and calls the game's own scePsmf (#286)."""
        output = self.fixed_library_output("fixed-libraries")
        self.assertNotIn("unsupported value \"own\"", output)
        self.assertIn("PRX link: sceMpegFinish (0x874624d6) -> guest 0x09f10090", output)
        self.assertIn("PRX link: scePsmfVerifyPsmf (0x2673646b) -> guest 0x09f00090", output)
        self.assertIn("PRX link: scePsmfPlayerCreate (0x235d8787) -> guest 0x09f10090", output)

    def test_manifest_module_load_honours_address_and_refuses_collision(self):
        make = selftest_make()
        with scratch_dir.TemporaryDirectory(prefix="nakagawa_hle_module_") as tmp:
            tmp_path = Path(tmp)
            module_root = tmp_path / "modules"
            module_root.mkdir()
            manifest = tmp_path / "synthetic-module.json"
            configured = synthetic_manifest()
            configured["modules"] = [{
                "name": "c285-runtime.prx",
                "load_address": 0x09F00000,
                "required": True,
                "role": "guest-prx",
                "guest_path": "disc0:/PSP_GAME/USRDIR/c285-runtime.prx",
                "load_address_evidence": "provisional",
            }, *configured.get("modules", [])]
            manifest.write_text(json.dumps(configured), encoding="utf-8")
            header = tmp_path / "sr_title_config.h"
            exe = tmp_path / "hle_title_production_selftest_module.exe"
            command = [
                make,
                "--no-print-directory",
                "hle-title-selftest-one",
                "HLE_TITLE_CONFIG=synthetic-module",
                f"HLE_TITLE_MANIFEST={manifest.as_posix()}",
                f"BUILD_ROOT={tmp_path.as_posix()}",
                f"BUILD_DIR={tmp_path.as_posix()}",
                f"HLE_TITLE_SELFTEST_DIR={tmp_path.as_posix()}",
                f"HLE_TITLE_SELFTEST_HEADER={header.as_posix()}",
                f"HLE_TITLE_SELFTEST_EXE={exe.as_posix()}",
            ]
            env = os.environ.copy()
            env = with_toolchain_path(make, env)
            env["SR_MODULE_DIR"] = str(module_root)
            env["SR_TEST_GUEST_MODULE_LOAD"] = "success"
            built = subprocess.run(
                command, cwd=ROOT, capture_output=True, text=True, env=env, timeout=BUILD_SECONDS
            )
            build_output = built.stdout + built.stderr
            self.assertEqual(built.returncode, 0, build_output)
            self.assertIn("prx image: runtime -> [0x09f00000", build_output.lower())
            self.assertIn("0 failures", build_output)

            env["SR_TEST_GUEST_MODULE_LOAD"] = "collision"
            collided = subprocess.run(
                [str(exe), "--title-config"],
                cwd=ROOT, capture_output=True, text=True, env=env, timeout=60,
            )
            collision_output = collided.stdout + collided.stderr
            self.assertEqual(collided.returncode, 0, collision_output)
            self.assertIn("GUEST_MODULE_LOAD_ADDRESS_COLLISION", collision_output)
            self.assertIn("0 failures", collision_output)

            env["SR_TEST_GUEST_MODULE_LOAD"] = "missing"
            missing = subprocess.run(
                [str(exe), "--title-config"],
                cwd=ROOT, capture_output=True, text=True, env=env, timeout=60,
            )
            missing_output = missing.stdout + missing.stderr
            self.assertEqual(missing.returncode, 0, missing_output)
            self.assertIn("GUEST_MODULE_INPUT_MISSING", missing_output)
            self.assertIn("0 failures", missing_output)

            # A module root with characters outside the ANSI code page (a Japanese profile
            # folder on Windows) is the directory the loader opens: the image loads at its
            # manifest address and its exports register (audit 2026-11-17, F-3234843d).
            wide_root = tmp_path / "モジュール"
            wide_root.mkdir()
            env["SR_MODULE_DIR"] = str(wide_root)
            env["SR_TEST_GUEST_MODULE_LOAD"] = "success"
            wide = subprocess.run(
                [str(exe), "--title-config"],
                cwd=ROOT, capture_output=True, encoding="utf-8", errors="replace",
                env=env, timeout=60,
            )
            wide_output = wide.stdout + wide.stderr
            self.assertEqual(wide.returncode, 0, wide_output)
            self.assertIn("prx image: runtime -> [0x09f00000", wide_output.lower())
            self.assertNotIn("GUEST_MODULE_INPUT_MISSING", wide_output)
            self.assertNotIn("FAILED to open", wide_output)
            self.assertIn("0 failures", wide_output)

    def test_runtime_placed_modules_load_bind_and_unload(self):
        """Guest-placed modules (#704) through the production loader: placement by the
        user-partition allocator, relocation, translation binding, start/stop with the
        module's own $gp, unload and reuse, a second instance beside the first (#3974),
        LoadModuleByID, a load from guest memory (#2640), and every named refusal."""
        make = selftest_make()
        with scratch_dir.TemporaryDirectory(prefix="nakagawa_hle_runtime_module_") as tmp:
            tmp_path = Path(tmp)
            module_root = tmp_path / "modules"
            module_root.mkdir()
            manifest = tmp_path / "synthetic-runtime-module.json"
            configured = synthetic_manifest()

            def runtime(name: str, guest_path: str, required: bool = True) -> dict:
                return {"name": name, "required": required, "role": "guest-prx",
                        "placement": "runtime", "guest_path": guest_path}

            configured["modules"] = [
                runtime("rt-alpha.prx", "ms0:/NKRT/RT_ALPHA.PRX"),
                runtime("rt-beta.prx", "disc0:/PSP_GAME/USRDIR/rt-beta.prx", required=False),
                runtime("rt-gamma.prx", "disc0:/PSP_GAME/USRDIR/rt-gamma.prx"),
                runtime("rt-delta.prx", "disc0:/PSP_GAME/USRDIR/rt-delta.prx"),
                runtime("rt-fixed.prx", "disc0:/PSP_GAME/USRDIR/rt-fixed.prx"),
                runtime("rt-nostart.prx", "disc0:/PSP_GAME/USRDIR/rt-nostart.prx"),
                # A program sceKernelLoadExec starts from the disc, and one it may not (#3519).
                runtime("rt-program.prx", "disc0:/PSP_GAME/USRDIR/rt-program.prx"),
                runtime("rt-flash.prx", "flash0:/kd/rt-flash.prx"),
                # An upper-case libfont file name, as Gran Turismo spells it.
                runtime("LIBFONT.PRX", "disc0:/PSP_GAME/USRDIR/MODULE/LIBFONT.PRX"),
                *configured.get("modules", []),
            ]
            manifest.write_text(json.dumps(configured), encoding="utf-8")
            header = tmp_path / "sr_title_config.h"
            exe = tmp_path / "hle_title_production_selftest_runtime_module.exe"
            command = [
                make,
                "--no-print-directory",
                "hle-title-selftest-one",
                "HLE_TITLE_CONFIG=synthetic-runtime-module",
                f"HLE_TITLE_MANIFEST={manifest.as_posix()}",
                f"BUILD_ROOT={tmp_path.as_posix()}",
                f"BUILD_DIR={tmp_path.as_posix()}",
                f"HLE_TITLE_SELFTEST_DIR={tmp_path.as_posix()}",
                f"HLE_TITLE_SELFTEST_HEADER={header.as_posix()}",
                f"HLE_TITLE_SELFTEST_EXE={exe.as_posix()}",
            ]
            env = os.environ.copy()
            env = with_toolchain_path(make, env)
            env["SR_MODULE_DIR"] = str(module_root)
            env["SR_TEST_GUEST_MODULE_LOAD"] = "runtime-placement"
            env.pop("SR_REAL_MODULE_START", None)
            built = subprocess.run(
                command, cwd=ROOT, capture_output=True, text=True, env=env, timeout=BUILD_SECONDS
            )
            output = built.stdout + built.stderr
            self.assertEqual(built.returncode, 0, output)
            self.assertIn("0 failures", output)
            self.assertNotIn("FAIL: runtime placement", output)
            for marker in (
                "GUEST_MODULE_PLACED: rt-alpha.prx uid=0x",
                "GUEST_MODULE_UNLOADED: rt-alpha.prx uid=0x",
                # A loaded module loads again (#3974), but not at a fixed address.
                "GUEST_MODULE_BOUNDARY: guest-module-second-instance module=rt-fixed.prx",
                "GUEST_MODULE_BOUNDARY: guest-module-untranslated module=rt-gamma.prx",
                # sceKernelLoadModuleBufferUsbWlan (#2640).
                "sceKernelLoadModuleBufferUsbWlan(\"ms0:/NKRT/RT_ALPHA.PRX\") -> uid=0x",
                "GUEST_MODULE_BOUNDARY: guest-module-buffer-untranslated module=buffer@0x09100000",
                "GUEST_MODULE_LOAD_NO_MEMORY: rt-alpha.prx",
                "LOAD_EXEC_PROGRAM_STARTED: uid=0x",
                # A started module takes over a host-served NID (#286).
                "PRX link: scePsmfPlayerGetAudioOutSize (0x3ea82a4b) -> guest 0x",
                "SR_COSIM_MATCH: nid 0x3ea82a4b",
                "SR_COSIM_NOTE: nid 0x3ea82a4b scratch gpr=0300fff2 fpr=00000000 hi=1 lo=1",
                "first difference f20 guest 0x80000000 hle 0x00000000; "
                "first difference byte 0x089060c0 guest 0x5a hle 0x33",
                "first difference byte 0x089060c0 guest 0x5a hle 0x33",
                # An upper-case LIBFONT.PRX is libfont: its export runs, not the host handler.
                "PRX link: sceFontGetCharGlyphImage (0x980f4895) -> guest 0x",
            ):
                self.assertIn(marker, output)

    def test_generic_profile_rejects_diagnostics_even_when_requested(self):
        make = selftest_make()
        with scratch_dir.TemporaryDirectory(prefix="nakagawa_hle_generic_") as tmp:
            tmp_path = Path(tmp)
            header = tmp_path / "sr_title_config.h"
            exe = tmp_path / "hle_title_production_selftest_generic-negative.exe"
            command = [
                make,
                "--no-print-directory",
                "hle-title-selftest-one",
                "HLE_TITLE_CONFIG=generic-negative",
                "HLE_TITLE_MANIFEST=",
                f"BUILD_ROOT={tmp_path.as_posix()}",
                f"BUILD_DIR={tmp_path.as_posix()}",
                f"HLE_TITLE_SELFTEST_DIR={tmp_path.as_posix()}",
                f"HLE_TITLE_SELFTEST_HEADER={header.as_posix()}",
                f"HLE_TITLE_SELFTEST_EXE={exe.as_posix()}",
            ]
            result = subprocess.run(
                command,
                cwd=ROOT,
                capture_output=True,
                text=True,
                env={
                    **os.environ,
                    "SR_HLE_DIAGNOSTICS": "1",
                    "SR_EXPECT_HLE_DIAGNOSTICS": "0",
                },
                timeout=BUILD_SECONDS,
            )
        output = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, output)
        self.assertIn("hle_title_production_selftest:", output)
        self.assertIn("0 failures", output)

    def test_hst_profile_requires_explicit_diagnostics_opt_in(self):
        make = selftest_make()
        with scratch_dir.TemporaryDirectory(prefix="nakagawa_hle_hst_nooptin_") as tmp:
            tmp_path = Path(tmp)
            manifest = tmp_path / "synthetic-hst-nooptin.json"
            no_optin_manifest = synthetic_manifest()
            no_optin_manifest["codegen_profile"] = "hst"
            manifest.write_text(json.dumps(no_optin_manifest), encoding="utf-8")
            # test_configured_bindings_reach_production_hle links the same manifest content.
            build_root = self.shared_build_root()
            build_dir = build_root / "hst-synthetic"
            build_dir.mkdir(exist_ok=True)
            header = build_dir / "sr_title_config.h"
            exe = build_dir / "hle_title_production_selftest_hst-synthetic.exe"
            cached = exe.is_file()
            command = [
                make,
                "--no-print-directory",
                "hle-title-selftest-one",
                "HLE_TITLE_CONFIG=hst-synthetic",
                f"HLE_TITLE_MANIFEST={manifest.as_posix()}",
                f"BUILD_ROOT={build_root.as_posix()}",
                f"BUILD_DIR={build_dir.as_posix()}",
                f"HLE_TITLE_SELFTEST_DIR={build_dir.as_posix()}",
                f"HLE_TITLE_SELFTEST_HEADER={header.as_posix()}",
                f"HLE_TITLE_SELFTEST_EXE={exe.as_posix()}",
            ]
            env = {
                key: value
                for key, value in os.environ.items()
                if key not in {"SR_HLE_DIAGNOSTICS", "SR_EXPECT_HLE_DIAGNOSTICS"}
            }
            env["SR_EXPECT_HLE_DIAGNOSTICS"] = "0"
            result = subprocess.run(
                command,
                cwd=ROOT,
                capture_output=True,
                text=True,
                env=env,
                timeout=BUILD_SECONDS,
            )
        output = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, output)
        self.assertIn("hle_title_production_selftest:", output)
        self.assertIn("0 failures", output)
        self.assert_hst_selftest_compiler_log(result.stdout, exe, cached)


if __name__ == "__main__":
    unittest.main()
