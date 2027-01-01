# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Regression checks for public/clean-checkout CI wiring."""

from __future__ import annotations

import fnmatch
import contextlib
import hashlib
import importlib.util
import io
import itertools
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import textwrap
import tomllib
import unittest
from types import ModuleType
from typing import Any, ClassVar, NamedTuple, TypeGuard, TypeVar, TypedDict
from collections.abc import Callable, Mapping, Sequence
from unittest import mock
from xml.etree import ElementTree

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "tests" / "fixtures" / "showcase"))

import betterleaks_canary  # noqa: E402
import ci_required  # noqa: E402
import ci_paths  # noqa: E402
import ci_test_shards  # noqa: E402
import ci_trust_verdict  # noqa: E402
import mypy_baseline  # noqa: E402
import provenance_ledger  # noqa: E402
import showcase as showcase_cli  # noqa: E402
from makefile_text import read_makefile  # noqa: E402
from nk_core.git_isolation import isolated_git_env, run_git  # noqa: E402
from test_ci_test_shards import _bash_path, _posix_sh_env, _step_bash  # noqa: E402
import test_native_core_build  # noqa: E402


_T = TypeVar("_T")


def _required(value: _T | None, description: str) -> _T:
    if value is None:
        raise AssertionError(description)
    return value


def _is_string_keyed_dict(value: object) -> TypeGuard[dict[str, object]]:
    return isinstance(value, dict) and all(isinstance(key, str) for key in value)


def _required_dict(value: object, description: str) -> dict[str, object]:
    if not _is_string_keyed_dict(value):
        raise AssertionError(description)
    return value


def _ci_job_blocks() -> dict[str, list[str]]:
    """Map each top-level ci.yml job name to its lines, header included."""
    lines = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8").splitlines()
    starts = [i for i, line in enumerate(lines) if re.match(r"^ {2}[A-Za-z0-9_]+:\s*$", line)]
    blocks = {}
    for position, start in enumerate(starts):
        end = starts[position + 1] if position + 1 < len(starts) else len(lines)
        blocks[lines[start].strip().rstrip(":")] = lines[start:end]
    return blocks


def _ci_step_index(block: list[str], name: str) -> int:
    for index, line in enumerate(block):
        if line.strip() == f"- name: {name}":
            return index
    raise AssertionError(f"step {name!r} not found")


def _ci_step(block: list[str], name: str) -> list[str] | None:
    """The lines of one step, from its `- name:` line to the next step."""
    try:
        start = _ci_step_index(block, name)
    except AssertionError:
        return None
    indent = len(block[start]) - len(block[start].lstrip())
    end = start + 1
    while end < len(block):
        line = block[end]
        if line.strip().startswith("- ") and len(line) - len(line.lstrip()) == indent:
            break
        end += 1
    return block[start:end]


def _matched(match: re.Match[str] | None) -> re.Match[str]:
    """Return a match or fail with an assertion when the expected regex did not match."""
    return _required(match, "expected a regex match")


class RequiredNarrowingTests(unittest.TestCase):
    def test_missing_regex_match_is_a_named_assertion(self) -> None:
        with self.assertRaisesRegex(AssertionError, "expected a regex match"):
            _matched(None)

    def test_required_dict_rejects_non_string_keys(self) -> None:
        with self.assertRaisesRegex(AssertionError, "string-keyed dictionary"):
            _required_dict({1: "value"}, "expected a string-keyed dictionary")


# The private backends the retired PUBLIC_SAFE=0 mode compiled, whose names stay reserved. No build
# file may name them. That mode's fourth backend was src/rt/pgd.c: the public disc PGD reader has
# that name since 2026-12-17, and PgdReaderPathTests holds the path to that reader instead.
RETIRED_PRIVATE_BACKENDS = frozenset({"src/rt/pgf.c", "src/rt/iso.c", "src/rt/audio.c"})

PGD_READER = "src/rt/pgd.c"
# Every other path of the retired private PGD and PGF backends. The profile still excludes each.
RETIRED_PRIVATE_PATHS = RETIRED_PRIVATE_BACKENDS | {
    "src/rt/pgd.h", "src/rt/pgf.h", "tools/pgd_decrypt.py", "tools/pgd_e2e_harness.c",
    "tools/pgd_test_keys.py", "tools/test_pgd_c.py", "tools/test_pgd_decrypt.py",
    "tools/test_pgd_hardening.py", "tools/test_pgd_malformed.py",
}
# What assets/release_manifest.json recorded for the private backend while it excluded the path.
RETIRED_PRIVATE_PGD_SHA256 = "95d61eeaa69ffbf2690eafafc369a68036c01b58f4c072e42e94b855caa4270a"


def _pgd_reader_problems(source: bytes, pin: str) -> list[str]:
    """Why ``source`` is not the admitted disc PGD reader; empty when it is.

    ``pin`` is the SHA-256 the release manifest records for src/rt/pgd.c. The other checks hold
    what the reader is whatever its bytes: it is built on the public amctrl subset, takes the key
    from the game and never from a file or the environment, and needs no pgd.h. They still fail
    for another file after a pin was updated without looking.
    """
    problems: list[str] = []
    digest = hashlib.sha256(source).hexdigest()
    if digest == RETIRED_PRIVATE_PGD_SHA256:
        problems.append("it is the retired private backend, byte for byte")
    if digest != pin.lower():
        problems.append(f"its SHA-256 {digest} is not the one assets/release_manifest.json pins")
    text = source.decode("utf-8", errors="replace")
    includes = set(re.findall(r'(?m)^[ \t]*#[ \t]*include[ \t]*"([^"]+)"', text))
    for header in ("pgd_api.h", "nk_psp_amctrl.h"):
        if header not in includes:
            problems.append(f'it does not include "{header}"')
    if "pgd.h" in {name.rsplit("/", 1)[-1] for name in includes}:
        problems.append('it includes "pgd.h", the retired private backend\'s header')
    for word in ("getenv", "fopen", "SR_PGD_KEYS"):
        if re.search(rf"\b{word}\b", text):
            problems.append(f"it names {word}: the reader takes the key from the game, never from a file")
    head = text[:text.find("*/")] if "*/" in text else ""
    for marker in ("SPDX-License-Identifier: GPL-3.0-or-later", "PPSSPP", "src/core/PROVENANCE.md"):
        if marker not in head:
            problems.append(f"its header comment does not name {marker}")
    return problems


def _makefile_backend_block(makefile: str) -> str:
    """The Makefile block that selects the runtime backends and defines SR_PUBLIC_SAFE."""
    start = makefile.index("PUBLIC_SAFE ?= 1\n")
    marker = "override CFLAGS += -DSR_PUBLIC_SAFE\n"
    return makefile[start:makefile.index(marker, start) + len(marker)]


def _cmake_sources_and_definitions() -> tuple[dict[str, set[str]], dict[str, set[str]]]:
    """Each CMake target's compiled .c files and the compile definitions it sets.

    A light reader for the calls this build uses: set() and list(APPEND) build the source
    lists, and every branch counts, so a conditional source still binds the check.
    add_library, add_executable and target_compile_definitions name the targets.
    """
    text = re.sub(r"#.*", "", (ROOT / "CMakeLists.txt").read_text(encoding="utf-8"))
    variables: dict[str, list[str]] = {}
    for name, body in re.findall(r"\bset\((\w+)\s+([^()]*)\)", text):
        variables.setdefault(name, []).extend(body.split())
    for name, body in re.findall(r"\blist\(APPEND\s+(\w+)\s+([^()]*)\)", text):
        variables.setdefault(name, []).extend(body.split())

    def expand(tokens: list[str]) -> list[str]:
        expanded: list[str] = []
        for token in tokens:
            ref = re.fullmatch(r"\$\{(\w+)\}", token)
            expanded.extend(variables.get(ref.group(1), []) if ref else [token])
        return expanded

    sources: dict[str, set[str]] = {}
    for target, body in re.findall(r"\badd_(?:library|executable)\((\w+)([^()]*)\)", text):
        sources[target] = {token for token in expand(body.split()) if token.endswith(".c")}
    definitions: dict[str, set[str]] = {}
    for target, body in re.findall(r"\btarget_compile_definitions\((\w+)([^()]*)\)", text):
        words = [word for word in body.split() if word not in {"PUBLIC", "PRIVATE", "INTERFACE"}]
        definitions.setdefault(target, set()).update(words)
    return sources, definitions


def _pinned_cmake() -> str:
    """The one exact CMake release in the hash-locked Python requirements."""
    lock = (ROOT / "tools/requirements-lock.txt").read_text(encoding="utf-8")
    version, = re.findall(r"(?m)^cmake==(\d+\.\d+\.\d+) \\$", lock)
    return str(version)


class PublicCiWiringTests(unittest.TestCase):
    def test_every_classifier_output_a_job_reads_is_declared_and_emitted(self) -> None:
        """#3458 review M3: a job reading a classifier output the classify job no longer
        declares gets an empty string, so a step gated on ``== 'true'`` skips silently."""
        blocks = _ci_job_blocks()
        classify = blocks["classify"]
        start = classify.index("    outputs:")
        declared: dict[str, str] = {}
        for line in classify[start + 1:]:
            if not line.startswith("      "):
                break
            name, _, value = line.strip().partition(": ")
            declared[name] = value
        emitted = set(ci_paths.classify([], event_name="workflow_dispatch")) | {"linux_runner", "linux_runner_2604"}
        for name, value in declared.items():
            with self.subTest(declared=name):
                self.assertEqual(value, f"${{{{ steps.paths.outputs.{name} }}}}")
                self.assertIn(name, emitted)
        text = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")
        read = set(re.findall(r"needs\.classify\.outputs\.([A-Za-z0-9_]+)", text))
        self.assertIn("run_release_prereqs", read)
        for name in sorted(read):
            with self.subTest(read=name):
                self.assertIn(name, declared)

    def test_mypy_clean_scope_is_explicit_and_uses_the_shared_pin(self) -> None:
        expected = (
            "tools/verify_vfpu_provenance.py",
            "tools/hle_manifest.py",
            "tools/psp_import_table.py",
            "tools/import_audit_gate.py",
            "tools/vfpu_fuzz_gen.py",
            "tools/test_import_audit.py",
            "tools/test_hle_manifest.py",
            "tools/test_enhancement_package.py",
            "tools/mypy_baseline.py",
        )
        self.assertEqual(mypy_baseline.MYPY_VERSION, "2.5.0")
        self.assertEqual(mypy_baseline.CLEAN_SCOPE_FILES, expected)
        with mock.patch.object(mypy_baseline, "_installed_mypy_version", return_value="2.5.0"), \
                mock.patch.object(
                    mypy_baseline.subprocess,
                    "run",
                    return_value=subprocess.CompletedProcess([], 0, stdout="", stderr=""),
                ) as run:
            self.assertEqual(mypy_baseline.main(["--scope", "issue-1391"]), 0)
        self.assertEqual(tuple(run.call_args.args[0][-len(expected):]), expected)

    def test_mypy_ratchet_stays_at_zero(self) -> None:
        """#1391: tools/ has no mypy errors, so the ratchet stays empty."""
        baseline = json.loads((ROOT / "tools" / "mypy_baseline.json").read_text(encoding="utf-8"))
        self.assertEqual(baseline["total_errors"], 0)
        self.assertEqual(baseline["errors_by_module"], {})

    def test_mypy_clean_scope_rejects_any_reported_error(self) -> None:
        diagnostic = "tools/hle_manifest.py:7: error: invalid fixture [misc]\n"
        completed = subprocess.CompletedProcess([], 1, stdout=diagnostic, stderr="")
        with mock.patch.object(mypy_baseline, "_installed_mypy_version", return_value="2.5.0"), \
                mock.patch.object(mypy_baseline.subprocess, "run", return_value=completed), \
                contextlib.redirect_stderr(io.StringIO()) as captured:
            result = mypy_baseline.main(["--scope", "issue-1391"])
        self.assertEqual(result, 1)
        self.assertIn(diagnostic.rstrip(), captured.getvalue())

    def test_empty_mypy_ratchet_accepts_zero_and_rejects_a_new_error(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            baseline_path = Path(temporary) / "mypy_baseline.json"
            with mock.patch.object(mypy_baseline, "BASELINE", baseline_path):
                mypy_baseline._write_baseline({})
                self.assertEqual(mypy_baseline._read_baseline(), ({}, 0))
                with mock.patch.object(mypy_baseline, "_installed_mypy_version", return_value="2.5.0"), \
                        mock.patch.object(
                            mypy_baseline.subprocess,
                            "run",
                            return_value=subprocess.CompletedProcess([], 0, stdout="", stderr=""),
                        ), contextlib.redirect_stdout(io.StringIO()):
                    self.assertEqual(mypy_baseline.main([]), 0)

                diagnostic = "tools/new_tool.py:1: error: unexpected regression [misc]\n"
                with mock.patch.object(mypy_baseline, "_installed_mypy_version", return_value="2.5.0"), \
                        mock.patch.object(
                            mypy_baseline.subprocess,
                            "run",
                            return_value=subprocess.CompletedProcess([], 1, stdout=diagnostic, stderr=""),
                        ), contextlib.redirect_stderr(io.StringIO()) as captured:
                    # The check CI runs (no --update) and an update both refuse the new error.
                    self.assertEqual(mypy_baseline.main([]), 1)
                    self.assertIn("tools/new_tool.py", captured.getvalue())
                    self.assertEqual(mypy_baseline.main(["--update"]), 1)
                self.assertEqual(mypy_baseline._read_baseline(), ({}, 0))

    def test_python_tools_ci_enforces_mypy_baseline(self) -> None:
        python_tools = _ci_job_blocks()["python_tools"]
        step = _ci_step(python_tools, "Enforce tools mypy baseline")
        self.assertIsNotNone(step, "python_tools must enforce the tracked mypy baseline")
        assert step is not None
        text = "\n".join(step)
        self.assertIn("mypy==2.5.0", text)
        self.assertIn("--require-hashes", text)
        self.assertIn("python tools/mypy_baseline.py --scope issue-1391", text)
        self.assertIn("python tools/mypy_baseline.py", text)
        # One shard runs it: the baseline checks the whole tools/ tree whatever the shard,
        # and shard 0 is in every shard list the classifier exports.
        conditions = [line.strip() for line in step if line.strip().startswith("if:")]
        self.assertEqual(conditions, ["if: matrix.shard == 0"])
        for paths in (["tools/ci_paths.py"], ["Makefile"], ["docs/HLE_COVERAGE.md"]):
            with self.subTest(paths=paths):
                shards = json.loads(ci_paths.classify(paths)["python_shards"])
                self.assertEqual(shards[0], 0)
        config = (ROOT / ".pre-commit-config.yaml").read_text(encoding="utf-8")
        self.assertRegex(config, r"(?ms)- id: mypy-tools\n.*?entry: python tools/mypy_baseline\.py --scope issue-1391\n")
        self.assertIn("files: ^tools/.*\\.py$", config)
        hygiene = _ci_job_blocks()["hygiene"]
        shared = _ci_step(hygiene, "Run shared all-files checks")
        self.assertIsNotNone(shared)
        assert shared is not None
        self.assertIn("SKIP: mypy-tools", "\n".join(shared))

    def test_windows_installer_is_a_read_only_heavy_required_gate(self) -> None:
        jobs = _ci_job_blocks()
        installer = "\n".join(jobs["windows_installer"])
        self.assertIn("runs-on: windows-2025", installer)
        self.assertIn("permissions:", installer)
        self.assertIn("contents: read", installer)
        self.assertIn("needs: [classify, windows_runtime]", installer)
        self.assertIn("needs.classify.outputs.allow_substantive == 'true'", installer)
        self.assertIn("needs.classify.outputs.run_installer == 'true'", installer)
        self.assertIn("needs.windows_runtime.result == 'success'", installer)

        runtime = "\n".join(jobs["windows_runtime"])
        self.assertIn("needs.classify.outputs.run_installer == 'true'", runtime)
        required = "\n".join(jobs["ci_required"])
        self.assertIn(
            "needs: [classify, hygiene, public_export, guest_fixtures, python_tools, native_tools, android_build, windows_runtime, windows_installer]",
            required,
        )
        self.assertIn("INSTALLER_RESULT: ${{ needs.windows_installer.result }}", required)
        self.assertIn("RUN_INSTALLER: ${{ needs.classify.outputs.run_installer }}", required)
        aggregate = (ROOT / "tools" / "ci_required.py").read_text(encoding="utf-8")
        self.assertIn('("windows-installer", "INSTALLER_RESULT", "RUN_INSTALLER")', aggregate)

        expression = _job_if(jobs["windows_installer"])
        for allow_substantive, expected in (("false", False), ("true", True)):
            with self.subTest(allow_substantive=allow_substantive):
                context = {
                    "needs": {
                        "classify": {
                            "result": "success",
                            "outputs": {"allow_substantive": allow_substantive, "run_installer": "true"},
                        },
                        "windows_runtime": {"result": "success"},
                    }
                }
                self.assertEqual(_actions_eval(expression, context), expected)

    def test_windows_runtime_uploads_its_player_package_for_the_installer_gate(self) -> None:
        jobs = _ci_job_blocks()
        runtime_step = _ci_step(
            jobs["windows_runtime"], "Stage Windows installer package from the existing player build"
        )
        self.assertIsNotNone(runtime_step)
        assert runtime_step is not None
        package_step = "\n".join(runtime_step)
        self.assertIn("build/nakagawa_player.exe", package_step)
        self.assertIn("stage_runtime_dlls.py", package_step)
        self.assertIn("write_sha256sums", package_step)
        # Every file the installer builder requires at the package root must be copied by this step.
        import build_installer
        for required in build_installer.REQUIRED_PACKAGE_FILES:
            if "/" not in required and required != build_installer.SUMS_NAME:
                with self.subTest(required=required):
                    self.assertIn(f'cp {required} "$package/{required}"', package_step)
        upload = _ci_step(jobs["windows_runtime"], "Upload Windows installer package")
        self.assertIsNotNone(upload)
        assert upload is not None
        self.assertIn("actions/upload-artifact@", "\n".join(upload))
        self.assertIn("windows-installer-package", "\n".join(upload))

        installer = "\n".join(jobs["windows_installer"])
        self.assertIn("windows-installer-package", installer)
        self.assertIn("actions/download-artifact@", installer)
        self.assertNotIn("mingw32-make", installer, "the installer job must reuse the built player artifact")

    def test_no_job_level_env_reads_the_runner_context(self) -> None:
        # GitHub allows the runner context only in step-level keys; a job-level env that reads it
        # makes the whole workflow file invalid, so no job in ci.yml runs at all.
        jobs = _ci_job_blocks()
        self.assertIn("ci_required", jobs, "the required CI job was not parsed from ci.yml")
        for name, block in jobs.items():
            in_job_env = False
            for line in block[1:]:
                if re.match(r"^ {4}steps:\s*$", line):
                    break
                if re.match(r"^ {4}env:\s*$", line):
                    in_job_env = True
                    continue
                if in_job_env and not re.match(r"^ {6}", line):
                    in_job_env = False
                if in_job_env:
                    with self.subTest(job=name, line=line.strip()):
                        self.assertNotIn("runner.", line)

    def test_windows_installer_steps_name_their_own_inno_folder(self) -> None:
        job = _ci_job_blocks()["windows_installer"]
        for step_name in ("Download and install hash-pinned Inno Setup",
                          "Run the installer tests with the pinned compiler",
                          "Build, verify, and compare the installer"):
            step = _ci_step(job, step_name)
            assert step is not None
            with self.subTest(step=step_name):
                self.assertIn(r"NK_INNO_SETUP_DIR: ${{ runner.temp }}\inno-setup", "\n".join(step))

    def test_windows_installer_hashes_inno_before_installing_then_verifies_and_compares_two_builds(self) -> None:
        job = _ci_job_blocks()["windows_installer"]
        install_step = _ci_step(job, "Download and install hash-pinned Inno Setup")
        self.assertIsNotNone(install_step)
        assert install_step is not None
        install_text = "\n".join(install_step)
        self.assertIn("innosetup.lock.json", install_text)
        self.assertIn("Invoke-WebRequest", install_text)
        self.assertIn("Get-FileHash", install_text)
        self.assertIn("Start-Process", install_text)
        self.assertLess(install_text.index("Get-FileHash"), install_text.index("Start-Process"))
        for option in ("/VERYSILENT", "/SUPPRESSMSGBOXES", "/CURRENTUSER", "/NORESTART", "/DIR="):
            with self.subTest(option=option):
                self.assertIn(option, install_text)
        self.assertNotIn("GITHUB_PATH", install_text)
        # A bounded retry of the download only; the hash check after it decides what runs.
        self.assertIn("for ($attempt = 1; $attempt -le 3; $attempt++)", install_text)
        self.assertLess(install_text.index("Invoke-WebRequest"), install_text.index("Get-FileHash"))
        self.assertLess(install_text.index("if ($attempt -eq 3) { throw }"), install_text.index("Get-FileHash"))

        tests_step = _ci_step(job, "Run the installer tests with the pinned compiler")
        self.assertIsNotNone(tests_step)
        assert tests_step is not None
        tests_text = "\n".join(tests_step)
        self.assertIn('NK_INSTALLER_REQUIRE_COMPILER: "1"', tests_text)
        self.assertIn("python -B -m unittest -v tools.test_installer", tests_text)
        self.assertIn("if ($LASTEXITCODE -ne 0)", tests_text)
        job_text = "\n".join(job)
        self.assertLess(job_text.index("Download and install hash-pinned Inno Setup"),
                        job_text.index("Run the installer tests with the pinned compiler"))
        self.assertLess(job_text.index("Run the installer tests with the pinned compiler"),
                        job_text.index("Build, verify, and compare the installer"))

        verify_step = _ci_step(job, "Build, verify, and compare the installer")
        self.assertIsNotNone(verify_step)
        assert verify_step is not None
        verify_text = "\n".join(verify_step)
        self.assertEqual(verify_text.count("tools/build_installer.py"), 2)
        self.assertIn("--version 0.0.0-ci", verify_text)
        self.assertIn("tools/verify_installer.py", verify_text)
        self.assertIn("Get-FileHash", verify_text)
        self.assertIn("SOURCE_DATE_EPOCH", verify_text)
        self.assertNotIn("LOCALAPPDATA:", verify_text)

    def test_windows_installer_starts_the_installed_player(self) -> None:
        # #5733: --start-disc is what makes verify_installer.py start the installed player, and the
        # disc must be there first. A renamed path or a dropped option would leave it unstarted.
        job = _ci_job_blocks()["windows_installer"]
        disc_name, verify_name = ("Write the synthetic disc for the installed player",
                                  "Build, verify, and compare the installer")
        disc = "\n".join(_required(_ci_step(job, disc_name), f"{disc_name!r} is missing"))
        verify = "\n".join(_required(_ci_step(job, verify_name), f"{verify_name!r} is missing"))
        self.assertLess(_ci_step_index(job, disc_name), _ci_step_index(job, verify_name))
        self.assertIn("showcase.py stage-iso --out-dir (Join-Path $env:RUNNER_TEMP 'installed-player-disc')", disc)
        self.assertIn("if ($LASTEXITCODE -ne 0) { throw", disc)
        self.assertIn("$startDisc = Join-Path $env:RUNNER_TEMP 'installed-player-disc\\TEST00007.iso'", verify)
        # The tool's exit code alone would stay 0 if it stopped starting the player, so the step also needs
        # the last start's name (tools/test_installer.py holds the names) in what the tool printed.
        self.assertRegex(_uncommented(verify), re.compile(
            r"""^ +python tools/verify_installer\.py .* --start-disc \$startDisc \| Tee-Object -Variable verified
 +if \(\$LASTEXITCODE -ne 0\) \{ throw '[^']+' \}
 +if \(-not \(\$verified -like '\*"refused without SDL3\.dll"\*'\)\) \{ throw '[^']+' \}$""", re.M))
        for name in (disc_name, verify_name):
            fields = _step_fields(_named_step("\n".join(job), name))
            self.assertNotIn("if", fields)
            self.assertNotIn("continue-on-error", fields)

    def test_showcase_guest_build_uses_pspdev_compiler(self) -> None:
        demo = {"id": "synthetic-test", "folder": "ge_scene", "target": "fixture_app"}
        with tempfile.TemporaryDirectory(prefix="showcase_cc_") as tmp:
            with mock.patch.object(showcase_cli, "_host_path", side_effect=lambda path: str(path)), \
                    mock.patch.object(showcase_cli.subprocess, "run",
                                      return_value=showcase_cli.subprocess.CompletedProcess([], 1)) as run:
                with self.assertRaises(showcase_cli.ShowcaseError):
                    showcase_cli._build_prx(demo, Path(tmp))
            shell_command = run.call_args.args[0][-1]
            self.assertIn("CC=psp-gcc", shell_command)

    def test_linux_showcase_ci_uses_pinned_runtime_dependencies(self) -> None:
        ci = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")
        lock = json.loads((ROOT / "assets" / "upstream" / "pspdev.lock.json").read_text(encoding="utf-8"))
        evidence = json.loads((ROOT / "assets" / "upstream" / "pspdev.evidence.json").read_text(encoding="utf-8"))
        # The showcase build runs in native_tools, so the SDL3 pin it links must be that job's.
        native_tools = "\n".join(_ci_job_blocks()["native_tools"])
        self.assertIn("Build pinned SDL3 for headless Linux runtime", native_tools)
        self.assertIn("SDL3_COMMIT=4efb4a0d95e8187a77f2574d197e6843e483c5bf", native_tools)
        self.assertIn("make CC=gcc showcase-linux", native_tools)
        self.assertIn("libvulkan-dev", ci)
        self.assertIn("SDL_UNIX_CONSOLE_BUILD=ON", ci)
        self.assertIn("pspdev.lock.json", ci)
        self.assertIn("pspdev.evidence.json", ci)
        self.assertIn(lock["distribution"]["archive_sha256"], evidence["archive"]["github_asset_digest"])
        self.assertIn("read -r PSPDEV_URL PSPDEV_SHA256", ci)
        self.assertIn("sha256sum --check --strict", ci)
        self.assertIn("make CC=gcc showcase-linux", ci)
        self.assertIn("NATIVE_RESULT: ${{ needs.native_tools.result }}", ci)
        docs = (ROOT / "docs" / "CI.md").read_text(encoding="utf-8")
        self.assertIn("showcase-linux", docs)

    def test_ge_frontend_profile_variant_is_compiled_in_ci(self) -> None:
        """The opt-in GE instrumentation build must compile ge.c in isolation."""
        native_tools = _ci_job_blocks()["native_tools"]
        step_name = "Compile GE frontend profiling mode"
        step = _ci_step(native_tools, step_name)
        self.assertIsNotNone(step, "native_tools must compile the GE profile variant")
        assert step is not None
        text = "\n".join(step)
        self.assertIn('build_dir="$RUNNER_TEMP/ge-frontend-profile"', text)
        self.assertIn("GE_FRONTEND_PROFILE=1", text)
        self.assertIn('"$build_dir/ge.o"', text)
        self.assertLess(
            _ci_step_index(native_tools, "Install the pinned SDL3 into the Linux prefix"),
            _ci_step_index(native_tools, step_name),
        )

        makefile = read_makefile(ROOT)
        self.assertIn("GE_FRONTEND_PROFILE ?= 0", makefile)
        self.assertIn("$(RT_GE_O): src/rt/ge.c", makefile)
        self.assertIn("$(CC) $(GE_CFLAGS)", makefile)

    def test_the_virtual_screen_never_resets_between_two_programs(self) -> None:
        """Xvfb resets when its last client leaves and refuses one that arrives meanwhile (#6026).

        The GPU steps start several short programs on one screen, so "x11 not available" failed
        two batches. With -noreset the screen stays as it is.
        """
        lines = [line.strip() for path in sorted((ROOT / ".github" / "workflows").glob("*.yml"))
                 for line in path.read_text(encoding="utf-8").splitlines() if "xvfb-run " in line]
        self.assertGreaterEqual(len(lines), 12)
        for line in lines:
            with self.subTest(line=line):
                self.assertRegex(line, r'-s "[^"]* -noreset[ "]')

    def test_gpu_coherence_selftest_runs_on_lavapipe_in_linux_ci(self) -> None:
        """ge_gpu.c's coherence selftest ran on no hosted job, so a #1481 regression went unseen.

        It needs a Vulkan device and a window: the step selects lavapipe and runs under Xvfb as
        the capture selftest does, and a Make failure fails it. An exit 77 from a plain run fails
        it too, but the recipe itself passes three kinds of SKIP, which the step's comment and
        docs/CI.md must name rather than promise that every skip fails.
        """
        native_tools = _ci_job_blocks()["native_tools"]
        step_name = "Run GPU coherence selftest on lavapipe"
        step = _ci_step(native_tools, step_name)
        self.assertIsNotNone(step, "native_tools must run gpu-coherence-selftest")
        assert step is not None
        text = "\n".join(step)
        self.assertIn("set -euo pipefail", text)
        self.assertIn('export VK_ICD_FILENAMES="$NK_LAVAPIPE_ICD"', text)
        self.assertIn('xvfb-run -a -s "-screen 0 1280x800x24 -noreset" env SDL_VIDEODRIVER=x11', text)
        # The VRAM viewer identity test (#314) needs the same device and window, so it runs in
        # this step, after the coherence selftest.
        self.assertRegex(text, r"(?m)^\s+make CC=gcc gpu-coherence-selftest vram-view-identity-selftest 2>&1 "
                               r'\| tee "\$RUNNER_TEMP/gpu-coherence.log"$')
        self.assertNotIn("continue-on-error", text)
        # Failing-before (audit 2026-11-17 F-1cbdad44): gpu-dst-read-mutants turns a mutant's exit 77
        # into a SKIP line and continues, so on a device without the interlock sixteen kill proofs
        # passed green. The step now fails on that line, and the lavapipe check before it requires
        # the interlock instead of only reporting it.
        self.assertIn("if grep -E '^dst-read mutant .*: SKIP' \"$RUNNER_TEMP/gpu-coherence.log\"; then", text)
        self.assertLess(text.index("| tee \"$RUNNER_TEMP/gpu-coherence.log\""),
                        text.index("if grep -E '^dst-read mutant .*: SKIP'"))
        self.assertRegex(text, r"its kill was not proven\" >&2\n\s+exit 1\n")
        verify = _uncommented("\n".join(_ci_step(native_tools, "Verify lavapipe and run GPU capture selftest") or []))
        self.assertIn('{ vulkaninfo 2>/dev/null || true; } > "$RUNNER_TEMP/vulkaninfo.txt"', verify)
        self.assertRegex(
            verify,
            r'if ! grep -q "VK_EXT_fragment_shader_interlock" "\$RUNNER_TEMP/vulkaninfo.txt"; then\n'
            r'\s+echo "[^"\n]*" >&2\n\s+exit 1\n\s+fi\n')
        self.assertNotIn("the interlock legs SKIP", verify)
        self.assertNotIn("Report only", "\n".join(_ci_step(native_tools, "Verify lavapipe and run GPU capture selftest")
                                                  or []))
        # Its only condition is the native_tools part that runs it; nothing can skip it there.
        self.assertEqual([line.strip() for line in step if line.strip().startswith("if:")],
                         ["if: matrix.part == 'gpu'"])
        self.assertLess(
            _ci_step_index(native_tools, "Verify lavapipe and run GPU capture selftest"),
            _ci_step_index(native_tools, step_name),
        )
        makefile = read_makefile(ROOT)
        self.assertIn(
            "gpu-coherence-selftest: $(GPU_COHERENCE_BIN)\n"
            "\t$(NK_REQUIRE_POSIX_SHELL)\n\t@: > \"$(GPU_COHERENCE_SKIPS)\"\n\t$(GPU_COHERENCE_RUN)\n",
            makefile,
        )
        # A leg the device refuses (the interlock, supersampling, the twin) prints a SKIP line and exits 0, so
        # the exit status cannot tell it from a PASS: every leg runs through GPU_COHERENCE_RUN, which keeps its
        # SKIP lines, and the recipe's last line names them (or says every leg ran).
        recipe = makefile.split("gpu-coherence-selftest: $(GPU_COHERENCE_BIN)\n", 1)[1].split("\n\n", 1)[0]
        self.assertNotRegex(recipe, r"(?m)^\t\$\(GPU_COHERENCE_BIN\) ", "a leg bypasses GPU_COHERENCE_RUN")
        self.assertIn('grep -a "gpu coherence selftest: SKIP"', makefile)
        last = recipe.rstrip("\n").rsplit("\n\t@if ", 1)[1]
        self.assertIn('[ -s "$(GPU_COHERENCE_SKIPS)" ]', last)
        self.assertIn('echo "SKIP gpu-coherence-selftest: ', last)
        self.assertIn('echo "PASS gpu-coherence-selftest: every leg ran its path', last)
        docs = (ROOT / "docs" / "CI.md").read_text(encoding="utf-8")
        self.assertIn("`gpu-coherence-selftest`", docs)
        # The recipe turns these exits 77 into SKIP lines and carries on with status 0.
        self.assertIn('echo "SKIP gpu-coherence-selftest gpu-timestamps (exit 77', makefile)
        self.assertIn('echo "SKIP gpu-coherence-selftest twin gpu-timestamps (exit 77', makefile)
        self.assertIn("ge-first-bad-draw-selftest GE_FBD_SKIP_STATUS=0", makefile)
        self.assertIn("a device that refuses the interlock prints a SKIP line", makefile)
        lines = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8").splitlines()
        at = lines.index(f"      - name: {step_name}")
        start = at
        while lines[start - 1].lstrip().startswith("#"):
            start -= 1
        comment = " ".join(line.strip().lstrip("#").strip() for line in lines[start:at])
        flat_docs = " ".join(docs.split())
        for where, text in (("ci.yml comment", comment), ("docs/CI.md", flat_docs)):
            with self.subTest(where=where):
                self.assertNotIn("an exit 77 skip fails the step like the capture selftest's", text)
                self.assertNotIn("blend cases against the software GE, where an exit 77 skip also fails", text)
                for named in ("gpu-timestamps", "interlock", "ge-first-bad-draw-selftest"):
                    self.assertIn(named, text)

    def test_gpu_coherence_step_fails_unless_the_submit_batch_twin_leg_passes(self) -> None:
        """#3993: the --twin native --scale 4 submit-batch leg prints a SKIP line and exits 0 when the device
        refuses the host twin (or the twin is not running), and then checks none of the twin's passes. The
        step failed only on a dst-read mutant's SKIP, so on such a device it stayed green. Hosted lavapipe
        provides the twin, so the step now requires the leg's own PASS line, which the selftest prints
        only after the twin recorded ops in the case; failing on the SKIP sentence alone would pass a log
        with no twin line at all (review of #5210). The step runs here with the make run replaced by a
        log of each kind."""
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        step = _named_step("\n".join(_ci_job_blocks()["native_tools"]), "Run GPU coherence selftest on lavapipe")
        # xvfb-run stands for the whole make run: it prints the log the case names.
        script = 'xvfb-run() { cat "$NK_TEST_MAKE_LOG"; }\n' + _step_script(step)
        twin_pass = "gpu coherence selftest: PASS submit-batch twin=on twin_ops=201 scale=4\n"
        # The SKIP kinds the recipe passes with status 0 and the step keeps green (docs/CI.md).
        passed = ("SKIP gpu-coherence-selftest gpu-timestamps (exit 77: the GE queue has no timestamp queries)\n"
                  "gpu coherence selftest: SKIP gpu-timestamps (the GE queue has no timestamp queries)\n")
        refused = ("gpu coherence selftest: SKIP submit-batch: the host twin was requested (SR_GPU_TWIN_COLOR=native) "
                   "but this device refused it; the twin's passes are not checked\n")
        not_running = refused.replace("this device refused it", "it is not running")
        cases = {
            "the twin leg ran": (twin_pass + passed, 0, ""),
            "the device refused the twin": (refused + passed, 1, "the submit-batch twin leg skipped on lavapipe"),
            "the twin is not running": (not_running, 1, "the submit-batch twin leg skipped on lavapipe"),
            "a dst-read mutant skipped": (twin_pass + "dst-read mutant 4: SKIP (exit 77)\n", 1,
                                          "its kill was not proven"),
            "no twin line at all": (passed, 1, "no submit-batch PASS line with the host twin on"),
            "the twin recorded no op": (twin_pass.replace("twin_ops=201", "twin_ops=0") + passed, 1,
                                        "no submit-batch PASS line with the host twin on"),
            "the twin ran at another scale": (twin_pass.replace("scale=4", "scale=1") + passed, 1,
                                              "no submit-batch PASS line with the host twin on"),
            "the line is not at the start": ("make: " + twin_pass + passed, 1,
                                             "no submit-batch PASS line with the host twin on"),
        }
        # The scale the step requires is the one the recipe runs the twin leg at.
        recipe = (ROOT / "mk" / "selftests.mk").read_text(encoding="utf-8")
        self.assertIn("$(GPU_COHERENCE_RUN) --validation --twin native --scale 4 --case submit-batch\n", recipe)
        for name, (log, status, message) in cases.items():
            with self.subTest(case=name), tempfile.TemporaryDirectory(prefix="gpu coherence ") as tmp:
                make_log = Path(tmp) / "make.log"
                make_log.write_text(log, encoding="utf-8")
                env = {**os.environ, "RUNNER_TEMP": _bash_path(tmp), "NK_LAVAPIPE_ICD": "/icd.json",
                       "NK_TEST_MAKE_LOG": _bash_path(make_log)}
                done = subprocess.run([bash, "--noprofile", "--norc", "-e", "-c", script], env=env,
                                      capture_output=True, text=True, timeout=60)
                self.assertEqual(done.returncode, status, done.stdout + done.stderr)
                self.assertIn(message, done.stderr)

    def test_lavapipe_is_found_once_per_job_and_every_vulkan_step_selects_it(self) -> None:
        """The find / fail-if-missing / export block was pasted into seven steps.

        One setup step per job finds the ICD the apt step installed, fails the job if it is
        missing and records the path; each Vulkan step exports VK_ICD_FILENAMES from it, so no
        other step's Vulkan loader sees a changed environment, and an unset value fails the step.
        """
        select = "Select the lavapipe Vulkan ICD"
        blocks = _ci_job_blocks()
        for job in ("native_tools", "c_coverage"):
            with self.subTest(job=job):
                block = blocks[job]
                self.assertEqual("\n".join(block).count("-name 'lvp_icd*.json'"), 1,
                                 f"{job} must find the lavapipe ICD in one step")
                step = _uncommented("\n".join(_ci_step(block, select) or []))
                self.assertIn("set -euo pipefail", step)
                self.assertIn(
                    "lvp_icd=\"$(find /usr/share/vulkan/icd.d -maxdepth 1 -type f -name 'lvp_icd*.json' "
                    "-print -quit)\"", step)
                self.assertIn("mesa-vulkan-drivers did not install a lavapipe ICD", step)
                self.assertIn('echo "NK_LAVAPIPE_ICD=$lvp_icd" >> "$GITHUB_ENV"', step)
                self.assertNotIn("if:", step)
                names = [line.strip()[len("- name: "):] for line in block
                         if line.startswith("      - name: ")]
                vulkan = [name for name in names
                          if "VK_ICD_FILENAMES" in _uncommented("\n".join(_ci_step(block, name) or []))]
                self.assertTrue(vulkan, f"{job} runs no Vulkan step")
                for name in vulkan:
                    text = _uncommented("\n".join(_ci_step(block, name) or []))
                    self.assertIn('export VK_ICD_FILENAMES="$NK_LAVAPIPE_ICD"', text, name)
                    self.assertIn("set -euo pipefail", text, name)
                    self.assertLess(_ci_step_index(block, select), _ci_step_index(block, name), name)

    def test_fsr3_pass_selftest_runs_on_lavapipe_and_a_skip_fails(self) -> None:
        """The FSR 3 passes run under the validation layer on lavapipe; a skip must not pass."""
        native_tools = _ci_job_blocks()["native_tools"]
        step = _ci_step(native_tools, "Run the FSR 3 pass selftest on lavapipe")
        self.assertIsNotNone(step, "native_tools must run fsr3-pass-selftest")
        assert step is not None
        text = "\n".join(step)
        self.assertIn("set -euo pipefail", text)
        self.assertIn('export VK_ICD_FILENAMES="$NK_LAVAPIPE_ICD"', text)
        self.assertRegex(text, r"(?m)^\s+NK_UI_VK_REQUIRE=1 make CC=gcc fsr3-pass-selftest$")
        self.assertNotIn("continue-on-error", text)

    def test_fsr3_fg_refusal_runs_on_lavapipe_and_a_skip_fails(self) -> None:
        """Frame generation's device refusal (G-R) runs on lavapipe, which it refuses; a skip must not pass."""
        native_tools = _ci_job_blocks()["native_tools"]
        step = _ci_step(native_tools, "Run the FSR 3 frame generation refusal on lavapipe")
        self.assertIsNotNone(step, "native_tools must run fsr3-fg-pass-selftest's G-R")
        assert step is not None
        text = "\n".join(step)
        self.assertIn("set -euo pipefail", text)
        self.assertIn('export VK_ICD_FILENAMES="$NK_LAVAPIPE_ICD"', text)
        self.assertRegex(
            text, r'(?m)^\s+NK_UI_VK_REQUIRE=1 make CC=gcc fsr3-fg-pass-selftest FSR3FG_PASS_ARGS="--cell G-R"$')
        self.assertNotIn("continue-on-error", text)
        self.assertEqual([line.strip() for line in step if line.strip().startswith("if:")],
                         ["if: matrix.part == 'gpu'"])

    def test_gpu_ace_mip_chain_and_their_mutants_run_on_lavapipe_and_a_skip_fails(self) -> None:
        """gpu-ace-selftest, gpu-mips-selftest and five mutant gates were reachable only by hand."""
        native_tools = _ci_job_blocks()["native_tools"]
        step = _ci_step(native_tools, _GPU_ACE_MIPS_STEP)
        self.assertIsNotNone(step, "native_tools must run the Ace and mip chain selftests")
        assert step is not None
        text = "\n".join(step)
        self.assertIn("set -euo pipefail", text)
        # The job's "Select the lavapipe Vulkan ICD" step found the ICD and recorded it.
        self.assertIn('export VK_ICD_FILENAMES="$NK_LAVAPIPE_ICD"', text)
        self.assertIn('xvfb-run -a -s "-screen 0 1280x800x24 -noreset" env SDL_VIDEODRIVER=x11', text)
        for target in ("gpu-ace-selftest", "gpu-mips-selftest", "gpu-mips-mutant", "tex-scale-gate-mutant",
                       "gpu-coherence-selftest-movie-mutant"):
            with self.subTest(target=target):
                self.assertRegex(text, rf"(?m)^\s+make CC=gcc [^\n]*\b{re.escape(target)}\b")
        # Each prints a SKIP line and exits 0 without a device; that must fail here.
        self.assertIn("""if grep -q '^SKIP ' "$RUNNER_TEMP/gpu-ace-mips.log"; then""", text)
        self.assertNotIn("continue-on-error", text)
        self.assertEqual([line.strip() for line in step if line.strip().startswith("if:")],
                         ["if: matrix.part == 'gpu'"])
        twin = _ci_step(native_tools, _GPU_TWIN_MUTANTS_STEP)
        self.assertIsNotNone(twin, "native_tools must run gpu-coherence-twin-mutants")
        assert twin is not None
        twin_text = "\n".join(twin)
        self.assertRegex(twin_text, r"(?m)^\s+make CC=gcc gpu-coherence-twin-mutants$")
        self.assertNotIn("continue-on-error", twin_text)
        self.assertEqual([line.strip() for line in twin if line.strip().startswith("if:")],
                         ["if: matrix.part == 'gpu'" + _NIGHTLY_ONLY_SUFFIX])

    def test_sdl3_skips_in_native_core_tests_fail_where_sdl3_is_required(self) -> None:
        """native_tools installs the pinned SDL3; a build discovery that misses it must not pass.

        tex-scale-selftest printed SKIP and exited 0 when discovery found no SDL3, so
        native-core-tests passed with it never run. NK_REQUIRE_SDL3=1 turns that SKIP into a
        failure, and the hosted SDL3 leg sets it.
        """
        native_tools = _ci_job_blocks()["native_tools"]
        step = "\n".join(_ci_step(
            native_tools,
            "Run native core test suite (hostile parsers, catalog, launch resolution, POSIX process)") or [])
        self.assertIn('run: NK_REQUIRE_SDL3=1 make -j"$(nproc)" CC=gcc native-core-tests', step)
        make = shutil.which("mingw32-make") or shutil.which("make")
        if not make:
            self.skipTest("GNU Make is required for the behavioural check")
        sh_env = _posix_sh_env()
        if sh_env is None:
            self.skipTest("POSIX_SH_MISSING: no POSIX sh on PATH or in the Git for Windows install; "
                          "the tex-scale-selftest recipe needs one (docs/SETUP.md PATH order)")
        with tempfile.TemporaryDirectory() as tmp:
            build_root = Path(tmp) / "build"
            base = [make, "--no-print-directory", "tex-scale-selftest", "SDL3_PROVIDER=none",
                    f"BUILD_ROOT={build_root.as_posix()}", f"BUILD_DIR={(build_root / 'sdl3').as_posix()}"]
            optional = subprocess.run(base, cwd=ROOT, capture_output=True, text=True, timeout=300,
                                      env=sh_env)
            self.assertEqual(optional.returncode, 0, optional.stdout + optional.stderr)
            self.assertIn("SKIP tex-scale-selftest (SDL3 not found by build discovery)", optional.stdout)
            required = subprocess.run(base + ["NK_REQUIRE_SDL3=1"], cwd=ROOT, capture_output=True,
                                      text=True, timeout=300, env=sh_env)
            self.assertNotEqual(required.returncode, 0, required.stdout + required.stderr)
            self.assertIn("FAIL tex-scale-selftest (SDL3 not found by build discovery, but NK_REQUIRE_SDL3=1 "
                          "requires it)", required.stdout)
        recipe = read_makefile(ROOT)
        start = recipe.index("\nnk-ui-focus-selftest:")
        focus = recipe[start:recipe.index("\n\n", start)]
        self.assertIn('if [ "$$rc" = 77 ] && [ "$(NK_REQUIRE_SDL3)" = 1 ]; then', focus)

    def test_gpu_mutant_targets_fail_on_a_no_device_skip(self) -> None:
        """A mutant target that skips for want of a device fails with 77; it never counts as killed.

        The snapshot-path mutants need nothing but a device, so their exit-77 branch must leave
        the loop with that status, and the comments must say what such a host gets.
        """
        makefile = read_makefile(ROOT)
        for target in ("gpu-coherence-pcache-mutant", "gpu-coherence-selftest-snapbar-mutants",
                       "gpu-coherence-twin-mutants", "gpu-coherence-selftest-movie-mutant",
                       "gpu-stencil-once-mutants", "gpu-logic-op-mutants"):
            with self.subTest(target=target):
                start = makefile.index(f"\n{target}:")
                recipe = makefile[start:makefile.index("\n\n", start)]
                skips = [line for line in recipe.splitlines() if "-eq 77" in line]
                self.assertTrue(skips, target)
                for line in skips:
                    self.assertIn("SKIP", line)
                    self.assertIn("exit 77", line)
                    self.assertNotIn("continue", line)
                comment_start = makefile.rindex("\n\n", 0, start)
                comment = makefile[comment_start:start]
                self.assertNotIn("is a SKIP", comment)
                self.assertIn("fails the target with status", comment)
        # The destination-read mutants skip an interlock leg on a device without the interlock;
        # mutant 4 runs on the snapshot path, so for it exit 77 can only mean no device.
        start = makefile.index("\ngpu-dst-read-mutants:")
        recipe = makefile[start:makefile.index("\n\n", start)]
        self.assertIn('if test $$result -eq 77 && test $$m -eq 4; then echo "dst-read mutant 4: SKIP '
                      '(no Vulkan device)"; exit 77; fi; ', recipe)
        fbd = makefile[makefile.index("\nGE_FBD_DIR = "):makefile.index("\nGE_FBD_SKIP_STATUS ?= 77\n")]
        self.assertNotIn("not a make error", fbd)

    def test_fsr3_shaders_are_reproduced_with_the_pinned_linux_dxc(self) -> None:
        """The hosted job downloads the DXC release shader_embed.py pins, checks its SHA-256, and
        runs the tool itself, so a SKIP (exit 77, any other DXC) fails the step."""
        sys.path.insert(0, str(ROOT / "tools"))
        import shader_embed
        release = shader_embed.DXC_RELEASE
        native_tools = _ci_job_blocks()["native_tools"]
        step = _ci_step(native_tools, "Reproduce the FSR 3 shaders with the pinned DXC")
        self.assertIsNotNone(step, "native_tools must reproduce the FSR 3 shaders")
        assert step is not None
        text = "\n".join(step)
        self.assertIn("set -euo pipefail", text)
        url = ("https://github.com/microsoft/DirectXShaderCompiler/releases/download/"
               f"{release['tag']}/{release['linux_archive']}")
        self.assertIn(url, text)
        self.assertIn(f"printf '%s  %s\\n' {release['linux_sha256']} \"$archive\"", text)
        self.assertIn("sha256sum --check --strict", text)
        self.assertLess(text.index("sha256sum --check --strict"), text.index("tar -xzf"))
        self.assertNotIn("make ", text, "make maps exit 77 to a SKIP line; the step must see it")
        self.assertNotIn("continue-on-error", text)
        self.assertEqual([line.strip() for line in step if line.strip().startswith("if:")],
                         ["if: matrix.part == 'gpu'"])

    def test_glsl_shaders_are_reproduced_with_the_pinned_linux_glslc(self) -> None:
        """The hosted job downloads the Vulkan SDK archive shader_embed.py pins, checks its SHA-256
        before it unpacks only glslc, and runs the tool itself, so a SKIP (exit 77, any other
        glslc) fails the step."""
        sys.path.insert(0, str(ROOT / "tools"))
        import shader_embed
        release = shader_embed.GLSLC_RELEASE
        self.assertTrue(release["linux_url"].startswith("https://sdk.lunarg.com/"))
        self.assertIn(f"/{release['sdk']}/", release["linux_url"])
        self.assertTrue(release["linux_member"].startswith(f"{release['sdk']}/"))
        self.assertRegex(release["linux_sha256"], r"^[0-9a-f]{64}$")
        step = _ci_step(_ci_job_blocks()["native_tools"], "Reproduce the GLSL shaders with the pinned glslc")
        self.assertIsNotNone(step, "native_tools must reproduce the GLSL shaders")
        assert step is not None
        text = "\n".join(step)
        self.assertIn("set -euo pipefail", text)
        self.assertIn(release["linux_url"], text)
        self.assertIn(f"printf '%s  %s\\n' {release['linux_sha256']} \"$archive\"", text)
        self.assertIn("sha256sum --check --strict", text)
        unpack = f'tar -xJf "$archive" -C "$sdk_dir" {release["linux_member"]}'
        self.assertIn(unpack, text)
        self.assertLess(text.index("sha256sum --check --strict"), text.index(unpack))
        for shader_set in ("psp", "ui"):
            self.assertIn(f"python tools/shader_embed.py verify --shader-set {shader_set} --recompile "
                          f'--glslc "$sdk_dir/{release["linux_member"]}"', text)
        self.assertNotIn("make ", text, "make maps exit 77 to a SKIP line; the step must see it")
        self.assertNotIn("continue-on-error", text)
        self.assertEqual([line.strip() for line in step if line.strip().startswith("if:")],
                         ["if: matrix.part == 'gpu'"])

    def test_parser_fuzzers_run_under_the_sanitizers_at_a_fixed_depth(self) -> None:
        """F-6cc53528: native_tools runs make fuzz-parsers, whose build off Windows adds ASan and
        UBSan with recovery off, at a fixed iteration count over the harness's fixed seed."""
        step = _ci_step(_ci_job_blocks()["native_tools"], "Run the parser mutation fuzzers under ASan and UBSan")
        self.assertIsNotNone(step, "native_tools must run the parser fuzzers under the sanitizers")
        assert step is not None
        text = "\n".join(step)
        self.assertRegex(text, r'(?m)^ {8}run: make CC=gcc BUILD_ROOT="\$RUNNER_TEMP/fuzz-parsers-build" '
                               r"FUZZ_ITERS=[1-9][0-9]* fuzz-parsers$")
        self.assertNotIn("continue-on-error", text)
        self.assertEqual([line.strip() for line in step if line.strip().startswith("if:")],
                         ["if: matrix.part == 'core'"])
        recipe = (ROOT / "mk" / "native_ui_tests.mk").read_text(encoding="utf-8")
        self.assertIn("else\nFUZZ_SAN_FLAGS := -fsanitize=address,undefined -fno-sanitize-recover=all\nendif",
                      recipe)
        fuzz = recipe[recipe.index("\nfuzz-parsers:\n"):]
        self.assertIn("$(FUZZ_SAN_FLAGS)", fuzz.split("\n\n", 1)[0])
        harness = (ROOT / "tests" / "native" / "test_fuzz_parsers.c").read_text(encoding="utf-8")
        self.assertIn("static uint64_t s_rng_state = 0x5EEDF007CAFE1234ULL;", harness)

    def test_parser_selftests_run_under_clang_ubsan_trap_mode(self) -> None:
        """#3523: native_tools runs the parser selftests under clang UBSan in trap mode so
        pointer-overflow on NULL + 0 (not trapped by gcc UBSan) is caught in CI."""
        native_tools = _ci_job_blocks()["native_tools"]
        deps = _ci_step(native_tools, "Key the native apt packages")
        self.assertIsNotNone(deps)
        assert deps is not None
        self.assertRegex("\n".join(deps), r"\bclang\b")
        step = _ci_step(native_tools, "Run the parser selftests under clang UBSan (trap mode)")
        self.assertIsNotNone(step, "native_tools must run the parser selftests under clang UBSan")
        assert step is not None
        text = "\n".join(step)
        self.assertIn("make CC=clang", text)
        self.assertIn('BUILD_ROOT="$RUNNER_TEMP/fuzz-parsers-clang-ubsan-build"', text)
        self.assertIn('FUZZ_SAN_FLAGS="-fsanitize=undefined -fsanitize-trap=all"', text)
        self.assertIn('DISC_EXPAND_UBSAN_FLAGS="-fsanitize=undefined -fsanitize-trap=all"', text)
        self.assertRegex(text, r"\bFUZZ_ITERS=[1-9][0-9]*\b")
        self.assertRegex(text, r"\bfuzz-parsers\b")
        self.assertNotIn("continue-on-error", text)
        self.assertEqual([line.strip() for line in step if line.strip().startswith("if:")],
                         ["if: matrix.part == 'core'"])

    def test_ffmpeg_h264_media_selftest_is_wired_in_linux_ci(self) -> None:
        """The vendored H.264 subset must build and execute its real media fixture in CI.

        H264_FFMPEG=1 builds src/rt/h264_ffmpeg_sub (#283), so the job must not install a system
        libavcodec that the build could pick up instead.
        """
        native_tools = _ci_job_blocks()["native_tools"]
        self.assertIn(f"    runs-on: {SELF_HOSTED_RUNS_ON}", "\n".join(native_tools))
        step_name = "Build and run the vendored FFmpeg H.264 media selftest"
        dependencies = _ci_step(native_tools, "Install native test dependencies")
        ffmpeg_test = _ci_step(native_tools, step_name)
        self.assertIsNotNone(dependencies)
        self.assertIsNotNone(ffmpeg_test)
        assert dependencies is not None and ffmpeg_test is not None
        dependency_text = "\n".join(dependencies)
        self.assertNotIn("libavcodec-dev", dependency_text)
        self.assertNotIn("libavutil-dev", dependency_text)
        test_text = "\n".join(ffmpeg_test)
        self.assertIn("H264_FFMPEG=1 BUILD_ROOT=\"$RUNNER_TEMP/ffmpeg-h264-build\"", test_text)
        self.assertIn("psmf-media-selftest", test_text)
        self.assertLess(
            _ci_step_index(native_tools, "Install the pinned SDL3 into the Linux prefix"),
            _ci_step_index(native_tools, step_name),
        )

    def test_hle_thread_selftest_runs_on_linux_and_windows(self) -> None:
        """The production-HLE suite links src/rt/hle.c, so it is hle.c's behavioural gate.

        Linux runs the POSIX arms of hle.c's host seams and Windows the Win32 arms; built on
        Windows alone, the Linux arms had no behavioural coverage beyond compiling (#306).
        """
        jobs = _ci_job_blocks()
        native_tools = jobs["native_tools"]
        step_name = "Build and run HLE thread selftest (links SDL3)"
        step = _ci_step(native_tools, step_name)
        self.assertIsNotNone(step, "native_tools must build and run hle-thread-selftest")
        assert step is not None
        text = "\n".join(step)
        self.assertRegex(text, r"(?m)^\s+run: make CC=gcc -j\d+ hle-thread-selftest$")
        self.assertNotIn("continue-on-error", text)
        # Its only condition is the native_tools part that runs it; nothing can skip it there.
        self.assertEqual([line.strip() for line in step if line.strip().startswith("if:")],
                         ["if: matrix.part == 'translation'"])
        self.assertLess(
            _ci_step_index(native_tools, "Install the pinned SDL3 into the Linux prefix"),
            _ci_step_index(native_tools, step_name),
        )
        windows = _ci_step(jobs["windows_runtime"], "Build and run HLE thread selftest")
        self.assertIsNotNone(windows, "the Windows selftests part must keep hle-thread-selftest")
        assert windows is not None
        self.assertIn("hle-thread-selftest", "\n".join(windows))
        # GNU ld has no --no-insert-timestamp: the link names the per-host reproducible flag.
        makefile = read_makefile(ROOT)
        start = makefile.index("\nHLE_THREAD_SELFTEST_LINK =")
        recipe = makefile[start:makefile.index("\nhle-thread-selftest:", start)]
        self.assertIn("$(REPRODUCIBLE_LINK_FLAG)", recipe)
        self.assertNotIn("--no-insert-timestamp", recipe)

    def test_hle_title_selftest_runs_on_linux(self) -> None:
        """The title-configured production-HLE harness passes on Linux and ran on no hosted job (#306)."""
        native_tools = _ci_job_blocks()["native_tools"]
        step_name = "Run Linux title-configured HLE selftests"
        step = _ci_step(native_tools, step_name)
        self.assertIsNotNone(step, "native_tools must run hle-title-selftest")
        assert step is not None
        text = "\n".join(step)
        self.assertRegex(text, r"(?m)^\s+run: make CC=gcc -j\d+ hle-title-selftest$")
        self.assertNotIn("continue-on-error", text)
        # Its only condition is the native_tools part that runs it; nothing can skip it there.
        self.assertEqual([line.strip() for line in step if line.strip().startswith("if:")],
                         ["if: matrix.part == 'translation'"])
        self.assertLess(
            _ci_step_index(native_tools, "Install the pinned SDL3 into the Linux prefix"),
            _ci_step_index(native_tools, step_name),
        )

    def test_failed_linux_showcase_smoke_uploads_its_runtime_log(self) -> None:
        """A failed smoke names runtime.log; the run must keep it to diagnose a flake."""
        native_tools = _ci_job_blocks()["native_tools"]
        smoke = _ci_step(native_tools, "Build and run the Linux showcase headlessly")
        upload = _ci_step(native_tools, "Upload the Linux showcase smoke evidence on failure")
        self.assertIsNotNone(smoke)
        self.assertIsNotNone(upload)
        assert smoke is not None and upload is not None
        self.assertIn("id: showcase", "\n".join(smoke))
        self.assertLess(
            _ci_step_index(native_tools, "Build and run the Linux showcase headlessly"),
            _ci_step_index(native_tools, "Upload the Linux showcase smoke evidence on failure"),
        )
        text = "\n".join(upload)
        self.assertIn("if: failure() && steps.showcase.outcome == 'failure'", text)
        self.assertRegex(text, r"uses: actions/upload-artifact@[0-9a-f]{40} # v\d")
        self.assertIn("${{ runner.temp }}/showcase-build/smoke/", text)
        self.assertIn("${{ runner.temp }}/showcase-demo/packages/*/snap_f*.ppm", text)

    def test_linux_cmake_player_gate_reuses_pinned_sdl_and_is_required(self) -> None:
        ci = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")
        native_start = ci.index("  native_tools:\n")
        native_end = ci.index("\n  windows_runtime:\n", native_start)
        native_tools = ci[native_start:native_end]

        self.assertIn("Configure, build, and test CMake Linux player", native_tools)
        self.assertIn("Build and run the Linux showcase headlessly", native_tools)
        self.assertIn("Smoke the CMake Linux player headlessly", native_tools)
        sdl_step = native_tools.index("Build pinned SDL3 for headless Linux runtime")
        player_step = native_tools.index("Configure, build, and test CMake Linux player")
        showcase_step = native_tools.index("Build and run the Linux showcase headlessly")
        stage_step = native_tools.index("Smoke the CMake Linux player headlessly")
        self.assertLess(sdl_step, player_step)
        self.assertLess(showcase_step, stage_step)
        self.assertIn("-DBUILD_PLAYER=ON", native_tools)
        self.assertIn('cmake --build "$player_build" --parallel "$(nproc)"', native_tools)
        self.assertIn('ctest --test-dir "$player_build" --output-on-failure', native_tools)
        self.assertIn('"$player_build/nakagawa_player" --help', native_tools)
        self.assertIn('grep -Fq "Usage: nakagawa_player"', native_tools)
        self.assertIn("showcase-scene-v1/TEST00007.iso", native_tools)
        self.assertIn("timeout 60s", native_tools)
        self.assertIn('"$player_build/nakagawa_player" "--iso=$iso" --stage-only', native_tools)
        self.assertIn('grep -Fq "STAGING_RESULT status=PASS"', native_tools)
        # The stage run must redirect all four XDG roots under RUNNER_TEMP, so it never
        # writes config, cache or state under the runner's HOME.
        stage_lines = _ci_step(native_tools.splitlines(), "Smoke the CMake Linux player headlessly")
        self.assertIsNotNone(stage_lines, "Smoke the CMake Linux player headlessly is not pinned")
        assert stage_lines is not None
        stage_text = "\n".join(stage_lines)
        invocation = stage_text[
            stage_text.index("stage_output=$(") : stage_text.index("--stage-only)") + len("--stage-only)")
        ]
        for assignment in (
            'XDG_DATA_HOME="$RUNNER_TEMP/player-smoke-data"',
            'XDG_CONFIG_HOME="$RUNNER_TEMP/player-smoke-config"',
            'XDG_CACHE_HOME="$RUNNER_TEMP/player-smoke-cache"',
            'XDG_STATE_HOME="$RUNNER_TEMP/player-smoke-state"',
        ):
            self.assertIn(assignment, invocation)
        self.assertIn("SDL3_VERSION=3.4.22", native_tools)
        self.assertIn("SDL3_COMMIT=4efb4a0d95e8187a77f2574d197e6843e483c5bf", native_tools)

        required_start = ci.index("  ci_required:\n")
        required_job = ci[required_start:]
        self.assertIn("needs: [classify, hygiene, public_export, guest_fixtures, python_tools, native_tools, android_build, windows_runtime, windows_installer]", required_job)
        self.assertIn("PUBLIC_EXPORT_RESULT: ${{ needs.public_export.result }}", required_job)
        self.assertIn("NATIVE_RESULT: ${{ needs.native_tools.result }}", required_job)
        self.assertIn("RUN_NATIVE: ${{ needs.classify.outputs.run_native }}", required_job)
        required = (ROOT / "tools" / "ci_required.py").read_text(encoding="utf-8")
        self.assertIn('(\"native-tools\", \"NATIVE_RESULT\", \"RUN_NATIVE\")', required)

    def test_xb_parser_cmake_target_includes_runtime_headers(self) -> None:
        cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        target = cmake.split("add_executable(test_xb_parser", 1)[1].split(
            "add_test(NAME xb_parser_test", 1
        )[0]
        self.assertIn("${CMAKE_CURRENT_SOURCE_DIR}/src/rt", target)
        self.assertIn("src/rt/archive_vfs.c", target)

    def test_public_safe_define_agrees_between_cmake_and_makefile(self) -> None:
        """SR_PUBLIC_SAFE marks the public-backend build in both build files.

        The Makefile selects only the public backends, defines the macro for every object,
        refuses the retired PUBLIC_SAFE=0 mode, and names none of the private backends that mode
        compiled. Every CMake target that compiles a public backend must define the macro, and no
        CMake target may compile a private backend. This test does not cover the guarded code
        itself: src/rt/driver.c and src/rt/gui.c are in no CMake target.
        """
        makefile = read_makefile(ROOT)
        block = _makefile_backend_block(makefile)
        self.assertIn("ifneq ($(PUBLIC_SAFE),1)\n$(error PUBLIC_SAFE=0 was retired", block)
        public_backends = {
            path
            for rhs in re.findall(r"(?m)^\w+_BACKEND_SRC := (.+)$", block)
            for path in rhs.split()
        }
        self.assertEqual(public_backends, {
            "src/rt/pgf_public.c", "src/rt/pgd.c",
            "src/rt/iso_public.c", "src/rt/iso_dir_walk.c", "src/rt/iso_mods.c", "src/rt/audio_sdl3.c",
        })
        private_backends = set(RETIRED_PRIVATE_BACKENDS)
        for path in sorted(private_backends):
            with self.subTest(makefile_names=path):
                self.assertNotRegex(makefile, rf"(?<![\w/]){re.escape(path)}(?![\w.])")

        sources, definitions = _cmake_sources_and_definitions()
        public_targets = {target: files & public_backends
                          for target, files in sources.items() if files & public_backends}
        self.assertTrue(public_targets,
                        "CMakeLists.txt compiles no public backend; the reader or the build changed")
        for target, files in sorted(public_targets.items()):
            with self.subTest(target=target):
                self.assertIn("SR_PUBLIC_SAFE", definitions.get(target, set()),
                              f"{target} compiles {sorted(files)} without SR_PUBLIC_SAFE")
        for target, files in sorted(sources.items()):
            with self.subTest(target=target):
                self.assertFalse(files & private_backends,
                                 f"{target} compiles a private backend, and CMake has no private arm")

    def test_cmake_ctest_creates_its_binary_tree_scratch_directory(self) -> None:
        cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn(
            'file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/build")', cmake
        )
        # The test runs from the source tree (it reads a source-relative
        # fixture) but writes its scratch files into the binary tree, so an
        # out-of-source build never depends on <source>/build existing.
        self.assertIn("set_tests_properties(player_state_test PROPERTIES", cmake)
        self.assertIn("WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}", cmake)
        self.assertIn(
            'ENVIRONMENT "NK_TEST_SCRATCH_DIR=${CMAKE_CURRENT_BINARY_DIR}/build"', cmake
        )
        state_test = (ROOT / "tests" / "native" / "test_player_state.c").read_text(
            encoding="utf-8")
        self.assertIn('getenv("NK_TEST_SCRATCH_DIR")', state_test)
        self.assertNotIn('"build/test_launch_global_profile.json"', state_test)

    def test_sdl3_pin_is_consistent_across_ci_cmake_and_docs(self) -> None:
        ci = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")
        version = re.search(r"^\s*SDL3_VERSION=(\d+\.\d+\.\d+)$", ci, re.MULTILINE)
        commit = re.search(r"^\s*SDL3_COMMIT=([0-9a-f]{40})$", ci, re.MULTILINE)
        self.assertIsNotNone(version, "ci.yml must name the pinned SDL3 version")
        self.assertIsNotNone(commit, "ci.yml must pin SDL3 to a full commit id")
        pinned = _matched(version).group(1)
        self.assertIn('test "$(pkg-config --modversion sdl3)" = "$SDL3_VERSION"', ci)

        cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        archive = _matched(re.search(
            r'URL "https://github\.com/libsdl-org/SDL/releases/download/release-'
            r'(\d+\.\d+\.\d+)/SDL3-(\d+\.\d+\.\d+)\.tar\.gz"\s+URL_HASH SHA256=([0-9a-f]{64})\b',
            cmake,
        ))
        self.assertEqual({archive.group(1), archive.group(2)}, {pinned})
        # Digest published by libsdl-org for the release-3.4.22 SDL3 source tarball.
        self.assertEqual(
            archive.group(3), "60311d7eb782ba4db8dcf29c01c25e04071973a464a31dd96016dcdbe3ec9427",
            "CMake SDL3 bootstrap must use the official release archive digest",
        )
        self.assertIn(f"pinned official release SDL3 {pinned}", cmake)

        for doc in ("CI.md", "SETUP.md", "LINUX_DEVELOPMENT.md"):
            text = (ROOT / "docs" / doc).read_text(encoding="utf-8")
            with self.subTest(doc=doc):
                named = set(re.findall(r"SDL3 (\d+\.\d+\.\d+)|pinned (\d+\.\d+\.\d+)", text))
                versions = {v for pair in named for v in pair if v}
                self.assertTrue(versions, f"docs/{doc} names no SDL3 version")
                self.assertEqual(versions, {pinned})

    def test_linux_sdl3_cache_key_exports_the_pin_and_fails_if_it_cannot_publish(self) -> None:
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)

        jobs = _ci_job_blocks()
        version = "3.4.22"
        commit = "4efb4a0d95e8187a77f2574d197e6843e483c5bf"
        tools = textwrap.dedent("""\
            gcc() { [[ $# == 1 && $1 == -dumpfullversion ]] || return 63; echo 13.3.0; }
            cmake() { [[ $# == 1 && $1 == --version ]] || return 64; echo "cmake version $NK_TEST_CMAKE"; }
        """)
        for job in ("native_tools", "c_coverage"):
            with self.subTest(job=job), tempfile.TemporaryDirectory(prefix="SDL3 cache ") as tmp:
                step = _named_step("\n".join(jobs[job]), "Key the pinned SDL3 install")
                fields = _step_fields(step)
                self.assertNotIn("if", fields)
                self.assertNotIn("continue-on-error", fields)
                # GitHub Actions applies errexit and pipefail only for explicit bash.
                self.assertEqual(fields.get("shell"), "bash")
                shell = [bash, "--noprofile", "--norc", "-eo", "pipefail", "-c"]
                script = tools + _step_script(step)
                github_env = Path(tmp) / "env"
                github_output = Path(tmp) / "output"
                env = dict(os.environ, LC_ALL="C", GITHUB_ENV=_bash_path(github_env),
                           GITHUB_OUTPUT=_bash_path(github_output), NK_APT_PACKAGES="clang cmake",
                           NK_TEST_CMAKE=_pinned_cmake(),
                           RUNNER_TEMP=_bash_path(tmp))
                result = subprocess.run(
                    [*shell, script], cwd=ROOT, env=env,
                    capture_output=True, text=True, timeout=30, check=False,
                )
                self.assertEqual(result.returncode, 0, result.stderr)
                exported = github_env.read_text(encoding="utf-8").splitlines()
                self.assertEqual(exported[:2], [f"SDL3_VERSION={version}", f"SDL3_COMMIT={commit}"])
                self.assertEqual(len(exported), 3)
                recipe = (Path(tmp) / "build-sdl3.sh").read_bytes()
                recipe_hash = hashlib.sha256(b"clang cmake\n" + recipe).hexdigest()[:16]
                published = f"sdl3-v2-{version}-{commit}-gcc13.3.0-cmake{_pinned_cmake()}-{recipe_hash}"
                self.assertEqual(exported[2], f"NK_SDL3_KEY={published}")
                self.assertEqual(github_output.read_text(encoding="utf-8").splitlines(), [f"key={published}"])

                directory = Path(tmp) / "directory"
                directory.mkdir()
                for destination in ("GITHUB_ENV", "GITHUB_OUTPUT"):
                    with self.subTest(unwritable=destination):
                        broken_env = {**env, destination: _bash_path(directory)}
                        result = subprocess.run(
                            [*shell, script], cwd=ROOT, env=broken_env,
                            capture_output=True, text=True, timeout=30, check=False,
                        )
                        self.assertEqual(result.returncode, 1, result.stderr)
                        self.assertIn("Is a directory", result.stderr)

                failed_output = Path(tmp) / "failed-output"
                result = subprocess.run(
                    [*shell, "sha256sum() { return 65; }\n" + script], cwd=ROOT,
                    env={**env, "GITHUB_OUTPUT": _bash_path(failed_output)},
                    capture_output=True, text=True, timeout=30, check=False,
                )
                self.assertEqual(result.returncode, 65, result.stderr)
                self.assertFalse(failed_output.exists(), "a failed recipe hash must not publish a cache key")

    def test_workflow_run_scalar_preserves_comments_and_heredoc_payload(self) -> None:
        job = textwrap.dedent("""\
            steps:
                - name: Verify
                  shell: bash
                  run: |
                      # shell comment
                      cat <<'TEXT'
                      # data, not a YAML comment
                      TEXT
                  env:
                    NAME: value
                - name: Next
                  run: echo separate
        """)
        step = _named_step(job, "Verify")
        self.assertEqual(_step_fields(step)["shell"], "bash")
        self.assertEqual(_step_script(step), "# shell comment\ncat <<'TEXT'\n# data, not a YAML comment\nTEXT\n")

    def test_devcontainer_sdl3_pin_matches_native_ci(self) -> None:
        native_tools = "\n".join(_ci_job_blocks()["native_tools"])
        commit = _matched(re.search(r"^\s*SDL3_COMMIT=([0-9a-f]{40})$", native_tools, re.MULTILINE)).group(1)
        version = _matched(re.search(r"^\s*SDL3_VERSION=(\d+\.\d+\.\d+)$", native_tools, re.MULTILINE)).group(1)
        dockerfile = (ROOT / ".devcontainer" / "Dockerfile").read_text(encoding="utf-8")
        pins = (
            ("commit", r"^\s*&& git -C /opt/SDL fetch --depth 1 origin ([0-9a-f]{40})\s*\\$", commit),
            ("version", r'^\s*&& test "\$\(pkg-config --modversion sdl3\)" = (\d+\.\d+\.\d+)\s*\\$', version),
        )
        for name, pattern, expected in pins:
            with self.subTest(pin=name):
                self.assertEqual(_matched(re.search(pattern, dockerfile, re.MULTILINE)).group(1), expected)

        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        lines = dockerfile.splitlines()
        start = next(i for i, line in enumerate(lines) if line.startswith("RUN git init /opt/SDL "))
        end = next(i for i in range(start, len(lines)) if not lines[i].rstrip().endswith("\\"))
        script = "\n".join([lines[start].removeprefix("RUN "), *lines[start + 1:end + 1]])
        # The RUN block sees only these offline executables; none does system work.
        commands = {
            "git": 'if [ "$1 $2 $3" = "-C /opt/SDL fetch" ]; then exit "$TEST_FETCH_STATUS"; fi\n',
            "cmake": "",
            "ldconfig": "",
            "pkg-config": 'printf "%s\\n" "$TEST_SDL_VERSION"\n',
            "rm": "",
        }
        with tempfile.TemporaryDirectory(prefix="SDL3 Docker ") as tmp:
            root = Path(tmp)
            for name, body in commands.items():
                executable = root / name
                executable.write_text("#!/bin/sh\n" + body, encoding="utf-8", newline="\n")
                executable.chmod(0o700)
            for installed, fetch_status, expected_status in ((version, 0, 0), ("3.4.20", 0, 1),
                                                             (version, 66, 66)):
                with self.subTest(installed=installed, fetch_status=fetch_status):
                    result = subprocess.run(
                        [bash, "--noprofile", "--norc", "--posix", "-c",
                         'export PATH="$SDL_FIXTURE_BIN"\n' + script], cwd=root,
                        env=dict(os.environ, SDL_FIXTURE_BIN=_bash_path(root), BASH_ENV="", ENV="",
                                 TEST_SDL_VERSION=installed, TEST_FETCH_STATUS=str(fetch_status)),
                        capture_output=True, text=True, timeout=30, check=False,
                    )
                    self.assertEqual(result.returncode, expected_status, result.stderr)

    def test_windows_vfpu_ci_uses_pregenerated_public_mode(self) -> None:
        ci = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")
        self.assertIn("VFPU_FUZZ_PREGENERATED=1", ci)
        self.assertNotIn("GAME_ELF=tools/vfpu_words.txt", ci)

    def test_makefile_pregenerated_mode_does_not_require_game_elf(self) -> None:
        makefile = read_makefile(ROOT)
        self.assertIn("VFPU_FUZZ_PREGENERATED ?= 0", makefile)
        self.assertIn("ifeq ($(VFPU_FUZZ_PREGENERATED),1)", makefile)
        self.assertIn("VFPU_FUZZ_TITLE_OBJ :=", makefile)
        self.assertIn("VFPU_FUZZ_CHUNK_OBJS :=", makefile)
        self.assertIn("$(MAKE) VFPU_FUZZ_PREGENERATED=1 vfpu_fuzz_build", makefile)
        self.assertIn("--require-synthetic", makefile)
    def test_synthetic_marker_binds_exact_header_bytes(self) -> None:
        from vfpu_fuzz_gen import require_synthetic_cases, write_synthetic_marker

        with tempfile.TemporaryDirectory(prefix="vfpu_fuzz_marker_") as tmp:
            header = Path(tmp) / "cases.h"
            header.write_bytes(b"source-owned synthetic cases\n")
            write_synthetic_marker(header)
            self.assertTrue(require_synthetic_cases(header))
            header.write_bytes(b"different cases\n")
            self.assertFalse(require_synthetic_cases(header))

    def test_windows_build_job_forwards_the_source_commit(self) -> None:
        """Every Windows build job must state the revision its binaries record.

        The Windows runtime compile gate runs its builds in an MSYS2 shell with
        no git on PATH, so the Makefile cannot resolve a revision there. It used
        to log `process_begin: CreateProcess(NULL, git rev-parse HEAD, ...) failed`
        and build every binary of the job with an EMPTY identity
        (flight recorder ``build.build_id``, issue #532). The job now forwards
        the revision the checkout contains, which actions/checkout resolves to
        ``github.sha``, so a Windows-built binary is identified without needing
        git at all.
        """
        windows_jobs = [
            (f"{name}:", block)
            for name, block in _ci_job_blocks().items()
            if any("runs-on: windows" in line for line in block)
            and any("mingw32-make" in line for line in block)
        ]
        self.assertTrue(windows_jobs, "no Windows job found in ci.yml")
        for name, block in windows_jobs:
            with self.subTest(job=name):
                self.assertTrue(
                    any(line.strip() == "SR_SOURCE_COMMIT: ${{ github.sha }}" for line in block),
                    f"{name} builds on a host with no git on PATH and must forward "
                    "SR_SOURCE_COMMIT explicitly",
                )

    def test_provenance_record_gap_check_is_wired_in_ci_and_make(self) -> None:
        ci = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")
        makefile = read_makefile(ROOT)
        precommit = (ROOT / ".pre-commit-config.yaml").read_text(encoding="utf-8")

        self.assertIn("python tools/provenance_record_gap.py --check", ci)
        self.assertIn("tools/provenance_record_gap.py --check", makefile)
        self.assertIn("python tools/provenance_record_gap.py --check", precommit)

    def test_player_ui_regressions_ci_wiring(self) -> None:
        jobs = _ci_job_blocks()
        for name in ("native_tools", "windows_runtime"):
            self.assertIn(name, jobs, f"ci.yml no longer has a {name} job")

        native_tools = jobs["native_tools"]
        native_step = _ci_step(native_tools, "Run native player UI regressions headlessly")
        self.assertIsNotNone(native_step, "native_tools no longer runs player-ui-regressions")
        self.assertIn(
            "run: make CC=gcc player-ui-regressions",
            "\n".join(_required(native_step, "native player UI step is missing")),
        )
        self.assertLess(
            _ci_step_index(native_tools, "Build pinned SDL3 for headless Linux runtime"),
            _ci_step_index(native_tools, "Run native player UI regressions headlessly"),
            "player-ui-regressions must run after the pinned SDL3 build",
        )

        windows_step = _ci_step(
            jobs["windows_runtime"], "Run native player UI regressions headlessly on Windows"
        )
        self.assertIsNotNone(windows_step, "windows_runtime no longer runs player-ui-regressions")
        windows_text = "\n".join(_required(windows_step, "Windows player UI step is missing"))
        self.assertIn(
            "mingw32-make --no-print-directory CC=gcc VULKAN_SDK=/ucrt64 player-ui-regressions",
            windows_text,
        )
        # Exactly one Windows part runs the UI regressions.
        self.assertIn("if: contains(matrix.parts, 'player')", windows_text)

        # The harness, not the workflow, makes the gate headless: it forces the
        # drivers for every player it spawns.
        harness = (ROOT / "tests" / "native" / "test_player_ui.py").read_text(encoding="utf-8")
        self.assertIn('"SDL_VIDEODRIVER": "dummy"', harness)
        self.assertIn('"SDL_RENDER_DRIVER": "software"', harness)

        makefile = read_makefile(ROOT)
        self.assertIn("player-ui-regressions: $(PLAYER_UI_TEST_EXE)", makefile)
        docs = (ROOT / "docs" / "CI.md").read_text(encoding="utf-8")
        self.assertIn("player-ui-regressions", docs)


# Every gate the serial windows_runtime job ran before it was split into parallel
# parts (#694), with the command that makes it that gate. The split may move a gate
# between parts; it may never drop one, run one twice, or change its command.
_WINDOWS_SERIAL_GATES = {
    "Build and run full production pipeline smoke": "VULKAN_SDK=/ucrt64 production-smoke",
    "Build and run AOT-gap dispatch-seam smoke": "VULKAN_SDK=/ucrt64 production-smoke-gap",
    "Run native core test suite on Windows": "mingw32-make --no-print-directory CC=gcc native-core-tests",
    "Build and link the native player": "VULKAN_SDK=/ucrt64 player-ui-tests",
    "Run native player UI regressions headlessly on Windows": "VULKAN_SDK=/ucrt64 player-ui-regressions",
    "Smoke the Windows player staging headlessly": '"--iso=$smoke/disc/TEST00007.iso" --stage-only)',
    "Stage and run production smoke outside its build directory": "VULKAN_SDK=/ucrt64 production-smoke-staged",
    "Build and run the full platform ladder": "VULKAN_SDK=/ucrt64 platform-ladder",
    "Build and run profile-zero production routes": "VULKAN_SDK=/ucrt64 profile-zero-e2e",
    "Fetch the profile-zero fixture built from source": "name: profile-zero-fixture",
    "Fetch the homebrew fixtures built from source": "name: homebrew-fixtures",
    "Run the homebrew import routes on the fixtures built from source":
        "test_player_package_route.TestPlayerPackageRoute.test_homebrew_finds_its_own_files_in_its_memory_stick_folder",
    "Restore the pinned prerequisite archives":
        "key: prereq-archives-v1-${{ hashFiles('assets/prereq_manifest.json') }}",
    "Build a title with only the release ZIP's prerequisites":
        "test_player_package_route.TestPlayerPackageRoute.test_release_zip_builds_a_title_with_only_its_own_prereqs",
    "Run the Windows tests that build a package":
        "--runs-in 'windows_runtime: Run the Windows tests that build a package' | tr -d '\\r')\"",
    "Build and run display presentation smoke": "VULKAN_SDK=/ucrt64 display-smoke-run",
    "Build and run AOT/interpreter cosimulation gate": "VULKAN_SDK=/ucrt64 cosim-selftest",
    "Prove the cosimulation comparator is load-bearing": "VULKAN_SDK=/ucrt64 cosim-mutants",
    "Build and run snapshot execution selftest": "VULKAN_SDK=/ucrt64 snapshot-selftest",
    "Build and run verify selftest": "VULKAN_SDK=/ucrt64 verify-selftest",
    "Build and run scheduler selftest": "CC=gcc VULKAN_SDK=/ucrt64 sched-selftest",
    "Build and run dispatch isolation selftest matrix": "CC=gcc VULKAN_SDK=/ucrt64 dispatch-isolation-selftest",
    "Build and run portable FPU/VFPU conversion selftest": "CC=gcc VULKAN_SDK=/ucrt64 fp-convert-selftest",
    "Build and run strbuf checked-append formatting selftest": "CC=gcc VULKAN_SDK=/ucrt64 strbuf-selftest",
    "Build and run the SDL3 audio output selftest on Windows": "CC=gcc VULKAN_SDK=/ucrt64 audio-selftest 2>&1",
    "Build and run HLE thread selftest": "CC=gcc VULKAN_SDK=/ucrt64 hle-thread-selftest",
    "Build and run flash0 font device selftest":
        'PYTHONPATH=tools "$py" -m ci_test_shards --run windows_runtime test_flash0_font',
    "Build and run the Win32 Memory Stick containment selftest": 'PYTHONPATH=tools "$py" -m unittest -v test_vfs_c',
    "Run the Windows-only Python tests": 'PYTHONPATH=tools "$py" -m unittest -v $tests 2>&1 | tee "$log"',
    "Build and run the Media Foundation H.264 media selftest": "CC=gcc VULKAN_SDK=/ucrt64 psmf-media-selftest",
    "Build and run the vendored FFmpeg H.264 media selftest on Windows":
        "CC=gcc VULKAN_SDK=/ucrt64 H264_FFMPEG=1 psmf-media-selftest",
    "Build and run synthetic VFPU fuzzer": "VFPU_FUZZ_PREGENERATED=1 CC=gcc VULKAN_SDK=/ucrt64 -j4 vfpu_fuzz_build",
}
_WINDOWS_INSTALLER_STEPS = {
    "Stage Windows installer package from the existing player build": "tools/stage_runtime_dlls.py --target",
    "Upload Windows installer package": "actions/upload-artifact@",
}
# Steps every matrix group runs once: the toolchain setup, the compiler cache and the
# runtime-object compile gate.
_WINDOWS_EVERY_PART = (
    "Check out repository",
    "Set up Windows CPython 3.15.3",
    "Set up MSYS2 UCRT64",
    "Pin the Windows Python toolchain (CPython 3.15.3)",
    "Verify default and override compiler resolution",
    "Compute the persisted compiler cache key",
    "Restore the persisted compiler cache",
    "Route this job's compiles through the compiler cache",
    "Compile Windows runtime objects through the default compiler path",
    "Report the compiler cache statistics",
)
# Steps every group runs only in a trusted run on main (#735): the compiler cache save.
_WINDOWS_MAIN_SAVE = (
    "Keep only this run's compiler cache entries for the main save",
    "Save the compiler cache from a main run",
)
_WINDOWS_MAIN_SAVE_CONDITION = (
    "if: >- ${{ needs.classify.outputs.save_compiler_cache == 'true' && "
    "steps.compiler-cache.outputs.cache-hit != 'true' }}"
)


#: The Windows parts each matrix group runs, one after another (docs/CI.md, "Jobs per
#: run"). Parts in one group share the build tree; the fuzzer runs once, unsharded, in
#: build/windows-runtime (audit 2026-11-17 F-fe9cc4cb). #3166 split the player, homebrew
#: and cosim parts out of smoke and selftests, each into a group of its own.
_WINDOWS_GROUPS = {
    "smoke-ladder-fuzz": ["smoke", "ladder", "fuzz"],
    "player": ["player"],
    "homebrew": ["homebrew"],
    "routes": ["routes"],
    "cosim": ["cosim"],
    "selftests": ["selftests"],
}

#: Each group's time limit (docs/CI.md, "Jobs per run"): 25 minutes per part, plus the own
#: limit of every step in its parts: the homebrew import routes' 15 (#2143), the release
#: prerequisites route's 35 (#3458) and the Windows-only Python tests' 20. The `player`,
#: `routes` and `cosim` groups hold more (#4694, `_WINDOWS_GROUP_EXTRA_LIMIT`).
_WINDOWS_GROUP_TIMEOUTS = {
    "smoke-ladder-fuzz": 120,
    "player": 60,
    "homebrew": 85,
    "routes": 85,
    "cosim": 35,
    "selftests": 45,
}
#: Minutes a group's limit holds beyond its parts' 25 and their steps' own limits (#4694): about
#: twice the group's slowest successful hosted run, so a slow runner does not cancel it. smoke-ladder-fuzz
#: holds 45 for the tests that build a package (#5734), nightly and on a manual run.
_WINDOWS_GROUP_EXTRA_LIMIT = {"player": 35, "routes": 60, "cosim": 10, "smoke-ladder-fuzz": 45}
_WINDOWS_PACKAGE_STEP = "Run the Windows tests that build a package"

#: Every step each Windows part runs, in the workflow's order (#3166). A step outside
#: _WINDOWS_EVERY_PART and _WINDOWS_MAIN_SAVE runs in exactly the one part listed here.
_WINDOWS_PART_STEPS = {
    "smoke": (
        "Build and run full production pipeline smoke",
        "Build and run AOT-gap dispatch-seam smoke",
        "Stage and run production smoke outside its build directory",
        "Run the Windows tests that build a package",
        "Build and run display presentation smoke",
    ),
    "player": (
        "Build and link the native player",
        "Stage Windows installer package from the existing player build",
        "Upload Windows installer package",
        "Run native player UI regressions headlessly on Windows",
        "Smoke the Windows player staging headlessly",
    ),
    "homebrew": (
        "Fetch the homebrew fixtures built from source",
        "Run the homebrew import routes on the fixtures built from source",
        "Restore the pinned prerequisite archives",
        "Build a title with only the release ZIP's prerequisites",
    ),
    "ladder": ("Build and run the full platform ladder",),
    "routes": (
        "Run native core test suite on Windows",
        "Fetch the profile-zero fixture built from source",
        "Build and run profile-zero production routes",
    ),
    "cosim": (
        "Build and run AOT/interpreter cosimulation gate",
        "Build and run snapshot execution selftest",
        "Build and run verify selftest",
        "Prove the cosimulation comparator is load-bearing",
    ),
    "selftests": (
        "Build and run scheduler selftest",
        "Build and run dispatch isolation selftest matrix",
        "Build and run portable FPU/VFPU conversion selftest",
        "Build and run strbuf checked-append formatting selftest",
        "Build and run the SDL3 audio output selftest on Windows",
        "Build and run HLE thread selftest",
        "Build and run flash0 font device selftest",
        "Build and run the Win32 Memory Stick containment selftest",
        "Run the Windows-only Python tests",
        "Build and run the Media Foundation H.264 media selftest",
        "Build and run the vendored FFmpeg H.264 media selftest on Windows",
    ),
    "fuzz": ("Build and run synthetic VFPU fuzzer",),
}
#: The steps that read build/nakagawa_player.exe, which only the player build makes, or the
#: package staged from it; none of them builds it.
_WINDOWS_PLAYER_READERS = (
    "Stage Windows installer package from the existing player build",
    "Upload Windows installer package",
    "Smoke the Windows player staging headlessly",
)


def _windows_matrix_entries(block: list[str]) -> dict[str, tuple[list[str], int]]:
    """windows_runtime's ``include`` entries: group name -> (part list, timeout minutes)."""
    text = "\n".join(block)
    entries = re.findall(
        r"(?m)^ {10}- group: ([A-Za-z0-9_-]+)\n {12}parts: \[([^\]]*)\]\n {12}timeout: (\d+)$", text
    )
    return {
        name: ([part.strip() for part in parts.split(",")], int(timeout))
        for name, parts, timeout in entries
    }


def _windows_matrix_groups(block: list[str]) -> dict[str, list[str]]:
    """windows_runtime's ``include`` entries: each group name and its part list, in order."""
    return {name: parts for name, (parts, _timeout) in _windows_matrix_entries(block).items()}


class PgdReaderPathTests(unittest.TestCase):
    """src/rt/pgd.c is the public disc PGD reader and nothing else.

    Until 2026-12-17 the publication profile excluded that path, because a private backend had
    lived there (retired on 2026-10-25). The exclusion stopped that file from being published by
    accident. The reader has the name now, so these tests stop the same accident by content.
    """

    def _manifest_component(self) -> dict[str, object]:
        manifest = json.loads((ROOT / "assets" / "release_manifest.json").read_text(encoding="utf-8"))
        rows = [row for row in manifest["components"] if row.get("source_path") == PGD_READER]
        self.assertEqual(len(rows), 1, f"the release manifest needs exactly one component for {PGD_READER}")
        return _required_dict(rows[0], "a release-manifest component")

    def _pin(self) -> str:
        component = self._manifest_component()
        hashes = _required_dict(component.get("hashes"), f"the {PGD_READER} component's hashes")
        pin = hashes.get("sha256")
        self.assertIsInstance(pin, str)
        assert isinstance(pin, str)
        self.assertRegex(pin, r"\A[0-9a-f]{64}\Z")
        return pin

    def test_manifest_component_pins_the_reader(self) -> None:
        """The pin is checked only for a tracked_file row, so the row must stay one."""
        component = self._manifest_component()
        self.assertEqual(component.get("presence"), "tracked_file")
        self.assertEqual(component.get("disposition"), "included")
        self.assertIs(component.get("public_scope_included"), True)
        self.assertNotEqual(self._pin(), RETIRED_PRIVATE_PGD_SHA256)

    def test_path_holds_the_admitted_disc_reader(self) -> None:
        source = (ROOT / PGD_READER).read_bytes()
        self.assertEqual(_pgd_reader_problems(source, self._pin()), [],
                         f"{PGD_READER} is not the admitted disc PGD reader. If you changed the reader, update "
                         "its hashes.sha256 in assets/release_manifest.json in the same commit. If this is "
                         "any other file, it must not be published at this path.")
        provenance = (ROOT / "src" / "core" / "PROVENANCE.md").read_text(encoding="utf-8")
        self.assertIn(f"`{PGD_READER}`", provenance, "src/core/PROVENANCE.md must record the reader's origin")

    def test_another_file_at_the_path_is_refused(self) -> None:
        source = (ROOT / PGD_READER).read_bytes()
        pin = self._pin()
        edited = _pgd_reader_problems(source + b"\n", pin)
        self.assertEqual(len(edited), 1, edited)
        self.assertIn("is not the one assets/release_manifest.json pins", edited[0])
        # A file of the retired backend's shape, with the pin updated to match it without looking.
        other = (b"/* SPDX-License-Identifier: GPL-3.0-or-later */\n"
                 b'#include "pgd.h"\n#include <stdio.h>\n'
                 b'static const char *keys(void) { return getenv("SR_PGD_KEYS"); }\n'
                 b'static FILE *open_keys(void) { return fopen(keys(), "rb"); }\n')
        problems = "\n".join(_pgd_reader_problems(other, hashlib.sha256(other).hexdigest()))
        for expected in ('does not include "pgd_api.h"', 'does not include "nk_psp_amctrl.h"',
                         'includes "pgd.h"', "names getenv", "names fopen", "names SR_PGD_KEYS",
                         "does not name src/core/PROVENANCE.md"):
            with self.subTest(expected=expected):
                self.assertIn(expected, problems)

    def test_profile_includes_the_reader_and_excludes_every_other_retired_path(self) -> None:
        profile = json.loads((ROOT / "assets" / "public_source_profile.json").read_text(encoding="utf-8"))
        self.assertIn(PGD_READER, profile["include_paths"])
        self.assertNotIn(PGD_READER, profile["exclude_paths"])
        tracked = set(subprocess.run(
            ["git", "ls-files", "-z", "--", "src/rt", "tools"], cwd=ROOT, capture_output=True, check=True,
        ).stdout.decode("utf-8").split("\0")) if (ROOT / ".git").exists() else set()
        for path in sorted(RETIRED_PRIVATE_PATHS):
            with self.subTest(path=path):
                self.assertIn(path, profile["exclude_paths"])
                self.assertNotIn(path, profile["include_paths"])
                self.assertNotIn(path, tracked, f"{path} is a retired private file and must not be tracked")


class JobTimeLimitTests(unittest.TestCase):
    """Each job whose time limit #4694 changed holds exactly its limit, pinned by job name, so a
    limit applied to the wrong job fails. The Windows groups' limits are pinned in
    WindowsRuntimePartitionTests."""

    #: The jobs' own ``timeout-minutes`` (#4694): about twice the slowest successful hosted run
    #: of the job, except `quick_checks`, which keeps its 20, and `static_analysis`, which has no hosted run yet.
    JOB_LIMITS: ClassVar[dict[str, int]] = {
        "quick_checks": 20,
        "native_tools": 120,
        "linux_gcc16": 75,
        "linux_arm64": 75,
        "c_coverage": 105,
        "windows_vulkan": 75,
        "static_analysis": 60,
    }

    def test_each_job_holds_its_own_limit(self) -> None:
        blocks = _workflow_job_blocks("ci.yml")
        actual = {}
        for job in self.JOB_LIMITS:
            self.assertIn(job, blocks)
            limits = [
                int(match.group(1))
                for line in blocks[job]
                if (match := re.match(r"^ {4}timeout-minutes:\s*(\d+)\s*(?:#.*)?$", line))
            ]
            self.assertEqual(len(limits), 1, f"{job}: expected one job-level timeout-minutes")
            actual[job] = limits[0]
        self.assertEqual(actual, self.JOB_LIMITS)


class WindowsRuntimePartitionTests(unittest.TestCase):
    """#694: splitting windows_runtime into parts, and grouping them, must not weaken it."""

    block: ClassVar[list[str]]
    groups: ClassVar[dict[str, list[str]]]
    parts: ClassVar[list[str]]
    steps: ClassVar[dict[str, list[str] | None]]

    @classmethod
    def setUpClass(cls) -> None:
        cls.block = _ci_job_blocks()["windows_runtime"]
        cls.groups = _windows_matrix_groups(cls.block)
        if not cls.groups:
            raise AssertionError("windows_runtime must declare its matrix groups and parts explicitly")
        cls.parts = [part for parts in cls.groups.values() for part in parts]
        step_indent = "      - name: "
        cls.steps = {
            line[len(step_indent):]: _ci_step(cls.block, line[len(step_indent):])
            for line in cls.block
            if line.startswith(step_indent)
        }

    def part_of(self, name: str) -> str | None:
        conditions = [
            line.strip() for line in _required(self.steps[name], f"workflow step {name!r} is missing")
            if line.strip().startswith("if:")
        ]
        if not conditions:
            return None
        self.assertEqual(len(conditions), 1, name)
        # A part's step may also run only nightly, or on the classifier's release-prerequisites
        # events (#3458).
        match = re.fullmatch(
            r"if: contains\(matrix\.parts, '([A-Za-z0-9_-]+)'\)(?: && (?:github\.event_name == 'schedule'"
            r"|needs\.classify\.outputs\.run_release_prereqs == 'true'))?",
            conditions[0],
        )
        self.assertIsNotNone(match, f"{name}: a part condition must name exactly one part")
        return _matched(match).group(1)

    def test_every_part_is_in_exactly_one_group_and_the_groups_are_pinned(self) -> None:
        self.assertEqual(self.groups, _WINDOWS_GROUPS)
        self.assertEqual(sorted(self.parts), sorted({"smoke", "player", "homebrew", "ladder", "routes",
                                                     "cosim", "selftests", "fuzz"}))
        self.assertEqual(len(self.parts), len(set(self.parts)), "a part is in two groups")
        text = "\n".join(self.block)
        # Only the include list defines the jobs: no bare matrix axis adds a cross product.
        self.assertIn("      matrix:\n        include:\n", text)
        self.assertIn("    name: Windows runtime compile gate (${{ matrix.group }})", text)
        self.assertNotIn("matrix.part ", text)
        self.assertNotIn("matrix.part}", text)
        # A group's limit is the sum of its parts' former 25-minute limits, plus the own
        # limit of each step added to one of its parts since (#2143), plus the pinned extra
        # of a group a slow hosted runner cancelled or came close to (#4694).
        self.assertIn("    timeout-minutes: ${{ matrix.timeout }}", text)
        step_limits: dict[str, int] = {}
        for name, step in self.steps.items():
            limit = re.search(r"(?m)^ {8}timeout-minutes: (\d+)$", "\n".join(step or []))
            if limit:
                part = self.part_of(name)
                self.assertIsNotNone(part, f"{name}: a step with its own limit must be in a part")
                required_part = _required(part, f"{name}: a step with its own limit must be in a part")
                step_limits[required_part] = step_limits.get(required_part, 0) + int(limit.group(1))
        self.assertEqual(step_limits, {"homebrew": 60, "selftests": 20})
        entries = _windows_matrix_entries(self.block)
        self.assertEqual({group: timeout for group, (_parts, timeout) in entries.items()}, _WINDOWS_GROUP_TIMEOUTS)
        for group, (parts, timeout) in entries.items():
            with self.subTest(group=group):
                self.assertEqual(
                    timeout,
                    sum(25 + step_limits.get(part, 0) for part in parts) + _WINDOWS_GROUP_EXTRA_LIMIT.get(group, 0),
                )
        self.assertIn("      fail-fast: false", text)

    def test_windows_only_python_tests_run_from_the_planner_and_fail_closed(self) -> None:
        """The Linux shards skip the Windows-only tests, so a Windows group runs exactly the
        planner's list of them, stops on an empty or failing planner, and passes only on a
        bare OK; a module the planner leaves out must still run whole in the step it names."""
        import ci_test_shards
        step = _required(self.steps.get("Run the Windows-only Python tests"),
                         "windows_runtime must run the Windows-only Python tests")
        text = "\n".join(line.strip() for line in step)
        self.assertEqual(self.part_of("Run the Windows-only Python tests"), "selftests")
        self.assertIn("shell: msys2 {0}", text)
        self.assertIn("MSYS2_PATH_TYPE: inherit", text)
        self.assertIn("set -euo pipefail", text)
        planner = 'tests="$("$py" tools/ci_test_shards.py --windows-only | tr -d \'\\r\')"'
        self.assertIn(planner, text)
        self.assertLess(text.index(planner), text.index('test -n "$tests"'))
        self.assertLess(text.index('test -n "$tests"'), text.index("-m unittest -v $tests"))
        self.assertIn("tail -n 1 \"$log\" | tr -d '\\r' | grep -qx 'OK'", text)
        self.assertNotIn("continue-on-error", text)
        # The 8.3 short-name tests run, never skip: their volume creates short names, a probe
        # proves it before any test, and their temporary folders are made on that volume.
        # The volume is the system one. RUNNER_TEMP's D: refused `fsutil 8dot3name set D: 0`
        # with ERROR_NOT_SUPPORTED on part of the hosted pool (eleven selftests jobs from
        # 2026-12-01, runs 46722378571 and 46741837696 among them), stopping the step (#3542).
        self.assertNotIn("RUNNER_TEMP\")/windows-only-tmp", text)
        order = [
            'volume="$SYSTEMDRIVE"',
            'tmp="$volume/nk-windows-only-tmp"',
            'fsutil.exe 8dot3name set 2',
            'fsutil.exe 8dot3name set "$volume" 0',
            'mkdir -p "$tmp/Spaced short name probe"',
            '"$py" - "$(cygpath -w "$tmp/Spaced short name probe")" <<\'PY\'',
            'sys.exit(f"SHORT_NAMES_UNAVAILABLE: {sys.argv[1]} has no 8.3 alias")',
            'export TMPDIR="$tmp"',
            "-m unittest -v $tests",
        ]
        for earlier, later in zip(order, order[1:], strict=False):
            with self.subTest(earlier=earlier):
                self.assertIn(earlier, text)
                self.assertLess(text.index(earlier), text.index(later))
        installer = _ci_job_blocks()["windows_installer"]
        for module, step_name in ci_test_shards.WINDOWS_ONLY_RUN_ELSEWHERE.items():
            with self.subTest(module=module):
                other = _required(_ci_step(installer, step_name) or _ci_step(self.block, step_name),
                                  f"{step_name!r} no longer exists to run {module}")
                self.assertRegex("\n".join(other), rf"(?m)-m unittest -v (tools\.)?{module}$")

    def test_the_tests_that_build_a_package_on_windows_have_a_step(self) -> None:
        """#5734: 20 tests that build a game skipped on Linux for want of mingw32-make and ran in no job.
        The step runs on the events of the release prerequisites route: nightly and on a manual run."""
        self.assertEqual(ci_paths.RELEASE_PREREQS_EVENTS, {"schedule", "workflow_dispatch"})
        import ci_test_shards
        step = "\n".join(_required(self.steps.get(_WINDOWS_PACKAGE_STEP), "the package tests have no Windows step"))
        self.assertEqual(self.part_of(_WINDOWS_PACKAGE_STEP), "smoke")
        self.assertIn("if: contains(matrix.parts, 'smoke') && needs.classify.outputs.run_release_prereqs == 'true'", step)
        # What the homebrew import routes step gives the same route.
        for line in ("shell: msys2 {0}", "MSYS2_PATH_TYPE: inherit", "VULKAN_SDK: /ucrt64", "MAKEFLAGS: -j4",
                     "command -v git", "command -v pwsh", "command -v powershell"):
            self.assertIn(line, step)
        listed = ci_test_shards.tests_run_in(f"windows_runtime: {_WINDOWS_PACKAGE_STEP}",
                                             ci_test_shards.load_weight_data())
        self.assertIn("test_player_package_determinism.TestPlayerPackageDeterminism", listed)
        # Both package classes are listed here, not a few of their tests. A test missing from the list is
        # caught by the python_tools step, where it skips and nothing allows that (SKIP_NOT_ALLOWED).
        for module, cls in (("test_production_smoke", "TestProductionSmokePackage"),
                            ("test_player_package_route", "TestPlayerPackageRoute")):
            count = sum(name.startswith(f"{module}.{cls}.") for name in listed)
            self.assertGreaterEqual(count, 6, f"{module}.{cls}")

    def test_the_fuzzer_builds_and_runs_every_case_once(self) -> None:
        # Failing-before (audit 2026-11-17 F-fe9cc4cb): the two shards ran one after the other
        # on this one runner, each regenerating, relinking and rerunning, and a third run
        # proved their cover. One step now regenerates the cases header and runs
        # `vfpu_fuzz_build`, a phony target whose recipe links and runs the binary, with no
        # shard, so the fuzzer tests every case once and fails unless it tests them all.
        step = _required(_ci_step(self.block, "Build and run synthetic VFPU fuzzer"),
                         "windows_runtime no longer runs the synthetic VFPU fuzzer")
        text = "\n".join(step)
        self.assertEqual(self.part_of("Build and run synthetic VFPU fuzzer"), "fuzz")
        self.assertIn("tools/vfpu_fuzz_gen.py --synthetic build/windows-runtime/vfpu_fuzz_cases.h", text)
        self.assertNotIn("FUZZ_CASE_SHARD", text)
        workflow = _uncommented((ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8"))
        self.assertNotIn("FUZZ_CASE_SHARD", workflow)
        self.assertNotIn("NK_VFPU_FUZZ_BIN", workflow)
        self.assertEqual(sum("vfpu_fuzz_build" in line for line in workflow.splitlines()), 1)
        source = (ROOT / "src" / "rt" / "vfpu_fuzz.c").read_text(encoding="utf-8")
        self.assertIn("return (bad_cases || skipped || tested != admitted) ? 1 : 0;", source)
        fuzz_rules = (ROOT / "mk" / "fuzz_verify.mk").read_text(encoding="utf-8")
        self.assertRegex(fuzz_rules, r"(?m)^vfpu_fuzz_build: ")
        self.assertRegex(fuzz_rules, r"(?m)^\t\$\(BUILD_DIR\)/vfpu_fuzz\.exe$")
        targets = (ROOT / "mk" / "public_targets.mk").read_text(encoding="utf-8")
        self.assertRegex(targets, r"(?m)^\tvfpu_fuzz_build \\$")
        self.assertIn(".PHONY: $(PUBLIC_TARGETS) $(INTERNAL_TARGETS)", targets)

    def test_windows_runtime_pins_windows_cpython_315_for_tools_and_make(self) -> None:
        setup_name = "Set up Windows CPython 3.15.3"
        setup = "\n".join(_required(self.steps[setup_name], f"workflow step {setup_name!r} is missing"))
        self.assertIn('python-version: "3.15.3"', setup)
        pin_name = "Pin the Windows Python toolchain (CPython 3.15.3)"
        pin = "\n".join(_required(self.steps[pin_name], f"workflow step {pin_name!r} is missing"))
        self.assertIn("shell: pwsh", pin)
        self.assertIn("steps.windows-cpython.outputs.python-path", pin)
        self.assertIn('"PYTHON=$pythonPath`n"', pin)
        self.assertIn("MSYS2 still ships Python 3.14.11", "\n".join(self.block))
        self.assertIn('cygpath -u "$PYTHON"', "\n".join(self.block))

    def test_native_core_tests_find_git_for_the_git_clean_check(self) -> None:
        # The MSYS2 shell has no git of its own; test_player_state's #511 git-clean check needs
        # the runner's Windows git from the inherited PATH, or it cannot run and exits 77.
        name = "Run native core test suite on Windows"
        step = "\n".join(_required(self.steps[name], f"workflow step {name!r} is missing"))
        self.assertIn("shell: msys2 {0}", step)
        self.assertIn("        env:\n          MSYS2_PATH_TYPE: inherit\n", step)

    def test_flash0_python_path_assignment_is_separate_from_invocation(self) -> None:
        name = "Build and run flash0 font device selftest"
        step = "\n".join(_required(self.steps[name], f"workflow step {name!r} is missing"))
        self.assertRegex(step, r"(?m)^\s+run: \|$")
        self.assertIn(
            'py="$(cygpath -u "$PYTHON")"\n'
            '          PYTHONPATH=tools "$py" -m ci_test_shards --run windows_runtime test_flash0_font',
            step,
        )

    def test_media_foundation_media_selftest_decodes_or_fails(self) -> None:
        """#283: the source-authored H.264 fixture runs on the Windows backend, Media Foundation.

        The selftest exits 0 with SKIP lines when no decoder instance can be created, so the
        step must fail on any SKIP line rather than pass without a decode.
        """
        name = "Build and run the Media Foundation H.264 media selftest"
        if name not in self.steps:
            self.fail(f"windows_runtime has no {name!r} step")
        self.assertEqual(self.part_of(name), "selftests")
        step = "\n".join(_required(self.steps[name], f"workflow step {name!r} is missing"))
        self.assertIn("shell: msys2 {0}", step)
        self.assertIn("set -euo pipefail", step)
        self.assertNotIn("continue-on-error", step)
        self.assertNotIn("H264_FFMPEG", step)
        self.assertIn(
            "mingw32-make --no-print-directory GAME_NAME=ci BUILD_DIR=build/windows-runtime \\\n"
            '            CC=gcc VULKAN_SDK=/ucrt64 psmf-media-selftest 2>&1 | tee "$log"\n'
            "          if grep -F 'SKIP:' \"$log\"; then\n",
            step,
        )
        self.assertRegex(step, r"(?m)^\s+exit 1$")
        self.assertIn("CC=gcc VULKAN_SDK=/ucrt64 psmf-media-selftest-csc-mutant", step)
        # The Windows build keeps Media Foundation as its decoder: the FFmpeg subset is off
        # there by default and the media selftest links the Media Foundation libraries.
        makefile = read_makefile(ROOT)
        self.assertIn("ifeq ($(NK_TARGET_OS),windows)\nH264_FFMPEG ?= 0\nelse\nH264_FFMPEG ?= 1\nendif", makefile)
        self.assertIn("ifeq ($(OS),Windows_NT)\nPSMF_MEDIA_LIBS := -lmfplat -lole32", makefile)

    def test_ffmpeg_h264_subset_builds_and_decodes_on_windows(self) -> None:
        """The vendored FFmpeg subset's _WIN32 branches compile, and the subset decodes there.

        Linux CI never compiles those branches, so a header only they include (as
        libavutil/file_open.c includes libavutil/wchar_filename.h) went missing unnoticed. The
        Windows step builds the subset with H264_FFMPEG=1 in its own build directory, so the
        Media Foundation objects of build/windows-runtime are not mixed with it, and fails on
        any SKIP line as the Media Foundation step does.
        """
        name = "Build and run the vendored FFmpeg H.264 media selftest on Windows"
        if name not in self.steps:
            self.fail(f"windows_runtime has no {name!r} step")
        self.assertEqual(self.part_of(name), "selftests")
        step = "\n".join(_required(self.steps[name], f"workflow step {name!r} is missing"))
        self.assertIn("shell: msys2 {0}", step)
        self.assertIn("set -euo pipefail", step)
        self.assertNotIn("continue-on-error", step)
        self.assertIn("BUILD_DIR=build/windows-h264-ffmpeg", step)
        self.assertNotIn("BUILD_DIR=build/windows-runtime", step)
        self.assertIn("H264_FFMPEG=1 psmf-media-selftest 2>&1 | tee \"$log\"", step)
        self.assertIn("if grep -F 'SKIP:' \"$log\"; then", step)
        self.assertRegex(step, r"(?m)^\s+exit 1$")
        # The subset's one _WIN32-only include is carried, byte-identical at the pin.
        header = ROOT / "src" / "rt" / "h264_ffmpeg_sub" / "libavutil" / "wchar_filename.h"
        self.assertTrue(header.is_file(), "libavutil/wchar_filename.h is missing from the subset")
        provenance = (ROOT / "src" / "rt" / "h264_ffmpeg_sub" / "PROVENANCE.md").read_text(encoding="utf-8")
        self.assertIn(
            "| `libavutil/wchar_filename.h` | imported byte-identical | "
            "`142d50e7c3c91b70ba70b254fb135d22d38b037f` |",
            provenance,
        )

    def test_every_serial_gate_runs_in_exactly_one_declared_part_with_its_command(self) -> None:
        self.assertEqual(len(self.parts), len(set(self.parts)))
        for name, command in _WINDOWS_SERIAL_GATES.items():
            with self.subTest(step=name):
                self.assertIn(name, self.steps, "a serial Windows gate was dropped")
                self.assertIn(command, " ".join(
                    line.strip() for line in _required(self.steps[name], f"workflow step {name!r} is missing")
                ))
                self.assertIn(self.part_of(name), self.parts)

    def test_shared_steps_run_in_every_part_and_nothing_else_is_unconditional(self) -> None:
        for name in self.steps:
            with self.subTest(step=name):
                if name in _WINDOWS_EVERY_PART:
                    self.assertIsNone(self.part_of(name), f"{name} must run in every group")
                elif name in _WINDOWS_MAIN_SAVE:
                    step = " ".join(line.strip() for line in _required(self.steps[name], f"workflow step {name!r} is missing"))
                    self.assertIn(_WINDOWS_MAIN_SAVE_CONDITION, step, f"{name} runs only on main")
                elif name in _WINDOWS_INSTALLER_STEPS:
                    step = " ".join(line.strip() for line in _required(self.steps[name], f"workflow step {name!r} is missing"))
                    self.assertIn(_WINDOWS_INSTALLER_STEPS[name], step)
                    self.assertIn("needs.classify.outputs.run_installer == 'true'", step)
                else:
                    self.assertIn(name, _WINDOWS_SERIAL_GATES, f"unclassified Windows step {name!r}")
        compile_name = "Compile Windows runtime objects through the default compiler path"
        compile_step = " ".join(_required(self.steps[compile_name], f"workflow step {compile_name!r} is missing"))
        self.assertIn("runtime-objects", compile_step)

    def test_windows_player_runs_title_qualification(self) -> None:
        self.assertIn("VULKAN_SDK=/ucrt64 -j4 title-qualification-smoke",
                      "\n".join(self.steps["Build and link the native player"] or []))

    def test_installer_package_steps_are_scoped_to_the_player_group(self) -> None:
        for name in _WINDOWS_INSTALLER_STEPS:
            with self.subTest(step=name):
                step = "\n".join(_required(self.steps[name], f"workflow step {name!r} is missing"))
                self.assertIn(
                    "if: contains(matrix.parts, 'player') && needs.classify.outputs.run_installer == 'true'",
                    step,
                )
        self.assertLess(
            _ci_step_index(self.block, "Build and link the native player"),
            _ci_step_index(self.block, "Stage Windows installer package from the existing player build"),
        )

    def test_every_part_runs_a_gate_and_dependent_steps_share_a_part(self) -> None:
        used = {self.part_of(name) for name in _WINDOWS_SERIAL_GATES}
        self.assertEqual(used, set(self.parts), "a declared part runs no gate, or a gate names no part")
        # The staged smoke re-runs generate/verify/run over the production smoke's build.
        self.assertEqual(
            self.part_of("Stage and run production smoke outside its build directory"),
            self.part_of("Build and run full production pipeline smoke"),
        )
        self.assertLess(
            _ci_step_index(self.block, "Build and run full production pipeline smoke"),
            _ci_step_index(self.block, "Stage and run production smoke outside its build directory"),
        )

    def _part_or_installer_part(self, name: str) -> str | None:
        """part_of, or the part of an installer package step, whose condition adds run_installer."""
        if name not in _WINDOWS_INSTALLER_STEPS:
            return self.part_of(name)
        conditions = [
            line.strip() for line in _required(self.steps[name], f"workflow step {name!r} is missing")
            if line.strip().startswith("if:")
        ]
        self.assertEqual(len(conditions), 1, name)
        match = re.fullmatch(
            r"if: contains\(matrix\.parts, '([A-Za-z0-9_-]+)'\) && needs\.classify\.outputs\.run_installer == 'true'",
            conditions[0],
        )
        self.assertIsNotNone(match, f"{name}: an installer step names exactly one part and run_installer")
        return _matched(match).group(1)

    def test_every_step_runs_in_exactly_its_pinned_part_in_order(self) -> None:
        """#3166: the layout of the eight parts, step by step, in the workflow's order."""
        self.assertEqual(sorted(_WINDOWS_PART_STEPS), sorted(self.parts))
        names = [line.strip() for line in self.block if line.startswith("      - name: ")]
        self.assertEqual(len(names), len(set(names)), "two Windows steps share a name")
        pinned = [name for steps in _WINDOWS_PART_STEPS.values() for name in steps]
        self.assertEqual(len(pinned), len(set(pinned)), "a step is pinned to two parts")
        shared = set(_WINDOWS_EVERY_PART) | set(_WINDOWS_MAIN_SAVE)
        self.assertEqual(sorted(name for name in self.steps if name not in shared), sorted(pinned),
                         "every Windows step outside the shared ones is pinned to one part")
        for part, part_steps in _WINDOWS_PART_STEPS.items():
            with self.subTest(part=part):
                found = [name for name in self.steps
                         if name not in shared and self._part_or_installer_part(name) == part]
                self.assertEqual(tuple(found), part_steps)

    def test_steps_that_read_another_steps_output_share_its_part_and_follow_it(self) -> None:
        """#3166: a step that reads what another step built runs after it, in the same part."""
        pairs = [("Build and link the native player", reader) for reader in _WINDOWS_PLAYER_READERS]
        pairs += [
            ("Stage Windows installer package from the existing player build", "Upload Windows installer package"),
            ("Fetch the homebrew fixtures built from source",
             "Run the homebrew import routes on the fixtures built from source"),
            ("Build and run full production pipeline smoke",
             "Stage and run production smoke outside its build directory"),
            ("Fetch the profile-zero fixture built from source", "Build and run profile-zero production routes"),
            ("Restore the pinned prerequisite archives", "Build a title with only the release ZIP's prerequisites"),
        ]
        for builder, reader in pairs:
            with self.subTest(builder=builder, reader=reader):
                self.assertEqual(self._part_or_installer_part(reader), self._part_or_installer_part(builder))
                self.assertLess(_ci_step_index(self.block, builder), _ci_step_index(self.block, reader))
        # The readers run the executable the player build made; none of them builds it.
        for reader in ("Stage Windows installer package from the existing player build",
                       "Smoke the Windows player staging headlessly"):
            with self.subTest(reader=reader):
                text = "\n".join(_required(self.steps[reader], f"workflow step {reader!r} is missing"))
                self.assertIn("build/nakagawa_player.exe", text)
                self.assertNotIn("mingw32-make", text)
        for name, step in self.steps.items():
            if "build/nakagawa_player.exe" in "\n".join(line for line in step or [] if not line.strip().startswith("#")):
                with self.subTest(step=name):
                    self.assertEqual(self._part_or_installer_part(name), "player")
        self.assertIn("${{ runner.temp }}\\windows-installer-package",
                      "\n".join(_required(self.steps["Upload Windows installer package"], "no upload step")))


# Every gate the serial native_tools job ran before it was split into parallel parts,
# with the command that makes it that gate. As for windows_runtime, the split may move
# a gate between parts; it may never drop one, run one twice, or change its command.
# The one native step that runs only on the nightly schedule (#1846): repeat the scheduler
# and HLE thread selftests until one fails. It reruns the binaries the translation part built.
_NIGHTLY_REPEAT_STEP = "Repeat the scheduler and HLE thread selftests until one fails (nightly)"
_NIGHTLY_ONLY_SUFFIX = " && github.event_name == 'schedule'"
_GPU_ACE_MIPS_STEP = "Run GPU Ace and mip chain selftests and their mutants on lavapipe"
_GPU_TWIN_MUTANTS_STEP = "Run the GPU coherence host twin mutants on lavapipe (nightly)"
_DIALOG_RENDER_STEP = "Run the utility dialog renderer selftest on lavapipe"
_GL_PRESENT_STEP = "Run the OpenGL presenter test on Mesa llvmpipe"
#: The steps that run Python tests the shards skip (#5731). Each reads its tests from the checked-in list
#: (tools/ci_test_weights.json, allowed_skips) by its own name.
_STRICT_COMPILE_STEP = "Compile every C source as contrib-check does"
_SDL3_PYTHON_STEP = "Run the Python tests that need SDL3 or a cross compiler"
#: The sound output selftest on Linux and on Windows (#5730).
_AUDIO_STEP = "Build and run the SDL3 audio output selftest"
_WINDOWS_AUDIO_STEP = "Build and run the SDL3 audio output selftest on Windows"
_SHOWCASE_MOVED_STEP = "Run the built showcase demos from another folder"
_SLOW_SDL3_PYTHON_STEP = "Run the slow Python tests that need SDL3 (nightly)"
#: The gates that compile translated code and the runtime as a package does (#5732), and their commands.
_PACKAGE_LEVEL_STEPS = {
    "Run Linux AOT/interpreter cosimulation at the package level (nightly)": "run: make CC=gcc -j4 cosim-selftest-opt",
    "Run the Linux instruction form sweep at the package level (nightly)":
        "run: make CC=gcc -j4 RECOMP_OPT=-O1 form-sweep-selftest",
    "Run the Linux scheduler and HLE thread selftests at the package level (nightly)":
        "make CC=gcc -j4 RUNTIME_OPT=-O2 BUILD_DIR=build/package-runtime sched-selftest\n"
        "make CC=gcc -j4 RUNTIME_OPT=-O2 BUILD_DIR=build/package-runtime hle-thread-selftest",
}
_CORPUS_SMOKE_STEP = "Run the homebrew corpus smoke on the controller and sound samples"
#: The parts that build with sanitizers, and the step that first proves those sanitizers (#2575).
_SANITIZER_PROOFS = {part: f"Prove that the sanitizers end a broken program ({part})" for part in ("core", "translation")}
#: native_tools steps that run only on the nightly schedule.
_NIGHTLY_STEPS = frozenset({_NIGHTLY_REPEAT_STEP, _GPU_TWIN_MUTANTS_STEP, _SLOW_SDL3_PYTHON_STEP,
                            *_PACKAGE_LEVEL_STEPS})


def _listed_tests_command(job: str, step: str) -> str:
    """The line that reads a step's tests from the checked-in list."""
    return f'tests="$(python tools/ci_test_shards.py --runs-in \'{job}: {step}\')"'


_NATIVE_SERIAL_GATES = {
    **dict.fromkeys(_SANITIZER_PROOFS.values(),
                    "run: python -m unittest -v tools.test_native_core_build.SanitizerLivenessTests"),
    "Build and run the vendored FFmpeg H.264 media selftest":
        'run: make CC=gcc H264_FFMPEG=1 BUILD_ROOT="$RUNNER_TEMP/ffmpeg-h264-build" psmf-media-selftest',
    "Run import-coverage and fake-success audit gate": "run: python tools/import_audit_gate.py",
    "Run provenance record and disposition gap check": "run: python tools/provenance_record_gap.py --check",
    "Compile host-neutral runtime objects on Linux":
        'run: make -j"$(nproc)" GAME_NAME=ci BUILD_DIR=build/portable-check CC=gcc portable-core-objects',
    "Check 32-bit format specifier portability across portable core":
        "run: python tools/format_portability_check.py",
    "Run native core test suite (hostile parsers, catalog, launch resolution, POSIX process)":
        'run: NK_REQUIRE_SDL3=1 make -j"$(nproc)" CC=gcc native-core-tests',
    "Run the parser mutation fuzzers under ASan and UBSan":
        'run: make CC=gcc BUILD_ROOT="$RUNNER_TEMP/fuzz-parsers-build" FUZZ_ITERS=5000 fuzz-parsers',
    "Run the parser selftests under clang UBSan (trap mode)":
        'run: make CC=clang -j4 BUILD_ROOT="$RUNNER_TEMP/fuzz-parsers-clang-ubsan-build" '
        'FUZZ_ITERS=5000 FUZZ_SAN_FLAGS="-fsanitize=undefined -fsanitize-trap=all" '
        'DISC_EXPAND_UBSAN_FLAGS="-fsanitize=undefined -fsanitize-trap=all" fuzz-parsers',
    "Run title-configured HLE behaviour tests on Linux":
        'PYTHONPATH=tools python -m unittest -v test_hle_title_config_behavior 2>&1 | tee "$log"',
    "Compile GE frontend profiling mode":
        'make --no-print-directory CC=gcc BUILD_DIR="$build_dir" GE_FRONTEND_PROFILE=1 "$build_dir/ge.o"',
    "Build and run HLE thread selftest (links SDL3)": "run: make CC=gcc -j4 hle-thread-selftest",
    "Run Linux title-configured HLE selftests": "run: make CC=gcc -j4 hle-title-selftest",
    "Run Linux AOT return-boundary selftest":
        'make --no-print-directory CC=gcc BUILD_DIR="$build_dir" aot-return-boundary-thread-selftest',
    "Run Linux scheduler selftest matrix": "run: make CC=gcc -j4 sched-selftest",
    _NIGHTLY_REPEAT_STEP: "run: make CC=gcc selftest-repeat",
    "Run Linux dispatch isolation selftest matrix": "run: make CC=gcc -j4 dispatch-isolation-selftest",
    "Run Linux AOT/interpreter cosimulation": "run: make CC=gcc -j4 cosim-selftest",
    "Run Linux snapshot execution selftest": "run: make CC=gcc snapshot-selftest",
    "Run Linux verify selftest": "run: make CC=gcc verify-selftest",
    "Run Linux cosimulation mutation corpus":
        "run: python3 tests/fixtures/cosim/mutate.py --build-dir build/cosim --jobs 4",
    **_PACKAGE_LEVEL_STEPS,
    "Run Linux GPU snapshot sync selftest":
        'xvfb-run -a -s "-screen 0 1280x800x24 -noreset" env SDL_VIDEODRIVER=x11 make CC=gcc -j4 gpu-snapsync-selftest',
    "Run host present pacing selftest (links SDL3)": "run: make CC=gcc gui-present-selftest",
    "Qualify the display fixture through the player": "run: make CC=gcc -j4 title-qualification-smoke",
    "Run native player UI regressions headlessly": "run: make CC=gcc player-ui-regressions",
    "Run Linux native player UI tests headlessly":
        "run: SDL_VIDEODRIVER=dummy SDL_RENDER_DRIVER=software make CC=gcc player-ui-tests",
    "Verify lavapipe and run GPU capture selftest": "make CC=gcc gpu-capture-selftest",
    _GL_PRESENT_STEP: "python3 -m unittest discover -s tools -p 'test_gl_*.py' -v",
    "Run fsr1 display smoke on lavapipe": "make -j4 CC=gcc display-smoke-fsr1",
    "Run anime4k display smoke on lavapipe": "make -j4 CC=gcc display-smoke-anime4k",
    "Run GPU coherence selftest on lavapipe": "make CC=gcc gpu-coherence-selftest vram-view-identity-selftest",
    "Run GPU texture scaling selftest on lavapipe": "make CC=gcc gpu-texscale-selftest gpu-texscale-mutant",
    _GPU_ACE_MIPS_STEP: "make CC=gcc gpu-ace-selftest gpu-mips-selftest gpu-mips-mutant tex-scale-gate-mutant "
                        "gpu-coherence-selftest-movie-mutant 2>&1",
    _DIALOG_RENDER_STEP: "make CC=gcc -j4 hle-dialog-render-selftest",
    _GPU_TWIN_MUTANTS_STEP: "make CC=gcc gpu-coherence-twin-mutants",
    "Run the FSR 3 pass selftest on lavapipe": "NK_UI_VK_REQUIRE=1 make CC=gcc fsr3-pass-selftest",
    "Run the FSR 3 frame generation refusal on lavapipe":
        'NK_UI_VK_REQUIRE=1 make CC=gcc fsr3-fg-pass-selftest FSR3FG_PASS_ARGS="--cell G-R"',
    "Reproduce the FSR 3 shaders with the pinned DXC":
        'python tools/shader_embed.py verify --shader-set fsr3 --recompile --dxc "$dxc_dir/bin/dxc"',
    "Reproduce the GLSL shaders with the pinned glslc":
        'python tools/shader_embed.py verify --shader-set psp --recompile --glslc "$sdk_dir/1.4.370.0/x86_64/bin/glslc"',
    "Configure, build, and test CMake Linux player": 'ctest --test-dir "$player_build" --output-on-failure',
    "Build the CMake Linux Release configuration": "-DBUILD_PLAYER=ON -DCMAKE_BUILD_TYPE=Release",
    "Build the CMake Linux player against the bootstrapped SDL3":
        'cmake --build "$bootstrap_build" --parallel "$(nproc)" --target SDL3-shared nakagawa_player',
    "Run the pinned gu-cube player smoke":
        "python -m unittest -v tools.test_homebrew_corpus.CorpusRuntimeSmokeTests.test_gu_cube_runtime_smoke",
    _CORPUS_SMOKE_STEP: "python tools/homebrew_corpus.py smoke controller-basic audio-polyphonic",
    "Run the Linux player package route":
        "test_player_package_route.TestPlayerPackageRoute.test_build_validates_and_launches_through_the_player",
    "Build and run the Linux showcase headlessly": "make CC=gcc showcase-linux",
    "Build and run the profile-zero production route on Linux":
        "run: make --no-print-directory CC=gcc profile-zero-e2e",
    "Smoke the CMake Linux player headlessly": '"$player_build/nakagawa_player" "--iso=$iso" --stage-only)',
    "Stage the installed Linux player and smoke the installed binary":
        'python tools/stage_install.py --dest "$install_dir"',
    _AUDIO_STEP: 'TMPDIR="$RUNNER_TEMP" make CC=gcc audio-selftest 2>&1 | tee "$log"',
    **{name: _listed_tests_command("native_tools", name) for name in (
        _STRICT_COMPILE_STEP, _SDL3_PYTHON_STEP, _SHOWCASE_MOVED_STEP, _SLOW_SDL3_PYTHON_STEP)},
    "Run selftest (C++ interpreter unit tests under UBSan)": "./build/selftest",
    "Run portable FPU/VFPU conversion selftest under UBSan": "./build/fp_convert_selftest_san",
    "Run VFPU table loader selftest (source-owned, no game inputs)": "./build/vfpu_tables_selftest",
    "Run watchpoints-file parser selftest (source-owned, no game inputs)": "./build/watchpoints_file_selftest",
    "Run strbuf checked-append formatting selftest under UBSan": "./build/strbuf_selftest_san",
    "Run VFPU interpreter selftest (source-owned, no game inputs)": "./build/vfpu_interp_selftest_san",
    "Run ATRAC3+ decoder and bridge selftests (source-owned, no game inputs)":
        "./build/atrac3p_bridge_selftest_san",
    "Build run_elf (Interpreter runner)": "-o build/run_elf",
    "Generate synthetic microtest C source (Gate A — generic MIPS III + FPU)":
        "run: python tools/gen_microtest.py build/microtest_a.c 2 --groups integer,fpu",
    "Compile MIPS microtest ELF (Gate A, -march=r4000 -mfp32)": "-o build/microtest_a.elf build/microtest_a.c",
    "Generate synthetic microtest C source (Gate B — Allegrex extensions)":
        "run: python tools/gen_microtest.py build/microtest_b.c 2 --groups allegrex",
    "Compile MIPS microtest ELF (Gate B, -march=r4000)": "-o build/microtest_b.elf build/microtest_b.c",
    "Create dummy init trace for interpreter": 'run: echo "# init r29=0x09f00000" > build/init.trace',
    "Generate golden oracle trace (Gate A)":
        "./build/run_elf build/microtest_a.elf build/init.trace build/microtest_a.trace",
    "Run recompiler codegen gate (Gate A — compile and verify MIPS-to-C translation)":
        "CC=gcc python tools/codegen_gate.py build/microtest_a.elf build/microtest_a.trace build/verify",
    "Generate golden oracle trace (Gate B)":
        "./build/run_elf build/microtest_b.elf build/init.trace build/microtest_b.trace",
    "Run recompiler codegen gate (Gate B — Allegrex extensions)":
        "CC=gcc python tools/codegen_gate.py build/microtest_b.elf build/microtest_b.trace build/verify",
    "Run synthetic framebuffer-memory parity checks (A/B framebuffer diffs)":
        "python tools/ppmdiff.py --threshold 3 build/verify/snap build/verify/gold",
    "Run the analysis IR module gate on the showcase PRXs":
        "run: python -m unittest -v tools.test_analysis_ir.AnalysisIrModuleGateTests",
    "Run the PSPSDK-built symbol and routine tests": "tools.test_miss_seeds.PspsdkRoutineTests",
}
# Steps every part repeats: the toolchain and library setup and the build directory.
_NATIVE_EVERY_PART = (
    "Check out repository",
    "Set up Python",
    "Key the native apt packages",
    "Restore the native apt package cache",
    "Install native test dependencies",
    "Install the pinned CMake",
    "Key the pinned SDL3 install",
    "Restore the pinned SDL3 install",
    "Install the pinned SDL3 into the Linux prefix",
    "Key the pinned SDL3_ttf install",
    "Restore the pinned SDL3_ttf install",
    "Install and verify pinned SDL3_ttf and shaping libraries",
    "Install PSPDEV from the checked-in lock",
    "Select the lavapipe Vulkan ICD",
    "Create build directory",
)
# Steps with their own condition: the cache-miss library builds (every part), the main-only
# save of the apt archives (core) and the
# showcase evidence upload, which can only fire in the part that ran the showcase.
_NATIVE_OWN_CONDITION = {
    "Keep only this run's apt archives for the main save":
        "if: needs.classify.outputs.save_compiler_cache == 'true' && matrix.part == 'core' && "
        "runner.environment == 'github-hosted'",
    "Save the native apt packages from a main run":
        "if: needs.classify.outputs.save_compiler_cache == 'true' && matrix.part == 'core' && "
        "runner.environment == 'github-hosted' && steps.apt-archives.outputs.key != ''",
    "Build pinned SDL3 for headless Linux runtime": "if: steps.sdl3-cache.outputs.cache-hit != 'true'",
    "Build pinned SDL3_ttf with vendored FreeType and HarfBuzz":
        "if: steps.sdl3-ttf-cache.outputs.cache-hit != 'true'",
    "Upload the Linux showcase smoke evidence on failure":
        "if: failure() && steps.showcase.outcome == 'failure'",
}
# Gates that read what an earlier gate built, so they must share its part and follow it.
_NATIVE_DEPENDENT_GATES = (
    ("Run Linux AOT/interpreter cosimulation", "Run Linux cosimulation mutation corpus"),
    ("Run Linux AOT/interpreter cosimulation", _STRICT_COMPILE_STEP),
    ("Build and run the Linux showcase headlessly", _SHOWCASE_MOVED_STEP),
    ("Configure, build, and test CMake Linux player", "Smoke the CMake Linux player headlessly"),
    ("Build and run the Linux showcase headlessly", "Smoke the CMake Linux player headlessly"),
    ("Configure, build, and test CMake Linux player",
     "Stage the installed Linux player and smoke the installed binary"),
    ("Build and run the Linux showcase headlessly",
     "Stage the installed Linux player and smoke the installed binary"),
    ("Build run_elf (Interpreter runner)", "Generate golden oracle trace (Gate A)"),
    ("Compile MIPS microtest ELF (Gate A, -march=r4000 -mfp32)", "Generate golden oracle trace (Gate A)"),
    ("Create dummy init trace for interpreter", "Generate golden oracle trace (Gate A)"),
    ("Generate golden oracle trace (Gate A)",
     "Run recompiler codegen gate (Gate A — compile and verify MIPS-to-C translation)"),
    ("Compile MIPS microtest ELF (Gate B, -march=r4000)", "Generate golden oracle trace (Gate B)"),
    ("Generate golden oracle trace (Gate B)", "Run recompiler codegen gate (Gate B — Allegrex extensions)"),
    ("Run recompiler codegen gate (Gate B — Allegrex extensions)",
     "Run synthetic framebuffer-memory parity checks (A/B framebuffer diffs)"),
)


class NativeToolsPartitionTests(unittest.TestCase):
    """Splitting native_tools into parallel parts must not drop, repeat or change a gate."""

    block: ClassVar[list[str]]
    names: ClassVar[list[str]]
    parts: ClassVar[list[str]]
    steps: ClassVar[dict[str, list[str] | None]]

    @classmethod
    def setUpClass(cls) -> None:
        cls.block = _ci_job_blocks()["native_tools"]
        text = "\n".join(cls.block)
        matrix = re.search(r"(?m)^\s+part:\s*\[([^\]]*)\]\s*$", text)
        if matrix is None:
            raise AssertionError("native_tools must declare its matrix parts explicitly")
        cls.parts = [part.strip() for part in matrix.group(1).split(",")]
        step_indent = "      - name: "
        names = [line[len(step_indent):] for line in cls.block if line.startswith(step_indent)]
        cls.names = names
        cls.steps = {name: _ci_step(cls.block, name) for name in names}

    def conditions(self, name: str) -> list[str]:
        return [
            line.strip() for line in _required(self.steps[name], f"workflow step {name!r} is missing")
            if line.strip().startswith("if:")
        ]

    def part_of(self, name: str) -> str | None:
        conditions = self.conditions(name)
        if not conditions:
            return None
        self.assertEqual(len(conditions), 1, name)
        # Only the nightly steps may add the schedule-event suffix (#1846).
        suffix = re.escape(_NIGHTLY_ONLY_SUFFIX) if name in _NIGHTLY_STEPS else ""
        match = re.fullmatch(r"if: matrix\.part == '([A-Za-z0-9_-]+)'" + suffix, conditions[0])
        self.assertIsNotNone(match, f"{name}: a part condition must name exactly one part")
        return _matched(match).group(1)

    def test_pinned_cube_uses_the_real_presenter_in_the_routes_leg(self) -> None:
        name = "Run the pinned gu-cube player smoke"
        self.assertEqual(self.part_of(name), "routes")
        step = "\n".join(_required(self.steps[name], "missing gu-cube smoke"))
        for required in ('NK_HOMEBREW_RUNTIME_REQUIRED: "1"', "SDL_VIDEODRIVER: x11",
                         'export VK_ICD_FILENAMES="$NK_LAVAPIPE_ICD"', "xvfb-run -a",
                         "set -euo pipefail", "grep -Eq '^GU_CUBE_RUNTIME_SMOKE presents=120 "):
            self.assertIn(required, step)
        for prerequisite in ("Install PSPDEV from the checked-in lock", "Select the lavapipe Vulkan ICD"):
            self.assertLess(self.names.index(prerequisite), self.names.index(name))

    def test_a_part_proves_its_sanitizers_before_it_builds_with_them(self) -> None:
        """#2575: the proof is the part's first gate, and it covers every compiler and flag set in use."""
        # Bind the flags to each output. Two commands can share a step, or the same proof.
        recover = " -fno-sanitize-recover=all"
        atrac = "Run ATRAC3+ decoder and bridge selftests (source-owned, no game inputs)"
        expected = {
            ("Run selftest (C++ interpreter unit tests under UBSan)", "selftest"):
                ("g++", "-fsanitize=undefined,float-cast-overflow" + recover),
            ("Run portable FPU/VFPU conversion selftest under UBSan", "fp_convert_selftest_san"):
                ("gcc", "-fsanitize=undefined,float-cast-overflow" + recover),
            ("Run strbuf checked-append formatting selftest under UBSan", "strbuf_selftest_san"):
                ("gcc", "-fsanitize=undefined" + recover),
            ("Run VFPU interpreter selftest (source-owned, no game inputs)", "vfpu_interp_selftest_san"):
                ("gcc", "-fsanitize=address,undefined,float-cast-overflow" + recover),
            (atrac, "atrac3p_selftest_san"): ("gcc", "-fsanitize=address,undefined" + recover),
            (atrac, "atrac3p_bridge_selftest_san"): ("gcc", "-fsanitize=address,undefined" + recover),
        }
        flags = re.compile(r"-fsanitize=[\w,-]+(?: -f(?:no-)?sanitize[\w=,-]+)*")
        makefiles = [ROOT / "Makefile", *sorted((ROOT / "mk").glob("*.mk"))]
        # The job runs make with CC=gcc unless a step also names the flags.
        used = {("gcc", found) for path in makefiles
                for found in flags.findall(_uncommented(path.read_text(encoding="utf-8")))}
        for name in self.names:
            script = _uncommented("\n".join(_required(self.steps[name], name)))
            command = _NATIVE_SERIAL_GATES.get(name, "")
            if command.endswith((" fuzz-parsers", " native-core-tests", " psmf-media-selftest")):
                self.assertEqual(_inline_runs(script), [command], name)
            script = re.sub(" +", " ", script.replace("\\\n", " "))
            for variable, value in re.findall(r'(\w+)="(-fsanitize=[^"]+)"$', script, re.M):
                self.assertEqual(script.count(f"{variable}="), 1, name)
                script = script.replace(f"${variable} ", f"{value} ").replace(f'{variable}="{value}"', "")
            lines = script.splitlines()
            for index, line in enumerate(lines):
                output = re.search(r" -o build/(\S+)", line)
                if output and (name, output[1]) in expected:
                    actual = " ".join(re.findall(r"-f(?:no-)?sanitize\S*", line))
                    self.assertEqual((line.split()[0], actual), expected.pop((name, output[1])), name)
                    self.assertEqual(lines[index + 1].strip(), f"./build/{output[1]}", name)
                if found := flags.findall(line):
                    self.assertIn(self.part_of(name), _SANITIZER_PROOFS, f"{name}: its part proves no sanitizer")
                    compilers = re.findall(r"(?<![\w./-])(gcc|g\+\+|clang)(?= )", line)
                    self.assertEqual(len(compilers), 1, f"{name}: which compiler gets {found}?")
                    used.update((compilers[0], entry) for entry in found)
        self.assertFalse(expected, f"missing sanitizer commands: {list(expected)}")
        # Also require a liveness proof for any newly introduced flag set.
        self.assertEqual(used, set(test_native_core_build.SanitizerLivenessTests.BUILDS))
        for part, proof in _SANITIZER_PROOFS.items():
            with self.subTest(part=part):
                gates = [name for name in self.names if name not in _NATIVE_OWN_CONDITION and self.part_of(name) == part]
                self.assertEqual(gates[0], proof)
                step = _required(self.steps[proof], proof)
                self.assertIn('          NK_SANITIZERS_REQUIRED: "1"', step)
                self.assertNotIn("continue-on-error", "\n".join(step))

    def test_the_corpus_smoke_needs_a_pass_line_for_both_samples(self) -> None:
        """#2144: a smoke that could not run, or a sample the corpus records as a known failure, is no pass."""
        corpus = json.loads((ROOT / "tests/fixtures/homebrew_corpus/corpus.json").read_text(encoding="utf-8"))
        checks = {program["id"]: program["smoke_checks"] for program in corpus["programs"]}
        self.assertIn("scripted_input", checks["controller-basic"])
        self.assertIn("audio_output", checks["audio-polyphonic"])
        step = _required(self.steps[_CORPUS_SMOKE_STEP], "missing the corpus smoke")
        self.assertEqual(self.part_of(_CORPUS_SMOKE_STEP), "routes")
        self.assertIn("          SDL_VIDEODRIVER: x11", step)
        self.assertNotIn("continue-on-error", "\n".join(step))
        for prerequisite in ("Install the pinned SDL3 into the Linux prefix",
                             "Install PSPDEV from the checked-in lock", "Select the lavapipe Vulkan ICD"):
            self.assertLess(self.names.index(prerequisite), self.names.index(_CORPUS_SMOKE_STEP))
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        controller = "HOMEBREW_SMOKE program=controller-basic status=PASS"
        sound = "HOMEBREW_SMOKE program=audio-polyphonic status="
        stopped = " stage=audio_output boundary=SILENT issue=1: 0.00 s of the mix has sound (peak 0)"
        cases = (
            ("both pass", (controller, sound + "PASS"), 0, 0),
            ("a host that lacks something", ("HOMEBREW_SMOKE status=BLOCKED needs=a display (Xvfb is enough)",), 2, 2),
            ("missing sound", (controller,), 0, 1),
            ("missing controller", (sound + "PASS",), 0, 1),
            ("controller known failure", (controller.replace("PASS", "KNOWN_FAIL"), sound + "PASS"), 0, 1),
            ("a known failure", (controller, sound + "KNOWN_FAIL" + stopped), 0, 1),
            ("a failure", (controller, sound + "FAIL" + stopped), 1, 1),
        )
        stub = """
            xvfb-run() {
              mkdir -p "$RUNNER_TEMP/homebrew-smoke/logs"
              echo "end of a stage" > "$RUNNER_TEMP/homebrew-smoke/logs/compile.txt"
              echo "end of a build" > "$RUNNER_TEMP/homebrew-smoke/logs/build_X.log"
              printf "%s\\n" "$NK_TEST_RESULT"
              return "$NK_TEST_STATUS"
            }
        """
        script = textwrap.dedent("\n".join(_run_bodies(step)))
        for label, lines, status, expected in cases:
            with self.subTest(case=label), tempfile.TemporaryDirectory(prefix="corpus smoke ") as tmp:
                env = {**os.environ, "RUNNER_TEMP": _bash_path(tmp), "NK_LAVAPIPE_ICD": "icd", "PSPDEV": "pspdev",
                       "NK_TEST_RESULT": "\n".join(lines), "NK_TEST_STATUS": str(status)}
                result = subprocess.run([bash, "-c", stub + script], capture_output=True, text=True,
                                        env=env, timeout=30, check=False)
                self.assertEqual(result.returncode, expected, result.stdout + result.stderr)
                for log in ("end of a stage", "end of a build"):
                    self.assertEqual(log in result.stdout, expected != 0, "a failure, and only one, must show the logs")

    def test_the_linux_package_route_runs_in_the_routes_leg_and_a_skip_fails_it(self) -> None:
        """#4975, #4266: both route tests skip without a display or a tool, so the step needs a bare OK."""
        name = "Run the Linux player package route"
        self.assertEqual(self.part_of(name), "routes")
        step = "\n".join(line.strip() for line in _required(self.steps[name], f"missing {name!r}"))
        for required in ("test_a_packed_copy_unpacks_behind_its_card_and_goes_on_by_itself \\",
                         "SDL_VIDEODRIVER: x11", "set -euo pipefail", "timeout-minutes: 20",
                         'export VK_ICD_FILENAMES="$NK_LAVAPIPE_ICD"', "xvfb-run -a",
                         '2>&1 | tee "$log"', "tail -n 1 \"$log\" | grep -qx 'OK'"):
            self.assertIn(required, step)
        self.assertNotIn("continue-on-error", step)
        for prerequisite in ("Install the pinned SDL3 into the Linux prefix",
                             "Install and verify pinned SDL3_ttf and shaping libraries",
                             "Select the lavapipe Vulkan ICD"):
            self.assertLess(self.names.index(prerequisite), self.names.index(name))

    def test_the_cmake_release_configuration_is_built_in_its_own_tree(self) -> None:
        """#3134: the Release build type (-O3 under the top-level -Werror) broke with no hosted job
        building it; the default-type player tree does not cover it."""
        name = "Build the CMake Linux Release configuration"
        self.assertEqual(self.part_of(name), "player")
        step = "\n".join(line.strip() for line in _required(self.steps[name], f"missing {name!r}"))
        for required in ("set -euo pipefail", 'release_build="$RUNNER_TEMP/nakagawa-cmake-release"',
                         'cmake -S . -B "$release_build" -G Ninja',
                         "-DCMAKE_C_COMPILER=gcc -DCMAKE_PREFIX_PATH=/usr/local",
                         "-DBUILD_PLAYER=ON -DCMAKE_BUILD_TYPE=Release",
                         'cmake --build "$release_build" --parallel "$(nproc)"'):
            self.assertIn(required, step)
        self.assertNotIn("continue-on-error", step)
        self.assertNotIn("nakagawa-cmake-player", step)
        for prerequisite in ("Install the pinned SDL3 into the Linux prefix",
                             "Install and verify pinned SDL3_ttf and shaping libraries"):
            self.assertLess(self.names.index(prerequisite), self.names.index(name))

    def test_the_player_builds_against_the_sdl3_the_bootstrap_downloads(self) -> None:
        """#4118: no hosted job configured NK_BOOTSTRAP_SDL3=ON, so the next change that lets the
        project's -Werror reach the bootstrapped SDL3's sources again (#3614) would be found by a user.
        The player part builds that SDL3 and the player in a tree of their own. The pinned SDL3 and
        SDL3_ttf this job installs would be found first, so both lookups are turned off, the configure
        must report the bootstrap, and the build names the bootstrapped library's target."""
        name = "Build the CMake Linux player against the bootstrapped SDL3"
        self.assertEqual(self.part_of(name), "player")
        raw = _required(self.steps[name], f"missing {name!r}")
        self.assertEqual([line.strip() for line in raw if line.strip().startswith("if:")],
                         ["if: matrix.part == 'player'"])
        step = "\n".join(line.strip() for line in raw)
        for required in ("set -euo pipefail", 'bootstrap_build="$RUNNER_TEMP/nakagawa-cmake-bootstrap-sdl3"',
                         'cmake -S . -B "$bootstrap_build" -G Ninja',
                         "-DCMAKE_C_COMPILER=gcc -DBUILD_PLAYER=ON -DNK_BOOTSTRAP_SDL3=ON",
                         "-DCMAKE_DISABLE_FIND_PACKAGE_SDL3=ON -DCMAKE_DISABLE_FIND_PACKAGE_SDL3_ttf=ON",
                         'cmake --build "$bootstrap_build" --parallel "$(nproc)" --target SDL3-shared nakagawa_player'):
            self.assertIn(required, step)
        self.assertNotIn("CMAKE_PREFIX_PATH", step)
        self.assertNotIn("continue-on-error", step)
        # The configure says it bootstraps the version CMakeLists.txt pins, and the step requires that line.
        cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        pinned = _matched(re.search(r'bootstrapping pinned official release SDL3 ([0-9.]+)"', cmake)).group(1)
        self.assertIn(f'grep -Fq "bootstrapping pinned official release SDL3 {pinned}"', step)
        self.assertLess(step.index("bootstrapping pinned official release SDL3"), step.index("cmake --build"))
        for prerequisite in ("Install the pinned SDL3 into the Linux prefix",
                             "Build the CMake Linux Release configuration"):
            self.assertLess(self.names.index(prerequisite), self.names.index(name))

    def test_every_serial_gate_runs_in_exactly_one_declared_part_with_its_command(self) -> None:
        self.assertEqual(len(self.parts), len(set(self.parts)))
        self.assertEqual(len(self.names), len(set(self.names)), "a native step name repeats")
        for name, command in _NATIVE_SERIAL_GATES.items():
            with self.subTest(step=name):
                self.assertIn(name, self.steps, "a serial native gate was dropped")
                self.assertIn(command, "\n".join(
                    line.strip() for line in _required(self.steps[name], f"workflow step {name!r} is missing")
                ))
                self.assertIn(self.part_of(name), self.parts)

    def test_shared_steps_run_in_every_part_and_nothing_else_is_unconditional(self) -> None:
        for name in _NATIVE_EVERY_PART + tuple(_NATIVE_OWN_CONDITION):
            self.assertIn(name, self.steps, f"native setup step {name!r} was dropped")
        for name in self.names:
            with self.subTest(step=name):
                if name in _NATIVE_EVERY_PART:
                    self.assertEqual(self.conditions(name), [], f"{name} must run in every part")
                elif name in _NATIVE_OWN_CONDITION:
                    self.assertEqual(self.conditions(name), [_NATIVE_OWN_CONDITION[name]])
                else:
                    self.assertIn(name, _NATIVE_SERIAL_GATES, f"unclassified native step {name!r}")

    def test_title_config_behaviour_step_fails_on_any_skip(self) -> None:
        # The module skips without a native toolchain, so the step that runs it must
        # accept only unittest's bare OK, never "OK (skipped=N)".
        name = "Run title-configured HLE behaviour tests on Linux"
        step = "\n".join(_required(self.steps[name], f"workflow step {name!r} is missing"))
        self.assertIn("set -euo pipefail", step)
        self.assertNotIn("continue-on-error", step)
        self.assertIn("tail -n 1 \"$log\" | grep -qx 'OK'", step)

    def test_the_audio_steps_fail_unless_every_audio_test_ran(self) -> None:
        """#5730: the sound output selftest ran in no job. Each step runs with make replaced: a failure, and a
        run that ends before the selftest's last line, stop it. The line is the one the selftest prints."""
        source = (ROOT / "src" / "rt" / "audio_sdl3.c").read_text(encoding="utf-8")
        self.assertIn('printf("ALL AUDIO HOST TESTS PASSED\\n");', source)
        windows = _ci_job_blocks()["windows_runtime"]
        steps = {_AUDIO_STEP: _required(self.steps.get(_AUDIO_STEP), "missing Linux audio step"),
                 _WINDOWS_AUDIO_STEP: _required(_ci_step(windows, _WINDOWS_AUDIO_STEP), "missing Windows audio step")}
        self.assertEqual(self.part_of(_AUDIO_STEP), "routes")
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        stub = ('nk_make() { printf "%b" "$NK_OUTPUT"; return "$NK_STATUS"; }\n'
                'make() { nk_make; }\nmingw32-make() { nk_make; }\ncygpath() { printf "%s\\n" "${@: -1}"; }\n')
        for name, step in steps.items():
            script = textwrap.dedent("\n".join(_run_bodies(step)))
            for label, output, status, passes in (
                ("all passed", "test_a: PASS\\nALL AUDIO HOST TESTS PASSED\\n", 0, True),
                ("Windows line ends", "test_a: PASS\\r\\nALL AUDIO HOST TESTS PASSED\\r\\n", 0,
                 name == _WINDOWS_AUDIO_STEP),
                ("stopped early", "test_a: PASS\\n", 0, False),
                ("a test failed", "ALL AUDIO HOST TESTS PASSED\\n", 2, False),
            ):
                if os.name == "nt" and label == "Windows line ends" and name == _AUDIO_STEP:
                    # Git for Windows' grep drops the carriage return itself, so only a POSIX host
                    # can show that the Linux step takes no Windows line end.
                    continue
                with self.subTest(step=name, case=label), tempfile.TemporaryDirectory() as tmp:
                    env = {**os.environ, "RUNNER_TEMP": _bash_path(tmp), "NK_OUTPUT": output, "NK_STATUS": str(status)}
                    done = subprocess.run([bash, "-e", "-c", stub + script], env=env, capture_output=True, text=True,
                                          timeout=30, check=False)
                    self.assertEqual(done.returncode == 0, passes, done.stdout + done.stderr)

    def test_gl_present_uses_the_pinned_sdl3_and_mesa_software_rendering(self) -> None:
        step = _uncommented("\n".join(_required(self.steps.get(_GL_PRESENT_STEP), "missing OpenGL step")))
        self.assertEqual(self.part_of(_GL_PRESENT_STEP), "gpu")
        for setting in ('SR_WINDOW_HIDDEN: "1"', 'LIBGL_ALWAYS_SOFTWARE: "1"', "GALLIUM_DRIVER: llvmpipe",
                        'NK_GL_PRESENT_LOG: "1"',
                        'export PKG_CONFIG_PATH="/usr/local/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"'):
            self.assertIn(setting, step)
        self.assertNotIn("continue-on-error", step)
        apt = _uncommented("\n".join(_required(self.steps["Key the native apt packages"], "missing apt list")))
        for package in ("libegl-dev", "libegl-mesa0", "libgl-dev", "libgl1-mesa-dri", "libgles-dev", "libgles2"):
            self.assertIn(package, apt.split())
        sdl = _uncommented("\n".join(_required(self.steps["Key the pinned SDL3 install"], "missing SDL3 options")))
        for option in ("SDL_OFFSCREEN", "SDL_OPENGL", "SDL_OPENGLES"):
            self.assertIn(f"-D{option}=ON", sdl)

    def test_gl_present_workflow_keeps_the_test_file_class(self) -> None:
        workflow = ".github/workflows/ci.yml"
        harness = "tools/test_gl_present.py"
        blobs = {path: (ROOT / path).read_bytes() for path in (workflow, harness)}
        self.assertIsNone(provenance_ledger.rule_refusal_for_test_file(harness, blobs))

    def test_a_test_runs_last_line_is_its_verdict_also_when_a_test_prints(self) -> None:
        """#6369: many steps ask whether the last line of a run's log is OK. Failing before: what a test
        printed came after it, because Python kept it until the end, and the step failed."""
        env = dict(re.findall(r'^  (PYTHON\w+): "(.*)"$', _workflow_text("ci.yml").split("\njobs:")[0], re.M))
        checked = 0
        for job, block in _ci_job_blocks().items():
            header, *steps = re.split(r"^      - ", "\n".join(block), flags=re.M)
            for step in steps:
                if not re.search(r"tail -n 1 .*grep -qx 'OK'", step):
                    continue
                checked += 1
                effective = env.get("PYTHONUNBUFFERED")
                for scope, indent in ((header, 6), (step, 10)):
                    for value in re.findall(rf"^ {{{indent}}}PYTHONUNBUFFERED: *(.*)$", scope, re.M):
                        effective = value.strip().strip("'\"")
                self.assertEqual(effective, "1", f"{job} {step.splitlines()[0]}")
        self.assertGreaterEqual(checked, 15)
        with tempfile.TemporaryDirectory() as tmp:
            Path(tmp, "test_said.py").write_text(
                "import unittest\nclass Said(unittest.TestCase):\n    def test_it(self): print('said')\n",
                encoding="utf-8")
            ran = subprocess.run([sys.executable, "-m", "unittest", "-v", "test_said"], cwd=tmp, text=True,
                                 stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60,
                                 env={**{k: v for k, v in os.environ.items() if k != "PYTHONUNBUFFERED"}, **env})
        self.assertIn("said", ran.stdout)
        self.assertEqual(ran.stdout.splitlines()[-1], "OK", ran.stdout)

    def test_gl_present_step_requires_unskipped_llvmpipe_results_for_both_apis(self) -> None:
        step = _required(self.steps.get(_GL_PRESENT_STEP), "missing OpenGL step")
        script = textwrap.dedent("\n".join(_run_bodies(step)))
        self.assertIn("set -euo pipefail", script)
        self.assertIn("tail -n 1 \"$log\" | grep -qx 'OK'", script)
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        desktop = "API desktop-gl-3.3-core version=[4.5] renderer=[llvmpipe (LLVM)] depth=24 stencil=8"
        gles = "API gles-3.0 version=[OpenGL ES 3.2] renderer=[llvmpipe (LLVM)] depth=24 stencil=8"
        cases = (
            ("both APIs", (desktop, gles, "OK"), 0, 0),
            ("missing SDL3", ("OK (skipped=1)",), 0, 1),
            ("partial skip", (desktop, gles, "OK (skipped=1)"), 0, 1),
            ("one context missing", (desktop, "NOCONTEXT gles-3.0: context unavailable", "OK"), 0, 1),
            ("different renderer", (desktop, gles.replace("llvmpipe (LLVM)", "softpipe"), "OK"), 0, 1),
            ("test process failed", (desktop, gles, "OK"), 5, 5),
        )
        stub = 'python3() { printf "%s\\n" "$NK_TEST_RESULT"; return "$NK_TEST_STATUS"; }\n'
        with tempfile.TemporaryDirectory() as tmp:
            for label, lines, status, expected in cases:
                with self.subTest(case=label):
                    env = {**os.environ, "RUNNER_TEMP": _bash_path(tmp), "NK_TEST_RESULT": "\n".join(lines),
                           "NK_TEST_STATUS": str(status)}
                    result = subprocess.run([bash, "-c", stub + script], capture_output=True, text=True,
                                            env=env, timeout=30, check=False)
                    self.assertEqual(result.returncode, expected, result.stdout + result.stderr)

    def test_every_part_runs_a_gate_and_dependent_steps_share_a_part(self) -> None:
        used = {self.part_of(name) for name in _NATIVE_SERIAL_GATES}
        self.assertEqual(used, set(self.parts), "a declared part runs no gate, or a gate names no part")
        for earlier, later in _NATIVE_DEPENDENT_GATES:
            with self.subTest(earlier=earlier, later=later):
                self.assertEqual(self.part_of(earlier), self.part_of(later))
                self.assertLess(_ci_step_index(self.block, earlier), _ci_step_index(self.block, later))
        # The evidence upload reads the showcase step, so it must follow it.
        self.assertLess(
            _ci_step_index(self.block, "Build and run the Linux showcase headlessly"),
            _ci_step_index(self.block, "Upload the Linux showcase smoke evidence on failure"),
        )

    def test_ci_required_reads_every_part(self) -> None:
        """needs.native_tools.result aggregates the matrix: a failed part fails CI required."""
        text = "\n".join(self.block)
        self.assertIn("fail-fast: false", text)
        required = "\n".join(_ci_job_blocks()["ci_required"])
        self.assertRegex(required, r"needs: \[[^\]]*\bnative_tools\b[^\]]*\]")
        self.assertIn("NATIVE_RESULT: ${{ needs.native_tools.result }}", required)

    def test_upscalers_must_run_offscreen_on_lavapipe(self) -> None:
        for mode in ("fsr1", "anime4k"):
            step = _named_step("\n".join(self.block), f"Run {mode} display smoke on lavapipe")
            run = _step_script(step)
            self.assertIn('export VK_ICD_FILENAMES="$NK_LAVAPIPE_ICD" SDL_VIDEO_DRIVER=offscreen', run)
            self.assertIn("set -euo pipefail", run)
            self.assertIn(f'make -j4 CC=gcc display-smoke-{mode} 2>&1 | tee "$log"', run)
            self.assertIn(f"grep -q '^DISPLAY_SMOKE_{mode.upper()} status=PASS '", run)

    def test_gpu_and_routes_parts_run_exactly_their_steps_after_the_setup_they_need(self) -> None:
        """#3166: the GPU steps left translation for gpu and the two routes left player for routes.
        Each of the two runs exactly its named steps, player keeps its own, and the setup they
        need has no part condition, so it runs in every part, before them."""
        self.assertEqual(self.parts, ["core", "translation", "gpu", "player", "routes"])
        gpu = [
            "Run Linux GPU snapshot sync selftest",
            "Verify lavapipe and run GPU capture selftest",
            _GL_PRESENT_STEP,
            "Run fsr1 display smoke on lavapipe",
            "Run anime4k display smoke on lavapipe",
            "Run GPU coherence selftest on lavapipe",
            "Run GPU texture scaling selftest on lavapipe",
            _GPU_ACE_MIPS_STEP,
            _DIALOG_RENDER_STEP,
            _GPU_TWIN_MUTANTS_STEP,
            "Run the FSR 3 pass selftest on lavapipe",
            "Run the FSR 3 frame generation refusal on lavapipe",
            "Reproduce the FSR 3 shaders with the pinned DXC",
            "Reproduce the GLSL shaders with the pinned glslc",
        ]
        routes = [
            "Run the pinned gu-cube player smoke",
            _CORPUS_SMOKE_STEP,
            "Run the Linux player package route",
            "Build and run the profile-zero production route on Linux",
            _AUDIO_STEP,
            _SDL3_PYTHON_STEP,
            _SLOW_SDL3_PYTHON_STEP,
        ]
        player = [
            "Run host present pacing selftest (links SDL3)",
            "Qualify the display fixture through the player",
            "Run native player UI regressions headlessly",
            "Run Linux native player UI tests headlessly",
            "Configure, build, and test CMake Linux player",
            "Build and run the Linux showcase headlessly",
            "Smoke the CMake Linux player headlessly",
            "Stage the installed Linux player and smoke the installed binary",
        ]
        for part, expected in (("gpu", gpu), ("routes", routes)):
            with self.subTest(part=part):
                self.assertEqual([name for name in self.names if name not in _NATIVE_OWN_CONDITION
                                  and self.part_of(name) == part], expected)
        for name in player:
            with self.subTest(player=name):
                self.assertEqual(self.part_of(name), "player")
        # The showcase evidence upload reads the showcase step, which stays in player.
        self.assertEqual(self.conditions("Upload the Linux showcase smoke evidence on failure"),
                         [_NATIVE_OWN_CONDITION["Upload the Linux showcase smoke evidence on failure"]])
        # The setup the GPU and route steps read: Xvfb, lavapipe and the Vulkan tools from apt,
        # the pinned SDL3, PSPDEV, the recorded lavapipe ICD and the build directory.
        apt = "\n".join(_required(self.steps["Key the native apt packages"], "missing apt list"))
        for package in ("libvulkan-dev", "mesa-vulkan-drivers", "vulkan-tools", "vulkan-validationlayers",
                        "xauth", "xvfb"):
            self.assertRegex(apt, rf"(?<![\w-]){re.escape(package)}(?![\w-])", package)
        setup = ("Install native test dependencies", "Install the pinned SDL3 into the Linux prefix",
                 "Install and verify pinned SDL3_ttf and shaping libraries",
                 "Install PSPDEV from the checked-in lock", "Select the lavapipe Vulkan ICD",
                 "Create build directory")
        for prerequisite in setup:
            with self.subTest(setup=prerequisite):
                self.assertIn(prerequisite, _NATIVE_EVERY_PART)
                self.assertEqual(self.conditions(prerequisite), [])
                for name in gpu + routes:
                    self.assertLess(self.names.index(prerequisite), self.names.index(name), name)
        # The lavapipe and interlock check runs in the same part before every later GPU step.
        verify = self.names.index("Verify lavapipe and run GPU capture selftest")
        for name in gpu[2:]:
            self.assertLess(verify, self.names.index(name), name)


class AndroidBuildWiringTests(unittest.TestCase):
    """#360: hosted CI builds the Android launcher APK with the toolchain the Gradle files pin."""

    ci: str
    job: str
    gradle: str
    wrapper: str

    @classmethod
    def setUpClass(cls) -> None:
        cls.ci = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")
        cls.job = "\n".join(_ci_job_blocks()["android_build"])
        cls.gradle = (ROOT / "android" / "app" / "build.gradle.kts").read_text(encoding="utf-8")
        cls.wrapper = (
            ROOT / "android" / "gradle" / "wrapper" / "gradle-wrapper.properties"
        ).read_text(encoding="utf-8")

    def _pinned(self) -> dict[str, str]:
        compile_sdk = re.search(r"release\((\d+)\)\s*\{\s*minorApiLevel\s*=\s*(\d+)\s*\}", self.gradle)
        ndk = re.search(r'ndkVersion\s*=\s*"([^"]+)"', self.gradle)
        build_tools = re.search(r'buildToolsVersion\s*=\s*"([^"]+)"', self.gradle)
        cmake = re.search(r'cmake\s*\{\s*path\s*=\s*file\("CMakeLists.txt"\)\s*version\s*=\s*"([^"]+)"',
                          self.gradle)
        gradle = re.search(r"gradle-([0-9.]+)-bin\.zip", self.wrapper)
        for name, match in (("compileSdk", compile_sdk), ("ndkVersion", ndk),
                            ("buildToolsVersion", build_tools), ("cmake version", cmake),
                            ("Gradle distribution", gradle)):
            self.assertIsNotNone(match, f"android Gradle files no longer declare {name}")
        return {
            "platform": f"android-{_matched(compile_sdk).group(1)}.{_matched(compile_sdk).group(2)}",
            "ndk": _matched(ndk).group(1),
            "build_tools": _matched(build_tools).group(1),
            "cmake": _matched(cmake).group(1),
            "gradle": _matched(gradle).group(1),
        }

    def test_android_build_runs_on_hosted_ubuntu_2604(self) -> None:
        self.assertIn("    runs-on: ubuntu-26.04", self.job.splitlines())

    def test_job_installs_exactly_the_pinned_toolchain(self) -> None:
        pinned = self._pinned()
        self.assertIn(f'"platforms;{pinned["platform"]}"', self.job)
        self.assertIn(f'"build-tools;{pinned["build_tools"]}"', self.job)
        self.assertIn(f'"ndk;{pinned["ndk"]}"', self.job)
        self.assertIn(f'"cmake;{pinned["cmake"]}"', self.job)
        self.assertIn(f'test -d "$ANDROID_HOME/ndk/{pinned["ndk"]}"', self.job)
        self.assertIn(f'test -x "$ANDROID_HOME/cmake/{pinned["cmake"]}/bin/cmake"', self.job)
        # Gradle comes from the wrapper properties and is checked against their digest.
        self.assertIn("distributionSha256Sum", self.wrapper)
        self.assertIn("properties=android/gradle/wrapper/gradle-wrapper.properties", self.job)
        self.assertIn("sha256sum --check --strict", self.job)

    def test_gradle_uses_the_provisioned_temurin_jdk(self) -> None:
        job = self.job.splitlines()
        setup_name = "Install Temurin JDK for Gradle"
        build_name = "Build the Android launcher APK for arm64-v8a"
        setup = "\n".join(_required(_ci_step(job, setup_name), setup_name))
        build = "\n".join(_required(_ci_step(job, build_name), build_name))
        self.assertLess(_ci_step_index(job, setup_name), _ci_step_index(job, build_name))
        self.assertRegex(setup, r"uses: actions/setup-java@[a-f0-9]{40}\b")
        self.assertIn("distribution: temurin", setup)
        self.assertIn("java-version: '27.0.1.1+4'", setup)
        self.assertIn("set-default: false", setup)
        self.assertIn('export JAVA_HOME="$JAVA_HOME_27_X64"', build)

    def test_docs_name_the_same_toolchain(self) -> None:
        pinned = self._pinned()
        docs = (ROOT / "docs" / "ANDROID_DEVELOPMENT.md").read_text(encoding="utf-8")
        for text in (f"`{pinned['platform']}`", f"build-tools {pinned['build_tools']}",
                     f"CMake {pinned['cmake']}", f"NDK {pinned['ndk']}",
                     f"Gradle {pinned['gradle']}"):
            self.assertIn(text, docs)
        self.assertIn("Android launcher build", docs)

    def test_job_builds_and_checks_the_arm64_launcher(self) -> None:
        self.assertIn("gradle --no-daemon -p android assembleDebug -Pnk.abis=arm64-v8a", self.job)
        for library in ("libmain.so", "libSDL3.so", "libSDL3_ttf.so"):
            self.assertIn(library, self.job)
        self.assertIn("lib/arm64-v8a/$library", self.job)
        self.assertIn("persist-credentials: false", self.job)
        self.assertIn("contents: read", self.job)
        self.assertIn("needs.classify.outputs.run_native == 'true'", self.job)

    def test_job_keeps_the_apk_for_a_phone(self) -> None:
        """The debug APK is kept as an artifact, so it can be installed on a phone without a PC
        build (docs/ANDROID_DEVELOPMENT.md, "Test on a device")."""
        step = _ci_step(_ci_job_blocks()["android_build"],
                        "Keep the debug APK for installing on a phone")
        self.assertIsNotNone(step, "android_build must upload the debug APK")
        assert step is not None
        text = "\n".join(step)
        self.assertRegex(text, r"uses: actions/upload-artifact@[0-9a-f]{40} # v\d")
        self.assertIn("name: nakagawa-android-arm64-debug", text)
        self.assertIn("path: android/app/build/outputs/apk/debug/app-debug.apk", text)
        self.assertIn("if-no-files-found: error", text)
        docs = (ROOT / "docs" / "ANDROID_DEVELOPMENT.md").read_text(encoding="utf-8")
        self.assertIn("## Test on a device", docs)
        self.assertIn("`nakagawa-android-arm64-debug`", docs)

    def test_job_builds_and_checks_the_showcase_for_arm64(self) -> None:
        """#3444 stage 1: the job compiles the showcase packages' generated C for
        aarch64-linux-android with the NDK Clang at the API level a title library links for
        (tools/nk_cli.py ANDROID_TITLE_API, no higher than the app's minSdk), against the SDL3 the
        APK just built, and requires tools/test_android_build.py's library checks to run."""
        block = _ci_job_blocks()["android_build"]
        names = ["Set up Python", "Install the pinned CMake", "Build the Android launcher APK for arm64-v8a",
                 "Keep the debug APK for installing on a phone",
                 "Install PSPDEV from the checked-in lock",
                 "Build the showcase packages for arm64 Android",
                 "Check the showcase title libraries"]
        positions = [_ci_step_index(block, name) for name in names]
        self.assertEqual(positions, sorted(positions), "Python installs CMake before Gradle and builds the showcase after")
        # PSPDEV comes from the same checked-in lock, by the same step, as in native_tools. A
        # step's lines run to the next step, so the next step's leading comments are left out.
        def pspdev(job: str) -> list[str]:
            step = _required(_ci_step(_ci_job_blocks()[job], "Install PSPDEV from the checked-in lock"), job)
            return [line for line in step if line.strip() and not line.lstrip().startswith("#")]

        self.assertEqual(pspdev("android_build"), pspdev("native_tools"))
        python = "\n".join(_required(_ci_step(block, "Set up Python"), "Set up Python"))
        self.assertRegex(python, r"uses: actions/setup-python@[0-9a-f]{40} # v\d")
        min_sdk = int(_matched(re.search(r"minSdk\s*=\s*(\d+)", self.gradle)).group(1))
        nk_cli = (ROOT / "tools" / "nk_cli.py").read_text(encoding="utf-8")
        title_api = int(_matched(re.search(r"(?m)^ANDROID_TITLE_API = (\d+)\b", nk_cli)).group(1))
        # A title library built for a higher API than the app's minimum would not load on every
        # device the app installs on.
        self.assertLessEqual(title_api, min_sdk)
        build = "\n".join(_required(_ci_step(block, "Build the showcase packages for arm64 Android"),
                                    "showcase build step"))
        self.assertIn("tests/fixtures/showcase/showcase.py build-prx --out-dir", build)
        self.assertIn("tests/fixtures/showcase/showcase.py build --target android --prebuilt-prx-dir", build)
        self.assertIn(f"bin/aarch64-linux-android{title_api}-clang", build)
        self.assertIn('"$ANDROID_HOME/ndk/$ndk_version/', build)
        self.assertIn(f'ndk_version={self._pinned()["ndk"]}', build)
        # The SDL3 the packages link against is the APK's own, with the headers Gradle fetched.
        self.assertIn("lib/arm64-v8a/libSDL3.so", build)
        self.assertIn('ANDROID_SDL3_INCLUDE="$RUNNER_TEMP/android-deps/SDL/include"', build)
        self.assertIn('"-Pnk.depsDir=$RUNNER_TEMP/android-deps"', self.job)
        check = "\n".join(_required(_ci_step(block, "Check the showcase title libraries"), "check step"))
        self.assertIn('NK_ANDROID_SHOWCASE_REQUIRED: "1"', check)
        for variable in ("NK_ANDROID_SHOWCASE_DEMO_ROOT", "ANDROID_SDL3_LIBDIR", "NK_ANDROID_NDK_STUB_DIR"):
            self.assertIn(f"{variable}=", check)
        self.assertIn(f"sysroot/usr/lib/aarch64-linux-android/{title_api}", check)
        self.assertIn("-m unittest -v tools.test_android_build.AndroidShowcaseBuildTests", check)

    APK_STEPS: ClassVar[dict[str, str]] = {
        # #4644: the APK licence-text check, and #4977: the Build for Android export route.
        "Check the licence texts in the debug APK": "AndroidApkLicenceTextTests",
        "Run the Build for Android export route": "AndroidPackageExportRouteTests",
    }

    def test_job_runs_the_tests_that_need_a_jdk_and_a_skip_there_fails(self) -> None:
        """#5498: the self-hosted pool has no JDK, so a landing batch skipped every test that compiles the
        app's Java, and two pull requests that did not fit together landed green (#5495)."""
        name = "Run the Android tests that need a JDK or the NDK compiler"
        key = f"android_build: {name}"
        block = _ci_job_blocks()["android_build"]
        self.assertLess(_ci_step_index(block, "Set up Python"), _ci_step_index(block, name))
        self.assertLess(_ci_step_index(block, "Install the pinned Android SDK packages"), _ci_step_index(block, name))
        step = _named_step("\n".join(block), name)
        self.assertNotIn("if", _step_fields(step))
        self.assertNotIn("continue-on-error", _step_fields(step))
        script = _step_script(step)
        self.assertIn("set -euo pipefail", script)
        self.assertIn(f'ndk_version={self._pinned()["ndk"]}', script)
        self.assertRegex(script, r"(?m)^PYTHONPATH=tools python3 -m ci_test_shards --run android_build \\\n"
                                 rf"  --step '{re.escape(key)}'$")
        data = ci_test_shards.load_weight_data()
        listed = ci_test_shards.tests_run_in(key, data)
        # Whole modules, so a new test that needs a JDK runs here without an edit.
        for module in ("test_android_build", "test_android_toolchain"):
            self.assertIn(module, listed)
        messages = [("test_android_build.AndroidTitleLibraryTests", "a JDK (javac) is required"),
                    ("test_android_toolchain.ToolchainArchiveTests.test_a_link_is_refused", "needs a JDK")]
        for entry in data.allowed_skips:
            if entry.runs_in == key:
                messages += [(test, entry.reason) for test in entry.tests]
        others = [entry for entry in data.allowed_skips if entry.runs_in != key]
        self.assertEqual(ci_test_shards.unexpected_skips(
            messages, others, job="android_build", runner="github-hosted"), list(dict.fromkeys(messages)))
        # The pool may skip them, and a hosted shard, which has a JDK, may not.
        jdk = messages[:2]
        for runner, unexpected in (("self-hosted", []), ("github-hosted", jdk)):
            with self.subTest(runner=runner):
                self.assertEqual(ci_test_shards.unexpected_skips(
                    jdk, data.allowed_skips, job="python_tools", runner=runner), unexpected)

    def test_job_runs_the_licence_check_and_the_export_route_on_the_apk_it_built(self) -> None:
        """#4644, #4977: both tests reported NOT_RUN in every hosted run, because no job named an APK.
        The job now runs each on the APK it built, after the showcase check, required: a missing input
        fails the test, and the step passes only on unittest's bare OK, so no skip is reported green."""
        block = _ci_job_blocks()["android_build"]
        text = "\n".join(block)
        positions = [_ci_step_index(block, name) for name in
                     ("Build the Android launcher APK for arm64-v8a", "Check the showcase title libraries",
                      *self.APK_STEPS)]
        self.assertEqual(positions, sorted(positions))
        apk = 'NK_ANDROID_EXPORT_APK="$GITHUB_WORKSPACE/android/app/build/outputs/apk/debug/app-debug.apk"'
        self.assertIn("path: android/app/build/outputs/apk/debug/app-debug.apk", text)
        for name, test_class in self.APK_STEPS.items():
            with self.subTest(step=name):
                step = _named_step(text, name)
                fields = _step_fields(step)
                self.assertNotIn("if", fields)
                self.assertNotIn("continue-on-error", fields)
                self.assertIn('NK_ANDROID_EXPORT_REQUIRED: "1"', step)
                script = _step_script(step)
                self.assertIn("set -euo pipefail", script)
                self.assertIn(apk, script)
                self.assertIn(f"python3 -m unittest -v tools.test_android_build.{test_class} 2>&1 | tee", script)
        licence = _step_script(_named_step(text, "Check the licence texts in the debug APK"))
        # The SDL3_ttf texts are checked byte for byte against the checkout Gradle fetched.
        self.assertIn('"-Pnk.depsDir=$RUNNER_TEMP/android-deps"', self.job)
        self.assertIn('NK_ANDROID_DEPS_DIR="$RUNNER_TEMP/android-deps"', licence)
        export = _step_script(_named_step(text, "Run the Build for Android export route"))
        # The pinned NDK, not the runner image's ANDROID_NDK_HOME, which the build would look at first.
        self.assertIn(f'ndk_version={self._pinned()["ndk"]}', export)
        self.assertIn('ndk="$ANDROID_HOME/ndk/$ndk_version"', export)
        self.assertIn('ANDROID_NDK_HOME="$ndk" ANDROID_NDK_ROOT="$ndk"', export)
        self.assertIn('ANDROID_SDL3_INCLUDE="$RUNNER_TEMP/android-deps/SDL/include"', export)

    def test_the_apk_steps_pass_only_on_a_bare_ok(self) -> None:
        """Each APK step runs with python3 replaced by unittest's last line for each outcome: a skip that
        reached the end anyway, a failure or an error fails the step, and only a bare OK passes."""
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        text = "\n".join(_ci_job_blocks()["android_build"])
        outcomes = {"OK": 0, "OK (skipped=1)": 1, "FAILED (failures=1)": 1, "FAILED (errors=1)": 1}
        for name in self.APK_STEPS:
            script = _step_script(_named_step(text, name))
            for last, status in outcomes.items():
                with self.subTest(step=name, last=last), tempfile.TemporaryDirectory(prefix="apk step ") as tmp:
                    failed = last.startswith("FAILED")
                    stub = f'python3() {{ printf "Ran 1 test\\n\\n%s\\n" "{last}"; return {int(failed)}; }}\n'
                    env = {**os.environ, "RUNNER_TEMP": _bash_path(tmp), "GITHUB_WORKSPACE": _bash_path(tmp),
                           "ANDROID_HOME": _bash_path(tmp)}
                    done = subprocess.run([bash, "--noprofile", "--norc", "-e", "-c", stub + script], env=env,
                                          capture_output=True, text=True, timeout=60)
                    self.assertEqual(done.returncode, status, done.stdout + done.stderr)
                    if last == "OK (skipped=1)":
                        self.assertIn("must run without a skip", done.stderr)

    def test_the_emulator_job_plays_the_built_apk_and_export_and_blocks_nothing(self) -> None:
        """#4972: android_emulator starts the APK android_build built and imports the game its export
        route built with it. It runs where android_build does, but only nightly and on a manual run,
        after it succeeded, and no aggregate reads it (docs/CI.md, "Android emulator smoke")."""
        blocks = _ci_job_blocks()
        build, smoke = blocks["android_build"], blocks["android_emulator"]
        text = "\n".join(smoke)
        nightly = "(github.event_name == 'schedule' || github.event_name == 'workflow_dispatch')"
        self.assertEqual(_job_if(smoke), f"{_job_if(build)} && needs.android_build.result == 'success' && {nightly}")
        self.assertIn("    needs: [classify, android_build]", smoke)
        self.assertIn("    runs-on: ubuntu-26.04", smoke)
        self.assertNotIn("continue-on-error", text)
        for reader in ("\n".join(blocks["ci_required"]), "\n".join(blocks["ci_quick"]),
                       (ROOT / "tools" / "ci_required.py").read_text(encoding="utf-8")):
            self.assertNotIn("android_emulator", reader)
        # The export route writes the payload, the artifact carries it and the smoke reads it.
        route = _named_step("\n".join(build), "Run the Build for Android export route")
        self.assertIn("NK_ANDROID_SMOKE_DIR: >-", route)
        self.assertIn("format('{0}/android-smoke', runner.temp) || '' }}", route)
        keep = _named_step("\n".join(build), "Keep the exported test game for the emulator smoke")
        for step in (route, keep):
            self.assertIn("github.event_name == 'schedule' || github.event_name == 'workflow_dispatch'", step)
        self.assertIn("path: ${{ runner.temp }}/android-smoke", keep)
        apk = "\n".join(_required(_ci_step(build, "Keep the debug APK for installing on a phone"), "APK upload"))
        for upload, download, path, argument in (
                (apk, "Fetch the debug APK", "apk", '--apk "$RUNNER_TEMP/apk/app-debug.apk"'),
                (keep, "Fetch the exported test game", "android-smoke", '--payload "$RUNNER_TEMP/android-smoke"')):
            with self.subTest(step=download):
                name = _matched(re.search(r"(?m)^          name: (\S+)$", upload)).group(0)
                step = _named_step(text, download)
                self.assertIn(name, step)
                self.assertIn(f"path: ${{{{ runner.temp }}}}/{path}", step)
                self.assertIn(argument, text)
        # Without this rule the runner's user cannot open /dev/kvm, and -accel on stops the emulator.
        kvm = _named_step(text, "Let the runner's user open KVM")
        self.assertIn('KERNEL=="kvm", GROUP="kvm", MODE="0666"', kvm)
        self.assertIn("| sudo tee /etc/udev/rules.d/", kvm)
        self.assertLess(kvm.index("udevadm control --reload-rules"), kvm.index("udevadm trigger --name-match=kvm"))
        self.assertLess(text.index(kvm), text.index("Import and play the test game in the app"))
        self.assertIn("assembleDebugAndroidTest", route)
        # The steps' limits end before the job's, so the log and the screens are kept then too
        # (tools/test_android_build.py holds each to its smoke's waits); so they are from a failed run.
        limit = re.compile(r"(?m)^ +timeout-minutes: (\d+)$")
        own = [int(_matched(limit.search(_named_step(text, name))).group(1)) for name in self._SMOKES]
        self.assertGreaterEqual(int(_matched(limit.search(text)).group(1)), sum(own) + 10)
        self.assertIn("if: ${{ !cancelled() }}", _named_step(text, "Keep the smoke's logs and screens"))

    _SMOKES = {"Import and play the test game in the app": "app-smoke",
               "Add the build through Android's file picker": "picker-smoke"}

    def test_each_smoke_ends_its_step_with_its_own_exit_code(self) -> None:
        """The two steps run with stand-ins for the emulator, adb and Python. The second runs only after a
        green first one, on an emulator without the app.

        Mutants killed: the first step's status dropped (|| true), and a failed uninstall passed over."""
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        text = "\n".join(_ci_job_blocks()["android_emulator"])
        first, second = (_named_step(text, name) for name in self._SMOKES)
        self.assertLess(text.index(first), text.index(second))
        self.assertNotIn("if", _step_fields(second))
        # The background emulator may not have made its log yet when a smoke fails at once.
        self.assertLess(first.index(': > "$RUNNER_TEMP/smoke-evidence/emulator.txt"'), first.index("nohup "))
        for step, smoke in zip((first, second), self._SMOKES.values(), strict=True):
            for uninstall, status in ((0, 0), (0, 2), *([(1, 0)] if step is second else [])):
                with self.subTest(smoke=smoke, uninstall=uninstall, status=status), \
                        tempfile.TemporaryDirectory(prefix="smoke step ") as tmp:
                    root = Path(tmp)
                    for tool, body in (("emulator/emulator", "echo the emulator speaks"),
                                       ("platform-tools/adb", f'echo "adb $*" >> "$RUNNER_TEMP/calls"\nexit {uninstall}')):
                        (root / tool).parent.mkdir()
                        (root / tool).write_text(f"#!/bin/sh\n{body}\n", encoding="utf-8", newline="\n")
                        (root / tool).chmod(0o755)
                    stub = f'python3() {{ echo "$*" >> "$RUNNER_TEMP/calls"; return {status}; }}\n'
                    done = subprocess.run(
                        [bash, "--noprofile", "--norc", "-e", "-c", stub + _step_script(step)], capture_output=True,
                        text=True, env={**os.environ, "RUNNER_TEMP": _bash_path(tmp), "ANDROID_HOME": _bash_path(tmp)},
                        timeout=60)
                    self.assertEqual(done.returncode, uninstall or status, done.stdout + done.stderr)
                    calls = (root / "calls").read_text(encoding="utf-8").splitlines()
                    if step is second:
                        self.assertEqual(calls.pop(0), "adb uninstall io.github.jstar269.nakagawa")
                    evidence = "smoke-evidence" + ("/picker" if step is second else "")
                    test = f' --test-apk {_bash_path(tmp)}/android-smoke/picker.apk' if step is second else ""
                    self.assertEqual(calls, [] if uninstall else [
                        f"tools/android_test_runner.py {smoke} --apk {_bash_path(tmp)}/apk/app-debug.apk "
                        f"--payload {_bash_path(tmp)}/android-smoke{test} --artifacts {_bash_path(tmp)}/{evidence}"])

    def test_the_emulator_image_runs_the_apps_android_and_its_pins_are_documented(self) -> None:
        """The image is the Android version the app is compiled for, a Google APIs one, since only
        those translate arm64 code; CI.md names each package with the revision the job expects."""
        install = _step_script(_named_step("\n".join(_ci_job_blocks()["android_emulator"]),
                                           "Install the emulator and its Android 17 image"))
        platform = self._pinned()["platform"]
        self.assertIn(f'image="system-images;{platform};google_apis;x86_64"', install)
        revisions = dict(re.findall(r"(?m)^((?:platform-tools|emulator|system-images/\S+)) ([0-9.]+)$", install))
        self.assertEqual(set(revisions), {"platform-tools", "emulator", f"system-images/{platform}/google_apis/x86_64"})
        section = _markdown_section((ROOT / "docs" / "CI.md").read_text(encoding="utf-8"),
                                    "### Android emulator smoke")
        for folder, revision in revisions.items():
            with self.subTest(package=folder):
                self.assertIn(f"`{folder.replace('/', ';')}` revision {revision}", " ".join(section.split()))

    def test_the_emulator_job_warns_about_another_revision_and_goes_on(self) -> None:
        """The install step run with stand-ins for the SDK's tools, on an image that sets XDG_CONFIG_HOME
        as GitHub's do. The avdmanager stand-in puts the device where command-line tools 20.0 do, and the
        next step must get the same folder, or its emulator does not know the device."""
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        script = _step_script(_named_step("\n".join(_ci_job_blocks()["android_emulator"]),
                                          "Install the emulator and its Android 17 image"))
        revisions = dict(re.findall(r"(?m)^((?:platform-tools|emulator|system-images/\S+)) ([0-9.]+)$", script))
        for newer in (None, "emulator"):
            with self.subTest(newer=newer), tempfile.TemporaryDirectory(prefix="emulator step ") as tmp:
                root = Path(tmp)
                for folder, revision in revisions.items():
                    (root / folder).mkdir(parents=True)
                    (root / folder / "source.properties").write_text(
                        f"Pkg.Desc=x\nPkg.Revision={'99.0' if folder == newer else revision}\n", encoding="utf-8")
                tools = root / "cmdline-tools" / "latest" / "bin"
                tools.mkdir(parents=True)
                for tool, body in (("sdkmanager", "exit 0"), ("avdmanager", (
                        'avds="${XDG_CONFIG_HOME:-$HOME}/.android/avd"\n'
                        '[ ! -d "${ANDROID_AVD_HOME:-}" ] || avds=$ANDROID_AVD_HOME\n'
                        'mkdir -p "$avds/nk-smoke.avd"\n'
                        "printf '%s\\n' hw.lcd.width=320 disk.dataPartition.size=6G abi.type=x86_64 "
                        '> "$avds/nk-smoke.avd/config.ini"'))):
                    (tools / tool).write_text(f"#!/bin/sh\n{body}\n", encoding="utf-8", newline="\n")
                    (tools / tool).chmod(0o755)
                (root / ".config").mkdir()
                github_env = root / "github_env"
                github_env.touch()
                env = {**os.environ, "ANDROID_HOME": _bash_path(tmp), "HOME": _bash_path(tmp),
                       "XDG_CONFIG_HOME": _bash_path(root / ".config"), "GITHUB_ENV": _bash_path(github_env)}
                env.pop("ANDROID_AVD_HOME", None)
                done = subprocess.run([bash, "--noprofile", "--norc", "-e", "-c", script], capture_output=True, text=True,
                                      env=env, timeout=60)
                self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
                [config] = root.rglob("config.ini")
                self.assertEqual(github_env.read_text(encoding="utf-8").strip(),
                                 f"ANDROID_AVD_HOME={_bash_path(config.parent.parent)}")
                self.assertEqual("::warning::" in done.stdout, newer is not None, done.stdout)
                self.assertEqual(sorted(config.read_text(encoding="utf-8").split()), sorted([
                    "abi.type=x86_64", "hw.lcd.width=1280", "hw.lcd.height=720", "hw.lcd.density=160",
                    "hw.keyboard=yes", "disk.dataPartition.size=4G"]))

    def test_ci_required_reads_the_android_build(self) -> None:
        required_job = "\n".join(_ci_job_blocks()["ci_required"])
        self.assertRegex(required_job, r"needs: \[[^\]]*\bandroid_build\b[^\]]*\]")
        self.assertIn("ANDROID_RESULT: ${{ needs.android_build.result }}", required_job)
        required = (ROOT / "tools" / "ci_required.py").read_text(encoding="utf-8")
        self.assertIn('("android-build", "ANDROID_RESULT", "RUN_NATIVE")', required)


def _step_env_value(step: list[str], key: str) -> str:
    """One step-level `env:` value written as a `|` block, with its lines dedented."""
    header = next(i for i, line in enumerate(step) if line.strip() == f"{key}: |")
    indent = len(step[header]) - len(step[header].lstrip()) + 2
    body: list[str] = []
    for line in step[header + 1:]:
        if line.strip() and not line.startswith(" " * indent):
            break
        body.append(line[indent:])
    while body and not body[-1].strip():
        body.pop()
    return "".join(line + "\n" for line in body)


# A stand-in for gradle: each call appends its user home to the log; the first
# NK_TEST_FAILURES calls print NK_TEST_MESSAGE and exit 1, later calls succeed.
_GRADLE_STUBS = {
    "gradle": (
        '#!/bin/bash\nn=$(( $(cat "$NK_TEST_COUNT" 2>/dev/null || echo 0) + 1 )); echo "$n" > "$NK_TEST_COUNT"\n'
        'echo "gradle ${GRADLE_USER_HOME:-default} $*" >> "$NK_TEST_LOG"\n'
        'if [ "$n" -le "$NK_TEST_FAILURES" ]; then\n'
        '  printf \'FAILURE: Build failed with an exception.\\n\\n* What went wrong:\\n%s\\n\' "$NK_TEST_MESSAGE" >&2\n'
        '  exit 1\nfi\necho "BUILD SUCCESSFUL"\n'
    ),
    "sleep": '#!/bin/sh\necho "sleep $*" >> "$NK_TEST_LOG"\n',
}

# Messages from a repository that did not answer or answered wrongly: retried.
_GRADLE_TRANSIENT = (
    "Could not resolve all artifacts for configuration 'classpath'.\n"
    "   > Could not find org.jetbrains.kotlin:kotlin-stdlib:2.3.0.",
    "Could not resolve all artifacts for configuration 'classpath'.\n"
    "   > Could not resolve com.google.guava:guava:33.4.0-jre.\n"
    "      > Could not get resource 'https://repo.maven.apache.org/maven2/com/google/guava/guava/33.4.0-jre/"
    "guava-33.4.0-jre.pom'.",
    "   > Could not GET 'https://dl.google.com/dl/android/maven2/com/android/tools/build/gradle/9.5.1/"
    "gradle-9.5.1.pom'. Received status code 503 from server: Service Unavailable",
    "   > Could not HEAD 'https://repo.maven.apache.org/maven2/org/ow2/asm/asm/9.8/asm-9.8.jar'.",
    "   > Could not parse POM https://dl.google.com/dl/android/maven2/com/android/tools/sdk-common/32.5.1/"
    "sdk-common-32.5.1.pom",
    "   > Could not GET 'https://repo.maven.apache.org/maven2/commons-io/commons-io/2.18.0/"
    "commons-io-2.18.0.pom'.\n      > Read timed out",
    "Plugin [id: 'com.android.application', version: '9.5.1'] was not found in any of the following sources:",
)

# Failures of the build itself, including ones worded like a lookup: never retried.
_GRADLE_PERMANENT = (
    "Execution failed for task ':app:compileDebugJavaWithJavac'.\n"
    "> Compilation failed; see the compiler error output for details.",
    "Execution failed for task ':app:buildCMakeDebug[arm64-v8a]'.\n"
    "  Could not find a package configuration file provided by \"SDL3\" with any of the following names:",
    "  Could not find toolchain file: /opt/ndk/build/cmake/android.toolchain.cmake",
    "Could not resolve all files for configuration ':app:debugRuntimeClasspath'.\n"
    "   > Could not resolve project :player.",
    "Could not determine the dependencies of task ':app:compileDebugKotlin'.",
)


class GradleRetryHelperTests(unittest.TestCase):
    """The Android build's Gradle helper (NK_GRADLE_RETRY), run as the step runs it, against a stub.

    On 2026-11-20 a short outage of the public Maven repositories failed the Android launcher
    build of a landing batch that did not touch Android, which cost the batch's whole run.
    """

    STEP = "Build the Android launcher APK for arm64-v8a"
    COMMAND = ("gradle", "--no-daemon", "-p", "android", "assembleDebug", "-Pnk.abis=arm64-v8a")

    step: ClassVar[list[str]]
    helper: ClassVar[str]
    github_output: Path

    @classmethod
    def setUpClass(cls) -> None:
        step = _ci_step(_ci_job_blocks()["android_build"], cls.STEP)
        assert step is not None, f"android_build has no step {cls.STEP!r}"
        cls.step = step
        cls.helper = _step_env_value(step, "NK_GRADLE_RETRY")

    def run_helper(self, failures: int, message: str = "",
                   command: Sequence[str] = COMMAND) -> tuple[subprocess.CompletedProcess[str], list[str]]:
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        holder = tempfile.TemporaryDirectory()
        self.addCleanup(holder.cleanup)
        scratch = Path(holder.name)
        stubs = scratch / "bin"
        stubs.mkdir()
        for name, body in _GRADLE_STUBS.items():
            (stubs / name).write_bytes(body.encode("utf-8"))
            (stubs / name).chmod(0o755)
        log = scratch / "log"
        log.write_text("", encoding="utf-8")
        # The step's output file, which the helper writes `attempts` to on success.
        self.github_output = scratch / "github_output"
        self.github_output.write_text("", encoding="utf-8")
        env = {key: value for key, value in os.environ.items() if key != "GRADLE_USER_HOME"}
        env.update({
            "GITHUB_OUTPUT": _bash_path(self.github_output),
            "NK_GRADLE_RETRY": self.helper,
            "NK_TEST_STUBS": _bash_path(stubs),
            "NK_TEST_LOG": _bash_path(log),
            "NK_TEST_COUNT": _bash_path(scratch / "count"),
            "NK_TEST_FAILURES": str(failures),
            "NK_TEST_MESSAGE": message,
        })
        # The step's own invocation, with the stubs first on PATH.
        wrapper = 'export PATH="$NK_TEST_STUBS:$PATH"; bash -c "$NK_GRADLE_RETRY" nk-gradle-retry "$@"'
        done = subprocess.run([bash, "-c", wrapper, "wrapper", *command], capture_output=True, text=True,
                              env=env, timeout=120, check=False)
        return done, log.read_text(encoding="utf-8").splitlines()

    def test_the_step_builds_through_the_helper(self) -> None:
        text = "\n".join(self.step)
        self.assertIn('bash -c "$NK_GRADLE_RETRY" nk-gradle-retry \\\n'
                      '            gradle --no-daemon -p android assembleDebug -Pnk.abis=arm64-v8a \\\n', text)
        self.assertEqual(text.count("gradle --no-daemon"), 1, "the build runs only through the helper")
        # Three attempts, a pause before each retry, and nothing that skips or relaxes a check.
        self.assertIn("for attempt in 1 2 3; do", self.helper)
        self.assertIn('sleep "$((30 * attempt))"', self.helper)
        for banned in ("continue-on-error", "--refresh-dependencies", "--offline", "|| true"):
            with self.subTest(banned=banned):
                self.assertNotIn(banned, text)

    def test_a_short_outage_succeeds_on_a_retry_with_an_empty_user_home(self) -> None:
        done, log = self.run_helper(2, _GRADLE_TRANSIENT[0])
        self.assertEqual(done.returncode, 0, done.stderr)
        calls = [line for line in log if line.startswith("gradle ")]
        self.assertEqual(len(calls), 3, log)
        for call in calls:
            self.assertTrue(call.endswith(" " + " ".join(self.COMMAND[1:])), call)
        homes = [call.split()[1] for call in calls]
        self.assertEqual(homes[0], "default")
        self.assertNotIn("default", homes[1:])
        self.assertEqual(len(set(homes)), 3, homes)
        self.assertEqual([line for line in log if line.startswith("sleep ")], ["sleep 30", "sleep 60"])
        self.assertEqual(done.stderr.count("::warning::nk-gradle-retry: attempt "), 2, done.stderr)
        self.assertIn("BUILD SUCCESSFUL", done.stdout)
        # #3545: a build that needed a retry never feeds the dependency store's save.
        self.assertEqual(self.github_output.read_text(encoding="utf-8"), "attempts=3\n")

    def test_a_first_attempt_success_records_one_attempt(self) -> None:
        done, log = self.run_helper(0)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(log, [f"gradle default {' '.join(self.COMMAND[1:])}"])
        self.assertEqual(self.github_output.read_text(encoding="utf-8"), "attempts=1\n")

    def test_an_outage_past_the_bound_fails_the_step(self) -> None:
        done, log = self.run_helper(99, _GRADLE_TRANSIENT[0])
        self.assertEqual(done.returncode, 1)
        self.assertEqual(sum(line.startswith("gradle ") for line in log), 3)
        self.assertEqual([line for line in log if line.startswith("sleep ")], ["sleep 30", "sleep 60"])
        self.assertIn("::error::nk-gradle-retry: fetching the build's dependencies failed on every attempt",
                      done.stderr)
        self.assertEqual(self.github_output.read_text(encoding="utf-8"), "")

    def test_a_build_failure_is_not_retried(self) -> None:
        done, log = self.run_helper(1, _GRADLE_PERMANENT[0])
        self.assertEqual(done.returncode, 1)
        self.assertEqual(log, [f"gradle default {' '.join(self.COMMAND[1:])}"])
        self.assertNotIn("nk-gradle-retry", done.stderr)
        self.assertIn("Compilation failed", done.stdout)
        self.assertEqual(self.github_output.read_text(encoding="utf-8"), "")

    def test_each_repository_error_is_retried(self) -> None:
        for message in _GRADLE_TRANSIENT:
            with self.subTest(message=message.splitlines()[-1]):
                done, log = self.run_helper(1, message)
                self.assertEqual(done.returncode, 0, done.stderr)
                self.assertEqual(sum(line.startswith("gradle ") for line in log), 2)

    def test_lookup_wording_from_the_build_itself_is_not_retried(self) -> None:
        for message in _GRADLE_PERMANENT:
            with self.subTest(message=message.splitlines()[-1]):
                done, log = self.run_helper(1, message)
                self.assertEqual(done.returncode, 1)
                self.assertEqual(sum(line.startswith("gradle ") for line in log), 1)

    def test_no_command_is_a_usage_error(self) -> None:
        done, log = self.run_helper(0, command=())
        self.assertEqual(done.returncode, 2)
        self.assertEqual(log, [])


_GRADLE_VERIFICATION = "{https://schema.gradle.org/dependency-verification}"
_GRADLE_STORE_PATH = "path: ${{ runner.temp }}/gradle-home/caches/modules-2"
_GRADLE_STORE_SAVE_CONDITION = (
    "if: >- ${{ needs.classify.outputs.save_compiler_cache == 'true' && "
    "steps.gradle-deps.outputs.cache-hit != 'true' && "
    "steps.android-build.outputs.attempts == '1' }}"
)


class AndroidGradleDependencyStoreTests(unittest.TestCase):
    """#3545: the Android build verifies every dependency against committed SHA-256 sums, and
    only then keeps Gradle's dependency store between runs.

    Maven Central refused whole Android builds with HTTP 429, because every attempt downloaded
    every plugin and library. The store is cached, as the Windows compiler cache is: restored in
    every run, saved only by a trusted run on main. A restored file is trusted no more than a
    downloaded one, because Gradle checks each against android/gradle/verification-metadata.xml
    in strict mode.
    """

    METADATA = ROOT / "android" / "gradle" / "verification-metadata.xml"
    RESTORE = "Restore the Gradle dependency store"
    BUILD = "Build the Android launcher APK for arm64-v8a"
    TRIM = "Keep only the Gradle dependency store for the main save"
    SAVE = "Save the Gradle dependency store from a main run"

    block: ClassVar[list[str]]
    restore: ClassVar[str]
    build: ClassVar[str]
    trim: ClassVar[str]
    save: ClassVar[str]

    @classmethod
    def setUpClass(cls) -> None:
        cls.block = _ci_job_blocks()["android_build"]
        cls.restore = "\n".join(_ci_step(cls.block, cls.RESTORE) or [])
        cls.build = "\n".join(_ci_step(cls.block, cls.BUILD) or [])
        cls.trim = "\n".join(_ci_step(cls.block, cls.TRIM) or [])
        cls.save = "\n".join(_ci_step(cls.block, cls.SAVE) or [])

    @staticmethod
    def _joined(step: str) -> str:
        return " ".join(line.strip() for line in step.splitlines())

    def _components(self) -> dict[tuple[str, str, str], list[ElementTree.Element]]:
        root = ElementTree.parse(self.METADATA).getroot()
        components: dict[tuple[str, str, str], list[ElementTree.Element]] = {}
        for component in root.iter(f"{_GRADLE_VERIFICATION}component"):
            key = (component.get("group", ""), component.get("name", ""), component.get("version", ""))
            components[key] = component.findall(f"{_GRADLE_VERIFICATION}artifact")
        return components

    def test_metadata_checks_every_artifact_and_its_metadata_by_sha256(self) -> None:
        self.assertTrue(self.METADATA.is_file(), "android/gradle/verification-metadata.xml is missing")
        root = ElementTree.parse(self.METADATA).getroot()
        self.assertEqual(root.tag, f"{_GRADLE_VERIFICATION}verification-metadata")
        self.assertEqual(root.findtext(f"{_GRADLE_VERIFICATION}configuration/{_GRADLE_VERIFICATION}verify-metadata"),
                         "true", "POM and module files must be verified as well")
        # Nothing is trusted without a checksum: no trusted-artifacts rule, no other algorithm.
        self.assertIsNone(root.find(f".//{_GRADLE_VERIFICATION}trusted-artifacts"))
        components = self._components()
        self.assertGreater(len(components), 50, "the build resolves far more than this")
        for (group, name, version), artifacts in components.items():
            self.assertTrue(artifacts, f"{group}:{name}:{version} lists no artifact")
            for artifact in artifacts:
                with self.subTest(artifact=artifact.get("name")):
                    children = [child.tag for child in artifact]
                    self.assertEqual(children, [f"{_GRADLE_VERIFICATION}sha256"])
                    digest = artifact.find(f"{_GRADLE_VERIFICATION}sha256")
                    assert digest is not None
                    self.assertRegex(digest.get("value", ""), r"^[0-9a-f]{64}$")
        # Nothing may switch the check off or make it lenient for the CI build.
        properties = (ROOT / "android" / "gradle.properties").read_text(encoding="utf-8")
        self.assertNotIn("org.gradle.dependency.verification", properties)

    def test_metadata_covers_the_pinned_plugin_and_both_build_hosts(self) -> None:
        build = (ROOT / "android" / "build.gradle.kts").read_text(encoding="utf-8")
        agp = _matched(re.search(r'id\("com\.android\.application"\) version "([^"]+)"', build)).group(1)
        components = self._components()
        self.assertIn(("com.android.tools.build", "gradle", agp), components,
                      "regenerate the verification metadata after changing the Android Gradle plugin")
        self.assertIn(("com.android.application", "com.android.application.gradle.plugin", agp), components)
        # AGP resolves aapt2 for the host it runs on: Linux for CI, Windows for the documented
        # development route (docs/ANDROID_DEVELOPMENT.md).
        aapt2 = [(version, artifact.get("name", "")) for (group, name, version), artifacts in components.items()
                 if (group, name) == ("com.android.tools.build", "aapt2") for artifact in artifacts]
        self.assertTrue(aapt2, "the metadata names no aapt2")
        for host in ("linux", "windows"):
            with self.subTest(host=host):
                self.assertTrue(any(name == f"aapt2-{version}-{host}.jar" for version, name in aapt2), aapt2)

    def test_the_build_verifies_strictly_from_the_restored_home(self) -> None:
        self.assertIn("grep -Fq '<verify-metadata>true</verify-metadata>' android/gradle/verification-metadata.xml",
                      self.build)
        self.assertIn('export GRADLE_USER_HOME="$RUNNER_TEMP/gradle-home"\n'
                      '          bash -c "$NK_GRADLE_RETRY" nk-gradle-retry \\\n'
                      '            gradle --no-daemon -p android assembleDebug -Pnk.abis=arm64-v8a \\\n'
                      '            --dependency-verification strict "-Pnk.depsDir=$RUNNER_TEMP/android-deps"\n',
                      self.build)
        self.assertIn("id: android-build", self.build)
        job = "\n".join(self.block)
        # The picker's test app (#4972) is built by a second call, which checks the sums too.
        calls = re.findall(r"gradle --no-daemon -p android (\w+)((?:[^\n]*\\\n)*[^\n]*)", job)
        self.assertEqual([task for task, _ in calls], ["assembleDebug", "assembleDebugAndroidTest"])
        for task, options in calls:
            with self.subTest(task=task):
                self.assertIn(" --dependency-verification strict ", options)
        # CI only checks the committed sums: it never writes them, and never relaxes the check.
        for banned in ("--write-verification-metadata", "lenient", "dependency-verification off",
                       "dependency-verification=off", "org.gradle.dependency.verification"):
            with self.subTest(banned=banned):
                self.assertNotIn(banned, job)

    def test_the_key_names_the_metadata_and_every_file_that_decides_resolution(self) -> None:
        self.assertIn("id: gradle-deps", self.restore)
        self.assertRegex(self.restore, r"uses: actions/cache/restore@[0-9a-f]{40} # v\d")
        self.assertIn(_GRADLE_STORE_PATH, self.restore)
        restore = self._joined(self.restore)
        self.assertIn(
            "key: >- android-gradle-deps-v1-ubuntu-26.04-${{ runner.os }}-${{ runner.arch }}-${{ "
            "hashFiles('android/gradle/verification-metadata.xml', 'android/gradle/wrapper/gradle-wrapper.properties', "
            "'android/gradle.properties', 'android/settings.gradle.kts', 'android/build.gradle.kts', "
            "'android/app/build.gradle.kts') }}",
            restore,
        )
        # Every Gradle file of the build is in the key: the settings' modules' build files too.
        hashed = set(re.findall(r"'(android/[^']+)'", restore))
        settings = (ROOT / "android" / "settings.gradle.kts").read_text(encoding="utf-8")
        expected = {"android/gradle/verification-metadata.xml", "android/gradle/wrapper/gradle-wrapper.properties",
                    "android/gradle.properties", "android/settings.gradle.kts", "android/build.gradle.kts"}
        expected |= {f"android/{module}/build.gradle.kts" for module in re.findall(r'include\(":([^"]+)"\)', settings)}
        self.assertEqual(hashed, expected)
        # Only a run that never saves falls back to an older entry; a saving run starts from its
        # exact key or from nothing, so it saves exactly what its own build used.
        self.assertIn(
            "restore-keys: >- ${{ needs.classify.outputs.save_compiler_cache != 'true' && "
            "format('android-gradle-deps-v1-ubuntu-26.04-{0}-{1}-', runner.os, runner.arch) || '' }}",
            restore,
        )

    def test_only_a_main_run_whose_first_attempt_built_saves(self) -> None:
        self.assertRegex(self.save, r"uses: actions/cache/save@[0-9a-f]{40} # v\d")
        self.assertIn(_GRADLE_STORE_PATH, self.save)
        self.assertIn("key: ${{ steps.gradle-deps.outputs.cache-primary-key }}", self.save)
        for step in (self.trim, self.save):
            condition = " ".join(line.strip() for line in step.splitlines()
                                 if line.strip().startswith(("if:", "${{", "steps.")))
            self.assertEqual(condition, _GRADLE_STORE_SAVE_CONDITION)
        # Gradle's lock files and cleanup marker never travel with a copied store.
        self.assertIn("find \"$store\" -type f \\( -name '*.lock' -o -name gc.properties \\) -delete", self.trim)
        self.assertIn('store="$RUNNER_TEMP/gradle-home/caches/modules-2"', self.trim)
        order = [_ci_step_index(self.block, name) for name in (self.RESTORE, self.BUILD, self.TRIM, self.SAVE)]
        self.assertEqual(order, sorted(order))
        # The helper reports the attempts only on success (GradleRetryHelperTests runs it).
        helper = _step_env_value(_required(_ci_step(self.block, self.BUILD), "build step"), "NK_GRADLE_RETRY")
        self.assertIn('echo "attempts=$attempt" >> "$GITHUB_OUTPUT"', helper)


class NativeCacheKeyTests(unittest.TestCase):
    """#5445: the apt, SDL3 and SDL3_ttf caches are keyed on what determines their content, only a
    run on main saves the apt archives, and the Linux builds use every core.

    The keys used to hash the whole of ci.yml, so any edit to it made every job rebuild both
    libraries and save the packages again, once per pull request."""

    JOBS = ("quick_c_compile", "quick_player_ui", "native_tools", "c_coverage")
    APT_STEP, SDL_STEP, TTF_STEP = (
        "Key the native apt packages", "Key the pinned SDL3 install", "Key the pinned SDL3_ttf install")
    RESTORE = "Restore the native apt package cache"
    TRIM = "Keep only this run's apt archives for the main save"
    SAVE = "Save the native apt packages from a main run"
    RECIPES = {SDL_STEP: "build-sdl3.sh", TTF_STEP: "build-sdl3-ttf.sh"}
    TOOLS = "gcc() { echo 13.3.0; }\ncmake() { echo \"cmake version $NK_TEST_CMAKE\"; }\n"

    def setUp(self) -> None:
        self.blocks = _ci_job_blocks()
        self.native = self.blocks["native_tools"]

    def _step(self, name: str, job: str = "native_tools") -> str:
        return "\n".join(_required(_ci_step(self.blocks[job], name), f"{job} lost the step {name!r}"))

    def _script(self, name: str) -> str:
        step = _named_step("\n".join(self.native), name)
        # Only an explicit bash gets pipefail, without which a failed hash would publish an empty one.
        self.assertEqual(_step_fields(step).get("shell"), "bash", name)
        return _step_script(step)

    def _keys(self, *edits: tuple[str, str, str]) -> dict[str, str]:
        """The key each step publishes, run in order in an empty folder, after ``edits``: (step, old, new)."""
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        keys: dict[str, str] = {}
        with tempfile.TemporaryDirectory(prefix="cache keys ") as tmp:
            exported: dict[str, str] = {}
            for name in (self.APT_STEP, self.SDL_STEP, self.TTF_STEP):
                script = self._script(name)
                for step, old, new in edits:
                    if step == name:
                        self.assertEqual(script.count(old), 1, f"{name}: {old!r}")
                        script = script.replace(old, new)
                github_env, output = Path(tmp) / f"{len(keys)}.env", Path(tmp) / f"{len(keys)}.out"
                workdir = Path(tmp) / f"{len(keys)}.empty"
                workdir.mkdir()
                result = subprocess.run(
                    [bash, "--noprofile", "--norc", "-eo", "pipefail", "-c", self.TOOLS + script], cwd=workdir,
                    env={**os.environ, **exported, "LC_ALL": "C", "NK_TEST_CMAKE": _pinned_cmake(),
                         "GITHUB_ENV": _bash_path(github_env),
                         "GITHUB_OUTPUT": _bash_path(output), "RUNNER_TEMP": _bash_path(tmp)},
                    capture_output=True, text=True, timeout=30, check=False)
                self.assertEqual(result.returncode, 0, f"{name}: {result.stderr}")
                for line in github_env.read_text(encoding="utf-8").splitlines():
                    variable, _, value = line.partition("=")
                    exported[variable] = value
                line, = output.read_text(encoding="utf-8").splitlines()
                self.assertTrue(line.startswith("key="), line)
                keys[name] = line[len("key="):]
        return keys

    def test_no_cache_key_hashes_a_workflow_file(self) -> None:
        for path in sorted((ROOT / ".github").rglob("*.yml")):
            text = _uncommented(path.read_text(encoding="utf-8"))
            with self.subTest(path=path.name):
                self.assertNotRegex(text, r"hashFiles\([^)]*\.github/")
                self.assertNotRegex(text, r"sha256sum[^\n|]*\.github/workflows")

    def test_each_key_changes_with_its_content_and_with_nothing_else(self) -> None:
        # The steps run in an empty folder, so no key can depend on the workflow file.
        base = self._keys()
        self.assertEqual(base, self._keys())
        self.assertEqual(len(set(base.values())), 3)
        for step in self.RECIPES:
            self.assertIn(f"-gcc13.3.0-cmake{_pinned_cmake()}-", base[step])
        with mock.patch.object(sys.modules[__name__], "_pinned_cmake", return_value="99.0.0"):
            bumped = self._keys()
        self.assertEqual(bumped[self.APT_STEP], base[self.APT_STEP])
        for step in self.RECIPES:
            self.assertIn("-cmake99.0.0-", bumped[step])
        everything = {self.APT_STEP, self.SDL_STEP, self.TTF_STEP}
        libraries = {self.SDL_STEP, self.TTF_STEP}
        for step, old, new, changed in (
            (self.APT_STEP, " xvfb", " xvfb libwayland-dev", everything),
            (self.SDL_STEP, "SDL3_VERSION=3.4.22", "SDL3_VERSION=3.4.23", libraries),
            (self.SDL_STEP, "SDL3_COMMIT=4efb4a0d", "SDL3_COMMIT=00000000", libraries),
            (self.SDL_STEP, "-DSDL_X11=ON", "-DSDL_X11=OFF", libraries),
            # A change to the build outside its options, and a rebuild asked for by hand.
            (self.SDL_STEP, '\ncmake -S "$RUNNER_TEMP/SDL" ', '\nCFLAGS=-O0 cmake -S "$RUNNER_TEMP/SDL" ', libraries),
            (self.SDL_STEP, "sdl3-v2-", "sdl3-v3-", libraries),
            (self.TTF_STEP, "--init --depth 1", "--init --recursive", {self.TTF_STEP}),
            (self.TTF_STEP, "SDL3_TTF_COMMIT=a1ce3670", "SDL3_TTF_COMMIT=00000000", {self.TTF_STEP}),
            (self.TTF_STEP, "-DSDLTTF_HARFBUZZ=ON", "-DSDLTTF_HARFBUZZ=OFF", {self.TTF_STEP}),
        ):
            with self.subTest(step=step, new=new):
                keys = self._keys((step, old, new))
                self.assertEqual({name for name in base if keys[name] != base[name]}, changed)

    def test_the_steps_take_their_content_only_from_what_the_keys_hash(self) -> None:
        for job in self.JOBS:
            with self.subTest(job=job):
                install = _uncommented(self._step("Install native test dependencies", job))
                self.assertIn('read -ra packages <<< "${NK_APT_PACKAGES:?}"', install)
                self.assertRegex(install, r'(?m) nk-apt-install "\$\{packages\[@\]\}"$')
                job_text = "\n".join(self.blocks[job])
                for key_step, build_step, commit in (
                    (self.SDL_STEP, "Build pinned SDL3 for headless Linux runtime", "SDL3_COMMIT"),
                    (self.TTF_STEP, "Build pinned SDL3_ttf with vendored FreeType and HarfBuzz", "SDL3_TTF_COMMIT"),
                ):
                    # The build step runs the hashed recipe and adds nothing to it.
                    fields = _step_fields(_named_step(job_text, build_step))
                    self.assertEqual(set(fields), {"if", "run"})
                    self.assertEqual(fields["run"], f'bash "$RUNNER_TEMP/{self.RECIPES[key_step]}"')
                    head = f"""cat > "$RUNNER_TEMP/{self.RECIPES[key_step]}" <<'RECIPE'\n"""
                    recipe = _step_script(_named_step(job_text, key_step)).partition(head)[2].partition("RECIPE\n")[0]
                    self.assertTrue(recipe.startswith("set -euo pipefail\noptions=(\n"), recipe)
                    self.assertIn('"${options[@]}"', recipe)
                    self.assertIn(f'fetch --depth 1 origin "${commit}"', recipe)
                    self.assertEqual(re.findall(r"(?m)^(\w+)=\S+ ", recipe), ["DESTDIR"],
                                     "a build setting belongs in the options, not in front of a command")
                # A variable set for the whole job would reach the library builds but not their keys.
                self.assertNotRegex(_uncommented(job_text),
                                    r"(?m)^\s+(?:CC|CXX|C(?:XX|PP)?FLAGS|LDFLAGS|CMAKE_\w+)\s*:")

    def test_only_a_main_run_saves_the_apt_archives(self) -> None:
        ci = _workflow_text("ci.yml")
        for job in self.JOBS:
            with self.subTest(job=job):
                restore = self._step(self.RESTORE, job)
                self.assertRegex(restore, r"uses: actions/cache/restore@[0-9a-f]{40} # v\d")
                self.assertIn("key: ${{ steps.apt-key.outputs.key }}", restore)
                self.assertIn("            ${{ steps.apt-key.outputs.key }}-\n", restore)
        # actions/cache (without /restore) saves in its post step on every event.
        self.assertNotRegex(ci, r"uses: actions/cache@[0-9a-f]{40}[^\n]*\n(?:\s+with:\n)?\s+path:[^\n]*apt-archives")
        saves = [(job, line) for job, lines in self.blocks.items() for line in lines
                 if "name: " + self.SAVE in line or "name: " + self.TRIM in line]
        self.assertEqual([job for job, _ in saves], ["native_tools", "native_tools"])
        save = self._step(self.SAVE)
        self.assertRegex(save, r"uses: actions/cache/save@[0-9a-f]{40} # v\d")
        self.assertIn("key: ${{ steps.apt-archives.outputs.key }}", save)
        for step in (self._step(self.TRIM), save):
            condition, = re.findall(r"(?m)^\s+if: (.*)$", step)
            # tools/test_ci_paths.py proves this output false for every pull request and landing batch.
            self.assertTrue(condition.startswith("needs.classify.outputs.save_compiler_cache == 'true' && "), condition)
            self.assertNotIn("||", condition)
            # The pool's image already has the packages, so a run there would save a smaller set.
            for environment, main, saved in (
                ("github-hosted", "true", True), ("self-hosted", "true", False), ("github-hosted", "false", False),
            ):
                with self.subTest(step=step.splitlines()[0].strip(), environment=environment, main=main):
                    self.assertIs(_actions_eval(condition, {
                        "needs": {"classify": {"outputs": {"save_compiler_cache": main}}},
                        "matrix": {"part": "core"}, "runner": {"environment": environment},
                        "steps": {"apt-archives": {"outputs": {"key": "apt-x"}}}}), saved)
        path = "path: ${{ runner.temp }}/apt-archives"
        self.assertIn(path, save)
        self.assertIn(path, self._step(self.RESTORE))

    def test_the_main_save_keeps_the_installed_archives_and_skips_an_unchanged_set(self) -> None:
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        # Archives are named package_version_arch.deb; only cmake 2 and xvfb 1 are installed.
        stubs = textwrap.dedent("""\
            dpkg-deb() { local name="${!#}"; name="${name%.deb}"; echo "${name//_/ }"; }
            dpkg-query() { case "${!#}" in cmake:amd64) printf 2 ;; xvfb:all) printf 1 ;; *) return 1 ;; esac; }
        """)
        script = stubs + self._script(self.TRIM)

        def run(names: Sequence[str], restored: str) -> tuple[list[str], str]:
            with tempfile.TemporaryDirectory(prefix="apt archives ") as tmp:
                archives = Path(tmp) / "apt-archives"
                archives.mkdir()
                for name in names:
                    (archives / name).touch()
                output = Path(tmp) / "out"
                output.touch()
                result = subprocess.run(
                    [bash or "", "--noprofile", "--norc", "-eo", "pipefail", "-c", script],
                    env={**os.environ, "RUNNER_TEMP": _bash_path(Path(tmp)), "GITHUB_OUTPUT": _bash_path(output),
                         "PACKAGES_KEY": "apt-x", "RESTORED_KEY": restored},
                    capture_output=True, text=True, timeout=60, check=False)
                self.assertEqual(result.returncode, 0, result.stderr)
                return sorted(path.name for path in archives.iterdir()), output.read_text(encoding="utf-8").strip()

        current = ["cmake_2_amd64.deb", "xvfb_1_all.deb"]
        kept, first = run([*current, "cmake_1_amd64.deb", "dropped_1_amd64.deb"], "")
        self.assertEqual(kept, current)
        self.assertRegex(first, r"^key=apt-x-[0-9a-f]{16}$")
        self.assertEqual(run(current, first[len("key="):]), (current, ""), "an unchanged set must not be saved")
        self.assertEqual(run(current, "apt-x-0123456789abcdef"), (current, first))
        self.assertNotEqual(run(["cmake_2_amd64.deb"], "")[1], first, "the key must name the archives")
        self.assertEqual(run([], ""), ([], ""), "nothing to save")

    def test_the_linux_builds_use_every_core(self) -> None:
        ci = _uncommented(_workflow_text("ci.yml"))
        builds = re.findall(r"cmake --build [^\n]*", ci)
        self.assertGreaterEqual(len(builds), 13)
        for build in builds:
            self.assertIn('--parallel "$(nproc)"', build)
        for name, target in (
            ("Compile host-neutral runtime objects on Linux", "portable-core-objects"),
            ("Run native core test suite (hostile parsers, catalog, launch resolution, POSIX process)",
             "native-core-tests"),
        ):
            with self.subTest(target=target):
                command, = re.findall(rf"(?m)^\s+run: (.*\b{target})$", self._step(name))
                self.assertIn('make -j"$(nproc)" ', command)


class WindowsCompilerCacheTests(unittest.TestCase):
    """#735 item 2: Windows compiles go through a compiler cache that only main writes.

    ccache keys an entry on the compiler's contents, the command line and the contents of
    every header, so a hit is an identical compile. The cache is restored in every part
    and saved only by a trusted run on main: pull requests
    and merge groups read it and never write it (#373). CC must stay `gcc`, and the
    masquerading `gcc` must resolve into the UCRT64 toolchain, whose location the build's
    SDL3 toolchain check reads.
    """

    block: ClassVar[list[str]]
    key: ClassVar[str]
    restore: ClassVar[str]
    setup: ClassVar[str]
    trim: ClassVar[str]
    save: ClassVar[str]
    report: ClassVar[str]

    KEY = "Compute the persisted compiler cache key"
    RESTORE = "Restore the persisted compiler cache"
    SETUP = "Route this job's compiles through the compiler cache"
    TRIM = "Keep only this run's compiler cache entries for the main save"
    SAVE = "Save the compiler cache from a main run"
    REPORT = "Report the compiler cache statistics"
    PATH = "path: ${{ runner.temp }}\\ccache\\objects"

    @classmethod
    def setUpClass(cls) -> None:
        cls.block = _ci_job_blocks()["windows_runtime"]
        cls.key = "\n".join(_ci_step(cls.block, cls.KEY) or [])
        cls.restore = "\n".join(_ci_step(cls.block, cls.RESTORE) or [])
        cls.setup = "\n".join(_ci_step(cls.block, cls.SETUP) or [])
        cls.trim = "\n".join(_ci_step(cls.block, cls.TRIM) or [])
        cls.save = "\n".join(_ci_step(cls.block, cls.SAVE) or [])
        cls.report = "\n".join(_ci_step(cls.block, cls.REPORT) or [])

    def test_cache_comes_from_the_toolchain_and_wraps_every_compile_after_the_resolution_check(self) -> None:
        install = "\n".join(_ci_step(self.block, "Set up MSYS2 UCRT64") or [])
        self.assertIn("mingw-w64-ucrt-x86_64-ccache", install)
        order = [_ci_step_index(self.block, name) for name in (
            "Verify default and override compiler resolution", self.KEY, self.RESTORE, self.SETUP,
            "Compile Windows runtime objects through the default compiler path")]
        self.assertEqual(order, sorted(order))

    def test_gcc_is_a_native_symlink_to_the_toolchain_ccache(self) -> None:
        # A copy elsewhere would leave `gcc` outside /ucrt64/bin and fail the SDL3
        # toolchain check; nativestrict refuses to fall back to copying.
        self.assertIn('MSYS=winsymlinks:nativestrict ln -s /ucrt64/bin/ccache.exe "$cache/bin/gcc.exe"', self.setup)
        self.assertIn('test "$(readlink -f "$cache/bin/gcc.exe")" = /ucrt64/bin/ccache.exe', self.setup)
        self.assertIn('test "$(command -v gcc)" = "$cache/bin/gcc"', self.setup)
        self.assertIn("> /etc/profile.d/zz-job-compiler-cache.sh", self.setup)
        self.assertNotRegex(self.setup, r"(?m)^\s*cp\s")

    def test_entries_are_keyed_on_the_compiler_contents_not_its_timestamp(self) -> None:
        # Every run installs the toolchain afresh, so ccache's default mtime check would
        # miss every restored entry; content keys the entry on the compiler itself.
        self.assertIn('printf "export CCACHE_COMPILERCHECK=content\\n"', self.setup)

    def test_the_restored_and_saved_directory_is_the_one_ccache_uses(self) -> None:
        self.assertIn('cache="$(cygpath -u "$RUNNER_TEMP")/ccache"', self.setup)
        self.assertIn("export CCACHE_DIR='%s'", self.setup)
        self.assertIn('"$(cygpath -m "$cache/objects")"', self.setup)
        self.assertIn(self.PATH, self.restore)
        self.assertIn(self.PATH, self.save)

    def test_key_names_part_toolchain_flags_and_exact_sources(self) -> None:
        self.assertIn("pacman -Q mingw-w64-ucrt-x86_64-ccache mingw-w64-ucrt-x86_64-gcc", self.key)
        self.assertIn("gcc -v 2>&1", self.key)
        key = " ".join(line.strip() for line in self.restore.splitlines())
        self.assertIn(
            "key: >- windows-ccache-v1-${{ matrix.group }}-${{ steps.compiler-cache-key.outputs.toolchain }}-${{ "
            "hashFiles('Makefile', 'mk/**') }}-${{ "
            "hashFiles('src/**', 'third_party/**', 'tests/native/**', 'tests/fixtures/**', 'tools/**', 'assets/**') }}",
            key,
        )
        # A fallback restore keeps the group and the toolchain: ccache still matches each
        # object on its exact compile, so an older entry is only ever a miss, never wrong.
        self.assertIn(
            "restore-keys: | windows-ccache-v1-${{ matrix.group }}-${{ steps.compiler-cache-key.outputs.toolchain }}-${{ "
            "hashFiles('Makefile', 'mk/**') }}- "
            "windows-ccache-v1-${{ matrix.group }}-${{ steps.compiler-cache-key.outputs.toolchain }}-",
            key,
        )

    def test_only_a_main_run_saves_and_every_other_run_only_restores(self) -> None:
        # actions/cache (without /restore) would save in its post step on every event.
        self.assertIn("uses: actions/cache/restore@", self.restore)
        self.assertIn("uses: actions/cache/save@", self.save)
        self.assertIn("key: ${{ steps.compiler-cache.outputs.cache-primary-key }}", self.save)
        for step in (self.trim, self.save):
            self.assertIn(_WINDOWS_MAIN_SAVE_CONDITION, " ".join(line.strip() for line in step.splitlines()))
        self.assertIn('ccache --evict-older-than "${age}s"', self.trim)
        # The others are the Android job's Gradle dependency store (AndroidGradleDependencyStoreTests)
        # and the native apt archives (NativeCacheKeyTests).
        self.assertEqual(_workflow_text("ci.yml").count("uses: actions/cache/save@"), 3,
                         "the compiler cache, the Gradle dependency store and the apt archives are the only saves")
        self.assertIn(
            "save_compiler_cache: ${{ steps.paths.outputs.save_compiler_cache }}",
            "\n".join(_ci_job_blocks()["classify"]),
        )

    def test_no_pull_request_context_can_reach_a_save(self) -> None:
        # Cache poisoning guard: a pull request's code must never write the cache main
        # restores. CI has no pull_request_target trigger (which runs with the base
        # branch's ref), every step that writes the cache is gated on the classifier's
        # save_compiler_cache alone (tools/test_ci_paths.py proves it is false for every
        # pull-request event), and no step uses the full actions/cache action, whose
        # post step would save on any event.
        # The Android job's Gradle dependency store follows the same rule (#3545).
        ci = _workflow_text("ci.yml")
        self.assertNotIn("pull_request_target", ci)
        self.assertNotRegex(ci, r"uses: actions/cache@[0-9a-f]{40}[^\n]*\n(?:\s+with:\n)?\s+path:[^\n]*ccache")
        self.assertNotRegex(ci, r"uses: actions/cache@[0-9a-f]{40}[^\n]*\n(?:\s+with:\n)?\s+path:[^\n]*gradle")
        writes = {"windows_runtime": [self.TRIM, self.SAVE],
                  "android_build": [AndroidGradleDependencyStoreTests.SAVE],
                  "native_tools": [NativeCacheKeyTests.SAVE]}
        for job, lines in _ci_job_blocks().items():
            step = None
            for line in lines:
                stripped = line.strip()
                if stripped.startswith("- name: "):
                    step = stripped[len("- name: "):]
                if "actions/cache/save@" in stripped or "--evict-older-than" in stripped:
                    with self.subTest(job=job, step=step):
                        self.assertIn(job, writes)
                        self.assertIn(step, writes[job])
        android = _ci_job_blocks()["android_build"]
        android_writes = [AndroidGradleDependencyStoreTests.TRIM, AndroidGradleDependencyStoreTests.SAVE]
        for step in (self.trim, self.save, *("\n".join(_ci_step(android, name) or []) for name in android_writes)):
            condition = " ".join(line.strip() for line in step.splitlines()
                                 if line.strip().startswith(("if:", "${{", "steps.")))
            self.assertIn("needs.classify.outputs.save_compiler_cache == 'true'", condition)
            self.assertNotIn("github.event_name", condition)
            self.assertNotIn("||", condition, "nothing may widen the save condition")

    def test_the_cache_never_leaves_its_job_or_its_own_steps(self) -> None:
        allowed = {"Set up MSYS2 UCRT64", self.KEY, self.SETUP, self.TRIM, self.REPORT}
        for job, lines in _ci_job_blocks().items():
            step = None
            for line in lines:
                stripped = line.strip()
                if stripped.startswith("- name: "):
                    step = stripped[len("- name: "):]
                if "ccache" not in stripped.lower() or stripped.startswith("#"):
                    continue
                with self.subTest(job=job, line=stripped):
                    self.assertEqual(job, "windows_runtime", "the compiler cache must not leave its job")
                    self.assertIn(step, allowed | {self.RESTORE, self.SAVE},
                                  "the compiler cache is used only by its own steps")

    def test_cc_stays_gcc_in_every_windows_step(self) -> None:
        for line in self.block:
            with self.subTest(line=line.strip()):
                self.assertNotRegex(line, r"\bCC=\S*ccache", "the cache masquerades as gcc; CC is not changed")

    def test_report_runs_last_and_fails_when_the_cache_was_bypassed(self) -> None:
        names = [line.strip()[len("- name: "):] for line in self.block if line.strip().startswith("- name: ")]
        self.assertEqual(names[-1], self.REPORT)
        self.assertIn("ccache --print-stats", self.report)
        for counter in ("direct_cache_hit", "preprocessed_cache_hit", "cache_miss"):
            self.assertIn(f'"{counter}"', self.report)
        self.assertIn('test "$compiles" -gt 0', self.report)


class WindowsPlayerStageSmokeTests(unittest.TestCase):
    """#308: the Windows player's headless staging smoke, the counterpart of the Linux gate.

    The Linux native_tools job stages a TEST00007 disc through the built player's
    --stage-only route. The Windows job builds the same player but never ran that route,
    so a Windows-only staging regression reached no hosted gate.
    """

    block: ClassVar[list[str]]
    step: ClassVar[list[str] | None]
    text: ClassVar[str]

    STEP = "Smoke the Windows player staging headlessly"

    @classmethod
    def setUpClass(cls) -> None:
        cls.block = _ci_job_blocks()["windows_runtime"]
        cls.step = _ci_step(cls.block, cls.STEP)
        cls.text = "\n".join(cls.step or [])

    def test_step_runs_in_the_player_part_after_the_player_is_built(self) -> None:
        self.assertIsNotNone(self.step, f"windows_runtime no longer runs {self.STEP!r}")
        self.assertIn("if: contains(matrix.parts, 'player')", self.text)
        self.assertIn("shell: msys2 {0}", self.text)
        index = _ci_step_index(self.block, self.STEP)
        for earlier in ("Build and link the native player",
                        "Run native player UI regressions headlessly on Windows"):
            self.assertLess(_ci_step_index(self.block, earlier), index)
        # It runs the executable the link step built; it does not build a second one.
        self.assertIn("build/nakagawa_player.exe", self.text)
        self.assertNotIn("mingw32-make", self.text)

    def test_step_stages_a_test00007_disc_through_the_stage_only_route(self) -> None:
        self.assertIn('"$py" tests/fixtures/showcase/showcase.py stage-iso --out-dir', self.text)
        self.assertIn('py="$(cygpath -u "$PYTHON")"', self.text)
        self.assertIn('"--iso=$smoke/disc/TEST00007.iso" --stage-only)', self.text)
        self.assertIn('grep -Fq "STAGING_RESULT status=PASS"', self.text)
        self.assertIn("timeout 60s", self.text)
        self.assertIn("SDL_VIDEODRIVER=offscreen", self.text)

    def test_step_redirects_every_user_data_root_under_runner_temp(self) -> None:
        self.assertIn('smoke="$(cygpath -m "$RUNNER_TEMP")/windows-stage-smoke"', self.text)
        invocation = self.text[
            self.text.index("stage_output=$(") : self.text.index("--stage-only)")
        ]
        for assignment in (
            'LOCALAPPDATA="$smoke/localappdata"',
            'APPDATA="$smoke/appdata"',
            'USERPROFILE="$smoke/userprofile"',
        ):
            self.assertIn(assignment, invocation)
        for directory in ("disc", "localappdata", "appdata", "userprofile"):
            self.assertIn(f'"$smoke/{directory}"', self.text)

    def test_disc_writer_action_is_the_one_the_step_calls(self) -> None:
        showcase = (ROOT / "tests" / "fixtures" / "showcase" / "showcase.py").read_text(encoding="utf-8")
        choices = re.search(r"choices=\(([^)]*)\)", showcase)
        self.assertIsNotNone(choices, "showcase.py names its actions")
        assert choices is not None
        for action in ("build", "build-prx", "smoke", "stage-iso", "loadexec-smoke"):
            self.assertIn(f'"{action}"', choices.group(1))
        self.assertIn("def stage_iso(out_dir: Path) -> Path:", showcase)
        self.assertIn("def loadexec_smoke() -> None:", showcase)


class PlayerUiShardTests(unittest.TestCase):
    """The player UI regressions run as parallel shards that together run each test once.

    `make player-ui-regressions` starts one unittest process per entry of
    PLAYER_UI_SHARDS, and tests/native/test_player_ui.py keeps the tests of its shard.
    These checks load the real module's tests, so a test added to it is covered too.
    """

    module: ClassVar[ModuleType]
    suite: ClassVar[unittest.TestSuite]
    ids: ClassVar[list[str]]

    MODULE = ROOT / "tests" / "native" / "test_player_ui.py"

    @classmethod
    def setUpClass(cls) -> None:
        sys.path.insert(0, str(cls.MODULE.parent))
        try:
            spec = importlib.util.spec_from_file_location("test_player_ui_shards", cls.MODULE)
            assert spec is not None and spec.loader is not None
            cls.module = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(cls.module)
        finally:
            sys.path.remove(str(cls.MODULE.parent))
        with mock.patch.dict(os.environ, {cls.module.PLAYER_UI_SHARD_ENV: ""}):
            cls.suite = unittest.TestLoader().loadTestsFromModule(cls.module)
        cls.ids = sorted(test.id() for test in cls.module._flatten(cls.suite))

    def shard_ids(self, spec: str) -> list[str]:
        return [test.id() for test in self.module._flatten(self.module.select_shard(self.suite, spec))]

    def test_the_unsharded_suite_is_the_whole_module(self) -> None:
        self.assertGreater(len(self.ids), 100)
        self.assertEqual(len(self.ids), len(set(self.ids)))

    def test_every_shard_count_runs_each_test_exactly_once(self) -> None:
        for count in (1, 2, 3, 4, 7):
            with self.subTest(count=count):
                shards = [self.shard_ids(f"{index}/{count}") for index in range(count)]
                self.assertTrue(all(shards), "every shard runs at least one test")
                joined = [test for shard in shards for test in shard]
                self.assertEqual(sorted(joined), self.ids, "the shards must partition the suite")

    def test_malformed_and_empty_shards_are_refused(self) -> None:
        for spec in ("1", "4/4", "-1/4", "0/0", "a/2", "0/2/3", " 0/2", "01/4", "0/05"):
            with self.subTest(spec=spec), self.assertRaises(ValueError):
                self.module.parse_shard(spec)
        beyond = len(self.ids) + 1
        with self.assertRaises(ValueError):
            self.module.select_shard(self.suite, f"{beyond - 1}/{beyond}")

    def test_the_environment_selects_the_shard_the_loader_returns(self) -> None:
        with mock.patch.dict(os.environ, {self.module.PLAYER_UI_SHARD_ENV: "1/4"}):
            loaded = unittest.TestLoader().loadTestsFromModule(self.module)
        self.assertEqual([test.id() for test in self.module._flatten(loaded)], self.shard_ids("1/4"))

    def test_the_makefile_runs_every_shard_of_one_count_side_by_side(self) -> None:
        makefile = read_makefile(ROOT)
        listed = re.search(r"(?m)^PLAYER_UI_SHARDS := (.+)$", makefile)
        self.assertIsNotNone(listed)
        assert listed is not None
        shards = listed.group(1).split()
        self.assertEqual(shards, [str(index) for index in range(len(shards))],
                         "the shard list must be 0..n-1 so every residue runs")
        self.assertGreater(len(shards), 1)
        targets = " ".join(f"player-ui-regressions-shard-{shard}" for shard in shards)
        # The shard rule names exactly those targets, literally and as .PHONY.
        self.assertIn(f"\n{targets}:\n", makefile)
        self.assertIn(f".PHONY: player-ui-regressions {targets}\n", makefile)
        self.assertIn("-j$(words $(PLAYER_UI_SHARDS)) --output-sync=target", makefile)
        self.assertIn("$(addprefix player-ui-regressions-shard-,$(PLAYER_UI_SHARDS))", makefile)
        self.assertIn(
            f"{targets}: export NAKAGAWA_PLAYER_UI_SHARD = "
            "$(patsubst player-ui-regressions-shard-%,%,$@)/$(words $(PLAYER_UI_SHARDS))",
            makefile,
        )
        self.assertEqual(self.module.PLAYER_UI_SHARD_ENV, "NAKAGAWA_PLAYER_UI_SHARD")


class VfpuFuzzShardTests(unittest.TestCase):
    """The synthetic VFPU fuzzer's two shards admit every case exactly once.

    The source and workflow checks run everywhere. The binary checks run only when
    NK_VFPU_FUZZ_BIN names a built vfpu_fuzz binary (a local `vfpu_fuzz_build` leaves one
    under the build directory); elsewhere they report SKIP, never a silent pass. Hosted CI
    runs the fuzzer once, unsharded, so the shard selector is a local tool these tests pin.
    """

    SOURCE = ROOT / "src" / "rt" / "vfpu_fuzz.c"
    PROGRESS = re.compile(r"^FUZZ_PROGRESS case=(\d+) ", re.MULTILINE)
    SUMMARY = re.compile(r"^vfpu_fuzz: (\d+)/(\d+) distinct words tested", re.MULTILINE)
    MALFORMED = (
        "", "1", "0/0", "2/2", "3/2", "-1/2", "0/-2", "a/2", "1/b", "0/2/3", " 0/2", "0/ 2",
        "+0/2", "0/1234567890", "99999999999/2",
        "5000/5001",  # well-formed, but admits no case of the corpus
    )

    def test_source_keeps_the_default_gate_and_refuses_bad_shards(self) -> None:
        source = self.SOURCE.read_text(encoding="utf-8")
        self.assertIn('#define FUZZ_SHARD_ENV "FUZZ_CASE_SHARD"', source)
        self.assertIn("if (shard_spec != NULL && !fuzz_parse_shard(shard_spec, &shard_k, &shard_n)) {", source)
        self.assertIn("return *n >= 1u && *k < *n;", source)
        self.assertIn("if (admitted == 0) {", source)
        self.assertIn("if ((unsigned)c % shard_n != shard_k) continue;", source)
        self.assertIn("return (bad_cases || skipped || tested != admitted) ? 1 : 0;", source)

    def test_ci_runs_the_fuzzer_once_without_a_shard(self) -> None:
        # Hosted CI runs every case in one unsharded run (audit 2026-11-17 F-fe9cc4cb), so the
        # shards and their cover proof are pinned here, from the source and a local binary.
        block = _ci_job_blocks()["windows_runtime"]
        text = "\n".join(_required(_ci_step(block, "Build and run synthetic VFPU fuzzer"),
                                   "no fuzz step in windows_runtime"))
        self.assertIn("if: contains(matrix.parts, 'fuzz')", text)
        self.assertNotIn("FUZZ_CASE_SHARD", text)
        self.assertIsNone(_ci_step(block, "Prove the fuzz shards cover every case exactly once"))
        self.assertFalse([line for line in block if "shard 1 of 2" in line or "fuzz-1" in line])

    def test_ci_required_aggregates_every_windows_part(self) -> None:
        required = "\n".join(_ci_job_blocks()["ci_required"])
        self.assertIn("needs: [classify, hygiene, public_export, guest_fixtures, python_tools, native_tools, android_build, windows_runtime, windows_installer]", required)
        self.assertIn("WINDOWS_RESULT: ${{ needs.windows_runtime.result }}", required)
        self.assertIn("RUN_WINDOWS: ${{ needs.classify.outputs.run_windows }}", required)
        # #3458: the release prerequisites steps report through WINDOWS_RESULT, so their flag
        # is checked to be an explicit boolean (tools/ci_required.py _FOLDED_STEP_FLAGS).
        self.assertIn("RUN_RELEASE_PREREQS: ${{ needs.classify.outputs.run_release_prereqs }}", required)
        self.assertIn("RUN_RELEASE_PREREQS", ci_required._FOLDED_STEP_FLAGS)

    def _fuzz(self, binary: Path, shard: str | None) -> subprocess.CompletedProcess[str]:
        env = {key: value for key, value in os.environ.items() if key not in ("FUZZ_CASE_SHARD", "FUZZ_SEED")}
        env["FUZZ_TRIALS"] = "1"  # case selection does not depend on the trial count
        if shard is not None:
            env["FUZZ_CASE_SHARD"] = shard
        return subprocess.run([str(binary)], env=env, capture_output=True, text=True, timeout=900, check=False)

    @unittest.skipUnless(os.environ.get("NK_VFPU_FUZZ_BIN"),
                         "NK_VFPU_FUZZ_BIN does not name a built vfpu_fuzz binary")
    def test_binary_shards_cover_every_case_exactly_once(self) -> None:
        binary = Path(os.environ["NK_VFPU_FUZZ_BIN"]).resolve()
        self.assertTrue(binary.is_file(), f"{binary} is not built")
        full = self._fuzz(binary, None)
        self.assertIn(full.returncode, (0, 1), full.stderr[-2000:])
        summary = self.SUMMARY.search(full.stdout)
        self.assertIsNotNone(summary, "the default run printed no summary")
        total = int(_matched(summary).group(2))
        default_cases = sorted(int(case) for case in self.PROGRESS.findall(full.stdout))
        self.assertEqual(default_cases, list(range(total)), "the default run did not test every case")
        self.assertEqual(int(_matched(summary).group(1)), total)

        covered: list[int] = []
        for shard_index in (0, 1):
            with self.subTest(shard=shard_index):
                run = self._fuzz(binary, f"{shard_index}/2")
                self.assertIn(run.returncode, (0, 1), run.stderr[-2000:])
                shard = self.SUMMARY.search(run.stdout)
                self.assertIsNotNone(shard, "the shard run printed no summary")
                cases = [int(case) for case in self.PROGRESS.findall(run.stdout)]
                self.assertEqual(int(_matched(shard).group(1)), len(cases), "a shard tested fewer cases than it printed")
                self.assertEqual(int(_matched(shard).group(2)), len(cases), "a shard admitted a count it did not run")
                self.assertTrue(all(case % 2 == shard_index for case in cases),
                                "a shard ran a case it does not admit")
                covered.extend(cases)
        self.assertEqual(sorted(covered), default_cases,
                         "the shards must together run every case exactly once")

    @unittest.skipUnless(os.environ.get("NK_VFPU_FUZZ_BIN"),
                         "NK_VFPU_FUZZ_BIN does not name a built vfpu_fuzz binary")
    def test_binary_refuses_malformed_or_empty_shards_before_any_case(self) -> None:
        binary = Path(os.environ["NK_VFPU_FUZZ_BIN"]).resolve()
        self.assertTrue(binary.is_file(), f"{binary} is not built")
        for spec in self.MALFORMED:
            with self.subTest(spec=spec):
                run = self._fuzz(binary, spec)
                self.assertEqual(run.returncode, 2, run.stdout[-500:] + run.stderr[-500:])
                self.assertIn("FUZZ_CASE_SHARD", run.stderr)
                self.assertNotIn("FUZZ_PROGRESS", run.stdout)


class CodeqlWakeWiringTests(unittest.TestCase):
    """The trusted CodeQL trigger names the wake workflow, and nothing else may share its name."""

    WORKFLOWS = ROOT / ".github" / "workflows"

    @staticmethod
    def _top_name(text: str) -> str | None:
        match = re.search(r"(?m)^name:[ \t]*(.+?)[ \t]*$", text)
        return match.group(1) if match else None

    def test_trigger_names_the_wake_workflow_exactly(self) -> None:
        wake = (self.WORKFLOWS / "codeql-wake.yml").read_text(encoding="utf-8")
        codeql = (self.WORKFLOWS / "codeql.yml").read_text(encoding="utf-8")
        name = self._top_name(wake)
        self.assertEqual(name, "CodeQL wake")
        self.assertIn(f'workflows: ["{name}"]', codeql)

    def test_no_other_workflow_shares_the_trigger_name(self) -> None:
        name = self._top_name((self.WORKFLOWS / "codeql-wake.yml").read_text(encoding="utf-8"))
        for path in sorted(self.WORKFLOWS.glob("*.y*ml")):
            if path.name == "codeql-wake.yml":
                continue
            with self.subTest(workflow=path.name):
                self.assertNotEqual(self._top_name(path.read_text(encoding="utf-8")), name)

    def test_docs_describe_the_wake_trigger(self) -> None:
        docs = (ROOT / "docs" / "CI.md").read_text(encoding="utf-8")
        blocks = _markdown_blocks(docs)
        self.assertTrue(
            any(
                ".github/workflows/codeql-wake.yml" in block
                for block in blocks
            ),
            "docs/CI.md must name the maintained CodeQL wake workflow path",
        )
        self.assertTrue(
            any(
                all(term in block.lower() for term in ("workflow_run", "codeql wake", "default branch"))
                for block in blocks
            ),
            "docs/CI.md must state that the trusted workflow runs from the default branch",
        )
        self.assertTrue(
            any(
                all(term in block.lower() for term in ("ci itself is not a trigger", "does not wait"))
                for block in blocks
            ),
            "docs/CI.md must state that CodeQL does not wait for CI to finish",
        )


class PublicExportJobTests(unittest.TestCase):
    """The public-export audit is its own job, and no hygiene command was dropped (#735 item 5).

    The all-files checks and the candidate export used to run serially in one job. Splitting
    them runs both in parallel. The split may move a command between jobs; it may never drop
    one, run one twice, or change its command or its condition. The same holds for the guest
    fixture builds: steps of public_export from #2198, their own job (guest_fixtures) again,
    so the gates that download them no longer wait for the export audit.
    """

    HYGIENE_STEPS = (
        "Check out repository",
        "Set up Python",
        "Install pre-commit",
        "Run shared all-files checks",
        "Enforce tracked-tree reference ratchet",
        "Enforce core runtime purity (no game addresses in src/rt)",
        "Locate the pinned Betterleaks binary",
        "Scan reachable sanitized Git history with Betterleaks",
        "Run Betterleaks synthetic canaries",
    )
    EXPORT_STEP = "Exercise public-export generation and candidate audit"
    #: public_export's steps: its checkout and Python setup, then the export step, and nothing else.
    EXPORT_JOB_STEPS = ("Check out repository", "Set up Python", EXPORT_STEP)
    FIXTURE_JOB = "guest_fixtures"
    #: The jobs that download a fixture artifact, and the artifact steps they run.
    FIXTURE_CONSUMERS = {
        "linux_arm64": ("Fetch the profile-zero fixture built from source",),
        "python_tools": ("Fetch the profile-zero fixture built from source",),
        "windows_runtime": ("Fetch the profile-zero fixture built from source",
                            "Fetch the homebrew fixtures built from source"),
    }
    #: The substantive jobs that needed public_export only to start after it.
    ORDERED_ONLY = ("native_tools", "linux_gcc16", "c_coverage", "android_build")
    #: The condition BUILD_PROFILE_ZERO carried in public_export: guest_fixtures' own, and its steps'.
    FIXTURE_ROUTE = (
        "needs.classify.outputs.allow_substantive == 'true' && "
        "(needs.classify.outputs.run_python == 'true' || "
        "needs.classify.outputs.run_windows == 'true' || "
        "needs.classify.outputs.run_installer == 'true')"
    )

    def setUp(self) -> None:
        self.blocks = _ci_job_blocks()

    @staticmethod
    def _step_names(block: list[str]) -> list[str]:
        return [line.strip()[len("- name: "):] for line in block if line.strip().startswith("- name: ")]

    # The steps of the former main_smoke and markdown jobs, now after hygiene's own, with
    # each one's command and the condition its job had (docs/CI.md, "Jobs per run").
    MAIN_SMOKE_STEPS = {
        "Run compact import/publication smoke": "run: python tools/import_audit_gate.py",
        "Run provenance record and disposition gap check": "run: python tools/provenance_record_gap.py --check",
    }
    # Skipped when native_tools runs, whose core part runs the same two commands
    # (test_main_smoke_commands_run_once_whenever_the_smoke_is_due).
    MAIN_SMOKE_CONDITION = (
        "if: ${{ needs.classify.outputs.run_main_smoke == 'true' && "
        "!(needs.classify.outputs.allow_substantive == 'true' && needs.classify.outputs.run_native == 'true') }}"
    )
    MARKDOWN_STEPS = {
        "Set up Node.js": 'node-version: "26.15.1"',
        "Install markdownlint from its lock file":
            "run: npm ci --prefix .github/markdownlint --ignore-scripts --no-audit --no-fund",
        "Lint repository Markdown":
            "run: node .github/markdownlint/node_modules/markdownlint-cli2/markdownlint-cli2-bin.mjs",
    }
    MARKDOWN_CONDITION = "if: ${{ !cancelled() && needs.classify.outputs.run_markdown == 'true' }}"
    # The steps of the former profile_zero_fixture job, in guest_fixtures after its checkout and
    # Python setup.
    PROFILE_ZERO_STEPS = (
        "Install PSPDEV from the checked-in lock",
        "Build the profile-zero fixture and check its pinned digests",
        "Upload the verified fixture",
        "Gate profile-zero imports on HLE review status",
        "Build Nakagawa Font Copy",
        "Build the homebrew fixtures for the Windows job",
        "Upload the homebrew fixtures",
    )
    PROFILE_ZERO_CONDITION = "if: ${{ env.BUILD_PROFILE_ZERO == 'true' }}"

    def _conditions(self, block: list[str], name: str) -> list[str]:
        step = _ci_step(block, name)
        self.assertIsNotNone(step, f"step {name!r} is missing")
        return [line.strip() for line in step or [] if line.strip().startswith("if:")]

    def test_hygiene_keeps_every_check_it_ran_before(self) -> None:
        self.assertEqual(
            self._step_names(self.blocks["hygiene"]),
            [*self.HYGIENE_STEPS, *self.MAIN_SMOKE_STEPS, *self.MARKDOWN_STEPS],
        )
        self.assertIn("pre-commit run --all-files --show-diff-on-failure",
                      "\n".join(self.blocks["hygiene"]))
        # Hygiene's own checks stay unconditional on every event.
        for name in self.HYGIENE_STEPS:
            with self.subTest(step=name):
                self.assertEqual(self._conditions(self.blocks["hygiene"], name), [])

    def test_main_smoke_commands_run_once_whenever_the_smoke_is_due(self) -> None:
        """Hygiene's smoke steps and native_tools' core part never both run, and never both skip."""
        conditions = {
            condition
            for name in self.MAIN_SMOKE_STEPS
            for condition in self._conditions(self.blocks["hygiene"], name)
        }
        self.assertEqual(len(conditions), 1, conditions)
        hygiene_if = _matched(re.fullmatch(r"if: \$\{\{(.*)\}\}", conditions.pop())).group(1)
        native_if = _job_if(self.blocks["native_tools"])
        core = "\n".join(self.blocks["native_tools"])
        self.assertIn("part: [core, translation, gpu, player, routes]", core)
        native_steps = [
            "\n".join(_ci_step(self.blocks["native_tools"], name) or [])
            for name in self._step_names(self.blocks["native_tools"])
        ]
        for name, command in self.MAIN_SMOKE_STEPS.items():
            with self.subTest(step=name):
                running = [step for step in native_steps if f"\n        {command}" in step]
                self.assertEqual(len(running), 1, f"native_tools no longer runs {command!r} once")
                self.assertIn("if: matrix.part == 'core'", running[0])
        for smoke in ("true", "false"):
            for substantive in ("true", "false"):
                for native in ("true", "false"):
                    outputs = {"run_main_smoke": smoke, "allow_substantive": substantive, "run_native": native}
                    context = {"needs": {"classify": {"result": "success", "outputs": outputs},
                                         "public_export": {"result": "success"}}}
                    with self.subTest(**outputs):
                        in_hygiene = _actions_eval(hygiene_if, context)
                        in_native = _actions_eval(native_if, context)
                        if smoke == "true":
                            self.assertNotEqual(in_hygiene, in_native)
                        else:
                            self.assertFalse(in_hygiene)

    def test_folded_main_smoke_and_markdown_steps_keep_their_commands_and_conditions(self) -> None:
        hygiene = self.blocks["hygiene"]
        for steps, condition in ((self.MAIN_SMOKE_STEPS, self.MAIN_SMOKE_CONDITION),
                                 (self.MARKDOWN_STEPS, self.MARKDOWN_CONDITION)):
            for name, command in steps.items():
                with self.subTest(step=name):
                    self.assertEqual(self._conditions(hygiene, name), [condition])
                    self.assertIn(command, "\n".join(_ci_step(hygiene, name) or []))
        # The main smoke waited for hygiene to pass: as later steps of the job it still
        # does (default success()). Markdown never waited, so it runs unless cancelled.
        self.assertNotIn("!cancelled()", self.MAIN_SMOKE_CONDITION)
        # Node.js comes after pre-commit, so no hook environment can pick it up.
        self.assertLess(_ci_step_index(hygiene, "Run shared all-files checks"),
                        _ci_step_index(hygiene, "Set up Node.js"))
        for job in ("markdown", "main_smoke", "profile_zero_fixture"):
            with self.subTest(job=job):
                self.assertNotIn(job, self.blocks, f"{job} is folded into another job")
        # The ruleset and the Trusted CI verdict require this exact check name.
        self.assertIn("    name: Hygiene and security", hygiene)
        # The merged job's limit is the sum of the three former jobs' limits.
        self.assertIn("    timeout-minutes: 35", hygiene)

    def test_betterleaks_history_scan_is_bounded_to_this_change(self) -> None:
        for name in ("Run shared all-files checks", "Locate the pinned Betterleaks binary"):
            self.assertIn("PRE_COMMIT_HOME: ${{ runner.temp }}/pre-commit",
                          "\n".join(_ci_step(self.blocks["hygiene"], name) or []))
        step = _ci_step(self.blocks["hygiene"], "Scan reachable sanitized Git history with Betterleaks")
        self.assertIsNotNone(step)
        step_text = "\n".join(step or [])
        self.assertIn("BASE_SHA: ${{ github.event.pull_request.base.sha }}", step_text)
        self.assertIn("revision=HEAD", step_text)
        self.assertIn('if [ -n "$BASE_SHA" ]; then\n            revision="${BASE_SHA}..HEAD"', step_text)
        self.assertNotIn("continue-on-error", step_text)
        options = " ".join((*betterleaks_canary.DETECTION_ONLY, *betterleaks_canary.HISTORY_OPTIONS))
        scans = [line.strip() for line in step or [] if '"$BETTERLEAKS_BIN" git .' in line]
        self.assertEqual(scans, [
            f'"$BETTERLEAKS_BIN" git . --config "$config" {options} --revision="$revision" 2>&1 | tee -a "$log"',
        ])
        self.assertIn("--no-allow-signatures", scans[0].split())
        self.assertIn("--git-max-blob-mib=100", scans[0].split())

    def test_betterleaks_history_scan_fails_when_content_is_skipped_over_a_limit(self) -> None:
        """Betterleaks v2 skips a blob over its size limit, or a commit over its tree limits, with a warning, and
        still reports no leaks with exit 0. Failing-before: the step ran the scanner alone, so a token in a skipped
        blob passed."""
        step = _ci_step(self.blocks["hygiene"], "Scan reachable sanitized Git history with Betterleaks")
        step_text = "\n".join(step or [])
        self.assertIn('          log="$RUNNER_TEMP/betterleaks-history.log"\n', step_text)
        self.assertIn("          set -euo pipefail\n", step_text)
        self.assertIn(
            f"          if grep -F -q '{betterleaks_canary.LIMIT_SKIP}' \"$log\"; then\n"
            '            echo "::error::Betterleaks skipped Git content over a size limit, so the history scan is '
            'incomplete"\n'
            "            exit 1\n"
            "          fi",
            step_text,
        )
        self.assertLess(step_text.index('| tee -a "$log"\n          done\n'), step_text.index("if grep -F -q"))

    def test_betterleaks_hook_scans_supplied_files_without_provider_requests(self) -> None:
        config = (ROOT / ".pre-commit-config.yaml").read_text(encoding="utf-8")
        entry = re.search(r"(?m)^        entry: betterleaks (.*)$", config)
        self.assertIsNotNone(entry)
        assert entry is not None
        options = " ".join(betterleaks_canary.DETECTION_ONLY)
        self.assertEqual(entry[1], f"fs --config .betterleaks.toml {options}")
        self.assertIn("--no-allow-signatures", entry[1].split())
        self.assertIn("        pass_filenames: true\n        stages: [pre-commit]", config[entry.end():])

    #: The exceptions each side of the history scan's repository holds, told apart by their bytes.
    BASE_EXCEPTIONS, HEAD_EXCEPTIONS = b"# the base commit's exceptions\n", b"# the pull request's own exceptions\n"

    def _run_history_scan(self, scanner: str, base: str = "",
                          ) -> tuple[subprocess.CompletedProcess[str], list[str], list[bytes]]:
        """Run the history step's own script as the runner does, with a stub scanner, in a repository whose HEAD
        changed .betterleaks.toml. ``base`` names the commit the pull request starts from (none: another event).
        Also return the arguments of each scan and the bytes of the configuration it was given. The stub's own
        ``$exceptions`` holds those bytes."""
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        step = _named_step("\n".join(self.blocks["hygiene"]), "Scan reachable sanitized Git history with Betterleaks")
        self.assertEqual(_step_fields(step)["shell"], "bash")
        with tempfile.TemporaryDirectory() as tmp:
            scratch = Path(tmp)
            repository = scratch / "checkout"
            repository.mkdir()
            run_git(["init", "-q"], cwd=repository, check=True, capture_output=True)
            for name, content in (("before", None), ("base", self.BASE_EXCEPTIONS), ("head", self.HEAD_EXCEPTIONS)):
                (repository / "note.md").write_text(f"{name}\n", encoding="utf-8")
                if content is not None:
                    (repository / ".betterleaks.toml").write_bytes(content)
                run_git(["-c", "core.autocrlf=false", "add", "."], cwd=repository, check=True, capture_output=True)
                run_git(["commit", "-qm", name], cwd=repository, check=True)
                run_git(["tag", name], cwd=repository, check=True, capture_output=True)
            stub = scratch / "betterleaks"
            stub.write_bytes((
                '#!/usr/bin/env bash\nprintf "%s\\n" "$*" >> "$NK_TEST_ARGS"\n'
                'while [ "$1" != --config ]; do shift; done\n'
                'exceptions="$(cat "$2")"\nprintf "%s\\n" "$exceptions" >> "$NK_TEST_ARGS.configs"\n'
                f"{scanner}\n").encode())
            stub.chmod(0o755)
            script = scratch / "step.sh"
            script.write_bytes(_step_script(step).encode("utf-8"))
            arguments = scratch / "arguments"
            env = isolated_git_env(root=repository) | {
                "BASE_SHA": base, "BETTERLEAKS_BIN": _bash_path(stub),
                "RUNNER_TEMP": _bash_path(scratch), "NK_TEST_ARGS": _bash_path(arguments)}
            done = subprocess.run(
                [bash, "--noprofile", "--norc", "-eo", "pipefail", _bash_path(script)], cwd=repository, env=env,
                capture_output=True, text=True, encoding="utf-8", timeout=60, check=False)
            configs = scratch / "arguments.configs"
            return (done, arguments.read_text(encoding="utf-8").splitlines() if arguments.is_file() else [],
                    configs.read_bytes().splitlines(keepends=True) if configs.is_file() else [])

    def test_betterleaks_history_step_passes_only_on_a_complete_clean_scan(self) -> None:
        """The scan's output goes through tee, so without pipefail the step would end with tee's exit code.
        Failing-before: with `set +o pipefail` ahead of the scan a leak exited 0 and every test passed."""
        for base, revision in (("", "HEAD"), ("base", "base..HEAD")):
            with self.subTest(base=base):
                done, scans, _ = self._run_history_scan("echo 'INF no leaks found' >&2", base)
                self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
                self.assertIn("no leaks found", done.stdout)
                self.assertTrue(scans, "the stub scanner did not run")
                for arguments in scans:
                    self.assertIn(f"--revision={revision}", arguments.split())
        for label, scanner in {
            "leak": "echo 'WRN leaks found: 1' >&2; exit 1",
            "scanner error": "echo 'FTL unable to load config' >&2; exit 2",
            "size-limit warning": f"echo 'WRN {betterleaks_canary.LIMIT_SKIP}' >&2",
        }.items():
            with self.subTest(label=label):
                done, scans, _ = self._run_history_scan(scanner)
                self.assertTrue(scans, "the stub scanner did not run")
                self.assertNotEqual(done.returncode, 0, done.stdout + done.stderr)

    def test_betterleaks_history_scan_needs_a_pull_requests_exceptions_on_its_base_too(self) -> None:
        """#5382. Failing before: the scan read .betterleaks.toml from the pull request's own checkout alone, so an
        exception added beside a secret excused it. A leak that either file reports fails the step. A base commit
        without the file, or one that cannot be read, stops it before any scan."""
        clean = "echo 'INF no leaks found' >&2"
        own, base_own = self.HEAD_EXCEPTIONS, self.BASE_EXCEPTIONS
        for base, exceptions in (("base", [own, base_own]), ("", [own])):
            with self.subTest(base=base):
                done, _, configs = self._run_history_scan(clean, base)
                self.assertEqual((done.returncode, configs), (0, exceptions), done.stdout + done.stderr)
        for refusing in (own, base_own):
            with self.subTest(refusing=refusing):
                leak = f'if [ "$exceptions" = "{refusing.decode().strip()}" ]; then echo "WRN leaks found: 1"; exit 1; fi'
                done, _, configs = self._run_history_scan(leak, "base")
                self.assertNotEqual(done.returncode, 0, done.stdout + done.stderr)
                self.assertEqual(configs[-1], refusing)
        for base in ("before", "0" * 40):
            with self.subTest(base=base):
                done, scans, _ = self._run_history_scan(clean, base)
                self.assertNotEqual(done.returncode, 0, done.stdout + done.stderr)
                self.assertEqual(scans, [], "the scanner ran without the base's exceptions")

    def test_hygiene_runs_its_scanner_checks_from_the_protected_canary(self) -> None:
        """A pull request can change a test module without a CI-change approval, so one that Hygiene ran could alter
        the job for the steps after it, and a test there could skip unseen. Failing-before: Hygiene ran two classes
        of this module before its Markdown lint, and with BETTERLEAKS_BIN blank they skipped and the step passed."""
        hygiene = _uncommented("\n".join(self.blocks["hygiene"]))
        self.assertNotRegex(hygiene, r"unittest|pytest|\btest_\w+")
        step = _named_step(hygiene, "Run Betterleaks synthetic canaries")
        self.assertEqual(_step_fields(step), {
            "shell": "bash", "run": 'python tools/betterleaks_canary.py --betterleaks "$BETTERLEAKS_BIN"'})
        canary = "tools/betterleaks_canary.py"
        self.assertIn(canary, ci_trust_verdict.protected_paths({canary: "x"}, {}, [_workflow_text("ci.yml")]))
        # Only the locate step sets the binary, so no later step can blank it.
        self.assertEqual([line.strip() for line in _uncommented(_workflow_text("ci.yml")).splitlines()
                          if re.search(r"\bBETTERLEAKS_BIN\s*[:=]", line)],
                         ['echo "BETTERLEAKS_BIN=$betterleaks_bin" >> "$GITHUB_ENV"'])

    def test_pre_commit_bootstrap_uses_a_hash_locked_closure(self) -> None:
        step = _ci_step(self.blocks["hygiene"], "Install pre-commit")
        self.assertIsNotNone(step)
        text = "\n".join(step or [])
        self.assertIn('--require-hashes', text)
        self.assertIn('pre-commit-requirements.txt', text)
        locks = re.findall(r"<<'LOCK'\n(.*?)\n\s*LOCK", text, re.DOTALL)
        self.assertEqual(len(locks), 1, "pre-commit must have exactly one hash lock")
        # PyYAML 6.0.5 ships a cp315 wheel, so the step installs wheels only and builds nothing.
        self.assertNotIn("--no-binary", text)
        self.assertNotIn("--no-build-isolation", text)

        def versions(lock: str) -> dict[str, str]:
            requirements = [line.strip().rstrip("\\").strip()
                            for line in lock.splitlines() if "==" in line]
            return {
                line.split("==", 1)[0].lower(): line.split("==", 1)[1]
                for line in requirements
            }

        (lock,) = locks
        package_versions = versions(lock)
        self.assertEqual(package_versions, {
            "cfgv": "3.5.0",
            "distlib": "0.4.5",
            "filelock": "4.7.0",
            "identify": "2.6.20",
            "nodeenv": "1.12.0",
            "packaging": "26.4",
            "platformdirs": "4.16.0",
            "pre-commit": "4.7.0",
            "pyyaml": "6.0.5",
            "python-discovery": "1.9.15",
            "virtualenv": "21.19.0",
        })
        self.assertEqual(lock.count("--hash=sha256:"), len(package_versions))

    def test_python_tools_step_installs_only_the_hashed_lock(self) -> None:
        step = _ci_step(self.blocks["python_tools"], "Install Python tooling dependencies")
        self.assertIsNotNone(step)
        installs = [line for line in step or [] if "pip install" in line]
        self.assertEqual(len(installs), 1)
        self.assertIn("--require-hashes -r tools/requirements-lock.txt", installs[0])
        # Building the checkout would pull an unhashed setuptools through build isolation.
        self.assertNotIn("--no-deps .", "\n".join(step or []))

    def test_export_step_moved_out_of_hygiene_into_its_own_job(self) -> None:
        self.assertNotIn(self.EXPORT_STEP, self._step_names(self.blocks["hygiene"]))
        self.assertIn(self.EXPORT_STEP, self._step_names(self.blocks["public_export"]))
        self.assertNotIn(self.EXPORT_STEP, self._step_names(self.blocks[self.FIXTURE_JOB]))
        # Each fixture step is in exactly one of the two jobs of the split: guest_fixtures. (The
        # native and C coverage jobs install PSPDEV with a step of the same name, as before.)
        for name in self.PROFILE_ZERO_STEPS:
            with self.subTest(step=name):
                self.assertEqual([job for job in ("public_export", self.FIXTURE_JOB)
                                  if name in self._step_names(self.blocks[job])], [self.FIXTURE_JOB])

    def test_export_job_keeps_the_candidate_audit_condition_and_command(self) -> None:
        export = "\n".join(_ci_step(self.blocks["public_export"], self.EXPORT_STEP) or [])
        self.assertIn("security_publication == 'true' ||", export)
        self.assertIn("github.event_name == 'workflow_dispatch'", export)
        self.assertIn("python tools/build_public_export.py --export-dir", export)
        self.assertIn('--public-safe-profile 2>&1 | tee "$log"', export)
        self.assertIn('status=("${PIPESTATUS[@]}")', export)
        self.assertIn('rc="${status[0]}"', export)
        self.assertIn('test "${status[1]}" -eq 0', export)
        self.assertIn("PROVENANCE_UNVERIFIED", export)
        # Review 2387-0087347807fa N-A: a failed gate whose text named PROVENANCE_UNVERIFIED passed.
        # The gates' part must hold no [FAIL] line, and the token is searched only after the last pass line.
        for line in ("marker='[ALL GATES PASSED] Public-export gates verified.'",
                     'last="$(grep -nxF "$marker" <<<"$output" | tail -n 1 | cut -d: -f1 || true)"',
                     'gates="$(head -n "$last" <<<"$output")"',
                     'audit="$(tail -n "+$((last + 1))" <<<"$output")"',
                     "if grep -q '^\\[FAIL\\] ' <<<\"$gates\"; then",
                     'if ! tail -n 5 <<<"$audit" | awk'):
            self.assertIn(line, export)
        self.assertNotIn('grep -q "PROVENANCE_UNVERIFIED" <<<"$output"', export)
        # Review 2387 (Fable) R2: a gate failing after a forged pass line landed in the audit half.
        self.assertIn('if grep -qF "[FAILED CLOSED] Public-export gates failed" <<<"$output"; then', export)
        self.assertLess(export.index("[FAILED CLOSED] Public-export gates failed"), export.index("marker='"))
        self.assertEqual(export.count('echo "a publication gate failed before the candidate audit ran" >&2'), 3)
        job = "\n".join(self.blocks["public_export"])
        self.assertIn("fetch-depth: 0", job)
        self.assertIn('python-version: "3.15.3"', job)

    def test_export_accepts_only_the_candidate_refusal_with_a_complete_log(self) -> None:
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        script = _step_script(_named_step("\n".join(self.blocks["public_export"]), self.EXPORT_STEP))
        passed = "[ALL GATES PASSED] Public-export gates verified.\n"
        reason = ("no externally trusted provenance ledger supplied via --provenance-ledger; the candidate's "
                  "own ledger cannot attest its own provenance, so attestation claims are unverified and the "
                  "audit cannot clear them (the release flow must supply the trusted ledger)")
        refusal = (passed + "[START] Public export\n[START] Candidate-Tree Audit\n"
                   "[FAIL] Candidate-Tree Audit elapsed=1.20s: PROVENANCE_UNVERIFIED: "
                   f"assets/public_provenance_ledger.json: {reason}\n"
                   "publication audit: FAIL (1 findings across 10 candidate files, candidate content)\n"
                   "ERROR: exported candidate failed the candidate-tree public audit before promotion.\n")
        end = "[END] Public export elapsed=2.50s"
        refused = refusal + end
        stub = """
        python() { echo "$report"; return "$rc_export"; }
        tee() { command tee "$@"; return "$rc_tee"; }
        """
        for report, export, tee, ok in (
            (refused, 1, 0, True), (refused, 0, 0, False), (refused, 1, 1, False),
            (refused, 137, 0, False), (refused, 2, 0, False), (refusal, 1, 0, False),
            (refusal + "[FAIL] Another gate\n" + end, 1, 0, False),
            (refused.replace("[START] Candidate", "ERROR: failed export\n[START] Candidate"), 1, 0, False),
            (refused + "\n[FAIL] Later error", 1, 0, False),
            (refused.replace("1 findings", "2 findings"), 1, 0, False),
            (refused.replace(reason, "candidate audit interrupted"), 1, 0, False),
            (refused.replace("ledger.json", "ledgerXjson"), 1, 0, False),
            (refused.replace("10 candidate", "0 candidate"), 1, 0, False),
            (refused.replace("[START] Public export\n", ""), 1, 0, False),
            (refused.replace("[FAIL] Candidate-Tree", "[FAIL] Other"), 1, 0, False),
            ("[FAIL] Publication Audit\n" + refused, 1, 0, False),
            ("PROVENANCE_UNVERIFIED\n" + passed + "other error", 1, 0, False),
        ):
            with self.subTest(report=report, export=export, tee=tee), tempfile.TemporaryDirectory() as temp:
                result = subprocess.run([bash, "-c", stub + script], text=True, capture_output=True,
                                        env=dict(os.environ, RUNNER_TEMP=temp, report=report,
                                                 rc_export=str(export), rc_tee=str(tee)))
                self.assertEqual(result.returncode == 0, ok, result.stderr)
                self.assertIn(report, result.stdout)

    def test_public_export_job_is_ungated_by_path(self) -> None:
        block = self.blocks["public_export"]
        self.assertIn("    if: ${{ always() && needs.classify.result == 'success' }}", block)
        self.assertIn("    needs: classify", block)
        # The job holds the export step and the setup it needs, and nothing else: no fixture
        # step, and no env of its own that a step could gate on.
        self.assertEqual(self._step_names(block), list(self.EXPORT_JOB_STEPS))
        self.assertNotIn("    env:", block)
        self.assertNotIn("BUILD_PROFILE_ZERO", "\n".join(block))
        # Neither the job nor the export step reads a path output.
        ungated = "\n".join(block)
        for gate in ("run_python", "run_native", "run_windows", "run_installer", "run_markdown",
                     "run_main_smoke", "docs_only", "allow_substantive"):
            self.assertNotIn(gate, ungated, "public_export must not be path-gated on %s" % gate)
        for name in self.EXPORT_JOB_STEPS[:2]:
            with self.subTest(step=name):
                self.assertEqual(self._conditions(block, name), [])
        self.assertEqual(
            self._conditions(block, self.EXPORT_STEP),
            ["if: >-"],
        )
        self.assertIn("    timeout-minutes: 30", block)

    def test_guest_fixtures_run_under_the_condition_their_steps_had(self) -> None:
        """The fixture job runs exactly when BUILD_PROFILE_ZERO held in public_export, and its steps
        keep that condition, each command and their order."""
        block = self.blocks[self.FIXTURE_JOB]
        self.assertIn("    name: Guest fixtures built from source", block)
        self.assertIn("    needs: [classify]", block)
        self.assertEqual(_job_if(block), "always() && needs.classify.result == 'success' && " + self.FIXTURE_ROUTE)
        env_start = block.index("    env:")
        steps_start = block.index("    steps:")
        self.assertEqual(
            " ".join(line.strip() for line in block[env_start:steps_start]),
            "env: BUILD_PROFILE_ZERO: >- ${{ " + self.FIXTURE_ROUTE + " }}",
        )
        self.assertIn("    timeout-minutes: 15", block)
        self.assertEqual(self._step_names(block), ["Check out repository", "Set up Python", *self.PROFILE_ZERO_STEPS])
        for name in self._step_names(block):
            with self.subTest(step=name):
                expected = [self.PROFILE_ZERO_CONDITION] if name in self.PROFILE_ZERO_STEPS else []
                self.assertEqual(self._conditions(block, name), expected)
        # The checkout and the Python setup are public_export's, with the same action pins and
        # Python, but the default depth-1 checkout: full history is for the export's history audit.
        export = self.blocks["public_export"]
        for name in ("Check out repository", "Set up Python"):
            with self.subTest(step=name):
                uses = [line.strip() for line in _ci_step(block, name) or [] if line.strip().startswith("uses:")]
                self.assertEqual(len(uses), 1)
                self.assertEqual(uses, [line.strip() for line in _ci_step(export, name) or []
                                        if line.strip().startswith("uses:")])
        checkout = [line.strip() for line in _ci_step(block, "Check out repository") or [] if line.strip()]
        self.assertEqual(checkout[-2:], ["with:", "persist-credentials: false"])
        self.assertNotIn("fetch-depth: 0", "\n".join(block))
        self.assertIn('          python-version: "3.15.3"', _ci_step(block, "Set up Python") or [])
        # The same runner as public_export: the classifier's 26.04 choice.
        self.assertIn(f"    runs-on: {SELF_HOSTED_RUNS_ON_2604}", block)
        self.assertNotIn("security_publication", "\n".join(block))

    def test_platform_gates_wait_only_for_the_fixtures_they_download(self) -> None:
        # The main smoke runs only on main pushes and is not a substantive gate: it keeps
        # hygiene, as later steps of the hygiene job.
        hygiene = self.blocks["hygiene"]
        for name in self.MAIN_SMOKE_STEPS:
            with self.subTest(step=name):
                self.assertLess(_ci_step_index(hygiene, "Run Betterleaks synthetic canaries"),
                                _ci_step_index(hygiene, name))
        # A job that downloads a fixture artifact waits for the job that builds it and requires
        # its success; one that needed public_export only to start after it waits for classify
        # alone. Neither waits for hygiene or the export audit, whose results ci_required reads.
        for job in (*self.FIXTURE_CONSUMERS, *self.ORDERED_ONLY):
            with self.subTest(job=job):
                lines = self.blocks[job]
                block = "\n".join(lines)
                consumer = job in self.FIXTURE_CONSUMERS
                expected = "[classify, guest_fixtures]" if consumer else "[classify]"
                self.assertRegex(block, rf"(?m)^    needs: {re.escape(expected)}$")
                self.assertEqual(len(re.findall(r"(?m)^    needs:", block)), 1)
                self.assertNotIn("needs.hygiene.result", block)
                self.assertNotIn("needs.public_export", block)
                self.assertEqual("needs.guest_fixtures.result == 'success'" in _job_if(lines), consumer)
                self.assertEqual("needs.guest_fixtures" in block, consumer)
                downloads = [name for name in self._step_names(lines)
                             if "actions/download-artifact@" in "\n".join(_ci_step(lines, name) or [])
                             and re.search(r"name: (profile-zero-fixture|homebrew-fixtures)$",
                                           "\n".join(_ci_step(lines, name) or []), re.M)]
                self.assertEqual(downloads, list(self.FIXTURE_CONSUMERS.get(job, ())))
        # No other job names a fixture artifact but the one that uploads them, and only the
        # aggregates wait for the audit.
        for job, lines in self.blocks.items():
            with self.subTest(job=job):
                text = "\n".join(lines)
                if job not in (*self.FIXTURE_CONSUMERS, self.FIXTURE_JOB):
                    self.assertNotRegex(text, r"(?m)^ +name: (profile-zero-fixture|homebrew-fixtures)$")
                if job not in ("ci_required", "ci_quick"):
                    needs_line = re.search(r"(?m)^    needs: (.+)$", text)
                    if needs_line:
                        self.assertNotIn("public_export", needs_line.group(1))
                        self.assertNotIn("hygiene", needs_line.group(1))

    def test_profile_zero_fixture_is_built_from_source_for_its_consumers(self) -> None:
        """#1100: the fixture is built and digest-checked in CI, never committed."""
        block = self.blocks[self.FIXTURE_JOB]
        names = self._step_names(block)
        # The fixture steps follow the job's checkout and Python setup and keep the order the
        # separate job and then public_export ran them in. The export audits its own checkout
        # in public_export, which no fixture build touches.
        self.assertEqual(names[names.index("Set up Python") + 1:], list(self.PROFILE_ZERO_STEPS))
        fixture = "\n".join(block)
        self.assertIn("sha256sum --check --strict SHA256SUMS", fixture)
        self.assertIn("name: profile-zero-fixture", fixture)
        self.assertIn("if-no-files-found: error", fixture)
        # #341: the verified guest's imports are gated on HLE review status.
        gate = "\n".join(_ci_step(block, "Gate profile-zero imports on HLE review status") or [])
        self.assertIn("--imports tests/fixtures/profile_zero/prebuilt/profile_zero_guest.prx", gate)
        self.assertIn("--check-profile-zero-imports", gate)
        # The PSP font-copy app is built with the same locked PSPDEV, through its import gate.
        app = "\n".join(_ci_step(block, "Build Nakagawa Font Copy") or [])
        self.assertIn("make --no-print-directory -C src/psp_companion "
                      'BUILD_DIR="$RUNNER_TEMP/fontcopy"', app)
        self.assertIn("    timeout-minutes: 15", block)
        self.assertIn("    timeout-minutes: 30", self.blocks["public_export"])
        for job in self.FIXTURE_CONSUMERS:
            with self.subTest(job=job):
                consumer = "\n".join(self.blocks[job])
                self.assertIn("needs.guest_fixtures.result == 'success'", consumer)
                self.assertIn("name: profile-zero-fixture", consumer)
                self.assertIn("path: tests/fixtures/profile_zero/prebuilt", consumer)

    def test_homebrew_fixtures_are_built_from_source_for_the_windows_job(self) -> None:
        """#2143: the homebrew route tests run on Windows on programs this run built."""
        build = "\n".join(_ci_step(self.blocks[self.FIXTURE_JOB],
                                   "Build the homebrew fixtures for the Windows job") or [])
        self.assertIn("for fixture in pspdev_phase5 homebrew_view; do", build)
        self.assertIn('if [ "$(git rev-parse HEAD)" != "$GITHUB_SHA" ]; then', build)
        self.assertIn('printf \'%s\\n\' "$GITHUB_SHA" > "$out/BUILT_FROM"', build)
        self.assertIn("sha256sum BUILT_FROM */EBOOT.PBP */main.c */Makefile > SHA256SUMS", build)
        self.assertIn("sha256sum --check --strict SHA256SUMS", build)
        upload = "\n".join(_ci_step(self.blocks[self.FIXTURE_JOB], "Upload the homebrew fixtures") or [])
        self.assertIn("name: homebrew-fixtures", upload)
        self.assertIn("if-no-files-found: error", upload)

        windows = self.blocks["windows_runtime"]
        fetch = "Fetch the homebrew fixtures built from source"
        run = "Run the homebrew import routes on the fixtures built from source"
        # The homebrew part, a group of its own since #3166; no step moved in the file, so
        # the two still follow the display smoke, and the fetch comes first.
        self.assertLess(_ci_step_index(windows, "Build and run display presentation smoke"),
                        _ci_step_index(windows, fetch))
        names = self._step_names(windows)
        self.assertEqual(names[names.index(fetch) + 1], run)
        for name in (fetch, run):
            with self.subTest(step=name):
                self.assertIn("        if: contains(matrix.parts, 'homebrew')", _ci_step(windows, name) or [])
        self.assertIn("path: ${{ runner.temp }}/homebrew-fixtures",
                      "\n".join(_ci_step(windows, fetch) or []))
        step = "\n".join(_ci_step(windows, run) or [])
        self.assertIn('NK_HOMEBREW_E2E_REQUIRED: "1"', step)
        self.assertIn("NK_HOMEBREW_EBOOT_DIR: ${{ runner.temp }}/homebrew-fixtures", step)
        self.assertIn("timeout-minutes: 25", step)
        # The tests build the player: without the UCRT64 Vulkan headers that build fails
        # and the route would never run (the bare-OK check below would then fail the step).
        self.assertIn("VULKAN_SDK: /ucrt64", step)
        self.assertIn("MAKEFLAGS: -j4", step)
        self.assertIn("command -v pwsh\n", step)
        self.assertIn("command -v git\n", step)
        self.assertIn('(cd "$dir" && sha256sum --check --strict SHA256SUMS)', step)
        self.assertIn('if [ "$built_from" != "$SR_SOURCE_COMMIT" ]; then', step)
        # #3299: the --prepare cases need this step's player build too. Pin the
        # arguments passed to the invocation whose summary the step checks.
        invocation = _matched(re.search(
            r'^ +PYTHONPATH=tools "\$py" -m unittest -v (.+) 2>&1 \| tee "\$log"$',
            step.replace("\\\n", ""), re.MULTILINE,
        ))
        self.assertCountEqual(invocation.group(1).split(), [
            f"test_player_package_route.TestPlayerPackageRoute.{method}" for method in (
                "test_homebrew_eboot_imports_and_builds_as_experimental",
                "test_homebrew_finds_its_own_files_in_its_memory_stick_folder",
                "test_homebrew_second_folder_stop_keeps_folders_out_of_the_report",
                "test_prepare_refuses_another_disc_before_writing_anything",
                "test_prepare_refuses_another_disc_in_any_accepted_form_leaving_nothing",
                "test_prepare_on_an_uncatalogued_disc_stops_at_the_title_list",
                "test_prepare_without_build_tools_stops_with_code_3",
                "test_prepare_build_failure_stops_with_code_4",
                "test_sealed_disc_goes_from_cso_to_play_through_the_player",
                "test_sealed_disc_goes_from_psn_to_play_through_the_player",
            )
        ])
        # A skip is not a pass.
        self.assertIn("tail -n 1 \"$log\" | tr -d '\\r' | grep -qx 'OK'", step)
        self.assertIn("    SR_SOURCE_COMMIT: ${{ github.sha }}", "\n".join(windows))

    def test_ci_required_still_requires_hygiene_and_export(self) -> None:
        required = "\n".join(self.blocks["ci_required"])
        self.assertIn("needs: [classify, hygiene, public_export, guest_fixtures, python_tools, native_tools, android_build, windows_runtime, windows_installer]", required)
        self.assertIn("HYGIENE_RESULT: ${{ needs.hygiene.result }}", required)
        self.assertIn("PUBLIC_EXPORT_RESULT: ${{ needs.public_export.result }}", required)
        self.assertIn("GUEST_FIXTURES_RESULT: ${{ needs.guest_fixtures.result }}", required)
        aggregate = (ROOT / "tools" / "ci_required.py").read_text(encoding="utf-8")
        self.assertIn('_FIXTURE_GATE = ("guest-fixtures", "GUEST_FIXTURES_RESULT", '
                      '("RUN_PYTHON", "RUN_WINDOWS", "RUN_INSTALLER"))', aggregate)


def _ci_step_with(block: list[str], needle: str) -> list[str] | None:
    """The lines of the first step containing ``needle`` anywhere in its body.

    Unlike :func:`_ci_step` this also finds a step whose ``- name:`` is a folded
    scalar (``- name: >-`` followed by continuation lines), which the sharded
    Python test step uses.
    """
    for index, line in enumerate(block):
        if not line.strip().startswith("- name: "):
            continue
        indent = len(line) - len(line.lstrip())
        end = index + 1
        while end < len(block):
            candidate = block[end]
            if candidate.strip().startswith("- ") and len(candidate) - len(candidate.lstrip()) == indent:
                break
            end += 1
        step = block[index:end]
        if any(needle in step_line for step_line in step):
            return step
    return None


def _inline_runs(text: str) -> list[str]:
    """YAML folds deeper lines into a plain run value, including a later Make override."""
    folded = re.sub(r"\n(?: *\n)* {9,}", " ", text)
    return re.findall(r"^        (run: .+)$", folded, re.M)


def _folded_run(step: list[str]) -> str:
    """A step's shell text with line continuations folded into single spaces."""
    folded = re.sub(r"\\\s*\n\s*", " ", "\n".join(step))
    return re.sub(r"\s+", " ", folded)


class CoverageWiringTests(unittest.TestCase):
    """Coverage is measured beside the gates and published informationally.

    The measurement may not weaken a gate: the Python shards run the exact module
    list they always ran under unittest, the native gates run unprofiled in
    native_tools while c_coverage, a job ci_required never reads, builds and runs the
    same self-tests again with gcov, and both uploads are informational
    (``.github/codecov.yml``, ``fail_ci_if_error: false``), so a Codecov outage
    cannot fail a required job (#2394).
    """

    PYTHON_TEST_NEEDLE = "Run Python unit tests"
    C_JOB = "c_coverage"
    C_WRAPPER_STEP = "Put the coverage gcc wrapper first on PATH"
    C_COLLECT_STEP = "Collect the gcov reports"
    C_MEASURE_PREFIX = "Measure the "
    #: The one job that uploads, and its two uploads: step name, flag, and the directory the
    #: step before it downloads the measuring job's artifact into.
    UPLOAD_JOB = "coverage_upload"
    UPLOADS = {
        "python_tools": ("Upload Python coverage to Codecov", "python", "${{ runner.temp }}/coverage-python"),
        "c_coverage": ("Upload C coverage to Codecov", "c", "${{ runner.temp }}/c-coverage-gcov"),
    }
    #: Each measuring job's artifact step, the artifact, and the upload job's step that fetches it.
    ARTIFACTS = {
        "python_tools": ("Keep the Python coverage report for the upload job", "coverage-python-shard-",
                         "Fetch the Python coverage reports"),
        "c_coverage": ("Keep the C coverage reports for the upload job", "coverage-c",
                       "Fetch the C coverage reports"),
    }
    #: native_tools' setup, repeated byte for byte so both jobs build against the same
    #: packages and pinned libraries and share their caches.
    C_SETUP_STEPS = (
        "Check out repository",
        "Set up Python",
        "Key the native apt packages",
        "Restore the native apt package cache",
        "Install native test dependencies",
        "Install the pinned CMake",
        "Key the pinned SDL3 install",
        "Restore the pinned SDL3 install",
        "Build pinned SDL3 for headless Linux runtime",
        "Install the pinned SDL3 into the Linux prefix",
        "Key the pinned SDL3_ttf install",
        "Restore the pinned SDL3_ttf install",
        "Build pinned SDL3_ttf with vendored FreeType and HarfBuzz",
        "Install and verify pinned SDL3_ttf and shaping libraries",
        "Install PSPDEV from the checked-in lock",
        "Select the lavapipe Vulkan ICD",
    )
    #: Every native_tools gate is either measured or named here with the reason it is not, so a
    #: gate added later fails this test until it is classified (docs/CI.md, "Coverage").
    #: Gates c_coverage measures through make: the gate's step, and the targets it builds again.
    C_MEASURED_BY_MAKE = {
        "Build and run the vendored FFmpeg H.264 media selftest": ("psmf-media-selftest",),
        "Run native core test suite (hostile parsers, catalog, launch resolution, POSIX process)":
            ("native-core-tests",),
        "Build and run HLE thread selftest (links SDL3)": ("hle-thread-selftest",),
        "Run Linux title-configured HLE selftests": ("hle-title-selftest",),
        "Run Linux AOT return-boundary selftest": ("aot-return-boundary-thread-selftest",),
        "Run Linux scheduler selftest matrix": ("sched-selftest",),
        "Run Linux dispatch isolation selftest matrix": ("dispatch-isolation-selftest",),
        "Run Linux AOT/interpreter cosimulation": ("cosim-selftest",),
        "Run Linux snapshot execution selftest": ("snapshot-selftest",),
        "Run Linux verify selftest": ("verify-selftest",),
        "Run Linux GPU snapshot sync selftest": ("gpu-snapsync-selftest",),
        "Run host present pacing selftest (links SDL3)": ("gui-present-selftest",),
        _AUDIO_STEP: ("audio-selftest",),
        "Run native player UI regressions headlessly": ("player-ui-regressions",),
        "Run Linux native player UI tests headlessly": ("player-ui-tests",),
        "Verify lavapipe and run GPU capture selftest": ("gpu-capture-selftest",),
        "Run GPU coherence selftest on lavapipe": ("gpu-coherence-selftest", "vram-view-identity-selftest"),
        "Run GPU texture scaling selftest on lavapipe": ("gpu-texscale-selftest",),
        _GPU_ACE_MIPS_STEP: ("gpu-ace-selftest", "gpu-mips-selftest"),
        "Run the FSR 3 pass selftest on lavapipe": ("fsr3-pass-selftest",),
        "Run the FSR 3 frame generation refusal on lavapipe": ("fsr3-fg-pass-selftest",),
    }
    #: Self-tests native_tools compiles directly: c_coverage repeats the step itself.
    C_COPIED_STEPS = (
        "Run selftest (C++ interpreter unit tests under UBSan)",
        "Run portable FPU/VFPU conversion selftest under UBSan",
        "Run VFPU table loader selftest (source-owned, no game inputs)",
        "Run watchpoints-file parser selftest (source-owned, no game inputs)",
        "Run strbuf checked-append formatting selftest under UBSan",
        "Run VFPU interpreter selftest (source-owned, no game inputs)",
        "Run ATRAC3+ decoder and bridge selftests (source-owned, no game inputs)",
    )
    #: Gates that are not C self-tests, or that would measure deliberately broken code.
    C_NOT_MEASURED = {
        "Qualify the display fixture through the player": "a launch through the player",
        **dict.fromkeys(_SANITIZER_PROOFS.values(), "a proof of the compilers, not a self-test"),
        "Run import-coverage and fake-success audit gate": "a Python audit",
        "Run provenance record and disposition gap check": "a Python check",
        "Compile host-neutral runtime objects on Linux": "compiles only",
        "Check 32-bit format specifier portability across portable core": "a syntax-only build",
        "Compile GE frontend profiling mode": "compiles only",
        "Run title-configured HLE behaviour tests on Linux":
            "a Python driver over the hle-title-selftest-one build that is measured",
        _NIGHTLY_REPEAT_STEP: "reruns binaries already measured",
        _GPU_TWIN_MUTANTS_STEP: "mutants",
        _DIALOG_RENDER_STEP: "a presenter route: hle-thread-selftest rebuilt with the GUI dialog fixture "
                             "(SR_GUI_DIALOG_RENDER_SELFTEST); the HLE step measures it without",
        "Run fsr1 display smoke on lavapipe": "an end-to-end display route",
        "Run anime4k display smoke on lavapipe": "an end-to-end display route",
        _GL_PRESENT_STEP: "a Python presenter harness that compiles in a temporary directory",
        "Run Linux cosimulation mutation corpus": "mutants",
        **dict.fromkeys(_PACKAGE_LEVEL_STEPS, "optimised builds; the same gates are measured at -O0"),
        "Reproduce the FSR 3 shaders with the pinned DXC": "shader bytes, no C",
        "Reproduce the GLSL shaders with the pinned glslc": "shader bytes, no C",
        "Run the parser mutation fuzzers under ASan and UBSan":
            "sanitizer builds; native-core-tests measures the same harness",
        "Run the parser selftests under clang UBSan (trap mode)":
            "clang sanitizer builds; native-core-tests measures the same harness",
        "Configure, build, and test CMake Linux player": "an end-to-end player route",
        "Build the CMake Linux Release configuration": "compiles only",
        "Build the CMake Linux player against the bootstrapped SDL3": "compiles only",
        "Run the pinned gu-cube player smoke": "an end-to-end player route",
        _CORPUS_SMOKE_STEP: "an end-to-end player route",
        "Run the Linux player package route": "an end-to-end player route",
        "Build and run the Linux showcase headlessly": "an end-to-end player route",
        "Build and run the profile-zero production route on Linux": "an end-to-end route",
        "Smoke the CMake Linux player headlessly": "an end-to-end player route",
        "Stage the installed Linux player and smoke the installed binary": "an end-to-end player route",
        "Build run_elf (Interpreter runner)": "a codegen gate",
        "Generate synthetic microtest C source (Gate A — generic MIPS III + FPU)": "a codegen gate",
        "Compile MIPS microtest ELF (Gate A, -march=r4000 -mfp32)": "a codegen gate",
        "Generate synthetic microtest C source (Gate B — Allegrex extensions)": "a codegen gate",
        "Compile MIPS microtest ELF (Gate B, -march=r4000)": "a codegen gate",
        "Create dummy init trace for interpreter": "a codegen gate",
        "Generate golden oracle trace (Gate A)": "a codegen gate",
        "Run recompiler codegen gate (Gate A — compile and verify MIPS-to-C translation)": "a codegen gate",
        "Generate golden oracle trace (Gate B)": "a codegen gate",
        "Run recompiler codegen gate (Gate B — Allegrex extensions)": "a codegen gate",
        "Run synthetic framebuffer-memory parity checks (A/B framebuffer diffs)": "a codegen gate",
        "Run the analysis IR module gate on the showcase PRXs": "a Python test",
        "Run the PSPSDK-built symbol and routine tests": "a Python test",
        _STRICT_COMPILE_STEP: "a syntax-only build",
        _SDL3_PYTHON_STEP: "Python tests",
        _SHOWCASE_MOVED_STEP: "a Python test of built packages",
        _SLOW_SDL3_PYTHON_STEP: "Python tests over builds of their own",
    }

    def setUp(self) -> None:
        self.blocks = _ci_job_blocks()
        self.ci = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")

    def _measure_steps(self) -> list[str]:
        block = self.blocks[self.C_JOB]
        names = [line.strip()[len("- name: "):] for line in block if line.strip().startswith("- name: ")]
        measured = [name for name in names if name.startswith(self.C_MEASURE_PREFIX)]
        self.assertTrue(measured, "c_coverage measures nothing")
        return measured

    def test_python_shards_run_their_unchanged_module_list_under_coverage(self) -> None:
        step = _ci_step_with(self.blocks["python_tools"], "coverage run")
        self.assertIsNotNone(step, "python_tools no longer measures its shards")
        text = _folded_run(step or [])
        # The measured run is the same planner output, the same sys.path and the
        # same unittest invocation (ci_test_shards --run, which checks the skips after it); only the
        # measurement wrapper is added.
        self.assertIn("python tools/ci_test_shards.py --shard", text)
        self.assertIn("shard $SHARD received no test modules", text)
        self.assertIn(
            'PYTHONPATH=tools python -m coverage run --parallel-mode --source=tools '
            '-m ci_test_shards --run python_tools "${mods[@]}"',
            text,
        )
        self.assertEqual(text.count("-m ci_test_shards --run "), 1, "a shard must run unittest exactly once")
        self.assertIn("python -m coverage combine", text)
        self.assertIn("python -m coverage xml -o coverage-python.xml", text)
        keep = "\n".join(_ci_step(self.blocks["python_tools"], self.ARTIFACTS["python_tools"][0]) or [])
        self.assertIn("name: coverage-python-shard-${{ matrix.shard }}", keep)
        self.assertIn("path: coverage-python.xml", keep)
        self.assertIn("if-no-files-found: error", keep)

    def test_c_coverage_is_a_hosted_job_beside_native_tools_that_no_gate_reads(self) -> None:
        block = self.blocks[self.C_JOB]
        native = self.blocks["native_tools"]
        # The native gates run unprofiled: no instrumented build, no upload in their job.
        self.assertNotIn("--coverage", "\n".join(native))
        self.assertNotIn("codecov", "\n".join(native))
        self.assertIn('make -j"$(nproc)" CC=gcc native-core-tests', "\n".join(_ci_step(
            native, "Run native core test suite (hostile parsers, catalog, launch resolution, POSIX process)") or []))
        # It runs when native_tools does, and only on the nightly schedule or a manual run: the
        # Trusted CI verdict waits for the whole CI run, which this job would outlast.
        self.assertEqual(
            _job_if(block),
            _job_if(native) + " && (github.event_name == 'schedule' || github.event_name == 'workflow_dispatch')",
        )
        needs = [line.strip() for line in block if line.startswith("    needs: ")]
        self.assertEqual(needs, [line.strip() for line in native if line.startswith("    needs: ")])
        # A hosted runner: the measurement never takes a self-hosted pool slot from a gate.
        self.assertIn("    runs-on: ubuntu-24.04", block)
        self.assertNotIn("linux_runner", "\n".join(block))
        # Not required: ci_required neither needs nor reads it, so it can never fail or hold a merge.
        required = "\n".join(self.blocks["ci_required"])
        self.assertNotIn(self.C_JOB, required)
        self.assertNotIn(self.C_JOB, (ROOT / "tools" / "ci_required.py").read_text(encoding="utf-8"))

    def test_c_coverage_repeats_native_tools_setup_byte_for_byte(self) -> None:
        block = self.blocks[self.C_JOB]
        for name in self.C_SETUP_STEPS:
            with self.subTest(step=name):
                ours = _ci_step(block, name)
                self.assertIsNotNone(ours, f"c_coverage lost the setup step {name!r}")
                # A step's lines run on to the comment above the next step: compare the step itself.
                self.assertEqual(_uncommented("\n".join(ours or [])).rstrip(),
                                 _uncommented("\n".join(_ci_step(self.blocks["native_tools"], name) or [])).rstrip())
        # Package installs go through the workflow's apt helper, as everywhere else.
        self.assertIn('bash -c "$NK_APT_INSTALL" nk-apt-install',
                      "\n".join(_ci_step(block, "Install native test dependencies") or []))

    def test_every_compile_is_instrumented_by_the_gcc_wrapper(self) -> None:
        block = self.blocks[self.C_JOB]
        wrapper = _folded_run(_ci_step(block, self.C_WRAPPER_STEP) or [])
        # The wrapper runs the real gcc, found before the wrapper exists, with --coverage
        # added, and goes first on PATH for every later step.
        self.assertIn("for compiler in gcc g++; do", wrapper)
        self.assertIn('real="$(command -v "$compiler")"', wrapper)
        self.assertIn('exec %s --coverage "$@"', wrapper)
        self.assertIn('"$real" > "$wrapper_dir/$compiler"', wrapper)
        self.assertIn('echo "$wrapper_dir" >> "$GITHUB_PATH"', wrapper)
        # After every setup step, so the pinned libraries are built uninstrumented, and
        # before every measurement; the next step fails if the wrapper is not the gcc found.
        wrapper_index = _ci_step_index(block, self.C_WRAPPER_STEP)
        for name in self.C_SETUP_STEPS:
            with self.subTest(setup=name):
                self.assertLess(_ci_step_index(block, name), wrapper_index)
        build_dir_step = "\n".join(_ci_step(block, "Create build directory") or [])
        self.assertIn('test "$(command -v gcc)" = "$RUNNER_TEMP/coverage-gcc/gcc"', build_dir_step)
        self.assertIn('test "$(command -v g++)" = "$RUNNER_TEMP/coverage-gcc/g++"', build_dir_step)
        for name in self.C_COPIED_STEPS:
            with self.subTest(copied=name):
                self.assertLess(wrapper_index, _ci_step_index(block, name))
        for name in self._measure_steps():
            with self.subTest(measure=name):
                self.assertLess(wrapper_index, _ci_step_index(block, name))
                text = _uncommented("\n".join(_ci_step(block, name) or []))
                # The gates' own make commands: instrumentation comes from the wrapper alone.
                self.assertNotIn("--coverage", text)
                self.assertNotIn("CFLAGS=", text)
                self.assertIn("make CC=gcc", text)
                self.assertNotIn("mutant", text)

    def test_every_native_gate_is_measured_or_named_as_not_measured(self) -> None:
        measured = set(self.C_MEASURED_BY_MAKE)
        copied = set(self.C_COPIED_STEPS)
        skipped = set(self.C_NOT_MEASURED)
        self.assertFalse(measured & copied or measured & skipped or copied & skipped)
        self.assertEqual(measured | copied | skipped, set(_NATIVE_SERIAL_GATES))

    def test_every_measured_gate_target_is_built_again_under_coverage(self) -> None:
        native = self.blocks["native_tools"]
        measured = _uncommented("\n".join("\n".join(_ci_step(self.blocks[self.C_JOB], name) or [])
                                          for name in self._measure_steps()))
        # These recipes use sanitizers too. A command-line override wins over the Makefile.
        for command in ("make CC=gcc native-core-tests",
                        "make CC=gcc H264_FFMPEG=1 BUILD_ROOT=build/ffmpeg-h264 psmf-media-selftest"):
            self.assertIn(f"run: {command}", _inline_runs(measured))
        for step, targets in self.C_MEASURED_BY_MAKE.items():
            gate = _uncommented("\n".join(_ci_step(native, step) or []))
            for target in targets:
                with self.subTest(step=step, target=target):
                    self.assertRegex(gate, rf"make [^\n]*\b{re.escape(target)}\b")
                    self.assertRegex(measured, rf"make [^\n]*\b{re.escape(target)}\b")
        # Everything the job builds lands under build/, where the collection step looks.
        self.assertNotIn("RUNNER_TEMP/", measured.replace('"$RUNNER_TEMP/vulkan-summary.txt"', "")
                         .replace('"$RUNNER_TEMP/texscale.log"', ""))

    def test_the_directly_compiled_selftests_are_copied_byte_for_byte(self) -> None:
        block = self.blocks[self.C_JOB]
        part = "        if: matrix.part == 'translation'"
        for name in self.C_COPIED_STEPS:
            with self.subTest(step=name):
                gate = _ci_step(self.blocks["native_tools"], name) or []
                self.assertIn(part, gate)
                ours = _ci_step(block, name)
                self.assertIsNotNone(ours, f"c_coverage does not repeat {name!r}")
                self.assertEqual(_uncommented("\n".join(ours or [])).rstrip(),
                                 _uncommented("\n".join(line for line in gate if line != part)).rstrip())
                # After the translation selftests, which generate the headers they include.
                self.assertLess(_ci_step_index(block, "Measure the HLE, scheduler, dispatch and translation selftests"),
                                _ci_step_index(block, name))

    def test_the_gpu_measurement_keeps_the_gates_guards(self) -> None:
        text = _uncommented("\n".join(_ci_step(self.blocks[self.C_JOB], "Measure the GPU selftests on lavapipe") or []))
        self.assertIn('grep -qi llvmpipe "$RUNNER_TEMP/vulkan-summary.txt"', text)
        self.assertIn("if grep -q '^SKIP gpu-texscale' \"$RUNNER_TEMP/texscale.log\"; then", text)
        self.assertIn("NK_UI_VK_REQUIRE=1 make CC=gcc fsr3-pass-selftest", text)

    def test_c_gcov_reports_are_generated_from_the_repository_root(self) -> None:
        text = _folded_run(_ci_step(self.blocks[self.C_JOB], self.C_COLLECT_STEP) or [])
        # gcov runs in the step's working directory, the repository root, where the
        # objects' recorded src/... paths resolve. A cd into the build directory would
        # bring back the header-only reports Codecov rejected.
        self.assertNotIn("cd ", text)
        # Notes files of mutants built inside a measured target are skipped.
        self.assertIn("mapfile -t notes < <(find build -name '*.gcno' ! -path '*mutant*' -print | LC_ALL=C sort)",
                      text)
        # One gcov run per notes file: several objects in one run append duplicate line
        # records for a shared source into the same report.
        self.assertIn('for gcno in "${notes[@]}"; do', text)
        self.assertIn('gcov -p -b -r "$gcno"', text)
        self.assertIn('gcov_dir="$RUNNER_TEMP/c-coverage-gcov"', text)
        # The tests' own sources and generated C stay out of the number, and an empty set
        # of notes or reports fails the step instead of uploading nothing.
        self.assertIn("0:Source:(tests/|build/|src/player/player_ui_test\\.c$|.*selftest\\.(c|cpp|inc)$)",
                      text)
        self.assertIn('test "${#notes[@]}" -gt 0', text)
        self.assertIn('test "${#reports[@]}" -gt 0', text)
        collect = _ci_step_index(self.blocks[self.C_JOB], self.C_COLLECT_STEP)
        for name in (*self._measure_steps(), *self.C_COPIED_STEPS):
            with self.subTest(step=name):
                self.assertLess(_ci_step_index(self.blocks[self.C_JOB], name), collect)

    def test_both_uploads_use_the_pinned_action_oidc_and_the_declared_flags(self) -> None:
        block = self.blocks[self.UPLOAD_JOB]
        for job, (name, flag, directory) in self.UPLOADS.items():
            with self.subTest(job=job):
                step = _ci_step(block, name)
                self.assertIsNotNone(step, f"{self.UPLOAD_JOB} no longer uploads {job}'s coverage")
                text = "\n".join(step or [])
                self.assertRegex(
                    text,
                    r"uses: codecov/codecov-action@[0-9a-f]{40} # v\d+\.\d+\.\d+",
                )
                self.assertIn("use_oidc: true", text)
                # The reports were generated in the measuring job; the action only uploads them,
                # and runs no coverage tool over the checkout. The C reports' gcov plugin would
                # also run gcov where the objects' repository-relative sources cannot be opened.
                self.assertIn(f"directory: {directory}", text)
                self.assertIn("root_dir: ${{ github.workspace }}/commit-files", text)
                self.assertIn("plugins: noop", text)
                self.assertNotIn("plugins: gcov", text)
                self.assertIn(f"flags: {flag}", text)
                # Fail closed: the wrapper must stop on a failed CLI download or check rather than
                # run what it has (test_only_the_upload_job_that_runs_no_candidate_code_...).
                self.assertIn("fail_ci_if_error: true", text)
                # Each upload reads the artifact its measuring job kept.
                keep_name, artifact, fetch_name = self.ARTIFACTS[job]
                keep = "\n".join(_ci_step(self.blocks[job], keep_name) or [])
                self.assertRegex(keep, r"uses: actions/upload-artifact@[0-9a-f]{40} # v\d+\.\d+\.\d+")
                self.assertIn(f"name: {artifact}", keep)
                fetch = "\n".join(_ci_step(block, fetch_name) or [])
                self.assertRegex(fetch, r"uses: actions/download-artifact@[0-9a-f]{40} # v\d+\.\d+\.\d+")
                self.assertIn(artifact, fetch)
                self.assertIn(f"path: {directory}", fetch)
                self.assertLess(_ci_step_index(block, fetch_name), _ci_step_index(block, name))
                self.assertNotIn("codecov", _uncommented("\n".join(self.blocks[job])))
        self.assertIn(f"    needs: [classify, {', '.join(self.UPLOADS)}]", block)
        # Each upload stands on its own: a failed Python upload must not skip the C steps.
        for name in ("Fetch the C coverage reports", "Upload C coverage to Codecov"):
            with self.subTest(step=name):
                self.assertIn("        if: ${{ !cancelled() && needs.c_coverage.result == 'success' }}",
                              _ci_step(block, name) or [])
        # Informational means informational: no step may be allowed to fail quietly, and no
        # required aggregate reads the upload.
        self.assertNotIn("continue-on-error", self.ci)
        self.assertNotIn(self.UPLOAD_JOB, "\n".join(self.blocks["ci_required"]))
        self.assertNotIn(self.UPLOAD_JOB, (ROOT / "tools" / "ci_required.py").read_text(encoding="utf-8"))

    def test_only_the_upload_job_that_runs_no_candidate_code_holds_id_token_write(self) -> None:
        # Failing-before (audit 2026-11-17 F-6a075a43): python_tools, which runs every candidate
        # tools/test_*.py, and c_coverage, which builds and runs the candidate's self-tests, held
        # id-token: write for their own Codecov upload, so candidate code could mint the job's
        # OIDC token.
        expected = "    permissions:\n      contents: read\n      id-token: write\n"
        for job, block in self.blocks.items():
            with self.subTest(job=job):
                text = _uncommented("\n".join(block)) + "\n"
                if job == self.UPLOAD_JOB:
                    self.assertIn(expected, text)
                else:
                    self.assertNotIn("id-token", text)
                runs_tests = "unittest" in text or "make " in text or "tools/test_" in text
                if "id-token" in text:
                    self.assertFalse(runs_tests, f"{job} runs candidate code and holds id-token: write")
        # The upload job runs no candidate code: no run step and no local action, only the
        # pinned checkout, artifact download and Codecov actions, on a hosted runner.
        block = self.blocks[self.UPLOAD_JOB]
        self.assertFalse([line for line in block if re.match(r"^ {8}run:", line)], "coverage_upload has a run step")
        self.assertNotIn("shell:", "\n".join(block))
        uses = [line.strip() for line in block if line.strip().startswith("uses: ")]
        self.assertEqual(
            sorted({re.sub(r"@.*", "", line[len("uses: "):]) for line in uses}),
            ["actions/checkout", "actions/download-artifact", "codecov/codecov-action"],
        )
        self.assertIn("    runs-on: ubuntu-26.04", block)
        self.assertNotIn("defaults:", "\n".join(block))
        self.assertNotIn("working-directory:", "\n".join(block))
        # No candidate byte on the execution path (review of #2891). The pinned wrapper
        # (codecov-action dist/codecov.sh) downloads its CLI to ./codecov in the step's working
        # directory and runs that path, and under fail_ci_if_error: false it runs it even after a
        # failed download or SHA-256 check, so a checkout in the workspace root that carries its
        # own `codecov` entry ran with the token. The checkout now goes only into a subdirectory,
        # every Codecov step downloads its CLI into a fresh temporary directory (cleanup: true)
        # and fails closed, and no step names a binary to run instead of the verified download.
        steps = [_ci_step(block, line.strip()[len("- name: "):]) or []
                 for line in block if line.strip().startswith("- name: ")]
        checkouts = [step for step in steps if any("uses: actions/checkout@" in line for line in step)]
        self.assertEqual(len(checkouts), 1, "coverage_upload checks out the candidate once, into a subdirectory")
        self.assertIn("          path: commit-files", checkouts[0])
        self.assertIn("          persist-credentials: false", checkouts[0])
        codecov_steps = [step for step in steps if any("uses: codecov/codecov-action@" in line for line in step)]
        self.assertEqual(len(codecov_steps), len(self.UPLOADS))
        for step in codecov_steps:
            with self.subTest(step=step[0].strip()):
                inputs = {line.strip().split(":", 1)[0] for line in step if re.match(r"^ {10}[a-z_]+:", line)}
                self.assertIn("          cleanup: true", step)
                self.assertIn("          fail_ci_if_error: true", step)
                # The CLI opens each report's source files for line fixes relative to its working
                # directory, the workspace root, which holds no source (run 44930787068 stopped on
                # FileNotFoundError: 'tools/gate_stub.c'). Reading them from commit-files/ by moving
                # the working directory there would put the candidate tree back on the path.
                self.assertIn("          disable_file_fixes: true", step)
                self.assertIn("          plugins: noop", step)
                self.assertIn("          root_dir: ${{ github.workspace }}/commit-files", step)
                self.assertTrue(any(line.startswith("          directory: ${{ runner.temp }}/") for line in step))
                # Inputs that would run something other than the verified download, or skip its check.
                self.assertFalse(inputs & {"binary", "use_pypi", "skip_validation", "version", "gcov_executable",
                                           "run_command", "working-directory"}, inputs)
        # The downloads land outside the workspace, so the root holds only commit-files/.
        for step in steps:
            if any("uses: actions/download-artifact@" in line for line in step):
                with self.subTest(step=step[0].strip()):
                    self.assertTrue(any(line.startswith("          path: ${{ runner.temp }}/") for line in step))
        # The workflow itself stays read-only and still names no write permission.
        self.assertIn("permissions:\n  contents: read\n", self.ci)
        self.assertNotIn("contents: write", self.ci)

    def test_every_action_use_in_ci_is_pinned_by_commit_sha_with_its_release(self) -> None:
        uses = [line.strip() for line in self.ci.splitlines() if line.strip().startswith("uses: ")]
        self.assertTrue(uses, "ci.yml declares no actions")
        for line in uses:
            with self.subTest(use=line):
                self.assertRegex(line, r"^uses: [\w.-]+/[\w.-]+(?:/[\w.-]+)?@[0-9a-f]{40} # v\d+(?:\.\d+)*$")
        self.assertEqual(
            sum("codecov/codecov-action@" in line for line in uses), 2,
            "exactly the two coverage uploads use the Codecov action",
        )

    def test_coverage_configuration_omits_tests_and_stays_informational(self) -> None:
        import tomllib

        project = tomllib.loads((ROOT / "pyproject.toml").read_text(encoding="utf-8"))
        self.assertEqual(project["tool"]["coverage"]["run"]["omit"], ["tools/test_*.py"])

        codecov = (ROOT / ".github" / "codecov.yml").read_text(encoding="utf-8")
        # Project and patch status may inform but never block a merge.
        self.assertRegex(
            codecov,
            r"(?m)^coverage:\n  status:\n    project:\n      default:\n        informational: true\n"
            r"    patch:\n      default:\n        informational: true\n",
        )
        self.assertNotIn("informational: false", codecov)
        for flag in ("python", "c"):
            with self.subTest(flag=flag):
                self.assertRegex(
                    codecov, rf"(?m)^    - name: {flag}\n      carryforward: true$"
                )

    def test_docs_describe_what_is_measured_and_that_it_is_informational(self) -> None:
        docs = (ROOT / "docs" / "CI.md").read_text(encoding="utf-8")
        coverage = _markdown_section(docs, "## Coverage")
        blocks = _markdown_blocks(coverage)
        for terms in (
            ("python_tools", "coverage-python.xml", "unittest"),
            (".github/codecov.yml", "informational"),
            ("c_coverage", "native-core-tests", "gcov"),
        ):
            with self.subTest(terms=terms):
                self.assertTrue(
                    any(all(term.lower() in block.lower() for term in terms) for block in blocks),
                    f"docs/CI.md coverage guidance must state the required terms together: {terms}",
                )


def _workflow_text(name: str) -> str:
    return (ROOT / ".github" / "workflows" / name).read_text(encoding="utf-8")


def _markdown_blocks(text: str) -> list[str]:
    return [
        " ".join(line.strip() for line in block.splitlines() if line.strip())
        for block in re.split(r"\n\s*\n", text)
        if block.strip()
    ]


def _markdown_section(text: str, heading: str) -> str:
    lines = text.splitlines()
    start = next((index for index, line in enumerate(lines) if line.strip() == heading), None)
    if start is None:
        raise AssertionError(f"Markdown section is missing: {heading}")
    end = next(
        (index for index in range(start + 1, len(lines)) if re.match(r"^## ", lines[index])),
        len(lines),
    )
    return "\n".join(lines[start:end])


def _on_block(text: str) -> list[str]:
    """The top-level ``on:`` mapping: its lines, with comments and blank lines removed."""
    lines = text.splitlines()
    start = lines.index("on:")
    body: list[str] = []
    for line in lines[start + 1:]:
        if line and not line.startswith((" ", "#")):
            break
        stripped = line.strip()
        if stripped and not stripped.startswith("#"):
            body.append(line.rstrip())
    return body


#: The ``runs-on`` forms that may reach the self-hosted pool: the classifier's
#: ``linux_runner`` (hosted fallback ubuntu-24.04) and ``linux_runner_2604`` (ubuntu-26.04)
#: outputs (tools/ci_paths.py, docs/CI.md "Self-hosted Linux runners").
SELF_HOSTED_RUNS_ON = """${{ fromJSON(needs.classify.outputs.linux_runner || '"ubuntu-24.04"') }}"""
SELF_HOSTED_RUNS_ON_2604 = """${{ fromJSON(needs.classify.outputs.linux_runner_2604 || '"ubuntu-26.04"') }}"""
#: The jobs that read each. classify, which decides, cannot: its own ``runs-on`` restates
#: the rule for a batch pull request (FirstJobPoolRoutingTests).
SELF_HOSTED_JOBS = frozenset({"native_tools"})
SELF_HOSTED_JOBS_2604 = frozenset({"hygiene", "public_export", "guest_fixtures", "python_tools", "ci_required"})
#: Trusted CodeQL's analyses read the runner its prepare job chose (tools/ci_paths.py
#: codeql_runner).
CODEQL_RUNS_ON = """${{ fromJSON(needs.prepare.outputs.analyze_runner || '"ubuntu-26.04"') }}"""
#: Each workflow that may name a classifier-chosen runner: the expressions it may use.
POOL_ROUTED = {
    "ci.yml": (SELF_HOSTED_RUNS_ON, SELF_HOSTED_RUNS_ON_2604),
    "codeql.yml": (CODEQL_RUNS_ON,),
}
#: A GitHub-hosted label; ``-arm`` names a hosted arm64 image (linux_arm64, #3444).
_HOSTED_RUNS_ON = re.compile(r"^(ubuntu|windows|macos)-[0-9][0-9.]*(-arm)?$")


def _uncommented(text: str) -> str:
    return "\n".join(line for line in text.splitlines() if not line.lstrip().startswith("#"))


def _named_step(job: str, name: str) -> str:
    """Return the raw lines of the named step, retaining literal scalar payload."""
    lines = job.splitlines()
    header = re.compile(r"^( +)- name:\s*" + re.escape(name) + r"\s*(?:#.*)?$")
    matches = [(i, match) for i, line in enumerate(lines) if (match := header.fullmatch(line))]
    if len(matches) != 1:
        raise AssertionError(f"expected one workflow step named {name!r}")
    (first, match), = matches
    indent = len(match[1])
    last = next((i for i in range(first + 1, len(lines))
                 if lines[i].startswith(" " * indent + "- ")), len(lines))
    return "\n".join(lines[first:last]) + "\n"


def _step_fields(step: str) -> dict[str, str]:
    """Read the step's own keys, excluding nested mappings and script text."""
    lines = step.splitlines()
    indent = len(lines[0]) - len(lines[0].lstrip()) + 2
    key = re.compile(rf"^ {{{indent}}}([^ :]+)\s*:\s*(.*)$")
    return {match[1]: match[2].split(" #", 1)[0].strip()
            for line in lines[1:] if (match := key.fullmatch(line))}


def _step_script(step: str) -> str:
    """Read the literal, clip-terminated YAML run block used by these workflows."""
    if _step_fields(step).get("run") != "|":
        raise AssertionError("expected a literal workflow run block")
    lines = step.splitlines()
    indent = len(lines[0]) - len(lines[0].lstrip()) + 2
    run = re.compile(rf"^ {{{indent}}}run\s*:\s*\|\s*(?:#.*)?$")
    first = next(i for i, line in enumerate(lines) if run.fullmatch(line)) + 1
    body_start = next(i for i in range(first, len(lines)) if lines[i].strip())
    body_indent = len(lines[body_start]) - len(lines[body_start].lstrip())
    if body_indent <= indent:
        raise AssertionError("workflow run block has no indented body")
    last = next((i for i in range(body_start, len(lines))
                 if lines[i].strip() and not lines[i].startswith(" " * body_indent)), len(lines))
    return "\n".join(line[body_indent:] for line in lines[first:last]).rstrip("\n") + "\n"


def _workflow_job_blocks(name: str) -> dict[str, list[str]]:
    """Map each top-level job of one workflow to its lines, header included."""
    lines = _workflow_text(name).splitlines()
    start = lines.index("jobs:")
    starts = [i for i in range(start + 1, len(lines)) if re.match(r"^ {2}[A-Za-z0-9_-]+:\s*$", lines[i])]
    blocks = {}
    for position, first in enumerate(starts):
        end = starts[position + 1] if position + 1 < len(starts) else len(lines)
        blocks[lines[first].strip().rstrip(":")] = lines[first:end]
    return blocks


def _job_if(block: list[str]) -> str:
    """A job's ``if:`` expression, folded ``>-`` continuation lines joined, ``${{ }}`` removed."""
    for index, line in enumerate(block):
        match = re.match(r"^ {4}if:\s*(.*)$", line)
        if not match:
            continue
        parts = [match.group(1)]
        if parts[0] == ">-":
            parts = []
            for continuation in block[index + 1:]:
                if continuation.strip() and not continuation.startswith(" " * 5):
                    break
                parts.append(continuation.strip())
        expression = " ".join(part for part in parts if part)
        return _matched(re.fullmatch(r"\$\{\{(.*)\}\}", expression, re.S)).group(1).strip()
    raise AssertionError("job has no if:")


def _job_runs_on(block: list[str]) -> str:
    """A job's ``runs-on:`` value, folded ``>-`` continuation lines joined."""
    for index, line in enumerate(block):
        if not line.startswith("    runs-on:"):
            continue
        value = line[len("    runs-on:"):].strip()
        if value != ">-":
            return value
        return " ".join(part.strip() for part in itertools.takewhile(
            lambda continuation: continuation.startswith(" " * 5), block[index + 1:]))
    raise AssertionError("job has no runs-on:")


_EXPRESSION_TOKEN = re.compile(r"\s*(\|\||&&|==|!=|>|!|\(|\)|,|'(?:[^']|'')*'|\d+(?:\.\d+)?|[A-Za-z_][A-Za-z0-9_.-]*)")


_ACTIONS_LITERALS: dict[str, object] = {"true": True, "false": False, "null": None}


def _actions_eval(expression: str, context: Mapping[str, object]) -> bool:
    """Whether a job guard holds: ``_actions_value``, read as Actions reads an ``if:``."""
    return _actions_value(expression, context) not in (None, False, 0, "")


def _actions_value(expression: str, context: Mapping[str, object]) -> object:
    """Evaluate the GitHub Actions expression subset the job guards and run names use.

    Supported: ``||``, ``&&``, ``!``, ``==``, ``!=``, ``>``, parentheses, single-quoted strings, number literals,
    the ``true``, ``false`` and ``null`` literals, context paths (a missing or null step reads as null), ``startsWith``,
    ``endsWith``, ``contains`` (of a string), ``format``, ``fromJSON``, ``toJSON`` and ``always``.
    As in Actions, ``!`` binds tighter than ``==`` and ``!=``, two strings compare without
    case, operands of different types compare as numbers (null and '' are 0, a non-numeric
    string is NaN), ``>`` orders two strings by their upper-cased characters (the runner's
    ``EvaluationResult.AbstractGreaterThan``, OrdinalIgnoreCase), and ``startsWith``,
    ``endsWith`` and ``contains`` ignore case and read null as the empty string.
    """
    tokens: list[str] = []
    position = 0
    while expression[position:].strip():
        match = _EXPRESSION_TOKEN.match(expression, position)
        if not match:
            raise AssertionError(f"unsupported expression text at {expression[position:]!r}")
        tokens.append(match.group(1))
        position = match.end()
    index = 0

    def peek() -> str | None:
        return tokens[index] if index < len(tokens) else None

    def take(expected: str | None = None) -> str:
        nonlocal index
        token = tokens[index]
        if expected is not None and token != expected:
            raise AssertionError(f"expected {expected!r}, found {token!r}")
        index += 1
        return token

    def truthy(value: object) -> bool:
        return value not in (None, False, 0, "")

    def lookup(path: str) -> object:
        value: object = context
        for part in path.split("."):
            value = value.get(part) if isinstance(value, dict) else None
        return value

    def number(value: object) -> float:
        if value is None:
            return 0.0
        if isinstance(value, bool):
            return float(value)
        if isinstance(value, (int, float)):
            return float(value)
        text = str(value).strip()
        if not text:
            return 0.0
        try:
            return float(text)
        except ValueError:
            return float("nan")

    def equal(left: object, right: object) -> bool:
        if isinstance(left, str) and isinstance(right, str):
            return left.casefold() == right.casefold()
        if type(left) is type(right):
            return left == right
        return number(left) == number(right)

    def greater(left: object, right: object) -> bool:
        if isinstance(left, str) and isinstance(right, str):
            return left.upper() > right.upper()
        return number(left) > number(right)

    def primary() -> object:
        token = take()
        if token == "(":
            value = disjunction()
            take(")")
            return value
        if token.startswith("'"):
            return token[1:-1].replace("''", "'")
        if token[0].isdigit():
            return float(token)
        if peek() == "(":
            take("(")
            arguments: list[object] = []
            while peek() != ")":
                arguments.append(disjunction())
                if peek() == ",":
                    take(",")
            take(")")
            if token == "always" and not arguments:
                return True
            if token == "cancelled" and not arguments:
                return truthy(context.get("cancelled"))
            if token in ("startsWith", "endsWith", "contains") and len(arguments) == 2:
                text, part = (str(value or "").casefold() for value in arguments)
                if token == "startsWith":
                    return text.startswith(part)
                return text.endswith(part) if token == "endsWith" else part in text
            if token == "toJSON" and len(arguments) == 1:
                return json.dumps(arguments[0])
            if token == "format" and arguments:
                values = ["" if value is None else str(value) for value in arguments[1:]]
                return re.sub(r"\{(\d+)\}", lambda match: values[int(match.group(1))], str(arguments[0]))
            if token == "fromJSON" and len(arguments) == 1:
                decoded: object = json.loads(str(arguments[0]))
                return decoded
            raise AssertionError(f"unsupported function {token}")
        # Actions reads these three words as literals, never as context names.
        if token in _ACTIONS_LITERALS:
            return _ACTIONS_LITERALS[token]
        return lookup(token)

    def negation() -> object:
        if peek() == "!":
            take("!")
            return not truthy(negation())
        return primary()

    def comparison() -> object:
        left = negation()
        if peek() in ("==", "!="):
            operator = take()
            right = negation()
            return equal(left, right) == (operator == "==")
        if peek() == ">":
            take(">")
            return greater(left, negation())
        return left

    def conjunction() -> object:
        value = comparison()
        while peek() == "&&":
            take("&&")
            right = comparison()
            value = right if truthy(value) else value
        return value

    def disjunction() -> object:
        value = conjunction()
        while peek() == "||":
            take("||")
            right = conjunction()
            value = value if truthy(value) else right
        return value

    result = disjunction()
    if index != len(tokens):
        raise AssertionError(f"unparsed expression tokens: {tokens[index:]}")
    return result


def _run_name(text: str) -> str:
    """A workflow's ``run-name`` expression: one double-quoted line, ``${{ }}`` removed."""
    lines = [line for line in text.splitlines() if line.startswith("run-name:")]
    if len(lines) != 1:
        raise AssertionError("the workflow does not set exactly one run-name")
    return _matched(re.fullmatch(r'run-name: "\$\{\{(.*)\}\}"', lines[0])).group(1).strip()


def _run_bodies(block: list[str]) -> list[str]:
    """The script lines of every ``run: |`` step in a job block."""
    bodies: list[str] = []
    indent: int | None = None
    for line in block:
        if indent is not None and (not line.strip() or len(line) - len(line.lstrip()) > indent):
            bodies.append(line)
            continue
        indent = len(line) - len(line.lstrip()) if line.strip() == "run: |" else None
    return bodies


#: This repository, as ``github.repository`` names it.
THIS_REPOSITORY = "Jstar269/nakagawa-recomp"


class ActionsExpressionEvaluatorTests(unittest.TestCase):
    """The guard tests below are only as good as the evaluator's Actions semantics."""

    def test_not_binds_tighter_than_equality(self) -> None:
        context = {"github": {"value": "y"}}
        # Actions reads (!'y') == 'x', that is false == 'x', which is false.
        self.assertFalse(_actions_eval("!github.value == 'x'", context))
        self.assertTrue(_actions_eval("!(github.value == 'x')", context))

    def test_null_equals_the_empty_string_as_in_actions(self) -> None:
        context = {"github": {"empty": ""}}
        self.assertTrue(_actions_eval("github.missing == ''", context))
        self.assertTrue(_actions_eval("github.missing == github.empty", context))
        self.assertFalse(_actions_eval("github.missing == 'batch/'", context))
        self.assertFalse(_actions_eval("github.missing != ''", context))

    def test_a_number_literal_compares_as_a_number(self) -> None:
        self.assertTrue(_actions_eval("run.attempt == 1", {"run": {"attempt": 1}}))
        self.assertFalse(_actions_eval("run.attempt == 1", {"run": {"attempt": 2}}))
        self.assertTrue(_actions_eval("run.attempt == 1", {"run": {"attempt": "1"}}))
        self.assertFalse(_actions_eval("missing == 1", {}))

    def test_boolean_and_null_literals_are_literals_not_context_names(self) -> None:
        # A context name read in their place is null, which would invert a draft guard.
        draft = {"github": {"event": {"pull_request": {"draft": True}}}}
        ready = {"github": {"event": {"pull_request": {"draft": False}}}}
        self.assertTrue(_actions_eval("github.event.pull_request.draft == true", draft))
        self.assertFalse(_actions_eval("github.event.pull_request.draft == true", ready))
        self.assertTrue(_actions_eval("github.event.pull_request.draft == false", ready))
        self.assertFalse(_actions_eval("github.event.pull_request.draft == false", draft))
        self.assertTrue(_actions_eval("github.missing == null", {}))
        self.assertIs(_actions_value("true", {"true": "a context named true"}), True)

    def test_strings_compare_without_case(self) -> None:
        self.assertTrue(_actions_eval("'2026-12-22T01:45:00Z' > '2026-12-22T01:44:59Z'", {}))
        self.assertFalse(_actions_eval("'2026-12-22T01:45:00Z' > '2026-12-22T01:45:00Z'", {}))
        self.assertTrue(_actions_eval("'b' > 'A'", {}))
        # A string against null compares as numbers, and NaN is never greater.
        self.assertFalse(_actions_eval("'2026-12-22T01:45:00Z' > missing", {}))
        self.assertFalse(_actions_eval("missing > '2026-12-22T01:45:00Z'", {}))
        self.assertTrue(_actions_eval("endsWith('01:45:00Z', 'z') && contains('22T01', 't')", {}))
        self.assertFalse(_actions_eval("endsWith(missing, 'Z') || contains(missing, 'T')", {}))
        # null == false holds; only their JSON tells a missing flag from an explicit false.
        self.assertTrue(_actions_eval("missing == false", {}))
        self.assertFalse(_actions_eval("toJSON(missing) == 'false'", {}))
        self.assertTrue(_actions_eval("toJSON(flag) == 'false'", {"flag": False}))
        self.assertEqual(_actions_value("fromJSON('[\"a\",\"b\"]')", {}), ["a", "b"])
        self.assertTrue(_actions_eval("github.repository == 'jstar269/NAKAGAWA-recomp'",
                                      {"github": {"repository": THIS_REPOSITORY}}))


class BatchOnlyCodeqlGuardTests(unittest.TestCase):
    """Trusted CodeQL analyses a pull request wake only for this repository's batch/ heads.

    Every other trigger (merge group, push to main, schedule, dispatch) still analyses. A
    skipped prepare skips analyze and upload, so an unscanned head gets no "CodeQL" check
    and no SARIF, never an empty-results pass (docs/CI.md, "Trusted CodeQL on pull requests").
    """

    PREPARE_IF = [
        "    if: >-",
        "      ${{ github.event_name != 'workflow_run' ||",
        "          github.event.workflow_run.event == 'merge_group' ||",
        "          (github.event.workflow_run.event == 'pull_request' &&",
        "           github.event.workflow_run.head_repository.full_name == github.repository &&",
        "           startsWith(github.event.workflow_run.head_branch, 'batch/')) }}",
    ]

    def setUp(self) -> None:
        self.blocks = _workflow_job_blocks("codeql.yml")
        self.prepare = _job_if(self.blocks["prepare"])

    @staticmethod
    def _wake(event: str, branch: str | None, head_repository: object) -> dict[str, object]:
        return {"github": {
            "event_name": "workflow_run",
            "repository": THIS_REPOSITORY,
            "event": {"workflow_run": {"event": event, "head_branch": branch,
                                       "head_repository": head_repository}},
        }}

    def test_a_dispatched_run_is_titled_with_its_pull_request(self) -> None:
        text = _workflow_text("codeql.yml")
        header = text[:text.index("\non:\n")]
        self.assertEqual(header.splitlines()[0], "name: Trusted CodeQL")
        self.assertEqual(
            [line for line in header.splitlines() if line.startswith("run-name:")],
            ["run-name: \"${{ github.event_name == 'workflow_dispatch' && "
             "format('Trusted CodeQL (PR #{0})', inputs.pull_request_number) || 'Trusted CodeQL' }}\""],
        )
        # The input the title names is the dispatch input prepare resolves.
        self.assertIn("      pull_request_number:\n", text)

    def test_prepare_guard_text_is_pinned(self) -> None:
        self.assertEqual("\n".join(self.blocks["prepare"]).count("\n".join(self.PREPARE_IF)), 1)

    def test_a_batch_head_of_this_repository_is_analysed(self) -> None:
        for branch in ("batch/desk-20261105T000000Z", "batch/x"):
            with self.subTest(branch=branch):
                context = self._wake("pull_request", branch, {"full_name": THIS_REPOSITORY})
                self.assertTrue(_actions_eval(self.prepare, context))

    def test_other_pull_request_heads_leave_prepare_skipped(self) -> None:
        cases = {
            "fork batch branch": ("batch/desk-20261105T000000Z", {"full_name": "someone/nakagawa-recomp"}),
            "same-repository non-batch branch": ("fix/codeql-20261105", {"full_name": THIS_REPOSITORY}),
            "batch/ not at the start": ("fix/batch/x", {"full_name": THIS_REPOSITORY}),
            "null head repository": ("batch/desk-20261105T000000Z", None),
            "head repository without a name": ("batch/desk-20261105T000000Z", {}),
            "null head branch": (None, {"full_name": THIS_REPOSITORY}),
        }
        for name, (branch, head_repository) in cases.items():
            with self.subTest(case=name):
                context = self._wake("pull_request", branch, head_repository)
                self.assertFalse(_actions_eval(self.prepare, context))

    def test_a_wake_of_any_other_event_leaves_prepare_skipped(self) -> None:
        context = self._wake("push", "batch/x", {"full_name": THIS_REPOSITORY})
        self.assertFalse(_actions_eval(self.prepare, context))

    def test_merge_groups_pushes_schedules_and_dispatches_still_analyse(self) -> None:
        merge_group = self._wake("merge_group", "gh-readonly-queue/main/pr-1-abc", {"full_name": THIS_REPOSITORY})
        self.assertTrue(_actions_eval(self.prepare, merge_group))
        for event_name in ("push", "schedule", "workflow_dispatch"):
            with self.subTest(event=event_name):
                context: dict[str, object] = {"github": {"event_name": event_name, "repository": THIS_REPOSITORY, "event": {}}}
                self.assertTrue(_actions_eval(self.prepare, context))

    def test_a_skipped_prepare_skips_analysis_and_upload(self) -> None:
        self.assertIn("    needs: prepare", self.blocks["analyze"])
        self.assertIn("    needs: [prepare, analyze]", self.blocks["upload"])
        context = self._wake("pull_request", "fix/x", {"full_name": THIS_REPOSITORY})
        context["needs"] = {"prepare": {"result": "skipped", "outputs": {}},
                            "analyze": {"result": "skipped"}}
        for job in ("analyze", "upload"):
            with self.subTest(job=job):
                self.assertFalse(_actions_eval(_job_if(self.blocks[job]), context))

    def test_a_docs_only_head_still_uploads_and_a_cancelled_run_does_not(self) -> None:
        # prepare decided there is nothing to analyse, so analyze is skipped. The upload job must
        # still run (its explicit !cancelled() replaces the implicit success() that would skip a
        # job needing a skipped job), and must not run once the workflow is cancelled.
        context = self._wake("pull_request", "docs/x", {"full_name": THIS_REPOSITORY})
        context["needs"] = {"prepare": {"result": "success", "outputs": {"scan": "false"}},
                            "analyze": {"result": "skipped"}}
        upload_if = _job_if(self.blocks["upload"])
        self.assertTrue(upload_if.lstrip().startswith("!cancelled() &&"), upload_if)
        self.assertTrue(_actions_eval(upload_if, context))
        context["cancelled"] = True
        self.assertFalse(_actions_eval(upload_if, context))


class BatchOnlyCodeqlWakeTests(unittest.TestCase):
    """The wake job runs only where codeql.yml would analyse; codeql.yml stays the authority."""

    def setUp(self) -> None:
        self.guard = _job_if(_workflow_job_blocks("codeql-wake.yml")["wake"])

    @staticmethod
    def _pull_request(branch: str, head_repository: object) -> dict[str, object]:
        return {"github": {
            "event_name": "pull_request",
            "repository": THIS_REPOSITORY,
            "head_ref": branch,
            "event": {"pull_request": {"head": {"repo": head_repository}}},
        }}

    def test_merge_groups_and_batch_heads_wake(self) -> None:
        merge_group = {"github": {"event_name": "merge_group", "repository": THIS_REPOSITORY, "event": {}}}
        self.assertTrue(_actions_eval(self.guard, merge_group))
        batch = self._pull_request("batch/desk-20261105T000000Z", {"full_name": THIS_REPOSITORY})
        self.assertTrue(_actions_eval(self.guard, batch))

    def test_other_pull_request_heads_do_not_wake(self) -> None:
        cases = {
            "fork batch branch": ("batch/desk-20261105T000000Z", {"full_name": "someone/nakagawa-recomp"}),
            "same-repository non-batch branch": ("ci/codeql-batch-only-20261105", {"full_name": THIS_REPOSITORY}),
            "null head repository": ("batch/desk-20261105T000000Z", None),
        }
        for name, (branch, head_repository) in cases.items():
            with self.subTest(case=name):
                self.assertFalse(_actions_eval(self.guard, self._pull_request(branch, head_repository)))


class TrustedVerdictTriggerTests(unittest.TestCase):
    """The verdict re-judges on a new head and on every label event, but not on ready_for_review.

    A Draft/Ready transition starts a CI run (ci.yml lists ready_for_review and
    converted_to_draft), and that run's completion re-judges the head, reading the draft
    state then (DRAFT_LIGHT_CI). A pull_request_target run on the transition could only
    judge the previous CI run. Every label event still re-judges, whatever the label: a
    newer run in the head's concurrency group replaces a pending one, so a run that skipped
    the verdict could leave a stale one standing.
    """

    NEEDS = {"approval": {"result": "skipped"}, "approval_record": {"result": "skipped"}}

    def setUp(self) -> None:
        self.text = _workflow_text("ci-trust-verdict.yml")
        self.guard = _job_if(_workflow_job_blocks("ci-trust-verdict.yml")["verdict"])

    def _target(self, action: str, label: str | None = None) -> dict[str, object]:
        event: dict[str, object] = {
            "action": action,
            "pull_request": {"base": {"ref": "main"}},
            "repository": {"default_branch": "main"},
        }
        if label is not None:
            event["label"] = {"name": label}
        return {"github": {"event_name": "pull_request_target", "event": event}, "needs": self.NEEDS}

    def test_a_draft_transition_rejudges_through_ci_and_the_verifier_reads_draft_state(self) -> None:
        self.assertIn(
            "  pull_request_target:\n    types: [opened, synchronize, reopened, labeled, unlabeled]\n",
            self.text,
        )
        self.assertNotIn("ready_for_review", _uncommented(self.text))
        self.assertIn('  workflow_run:\n    workflows: ["CI"]\n    types: [completed]\n', self.text)
        self.assertIn(
            "    types: [opened, synchronize, reopened, ready_for_review, converted_to_draft]",
            _on_block(_workflow_text("ci.yml")),
        )
        verifier = (ROOT / "tools" / "ci_trust_verdict.py").read_text(encoding="utf-8")
        self.assertIn('"draft": pr.get("draft")', verifier)
        self.assertIn('"DRAFT_LIGHT_CI"', verifier)

    def test_new_heads_run_the_verdict(self) -> None:
        for action in ("opened", "synchronize", "reopened"):
            with self.subTest(action=action):
                self.assertTrue(_actions_eval(self.guard, self._target(action)))

    def test_a_labeled_or_unlabeled_event_with_any_label_name_runs_the_verdict(self) -> None:
        self.assertNotIn("github.event.label.name", "\n".join(_workflow_job_blocks("ci-trust-verdict.yml")["verdict"]))
        for action in ("labeled", "unlabeled"):
            for label in ("ci-change-approved", "documentation", "batch"):
                with self.subTest(action=action, label=label):
                    self.assertTrue(_actions_eval(self.guard, self._target(action, label)))

    def test_a_head_for_another_base_branch_is_not_judged(self) -> None:
        context = self._target("synchronize")
        github = _required_dict(context["github"], "the fixture github context must be a string-keyed dictionary")
        event = _required_dict(github["event"], "the fixture event must be a string-keyed dictionary")
        event["pull_request"] = {"base": {"ref": "release"}}
        self.assertFalse(_actions_eval(self.guard, context))

    def test_workflow_run_and_dispatch_still_run_the_verdict(self) -> None:
        workflow_run = {"github": {"event_name": "workflow_run", "event": {"workflow_run": {"event": "pull_request"}}},
                        "needs": self.NEEDS}
        self.assertTrue(_actions_eval(self.guard, workflow_run))
        dispatch = {"github": {"event_name": "workflow_dispatch", "event": {}}, "needs": self.NEEDS}
        self.assertTrue(_actions_eval(self.guard, dispatch))

    def test_only_a_cancelled_first_ci_attempt_is_skipped(self) -> None:
        for conclusion, attempt, runs in (("cancelled", 1, False), ("cancelled", 2, True),
                                          ("success", 1, True), ("failure", 1, True)):
            with self.subTest(conclusion=conclusion, attempt=attempt):
                run = {"event": "pull_request", "conclusion": conclusion, "run_attempt": attempt}
                context = {"github": {"event_name": "workflow_run", "event": {"workflow_run": run}},
                           "needs": self.NEEDS}
                self.assertEqual(_actions_eval(self.guard, context), runs)


class TrustedVerdictApprovalDispatchTests(unittest.TestCase):
    """A dispatch can record a CI-change approval, so approving needs no pull request event.

    GitHub blocks pull_request_target by default in public repositories from 2026-12-02; the label
    events that recorded an approval are that event's. Failing-before: the workflow had no
    approve_head_sha input, no run name and no dispatched record job.
    """

    HEAD = "a" * 40

    def setUp(self) -> None:
        self.text = _workflow_text("ci-trust-verdict.yml")
        self.blocks = _workflow_job_blocks("ci-trust-verdict.yml")
        self.title = _run_name(self.text)

    def _dispatch(self, approve: str = "") -> dict[str, object]:
        return {"github": {"event_name": "workflow_dispatch", "event": {"repository": {"default_branch": "main"}}},
                "inputs": {"pull_request_number": "7", "approve_head_sha": approve}}

    def test_an_approval_dispatch_is_titled_as_the_verifier_looks_it_up(self) -> None:
        self.assertEqual(_actions_value(self.title, self._dispatch(self.HEAD)),
                         ci_trust_verdict.APPROVAL_RUN_TITLE.format(number=7, head=self.HEAD))

    def test_no_other_run_is_titled_like_an_approval(self) -> None:
        target = {"github": {"event_name": "pull_request_target",
                             "event": {"pull_request": {"number": 7, "head": {"sha": self.HEAD}}}}, "inputs": {}}
        completed = {"github": {"event_name": "workflow_run", "event": {"workflow_run": {"head_sha": self.HEAD}}},
                     "inputs": {}}
        titles = [_actions_value(self.title, context) for context in (self._dispatch(), target, completed)]
        self.assertEqual(titles, ["Trusted CI verdict (PR #7)", "Trusted CI verdict (PR #7)",
                                  f"Trusted CI verdict ({self.HEAD})"])
        for title in titles:
            if not isinstance(title, str):
                self.fail("the approval title fixture must evaluate to a string")
            self.assertIsNone(ci_trust_verdict._APPROVAL_RUN_TITLE.fullmatch(title))
        # Numbers and SHAs only: no pull request title, body or branch name.
        self.assertEqual(set(re.findall(r"(?:github|inputs)\.[A-Za-z_.]+", self.title)),
                         {"github.event_name", "inputs.approve_head_sha", "inputs.pull_request_number",
                          "github.event.pull_request.number", "github.event.workflow_run.head_sha"})

    def test_only_a_dispatch_that_names_a_head_runs_the_approval_job(self) -> None:
        guard = _job_if(self.blocks["approval_dispatch"])
        self.assertTrue(_actions_eval(guard, self._dispatch(self.HEAD)))
        self.assertFalse(_actions_eval(guard, self._dispatch()))
        for event_name in ("pull_request_target", "workflow_run"):
            context = self._dispatch(self.HEAD)
            _required_dict(
                context["github"], "the fixture github context must be a string-keyed dictionary"
            )["event_name"] = event_name
            self.assertFalse(_actions_eval(guard, context))

    def test_the_verdict_runs_after_a_dispatched_approval_whatever_its_result(self) -> None:
        guard = _job_if(self.blocks["verdict"])
        for result in ("success", "failure", "skipped"):
            with self.subTest(approval_dispatch=result):
                context = self._dispatch(self.HEAD)
                context["needs"] = {"approval": {"result": "skipped"}, "approval_record": {"result": "skipped"},
                                    "approval_dispatch": {"result": result},
                                    "approval_record_dispatched": {"result": "skipped"}}
                self.assertTrue(_actions_eval(guard, context))

    def test_an_approval_dispatch_has_its_own_concurrency_group(self) -> None:
        group = _matched(re.search(r"(?m)^  group: trusted-ci-verdict-\$\{\{ (.+) \}\}$", self.text)).group(1)
        self.assertEqual(_actions_value(group, self._dispatch(self.HEAD)), f"approval-7-{self.HEAD}")
        self.assertEqual(_actions_value(group, self._dispatch()), "7")

    def test_dispatch_inputs_reach_a_shell_only_through_env(self) -> None:
        for name, block in self.blocks.items():
            with self.subTest(job=name):
                self.assertNotIn("${{", "\n".join(_run_bodies(block)))
        self.assertEqual(set(re.findall(r"inputs\.([a-z_]+)", _uncommented(self.text))),
                         {"pull_request_number", "approve_head_sha"})


class TrustedAttestationRouteTests(unittest.TestCase):
    """The provenance attestation runs without pull_request_target.

    GitHub blocks that event by default in public repositories from 2026-12-02 (brownouts
    2026-11-09 and 2026-11-16). The attestation also starts when a CI run is requested for a
    pull request (workflow_run, always the default branch's definition) and on a dispatch that
    names the pull request and its head. Failing-before: pull_request_target was its only route.
    """

    HEAD = "a" * 40
    PLAIN = "Trusted provenance attestation"
    REPOSITORY = {"default_branch": "main"}
    # The attest job runs in the upstream repository; a fork runs the Fork provenance check (docs/FORKING.md).
    UPSTREAM = {"repository": "Jstar269/Nakagawa-Recomp", "repository_id": "1330183186"}
    FORK = {"repository": "example-user/Nakagawa-Recomp", "repository_id": "42"}

    def setUp(self) -> None:
        self.text = _workflow_text("provenance-attestation.yml")
        self.blocks = _workflow_job_blocks("provenance-attestation.yml")
        self.attest = "\n".join(self.blocks["attest"])
        self.fork = "\n".join(self.blocks["fork_check"])
        self.guard = _job_if(self.blocks["attest"])
        self.fork_guard = _job_if(self.blocks["fork_check"])
        self.title = _run_name(self.text)
        producer = next(item for item in ci_trust_verdict.PRODUCERS if item.context == self.PLAIN)
        self.head_title = producer.run_title.format(head=self.HEAD)

    def _target(self, base: str = "main") -> dict[str, object]:
        pull = {"number": 7, "head": {"sha": self.HEAD}, "base": {"ref": base}}
        return {"github": {"event_name": "pull_request_target", **self.UPSTREAM,
                           "event": {"pull_request": pull, "repository": self.REPOSITORY}}, "inputs": {}}

    def _ci(self, event: str = "pull_request") -> dict[str, object]:
        run = {"event": event, "head_sha": self.HEAD, "head_branch": "ci/x"}
        return {"github": {"event_name": "workflow_run", **self.UPSTREAM,
                           "event": {"workflow_run": run, "repository": self.REPOSITORY}}, "inputs": {}}

    def _dispatch(self, ref: str = "refs/heads/main", **inputs: str) -> dict[str, object]:
        return {"github": {"event_name": "workflow_dispatch", "ref": ref, **self.UPSTREAM,
                           "event": {"repository": self.REPOSITORY}},
                "inputs": {"pull_request_number": "", "head_sha": "", "candidate_sha": "", **inputs}}

    def _in_fork(self, context: dict[str, object]) -> dict[str, object]:
        github = context["github"]
        assert isinstance(github, dict)
        return context | {"github": github | self.FORK}

    def test_a_requested_ci_run_starts_the_attestation(self) -> None:
        on_block = "\n".join(_on_block(self.text))
        self.assertIn('  workflow_run:\n    workflows: ["CI"]\n    types: [requested]\n', on_block)
        self.assertEqual(_workflow_text("ci.yml").splitlines()[0], "name: CI")
        # Every pull request event the old route listed also requests a CI run.
        ci_types = _matched(re.search(r"(?m)^  pull_request:\n    types: \[([^\]]+)\]$",
                                      "\n".join(_on_block(_workflow_text("ci.yml"))))).group(1)
        old_types = _matched(re.search(r"(?m)^  pull_request_target:\n    types: \[([^\]]+)\]$", on_block)).group(1)
        self.assertLessEqual(set(old_types.split(", ")), set(ci_types.split(", ")))
        self.assertEqual([line for line in _on_block(self.text) if re.fullmatch(r"  [a-z_]+:", line)],
                         ["  pull_request_target:", "  workflow_run:", "  workflow_dispatch:"])

    def test_the_attest_guard_is_pinned(self) -> None:
        routes = [
            "    if: >-",
            "      ${{ ((github.event_name == 'pull_request_target' &&",
            "            github.event.pull_request.base.ref == github.event.repository.default_branch) ||",
            "           (github.event_name == 'workflow_run' && github.event.workflow_run.event == 'pull_request') ||",
            "           (github.event_name == 'workflow_dispatch' && inputs.pull_request_number != '')) &&",
        ]
        self.assertEqual(self.attest.count("\n".join(routes + [
            "          (github.repository_id == '' || github.repository_id == '1330183186' || "
            "github.repository == 'Jstar269/Nakagawa-Recomp') }}",
        ])), 1)
        # The fork's job is guarded by the same three routes, and by the complement of the repository clause.
        self.assertEqual(self.fork.count("\n".join(routes + [
            "          (github.repository_id != '' && github.repository_id != '1330183186' && "
            "github.repository != 'Jstar269/Nakagawa-Recomp') }}",
        ])), 1)

    def test_in_a_fork_the_fork_check_runs_on_the_same_routes_and_the_attestation_on_none(self) -> None:
        judged = (self._target(), self._ci(), self._dispatch(pull_request_number="7", head_sha=self.HEAD))
        skipped = (self._target("release"), self._ci("push"), self._ci("merge_group"),
                   self._dispatch(candidate_sha="c" * 40))
        for context in judged:
            with self.subTest(event=_actions_value("github.event_name", context)):
                self.assertTrue(_actions_eval(self.guard, context))
                self.assertFalse(_actions_eval(self.fork_guard, context))
                self.assertFalse(_actions_eval(self.guard, self._in_fork(context)))
                self.assertTrue(_actions_eval(self.fork_guard, self._in_fork(context)))
                # One title for both jobs: the verdict finds a fork's run by the same name.
                self.assertEqual(_actions_value(self.title, self._in_fork(context)), self.head_title)
        for context in skipped:
            for where in (context, self._in_fork(context)):
                self.assertFalse(_actions_eval(self.guard, where))
                self.assertFalse(_actions_eval(self.fork_guard, where))

    def test_only_a_pull_requests_ci_run_is_attested(self) -> None:
        self.assertTrue(_actions_eval(self.guard, self._ci()))
        # CI also runs on pushes to main, the schedule, dispatches and merge groups: no pull request head.
        for event in ("push", "schedule", "workflow_dispatch", "merge_group", "pull_request_target"):
            with self.subTest(event=event):
                self.assertFalse(_actions_eval(self.guard, self._ci(event)))

    def test_the_event_route_still_attests_only_the_default_base(self) -> None:
        self.assertTrue(_actions_eval(self.guard, self._target()))
        self.assertFalse(_actions_eval(self.guard, self._target("release")))

    def test_a_dispatch_attests_a_pull_request_or_builds_a_candidate_never_both_by_accident(self) -> None:
        attest = self._dispatch(pull_request_number="7", head_sha=self.HEAD)
        candidate = self._dispatch(candidate_sha="c" * 40)
        self.assertTrue(_actions_eval(self.guard, attest))
        self.assertFalse(_actions_eval(self.guard, candidate))
        for job in ("showcase_prx", "candidate_binary_l2", "candidate_linux_binary_l2", "candidate_linux_start"):
            with self.subTest(job=job):
                guard = _job_if(self.blocks[job])
                self.assertTrue(_actions_eval(guard, candidate))
                self.assertFalse(_actions_eval(guard, attest))
                self.assertFalse(_actions_eval(guard, self._dispatch("refs/heads/topic", candidate_sha="c" * 40)))
                self.assertFalse(_actions_eval(guard, self._ci()))

    def test_linux_candidate_builds_on_the_glibc_baseline_and_checks_before_it_attests(self) -> None:
        """#4052, #4055, #5866: the Linux bundle is built on Ubuntu 22.04 (glibc 2.35), with an SDL3 that has its
        desktop backends, and every check on the staged bundle runs before the attestation."""
        job = self.blocks["candidate_linux_binary_l2"]
        text = "\n".join(job)
        self.assertIn("    runs-on: ubuntu-22.04", job)
        self.assertIn('      NK_LINUX_GLIBC: "2.35"', job)
        self.assertIn("    needs: [showcase_prx]", job)
        self.assertEqual(text.count("id-token: write"), 1)
        self.assertEqual(text.count("attestations: write"), 1)
        self.assertNotIn("ref:", [line.strip().split(" ")[0] for line in job])
        for binding in ('"$CANDIDATE_SHA" != "$GITHUB_SHA"', '"$checked_out" != "$GITHUB_SHA"',
                        '"$glibc" != "$NK_LINUX_GLIBC"'):
            self.assertEqual(text.count(binding), 1, binding)
        attest = _ci_step_index(job, "Attest the complete staged Linux bundle (SLSA Build L2)")
        order = ["Validate the frozen candidate identity", "Check out the dispatch commit",
                 "Confirm checkout matches the frozen candidate", "Confirm the glibc baseline of this runner",
                 "Install the build tools and the desktop development packages",
                 "Build the pinned SDL3 with the desktop backends",
                 "Build the pinned SDL3_ttf with vendored FreeType and HarfBuzz",
                 "Record the toolchain used for these binaries", "Build the candidate player",
                 "Stage the binary and runtime closure", "Build the showcase demo packages into the bundle",
                 "Check the symbol versions the bundle needs"]
        self.assertEqual(_step_script(_named_step(text, order[-1])).strip(),
                         "python tools/linux_portable.py --check-bin dist/bin")
        indexes = [_ci_step_index(job, name) for name in order]
        self.assertEqual(indexes, sorted(indexes))
        self.assertLess(indexes[-1], attest)
        self.assertLess(attest, _ci_step_index(job, "Upload the attested candidate Linux bundle (workflow artifact only)"))
        for step in job:
            # No step is conditional or allowed to fail: a skipped check would attest an unchecked bundle.
            self.assertFalse(step.strip().startswith(("if:", "continue-on-error:")) and step.startswith("      "), step)
        sdl3 = _step_script(_named_step(text, "Build the pinned SDL3 with the desktop backends"))
        self.assertNotIn("SDL_UNIX_CONSOLE_BUILD", sdl3)
        self.assertIn('-ffile-prefix-map=$RUNNER_TEMP/SDL=SDL', sdl3)
        for option in ("SDL_X11", "SDL_WAYLAND", "SDL_WAYLAND_LIBDECOR", "SDL_PIPEWIRE", "SDL_PULSEAUDIO",
                       "SDL_ALSA", "SDL_LIBUDEV", "SDL_DBUS"):
            self.assertIn(f"-D{option}=ON", sdl3.split())
        self.assertIn('test "$(git -C "$RUNNER_TEMP/SDL" rev-parse HEAD)" = "$SDL3_COMMIT"', sdl3)
        ci = (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
        for pin in ("SDL3_VERSION", "SDL3_COMMIT", "SDL3_TTF_VERSION", "SDL3_TTF_COMMIT"):
            value = re.search(rf"(?m)^      {pin}: \"?([0-9a-f.]+)\"?$", text)
            self.assertIsNotNone(value, pin)
            assert value is not None
            self.assertIn(f"{pin}={value[1]}\n", ci, f"{pin} must be the release ci.yml builds and tests")
        stage = _step_script(_named_step(text, "Stage the binary and runtime closure"))
        verify = "python tools/stage_runtime_dlls.py --target dist/bin --verify-runtime-manifest"
        backends = "python tools/stage_runtime_dlls.py --target dist/bin --verify-desktop-backends"
        self.assertLess(stage.index("python tools/stage_install.py --dest"), stage.index(verify))
        self.assertLess(stage.index(verify), stage.index(backends))
        self.assertIn("SDL3_STAGED_LIBRARY_MISMATCH", stage)
        self.assertIn("SDL3_TTF_STAGED_LIBRARY_MISMATCH", stage)
        # The headers a package build compiles against come from the same SDL3 build as the library.
        self.assertIn("cp -r /usr/local/include/SDL3 dist/bin/include/SDL3", stage)
        self.assertIn("test -s dist/bin/include/SDL3/SDL.h", stage)
        self.assertIn("SDL3_STAGED_HEADER_NOT_A_FILE", stage)

    def test_linux_start_check_has_no_signing_permission_and_refuses_a_system_sdl3(self) -> None:
        job = self.blocks["candidate_linux_start"]
        text = "\n".join(job)
        self.assertIn("    needs: [candidate_linux_binary_l2]", job)
        self.assertIn("    runs-on: ubuntu-22.04", job)
        self.assertNotIn("id-token", text)
        self.assertNotIn("attestations:", text)
        self.assertNotIn("actions/checkout@", text)
        script = _step_script(_named_step(text, "Start the player and stage a showcase disc from the bundle alone"))
        self.assertLess(script.index("LINUX_START_CHECK_INVALID"), script.index("nakagawa_player\" --help"))
        self.assertIn('grep -Fq "STAGING_RESULT status=PASS"', script)

    def test_windows_candidate_setup_leaves_sdl3_to_the_required_locked_install(self) -> None:
        job = self.blocks["candidate_binary_l2"]
        setup_name = "Set up MSYS2 UCRT64"
        install_name = "Install SDL3 from the Windows prerequisite lock"
        install_index = _ci_step_index(job, install_name)
        self.assertLess(_ci_step_index(job, setup_name), install_index)
        self.assertLess(_ci_step_index(job, "Pin the Windows Python toolchain (CPython 3.15.3)"), install_index)
        self.assertLess(install_index, _ci_step_index(job, "Build the candidate player and synthetic smoke binaries"))
        setup = _named_step("\n".join(job), setup_name)
        fields = _step_fields(setup)
        self.assertNotIn("if", fields)
        self.assertNotIn("continue-on-error", fields)
        self.assertTrue(fields.get("uses", "").startswith("msys2/setup-msys2@"))
        release = re.search(r"(?m)^\s+release:\s*([^#\n]+)", setup)
        if release is not None:
            self.assertEqual(release[1].strip(), "true")
        packages = [line.strip() for line in setup.splitlines()]
        self.assertIn("mingw-w64-ucrt-x86_64-sdl3-ttf", packages)
        self.assertNotIn("mingw-w64-ucrt-x86_64-sdl3", packages)

    def _run_candidate_msys2_step(
        self, name: str, fixture: str, root: Path, **env: str,
    ) -> subprocess.CompletedProcess[str]:
        job = "\n".join(self.blocks["candidate_binary_l2"])
        step = _named_step(job, name)
        fields = _step_fields(step)
        self.assertEqual(fields.get("shell"), "msys2 {0}")
        self.assertNotIn("if", fields)
        self.assertNotIn("continue-on-error", fields)
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        if os.name != "nt":
            fixture = 'cygpath() { printf "%s\\n" "$2"; }\n' + fixture
        return subprocess.run(
            [bash, "-c", fixture + _step_script(step)], cwd=root,
            capture_output=True, text=True, timeout=30, check=False,
            env=dict(os.environ, RUNNER_TEMP=_bash_path(root), **env),
        )

    def test_windows_candidate_installs_the_verified_sdl3_prerequisite(self) -> None:
        package = "mingw-w64-ucrt-x86_64-sdl3"
        contents = b"synthetic SDL3 archive"
        item = {
            "id": package, "version": "9.8.7-1", "status": "ready",
            "url": "https://example.invalid/sdl3.pkg.tar.zst", "allowed_hosts": ["example.invalid"],
            "size_bytes": len(contents), "sha256": hashlib.sha256(contents).hexdigest(),
        }
        # Execute the step's inline Python with only its HTTPS transport replaced.
        # The real downloader still verifies, rejects, or promotes the fixture archive.
        transport = textwrap.dedent("""\
            import io
            import os
            from pathlib import Path
            import sys
            from unittest import mock
            from urllib.error import URLError

            from tools.nk_core import prereq_fetcher

            assert sys.argv[1:3] == ["-B", "-"]
            source = sys.stdin.read()
            sys.argv = sys.argv[2:]

            class FixtureOpener:
                def open(self, request, *, timeout):
                    assert request.full_url == "https://example.invalid/sdl3.pkg.tar.zst"
                    path = Path("response")
                    if not path.exists():
                        raise URLError("fixture transport failure")
                    body = path.read_bytes()
                    response = io.BytesIO(body)
                    length = os.environ["TEST_CONTENT_LENGTH"]
                    response.headers = {"Content-Length": length} if length else {}
                    return response

            with mock.patch.object(prereq_fetcher, "_allow_listed_opener", return_value=FixtureOpener()):
                exec(compile(source, "<install SDL3 step>", "exec"), {"__name__": "__main__"})
        """)
        fixture = textwrap.dedent("""\
            fixture_python() { "$TEST_PYTHON" -B fixture_download.py "$@"; }
            pacman() {
              printf '%s\\n' "$1" >> pacman-calls
              case "$*" in
                "-U --noconfirm "*)
                  if [[ $# -ne 3 || "$3" != "$RUNNER_TEMP/nk-sdl3.pkg.tar.zst" ]] ||
                      [[ "$(cat "$3")" != "synthetic SDL3 archive" ]]; then
                    echo "PACMAN_FIXTURE_ARCHIVE_INVALID" >&2
                    return 99
                  fi
                  if [[ "$TEST_INSTALL_STATUS" != 0 ]]; then
                    echo "PACMAN_FIXTURE_INSTALL_FAILED" >&2
                    return "$TEST_INSTALL_STATUS"
                  fi
                  ;;
                "-Q mingw-w64-ucrt-x86_64-sdl3")
                  printf 'mingw-w64-ucrt-x86_64-sdl3 %s\\n' "$TEST_INSTALLED_VERSION"
                  return "$TEST_QUERY_STATUS"
                  ;;
                *) return 99 ;;
              esac
            }
        """)
        class InstallCase(NamedTuple):
            name: str
            body: bytes | None
            status: int = 0
            diagnostic: str = ""
            calls: tuple[str, ...] = ("-U", "-Q")
            installed: str = "9.8.7-1"
            install_status: int = 0
            query_status: int = 0
            content_length: str | None = None
            lock_digest: str | None = None
            duplicate: bool = False

        digest = str(item["sha256"])
        short = contents[:-1]
        cases = (
            InstallCase("verified", contents),
            InstallCase("installed version", contents, 1, "SDL3_PACKAGE_VERSION_MISMATCH", installed="9.8.7-2"),
            InstallCase("installed query failed", contents, 1, "SDL3_PACKAGE_VERSION_MISMATCH", query_status=27),
            InstallCase("install transaction", contents, 42, "PACMAN_FIXTURE_INSTALL_FAILED", ("-U",),
                        install_status=42),
            # The lock and valid bytes agree through all but the last digest character.
            InstallCase("full hash", contents, 1, "HASH_MISMATCH", (),
                        lock_digest=digest[:-1] + ("0" if digest[-1] != "0" else "1")),
            InstallCase("declared size", contents, 1, f"declared {len(contents) + 1} bytes", (),
                        content_length=str(len(contents) + 1)),
            InstallCase("streamed overrun", contents + b"!", 1, f"exceeded {len(contents)} bytes", (),
                        content_length=""),
            # The response promises the expected size and its bytes match the lock digest.
            # Only the final length check can reject this incomplete stream.
            InstallCase("final length", short, 1, f"interrupted after {len(short)} of {len(contents)} bytes", (),
                        content_length=str(len(contents)), lock_digest=hashlib.sha256(short).hexdigest()),
            InstallCase("transport", None, 1, "OFFLINE_OR_NETWORK_ERROR", ()),
            InstallCase("ambiguous lock", contents, 1, "SDL3_PACKAGE_LOCK_INVALID", (), duplicate=True),
        )
        for case in cases:
            with self.subTest(case=case.name), tempfile.TemporaryDirectory(prefix="candidate SDL3 ") as tmp:
                root = Path(tmp)
                (root / "assets").mkdir()
                locked = {**item, "sha256": case.lock_digest or digest}
                items = [locked, locked] if case.duplicate else [locked]
                (root / "assets" / "prereq_manifest.json").write_text(json.dumps({"artifacts": items}), encoding="utf-8")
                (root / "fixture_download.py").write_text(transport, encoding="utf-8")
                if case.body is not None:
                    (root / "response").write_bytes(case.body)
                length = case.content_length
                if length is None:
                    length = "" if case.body is None else str(len(case.body))
                result = self._run_candidate_msys2_step(
                    "Install SDL3 from the Windows prerequisite lock", fixture, root,
                    PYTHON="fixture_python", TEST_PYTHON=_bash_path(sys.executable), PYTHONPATH=str(ROOT),
                    TEST_INSTALLED_VERSION=case.installed, TEST_INSTALL_STATUS=str(case.install_status),
                    TEST_QUERY_STATUS=str(case.query_status), TEST_CONTENT_LENGTH=length,
                )
                log = root / "pacman-calls"
                calls = tuple(log.read_text(encoding="utf-8").splitlines()) if log.exists() else ()
                self.assertEqual(calls, case.calls, result.stderr)
                self.assertEqual(result.returncode, case.status, result.stderr)
                archive = root / "nk-sdl3.pkg.tar.zst"
                if case.calls:
                    self.assertEqual(archive.read_bytes(), contents)
                else:
                    self.assertFalse(archive.exists())
                if case.diagnostic:
                    self.assertIn(case.diagnostic, result.stderr)
                else:
                    self.assertEqual(result.stderr, "")
                if case.name == "installed version":
                    self.assertIn(f"expected {package} 9.8.7-1, got {package} 9.8.7-2", result.stderr)

    def test_windows_candidate_checks_the_staged_sdl3_dll(self) -> None:
        job = self.blocks["candidate_binary_l2"]
        name = "Stage the binary and runtime closure"
        self.assertLess(_ci_step_index(job, name), _ci_step_index(job, "Attest the complete staged binary bundle (SLSA Build L2)"))
        # The runner's cmp (#4120): the MSYS2 packages the job installs hold none, so the name
        # reaches the cmp of another program on the inherited PATH. That one maps a POSIX path
        # such as /ucrt64/bin/SDL3.dll to a folder of its own, opens nothing, and exits 2
        # without a word under -s. The step must decide without it.
        fixture = textwrap.dedent("""\
            printf '%s\\n' "$PATH" > nk-toolchain-path
            cmp() { printf '%s\\n' "$*" >> foreign-cmp-calls; return 2; }
            pwsh() {
              while [[ $# -gt 1 && "$1" != -Sdl3DllPath ]]; do shift; done
              [[ "$1" == -Sdl3DllPath && "$2" == "$(cygpath -m "$MINGW_PREFIX/bin/SDL3.dll")" ]] ||
                { echo "STAGE_FIXTURE_WRONG_SDL_SOURCE" >&2; return 99; }
              cp "$2" dist/bin/SDL3.dll
              mkdir -p dist/bin/assets/fonts/ui
              printf '{}\\n' > dist/bin/assets/fonts/ui/manifest.json
            }
            fixture_python() {
              [[ "$1 $2 $3" == "tools/stage_runtime_dlls.py --target dist/bin" ]] || return 99
              case "$4" in
                --include-ui-fonts)
                  [[ "${5-}" == --runtime-manifest && $# -eq 5 ]] || return 99
                  case "$TEST_STAGED" in
                    same) ;;
                    lost-source) rm "$MINGW_PREFIX/bin/SDL3.dll" ;;
                    *) printf '%s' "$TEST_STAGED" > dist/bin/SDL3.dll ;;
                  esac
                  sha256sum dist/bin/SDL3.dll > runtime-fixture.sha256
                  ;;
                --verify-runtime-manifest)
                  "$TEST_PYTHON" stage_fixture.py "$@"
                  ;;
                *) return 99 ;;
              esac
            }
        """)
        # The real stager decides; only its manifest verification, which needs real binaries
        # and their notices, is replaced by the fixture's digest check.
        driver = textwrap.dedent(f"""\
            import subprocess
            import sys
            from unittest import mock

            sys.path.insert(0, {str(ROOT / "tools")!r})
            import stage_runtime_dlls

            def verified(target):
                subprocess.run(["sha256sum", "--check", "--status", "runtime-fixture.sha256"], check=True)
                print("fixture runtime manifest verified", file=sys.stderr)
                return {{"files": []}}

            assert sys.argv[1] == "tools/stage_runtime_dlls.py", sys.argv
            with mock.patch.object(stage_runtime_dlls, "verify_runtime_manifest", verified):
                raise SystemExit(stage_runtime_dlls.main(sys.argv[2:]))
        """)
        contents = b"locked DLL"
        cases = (
            ("same", contents, ""),
            ("lOcked DLL", b"lOcked DLL", "STAGED_FILE_MISMATCH"),
            ("locked DLL!", b"locked DLL!", "STAGED_FILE_MISMATCH"),
            ("locked DL", b"locked DL", "STAGED_FILE_MISMATCH"),
            ("lost-source", contents, "STAGED_FILE_UNREADABLE"),
        )
        for staged_as, staged_bytes, diagnostic in cases:
            with self.subTest(staged=staged_as), tempfile.TemporaryDirectory(prefix="candidate DLL ") as tmp:
                root = Path(tmp)
                prefix = root / "ucrt64"
                (prefix / "bin").mkdir(parents=True)
                (prefix / "bin" / "SDL3.dll").write_bytes(contents)
                (root / "build" / "production-smoke").mkdir(parents=True)
                (root / "build" / "nakagawa_player.exe").write_bytes(b"fixture player")
                (root / "build" / "production-smoke" / "production_smoke.exe").write_bytes(b"fixture smoke")
                (root / "toolchain.json").write_text("{}", encoding="utf-8")
                (root / "stage_fixture.py").write_text(driver, encoding="utf-8")
                result = self._run_candidate_msys2_step(
                    name, fixture, root, PYTHON="fixture_python", TEST_PYTHON=_bash_path(sys.executable),
                    MINGW_PREFIX=_bash_path(prefix),
                    NAKAGAWA_TOOLCHAIN_JSON=_bash_path(root / "toolchain.json"),
                    TEST_STAGED=staged_as,
                )
                failed = bool(diagnostic)
                self.assertEqual(result.returncode, int(failed), result.stderr)
                # Nothing in the step asks a program outside the pinned toolchain to compare.
                self.assertFalse((root / "foreign-cmp-calls").exists(), result.stderr)
                diagnostics = result.stderr.splitlines()
                self.assertEqual(len(diagnostics), 1 + failed, result.stderr)
                self.assertEqual(diagnostics[0], "fixture runtime manifest verified")
                staged = root / "dist" / "bin" / "SDL3.dll"
                self.assertEqual(staged.read_bytes(), staged_bytes)
                self.assertEqual((root / "dist" / "toolchain.json").exists(), not failed)
                if failed:
                    self.assertTrue(diagnostics[1].startswith(f"stage_runtime_dlls: FAIL: {diagnostic}: "), result.stderr)
                else:
                    # The separator is the step's Python's: a MinGW build under MSYSTEM prints "/".
                    self.assertRegex(result.stdout, r"SDL3\.dll in dist[\\/]bin has the bytes of ")
                    self.assertIn(f"(SHA-256 {hashlib.sha256(contents).hexdigest()})", result.stdout)

    def test_the_run_is_titled_for_the_head_it_attests_on_every_route(self) -> None:
        for name, context in (("pull_request_target", self._target()), ("workflow_run", self._ci()),
                              ("dispatch", self._dispatch(pull_request_number="7", head_sha=self.HEAD))):
            with self.subTest(route=name):
                self.assertEqual(_actions_value(self.title, context), self.head_title)
        # The title's head and the head the job attests are the same value.
        self.assertIn("          RUN_HEAD_SHA: ${{ github.event.workflow_run.head_sha }}\n", self.attest)
        self.assertIn("          INPUT_HEAD_SHA: ${{ inputs.head_sha }}\n", self.attest)
        self.assertIn('"${resolve[@]}" --head-sha "${RUN_HEAD_SHA}"', self.attest)
        self.assertIn('"${resolve[@]}" --pull-request "${INPUT_PR_NUMBER}" --head-sha "${INPUT_HEAD_SHA}"', self.attest)

    def test_a_run_that_attests_nothing_is_not_titled_for_a_head(self) -> None:
        # Its attest job is skipped; a skipped job in a run titled for a head would read as a failed attestation.
        for name, context in (("CI on a push to main", self._ci("push")), ("merge group CI", self._ci("merge_group")),
                              ("candidate binaries", self._dispatch(candidate_sha=self.HEAD))):
            with self.subTest(run=name):
                self.assertFalse(_actions_eval(self.guard, context))
                self.assertEqual(_actions_value(self.title, context), self.PLAIN)

    def test_the_attest_job_audits_the_whole_candidate_tree_with_the_trusted_audit(self) -> None:
        # Failing-before: no trusted job ran the publication audit, so the only refusal of a file outside the
        # profile came from the pull request's own copy of the audit.
        step = _matched(re.search(
            r"(?m)^      - name: Audit the candidate tree with the trusted publication audit\n((?:(?:        .*)?\n)+)",
            self.attest)).group(1)
        self.assertEqual(self.attest.count("python tools/publish_audit.py"), 1)
        self.assertIn("          HEAD_SHA: ${{ steps.target.outputs.head_sha }}\n", step)
        self.assertIn("          set -euo pipefail\n", step)
        # The candidate is named by commit and read as objects; its own profile is the policy.
        self.assertIn('          git cat-file blob "${HEAD_SHA}:assets/public_source_profile.json" \\\n'
                      '            > "${RUNNER_TEMP}/tree-audit/public_source_profile.json"\n', step)
        self.assertIn('          python tools/publish_audit.py \\\n'
                      '            --repo-root "${GITHUB_WORKSPACE}" \\\n'
                      '            --committed-tree "${HEAD_SHA}" \\\n'
                      '            --trusted-base "${BASE_SHA}" \\\n'
                      '            --policy "${RUNNER_TEMP}/tree-audit/public_source_profile.json" \\\n'
                      '            --public-scope --provenance-self-consistency\n'
                      '          touch "${RUNNER_TEMP}/tree-audit/passed"\n', step)
        # Failing-before: the release manifest that waives binary findings was the candidate's alone, so a
        # pull request could put other bytes under an approved binary's path. The audit is given the verdict
        # base (the merge base with the default branch, resolved by the trusted checkout), re-checked here.
        self.assertIn("          BASE_SHA: ${{ steps.base.outputs.base_sha }}\n", step)
        self.assertIn('          if [[ ! "${BASE_SHA}" =~ ^[0-9a-f]{40}$ ]]; then\n', step)
        self.assertIn('          base_sha="$(git merge-base "${HEAD_SHA}" HEAD)"\n', self.attest)
        # Nothing of the candidate's stands in for the base: no manifest is read from the head for it.
        self.assertNotIn("--trusted-manifest", step)
        self.assertNotIn("release_manifest.json", step)
        # Review 2387-0087347807fa N-F: nothing read a copy of the report; the job log holds it.
        self.assertNotIn("tree-audit/report.txt", self.attest)
        # The head is re-checked here, so a reordered step cannot pass an unchecked value to Git.
        self.assertIn('          if [[ ! "${HEAD_SHA}" =~ ^[0-9a-f]{40}$ ]]; then\n', step)
        # A failed tree audit is named in the summary, after the verdict, without its findings.
        explain = _matched(re.search(
            r"(?m)^      - name: Explain the verdict in plain words\n((?:(?:        .*)?\n)+)", self.attest)).group(1)
        self.assertIn("&& [ ! -e \"${RUNNER_TEMP}/tree-audit/passed\" ]; then\n", explain)
        self.assertIn("### Trusted publication audit: FAIL", explain)
        self.assertNotIn("report.txt", explain)
        # Its exit code decides the job, it runs only after the verifier passed, and it holds no secret.
        for tolerant in ("|| true", "continue-on-error", "if:", "secrets.", "GH_TOKEN", "GITHUB_TOKEN"):
            self.assertNotIn(tolerant, step)
        verify = self.attest.index("            --trusted-baseline ")
        audit = self.attest.index("- name: Audit the candidate tree with the trusted publication audit")
        explain = self.attest.index("- name: Explain the verdict in plain words")
        self.assertLess(verify, audit)
        self.assertLess(audit, explain)

    def test_every_attestation_step_takes_its_target_from_the_resolver(self) -> None:
        text = _uncommented(self.text)
        # The event's values and the triggering run's head enter once, in the resolver step's env.
        # The fork job carries the same resolver step, so each value enters once more in it.
        self.assertEqual(len(re.findall(r"github\.event\.pull_request\.head\.sha", text)), 3)   # and the title
        self.assertEqual(len(re.findall(r"github\.event\.pull_request\.base\.sha", text)), 2)
        self.assertEqual(len(re.findall(r"github\.event\.pull_request\.number", text)), 3)      # and concurrency
        self.assertEqual(self.fork.count("github.event.pull_request.head.sha"), 1)
        self.assertEqual(self.fork.count("github.event.pull_request.base.sha"), 1)
        self.assertEqual(self.fork.count("github.event.pull_request.number"), 1)
        # The merge base, the test-file class rule's step and the trusted tree audit read the head too.
        self.assertEqual(self.attest.count("${{ steps.target.outputs.head_sha }}"), 6)
        # The event's base is only checked to be on the default branch; the verdict base is the merge base.
        self.assertEqual(self.attest.count("${{ steps.target.outputs.base_sha }}"), 1)
        # The trusted tree audit reads it too, to hold the release manifest's binary waivers to the base,
        # and so does the test-file class rule's step.
        self.assertEqual(self.attest.count("${{ steps.base.outputs.base_sha }}"), 5)
        self.assertEqual(self.attest.count("${{ steps.target.outputs.number }}"), 1)
        self.assertIn("--attestation-target)", self.attest)
        # A run that resolves no pull request must fail: nothing in the job tolerates a failed step.
        self.assertNotIn("continue-on-error", self.attest)
        self.assertEqual(self.attest.count("if: always()"), 2)   # the two reporting steps
        resolver = self.attest[self.attest.index("- name: Resolve the pull request at the named head"):
                               self.attest.index("- name: Fetch the candidate objects")]
        self.assertIn("          set -euo pipefail\n", resolver)
        self.assertIn('if [ "${GITHUB_REF}" != "refs/heads/${DEFAULT_BRANCH}" ]; then', resolver)
        self.assertRegex(resolver, r'(?s)\*\)\n\s+echo "unsupported event \$\{EVENT_NAME\}" >&2\n\s+exit 1')

    def test_the_verdict_base_is_the_merge_base_of_the_head_with_the_default_branch(self) -> None:
        # Every step that judges the candidate reads the merge base, never the event's base.
        for name in ("Fetch the trusted detailed implementation ledger",
                     "Generate the trusted base public baseline from the authority",
                     "Generate and verify ephemeral provenance controls"):
            with self.subTest(step=name):
                step = _named_step(self.attest, name)
                self.assertIn("          BASE_SHA: ${{ steps.base.outputs.base_sha }}\n", step)
                self.assertNotIn("steps.target.outputs.base_sha", step)
        resolve = _named_step(self.attest, "Resolve the verdict base")
        self.assertIn("        id: base\n", resolve)
        self.assertLess(self.attest.index("- name: Fetch the candidate objects"),
                        self.attest.index("- name: Resolve the verdict base"))
        self.assertLess(self.attest.index("- name: Resolve the verdict base"),
                        self.attest.index("- name: Fetch the trusted detailed implementation ledger"))

        # Run the step's own script. `main` is A, then B (an admission lands after the fork).
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        script = _step_script(resolve)
        with tempfile.TemporaryDirectory() as scratch:
            repo = Path(scratch) / "repo"
            repo.mkdir()

            def git(*args: str) -> str:
                done = subprocess.run(
                    ["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid", "-c", "commit.gpgsign=false",
                     *args], cwd=repo, capture_output=True, text=True, check=True)
                return done.stdout.strip()

            def commit(message: str, name: str) -> str:
                (repo / name).write_text(message + "\n", encoding="utf-8")
                git("add", name)
                git("commit", "-q", "-m", message)
                return git("rev-parse", "HEAD")

            git("init", "-q", "-b", "main")
            fork_point = commit("A", "a.txt")
            git("checkout", "-q", "-b", "behind")
            behind = commit("a pull request that forked at A", "pr.txt")
            git("checkout", "-q", "main")
            tip = commit("B: an admission lands", "admitted.txt")
            git("checkout", "-q", "-b", "merged", behind)
            git("merge", "-q", "--no-edit", "main")
            merged = git("rev-parse", "HEAD")
            git("checkout", "-q", "main")
            later = commit("C: a later admission", "later.txt")
            git("checkout", "-q", "--orphan", "unrelated")
            git("rm", "-q", "-rf", ".")
            unrelated = commit("no history in common", "x.txt")
            git("checkout", "-q", "main")          # the trusted checkout is the default branch

            def run(head: str) -> tuple[int, str, str]:
                output = Path(scratch) / "github-output"
                output.write_text("", encoding="utf-8")
                done = subprocess.run(
                    [bash, "-c", script], cwd=repo, capture_output=True, text=True, check=False,
                    env={**os.environ, "HEAD_SHA": head, "GITHUB_OUTPUT": _bash_path(output)})
                return done.returncode, output.read_text(encoding="utf-8"), done.stderr

            # Behind an admission: judged against its fork point, not against the tip it never saw.
            self.assertEqual(run(behind)[:2], (0, f"base_sha={fork_point}\n"))
            # A head that merged main at B and is behind C: the newest main commit it contains.
            self.assertEqual(run(merged)[:2], (0, f"base_sha={tip}\n"))
            # The tip itself: the tip.
            self.assertEqual(run(later)[:2], (0, f"base_sha={later}\n"))
            # A head that is not a SHA is refused before git runs.
            for head in ("main", "", later.upper()):
                with self.subTest(head=head):
                    code, written, err = run(head)
                    self.assertEqual((code, written), (1, ""))
                    self.assertIn("sha malformed", err)
                    self.assertNotIn("base sha malformed", err)
            # No common history: git merge-base finds no base and the step stops there.
            code, written, err = run(unrelated)
            self.assertNotEqual(code, 0)
            self.assertEqual(written, "")
            self.assertNotIn("malformed", err)

    def test_candidate_chosen_text_never_reaches_the_job(self) -> None:
        text = _uncommented(self.text)
        # Of the triggering run, only its event name and head SHA: never its branch, repository or title.
        self.assertEqual(set(re.findall(r"github\.event\.workflow_run\.([A-Za-z_.]+)", text)), {"event", "head_sha"})
        self.assertEqual(set(re.findall(r"inputs\.([a-z_]+)", text)),
                         {"pull_request_number", "head_sha", "candidate_sha"})
        # Event values and inputs reach a shell only as environment values.
        self.assertNotIn("${{", "\n".join(_run_bodies(self.blocks["attest"])))

    def test_the_attest_job_checks_out_the_default_branch_and_only_reads(self) -> None:
        self.assertEqual(self.attest.count("actions/checkout@"), 1)
        self.assertIn("          ref: ${{ github.event.repository.default_branch }}\n", self.attest)
        self.assertIn("          persist-credentials: false\n", self.attest)
        self.assertIn("    permissions:\n      contents: read\n      pull-requests: read\n    steps:\n", self.attest)
        self.assertIn("\npermissions:\n  contents: read\n", self.text)
        self.assertNotRegex(self.attest, r": write")
        # The authority token is named once, in the step that reads the private ledger.
        self.assertEqual(self.text.count("secrets."), 1)
        self.assertIn("          GH_TOKEN: ${{ secrets.PROVENANCE_AUTHORITY_TOKEN }}\n", self.attest)

    def test_a_newer_attestation_of_one_head_replaces_the_older(self) -> None:
        group = _matched(re.search(r"(?m)^  group: provenance-attestation-\$\{\{ (.+) \}\}$", self.text)).group(1)
        self.assertEqual(_actions_value(group, self._ci()), self.HEAD)
        self.assertEqual(_actions_value(group, self._dispatch(pull_request_number="7", head_sha=self.HEAD)), self.HEAD)
        self.assertEqual(_actions_value(group, self._target()), 7)
        candidate = self._dispatch(candidate_sha=self.HEAD)
        _required_dict(
            candidate["github"], "the fixture github context must be a string-keyed dictionary"
        )["run_id"] = 99
        self.assertEqual(_actions_value(group, candidate), 99)


class SelfHostedRunnerWiringTests(unittest.TestCase):
    """Only the classifier's trusted-run decision can send a job to the self-hosted pool.

    A pull request's workflow comes from its own head, so a fork could still name the
    pool's labels itself: the fork approval setting and the runner's job-started hook
    stop that (docs/CI.md). What this repository's own workflows decide is pinned here.
    """

    def test_no_workflow_names_the_pool_directly(self) -> None:
        for path in sorted((ROOT / ".github" / "workflows").glob("*.y*ml")):
            code = _uncommented(path.read_text(encoding="utf-8"))
            if path.name == "ci.yml":
                # The one exception: classify's own runs-on, whose rule FirstJobPoolRoutingTests checks.
                line = f"          '{FIRST_JOB_POOL}' || '\"ubuntu-26.04\"') }}}}"
                self.assertEqual(code.count(line), 1)
                self.assertIn(line, "\n".join(_ci_job_blocks()["classify"]))
                code = code.replace(line, "")
            for label in ("self-hosted", "nk-wsl"):
                with self.subTest(workflow=path.name, label=label):
                    self.assertNotIn(label, code)

    def test_every_runs_on_is_hosted_or_the_classifier_output(self) -> None:
        folded = []
        for path in sorted((ROOT / ".github" / "workflows").glob("*.y*ml")):
            for line in path.read_text(encoding="utf-8").splitlines():
                stripped = line.strip()
                if not stripped.startswith("runs-on:"):
                    continue
                value = stripped[len("runs-on:"):].strip()
                if value == ">-":
                    folded.append(path.name)
                    continue
                with self.subTest(workflow=path.name, runs_on=value):
                    if value in POOL_ROUTED.get(path.name, ()):
                        continue
                    self.assertRegex(value, _HOSTED_RUNS_ON)
        # One folded value in all: classify's (FirstJobPoolRoutingTests).
        self.assertEqual(folded, ["ci.yml"])
        self.assertIn("    runs-on: >-", _ci_job_blocks()["classify"])

    def test_only_the_listed_jobs_read_the_classifier_runner(self) -> None:
        blocks = _ci_job_blocks()
        for expression, jobs in ((SELF_HOSTED_RUNS_ON, SELF_HOSTED_JOBS),
                                 (SELF_HOSTED_RUNS_ON_2604, SELF_HOSTED_JOBS_2604)):
            with self.subTest(expression=expression):
                users = {job for job, block in blocks.items() if f"    runs-on: {expression}" in block}
                self.assertEqual(users, set(jobs))
        ci = _workflow_text("ci.yml")
        self.assertEqual(ci.count("needs.classify.outputs.linux_runner "), len(SELF_HOSTED_JOBS))
        self.assertEqual(ci.count("needs.classify.outputs.linux_runner_2604 "), len(SELF_HOSTED_JOBS_2604))
        # The classifier reads no output of its own, and the Windows gates stay hosted.
        self.assertNotIn("needs.", _job_runs_on(blocks["classify"]))
        self.assertIn("    runs-on: windows-2025", "\n".join(blocks["windows_runtime"]))
        for job in SELF_HOSTED_JOBS | SELF_HOSTED_JOBS_2604:
            block = "\n".join(blocks[job])
            with self.subTest(job=job):
                # Every routed job needs classify. If classify failed (only CI required
                # still runs then), its outputs are empty and the expression falls back
                # to the hosted image, never to the pool.
                self.assertRegex(block, r"(?m)^    needs: (classify$|\[classify[,\]])")

    def test_codeql_routes_only_its_analyses_from_the_default_branch_classifier(self) -> None:
        blocks = _workflow_job_blocks("codeql.yml")
        users = {job for job, block in blocks.items() if f"    runs-on: {CODEQL_RUNS_ON}" in block}
        self.assertEqual(users, {"analyze"})
        analyze = "\n".join(blocks["analyze"])
        self.assertIn("    needs: prepare", analyze)
        self.assertIn("needs.prepare.result == 'success'", analyze)
        # The analyses read the candidate as data only: no build of candidate code.
        self.assertIn("build-mode: none", analyze)
        self.assertNotIn("autobuild", analyze)
        prepare = blocks["prepare"]
        prepare_text = "\n".join(prepare)
        # The job that decides stays hosted, as does the upload.
        self.assertIn("    runs-on: ubuntu-26.04", prepare_text)
        self.assertIn("    runs-on: ubuntu-26.04", "\n".join(blocks["upload"]))
        self.assertIn("      analyze_runner: ${{ steps.runner.outputs.runner }}", prepare_text)
        step = _ci_step(prepare, "Choose the analysis runner")
        self.assertIsNotNone(step)
        assert step is not None
        step_text = "\n".join(step)
        self.assertIn("          NK_SELF_HOSTED_LINUX: ${{ vars.NK_SELF_HOSTED_LINUX }}", step_text)
        self.assertIn("          NK_SELF_HOSTED_HEARTBEAT: ${{ vars.NK_SELF_HOSTED_HEARTBEAT }}", step_text)
        self.assertIn(f"          {ci_paths.RUN_TOKEN_VARIABLE}: ${{{{ github.token }}}}", step_text)
        self.assertIn("    permissions:\n      actions: read\n      contents: read\n      pull-requests: read\n",
                      prepare_text)
        self.assertIn('run: python tools/ci_paths.py --codeql-runner --github-output "$GITHUB_OUTPUT"', step_text)
        # The classifier it runs is the default branch's copy: the only checkout before it
        # is the default branch.
        before = prepare_text[: prepare_text.index("- name: Choose the analysis runner")]
        self.assertEqual(before.count("uses: actions/checkout@"), 1)
        self.assertIn("ref: ${{ github.event.repository.default_branch }}", before)
        on_block = "\n".join(_on_block(_workflow_text("codeql.yml")))
        for trigger in ("pull_request:", "pull_request_target", "merge_group"):
            with self.subTest(trigger=trigger):
                self.assertNotIn(trigger, on_block)

    def test_classify_exports_the_runner_and_reads_the_pool_switch(self) -> None:
        classify_job = _ci_job_blocks()["classify"]
        block = "\n".join(classify_job)
        self.assertIn("      linux_runner: ${{ steps.paths.outputs.linux_runner }}", block)
        step = _ci_step(classify_job, "Classify changed paths")
        self.assertIsNotNone(step)
        assert step is not None
        step_text = "\n".join(step)
        self.assertIn("          NK_SELF_HOSTED_LINUX: ${{ vars.NK_SELF_HOSTED_LINUX }}", step_text)
        self.assertIn("          NK_SELF_HOSTED_HEARTBEAT: ${{ vars.NK_SELF_HOSTED_HEARTBEAT }}", step_text)
        self.assertIn('run: python tools/ci_paths.py --github-output "$GITHUB_OUTPUT"', step_text)

    def test_ci_has_no_trigger_that_runs_a_pull_request_with_base_privileges(self) -> None:
        on_block = "\n".join(_on_block(_workflow_text("ci.yml")))
        self.assertNotIn("pull_request_target", on_block)
        self.assertNotIn("workflow_run", on_block)

    def test_docs_describe_the_pool_and_its_guards(self) -> None:
        section = _markdown_section((ROOT / "docs" / "CI.md").read_text(encoding="utf-8"),
                                    "## Self-hosted Linux runners")
        for fact in ("`NK_SELF_HOSTED_LINUX`", "`NK_SELF_HOSTED_HEARTBEAT`", "`carry/pr-<N>`", "job-started hook",
                     "fork", "`linux_runner`", "`landing`", "`batch`", "The routing is not the security boundary",
                     "which is the boundary", "`all_external_contributors`", "`gh run cancel --force <run>`",
                     "`gh run rerun <run>`",
                     "`NK_SELF_HOSTED_LEASE`", "`FirstJobPoolRoutingTests`"):
            with self.subTest(fact=fact):
                self.assertIn(fact, section)


#: The pool's labels as classify's ``runs-on`` spells them.
FIRST_JOB_POOL = json.dumps(list(ci_paths.SELF_HOSTED_LINUX_RUNNER), separators=(",", ":"))


class FirstJobPoolRoutingTests(unittest.TestCase):
    """``classify`` takes the pool for a batch pull request only, by the classifier's own rule.

    Its ``runs-on`` cannot read the classifier's output, so ``ci.yml`` restates the rule.
    These tests evaluate that expression and compare it with ``tools/ci_paths.py``.
    """

    REPO = ci_paths.SELF_HOSTED_REPOSITORY
    OWNER = REPO.split("/", 1)[0]
    POOL: ClassVar[object] = list(ci_paths.SELF_HOSTED_LINUX_RUNNER)
    HOSTED = "ubuntu-26.04"
    UPDATED = "2026-12-22T01:40:39Z"
    LEASE = "2026-12-22T01:50:00Z"
    BATCH: ClassVar[dict[str, object]] = {
        "event_name": "pull_request", "repository": REPO, "head_ref": "batch/desk-20261222T013449Z",
        "head_repo": REPO, "base_repo": REPO, "fork": False, "user": OWNER, "sender": OWNER,
        "switch": "batch", "lease": LEASE, "updated_at": UPDATED, "run_attempt": "1",
    }
    #: Other values of each field the classifier's rule reads.
    OTHERS: ClassVar[dict[str, tuple[object, ...]]] = {
        "event_name": ("push", "merge_group", "schedule", "workflow_dispatch", "pull_request_target"),
        "repository": ("someone/nakagawa-recomp", "Jstar269/other", "Jstar269/Nakagawa-Recomp"),
        "head_ref": ("batch", "batches/x", "fix/batch/x", "xbatch/x", "b", "desk/pr-1", "carry/pr-1", "main", "", None),
        "head_repo": ("someone/nakagawa-recomp", "Jstar269/other", "Jstar269/Nakagawa-Recomp", None),
        "base_repo": ("someone/nakagawa-recomp", "Jstar269/Nakagawa-Recomp", None),
        "fork": (True, None, "false", 0),
        "user": ("someone", "dependabot[bot]", "", None),
        "sender": ("someone", "claude[bot]", "", None),
        "switch": ("on", "landing", "off", "", "true", "batches", "o", None),
    }

    def expression(self) -> str:
        value = _job_runs_on(_ci_job_blocks()["classify"])
        return _matched(re.fullmatch(r"\$\{\{(.*)\}\}", value)).group(1).strip()

    def github(self, run: Mapping[str, object]) -> dict[str, object]:
        event: dict[str, object] = {"sender": {"login": run["sender"]}}
        if str(run["event_name"]).startswith("pull_request"):
            event["pull_request"] = {
                "head": {"ref": run["head_ref"], "repo": {"full_name": run["head_repo"], "fork": run["fork"]}},
                "base": {"ref": "main", "repo": {"full_name": run["base_repo"]}},
                "user": {"login": run["user"]}, "draft": False, "updated_at": run["updated_at"],
            }
        return {"event_name": run["event_name"], "repository": run["repository"], "run_attempt": run["run_attempt"],
                "repository_owner": str(run["repository"]).split("/", 1)[0], "event": event}

    def route(self, **changes: object) -> object:
        run = self.BATCH | changes
        variables = {"NK_SELF_HOSTED_LINUX": run["switch"], "NK_SELF_HOSTED_LEASE": run["lease"]}
        return _actions_value(self.expression(), {"github": self.github(run), "vars": variables})

    def classifier(self, **changes: object) -> object:
        """What the classifier gives the later 26.04 jobs of the same run, with a fresh heartbeat."""
        run = self.BATCH | changes
        event = _required_dict(self.github(run)["event"], "the event must be a dictionary")
        decoded: object = json.loads(ci_paths.linux_runner(
            str(run["event_name"]), event, repository=str(run["repository"]), ref="refs/pull/1/merge",
            switch=str(run["switch"] or ""), heartbeat="1000", started=lambda: 1000.0, hosted=ci_paths.HOSTED_LINUX_RUNNER_2604))
        return decoded

    def test_a_batch_uses_the_pool_while_a_known_switch_value_is_set(self) -> None:
        for switch in ci_paths.SELF_HOSTED_SWITCHES:
            for prefix in ci_paths.SELF_HOSTED_LANDING_PREFIXES:
                with self.subTest(switch=switch, prefix=prefix):
                    self.assertEqual(self.route(switch=switch, head_ref=f"{prefix}desk-1"), self.POOL)
                    self.assertEqual(self.classifier(switch=switch, head_ref=f"{prefix}desk-1"), self.POOL)

    def test_every_other_run_keeps_the_hosted_image(self) -> None:
        for event_name in ("push", "merge_group", "schedule", "workflow_dispatch"):
            for switch in ci_paths.SELF_HOSTED_SWITCHES:
                with self.subTest(event=event_name, switch=switch):
                    self.assertEqual(self.route(event_name=event_name, switch=switch), self.HOSTED)
        for head_ref in ("fix/thing", "ci/batch/thing", "batches/x", "desk/batch/x", "carry/pr-1"):
            with self.subTest(head_ref=head_ref):
                self.assertEqual(self.route(head_ref=head_ref, switch="on"), self.HOSTED)
        for changes in ({"head_repo": "someone/nakagawa-recomp", "fork": True}, {"fork": True},
                        {"user": "someone"}, {"sender": "someone"}, {"switch": "off"}, {"switch": None}):
            with self.subTest(changes=changes):
                self.assertEqual(self.route(**changes), self.HOSTED)
        # A batch branch of another repository, its owner's own in every other respect.
        for owner, name in (("someone", "nakagawa-recomp"), (self.OWNER, "other")):
            repository = f"{owner}/{name}"
            with self.subTest(repository=repository):
                self.assertEqual(self.route(repository=repository, head_repo=repository, base_repo=repository,
                                            user=owner, sender=owner), self.HOSTED)

    def test_the_expression_is_the_classifiers_rule_for_batch_heads(self) -> None:
        """One and two changed fields at a time: the pool exactly when the classifier gives a batch the pool."""
        compared = 0
        for count in (0, 1, 2):
            for fields in itertools.combinations(self.OTHERS, count):
                for values in itertools.product(*(self.OTHERS[field] for field in fields)):
                    changes = dict(zip(fields, values, strict=True))
                    run = self.BATCH | changes
                    batch = str(run["head_ref"] or "").startswith(ci_paths.SELF_HOSTED_LANDING_PREFIXES)
                    expected = self.classifier(**changes) if batch else self.HOSTED
                    with self.subTest(changes=changes):
                        self.assertEqual(self.route(**changes), expected)
                    compared += 1
        self.assertGreater(compared, 500)

    def test_letter_case_never_admits_an_untrusted_run(self) -> None:
        """Actions compares strings without case; the classifier compares the branch and logins exactly.

        A capitalised prefix therefore reaches the pool here though the classifier reads it as
        a task branch. It is still one of the owner's own runs, which ``on`` admits.
        """
        for head_ref in ("Batch/x", "BATCH/x"):
            with self.subTest(head_ref=head_ref):
                self.assertEqual(self.route(head_ref=head_ref), self.POOL)
                event = _required_dict(self.github(self.BATCH | {"head_ref": head_ref})["event"], "event")
                self.assertTrue(ci_paths.trusted_for_self_hosted(
                    "pull_request", event, repository=self.REPO, ref="refs/pull/1/merge"))
        for changes in ({"user": "someone"}, {"sender": "someone"}, {"fork": True}):
            with self.subTest(changes=changes):
                self.assertEqual(self.route(head_ref="Batch/x", **changes), self.HOSTED)

    def test_only_a_lease_that_outlives_the_event_opens_the_pool(self) -> None:
        self.assertEqual(self.route(lease="2026-12-22T01:40:40Z"), self.POOL)
        self.assertEqual(self.route(lease="2027-01-01T00:00:00Z"), self.POOL)
        for lease in (None, "", self.UPDATED, "2026-12-22T01:40:38Z", "2025-12-31T23:59:59Z",
                      "on", "off", "x", "1797905373", "9999999999", "209", "20z", "2027-01-01", "tonight, 22Z",
                      "2026-12-22T10:50:00+09:00"):
            with self.subTest(lease=lease):
                self.assertEqual(self.route(lease=lease, switch="on"), self.HOSTED)
        self.assertEqual(self.route(updated_at=None), self.HOSTED)

    def test_a_re_run_is_hosted_whatever_the_lease_says(self) -> None:
        """A re-run repeats the first event, so a lease that ran out since still beats its time."""
        for attempt in ("2", "10", None):
            with self.subTest(attempt=attempt):
                self.assertEqual(self.route(run_attempt=attempt, switch="on"), self.HOSTED)


def _workflow_env_value(name: str, key: str) -> str:
    """One workflow-level `env:` value: a `|` block keeps its lines, a `>-` block folds them."""
    lines = _workflow_text(name).splitlines()
    start = lines.index("env:")
    header = next(i for i in range(start + 1, len(lines)) if lines[i].startswith(f"  {key}: "))
    style = lines[header].split(":", 1)[1].strip()
    body: list[str] = []
    for line in lines[header + 1:]:
        if line.strip() and not line.startswith("    "):
            break
        body.append(line[4:])
    while body and not body[-1].strip():
        body.pop()
    if style == "|":
        return "".join(line + "\n" for line in body)
    if style == ">-":
        return " ".join(line.strip() for line in body if line.strip())
    raise AssertionError(f"{key}: unexpected block style {style!r}")


_APT_STUBS = {
    "sudo": '#!/bin/sh\nexec "$@"\n',
    # Records each command it bounds, so a test can tell which apt phase may be killed.
    "timeout": '#!/bin/sh\nshift\necho "$*" >> "$NK_TEST_TIMEOUT_LOG"\nexec "$@"\n',
    # `dpkg --configure -a` finishes a dpkg run a killed install left interrupted.
    "dpkg": '#!/bin/sh\necho "dpkg $*" >> "$NK_TEST_LOG"\nrm -f "$NK_TEST_DPKG_BROKEN"\n',
    "dpkg-query": (
        '#!/bin/bash\nfor last; do :; done\n'
        'case " $NK_TEST_INSTALLED " in *" $last "*) printf installed ;; '
        '*) echo "dpkg-query: no packages found matching $last" >&2; exit 1 ;; esac\n'
    ),
    "curl": (
        '#!/bin/bash\nfor url; do :; done\necho "curl $url" >> "$NK_TEST_LOG"\n'
        'for up in $NK_TEST_UP; do case "$url" in "$up"*) exit 0 ;; esac; done\n'
        'echo "curl: (6) Could not resolve host" >&2\nexit 6\n'
    ),
    "apt-get": (
        '#!/bin/bash\ncase "$1" in\n'
        # The sources apt reads: the system's, or those an APT_CONFIG names. NK_TEST_FORBIDDEN is a
        # host whose index update fails (packages.microsoft.com's 403 of 2026-12-12).
        '  update) list="$NK_APT_ROOT/etc/apt/sources.list"; parts="$NK_APT_ROOT/etc/apt/sources.list.d"\n'
        '    if [ -n "${APT_CONFIG:-}" ]; then\n'
        '      list="$(sed -n \'s/^Dir::Etc::SourceList "\\(.*\\)";$/\\1/p\' "$APT_CONFIG")"\n'
        '      parts="$(sed -n \'s/^Dir::Etc::SourceParts "\\(.*\\)";$/\\1/p\' "$APT_CONFIG")"; fi\n'
        '    echo "sources $(cd "$parts" && ls | tr \'\\n\' \' \')" >> "$NK_TEST_SOURCES_LOG"\n'
        '    if [ -n "${NK_TEST_FORBIDDEN:-}" ] && cat "$list" "$parts"/* 2>/dev/null | grep -qF "$NK_TEST_FORBIDDEN"; then\n'
        '      echo "E: Failed to fetch https://$NK_TEST_FORBIDDEN/ubuntu/24.04/prod/dists/noble/InRelease  403  Forbidden" >&2\n'
        '      exit 100; fi\n'
        '    echo "update $(tr \'\\n\' \' \' < "$NK_APT_ROOT/etc/apt/apt-mirrors.txt")" >> "$NK_TEST_LOG" ;;\n'
        '  install) case " $* " in *" --download-only "*) echo "download ${*:2}" >> "$NK_TEST_LOG"; exit 0 ;; esac\n'
        # A failed install stands for one killed while dpkg unpacked: dpkg stays interrupted,
        # and apt refuses every later install until `dpkg --configure -a` runs.
        '    if [ -e "$NK_TEST_DPKG_BROKEN" ]; then echo "refused ${*:2}" >> "$NK_TEST_LOG"\n'
        '      echo "E: dpkg was interrupted, you must manually run \'dpkg --configure -a\'" >&2; exit 100; fi\n'
        '    n=$(( $(cat "$NK_TEST_COUNT" 2>/dev/null || echo 0) + 1 )); echo "$n" > "$NK_TEST_COUNT"\n'
        '    echo "install ${*:2}" >> "$NK_TEST_LOG"\n'
        '    if [ "$n" -gt "$NK_TEST_INSTALL_FAILURES" ]; then exit 0; fi; : > "$NK_TEST_DPKG_BROKEN"; exit 1 ;;\n'
        '  *) exit 64 ;;\nesac\n'
    ),
}


class CmakePinTests(unittest.TestCase):
    """#5440: every Linux job of ci.yml that runs CMake installs the one pinned release first."""

    STEP = "Install the pinned CMake"
    #: Each job that runs cmake, itself or through Gradle or a Python test, and a step the pin must precede.
    FIRST_USE: ClassVar[dict[str, str]] = {
        "quick_c_compile": "Key the pinned SDL3 install",
        "quick_python": "Run the Python tests selected for the change",
        "quick_player_ui": "Key the pinned SDL3 install",
        "python_tools": "Enforce tools mypy baseline",
        "native_tools": "Key the pinned SDL3 install",
        "lite_3ds": "Build static SDL3 and link three 3DSX programs with devkitARM r68",
        "c_coverage": "Key the pinned SDL3 install",
        "android_build": "Build the Android launcher APK for arm64-v8a",
        "static_analysis": "List how the project's own C sources are compiled",
    }

    def test_docs_name_the_manual_parts_of_a_pin_update(self) -> None:
        section = _markdown_section((ROOT / "docs/CI.md").read_text(encoding="utf-8"), "### The pinned CMake")
        for path in ("assets/pypi_tool_metadata_*.json", "assets/third_party_components.json",
                     "tools/test_sbom.py", "tools/test_sbom_fail_closed.py"):
            self.assertIn(path, section)

    def test_dependabot_watches_the_cmake_pin(self) -> None:
        """Dependabot reads requirement files one folder below its directory: with "/" its own commits in pull
        requests 1181, 1833 and 3516 changed tools/requirements-lock.txt. A second entry for /tools would only
        repeat them."""
        _pinned_cmake()
        config = (ROOT / ".github/dependabot.yml").read_text(encoding="utf-8")
        pip = config.split("package-ecosystem: pip")[1].split("package-ecosystem:")[0]
        self.assertIn("\n    directory: /\n", pip)
        self.assertNotIn("ignore:", pip)

    def test_only_a_verified_cmake_reaches_path(self) -> None:
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        helper = _workflow_env_value("ci.yml", "NK_CMAKE_INSTALL")
        # Stand in for pip. Require the whole CMake stanza including the hashes.
        stub = r"""
            python() {
              [[ "$*" == *"-m pip install "*"--require-hashes"* ]] || return 1
              diff -u <(sed -n '/^cmake==/,/^$/p' tools/requirements-lock.txt | sed '/^$/d') "${!#}" || return 1
              [[ "$CASE" != hash ]] || return 1
              bin="$RUNNER_TEMP/wheel/cmake/data/bin"
              mkdir -p "$bin"
              printf '#!/bin/sh\necho "cmake version %s"\n' "$CASE" > "$bin/cmake"
              chmod +x "$bin/cmake"
            }
        """
        pinned = _pinned_cmake()
        for case in (pinned, "3.31.6", "hash"):
            with self.subTest(case=case), tempfile.TemporaryDirectory(prefix="CMake pin ") as tmp:
                path = Path(tmp) / "path"
                env = os.environ | {"CASE": case, "RUNNER_TEMP": _bash_path(Path(tmp)), "GITHUB_PATH": _bash_path(path)}
                done = subprocess.run([bash, "-c", stub + helper], env=env, cwd=ROOT, capture_output=True, text=True,
                                      timeout=60, check=False)
                if case == pinned:
                    self.assertEqual(done.returncode, 0, done.stderr)
                    self.assertEqual(path.read_text().strip(), f"{env['RUNNER_TEMP']}/wheel/cmake/data/bin")
                else:
                    self.assertNotEqual(done.returncode, 0)
                    self.assertFalse(path.exists())

    def test_every_job_that_runs_cmake_installs_the_pin_first(self) -> None:
        blocks = _workflow_job_blocks("ci.yml")
        for job, first_use in self.FIRST_USE.items():
            with self.subTest(job=job):
                step = _uncommented("\n".join(_ci_step(blocks[job], self.STEP) or []))
                installed = job in ("quick_python", "python_tools")
                suffix = " installed" if installed else ""
                self.assertEqual(_inline_runs(step), ['run: bash -c "$NK_CMAKE_INSTALL" nk-cmake-install' + suffix])
                if installed:
                    deps = "Install Python tooling dependencies"
                    self.assertLess(_ci_step_index(blocks[job], deps), _ci_step_index(blocks[job], self.STEP))
                    command = "--force-reinstall --only-binary=cmake --require-hashes -r tools/requirements-lock.txt"
                    self.assertIn(command, "\n".join(_ci_step(blocks[job], deps) or []))
                self.assertNotIn("if:", step)
                self.assertNotIn("continue-on-error", step)
                self.assertLess(_ci_step_index(blocks[job], self.STEP), _ci_step_index(blocks[job], first_use))
        # A job that starts to run cmake itself needs the step too. This reads the workflow only, so it
        # cannot see a cmake that make, Gradle or a Python test starts.
        for job, block in blocks.items():
            if re.search(r"(?m)(^|[\s(;&|])cmake (-|\\$)", _uncommented("\n".join(block))):
                with self.subTest(runs_cmake=job):
                    self.assertIn(job, self.FIRST_USE)


class AptInstallHelperTests(unittest.TestCase):
    """The workflow's one apt helper (NK_APT_INSTALL), run as the steps run it, against stubs.

    On 2026-11-11 the hosted runners reached none of Canonical's hosts and every apt step
    failed: the lint job's format-portability step had no fallback at all, and the native
    job's fallback only reordered ubuntu.com hosts that were down too.
    """

    ALL_MIRRORS: ClassVar[list[str]]
    CANONICAL = ("http://azure.archive.ubuntu.com/", "http://archive.ubuntu.com/", "http://security.ubuntu.com/")

    @classmethod
    def setUpClass(cls) -> None:
        cls.ALL_MIRRORS = _workflow_env_value("ci.yml", "NK_APT_MIRRORS").split()

    def run_helper(self, *args: str, up: Sequence[str] = (), installed: str = "",
                   install_failures: int = 0, forbidden: str = "",
                   extra_sources: Mapping[str, str] | None = None, ubuntu_sources: bool = True,
                   ) -> tuple[subprocess.CompletedProcess[str], list[str], Path]:
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        holder = tempfile.TemporaryDirectory()
        self.addCleanup(holder.cleanup)
        scratch = Path(holder.name)
        root = scratch / "root"
        (root / "etc" / "apt" / "apt.conf.d").mkdir(parents=True)
        (root / "etc" / "apt" / "sources.list.d").mkdir()
        (root / "etc" / "os-release").write_text('NAME="Ubuntu"\nVERSION_CODENAME=noble\n', encoding="utf-8")
        # The hosted image's form, and a plain Canonical URI as another image would carry it.
        if ubuntu_sources:
            (root / "etc" / "apt" / "sources.list.d" / "ubuntu.sources").write_text(
                "Types: deb\nURIs: mirror+file:/etc/apt/apt-mirrors.txt\nSuites: noble noble-updates\n",
                encoding="utf-8")
            (root / "etc" / "apt" / "sources.list.d" / "plain.sources").write_text(
                "Types: deb\nURIs: http://azure.archive.ubuntu.com/ubuntu/\nSuites: noble\n"
                "Signed-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg\n\n"
                "Types: deb\nURIs: https://security.ubuntu.com/ubuntu\nSuites: noble-security\n"
                "Signed-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg\n", encoding="utf-8")
        for name, body in (extra_sources or {}).items():
            (root / "etc" / "apt" / "sources.list.d" / name).write_text(body, encoding="utf-8")
        self.sources_log = scratch / "sources-log"
        self.sources_log.write_text("", encoding="utf-8")
        stubs = scratch / "bin"
        stubs.mkdir()
        for name, body in _APT_STUBS.items():
            (stubs / name).write_bytes(body.encode("utf-8"))
            (stubs / name).chmod(0o755)
        log = scratch / "log"
        log.write_text("", encoding="utf-8")
        self.timeout_log = scratch / "timeout-log"
        self.timeout_log.write_text("", encoding="utf-8")
        env = {
            **os.environ,
            "NK_APT_INSTALL": _workflow_env_value("ci.yml", "NK_APT_INSTALL"),
            "NK_APT_MIRRORS": " ".join(self.ALL_MIRRORS),
            "NK_APT_ROOT": _bash_path(root),
            "NK_TEST_STUBS": _bash_path(stubs),
            "NK_TEST_LOG": _bash_path(log),
            "NK_TEST_COUNT": _bash_path(scratch / "count"),
            "NK_TEST_UP": " ".join(up),
            "NK_TEST_INSTALLED": installed,
            "NK_TEST_INSTALL_FAILURES": str(install_failures),
            "NK_TEST_TIMEOUT_LOG": _bash_path(self.timeout_log),
            "NK_TEST_DPKG_BROKEN": _bash_path(scratch / "dpkg-interrupted"),
            "NK_TEST_SOURCES_LOG": _bash_path(self.sources_log),
            "NK_TEST_FORBIDDEN": forbidden,
        }
        # The steps' own invocation, with the stubs first on PATH.
        wrapper = 'export PATH="$NK_TEST_STUBS:$PATH"; bash -c "$NK_APT_INSTALL" nk-apt-install "$@"'
        done = subprocess.run([bash, "-c", wrapper, "wrapper", *args], capture_output=True, text=True,
                              env=env, timeout=120, check=False)
        return done, log.read_text(encoding="utf-8").splitlines(), root

    def test_the_mirror_list_reaches_beyond_canonical(self) -> None:
        self.assertEqual(self.ALL_MIRRORS[:2], ["http://azure.archive.ubuntu.com/ubuntu/",
                                                "http://archive.ubuntu.com/ubuntu/"])
        others = [m for m in self.ALL_MIRRORS if not re.match(r"https?://([a-z.]+\.)?ubuntu\.com/", m)]
        self.assertGreaterEqual(len(others), 2, self.ALL_MIRRORS)

    def test_an_outage_of_every_canonical_host_installs_from_the_other_mirrors(self) -> None:
        others = [m for m in self.ALL_MIRRORS if not m.startswith(self.CANONICAL)]
        done, log, root = self.run_helper("--no-install-recommends", "libc6-dev-i386", up=others)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual([line.split()[0] for line in log if not line.startswith("curl ")],
                         ["update", "download", "install"])
        self.assertEqual(log[len(self.ALL_MIRRORS)].split()[1:], others)
        self.assertEqual(log[-1], "install -y --no-install-recommends libc6-dev-i386")
        self.assertEqual((root / "etc" / "apt" / "apt-mirrors.txt").read_text(encoding="utf-8").split(), others)
        mirror_list = f"mirror+file:{_bash_path(root)}/etc/apt/apt-mirrors.txt"
        plain = (root / "etc" / "apt" / "sources.list.d" / "plain.sources").read_text(encoding="utf-8")
        self.assertEqual(plain.count(f"URIs: {mirror_list}\n"), 2, plain)
        self.assertNotIn("ubuntu.com", plain)
        # The rewrite changes where the indexes come from, never the key that must sign them.
        self.assertEqual(plain.count("Signed-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg\n"), 2, plain)
        network = (root / "etc" / "apt" / "apt.conf.d" / "79-nk-apt-network").read_text(encoding="utf-8")
        self.assertIn('Acquire::Retries "5";', network)
        for mirror in self.ALL_MIRRORS:
            with self.subTest(probed=mirror):
                self.assertIn(f"curl {mirror}dists/noble/InRelease", log)
                if mirror not in others:
                    self.assertIn(f"{mirror} did not serve dists/noble/InRelease", done.stderr)

    def test_a_failing_source_outside_ubuntu_does_not_fail_the_install(self) -> None:
        # Failing before: on 2026-12-12 packages.microsoft.com, which the hosted image lists and no
        # package here comes from, answered 403 to the index update of all three attempts, and the
        # native job's install failed though every Ubuntu mirror answered.
        microsoft = "deb [arch=amd64,signed-by=/usr/share/keyrings/microsoft.gpg] https://packages.microsoft.com/ubuntu/24.04/prod noble main\n"
        done, log, root = self.run_helper("libc6-dev-i386", up=self.ALL_MIRRORS, forbidden="packages.microsoft.com",
                                          extra_sources={"microsoft-prod.list": microsoft})
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual([line.split()[0] for line in log if not line.startswith("curl ")],
                         ["update", "download", "install"])
        self.assertIn("not reading microsoft-prod.list, which names no Ubuntu mirror", done.stderr)
        # apt read the Ubuntu sources and nothing else, and the system's own files are as they were.
        self.assertEqual(self.sources_log.read_text(encoding="utf-8").split(),
                         ["sources", "plain.sources", "ubuntu.sources"])
        self.assertEqual((root / "etc" / "apt" / "sources.list.d" / "microsoft-prod.list").read_text(encoding="utf-8"),
                         microsoft)
        config = (root / "etc" / "apt" / "nk-apt-ubuntu-only" / "apt.conf").read_text(encoding="utf-8")
        self.assertRegex(config, r'Dir::Etc::SourceParts ".*/nk-apt-ubuntu-only/sources.list.d";')
        self.assertNotRegex(config, self._APT_TRUST_WEAKENERS)

    def test_an_image_with_no_ubuntu_source_fails_before_apt_runs(self) -> None:
        done, log, _root = self.run_helper("libc6-dev-i386", up=self.ALL_MIRRORS, ubuntu_sources=False)
        self.assertEqual(done.returncode, 1)
        self.assertIn("::error::nk-apt-install: no apt source names the Ubuntu mirror list", done.stderr)
        self.assertEqual([line for line in log if not line.startswith("curl ")], [])

    def test_no_mirror_answering_fails_before_apt_runs(self) -> None:
        done, log, _ = self.run_helper("libc6-dev-i386")
        self.assertEqual(done.returncode, 1)
        self.assertIn("::error::nk-apt-install: no Ubuntu mirror answered for noble", done.stderr)
        self.assertEqual([line for line in log if not line.startswith("curl ")], [])

    def test_a_failed_attempt_moves_the_head_mirror_to_the_end(self) -> None:
        done, log, _ = self.run_helper("libc6-dev-i386", up=self.ALL_MIRRORS, install_failures=1)
        self.assertEqual(done.returncode, 0, done.stderr)
        updates = [line.split()[1:] for line in log if line.startswith("update ")]
        self.assertEqual(updates, [self.ALL_MIRRORS, self.ALL_MIRRORS[1:] + self.ALL_MIRRORS[:1]])

    def test_an_install_killed_inside_dpkg_is_finished_before_the_retry(self) -> None:
        # Failing-before (audit 2026-11-17 F-e5b6b12f): the whole install ran under `timeout 480`,
        # so a slow configure step was killed with dpkg interrupted, and attempts 2 and 3 failed
        # at once on "dpkg was interrupted" whichever mirror they used.
        done, log, _ = self.run_helper("--no-install-recommends", "libc6-dev-i386", up=self.ALL_MIRRORS,
                                       install_failures=1)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertNotIn("dpkg was interrupted", done.stderr)
        phases = [line.split()[0] if not line.startswith("dpkg ") else line
                  for line in log if not line.startswith("curl ")]
        self.assertEqual(phases, ["update", "download", "install",
                                  "dpkg --configure -a", "update", "download", "install"])
        # Only the network phases may be killed: the index update and the download. The install
        # that unpacks and configures runs unbounded, under the job's own limit.
        timed = self.timeout_log.read_text(encoding="utf-8").splitlines()
        self.assertEqual(timed, 2 * ["apt-get update",
                                     "apt-get install -y --download-only --no-install-recommends libc6-dev-i386"])

    def test_no_text_still_bounds_the_install_itself(self) -> None:
        # Review of #2891: the 8 minutes bound only the --download-only run now, so a reader told
        # "8 for the install" expects a hung install to end there.
        for path in (ROOT / ".github" / "workflows" / "ci.yml", ROOT / "docs" / "CI.md"):
            with self.subTest(path=path.name):
                flat = " ".join(line.strip().lstrip("#").strip()
                                for line in path.read_text(encoding="utf-8").splitlines())
                self.assertNotIn("8 for the install", flat)

    def test_every_attempt_failing_fails_the_step(self) -> None:
        done, log, _ = self.run_helper("libc6-dev-i386", up=self.ALL_MIRRORS, install_failures=99)
        self.assertEqual(done.returncode, 1)
        self.assertEqual(sum(line.startswith("install ") for line in log), 3)
        self.assertIn("::error::nk-apt-install: installing libc6-dev-i386 failed on every attempt", done.stderr)

    def test_installed_packages_need_no_mirror(self) -> None:
        done, log, _ = self.run_helper("cmake", "git", installed="cmake git")
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(log, [])
        self.assertIn("already installed: cmake git", done.stdout)

    def test_only_missing_packages_are_installed(self) -> None:
        done, log, _ = self.run_helper("cmake", "libc6-dev-i386", up=self.ALL_MIRRORS, installed="cmake")
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(log[-1], "install -y libc6-dev-i386")

    def test_no_package_is_a_usage_error(self) -> None:
        done, log, _ = self.run_helper("--no-install-recommends", up=self.ALL_MIRRORS)
        self.assertEqual(done.returncode, 2)
        self.assertEqual(log, [])

    # Each way to switch off or bypass apt's signature check, on the command line, in an apt
    # configuration item or in a sources entry. apt reads `trusted` as a boolean (yes, true,
    # 1, on), so any value is refused, as is force-yes in either spelling.
    _APT_TRUST_WEAKENERS = re.compile(
        r"--allow-unauthenticated|--allow-insecure-repositories|--allow-downgrade-to-insecure-repositories"
        r"|force-yes|\btrusted\s*[=:]|AllowInsecure|AllowDowngradeToInsecure|AllowUnauthenticated",
        re.IGNORECASE)

    def test_no_workflow_weakens_apt_signature_checks(self) -> None:
        """docs/CI.md's "a mirror changes speed, not trust" holds only while every index must be signed."""
        for sample in ("apt-get install --allow-unauthenticated x", "apt-get update --allow-insecure-repositories",
                       "--allow-downgrade-to-insecure-repositories", "apt-get --force-yes install x",
                       "deb [trusted=yes] http://m/ubuntu noble main", "Trusted: yes",
                       "deb [ trusted=1 ] http://m/ubuntu noble main", "deb [arch=amd64 trusted=true] http://m/ x",
                       "Trusted: on", "-o APT::Get::force-yes=true",
                       'Acquire::AllowInsecureRepositories "true";', "-o APT::Get::AllowUnauthenticated=true",
                       'Acquire::AllowDowngradeToInsecureRepositories "1";'):
            with self.subTest(sample=sample):
                self.assertRegex(sample, self._APT_TRUST_WEAKENERS)
        files = sorted((ROOT / ".github").rglob("*.yml")) + sorted((ROOT / ".github").rglob("*.yaml"))
        self.assertIn(ROOT / ".github" / "workflows" / "ci.yml", files)
        for path in files:
            for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
                with self.subTest(file=path.relative_to(ROOT).as_posix(), line=number):
                    self.assertNotRegex(line, self._APT_TRUST_WEAKENERS)

    def test_every_package_install_goes_through_the_helper(self) -> None:
        """Both apt steps call the helper; no step runs apt-get itself."""
        text = _workflow_text("ci.yml")
        jobs = text[text.index("\njobs:\n"):]
        self.assertNotRegex(jobs, r"(?m)^\s*[^#\n]*\bapt-get\b")
        invocation = 'bash -c "$NK_APT_INSTALL" nk-apt-install'
        blocks = _ci_job_blocks()
        lint = _ci_step(blocks["quick_checks"], "Check 32-bit format specifier portability across portable core")
        native = _ci_step(blocks["native_tools"], "Install native test dependencies")
        assert lint is not None and native is not None
        lint_text, native_text = "\n".join(lint), "\n".join(native)
        self.assertIn(f"{invocation} --no-install-recommends libc6-dev-i386", lint_text)
        # The check runs after the install, in the same step, and the step can only fail.
        self.assertLess(lint_text.index(invocation), lint_text.index("python tools/format_portability_check.py"))
        self.assertIn("set -euo pipefail", lint_text)
        self.assertNotIn("continue-on-error", lint_text)
        self.assertIn(f'{invocation} "${{packages[@]}}"', native_text)
        self.assertIn('read -ra packages <<< "${NK_APT_PACKAGES:?}"', native_text)
        listed = "\n".join(_ci_step(blocks["native_tools"], "Key the native apt packages") or []).split()
        self.assertIn("build-essential", listed)
        self.assertIn("libc6-dev-i386", listed)
        self.assertIn("set -euo pipefail", native_text)

    # A line that runs apt itself, outside a comment: apt-get, or apt with an install or index command.
    _APT_RUN = re.compile(r"(?m)^[^#\n]*(\bapt-get\b|\bapt\s+(-\S+\s+)*(install|update|upgrade|full-upgrade)\b)")

    @staticmethod
    def _without_the_helper(text: str) -> str:
        """The file with the workflow-level NK_APT_INSTALL body taken out: that body is the one place that
        runs apt-get."""
        lines = text.splitlines()
        if "  NK_APT_INSTALL: |" not in lines:
            return text
        start = lines.index("  NK_APT_INSTALL: |")
        end = start + 1
        while end < len(lines) and (not lines[end].strip() or lines[end].startswith("    ")):
            end += 1
        return "\n".join(lines[:start] + lines[end:])

    def test_no_workflow_runs_apt_outside_the_helper(self) -> None:
        """#4590: the Linux candidate build in provenance-attestation.yml ran apt-get itself, so a slow or
        failing default mirror failed the release attestation where ci.yml moves on to another mirror. The
        check used to read ci.yml only; it now reads every workflow and action."""
        for sample in ("          sudo timeout 900 apt-get install -y --no-install-recommends \\",
                       "          sudo timeout 300 apt-get update",
                       "          sudo apt-get install -y --no-install-recommends minisign > /dev/null",
                       "          sudo apt install -y xvfb", "      run: sudo apt -qq update"):
            with self.subTest(sample=sample):
                self.assertRegex(sample, self._APT_RUN)
        for sample in ("          # apt-get update fails when any source fails", 'bash -c "$NK_APT_INSTALL" nk-apt-install x',
                       "| sudo tee /etc/apt/apt.conf.d/80-ci-apt-cache >/dev/null"):
            with self.subTest(sample=sample):
                self.assertNotRegex(sample, self._APT_RUN)
        files = sorted((ROOT / ".github").rglob("*.yml")) + sorted((ROOT / ".github").rglob("*.yaml"))
        self.assertIn(ROOT / ".github" / "workflows" / "provenance-attestation.yml", files)
        for path in files:
            with self.subTest(file=path.relative_to(ROOT).as_posix()):
                self.assertIsNone(self._APT_RUN.search(self._without_the_helper(path.read_text(encoding="utf-8"))))

    def test_every_workflow_that_calls_the_helper_carries_ci_yml_s_copy(self) -> None:
        """A second copy of the helper is ci.yml's, byte for byte, with the same mirror list, so a fix to
        one cannot leave the other behind."""
        invocation = 'bash -c "$NK_APT_INSTALL" nk-apt-install'
        callers = [path.name for path in sorted((ROOT / ".github" / "workflows").glob("*.yml"))
                   if invocation in _uncommented(path.read_text(encoding="utf-8"))]
        self.assertIn("ci.yml", callers)
        self.assertIn("provenance-attestation.yml", callers)
        for name in callers:
            for key in ("NK_APT_INSTALL", "NK_APT_MIRRORS"):
                with self.subTest(workflow=name, key=key):
                    self.assertEqual(_workflow_env_value(name, key), _workflow_env_value("ci.yml", key))

    def test_the_linux_candidate_build_installs_through_the_helper(self) -> None:
        """#4590: the release's Linux bundle installs its build packages the way ci.yml does."""
        job = _workflow_job_blocks("provenance-attestation.yml")["candidate_linux_binary_l2"]
        step = _ci_step(job, "Install the build tools and the desktop development packages")
        assert step is not None
        text = "\n".join(step)
        command = " ".join(line.strip().rstrip("\\").strip() for line in _uncommented(text).splitlines())
        self.assertIn('bash -c "$NK_APT_INSTALL" nk-apt-install --no-install-recommends build-essential cmake', command)
        # The packages that decide the SDL3 build's desktop backends (#4055) are all still named.
        for package in ("libwayland-dev", "libdecor-0-dev", "libpipewire-0.3-dev", "libpulse-dev", "libasound2-dev",
                        "libudev-dev", "libdbus-1-dev", "libibus-1.0-dev", "libxkbcommon-dev", "libvulkan-dev"):
            with self.subTest(package=package):
                self.assertIn(f" {package}", command)
        self.assertIn("set -euo pipefail", text)
        self.assertNotIn("continue-on-error", text)
        # The step's own limit, like the native install's in ci.yml, ends a hung unpack that the
        # helper's attempts do not bound.
        self.assertIn("timeout-minutes: 30", text)


def _assert_nightly_native_job(case: unittest.TestCase, block: list[str]) -> None:
    """The job runs when the native gates are routed on the nightly schedule or a manual run, and in no other run:
    not on a pull request or a landing batch, a merge group or a push to main."""
    condition = _job_if(block)
    routed = {"allow_substantive": "true", "run_native": "true"}
    for event in ("schedule", "workflow_dispatch", "pull_request", "merge_group", "push"):
        for outputs in (routed, routed | {"run_native": "false"}, routed | {"allow_substantive": "false"}):
            context = {"github": {"event_name": event, "event": {}},
                       "needs": {"classify": {"result": "success", "outputs": outputs},
                                 "guest_fixtures": {"result": "success"}}}
            with case.subTest(event=event, **outputs):
                case.assertEqual(_actions_eval(condition, context),
                                 event in ("schedule", "workflow_dispatch") and outputs == routed)


class Gcc16CanaryWiringTests(unittest.TestCase):
    """linux_gcc16 runs a released GCC 16 beside native_tools at night, fully pinned, and blocks nothing.

    It stays out of ci_required's needs until it is promoted (docs/CI.md, "GCC 16 canary"), and
    it has no continue-on-error, so a failure is red rather than reported green.
    """

    INSTALL_STEP = "Install GCC 16.2 and the native test dependencies from Fedora 45's GA repository"
    #: An exact name-version-release from Fedora 45: the dist tag, optionally with a rebuild suffix.
    PINNED = re.compile(r"^[A-Za-z0-9_+-]+-[0-9][A-Za-z0-9_.+]*-[0-9][A-Za-z0-9_.]*\.fc45(\.[0-9]+)?$")

    def setUp(self) -> None:
        self.blocks = _ci_job_blocks()
        self.block = self.blocks["linux_gcc16"]
        self.text = "\n".join(self.block)

    def _install_packages(self) -> list[str]:
        step = _ci_step(self.block, self.INSTALL_STEP)
        self.assertIsNotNone(step, "linux_gcc16 lost its install step")
        assert step is not None
        command = " ".join(line.strip().rstrip("\\") for line in step)
        self.assertIn("dnf -y --repo=fedora --setopt=install_weak_deps=False install ", command)
        tail = command.split(" install ", 1)[1]
        return tail.split(" ln -sf ", 1)[0].split()

    def test_runs_in_a_digest_pinned_container_on_a_hosted_runner(self) -> None:
        self.assertIn("    name: Linux GCC 16 canary", self.text)
        self.assertIn("    runs-on: ubuntu-26.04", self.text)
        self.assertNotIn("    container:", self.text)
        self.assertIn("run: &start_fedora |", self.text)
        self.assertIn("    permissions:\n      contents: read\n    needs:", self.text)
        self.assertNotIn("id-token", self.text)
        self.assertNotIn("secrets.", self.text)

    def test_the_container_has_an_init_that_reaps_orphans(self) -> None:
        # Without it PID 1 is `tail -f /dev/null`, and a killed grandchild stays a zombie that
        # test_posix_process's process-tree subtest still sees.
        self.assertIn("docker run --init --pull=never", self.text)
        self.assertIn("shell: docker exec fedora bash -eo pipefail {0}", self.text)
        self.assertIn("-e SR_SOURCE_COMMIT -e GITHUB_EVENT_NAME", self.text)

    def test_runs_only_on_the_nightly_schedule_and_a_manual_run(self) -> None:
        """It blocks nothing, so on a pull request it only held a runner (owner decision, 2026-12-28)."""
        self.assertIn("    needs: [classify]", self.text)
        _assert_nightly_native_job(self, self.block)

    def test_every_named_package_is_pinned_from_the_ga_repository_only(self) -> None:
        packages = self._install_packages()
        for name in ("gcc-16.2.1-", "libasan-16.2.1-", "libubsan-16.2.1-", "git-core-", "python3-",
                     "mesa-vulkan-drivers-"):
            with self.subTest(package=name):
                self.assertTrue(any(p.startswith(name) for p in packages))
        for package in packages:
            with self.subTest(package=package):
                self.assertRegex(package, self.PINNED)
        self.assertNotIn("updates", self.text)
        self.assertNotIn("--enablerepo", self.text)

    def test_the_build_identity_comes_from_the_checked_out_revision(self) -> None:
        # Root in the container cannot read the runner-owned checkout with git, so the display
        # smoke's flight step gets its build identity from the job, as on windows_runtime.
        self.assertIn("    env:\n      SR_SOURCE_COMMIT: ${{ github.sha }}\n    steps:", self.text)

    def test_git_is_installed_before_the_checkout(self) -> None:
        self.assertIn("git-core-", " ".join(self._install_packages()))
        self.assertLess(_ci_step_index(self.block, self.INSTALL_STEP),
                        _ci_step_index(self.block, "Check out repository"))

    def test_git_can_read_the_checkout_before_the_core_suite(self) -> None:
        # test_player_state's #511 git-clean check runs `git status` with HOME pointed at its own
        # temporary folder. Root cannot read the runner-owned checkout, so without a system-wide
        # safe.directory entry the check cannot run and the suite exits 77.
        name = "Let git read the runner-owned checkout"
        step = _ci_step(self.block, name)
        self.assertIsNotNone(step, "linux_gcc16 lost the safe.directory step")
        assert step is not None
        self.assertIn('run: git config --system --add safe.directory "$GITHUB_WORKSPACE"', "\n".join(step))
        self.assertLess(_ci_step_index(self.block, "Check out repository"), _ci_step_index(self.block, name))
        self.assertLess(_ci_step_index(self.block, name),
                        _ci_step_index(self.block, "Run native core test suite with GCC 16.2"))

    def test_runs_the_core_suite_and_the_headless_display_smoke(self) -> None:
        for name, command in (
            ("Run native core test suite with GCC 16.2", "run: make -j2 CC=gcc native-core-tests"),
            ("Run the headless display smoke with GCC 16.2", "run: make -j2 CC=gcc display-smoke-run"),
        ):
            with self.subTest(step=name):
                step = _ci_step(self.block, name)
                self.assertIsNotNone(step)
                assert step is not None
                self.assertEqual(_inline_runs("\n".join(step)), [command])

    def test_is_not_required_and_never_reports_a_failure_green(self) -> None:
        # Until it is promoted, ci_required neither needs nor reads it.
        required = "\n".join(self.blocks["ci_required"])
        needs = re.search(r"(?m)^    needs: \[(.*)\]$", required)
        self.assertIsNotNone(needs)
        assert needs is not None
        self.assertNotIn("linux_gcc16", [job.strip() for job in needs.group(1).split(",")])
        self.assertNotIn("linux_gcc16", required)
        self.assertNotIn("linux_gcc16", (ROOT / "tools" / "ci_required.py").read_text(encoding="utf-8"))
        self.assertNotIn("continue-on-error", self.text)

    def test_docs_describe_the_canary_and_its_promotion(self) -> None:
        section = _markdown_section((ROOT / "docs" / "CI.md").read_text(encoding="utf-8"),
                                    "### GCC 16 canary")
        for fact in ("`linux_gcc16`", "--repo=fedora", "`gcc-16.2.1-2.fc45.1`", "`--init`", "`SR_SOURCE_COMMIT`",
                     "The nightly run checks the default branch",
                     "system `safe.directory`", "Not required",
                     "no `continue-on-error`", "steps locally against the new digest", "from any event",
                     "conclusion, with none failed by the container", "libavutil/mem.c:272"):
            with self.subTest(fact=fact):
                self.assertIn(fact, section)


class LinuxArm64CanaryWiringTests(unittest.TestCase):
    """linux_arm64 runs the native core suite on a hosted AArch64 runner (#3444 stage 2) at night, in
    linux_gcc16's pinned container, and blocks nothing (docs/CI.md, "Linux arm64 canary")."""

    INSTALL_STEP = ("Install GCC 16.2 and the native test dependencies for arm64 from Fedora 45's GA "
                    "repository")
    CORE_STEP = "Run native core test suite on arm64"

    def setUp(self) -> None:
        self.blocks = _ci_job_blocks()
        self.block = self.blocks["linux_arm64"]
        self.text = "\n".join(self.block)
        self.gcc16 = "\n".join(self.blocks["linux_gcc16"])

    def _step_text(self, name: str) -> str:
        step = _ci_step(self.block, name)
        self.assertIsNotNone(step, f"linux_arm64 lost its step {name!r}")
        assert step is not None
        return "\n".join(step)

    def test_runs_on_a_hosted_arm64_runner_in_the_gcc16_container(self) -> None:
        self.assertIn("    name: Linux arm64 canary", self.text)
        self.assertIn("    runs-on: ubuntu-26.04-arm", self.text)
        self.assertNotIn("    container:", self.text)
        self.assertIn("run: *start_fedora", self.text)
        self.assertIn("shell: docker exec -e NK_PROFILE_ZERO_REQUIRED -e NK_PROFILE_ZERO_EXPECT_MACHINE "
                      "fedora bash -eo pipefail {0}", self.text)
        self.assertIn("    permissions:\n      contents: read\n    needs:", self.text)
        self.assertNotIn("id-token", self.text)
        self.assertNotIn("secrets.", self.text)

    def test_installs_exactly_the_gcc16_canary_packages(self) -> None:
        def packages(block: list[str], name: str) -> list[str]:
            step = _ci_step(block, name)
            assert step is not None
            command = " ".join(line.strip().rstrip("\\") for line in step)
            return command.split(" install ", 1)[1].split(" ln -sf ", 1)[0].split()
        self.assertEqual(packages(self.block, self.INSTALL_STEP),
                         packages(self.blocks["linux_gcc16"], Gcc16CanaryWiringTests.INSTALL_STEP))
        self.assertIn("dnf -y --repo=fedora --setopt=install_weak_deps=False install ",
                      self._step_text(self.INSTALL_STEP))
        self.assertNotIn("updates", self.text)
        self.assertNotIn("--enablerepo", self.text)

    def test_fails_unless_the_machine_is_aarch64(self) -> None:
        # The first command inside Fedora: a container that sees x86-64 never passes. An
        # emulated AArch64 process reports aarch64 too; the runs-on label selects the native runner.
        first = next(line.strip()[len("- name: "):] for line in self.block
                     if line.strip().startswith("- name: "))
        self.assertEqual(first, "Start Fedora 45")
        self.assertLess(_ci_step_index(self.block, first), _ci_step_index(self.block, self.INSTALL_STEP))
        run = self._step_text(self.INSTALL_STEP).split("run: |", 1)[1].strip().splitlines()
        self.assertEqual(run[0].strip(), 'test "$(uname -m)" = aarch64')

    def test_runs_only_on_the_nightly_schedule_and_a_manual_run(self) -> None:
        """It blocks nothing, so on a pull request it only held a runner (owner decision, 2026-12-28)."""
        self.assertIn("    needs: [classify, guest_fixtures]", self.block)
        self.assertIn("needs.guest_fixtures.result == 'success'", _job_if(self.block))
        _assert_nightly_native_job(self, self.block)

    def test_builds_and_runs_both_profile_zero_packages_on_arm64(self) -> None:
        fetch = "Fetch the profile-zero fixture built from source"
        install = "Install the locked Python tools for profile-zero"
        route = "Build and run the profile-zero production route on arm64"
        fixture = self._step_text(fetch)
        self.assertIn("uses: actions/download-artifact@", fixture)
        self.assertIn("name: profile-zero-fixture", fixture)
        self.assertIn("path: tests/fixtures/profile_zero/prebuilt", fixture)
        tools = self._step_text(install)
        self.assertIn('python -m venv "$RUNNER_TEMP/profile-zero-venv"', tools)
        self.assertIn('"$RUNNER_TEMP/profile-zero-venv/bin/python" -m pip install '
                      '--disable-pip-version-check --only-binary=:all: --require-hashes -r tools/requirements-lock.txt',
                      tools)
        step = self._step_text(route)
        self.assertIn('NK_PROFILE_ZERO_REQUIRED: "1"', step)
        self.assertIn("NK_PROFILE_ZERO_EXPECT_MACHINE: aarch64", step)
        self.assertEqual(_step_script(step).splitlines(), [
            'source "$RUNNER_TEMP/profile-zero-venv/bin/activate"', "make --no-print-directory CC=gcc profile-zero-e2e"])
        for name in (fetch, install, route):
            self.assertNotIn("        if:", self._step_text(name))
            if name != route:
                self.assertLess(_ci_step_index(self.block, name), _ci_step_index(self.block, route))

    def test_has_the_gcc16_build_identity_and_safe_directory(self) -> None:
        self.assertIn("    env:\n      SR_SOURCE_COMMIT: ${{ github.sha }}\n    steps:", self.text)
        name = "Let git read the runner-owned checkout"
        self.assertIn('run: git config --system --add safe.directory "$GITHUB_WORKSPACE"', self._step_text(name))
        self.assertLess(_ci_step_index(self.block, "Check out repository"), _ci_step_index(self.block, name))
        self.assertLess(_ci_step_index(self.block, name), _ci_step_index(self.block, self.CORE_STEP))

    def test_runs_the_core_suite_the_fpu_conversion_selftest_and_the_display_smoke(self) -> None:
        for name, command in (
            (self.CORE_STEP, "run: make -j2 CC=gcc native-core-tests"),
            ("Run the FPU conversion selftest on arm64", "run: make CC=gcc fp-convert-selftest"),
            ("Build and run the vendored FFmpeg H.264 media selftest on arm64",
             'run: make CC=gcc H264_FFMPEG=1 BUILD_ROOT="$RUNNER_TEMP/ffmpeg-h264-build" psmf-media-selftest'),
            ("Run the headless display smoke on arm64", "run: make -j2 CC=gcc display-smoke-run"),
        ):
            with self.subTest(step=name):
                self.assertEqual(_inline_runs(self._step_text(name)), [command])

    def test_the_core_suite_runs_the_asm_coroutine_switch_on_posix(self) -> None:
        # The reason for an arm64 runner: the core suite reaches sr_coro.c's AArch64 switch.
        selftests = (ROOT / "mk" / "selftests.mk").read_text(encoding="utf-8")
        self.assertRegex(selftests, r"(?m)^ifneq \(\$\(OS\),Windows_NT\)\nnative-core-tests: coro-selftest-asm$")

    def test_is_not_required_and_never_reports_a_failure_green(self) -> None:
        required = "\n".join(self.blocks["ci_required"])
        self.assertNotIn("linux_arm64", required)
        self.assertNotIn("linux_arm64", (ROOT / "tools" / "ci_required.py").read_text(encoding="utf-8"))
        self.assertNotIn("continue-on-error", self.text)

    def test_docs_describe_the_canary(self) -> None:
        section = _markdown_section((ROOT / "docs" / "CI.md").read_text(encoding="utf-8"),
                                    "### Linux arm64 canary")
        for fact in ("`linux_arm64`", "`ubuntu-26.04-arm`", "multi-architecture index", "`aarch64`",
                     "`coro-selftest-asm`", "`fp-convert-selftest`", "`profile-zero-e2e`", "Not required",
                     "`profile-zero-fixture`", "`NK_PROFILE_ZERO_EXPECT_MACHINE`",
                     "no `continue-on-error`", "#3444", "does not prove the run is native"):
            with self.subTest(fact=fact):
                self.assertIn(fact, section)


class WindowsVulkanWiringTests(unittest.TestCase):
    """windows_vulkan draws with Vulkan on Windows, on MSYS2's lavapipe, and blocks nothing (#5739)."""

    REGISTER = "Register the lavapipe Vulkan driver and the validation layer"
    DEVICE = "Check for lavapipe and run the launcher's drawing test on it"
    SELFTESTS = "Run the graphics selftests on lavapipe"
    DISPLAY = "Run the display smoke on lavapipe"
    WINDOW = "Show a built package in a Vulkan window"

    def setUp(self) -> None:
        self.blocks = _ci_job_blocks()
        self.block = self.blocks["windows_vulkan"]
        self.text = "\n".join(self.block)

    def _step_text(self, name: str) -> str:
        return "\n".join(_required(_ci_step(self.block, name), f"windows_vulkan lost its step {name!r}"))

    def test_is_nightly_hosted_and_read_by_no_gate(self) -> None:
        self.assertIn("    runs-on: windows-2025", self.text)
        self.assertIn("    permissions:\n      contents: read\n    needs: [classify]\n", self.text)
        for event, expected in (("schedule", True), ("workflow_dispatch", True), ("pull_request", False),
                                ("merge_group", False), ("push", False)):
            with self.subTest(event=event):
                context = {"github": {"event_name": event}, "needs": {"classify": {
                    "result": "success", "outputs": {"allow_substantive": "true", "run_windows": "true"}}}}
                self.assertEqual(bool(_actions_eval(_job_if(self.block), context)), expected)
        for name, block in self.blocks.items():
            if name != "windows_vulkan":
                self.assertNotIn("windows_vulkan", _uncommented("\n".join(block)), name)
        self.assertNotIn("windows_vulkan", (ROOT / "tools" / "ci_required.py").read_text(encoding="utf-8"))
        self.assertNotIn("continue-on-error", self.text)

    def test_installs_the_windows_jobs_packages_with_the_driver_and_the_layer(self) -> None:
        def packages(job: list[str]) -> set[str]:
            step = _required(_ci_step(job, "Set up MSYS2 UCRT64"), "no MSYS2 step")
            return {line.strip().removeprefix("mingw-w64-ucrt-x86_64-") for line in step
                    if line.strip().startswith("mingw-w64-ucrt-x86_64-")}
        runtime = self.blocks["windows_runtime"]
        self.assertEqual(packages(self.block),
                         (packages(runtime) - {"ccache"}) | {"mesa", "vulkan-validation-layers"})
        for name in ("Set up Windows CPython 3.15.3", "Pin the Windows Python toolchain (CPython 3.15.3)"):
            with self.subTest(step=name):
                self.assertEqual(_uncommented(self._step_text(name)).strip(), _uncommented("\n".join(
                    _required(_ci_step(runtime, name), f"windows_runtime has no {name!r}"))).strip())

    def test_the_driver_is_registered_where_an_elevated_process_finds_it(self) -> None:
        # The Vulkan loader ignores these variables in an elevated process, as a hosted runner's is:
        # a job that relied on one would find no driver.
        code = _uncommented(self.text)
        for variable in ("VK_DRIVER_FILES", "VK_ICD_FILENAMES", "VK_LAYER_PATH", "VK_ADD_DRIVER_FILES"):
            self.assertNotIn(variable, code)
        text = self._step_text(self.REGISTER)
        self.assertIn("driver=/ucrt64/share/vulkan/icd.d/lvp_icd.x86_64.json", text)
        self.assertIn("reg.exe add 'HKLM\\SOFTWARE\\Khronos\\Vulkan\\Drivers' "
                      "/v \"$driver\" /t REG_DWORD /d 0 /f", text)
        self.assertIn("reg.exe add 'HKLM\\SOFTWARE\\Khronos\\Vulkan\\ExplicitLayers' "
                      "/v \"$layer\" /t REG_DWORD /d 0 /f", text)
        self.assertLess(text.index("cygpath -w"), text.index("export MSYS2_ARG_CONV_EXCL='*'"))
        self.assertLess(text.index("export MSYS2_ARG_CONV_EXCL='*'"), text.index("reg.exe add"))

    def test_the_device_check_comes_first_and_every_skip_fails(self) -> None:
        order = [self.REGISTER, self.DEVICE, self.SELFTESTS, self.DISPLAY, self.WINDOW]
        indexes = [_ci_step_index(self.block, name) for name in order]
        self.assertEqual(indexes, sorted(indexes))
        device = self._step_text(self.DEVICE)
        self.assertIn("NK_UI_VK_REQUIRE=1 mingw32-make", device)
        self.assertIn("""grep -E '^nk_ui_vk: device "llvmpipe .*", validation layer on$'""", device)
        selftests = self._step_text(self.SELFTESTS)
        self.assertEqual(selftests.count("NK_UI_VK_REQUIRE=1 mingw32-make"), 2)
        self.assertIn("if grep '^SKIP ' \"$log\"; then", selftests)
        for name in order:
            self.assertNotIn("        if:", self._step_text(name), name)
            self.assertIn("          set -euo pipefail", self._step_text(name), name)

    def test_each_step_fails_on_a_skip_make_calls_green(self) -> None:
        # Each step's own script, with make replaced by the log it would print: make ends with 0 on a skip,
        # so only the step's check can fail it.
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        device = 'nk_ui_vk: device "llvmpipe (LLVM 21.1, 256 bits)", validation layer on\n'
        smoke = ("DISPLAY_SMOKE_VRAMDUMP status=PASS png_pixels=IDENTICAL pipeline_cache_exit=PASS\n",
                 "DISPLAY_SMOKE_CHEATS-WINDOWED status=PASS frames=6 gdi=PASS vulkan=PASS\n",
                 "DISPLAY_SMOKE_DISPLAY_REFUSAL status=PASS reads=8 exit=2\n")
        no_lavapipe = "the drawing test did not run on lavapipe with the validation layer"
        cases = (
            (self.DEVICE, device, ""),
            (self.DEVICE, "SKIP nk-ui-vk-selftest (no Vulkan device)\n", no_lavapipe),
            (self.DEVICE, device.replace("llvmpipe", "Another GPU"), no_lavapipe),
            (self.DEVICE, device.replace("layer on", "layer off"), no_lavapipe),
            (self.SELFTESTS, "PASS fsr1-selftest\n", ""),
            (self.SELFTESTS, "PASS fsr1-selftest\nSKIP fsr3-pass-selftest (exit 77)\n",
             "a graphics selftest skipped on lavapipe"),
            (self.DISPLAY, "".join(smoke), ""),
            *((self.DISPLAY, "".join(line for line in smoke if line != missing),
               f"no line '{missing.split(' ', 1)[0]} ") for missing in smoke),
        )
        stubs = ('mingw32-make() { cat "$NK_TEST_MAKE_LOG"; }\n'
                 'cygpath() { printf "%s\\n" "$2"; }\n'
                 "pwsh() { :; }\n")
        for name, log, message in cases:
            with self.subTest(step=name, log=log), tempfile.TemporaryDirectory(prefix="windows vulkan ") as tmp:
                make_log = Path(tmp) / "make.log"
                make_log.write_text(log, encoding="utf-8", newline="\n")
                script = stubs + _step_script(_named_step(self.text, name))
                done = subprocess.run(
                    [bash, "--noprofile", "--norc", "-e", "-c", script], capture_output=True, text=True, timeout=60,
                    env={**os.environ, "RUNNER_TEMP": _bash_path(tmp), "NK_TEST_MAKE_LOG": _bash_path(make_log)})
                self.assertEqual(done.returncode, 1 if message else 0, done.stdout + done.stderr)
                self.assertIn(message, done.stderr)

    def test_runs_every_selftest_that_honours_the_device_switch(self) -> None:
        # Failing when a new graphics selftest takes NK_UI_VK_REQUIRE and this job does not run it.
        makefiles = "".join((ROOT / "mk" / name).read_text(encoding="utf-8")
                            for name in ("native_ui_tests.mk", "selftests.mk"))
        targets = set(re.findall(r'echo "FAIL ([a-z0-9-]+) \([^"]*NK_UI_VK_REQUIRE=1', makefiles))
        self.assertEqual(len(targets), 7, targets)
        ran = self._step_text(self.DEVICE) + self._step_text(self.SELFTESTS)
        for target in sorted(targets):
            with self.subTest(target=target):
                self.assertRegex(ran, rf"(?<![\w-]){target}(?![\w-])")

    def test_the_display_smoke_needs_the_three_parts_that_draw_with_vulkan(self) -> None:
        text = self._step_text(self.DISPLAY)
        patterns = re.findall(r"^ +'(DISPLAY_SMOKE_[^']+)'", text, re.M)
        self.assertEqual(len(patterns), 3)
        passes = ("DISPLAY_SMOKE_VRAMDUMP status=PASS bounded_sidecars=1..8 first_present_vblank=1 "
                  "present_bytes=IDENTICAL png_pixels=IDENTICAL pipeline_cache_exit=PASS",
                  "DISPLAY_SMOKE_CHEATS-WINDOWED status=PASS frames=6 gdi=PASS vulkan=PASS",
                  "DISPLAY_SMOKE_DISPLAY_REFUSAL status=PASS reads=8 exit=2 event=display-unsupported guest_started=0")
        skips = (passes[0].replace("exit=PASS", "exit=SKIP"),
                 passes[1].replace("vulkan=PASS", "vulkan=NOT_RUN(no_vulkan_device_or_window)"),
                 "DISPLAY_SMOKE_DISPLAY_REFUSAL status=NOT_RUN reason=no_vulkan_device_or_window exit=0")
        for pattern, passed, skipped in zip(patterns, passes, skips, strict=True):
            with self.subTest(pattern=pattern):
                self.assertRegex(passed, "^" + pattern)
                self.assertNotRegex(skipped, "^" + pattern)

    def test_the_shown_window_must_be_the_vulkan_one(self) -> None:
        text = self._step_text(self.WINDOW)
        test = re.search(r"test_player_package_route\.TestPlayerPackageRoute\.(\w+)", text)
        self.assertIn('          NK_REQUIRE_VULKAN_WINDOW: "1"', text)
        self.assertIn("grep -qx 'OK'", text)
        source = (ROOT / "tools" / "test_player_package_route.py").read_text(encoding="utf-8")
        body = source.split(f"    def {_matched(test).group(1)}(self)", 1)[1].split("\n    def ", 1)[0]
        self.assertIn('os.environ.get("NK_REQUIRE_VULKAN_WINDOW") == "1"', body)
        self.assertIn('"BOOT_EVENT phase=window_ready backend=vulkan"', body)

    def test_docs_describe_the_job(self) -> None:
        section = _markdown_section((ROOT / "docs" / "CI.md").read_text(encoding="utf-8"),
                                    "### Windows drawing on lavapipe")
        for fact in ("`windows_vulkan`", "`mingw-w64-ucrt-x86_64-mesa`", "`VK_DRIVER_FILES`", "elevated",
                     "`NK_REQUIRE_VULKAN_WINDOW=1`", "Not required", "#5739"):
            with self.subTest(fact=fact):
                self.assertIn(fact, section)


class StaticAnalysisWiringTests(unittest.TestCase):
    """static_analysis lists what cppcheck and clang-tidy find, on a manual run only, and blocks nothing (#2575)."""

    LIST = "List how the project's own C sources are compiled"
    RUN = "Run cppcheck and clang-tidy"
    PLANTED = ("arrayIndexOutOfBounds", "clang-diagnostic-array-bounds", "clang-analyzer-unix.Malloc")

    def setUp(self) -> None:
        self.blocks = _ci_job_blocks()
        self.block = self.blocks["static_analysis"]
        self.text = "\n".join(self.block)

    def run_step(self, name: str, stubs: str, tmp: str, **variables: str) -> subprocess.CompletedProcess[str]:
        """Run a step's own script in bash, with stubs for the tools it calls."""
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        step = _required(_ci_step(self.block, name), f"static_analysis lost its step {name!r}")
        python = f'python() {{ "{_bash_path(Path(sys.executable))}" "$@"; }}\n'
        script = python + stubs + textwrap.dedent("\n".join(_run_bodies(step)))
        return subprocess.run([bash, "-c", script], cwd=ROOT, capture_output=True, text=True, timeout=60, check=False,
                              env={**os.environ, "RUNNER_TEMP": _bash_path(Path(tmp)), **variables})

    def test_runs_on_a_manual_run_only_and_no_gate_reads_it(self) -> None:
        self.assertIn("    runs-on: ubuntu-24.04\n    permissions:\n      contents: read\n    needs: [classify]\n", self.text)
        for event, expected in (("workflow_dispatch", True), ("schedule", False), ("pull_request", False),
                                ("merge_group", False), ("push", False)):
            with self.subTest(event=event):
                context = {"github": {"event_name": event}, "needs": {"classify": {
                    "result": "success", "outputs": {"allow_substantive": "true"}}}}
                self.assertEqual(bool(_actions_eval(_job_if(self.block), context)), expected)
        for name, block in self.blocks.items():
            if name != "static_analysis":
                self.assertNotIn("static_analysis", _uncommented("\n".join(block)), name)
        self.assertNotIn("static_analysis", (ROOT / "tools" / "ci_required.py").read_text(encoding="utf-8"))
        self.assertNotIn("continue-on-error", self.text)

    def test_docs_match_the_manual_and_nightly_routes(self) -> None:
        rows = (ROOT / "docs/CI.md").read_text(encoding="utf-8").splitlines()
        for event in ("Manual", "Nightly", "Merge-queue"):
            with self.subTest(event=event):
                row, = (line for line in rows if line.startswith(f"| {event} "))
                runs, skips = row.lower().split("|")[2:4]
                self.assertEqual("static analysis" in runs, event == "Manual")
                self.assertEqual("static analysis" in skips, event != "Manual")
                self.assertEqual("two linux canaries" in runs, event != "Merge-queue")
                self.assertEqual("two linux canaries" in skips, event == "Merge-queue")
        for path, prefix in (("CONTRIBUTING.md", "| Linux GCC 16 canary"), ("docs/PLATFORMS.md", "| Exists | Linux arm64")):
            with self.subTest(doc=path):
                row, = (line for line in (ROOT / path).read_text(encoding="utf-8").splitlines() if line.startswith(prefix))
                self.assertRegex(row.lower(), "nightly.*manual")

    def test_reads_the_projects_own_sources_and_a_planted_file(self) -> None:
        stubs = """
            cmake() {
              [[ " $* " == *" -DBUILD_PLAYER=ON "* ]] || return 1
              mkdir -p "$RUNNER_TEMP/analysis/cmake"
              printf '[%s]' "$LISTED" > "$RUNNER_TEMP/analysis/cmake/compile_commands.json"
            }
            make() {
              echo 'mkdir -p out'
              echo 'gcc -O0 -DSR_SDL3VK -c src/rt/sched.c -o out/sched.o'
              echo 'gcc -O0 -c src/core/nk_adhoc_net.c -o out/net.o'
              echo 'gcc -O0 -c src/ui/backend/nk_ui_vk.c -o out/vk.o'
              echo 'gcc -O2 -c src/rt/atrac3p/libavcodec/atrac.c -o out/atrac.o'
            }
        """
        files = ["src/core/nk_iso.c", "src/player/main.c", "src/ui/nk_ui.c", "third_party/stb/stb.c", "tests/native/t.c"]
        listed = [{"directory": str(ROOT), "file": name, "command": f"clang -c {name}"} for name in files]
        listed[2]["command"] = "clang -DNK_UI_WITH_SDL3 -c src/ui/nk_ui.c"
        tests = [{"directory": str(ROOT), "file": name, "command": f"clang -DSELFTEST -c {name}",
                  "output": f"CMakeFiles/{target}.dir/{name}.o"}
                 for target, name in (("test_nk_ui_core", files[2]), ("test_ui", "src/ui/test_only.c"))]
        for label, entries, own in (
            ("every folder", listed, [*files[:3], "src/rt/sched.c", "src/core/nk_adhoc_net.c",
                                      "src/ui/backend/nk_ui_vk.c", "planted.c"]),
            ("no launcher source", listed[:1] + listed[2:], None),
        ):
            with self.subTest(label), tempfile.TemporaryDirectory(prefix="static analysis ") as tmp:
                done = self.run_step(self.LIST, stubs, tmp, LISTED=json.dumps(tests + entries)[1:-1])
                self.assertEqual(done.returncode == 0, own is not None, done.stdout + done.stderr)
                if own is None:
                    self.assertIn("no compile command of src/player was found", done.stderr)
                    continue
                database = json.loads((Path(tmp) / "analysis/compile_commands.json").read_text(encoding="utf-8"))
                names = [Path(entry["file"]).name if "planted" in entry["file"] else entry["file"] for entry in database]
                self.assertEqual(names, own)
                self.assertEqual(database[2], listed[2])
                self.assertIn("-DSR_SDL3VK", database[3]["arguments"])
                self.assertIn("return cells[4]", (Path(tmp) / "analysis/planted.c").read_text(encoding="utf-8"))

    def test_findings_pass_and_a_missed_planted_defect_or_a_missing_tool_fails(self) -> None:
        stubs = """
            clang() { cat; }
            cppcheck() { [[ "$BROKEN" != cppcheck ]] || return 127; printf '%s\\n' "$CPPCHECK" >&2; return "$CPP_STATUS"; }
            run-clang-tidy() { [[ "$BROKEN" != clang-tidy ]] || return 127; printf '%s\\n' "$TIDY"; return "$TIDY_STATUS"; }
        """
        real = f"{ROOT}/src/core/nk_iso.c:7:3: warning: a finding of the project's own [uninitvar]"
        planted = {check: f"{ROOT}/planted.c:2:9: warning: planted [{check}]" for check in self.PLANTED}
        for label, missing, broken, status, passes in (
            ("findings and the planted defects", None, "", 0, True),
            ("cppcheck failed after reporting", None, "late", 17, False),
            ("run-clang-tidy reports a failed worker", None, "", 1, False),
            ("clang-tidy failed after reporting", None, "", 2, False),
            ("clang-tidy killed after reporting", None, "", 137, False),
            *((f"{check} is missed", check, "", 0, False) for check in self.PLANTED),
            ("no cppcheck", None, "cppcheck", 0, False),
            ("no clang-tidy", None, "clang-tidy", 0, False),
        ):
            with self.subTest(label), tempfile.TemporaryDirectory(prefix="static analysis ") as tmp:
                (Path(tmp) / "analysis").mkdir()
                lines = {check: line for check, line in planted.items() if check != missing}
                summary = Path(tmp) / "summary.md"
                done = self.run_step(
                    self.RUN, stubs, tmp, GITHUB_STEP_SUMMARY=_bash_path(summary), BROKEN=broken,
                    CPP_STATUS=str(status if broken == "late" else 0), TIDY_STATUS=str(0 if broken == "late" else status),
                    CPPCHECK="\n".join([real, *(line for check, line in lines.items() if check == self.PLANTED[0])]),
                    TIDY="\n".join(line for check, line in lines.items() if check != self.PLANTED[0]))
                self.assertEqual(done.returncode == 0, passes, done.stdout + done.stderr)
                if status or broken:
                    self.assertEqual(done.returncode, status or 127)
                if passes:
                    self.assertIn("### cppcheck: 1 findings", summary.read_text(encoding="utf-8"))
                    self.assertIn("| 1 | `uninitvar` |", summary.read_text(encoding="utf-8"))
                    self.assertIn("### clang-tidy: 0 findings", summary.read_text(encoding="utf-8"))
                elif missing:
                    self.assertIn(f"missed a planted defect: {missing}", done.stderr)

    def test_docs_describe_the_job(self) -> None:
        section = _markdown_section((ROOT / "docs" / "CI.md").read_text(encoding="utf-8"), "### Static analysis on request")
        for fact in ("`static_analysis`", "cppcheck", "clang-tidy", "manual run", "planted", "Not required", "#2575"):
            with self.subTest(fact=fact):
                self.assertIn(fact, section)


class MergeQueueTriggerWiringTests(unittest.TestCase):
    """``merge_group`` is additive: it adds a trigger and changes no existing event's behaviour."""

    def setUp(self) -> None:
        self.ci = _workflow_text("ci.yml")

    def test_ci_on_block_adds_schedule_and_merge_group_beside_existing_triggers(self) -> None:
        self.assertEqual(
            _on_block(self.ci),
            [
                "  pull_request:",
                "    types: [opened, synchronize, reopened, ready_for_review, converted_to_draft]",
                "  push:",
                "    branches: [main]",
                "  schedule:",
                '    - cron: "17 3 * * *"',
                "  workflow_dispatch:",
                "  merge_group:",
                "    types: [checks_requested]",
            ],
        )

    def _concurrency(self) -> tuple[str, str]:
        lines = self.ci.splitlines()
        start = lines.index("concurrency:")
        body = {}
        for line in lines[start + 1:]:
            if line and not line.startswith(" "):
                break
            match = re.match(r"^  (group|cancel-in-progress): (.*)$", line)
            if match:
                body[match.group(1)] = match.group(2)
        group = _matched(re.fullmatch(r"ci-\$\{\{ github\.workflow \}\}-\$\{\{(.*)\}\}", body["group"]))
        return group.group(1).strip(), body["cancel-in-progress"]

    def test_runs_on_main_never_cancel_each_other(self) -> None:
        """A landing must not cancel the nightly full-tier run, nor a schedule a push's main smoke."""
        expression, cancel = self._concurrency()
        self.assertEqual(cancel, "true")
        main_runs = [
            ("push", 101), ("push", 102), ("schedule", 103), ("workflow_dispatch", 104), ("merge_group", 105),
        ]
        groups = [
            _actions_value(expression, {"github": {"event_name": event, "ref": "refs/heads/main",
                                                   "run_id": run_id, "event": {}}})
            for event, run_id in main_runs
        ]
        self.assertEqual(len(set(groups)), len(groups), groups)
        # A pull request's runs still share one group, so a new head supersedes the old run.
        pull = [
            _actions_value(expression, {"github": {"event_name": "pull_request", "ref": "refs/pull/7/merge",
                                                   "run_id": run_id,
                                                   "event": {"pull_request": {"number": 7}}}})
            for run_id in (201, 202)
        ]
        self.assertEqual(pull[0], pull[1])
        # A run's own group cannot collide with a pull request number.
        collide = _actions_value(expression, {"github": {"event_name": "push", "run_id": 7, "event": {}}})
        self.assertNotEqual(collide, pull[0])

    def test_a_merge_group_runs_the_full_test_tier_like_a_manual_run(self) -> None:
        """The header promises a group the same complete matrix as a manual run, test tier included."""
        python_tools = "\n".join(_ci_job_blocks()["python_tools"])
        line = _matched(re.search(r"NK_TEST_TIER: \$\{\{(.*)\}\}", python_tools)).group(1)
        for event, tier in (("schedule", "full"), ("workflow_dispatch", "full"), ("merge_group", "full"),
                            ("pull_request", "pr"), ("push", "pr")):
            with self.subTest(event=event):
                self.assertEqual(_actions_value(line, {"github": {"event_name": event}}), tier)

    def test_event_conditions_only_select_the_export_and_python_tier(self) -> None:
        blocks = _ci_job_blocks()
        export = "\n".join(blocks["public_export"])
        python_tools = "\n".join(blocks["python_tools"])
        self.assertIn("github.event_name == 'workflow_dispatch'", export)
        self.assertIn("NK_TEST_TIER:", python_tools)
        self.assertIn("github.event_name == 'schedule'", python_tools)
        self.assertIn("github.event_name == 'workflow_dispatch'", python_tools)
        for job in ("classify", "hygiene", "guest_fixtures", "windows_runtime"):
            with self.subTest(job=job):
                # classify names the event once, to choose its runner (FirstJobPoolRoutingTests).
                self.assertEqual("\n".join(blocks[job]).count("github.event_name"), int(job == "classify"))
        # ci_required names the event once, and not to select anything: it hands GitHub's own event name
        # to the aggregate, which lets only a push count a suppressed gate as passed.
        required = [line.strip() for line in blocks["ci_required"] if "github.event_name" in line
                    and not line.lstrip().startswith("#")]
        self.assertEqual(required, ["EVENT_NAME: ${{ github.event_name }}"])
        # native_tools names the event only in its nightly steps' conditions: the repeat step
        # (#1846) and the host twin mutants.
        native_tools = "\n".join(blocks["native_tools"])
        self.assertEqual(native_tools.count("github.event_name"), len(_NIGHTLY_STEPS))
        nightly_parts = {_NIGHTLY_REPEAT_STEP: "translation", _GPU_TWIN_MUTANTS_STEP: "gpu",
                         _SLOW_SDL3_PYTHON_STEP: "routes", **dict.fromkeys(_PACKAGE_LEVEL_STEPS, "translation")}
        self.assertEqual(set(nightly_parts), _NIGHTLY_STEPS)
        for name, part in nightly_parts.items():
            with self.subTest(nightly=name):
                self.assertIn(f"if: matrix.part == '{part}'" + _NIGHTLY_ONLY_SUFFIX,
                              "\n".join(_ci_step(blocks["native_tools"], name) or []))

    def test_selftest_repeat_runs_in_the_nightly_only(self) -> None:
        """#1846: the repeat-until-failure step is on the schedule event alone, so pull requests,
        pushes, merge groups and manual runs keep the single run and their time is unchanged."""
        native_tools = _ci_job_blocks()["native_tools"]
        step = _ci_step(native_tools, _NIGHTLY_REPEAT_STEP)
        self.assertIsNotNone(step, "the nightly selftest repeat step was dropped")
        assert step is not None
        self.assertEqual(
            [line.strip() for line in step if line.strip().startswith("if:")],
            ["if: matrix.part == 'translation'" + _NIGHTLY_ONLY_SUFFIX],
        )
        self.assertNotIn("continue-on-error", "\n".join(step))
        # It reruns the binaries the single runs built, so it must follow both of them, and
        # those single runs stay unconditional on the event.
        singles = ("Build and run HLE thread selftest (links SDL3)", "Run Linux scheduler selftest matrix")
        for single in singles:
            self.assertLess(
                _ci_step_index(native_tools, single), _ci_step_index(native_tools, _NIGHTLY_REPEAT_STEP)
            )
            lines = _ci_step(native_tools, single)
            self.assertNotIn(
                "github.event_name",
                "\n".join(_required(lines, f"native step {single!r} is missing")),
            )
        # The Makefile target is bounded by one variable and reports the failing iteration.
        makefile = read_makefile(ROOT)
        self.assertIn("SELFTEST_REPEAT ?= 20", makefile)
        start = makefile.index("\nselftest-repeat:")
        exes = makefile[makefile.index("SELFTEST_REPEAT_EXES ="):start]
        self.assertIn("sched_selftest_", exes)
        self.assertIn("hle_thread_selftest.exe", exes)
        recipe = makefile[start:makefile.index("\n\n", start)]
        self.assertIn("FAILED on iteration $$i of $(SELFTEST_REPEAT)", recipe)

    def test_the_package_level_steps_compile_at_the_levels_a_package_uses(self) -> None:
        """#5732: every comparison of translated code with the interpreter ran at -O0, a level no player's
        game is built at. The steps' levels must follow the package's own."""
        from nk_core import package_cache
        steps = "\n".join(_PACKAGE_LEVEL_STEPS.values())
        self.assertEqual(re.findall(r"RECOMP_OPT=(\S+)", steps), [package_cache.PACKAGE_RECOMP_OPT])
        self.assertEqual(re.findall(r"RUNTIME_OPT=(\S+)", steps), [package_cache.PACKAGE_RUNTIME_OPT] * 2)
        makefile = read_makefile(ROOT)
        self.assertIn(f"\nCOSIM_OPT_LEVEL ?= {package_cache.PACKAGE_RECOMP_OPT}\n", makefile)
        self.assertIn("COSIM_DIR=$(BUILD_ROOT)/cosim-opt RECOMP_OPT=$(COSIM_OPT_LEVEL)", makefile)

    def test_scheduled_and_manual_events_force_full_matrix_and_full_python_tier(self) -> None:
        for event_name in ("schedule", "workflow_dispatch"):
            with self.subTest(event=event_name):
                result = ci_paths.classify(["docs/CI.md"], event_name=event_name)
                for key in (
                    "python_tools", "run_python", "run_native", "run_windows",
                    "run_markdown", "run_main_smoke", "allow_substantive",
                ):
                    self.assertEqual(result[key], "true", key)
                self.assertEqual(result["python_scope"], "all")
                self.assertEqual(result["python_num_shards"], str(ci_paths.PYTHON_SHARDS_FULL))

    def test_python_tools_skip_summary_counts_only_known_prefixes(self) -> None:
        output = "\n".join(
            (
                "test_a ... skipped 'NIGHTLY_TIER: slow case'",
                "test_b ... skipped 'WINDOWS_ONLY: mingw32-make unavailable'",
                "test_c ... skipped 'PRIVATE_INPUT: HST manifest absent'",
                "test_d ... skipped 'an unrelated optional compiler is missing'",
                "test_e ... skipped 'PRIVATE_INPUT: EBOOT absent'",
            )
        )
        self.assertEqual(
            ci_test_shards.skip_prefix_summary(output),
            "Python test skip prefixes: NIGHTLY_TIER=1 WINDOWS_ONLY=1 PRIVATE_INPUT=2 TOOLCHAIN_MISSING=0",
        )

    def test_ci_stays_read_only_and_publishes_nothing_on_any_event(self) -> None:
        self.assertIn("permissions:\n  contents: read\n", self.ci)
        for forbidden in ("contents: write", "refs/heads/main", "gh release", "git push",
                          "action-gh-release", "upload-release"):
            with self.subTest(forbidden=forbidden):
                self.assertNotIn(forbidden, self.ci)


class CiRun(NamedTuple):
    """One evaluated CI run: which jobs ran, and what each aggregate would say of it."""

    ran: set[str]
    outputs: dict[str, str]
    #: ``CI required`` ran and passed: the only thing that can make the Trusted CI verdict ``success``.
    green: bool
    #: What tools/ci_required.py says of this run's results, whether or not the workflow starts the job.
    aggregate: bool
    #: ``CI quick checks`` ran and passed.
    quick_green: bool
    #: The substantive jobs the changed paths route: those that run once ``allow_substantive`` is true.
    routed: set[str]


class CiRunHarness(unittest.TestCase):
    """Runs the classifier on a real event payload, evaluates every ci.yml job's ``if:`` against its
    outputs, then feeds the resulting job results to the two aggregates, as the workflow does."""

    #: Paths that route every substantive gate, so only the tier can skip one.
    PATHS = ["src/rt/driver.c", "tools/codegen.py", "docs/CI.md"]
    #: The jobs of every run, of a light run only, and of every run that is not light.
    QUICK = frozenset({"hygiene", "public_export"})
    LIGHT_ONLY = frozenset({"quick_checks", "ci_quick"})
    #: The light run's routed jobs, each with the classifier flag that routes it: they run on a
    #: light run whose paths route them, and on no other run.
    QUICK_ROUTED: ClassVar[dict[str, str]] = {
        "quick_c_compile": "run_quick_c", "quick_python": "run_python", "quick_player_ui": "run_quick_player_ui",
    }
    FULL_ONLY = frozenset({"ci_required"})
    #: coverage_upload is routed with the jobs whose reports it uploads (python_tools, c_coverage), and
    #: guest_fixtures with the jobs that download its fixtures (python_tools, windows_runtime).
    HEAVY = frozenset({"python_tools", "native_tools", "android_build",
                       "windows_runtime", "windows_installer", "coverage_upload", "guest_fixtures"})
    #: Routed like a heavy job, but only on the nightly schedule and a manual run, so it never holds
    #: back a pull request's or a landing batch's verdict, nor a runner from it (c_coverage, docs/CI.md
    #: "Coverage"; windows_vulkan, "Windows drawing on lavapipe"; the two canaries, "GCC 16 canary").
    NIGHTLY = frozenset({"c_coverage", "windows_vulkan", "linux_gcc16", "linux_arm64", "lite_3ds"})
    NIGHTLY_EVENTS = frozenset({"schedule", "workflow_dispatch"})
    #: Only a manual run starts it (docs/CI.md, "Static analysis on request").
    ON_REQUEST = frozenset({"static_analysis"})
    #: The same for a job that also waits for another job's files (docs/CI.md, "Android emulator smoke").
    NIGHTLY |= {"android_emulator"}
    LIGHT = QUICK | LIGHT_ONLY
    FULL = QUICK | FULL_ONLY
    JOBS = QUICK | LIGHT_ONLY | frozenset(QUICK_ROUTED) | FULL_ONLY | HEAVY | NIGHTLY | ON_REQUEST
    RESULT_KEYS = {
        "hygiene": "HYGIENE_RESULT", "public_export": "PUBLIC_EXPORT_RESULT",
        "guest_fixtures": "GUEST_FIXTURES_RESULT",
        "python_tools": "PYTHON_RESULT", "native_tools": "NATIVE_RESULT", "android_build": "ANDROID_RESULT",
        "windows_runtime": "WINDOWS_RESULT", "windows_installer": "INSTALLER_RESULT",
        "quick_checks": "QUICK_CHECKS_RESULT",
        "quick_c_compile": "QUICK_C_RESULT", "quick_python": "QUICK_PYTHON_RESULT",
        "quick_player_ui": "QUICK_PLAYER_UI_RESULT",
    }

    def _routed_quick(self, outputs: Mapping[str, str]) -> set[str]:
        """The routed quick jobs a light run with these classifier outputs starts."""
        if outputs["tier"] != "light":
            return set()
        return {job for job, flag in self.QUICK_ROUTED.items() if outputs[flag] == "true"}

    def _classify(self, event_name: str, event: Mapping[str, object], ref: str, switch: str = "",
                  paths: Sequence[str] | None = None) -> dict[str, str]:
        with tempfile.TemporaryDirectory() as scratch:
            event_path = Path(scratch) / "event.json"
            event_path.write_text(json.dumps(event), encoding="utf-8")
            output = Path(scratch) / "github_output"
            environment = {"GITHUB_REF": ref, "NK_CI_TIERS": switch, ci_paths.LABEL_TOKEN_VARIABLE: ""}
            with mock.patch.dict(os.environ, environment), mock.patch("sys.stdout"):
                self.assertEqual(ci_paths.main([
                    "--event-name", event_name, "--event-path", str(event_path),
                    "--github-output", str(output), "--files", *(self.PATHS if paths is None else paths),
                ]), 0)
            return dict(line.split("=", 1) for line in output.read_text(encoding="utf-8").splitlines())

    def _jobs_that_run(self, blocks: Mapping[str, list[str]], event_name: str, event: Mapping[str, object],
                       outputs: Mapping[str, str]) -> set[str]:
        needs: dict[str, object] = {"classify": {"result": "success", "outputs": dict(outputs)},
                                    "public_export": {"result": "success"}}
        context = {"github": {"event_name": event_name, "event": event}, "needs": needs}
        ran = {job for job in self.JOBS if _actions_eval(_job_if(blocks[job]), context)}
        # A job that reads another job's result (the installer reads windows_runtime's) is
        # settled once the results it needs are known.
        while True:
            needs.update({job: {"result": "success" if job in ran else "skipped"} for job in self.JOBS})
            settled = {job for job in self.JOBS if _actions_eval(_job_if(blocks[job]), context)}
            if settled == ran:
                return ran
            ran = settled

    def _environment(self, block: list[str], ran: set[str], outputs: Mapping[str, str], event_name: str
                     ) -> dict[str, str]:
        """An aggregate job's ``env:``, resolved as the workflow resolves it."""
        environment = {}
        for line in block:
            match = re.match(r"^ {6}([A-Z_]+): \$\{\{ (.+?) \}\}$", line)
            if not match:
                continue
            name, expression = match.groups()
            output = re.fullmatch(r"needs\.classify\.outputs\.([a-z_]+)", expression)
            result = re.fullmatch(r"needs\.([a-z_0-9]+)\.result", expression)
            if output:
                environment[name] = outputs[output.group(1)]
            elif result and result.group(1) == "classify":
                environment[name] = "success"
            elif result:
                self.assertIn(result.group(1), self.JOBS)
                environment[name] = "success" if result.group(1) in ran else "skipped"
            elif expression == "github.event_name":
                environment[name] = event_name
            else:
                self.fail(f"unreadable env line in an aggregate job: {line.strip()}")
        return environment

    #: Evaluated runs, by their inputs: several tests walk the same cases, and each costs a classifier run.
    _EVALUATED: ClassVar[dict[tuple[object, ...], CiRun]] = {}

    def _evaluate(self, event_name: str, event: Mapping[str, object], ref: str = "refs/pull/7/merge",
                  switch: str = "", paths: Sequence[str] | None = None) -> CiRun:
        key = (event_name, json.dumps(event, sort_keys=True), ref, switch, tuple(self.PATHS if paths is None else paths))
        if key not in self._EVALUATED:
            self._EVALUATED[key] = self._evaluate_uncached(event_name, event, ref, switch, paths)
        return self._EVALUATED[key]

    def _evaluate_uncached(self, event_name: str, event: Mapping[str, object], ref: str, switch: str,
                           paths: Sequence[str] | None) -> CiRun:
        outputs = self._classify(event_name, event, ref, switch, paths)
        blocks = _workflow_job_blocks("ci.yml")
        self.assertEqual(set(blocks) - {"classify"}, self.JOBS, "a ci.yml job is unclassified here")
        ran = self._jobs_that_run(blocks, event_name, event, outputs)
        routed = self._jobs_that_run(blocks, event_name, event, dict(outputs, allow_substantive="true")) & self.HEAVY
        required = self._environment(blocks["ci_required"], ran, outputs, event_name)
        for job, key in self.RESULT_KEYS.items():
            if job not in self.LIGHT_ONLY and job not in self.QUICK_ROUTED:
                self.assertIn(key, required, f"ci_required does not read {job}'s result")
        self.assertEqual((required["DRAFT"], required["TIER"], required["EVENT_NAME"]),
                         (outputs["draft"], outputs["tier"], event_name))
        aggregate = ci_required.evaluate_environment(required)
        quick = self._environment(blocks["ci_quick"], ran, outputs, event_name)
        return CiRun(ran, outputs, "ci_required" in ran and aggregate, aggregate,
                     "ci_quick" in ran and ci_required.quick_checks_pass(quick), routed)

    def _run(self, event_name: str, event: Mapping[str, object], ref: str = "refs/pull/7/merge", switch: str = ""
             ) -> tuple[set[str], dict[str, str], bool]:
        run = self._evaluate(event_name, event, ref, switch)
        return run.ran, run.outputs, run.green

    @staticmethod
    def _pull_request(action: str, draft: bool) -> dict[str, object]:
        return {"action": action, "pull_request": {"number": 7, "draft": draft, "base": {"sha": "a" * 40}}}

    def _profile_zero(self, outputs: dict[str, str]) -> bool:
        block = "\n".join(_workflow_job_blocks("ci.yml")["guest_fixtures"])
        expression = _matched(re.search(r"BUILD_PROFILE_ZERO: >-\s*\$\{\{(.*?)\}\}", block, re.S)).group(1)
        return _actions_eval(expression, {"needs": {"classify": {"outputs": outputs}}})


class WindowsRoutesFixtureTests(CiRunHarness):
    """Every run that starts the Windows job also builds the fixtures its parts download."""

    def test_the_fixtures_are_built_whenever_the_windows_routes_run(self) -> None:
        # Failing before: an installer-only change starts windows_runtime (run_installer) with
        # run_python and run_windows false, so public_export built neither the profile-zero nor
        # the homebrew fixtures, and the routes and smoke parts' downloads failed. The fixtures
        # are now built by guest_fixtures: the job runs, and so do its steps.
        event = {"action": "synchronize", "pull_request": {"number": 7, "draft": False,
                                                           "base": {"sha": "a" * 40}}}
        cases = (["assets/installer/nakagawa.iss"], ["assets/upstream/innosetup.lock.json"],
                 ["tools/build_installer.py"], ["LICENSE"], ["src/rt/driver.c"], ["docs/CI.md"])
        for paths in cases:
            with self.subTest(paths=paths):
                run = self._evaluate("pull_request", event, paths=paths)
                if "windows_runtime" in run.ran or "python_tools" in run.ran:
                    self.assertIn("guest_fixtures", run.ran)
                    self.assertTrue(self._profile_zero(run.outputs))
                # The fixture job runs only for a job that downloads its artifacts.
                if "guest_fixtures" in run.ran:
                    self.assertTrue({"windows_runtime", "python_tools"} & run.ran)
        installer = self._evaluate("pull_request", event, paths=["assets/installer/nakagawa.iss"])
        self.assertIn("windows_runtime", installer.ran)
        self.assertEqual(installer.outputs["run_windows"], "false")


class DraftLightCiWiringTests(CiRunHarness):
    """A Draft pull request runs only the quick CI jobs; with the tier switch unset every other event
    runs as before."""

    def test_a_draft_runs_only_the_quick_jobs_and_is_never_green(self) -> None:
        for action in ("opened", "synchronize", "reopened", "converted_to_draft"):
            with self.subTest(action=action):
                ran, outputs, green = self._run("pull_request", self._pull_request(action, True))
                self.assertEqual(ran, set(self.LIGHT) | self._routed_quick(outputs))
                self.assertEqual(self._routed_quick(outputs), {"quick_c_compile", "quick_python"})
                self.assertFalse(self._profile_zero(outputs))
                self.assertFalse(green, "a Draft's light run must never be green")

    def test_ready_for_review_runs_the_full_matrix(self) -> None:
        ran, outputs, green = self._run("pull_request", self._pull_request("ready_for_review", False))
        self.assertEqual(ran, set(self.FULL | self.HEAVY))
        self.assertTrue(self._profile_zero(outputs))
        self.assertTrue(green)

    def test_a_push_to_a_pull_request_that_is_not_a_draft_runs_the_full_matrix(self) -> None:
        for action in ("opened", "synchronize", "reopened"):
            with self.subTest(action=action):
                ran, _outputs, green = self._run("pull_request", self._pull_request(action, False))
                self.assertEqual(ran, set(self.FULL | self.HEAVY))
                self.assertTrue(green)

    def test_merge_group_schedule_and_dispatch_run_the_full_matrix(self) -> None:
        group = {"merge_group": {"base_sha": "a" * 40, "head_sha": "b" * 40}}
        for event_name, event in (("merge_group", group), ("schedule", {}), ("workflow_dispatch", {})):
            for switch in ("", "on"):
                with self.subTest(event=event_name, switch=switch):
                    ran, outputs, green = self._run(event_name, event, ref="refs/heads/main", switch=switch)
                    extra = self.NIGHTLY if event_name in self.NIGHTLY_EVENTS else frozenset()
                    if event_name == "workflow_dispatch":
                        extra |= self.ON_REQUEST
                    self.assertEqual(ran, set(self.FULL | self.HEAVY | extra))
                    self.assertEqual(outputs["run_main_smoke"], "true")
                    self.assertTrue(green)

    def test_a_push_to_main_keeps_its_smoke_only_policy(self) -> None:
        for switch in ("", "on"):
            with self.subTest(switch=switch):
                ran, outputs, green = self._run("push", {"before": "a" * 40}, ref="refs/heads/main", switch=switch)
                self.assertEqual(ran, set(self.FULL))
                self.assertEqual(outputs["run_main_smoke"], "true")
                self.assertTrue(green, "a main push skips the substantive jobs by policy and stays green")

    def test_heavy_jobs_are_skipped_through_the_classifier_alone(self) -> None:
        """One switch: every heavy job gates on allow_substantive, and none reads the draft flag itself."""
        blocks = _workflow_job_blocks("ci.yml")
        for job in sorted(self.HEAVY | self.NIGHTLY | self.ON_REQUEST):
            with self.subTest(job=job):
                self.assertIn("needs.classify.outputs.allow_substantive == 'true'", _job_if(blocks[job]))
                self.assertNotIn("draft", _job_if(blocks[job]))
                self.assertNotIn("tier", _job_if(blocks[job]))


def _tier_pull_request(*, draft: bool = False, head_ref: str = "fix/thing-20261109", fork: bool = False,
                       labels: tuple[str, ...] = (), action: str = "synchronize") -> dict[str, object]:
    """A pull-request payload with the fields the tier rule reads, shaped as GitHub sends them."""
    base_repo = {"full_name": "Jstar269/Nakagawa-Recomp", "fork": False}
    head_repo = {"full_name": "someone/Nakagawa-Recomp", "fork": True} if fork else dict(base_repo)
    return {
        "action": action,
        "pull_request": {
            "number": 7, "draft": draft,
            "head": {"ref": head_ref, "sha": "b" * 40, "repo": head_repo},
            "base": {"ref": "main", "sha": "a" * 40, "repo": base_repo},
            "labels": [{"name": name} for name in labels],
        },
    }


class TwoTierInvariantTests(CiRunHarness):
    """The two-tier invariant (docs/CI.md, "Quick and full checks"): a run that suppressed a substantive
    gate never turns ``CI required`` green.

    The Trusted CI verdict reports ``success`` only when ``CI required`` succeeded at the exact head
    (tools/test_ci_trust_verdict.py ``LightTierVerdictTests``), so this is what keeps a head that only had
    the quick checks from ever being mergeable. Three layers hold it, and each has its own test here or
    beside its code:

    1. the workflow does not start ``CI required`` on a light run
       (``test_ci_required_does_not_run_on_a_light_run``);
    2. tools/ci_required.py fails such a run if it is started anyway
       (``test_the_aggregate_alone_refuses_a_run_that_suppressed_a_gate``, and ``TierTests`` beside it);
    3. the classifier makes ``tier`` and ``allow_substantive`` from one value
       (tools/test_ci_paths.py ``TierRoutingTests``).

    ``test_ci_required_is_green_only_when_every_routed_gate_ran`` is the invariant itself, over the
    harness's model of a run: each job's real ``if:`` and job-level ``env:``, the real classifier, and
    each aggregate as its script's decision. It holds while any one layer does. The model's last step,
    that a job's result is its script's exit status, is pinned apart:
    ``test_each_aggregate_job_result_is_the_script_exit_status`` here and ``ProcessExitTests`` in
    tools/test_ci_required.py.
    """

    LABEL = ci_paths.FULL_TIER_LABEL
    PATH_SETS: ClassVar[dict[str, list[str]]] = {
        "everything": ["src/rt/driver.c", "tools/codegen.py", "docs/CI.md"],
        "python only": ["tools/codegen.py"],
        "native only": ["src/rt/driver.c"],
        # A document no tools module names, so it routes no substantive job: one a module names
        # (docs/CI.md) routes the Python suite (ci_paths._is_test_read_doc). The name is joined at
        # run time because writing it whole here would make this module name it.
        "docs only": ["docs/UNROUTED_DOCUMENT" + ".md"],
        "a CI definition": [".github/workflows/ci.yml"],
    }

    def _pull_request_cases(self) -> list[tuple[str, dict[str, object], str]]:
        cases = []
        for switch in ("", "on", "off"):
            for draft in (False, True):
                for fork in (False, True):
                    for head_ref in ("fix/thing-20261109", "batch/desk-20261109T2000Z", "carry/pr-9"):
                        for labels in ((), (self.LABEL,)):
                            name = f"switch={switch!r} draft={draft} fork={fork} head={head_ref} labels={labels}"
                            cases.append((name, _tier_pull_request(draft=draft, fork=fork, head_ref=head_ref,
                                                                   labels=labels), switch))
        # The payloads the older tests use: no head, no base repository, no labels.
        for switch in ("", "on"):
            for draft in (False, True):
                cases.append((f"bare payload switch={switch!r} draft={draft}",
                              self._pull_request("synchronize", draft), switch))
        return cases

    def test_ci_required_is_green_only_when_every_routed_gate_ran(self) -> None:
        """The invariant. For every pull-request run, and every other event but a push: if ``CI required``
        is green, every substantive job the changed paths route ran."""
        light = full = 0
        for name, event, switch in self._pull_request_cases():
            for paths_name, paths in self.PATH_SETS.items():
                with self.subTest(case=name, paths=paths_name):
                    run = self._evaluate("pull_request", event, switch=switch, paths=paths)
                    suppressed = run.routed - run.ran
                    if run.green:
                        self.assertEqual(suppressed, set(), "CI required is green over a gate that did not run")
                        self.assertEqual(run.outputs["tier"], "full")
                        full += 1
                    if suppressed or run.outputs["tier"] == "light":
                        self.assertFalse(run.green, "a run that suppressed a gate reported CI required green")
                        light += 1
                    # A light run suppresses whatever the paths route, and a full one nothing.
                    self.assertEqual(suppressed, run.routed if run.outputs["tier"] == "light" else set())
        self.assertGreater(light, 50, "the cases must include light runs")
        self.assertGreater(full, 50, "the cases must include full runs")
        others: tuple[tuple[str, dict[str, object]], ...] = (
            ("merge_group", {"merge_group": {"base_sha": "a" * 40, "head_sha": "b" * 40}}),
            ("schedule", {}), ("workflow_dispatch", {}),
        )
        for event_name, payload in others:
            for switch in ("", "on"):
                with self.subTest(event=event_name, switch=switch):
                    run = self._evaluate(event_name, payload, ref="refs/heads/main", switch=switch)
                    self.assertTrue(run.green)
                    self.assertEqual(run.routed - run.ran, set())

    def test_each_aggregate_job_result_is_the_script_exit_status(self) -> None:
        """The harness models each aggregate as its script over the job-level env; pin that model.

        A step that swallows the exit status (``|| true``, ``continue-on-error``), sets its own
        env over the job's, or runs something else would make the job green whatever the script
        decides, and nothing else here would notice. tools/test_ci_required.py
        ``ProcessExitTests`` checks that the script's exit status carries its decision.
        """
        blocks = _workflow_job_blocks("ci.yml")
        for job, command in (("ci_required", "python tools/ci_required.py"),
                             ("ci_quick", "python tools/ci_required.py --quick")):
            with self.subTest(job=job):
                block = [line for line in blocks[job] if line.strip() and not line.lstrip().startswith("#")]
                steps = block[block.index("    steps:") + 1:]
                header = block[:block.index("    steps:")]
                self.assertEqual([line for line in steps if line.startswith("      - ")],
                                 ["      - name: Check out repository", "      - name: Check the quick results"
                                  if job == "ci_quick" else "      - name: Check applicable gate results"])
                self.assertEqual(steps[-1], f"        run: {command}")
                self.assertEqual([line for line in steps if re.match(r"^ +run:", line)], [steps[-1]])
                self.assertEqual(
                    [line for line in steps if re.match(r"^ {8}(env|shell|if|continue-on-error|working-directory|"
                                                        r"timeout-minutes):", line)], [])
                self.assertEqual(
                    [line for line in header if re.match(r"^ {4}(continue-on-error|defaults|strategy):", line)], [])
        self.assertNotRegex(_workflow_text("ci.yml"), re.compile(r"^defaults:", re.M))

    def test_ci_required_does_not_run_on_a_light_run(self) -> None:
        """Layer 1: on a light run the job is skipped, and the quick aggregate reports instead."""
        seen = set()
        for name, event, switch in self._pull_request_cases():
            with self.subTest(case=name):
                run = self._evaluate("pull_request", event, switch=switch)
                tier = run.outputs["tier"]
                seen.add(tier)
                self.assertEqual("ci_required" in run.ran, tier == "full")
                self.assertEqual(self.LIGHT_ONLY <= run.ran, tier == "light")
                self.assertEqual(bool(self.LIGHT_ONLY & run.ran), tier == "light")
                self.assertEqual(run.ran, set(self.LIGHT) | self._routed_quick(run.outputs) if tier == "light"
                                 else set(self.FULL | self.HEAVY))
                self.assertEqual(run.quick_green, tier == "light")
                self.assertEqual(run.green, tier == "full")
                self.assertFalse(run.green and run.quick_green)
        self.assertEqual(seen, {"light", "full"})
        blocks = _workflow_job_blocks("ci.yml")
        self.assertEqual(_job_if(blocks["ci_required"]), "always() && needs.classify.outputs.tier != 'light'")
        self.assertEqual(_job_if(blocks["ci_quick"]), "always() && needs.classify.outputs.tier == 'light'")
        self.assertEqual(
            _job_if(blocks["quick_checks"]),
            "always() && needs.classify.result == 'success' && needs.classify.outputs.tier == 'light'",
        )

    def test_a_failed_classifier_still_runs_and_fails_ci_required(self) -> None:
        # No outputs at all: the tier is empty, which is not 'light', so the job runs; it then fails on the
        # classifier's result, and the quick aggregate does not run to say otherwise.
        blocks = _workflow_job_blocks("ci.yml")
        needs = {"classify": {"result": "failure", "outputs": {}}}
        context = {"github": {"event_name": "pull_request"}, "needs": needs}
        self.assertTrue(_actions_eval(_job_if(blocks["ci_required"]), context))
        self.assertFalse(_actions_eval(_job_if(blocks["ci_quick"]), context))
        self.assertFalse(_actions_eval(_job_if(blocks["quick_checks"]), context))
        environment = self._environment(blocks["ci_required"], set(), {
            "run_markdown": "", "run_main_smoke": "", "run_python": "", "run_native": "", "run_windows": "",
            "run_installer": "", "run_release_prereqs": "", "allow_substantive": "", "draft": "", "tier": "",
        }, "pull_request")
        self.assertFalse(ci_required.evaluate_environment(dict(environment, CLASSIFY_RESULT="failure")))
        self.assertFalse(ci_required.evaluate_environment(environment))

    def test_the_aggregate_alone_refuses_a_run_that_suppressed_a_gate(self) -> None:
        """Layer 2: whatever the workflow's conditions, tools/ci_required.py fails a pull-request run in
        which a routed gate did not run, and any light run."""
        refused = 0
        for name, event, switch in self._pull_request_cases():
            for paths_name, paths in self.PATH_SETS.items():
                with self.subTest(case=name, paths=paths_name):
                    run = self._evaluate("pull_request", event, switch=switch, paths=paths)
                    if run.outputs["tier"] == "light" or run.routed - run.ran:
                        self.assertFalse(run.aggregate)
                        refused += 1
                    else:
                        self.assertTrue(run.aggregate)
        self.assertGreater(refused, 50)
        required = "\n".join(_workflow_job_blocks("ci.yml")["ci_required"])
        self.assertIn("      TIER: ${{ needs.classify.outputs.tier }}", required)
        self.assertIn("      EVENT_NAME: ${{ github.event_name }}", required)

    def test_ci_required_fails_unless_a_routed_fixture_job_succeeded(self) -> None:
        """guest_fixtures in both tiers: on a full run that routes it, a failed, cancelled or skipped
        fixture job fails CI required; skipped by its own condition it passes; on a light run it does
        not run, and the quick aggregate does not read it."""
        blocks = _workflow_job_blocks("ci.yml")
        checked = 0
        for paths_name, paths in self.PATH_SETS.items():
            with self.subTest(paths=paths_name):
                run = self._evaluate("pull_request", _tier_pull_request(), paths=paths)
                self.assertEqual(run.outputs["tier"], "full")
                required = self._environment(blocks["ci_required"], run.ran, run.outputs, "pull_request")
                self.assertTrue(run.green)
                if "guest_fixtures" not in run.routed:
                    # Rightly skipped: no job that downloads a fixture is routed.
                    self.assertNotIn("guest_fixtures", run.ran)
                    self.assertFalse({"python_tools", "windows_runtime"} & run.ran)
                    self.assertEqual(required["GUEST_FIXTURES_RESULT"], "skipped")
                    continue
                self.assertIn("guest_fixtures", run.ran)
                self.assertEqual(required["GUEST_FIXTURES_RESULT"], "success")
                for outcome in ("failure", "cancelled", "skipped"):
                    with self.subTest(paths=paths_name, outcome=outcome):
                        self.assertFalse(ci_required.evaluate_environment(dict(required,
                                                                              GUEST_FIXTURES_RESULT=outcome)))
                        checked += 1
        self.assertGreaterEqual(checked, 3 * 3, "the path sets must route the fixture job more than once")
        quiet = self._evaluate("pull_request", _tier_pull_request(), paths=self.PATH_SETS["docs only"])
        self.assertNotIn("guest_fixtures", quiet.routed | quiet.ran)
        self.assertTrue(quiet.green)
        # A light run: the job is routed by the paths, skipped by the tier, and neither aggregate is
        # fooled. CI quick checks passes without it; CI required would refuse the run.
        light = self._evaluate("pull_request", _tier_pull_request(), switch="on")
        self.assertEqual(light.outputs["tier"], "light")
        self.assertIn("guest_fixtures", light.routed)
        self.assertNotIn("guest_fixtures", light.ran)
        self.assertTrue(light.quick_green)
        self.assertFalse(light.aggregate)
        self.assertNotIn("guest_fixtures", "\n".join(blocks["ci_quick"]))
        # A push to main suppresses it with the other substantive jobs and stays green.
        push = self._evaluate("push", {"before": "a" * 40}, ref="refs/heads/main")
        self.assertNotIn("guest_fixtures", push.ran)
        self.assertTrue(push.green)

    def test_a_light_run_of_a_change_that_routes_nothing_is_light_all_the_same(self) -> None:
        # Documentation only: no substantive job is routed, and still the run is light, CI required does
        # not run, and the aggregate would refuse it. "Light" is a property of the run, not of its paths.
        run = self._evaluate("pull_request", _tier_pull_request(), switch="on", paths=self.PATH_SETS["docs only"])
        self.assertEqual((run.outputs["tier"], run.outputs["docs_only"], run.routed), ("light", "true", set()))
        self.assertEqual(run.ran, set(self.LIGHT))
        self.assertFalse(run.green)
        self.assertFalse(run.aggregate)
        self.assertTrue(run.quick_green)

    def test_the_label_and_the_outside_code_rules_give_the_full_run(self) -> None:
        for name, event in (
            ("label", _tier_pull_request(labels=(self.LABEL,))),
            ("batch", _tier_pull_request(head_ref="batch/desk-20261109T2000Z")),
            ("fork", _tier_pull_request(fork=True)),
            ("carry", _tier_pull_request(head_ref="carry/pr-9")),
        ):
            with self.subTest(case=name):
                run = self._evaluate("pull_request", event, switch="on")
                self.assertEqual(run.ran, set(self.FULL | self.HEAVY))
                self.assertTrue(run.green)
                self.assertTrue(self._profile_zero(run.outputs))
        light = self._evaluate("pull_request", _tier_pull_request(), switch="on")
        self.assertEqual(light.ran, set(self.LIGHT) | self._routed_quick(light.outputs))
        self.assertFalse(self._profile_zero(light.outputs))

    def test_the_tiers_are_inert_until_the_switch_is_on(self) -> None:
        for switch in ("", "off", "landing"):
            with self.subTest(switch=switch):
                run = self._evaluate("pull_request", _tier_pull_request(), switch=switch)
                self.assertEqual(run.ran, set(self.FULL | self.HEAVY))
                self.assertTrue(run.green)

    def test_classify_reads_the_switch_and_the_label_with_a_read_only_token(self) -> None:
        classify = _workflow_job_blocks("ci.yml")["classify"]
        text = "\n".join(classify)
        self.assertIn("          NK_CI_TIERS: ${{ vars.NK_CI_TIERS }}", text)
        self.assertIn(f"          {ci_paths.LABEL_TOKEN_VARIABLE}: ${{{{ github.token }}}}", text)
        self.assertIn("      tier: ${{ steps.paths.outputs.tier }}", text)
        start = classify.index("    permissions:")
        granted = []
        for line in classify[start + 1:]:
            if not line.startswith("      "):
                break
            granted.append(line.strip())
        self.assertEqual(granted, ["actions: read", "contents: read", "pull-requests: read"])
        self.assertIn(f"          {ci_paths.RUN_TOKEN_VARIABLE}: ${{{{ github.token }}}}", text)
        # The token and the variable go to the classify step alone.
        ci = _workflow_text("ci.yml")
        self.assertEqual(ci.count("vars.NK_CI_TIERS"), 1)
        self.assertEqual(ci.count(ci_paths.LABEL_TOKEN_VARIABLE), 1)
        self.assertEqual(ci.count(ci_paths.RUN_TOKEN_VARIABLE), 1)

    def test_no_label_event_starts_ci(self) -> None:
        # GitHub cannot filter pull_request events by label name: `labeled` would start a run for every
        # label on every pull request and cancel the one in progress. The classifier reads the label live.
        types = _matched(re.search(r"^  pull_request:\n    types: \[([^\]]*)\]$", _workflow_text("ci.yml"), re.M))
        self.assertEqual({item.strip() for item in types.group(1).split(",")},
                         {"opened", "synchronize", "reopened", "ready_for_review", "converted_to_draft"})

    def test_the_aggregates_carry_the_names_the_verifier_reads(self) -> None:
        blocks = _workflow_job_blocks("ci.yml")
        verifier = (ROOT / "tools" / "ci_trust_verdict.py").read_text(encoding="utf-8")
        for job, constant in (("ci_required", "FULL_AGGREGATE"), ("ci_quick", "QUICK_AGGREGATE")):
            with self.subTest(job=job):
                name = _matched(re.search(r"^    name: (.+)$", "\n".join(blocks[job]), re.M)).group(1)
                self.assertIn(f'{constant} = "{name}"', verifier)
        self.assertEqual(_matched(re.search(r"^    name: (.+)$", "\n".join(blocks["ci_quick"]), re.M)).group(1),
                         "CI quick checks")
        self.assertIn("run: python tools/ci_required.py --quick", "\n".join(blocks["ci_quick"]))
        self.assertIn("    needs: [classify, hygiene, public_export, quick_checks, quick_c_compile, quick_python, "
                      "quick_player_ui]", blocks["ci_quick"])

    def test_quick_checks_runs_what_a_light_run_would_otherwise_hide(self) -> None:
        block = _workflow_job_blocks("ci.yml")["quick_checks"]
        text = "\n".join(block)
        for command in (
            "sed '/^cmake==/,/^$/d' tools/requirements-lock.txt > \"$RUNNER_TEMP/tools.txt\"",
            'python -m pip install --disable-pip-version-check --require-hashes -r "$RUNNER_TEMP/tools.txt"',
            "python -m unittest tools.test_lint_docs",
            "python -m unittest tools.test_readme_images",
            "python tools/format_portability_check.py",
            'python tools/regen_all.py --check --base "${BASE_SHA}"',
            "python tools/mypy_baseline.py --scope issue-1391",
            "python tools/mypy_baseline.py",
        ):
            with self.subTest(command=command):
                self.assertTrue(any(line.strip().removeprefix("run: ") == command for line in block), command)
        self.assertIn("    runs-on: ubuntu-24.04", block)
        self.assertIn("libc6-dev-i386", text)
        self.assertNotIn("continue-on-error", text)
        # The provenance step of regen_all needs the history and the event's exact base.
        self.assertIn("          fetch-depth: 0", block)
        self.assertIn("          BASE_SHA: ${{ github.event.pull_request.base.sha }}", block)

    def test_the_two_mypy_steps_are_the_same(self) -> None:
        """A pin or a command changed in one must change in the other: both run the tools mypy baseline."""
        blocks = _workflow_job_blocks("ci.yml")
        bodies = []
        for job in ("python_tools", "quick_checks"):
            step = _ci_step(blocks[job], "Enforce tools mypy baseline")
            self.assertIsNotNone(step, job)
            assert step is not None
            start = next(index for index, line in enumerate(step) if line.strip() == "run: |")
            bodies.append([line.strip() for line in step[start:] if line.strip()])
        self.assertEqual(bodies[0], bodies[1])
        self.assertIn("python tools/mypy_baseline.py --scope issue-1391", bodies[0])
        self.assertIn("python tools/mypy_baseline.py", bodies[0])


class QuickTierJobTests(CiRunHarness):
    """The quick tier's routed jobs (docs/CI.md, "Quick and full checks"): each runs on a light run
    only when its flag routes it, holds the quick verdict until it succeeds, and repeats the full
    tier's own commands for what it checks, so it can only report earlier what the full tier
    reports at landing."""

    ROUTES: ClassVar[dict[str, set[str]]] = {
        "src/rt/driver.c": {"quick_c_compile", "quick_python"},
        "tests/native/test_update_check.c": {"quick_c_compile", "quick_python"},
        "src/player/player_state.c": {"quick_c_compile", "quick_python", "quick_player_ui"},
        "tests/native/test_player_screens.c": {"quick_c_compile", "quick_python", "quick_player_ui"},
        "tools/codegen.py": {"quick_python"},
        "CMakeLists.txt": {"quick_c_compile", "quick_python"},
        # A document no tools module names: no quick job, so a documentation change adds no runner.
        "docs/UNROUTED_DOCUMENT" + ".md": set(),
    }
    SETUP_STEPS = (
        "Check out repository",
        "Set up Python",
        "Key the native apt packages",
        "Restore the native apt package cache",
        "Install native test dependencies",
        "Install the pinned CMake",
        "Key the pinned SDL3 install",
        "Restore the pinned SDL3 install",
        "Build pinned SDL3 for headless Linux runtime",
        "Install the pinned SDL3 into the Linux prefix",
        "Key the pinned SDL3_ttf install",
        "Restore the pinned SDL3_ttf install",
        "Build pinned SDL3_ttf with vendored FreeType and HarfBuzz",
        "Install and verify pinned SDL3_ttf and shaping libraries",
    )
    LIMITS: ClassVar[dict[str, int]] = {"quick_c_compile": 30, "quick_python": 25, "quick_player_ui": 30}

    def setUp(self) -> None:
        self.blocks = _workflow_job_blocks("ci.yml")

    def test_each_routed_job_runs_on_a_light_run_whose_paths_route_it(self) -> None:
        for path, expected in self.ROUTES.items():
            with self.subTest(path=path):
                light = self._evaluate("pull_request", _tier_pull_request(), switch="on", paths=[path])
                self.assertEqual(light.outputs["tier"], "light")
                self.assertEqual(light.ran & set(self.QUICK_ROUTED), expected)
                self.assertTrue(light.quick_green)
                full = self._evaluate("pull_request", _tier_pull_request(), switch="", paths=[path])
                self.assertEqual(full.outputs["tier"], "full")
                self.assertEqual(full.ran & set(self.QUICK_ROUTED), set(), "a full run starts no quick job")
        for event_name, payload in (("merge_group", {"merge_group": {"base_sha": "a" * 40, "head_sha": "b" * 40}}),
                                    ("schedule", {}), ("workflow_dispatch", {}), ("push", {"before": "a" * 40})):
            with self.subTest(event=event_name):
                run = self._evaluate(event_name, payload, ref="refs/heads/main")
                self.assertEqual(run.ran & set(self.QUICK_ROUTED), set())

    def test_a_routed_job_that_did_not_succeed_holds_the_quick_verdict(self) -> None:
        light = self._evaluate("pull_request", _tier_pull_request(), switch="on",
                               paths=["src/player/player_state.c"])
        quick = self._environment(self.blocks["ci_quick"], light.ran, light.outputs, "pull_request")
        self.assertTrue(ci_required.quick_checks_pass(quick))
        for job in sorted(self.QUICK_ROUTED):
            for result in ("failure", "cancelled", "skipped"):
                with self.subTest(job=job, result=result):
                    self.assertFalse(ci_required.quick_checks_pass(dict(quick, **{self.RESULT_KEYS[job]: result})))
        # The aggregate waits for every routed job and reads each one's result and flag.
        block = "\n".join(self.blocks["ci_quick"])
        for job, flag in self.QUICK_ROUTED.items():
            with self.subTest(job=job):
                self.assertIn(f"      {self.RESULT_KEYS[job]}: ${{{{ needs.{job}.result }}}}", block)
                self.assertIn(f"      {flag.upper()}: ${{{{ needs.classify.outputs.{flag} }}}}", block)
        outputs = "\n".join(self.blocks["classify"])
        for flag in ("run_quick_c", "run_quick_player_ui"):
            self.assertIn(f"      {flag}: ${{{{ steps.paths.outputs.{flag} }}}}", outputs)

    def test_each_routed_job_is_a_read_only_hosted_job_with_its_own_limit(self) -> None:
        for job, flag in self.QUICK_ROUTED.items():
            with self.subTest(job=job):
                block = self.blocks[job]
                text = "\n".join(block)
                self.assertEqual(_job_if(block), "always() && needs.classify.result == 'success' && "
                                 f"needs.classify.outputs.tier == 'light' && needs.classify.outputs.{flag} == 'true'")
                runner = "ubuntu-26.04" if job == "quick_python" else "ubuntu-24.04"
                self.assertIn(f"    runs-on: {runner}", block)
                self.assertIn("    permissions:\n      contents: read\n    needs: [classify]", text)
                self.assertIn(f"    timeout-minutes: {self.LIMITS[job]}", block)
                for word in ("secrets.", "id-token", "continue-on-error", "linux_runner", "pull_request_target"):
                    self.assertNotIn(word, text)

    def test_the_native_quick_jobs_repeat_native_tools_setup_byte_for_byte(self) -> None:
        native = self.blocks["native_tools"]
        for job in ("quick_c_compile", "quick_player_ui"):
            for name in self.SETUP_STEPS:
                with self.subTest(job=job, step=name):
                    ours = _ci_step(self.blocks[job], name)
                    self.assertIsNotNone(ours, f"{job} lost the setup step {name!r}")
                    self.assertEqual(_uncommented("\n".join(ours or [])).rstrip(),
                                     _uncommented("\n".join(_ci_step(native, name) or [])).rstrip())

    def test_the_c_compile_builds_the_full_tiers_two_cmake_configurations(self) -> None:
        native = self.blocks["native_tools"]

        def configure(step: list[str] | None) -> list[str]:
            # Each `cmake -S` command with its continuation lines, as one line.
            folded = _folded_run(step or [])
            return [part.strip() for part in re.findall(r"cmake -S [^\n]*?(?=\s+cmake --build)", folded, re.S)]

        full = configure(_ci_step(native, "Configure, build, and test CMake Linux player")) + configure(
            _ci_step(native, "Build the CMake Linux Release configuration"))
        quick = configure(_ci_step(self.blocks["quick_c_compile"],
                                   "Build every CMake target in the default and Release configurations"))
        self.assertEqual(len(full), 2)
        self.assertEqual(quick, full)
        build = _folded_run(_ci_step(self.blocks["quick_c_compile"],
                                     "Build every CMake target in the default and Release configurations") or [])
        self.assertIn('cmake --build "$player_build" --parallel "$(nproc)"', build)
        self.assertIn('cmake --build "$release_build" --parallel "$(nproc)"', build)
        self.assertIn("set -euo pipefail", build)
        self.assertNotIn("--target", build)

    def test_the_player_ui_job_runs_the_full_tiers_two_player_ui_steps(self) -> None:
        for name in ("Run native player UI regressions headlessly", "Run Linux native player UI tests headlessly"):
            with self.subTest(step=name):
                ours = _ci_step(self.blocks["quick_player_ui"], name)
                theirs = _ci_step(self.blocks["native_tools"], name)
                assert ours is not None and theirs is not None
                run = [line.strip() for line in ours if line.strip().startswith("run:")]
                self.assertEqual(run, [line.strip() for line in theirs if line.strip().startswith("run:")])
        self.assertIsNotNone(_ci_step(self.blocks["quick_player_ui"], "Create build directory"))

    def test_the_python_job_runs_the_planned_lanes_and_fails_on_any_failure(self) -> None:
        block = self.blocks["quick_python"]
        step = _folded_run(_ci_step(block, "Run the Python tests selected for the change") or [])
        for text in ('git diff --name-only --no-renames HEAD^1 HEAD > "$changed"',
                     'plan="$(python tools/ci_test_shards.py --quick "$changed")"',
                     'git worktree add --quiet --detach "$tree" HEAD',
                     'PYTHONPATH=tools python -m ci_test_shards --run quick_python "${units[@]}"',
                     'exit "$status"', '*" TOOLCHAIN_MISSING=0") ;;', "set -euo pipefail"):
            with self.subTest(text=text):
                self.assertIn(text, step)
        # The test step is never retried, and every lane's exit status is waited for.
        self.assertNotIn("for attempt", step)
        self.assertIn('if ! wait "${pids[$index]}"; then', step)
        checkout = "\n".join(_ci_step(block, "Check out repository") or [])
        self.assertIn("fetch-depth: 2", checkout)
        self.assertIn("fetch-tags: true", checkout)
        self.assertIn("      NK_TEST_TIER: pr", "\n".join(block))


class AllowedSkipWiringTests(unittest.TestCase):
    """Every listed skip names a step that runs the test, or says why it stays out (#5731)."""

    entries: ClassVar[tuple[ci_test_shards.AllowedSkip, ...]]

    @classmethod
    def setUpClass(cls) -> None:
        cls.entries = ci_test_shards.load_weight_data().allowed_skips

    @staticmethod
    def step_of(runs_in: str) -> str:
        """The step a ``runs_in`` names, comments left out."""
        where, _, name = runs_in.partition(": ")
        workflow, _, job = where.rpartition("/")
        if not workflow:
            block = _ci_job_blocks()[job]
        else:
            text = (ROOT / ".github" / "workflows" / workflow).read_text(encoding="utf-8")
            block = re.split(r"(?m)^  (?=\S)", text.split(f"\n  {job}:\n", 1)[1], maxsplit=1)[0].splitlines()
        return _uncommented("\n".join(_required(_ci_step(block, name), f"no step {runs_in!r}")))

    @staticmethod
    def runs(step: str, runs_in: str, test: str) -> bool:
        """Whether a step that calls unittest names ``test`` or a unit that holds it, finds it by a discovery
        pattern, or reads it from the list."""
        if re.search(rf"--(?:runs-in|step) '{re.escape(runs_in)}'", step):
            return True
        parts = test.split(".")
        units = [".".join(parts[:count]) for count in range(1, len(parts) + 1)]
        # A step may name single methods of a listed class or module, so those count too.
        named = re.findall(r"(?<![\w.])(?:tools\.)?(test_\w+(?:\.\w+){0,2})", step)
        patterns = re.findall(r"discover -s tools -p '([^']+)'", step)
        return (any(name in units or name.startswith(test + ".") for name in named)
                or any(fnmatch.fnmatch(parts[0] + ".py", pattern) for pattern in patterns))

    def test_every_runs_in_names_a_step_that_runs_the_tests(self) -> None:
        checked = 0
        for entry in self.entries:
            if not entry.runs_in:
                self.assertTrue(entry.why, entry)
                continue
            step = self.step_of(entry.runs_in)
            self.assertNotIn("continue-on-error", step, entry.runs_in)
            for test in entry.tests:
                with self.subTest(step=entry.runs_in, test=test):
                    # A step that makes the test's own check without unittest (a make target, a tool) is
                    # taken by its name.
                    if "unittest" in step or "ci_test_shards" in step:
                        self.assertTrue(self.runs(step, entry.runs_in, test))
                        checked += 1
        self.assertGreater(checked, 20)

    def test_a_test_only_the_pool_skips_routes_the_job_that_runs_it(self) -> None:
        """#5498: on a landing batch the pool skips these tests, so a change to their module alone must start
        the job runs_in names; without that a broken test landed green."""
        checked = set()
        for entry in self.entries:
            if entry.runner != "self-hosted" or not entry.runs_in:
                continue
            job = entry.runs_in.partition(": ")[0]
            condition = "\n".join(_ci_job_blocks()[job]).split("    steps:", 1)[0]
            flags = re.findall(r"needs\.classify\.outputs\.(run_\w+) == 'true'", _uncommented(condition))
            self.assertTrue(flags, job)
            for module in sorted({test.split(".", 1)[0] for test in entry.tests}):
                with self.subTest(job=job, module=module):
                    routed = ci_paths.classify([f"tools/{module}.py"])
                    self.assertEqual({flag: routed[flag] for flag in flags}, dict.fromkeys(flags, "true"))
                    checked.add(module)
        self.assertLessEqual({"test_android_build", "test_android_toolchain"}, checked)

    def test_a_step_that_dropped_the_test_is_caught(self) -> None:
        step = "run: python -m unittest -v test_other.Case.test_a test_kept.Case"
        for test, expected in (("test_kept.Case.test_b", True), ("test_kept.Case", True), ("test_kept", True),
                               ("test_other.Case.test_b", False), ("test_gone", False), ("test_kep", False)):
            with self.subTest(test=test):
                self.assertEqual(self.runs(step, "job: step", test), expected)
        self.assertTrue(self.runs("python3 -m unittest discover -s tools -p 'test_ab_*.py' -v", "", "test_ab_c.D"))
        self.assertFalse(self.runs("python3 -m unittest discover -s tools -p 'test_ab_*.py' -v", "", "test_ac.D"))

    def listed_steps(self) -> dict[str, str]:
        """Every ci.yml step that reads its tests from the list: ``job: step`` to its text."""
        found = {}
        for job, block in _ci_job_blocks().items():
            for line in block:
                if line.startswith("      - name: "):
                    name = line.removeprefix("      - name: ")
                    step = "\n".join(_ci_step(block, name) or [])
                    if "--runs-in " in step:
                        found[f"{job}: {name}"] = step
        return found

    def test_each_step_reads_its_own_tests_and_passes_only_on_a_bare_ok(self) -> None:
        """Each step's script runs with its planner and unittest replaced: an empty or failing list, a skip
        and a failure each stop it, and the planner is asked for that step."""
        bash, reason = _step_bash()
        steps = self.listed_steps()
        self.assertEqual(set(steps), {entry.runs_in for entry in self.entries
                                      if entry.runs_in and "--runs-in " in self.step_of(entry.runs_in)})
        self.assertIn(f"native_tools: {_SDL3_PYTHON_STEP}", steps)
        for key, step in steps.items():
            with self.subTest(step=key):
                self.assertEqual(re.findall(r"--runs-in '([^']+)'", step), [key])
                self.assertNotIn("continue-on-error", step)
        if bash is None:
            self.skipTest(reason)
        # Stands in for the interpreter however the step names it, and for the tools around it.
        stub = (
            'nk_python() {\n'
            '  case "$*" in\n'
            '    *--runs-in*) [ -z "$NK_LISTED" ] || printf "%s\\n" $NK_LISTED; return "$NK_PLANNER";;\n'
            '    *unittest*) echo "RAN $*"; printf "%s\\n" "$NK_LAST"; return "$NK_STATUS";;\n'
            '  esac\n'
            '}\n'
            'python() { nk_python "$@"; }\npython3() { nk_python "$@"; }\n'
            'make() { :; }\ngit() { mkdir -p "${@: -2:1}"; }\ncommand() { :; }\ncygpath() { printf "%s\\n" "${@: -1}"; }\n'
            'export PYTHON=nk_python\n'
        )
        for key, step in steps.items():
            script = _step_script(textwrap.dedent(step) + "\n")
            for label, listed, planner, last, status, passes in (
                ("bare OK", "test_a.B test_c", 0, "OK", 0, True),
                ("a skip", "test_a.B test_c", 0, "OK (skipped=1)", 0, False),
                ("a failure", "test_a.B test_c", 0, "FAILED (failures=1)", 1, False),
                ("no test listed", "", 2, "OK", 0, False),
            ):
                with self.subTest(step=key, case=label), tempfile.TemporaryDirectory(prefix="listed step ") as tmp:
                    env = {**os.environ, "RUNNER_TEMP": _bash_path(tmp), "GITHUB_WORKSPACE": _bash_path(tmp),
                           "ANDROID_HOME": _bash_path(tmp), "NK_LISTED": listed, "NK_PLANNER": str(planner),
                           "NK_LAST": last, "NK_STATUS": str(status)}
                    done = subprocess.run([bash, "--noprofile", "--norc", "-e", "-c", stub + script], env=env,
                                          cwd=tmp, capture_output=True, text=True, timeout=60, check=False)
                    self.assertEqual(done.returncode == 0, passes, done.stdout + done.stderr)
                    self.assertEqual("RAN -m unittest -v test_a.B test_c" in done.stdout, bool(listed),
                                     done.stdout + done.stderr)


class InfrastructureRetryTests(unittest.TestCase):
    """Bounded retries for the steps that failed a landing batch for want of a network service
    (2026-12-10 to 2026-12-17), and never for a test step."""

    def setUp(self) -> None:
        self.blocks = _workflow_job_blocks("ci.yml")

    def test_the_parity_fetch_is_retried_three_times_then_fails(self) -> None:
        for job in ("python_tools", "quick_python"):
            with self.subTest(job=job):
                step = _folded_run(_ci_step(self.blocks[job], "Fetch the real-history parity commits") or [])
                self.assertIn("for attempt in 1 2 3; do", step)
                self.assertIn("git fetch --no-tags --depth=3 origin 70a4aec365bd5ffceda504c7c003e4b38db432c2", step)
                self.assertIn("exit 1", step)
                self.assertNotIn("|| true", step)

    def test_no_test_step_is_retried(self) -> None:
        for job, block in self.blocks.items():
            for line in block:
                match = re.match(r"^      - name: (.+)$", line)
                if not match or not re.search(r"\b(Run|run)\b.*\b(tests?|selftests?|suite|regressions)\b",
                                              match.group(1)):
                    continue
                with self.subTest(job=job, step=match.group(1)):
                    step = _ci_step(block, match.group(1)) or []
                    self.assertNotIn("for attempt", "\n".join(step))

    def test_canaries_retry_only_pulls_and_keep_the_digest(self) -> None:
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        name = "Start Fedora 45"
        gcc, arm = ("\n".join(self.blocks[job]) for job in ("linux_gcc16", "linux_arm64"))
        step = _named_step(gcc, name)
        self.assertIn("run: &start_fedora |", step)
        self.assertEqual(_step_fields(_named_step(arm, name))["run"], "*start_fedora")
        script = _step_script(step.replace("&start_fedora ", ""))
        digest = "sha256:a7d72ba2745b100a3351087472e5ee7b2450af7cf331e7673007e3817612839c"
        mirrors = [f"{host}/library/fedora@{digest}" for host in ("public.ecr.aws/docker", "docker.io")]
        stub = """
        docker() {
          echo "$@"
          if [[ $1 == run ]]; then return "$start_rc"; fi
          (( ++pulls == success ))
        }
        pulls=0
        """
        for success, start_rc in ((1, 0), (2, 0), (3, 0), (4, 0), (0, 0), (1, 7)):
            with self.subTest(success=success, start_rc=start_rc):
                done = subprocess.run([bash, "-ec", stub + script], capture_output=True, text=True,
                                      env=dict(os.environ, success=str(success), start_rc=str(start_rc),
                                               GITHUB_WORKSPACE="/repo", RUNNER_TEMP="/tmp"))
                expected = (mirrors * 2)[:success or 4]
                lines = done.stdout.splitlines()
                self.assertEqual(lines[:len(expected)], ["pull " + image for image in expected])
                self.assertEqual(len(lines), len(expected) + bool(success))
                if success:
                    self.assertIn("run --init ", lines[-1])
                    self.assertEqual(lines[-1], "run --init --pull=never -d --rm --name fedora "
                                     "-v /repo:/repo -w /repo -v /tmp:/tmp -e GITHUB_WORKSPACE -e RUNNER_TEMP "
                                     "-e SR_SOURCE_COMMIT -e GITHUB_EVENT_NAME -e GITHUB_ACTIONS -e CI "
                                     f"{expected[-1]} tail -f /dev/null")
                self.assertEqual(done.returncode, start_rc if success else 1, done.stderr)


class MergeQueueDependencyReviewWiringTests(unittest.TestCase):
    """dependency-review runs on a merge group with both refs taken from the group payload."""

    def setUp(self) -> None:
        self.text = _workflow_text("dependency-review.yml")

    def test_trigger_adds_merge_group_beside_the_unchanged_pull_request_trigger(self) -> None:
        self.assertEqual(
            _on_block(self.text),
            [
                "  pull_request:",
                '    branches: [ "main" ]',
                "  merge_group:",
                "    types: [checks_requested]",
                '    branches: [ "main" ]',
            ],
        )

    def test_step_passes_both_refs_from_the_merge_group_payload(self) -> None:
        step = self.text.split("      - name: 'Dependency Review'", 1)[1]
        self.assertEqual(step.count("base-ref: ${{ github.event.merge_group.base_sha }}"), 1)
        self.assertEqual(step.count("head-ref: ${{ github.event.merge_group.head_sha }}"), 1)
        self.assertIn("with:\n          base-ref:", step)

    def test_required_job_name_action_pin_and_permissions_are_unchanged(self) -> None:
        self.assertIn("  dependency-review:\n    runs-on: ubuntu-26.04", self.text)
        self.assertIn(
            "uses: actions/dependency-review-action@bbc44d14a204704ccc493733616cd1e93a0321ec # v5.0.1",
            self.text,
        )
        self.assertIn("permissions:\n  contents: read\n", self.text)

    def test_the_merge_group_note_names_the_pinned_release(self) -> None:
        # The note describes the pinned release's src/git-refs.ts, so a bump re-checks it.
        pinned = re.search(r"uses: actions/dependency-review-action@[0-9a-f]{40} # (v\S+)\n", self.text)
        noted = re.search(r"# The pinned (v\S+) reads both refs from the merge_group payload", self.text)
        assert pinned is not None and noted is not None
        self.assertEqual(noted.group(1), pinned.group(1))


class MarkdownlintByHashTests(unittest.TestCase):
    """#5979: what markdownlint is made of comes by hash, and its version stands in one place."""

    FOLDER = ".github/markdownlint"

    def _json(self, name: str) -> dict[str, Any]:
        loaded: dict[str, Any] = json.loads((ROOT / self.FOLDER / name).read_text(encoding="utf-8"))
        return loaded

    def test_the_lock_file_holds_a_hash_for_every_package(self) -> None:
        # npm ci installs a package whose entry has no hash, so npm itself does not check this.
        package, lock = self._json("package.json"), self._json("package-lock.json")
        self.assertEqual(lock["lockfileVersion"], 3)
        entries = dict(lock["packages"])
        root = entries.pop("")
        self.assertEqual(list(package["dependencies"]), ["markdownlint-cli2"])
        self.assertEqual(root["dependencies"], package["dependencies"])
        self.assertEqual(entries["node_modules/markdownlint-cli2"]["version"],
                         package["dependencies"]["markdownlint-cli2"])
        self.assertGreater(len(entries), 1)
        for name, entry in entries.items():
            with self.subTest(package=name):
                self.assertRegex(entry.get("integrity", ""), r"\Asha512-[A-Za-z0-9+/]{86}==\Z")
                called = name.rpartition("node_modules/")[2]
                # The entry's own package at its own version, and not another one with that one's hash.
                self.assertEqual(entry.get("resolved"), f"https://registry.npmjs.org/{called}/-/"
                                                        f"{called.rpartition('/')[2]}-{entry['version']}.tgz")
                self.assertNotIn("name", entry)
                self.assertNotIn("link", entry)

    def test_the_folder_holds_these_two_files_only(self) -> None:
        # npm would take an npm-shrinkwrap.json in place of the lock file, and settings from an .npmrc.
        if not (ROOT / ".git").exists():
            self.skipTest("SKIP: needs this checkout's Git index")
        tracked = subprocess.run(["git", "-C", str(ROOT), "ls-files", "-z", "--", self.FOLDER],
                                 check=True, capture_output=True, text=True).stdout.split("\0")
        self.assertEqual(tracked, [f"{self.FOLDER}/package-lock.json", f"{self.FOLDER}/package.json", ""])

    def test_ci_and_the_container_install_from_the_lock_file_only(self) -> None:
        dockerfile = (ROOT / ".devcontainer" / "Dockerfile").read_text(encoding="utf-8")
        texts = {path.name: path.read_text(encoding="utf-8")
                 for path in sorted((ROOT / ".github" / "workflows").glob("*.yml"))}
        texts["Dockerfile"] = dockerfile
        fetches = {name: re.findall(r"^[^#\n]*?\b((?:npm|npx|yarn|pnpm|corepack) [\w-].*)$", text, re.MULTILINE)
                   for name, text in texts.items()}
        self.assertEqual({name: found for name, found in fetches.items() if found}, {
            "ci.yml": [f"npm ci --prefix {self.FOLDER} --ignore-scripts --no-audit --no-fund"],
            "Dockerfile": ["npm ci --prefix /opt/markdownlint --ignore-scripts --no-audit --no-fund"],
        })
        self.assertIn(f"COPY {self.FOLDER}/package.json {self.FOLDER}/package-lock.json /opt/markdownlint/\n",
                      dockerfile)

    def test_a_change_of_either_file_needs_approval_and_runs_the_lint(self) -> None:
        for name in ("package.json", "package-lock.json"):
            with self.subTest(file=name):
                path = f"{self.FOLDER}/{name}"
                self.assertIn(path, ci_trust_verdict.protected_paths({}, {path: "x"}, []))
                self.assertEqual(ci_paths.classify([f"{self.FOLDER}/{name}"])["run_markdown"], "true")

    def test_the_version_stands_in_package_json_only(self) -> None:
        pages = [ROOT / ".devcontainer" / "Dockerfile", ROOT / "Makefile", *ROOT.glob("*.md"),
                 *(ROOT / ".github").rglob("*.yml"), *(ROOT / ".github").glob("*.md"),
                 *(ROOT / "docs").glob("*.md"), *(ROOT / "mk").glob("*.mk"), *(ROOT / "tools").glob("*.py")]
        second = [path.relative_to(ROOT).as_posix() for path in pages
                  if re.search(r"markdownlint(?:-cli2)?@v?[0-9]", path.read_text(encoding="utf-8"))]
        self.assertEqual(second, [], f"the version belongs in {self.FOLDER}/package.json alone")


class ThirdPartyActionPinTests(unittest.TestCase):
    """Every action a workflow runs from another repository is pinned to a full commit SHA.

    A tag or branch can be moved to other code after review; a 40-hex commit cannot. The
    comment names the release the SHA was taken from, which Dependabot reads and updates.
    """

    USES = re.compile(r"(?m)^[ \t]*(?:- )?uses:[ \t]*(\S+)(.*)$")
    ACTION_PIN = re.compile(r"[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+(?:/[^@\s]+)?@[0-9a-f]{40}")
    DOCKER_PIN = re.compile(r"docker://[^@\s]+@sha256:[0-9a-f]{64}")
    RELEASE = re.compile(r"[ \t]+# v[0-9]+(?:\.[0-9]+)*[ \t]*")

    def test_every_remote_action_is_pinned_to_a_commit_sha_and_names_its_release(self) -> None:
        files = sorted((ROOT / ".github" / "workflows").glob("*.y*ml"))
        files += sorted((ROOT / ".github" / "actions").glob("**/*.y*ml"))
        checked = 0
        for path in files:
            for match in self.USES.finditer(path.read_text(encoding="utf-8")):
                reference, rest = match.group(1), match.group(2)
                if reference.startswith("./"):
                    continue
                with self.subTest(path=path.relative_to(ROOT).as_posix(), uses=reference):
                    if reference.startswith("docker://"):
                        self.assertRegex(reference, rf"\A{self.DOCKER_PIN.pattern}\Z")
                    else:
                        self.assertRegex(reference, rf"\A{self.ACTION_PIN.pattern}\Z")
                        self.assertRegex(rest, rf"\A{self.RELEASE.pattern}\Z")
                checked += 1
        self.assertGreater(checked, 0, "no workflow uses an action: the scan reads nothing")


class CodeqlJavaLegTests(unittest.TestCase):
    """The Java leg analyses the candidate's Java sources and Android manifests only, and no build tool runs.

    With build-mode none the Java extractor still runs Gradle or Maven on each build
    definition it finds, to ask for the dependencies. A build definition is code, and this
    workflow never executes a candidate file. The extractor also scans the whole working
    directory, which holds the default-branch checkout beside the candidate's copy: the
    dispatched run 50521624738 ran that checkout's Gradle project and dropped one of each
    pair of same-named classes. So before CodeQL starts the working directory must hold no
    build definition and no Java source but the candidate's.
    """

    STEP = "Keep only Java sources and Android manifests for the Java analysis"
    JDK_STEP = "Set up the JDK for the Java analysis"
    #: What the default-branch checkout tracks in this sample.
    CHECKOUT = (
        ".github/workflows/codeql.yml",
        "Makefile",
        "android/settings.gradle.kts",
        "android/build.gradle.kts",
        "android/app/build.gradle.kts",
        "android/app/src/main/AndroidManifest.xml",
        "android/app/src/main/java/io/example/Main.java",
        "tools/ghidra_scripts/List.java",
        "tools/ci_paths.py",
    )

    def setUp(self) -> None:
        self.analyze = _workflow_job_blocks("codeql.yml")["analyze"]

    def _step(self) -> list[str]:
        step = _ci_step(self.analyze, self.STEP)
        self.assertIsNotNone(step, "the Java leg must reduce its working directory before CodeQL starts")
        assert step is not None
        return step

    def _run(self, copy: Sequence[str], *, checkout: Sequence[str] = CHECKOUT, untracked: Sequence[str] = (),
             links: Sequence[tuple[str, str]] = (),
             ) -> tuple[subprocess.CompletedProcess[str], list[str]]:
        """Run the step's own script where the job runs it; return what it left there.

        The working directory is a checkout that tracks ``checkout``, holding ``copy``
        under codeql-source/ and ``untracked`` beside it, neither known to git. Each of
        ``links`` is a symbolic link in the copy: its path there, and what it points to,
        relative to the link's own folder.
        """
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        script = _step_script("\n".join(self._step()))
        # No variable of an enclosing git command (a hook runs these tests) may point this
        # run at another repository.
        env = {name: value for name, value in os.environ.items() if not name.upper().startswith("GIT_")}
        env.update({"GIT_CONFIG_GLOBAL": os.devnull, "GIT_CONFIG_SYSTEM": os.devnull})
        # Git for Windows' bash rewrites an argument that starts with "/" into a Windows path;
        # the hosted bash passes the sparse pattern to git as written.
        env.update({"MSYS_NO_PATHCONV": "1", "MSYS2_ARG_CONV_EXCL": "*"})
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary) / "work"
            root.mkdir()
            env["GIT_CEILING_DIRECTORIES"] = _bash_path(temporary)

            def write(relative: str) -> None:
                target = root / relative
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text("x\n", encoding="utf-8")

            def git(*args: str) -> None:
                subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid",
                                "-c", "commit.gpgsign=false", *args], cwd=root, env=env, check=True, capture_output=True)

            git("init", "-q", "-b", "main")
            for relative in checkout:
                write(relative)
            git("add", "-A")
            git("commit", "-q", "--allow-empty", "-m", "the default branch")
            for relative in untracked:
                write(relative)
            for relative in copy:
                write(f"codeql-source/{relative}")
            for relative, target in links:
                link = root / "codeql-source" / relative
                link.parent.mkdir(parents=True, exist_ok=True)
                try:
                    link.symlink_to(target, target_is_directory=(link.parent / target).is_dir())
                except OSError as error:  # Windows without the right to make one
                    self.skipTest(f"this host cannot make a symbolic link: {error}")
            step = Path(temporary) / "step.sh"
            step.write_text(script, encoding="utf-8", newline="\n")
            done = subprocess.run([bash, _bash_path(step)], cwd=root, env=env, capture_output=True, text=True,
                                  encoding="utf-8", timeout=120, check=False)
            left = sorted(path.relative_to(root).as_posix() + ("/" if path.is_dir() else "")
                          for path in root.rglob("*") if ".git" not in path.relative_to(root).parts[:1])
            self.assertTrue((root / ".git" / "HEAD").is_file(), "the checkout's .git must stay")
            return done, left

    def test_java_is_a_matrix_leg_with_no_build(self) -> None:
        text = "\n".join(self.analyze)
        legs = re.findall(r"(?m)^          - language: (\S+)$", text)
        self.assertEqual(legs, ["actions", "c-cpp", "java-kotlin", "python"])
        # One init for every leg: the Java leg has no build mode or query set of its own.
        self.assertEqual(text.count("uses: github/codeql-action/init@"), 1)
        self.assertEqual(text.count("build-mode:"), 1)
        self.assertIn("          build-mode: none", text)
        for word in ("gradle", "gradlew", "mvn", "autobuild"):
            with self.subTest(word=word):
                self.assertIsNone(re.search(rf"(?m)^\s*(run|uses):.*\b{word}\b", text))

    def test_the_java_leg_alone_has_a_jdk_of_the_apps_version(self) -> None:
        """#5826: without a JDK on the machine CodeQL reads the sources with a cut-down one of
        another version. The extractor takes the java on the PATH, not JAVA_HOME_17_X64."""
        text = "\n".join(self.analyze)
        self.assertEqual(text.count("uses: actions/setup-java@"), 1)
        found = _ci_step(self.analyze, self.JDK_STEP)
        assert found is not None, "the Java leg must set up a JDK"
        step = "\n".join(line for line in found if not line.lstrip().startswith("#"))
        self.assertIn("        if: ${{ matrix.language == 'java-kotlin' }}", step)
        self.assertIn("        uses: actions/setup-java@", step)
        gradle = (ROOT / "android" / "app" / "build.gradle.kts").read_text(encoding="utf-8")
        compiled = re.findall(r"(?m)^\s*(?:source|target)Compatibility = JavaVersion\.VERSION_(\d+)$", gradle)
        self.assertEqual(len(compiled), 2, "the app's source and target Java versions")
        # The inputs are exactly these: set-default: false would leave the PATH without the
        # JDK, and cache: would restore a build tool's files into the job.
        inputs = dict(re.findall(r"(?m)^          ([a-z-]+): (.+)$", step))
        for version in compiled:
            self.assertEqual(inputs, {"distribution": "temurin", "java-version": f'"{version}"'})

    def test_the_reduction_runs_only_on_the_java_leg_and_before_codeql_starts(self) -> None:
        step = "\n".join(self._step())
        self.assertIn("        if: ${{ matrix.language == 'java-kotlin' }}", step)
        names = [line.strip()[len("- name: "):] for line in self.analyze if line.strip().startswith("- name: ")]
        self.assertEqual(
            names[: names.index("Initialize CodeQL") + 1],
            ["Check out trusted default branch", "Download materialized source data", CodeqlOneCopyTests.STEP,
             self.JDK_STEP, self.STEP, "Initialize CodeQL"],
        )

    def test_only_the_candidates_java_sources_and_android_manifests_are_left(self) -> None:
        done, left = self._run([
            "android/settings.gradle.kts",
            "android/build.gradle.kts",
            "android/app/build.gradle.kts",
            "android/gradlew",
            "android/gradle/wrapper/gradle-wrapper.properties",
            "android/gradle/wrapper/gradle-wrapper.jar",
            "android/app/src/main/AndroidManifest.xml",
            "android/app/src/main/java/io/example/Main.java",
            "android/app/src/main/java/io/example/Other.kt",
            "android/app/src/main/res/values/strings.xml",
            "tools/ghidra_scripts/List.java",
            "legacy/pom.xml",
            "legacy/build.xml",
            "legacy/build.gradle",
            "legacy/settings.gradle",
            ".mvn/extensions.xml",
            "src/core/a.c",
            "Makefile",
            "Main.java.txt",
        ])
        self.assertEqual(done.returncode, 0, done.stderr)
        # Nothing of the checkout is left beside its .git: no build definition, no Java source.
        # In the copy, every directory that is left leads to a kept file.
        self.assertEqual(
            left,
            [
                "codeql-source/",
                "codeql-source/android/",
                "codeql-source/android/app/",
                "codeql-source/android/app/src/",
                "codeql-source/android/app/src/main/",
                "codeql-source/android/app/src/main/AndroidManifest.xml",
                "codeql-source/android/app/src/main/java/",
                "codeql-source/android/app/src/main/java/io/",
                "codeql-source/android/app/src/main/java/io/example/",
                "codeql-source/android/app/src/main/java/io/example/Main.java",
                "codeql-source/tools/",
                "codeql-source/tools/ghidra_scripts/",
                "codeql-source/tools/ghidra_scripts/List.java",
            ],
        )
        self.assertIn("kept 3 Java sources and Android manifests, removed 16 other files of the copy", done.stdout)

    def test_symbolic_links_in_the_copy_are_never_kept(self) -> None:
        """#5170: a symlinked Java source, Android manifest and directory are taken out of the
        copy, though each leads to a file the step keeps. Failing-before (mutants): keeping a
        symlinked file of either name, or never unlinking a symlinked directory."""
        example = "android/app/src/main/java/io/example"
        done, left = self._run(
            [f"{example}/Main.java"],
            links=[(f"{example}/Linked.java", "Main.java"),
                   (f"{example}/AndroidManifest.xml", "Main.java"),
                   ("android/app/src/main/java/io/linked", "example")])
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(
            left,
            [
                "codeql-source/",
                "codeql-source/android/",
                "codeql-source/android/app/",
                "codeql-source/android/app/src/",
                "codeql-source/android/app/src/main/",
                "codeql-source/android/app/src/main/java/",
                "codeql-source/android/app/src/main/java/io/",
                f"codeql-source/{example}/",
                f"codeql-source/{example}/Main.java",
            ],
        )
        self.assertIn("kept 1 Java sources and Android manifests, removed 2 other files of the copy", done.stdout)

    def test_a_copy_with_nothing_to_analyse_fails_the_leg(self) -> None:
        # The checkout's own Java sources do not count: they are not the candidate's.
        done, left = self._run(["android/build.gradle.kts", "src/core/a.c"])
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("no Java source or Android manifest is left to analyse", done.stderr)
        self.assertEqual(left, ["codeql-source/"])

    def test_a_missing_copy_fails_the_leg(self) -> None:
        done, left = self._run([])
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("the materialized source directory is missing", done.stderr)

    def test_a_file_the_checkout_does_not_track_fails_the_leg_before_the_copy_is_touched(self) -> None:
        # A leftover of an earlier job on a runner that keeps its working directory: git
        # does not know it, so it is still there, and the leg must not analyse beside it.
        copy = ["android/build.gradle.kts", "android/app/src/main/java/io/example/Main.java"]
        done, left = self._run(copy, untracked=["stale/build.gradle", "stale/src/Old.java"])
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("the working directory still holds other files: stale", done.stderr)
        self.assertEqual([path for path in left if not path.endswith("/")],
                         sorted([*(f"codeql-source/{path}" for path in copy), "stale/build.gradle", "stale/src/Old.java"]))


class MergeQueueCodeqlWiringTests(unittest.TestCase):
    """Merge groups reach the trusted CodeQL route through the wake; the route itself is unchanged.

    codeql.yml has no merge_group trigger of its own. A group's wake (codeql-wake.yml) starts
    the default branch's copy of this workflow through workflow_run. Every route reads the
    same analysis configuration and writes the same per-language categories, and nothing
    checks out the candidate tree.
    """

    def setUp(self) -> None:
        self.text = _workflow_text("codeql.yml")

    def test_trigger_block_has_no_direct_merge_group_route(self) -> None:
        self.assertEqual(
            _on_block(self.text),
            [
                "  workflow_run:",
                '    workflows: ["CodeQL wake"]',
                "    types: [completed]",
                "  workflow_dispatch:",
                "    inputs:",
                "      pull_request_number:",
                "        description: Open pull request number to scan from the trusted default branch",
                "        required: true",
                "        type: number",
                "      force_scan:",
                "        description: Analyse the pull request even when no C/C++, Java, Python or workflow file changed",
                "        required: false",
                "        default: false",
                "        type: boolean",
                "  push:",
                "    branches: [main]",
                "  schedule:",
                '    - cron: "37 3 * * 1"',
            ],
        )

    def test_only_a_pull_request_that_changes_no_analysed_file_skips_the_analyses(self) -> None:
        blocks = _workflow_job_blocks("codeql.yml")
        prepare = blocks["prepare"]
        scope = _ci_step(prepare, "Decide whether the change can affect the analysis")
        self.assertIsNotNone(scope)
        assert scope is not None
        scope_text = "\n".join(scope)
        # Only a pull request target, and never a forced dispatch, may skip.
        self.assertIn('if [ "${TARGET_KIND}" != "pull-request" ] || [ "${FORCE_SCAN}" = "true" ]; then', scope_text)
        self.assertIn(
            'python tools/ci_paths.py --codeql-scope "${BASE_SHA}" "${TARGET_SHA}" --github-output "${GITHUB_OUTPUT}"',
            scope_text,
        )
        # The classifier is the default branch's copy: the only checkout is that branch, and
        # the diff is of fetched git objects, never a checkout of the candidate.
        prepare_text = "\n".join(prepare)
        self.assertEqual(prepare_text.count("uses: actions/checkout@"), 1)
        self.assertIn("      scan: ${{ steps.scope.outputs.scan }}", prepare_text)
        # The artifact the analyses download exists exactly when they run.
        retain = _ci_step(prepare, "Retain source data for isolated CodeQL jobs")
        assert retain is not None
        self.assertIn("if: ${{ steps.scope.outputs.scan == 'true' }}", "\n".join(retain))
        self.assertIn("needs.prepare.outputs.scan == 'true'", "\n".join(blocks["analyze"]))

    def test_skipped_analysis_still_uploads_one_result_per_category_for_the_exact_head(self) -> None:
        upload_block = _workflow_job_blocks("codeql.yml")["upload"]
        upload = "\n".join(upload_block)
        # A job that needs a skipped job is skipped under the implicit success(), so the skipped
        # route needs an explicit status function, or no docs-only head ever gets a CodeQL result.
        self.assertIn("${{ !cancelled() && needs.prepare.result == 'success' &&", upload)
        self.assertIn(
            "(needs.analyze.result == 'skipped' && needs.prepare.outputs.scan == 'false')",
            upload,
        )
        self.assertIn("needs.analyze.result == 'success' ||", upload)
        step = _ci_step(upload_block, "Write empty results for a change that cannot affect the analysis")
        self.assertIsNotNone(step)
        assert step is not None
        step_text = "\n".join(step)
        self.assertIn("if: ${{ needs.prepare.outputs.scan == 'false' }}", step_text)
        self.assertIn('for language in ("actions", "c-cpp", "java-kotlin", "python"):', step_text)
        self.assertIn('"results": []', step_text)
        self.assertIn('"id": f"/language:{language}/"', step_text)
        # Both routes end in the one validating, stale-checking upload.
        self.assertEqual(self.text.count("codeScanning.uploadSarif("), 1)
        self.assertEqual(self.text.count('const expected = ["actions", "c-cpp", "java-kotlin", "python"];'), 1)

    def _upload_script(self) -> str:
        step = _ci_step(_workflow_job_blocks("codeql.yml")["upload"], "Upload exact-head CodeQL results")
        assert step is not None
        return "\n".join(step)

    def test_every_api_call_of_the_upload_goes_through_the_bounded_retry(self) -> None:
        # A 502 on the processing-status read failed main's upload (2026-11-13). Every API call
        # of the step is made through withRetry, and none directly.
        script = self._upload_script()
        calls = re.findall(r"await (withRetry\(\"[^\"]+\", \(\) => )?github\.", script)
        self.assertEqual(len(calls), 5)
        self.assertTrue(all(calls), "an API call of the upload step is made without withRetry")
        self.assertIn("const API_TRIES = 5;", script)

    def test_the_retry_takes_only_5xx_and_fails_loudly_after_the_last_try(self) -> None:
        node = shutil.which("node")
        if node is None:
            self.skipTest("node is not installed")
        script = self._upload_script()
        begin, end = script.index("// BEGIN API retry"), script.index("// END API retry")
        helper = textwrap.dedent("\n".join(script[begin:end].splitlines()[1:]))
        driver = helper + textwrap.dedent("""
            const warnings = [];
            const core = { warning: (message) => warnings.push(message) };
            async function run(statuses) {
              const sleeps = [];
              let calls = 0;
              const call = async () => {
                const status = statuses[calls++];
                if (status === undefined) return "answer";
                const error = new Error(`status ${status}`);
                if (status !== null) error.status = status;
                throw error;
              };
              try {
                const value = await withRetry("Reading it", call, async (ms) => { sleeps.push(ms); });
                return { value, calls, sleeps };
              } catch (error) {
                return { error: error.message, cause: error.cause?.status ?? null, calls, sleeps };
              }
            }
            (async () => {
              const out = {};
              for (const [name, statuses] of Object.entries({
                recovers: [502, 500, 503], gone: [502, 502, 502, 502, 502, 502],
                refused: [404], unknown: [null], first: [] })) {
                out[name] = await run(statuses);
              }
              out.warnings = warnings.length;
              console.log(JSON.stringify(out));
            })();
        """)
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "retry.js"
            path.write_text(driver, encoding="utf-8")
            done = subprocess.run([node, str(path)], capture_output=True, text=True, timeout=60, check=False)
        self.assertEqual(done.returncode, 0, done.stderr)
        out = json.loads(done.stdout)
        self.assertEqual(out["first"], {"value": "answer", "calls": 1, "sleeps": []})
        self.assertEqual(out["recovers"], {"value": "answer", "calls": 4, "sleeps": [5000, 10000, 20000]})
        self.assertEqual(out["gone"]["calls"], 5)
        self.assertEqual(out["gone"]["sleeps"], [5000, 10000, 20000, 40000])
        self.assertEqual(out["gone"]["error"], "Reading it failed after 5 tries (HTTP 502): status 502")
        self.assertEqual(out["gone"]["cause"], 502)
        self.assertEqual(out["refused"]["calls"], 1)
        self.assertEqual(out["refused"]["error"], "Reading it failed after 1 try (HTTP 404): status 404")
        self.assertEqual(out["unknown"]["calls"], 1)
        self.assertEqual(out["unknown"]["error"], "Reading it failed after 1 try (no HTTP status): status null")
        self.assertEqual(out["warnings"], 3 + 4)

    def _run_upload(self, cases: dict[str, dict[str, object]]) -> dict[str, dict[str, object]]:
        """Run the step's whole script against a stub of GitHub's API, once per case."""
        node = shutil.which("node")
        if node is None:
            self.skipTest("node is not installed")
        lines = self._upload_script().splitlines()
        body = textwrap.dedent("\n".join(lines[lines.index("          script: |") + 1:]))
        driver = textwrap.dedent("""
            const fs = require("fs");
            const { script, cases } = JSON.parse(fs.readFileSync(process.argv[2], "utf8"));
            const AsyncFunction = (async () => {}).constructor;
            async function run(test) {
              Object.assign(process.env, test.env);
              const out = { failed: [], notices: [], summary: "", uploads: [] };
              const answer = (value) => {
                if (typeof value !== "number") return { data: value };
                throw Object.assign(new Error(`status ${value}`), { status: value });
              };
              const summary = {
                addHeading(text) { out.summary += text; return summary; },
                addRaw(text) { out.summary += text; return summary; },
                addTable(rows) { out.summary += JSON.stringify(rows); return summary; },
                async write() {},
              };
              const core = { summary, warning() {}, notice: (text) => out.notices.push(text),
                             setFailed: (text) => out.failed.push(text) };
              const github = {
                request: async () => answer(test.now),
                rest: {
                  pulls: { get: async () => answer(test.now) },
                  git: { getRef: async () => answer(test.now) },
                  codeScanning: {
                    uploadSarif: async (sent) => {
                      out.uploads.push([sent.commit_sha, sent.ref]);
                      return answer({ id: "1" });
                    },
                    getSarif: async () => answer({ processing_status: "complete" }),
                  },
                },
              };
              const context = { repo: { owner: "o", repo: "r" }, payload: { repository: { default_branch: "main" } } };
              try {
                await new AsyncFunction("require", "core", "github", "context", script)(require, core, github, context);
              } catch (error) {
                out.failed.push(error.message);
              }
              return out;
            }
            (async () => {
              const out = {};
              for (const [name, test] of Object.entries(cases)) out[name] = await run(test);
              console.log(JSON.stringify(out));
            })();
        """)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "codeql-sarif").mkdir()
            for language in ("actions", "c-cpp", "java-kotlin", "python"):
                document = {"version": "2.1.0", "runs": [
                    {"tool": {"driver": {"name": "CodeQL"}}, "automationDetails": {"id": f"/language:{language}/"}}]}
                (root / "codeql-sarif" / f"{language}.sarif").write_text(json.dumps(document), encoding="utf-8")
            (root / "driver.js").write_text(driver, encoding="utf-8")
            (root / "input.json").write_text(json.dumps({"script": body, "cases": cases}), encoding="utf-8")
            done = subprocess.run([node, "driver.js", "input.json"], cwd=root, capture_output=True, text=True,
                                  timeout=60, check=False)
        self.assertEqual(done.returncode, 0, done.stderr)
        result: dict[str, dict[str, object]] = json.loads(done.stdout)
        return result

    def test_a_target_that_moved_uploads_nothing_and_does_not_fail_the_run(self) -> None:
        """Failing-before (#4742): every stale result ended the run as failed. It must still upload nothing."""
        head, base, merge, other = "a" * 40, "b" * 40, "c" * 40, "d" * 40
        pull = {"state": "open", "head": {"sha": head}, "base": {"sha": base}, "merge_commit_sha": merge}
        pull_env = {"TARGET_KIND": "pull-request", "TARGET_REF": "refs/pull/7/merge", "TARGET_SHA": merge,
                    "PR_NUMBER": "7", "BASE_SHA": base, "HEAD_SHA": head}
        group_env = {"TARGET_KIND": "merge-group", "TARGET_REF": "refs/heads/gh-readonly-queue/main/pr-7",
                     "TARGET_SHA": merge}
        main_env = {"TARGET_KIND": "default-branch", "TARGET_REF": "refs/heads/main", "TARGET_SHA": merge}
        stale: dict[str, tuple[dict[str, str], object, str]] = {
            "head": (pull_env, pull | {"head": {"sha": other}}, f"head moved from {head} to {other}"),
            "base": (pull_env, pull | {"base": {"sha": other}}, f"base moved from {base} to {other}"),
            "merge": (pull_env, pull | {"merge_commit_sha": other}, f"merge commit moved from {merge} to {other}"),
            "no merge": (pull_env, pull | {"merge_commit_sha": None}, f"merge commit moved from {merge} to none"),
            "closed": (pull_env, pull | {"state": "closed"}, "no longer open"),
            "group": (group_env, {"object": {"sha": other}}, f"moved from {merge} to {other}"),
            "group gone": (group_env, 404, "the ref is deleted"),
            "main": (main_env, {"object": {"sha": other}}, f"main moved from {merge} to {other}"),
        }
        current = {"pull": (pull_env, pull), "group": (group_env, {"object": {"sha": merge}}),
                   "main": (main_env, {"object": {"sha": merge}})}
        broken = {
            "no head": (pull_env | {"HEAD_SHA": ""}, pull),
            "no base": (pull_env | {"BASE_SHA": ""}, pull),
            "pull refused": (pull_env, 403),
            "group refused": (group_env, 403),
            "main unreadable": (main_env, 404),
        }
        cases: dict[str, dict[str, object]] = {}
        for prefix, group in (("stale", {name: row[:2] for name, row in stale.items()}),
                              ("current", current), ("broken", broken)):
            for name, (env, now) in group.items():
                cases[f"{prefix} {name}"] = {"env": env, "now": now}
        out = self._run_upload(cases)
        for name, row in stale.items():
            with self.subTest(stale=name):
                result = out[f"stale {name}"]
                self.assertEqual((result["failed"], result["uploads"]), ([], []))
                notices = result["notices"]
                assert isinstance(notices, list)
                self.assertEqual(len(notices), 1)
                self.assertIn(row[2], notices[0])
                self.assertIn("nothing uploaded", str(result["summary"]))
                self.assertIn(row[2], str(result["summary"]))
        for name, (env, _) in current.items():
            with self.subTest(current=name):
                result = out[f"current {name}"]
                self.assertEqual((result["failed"], result["notices"]), ([], []))
                self.assertEqual(result["uploads"], [[env["TARGET_SHA"], env["TARGET_REF"]]])
        for name in broken:
            with self.subTest(broken=name):
                result = out[f"broken {name}"]
                failed = result["failed"]
                assert isinstance(failed, list)
                self.assertEqual((len(failed), result["uploads"], result["notices"]), (1, [], []))

    def test_prepare_and_upload_end_a_stale_run_with_the_same_code(self) -> None:
        blocks = [textwrap.dedent(block) for block in re.findall(
            r"(?ms)^ *// BEGIN stale target\n.*?^ *// END stale target$", self.text)]
        self.assertEqual(len(blocks), 2, "the prepare and upload jobs each hold the block")
        self.assertEqual(blocks[0], blocks[1])

    def _run_resolve(self, cases: dict[str, dict[str, object]]) -> dict[str, dict[str, Any]]:
        """Run the script that resolves the target against a stub of GitHub's API, once per case. A case gives the
        event, the pull requests GitHub lists when asked for the open ones (``open``) and for all (``all``), and the
        one it returns by number (``get``); a number in their place is the error status of that call."""
        node = shutil.which("node")
        if node is None:
            self.skipTest("node is not installed")
        step = _ci_step(_workflow_job_blocks("codeql.yml")["prepare"], "Resolve exact PR or default-branch target")
        lines = _required(step, "missing resolve step")
        # The step's lines end with the comment above the next step, which is no part of the script.
        body = textwrap.dedent("\n".join(itertools.takewhile(
            lambda line: not line.strip() or line.startswith(" " * 12), lines[lines.index("          script: |") + 1:])))
        driver = textwrap.dedent("""
            const fs = require("fs");
            const { script, cases } = JSON.parse(fs.readFileSync(process.argv[2], "utf8"));
            const AsyncFunction = (async () => {}).constructor;
            async function run(test) {
              const out = { failed: [], notices: [], outputs: {}, summary: "", lists: [] };
              const answer = (value) => {
                if (typeof value !== "number") return { data: value };
                throw Object.assign(new Error(`status ${value}`), { status: value });
              };
              const summary = {
                addHeading(text) { out.summary += text; return summary; },
                addRaw(text) { out.summary += text; return summary; },
                async write() {},
              };
              const core = { summary, notice: (text) => out.notices.push(text),
                             setFailed: (text) => out.failed.push(text),
                             setOutput: (name, value) => { out.outputs[name] = value; } };
              const github = { rest: { pulls: {
                list: async (asked) => { out.lists.push(asked); return answer(test[asked.state]); },
                get: async () => answer(test.get),
              } } };
              const context = { eventName: test.event, repo: { owner: "o", repo: "r" }, sha: "e".repeat(40),
                                payload: { repository: { default_branch: "main" }, ...test.payload } };
              try {
                await new AsyncFunction("core", "github", "context", script)(core, github, context);
              } catch (error) {
                out.failed.push(error.message);
              }
              return out;
            }
            (async () => {
              const out = {};
              for (const [name, test] of Object.entries(cases)) out[name] = await run(test);
              console.log(JSON.stringify(out));
            })();
        """)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "driver.js").write_text(driver, encoding="utf-8")
            (root / "input.json").write_text(json.dumps({"script": body, "cases": cases}), encoding="utf-8")
            done = subprocess.run([node, "driver.js", "input.json"], cwd=root, capture_output=True, text=True,
                                  timeout=60, check=False)
        self.assertEqual(done.returncode, 0, done.stderr)
        result: dict[str, dict[str, Any]] = json.loads(done.stdout)
        return result

    #: The wake of a batch head, and the pull request it ran for.
    WAKE_HEAD, OTHER_HEAD = "a" * 40, "d" * 40
    WAKE: ClassVar[dict[str, Any]] = {
        "event": "pull_request", "head_branch": "batch/desk-1", "head_sha": WAKE_HEAD,
        "created_at": "2026-12-22T20:33:20Z",
        "head_repository": {"full_name": "O/R", "name": "R", "owner": {"login": "O"}},
    }
    PULL: ClassVar[dict[str, Any]] = {
        "created_at": "2026-12-22T20:33:20Z",
        "number": 7, "state": "open", "closed_at": None, "merge_commit_sha": "c" * 40,
        "head": {"sha": WAKE_HEAD, "ref": "batch/desk-1", "repo": {"full_name": "O/R"}},
        "base": {"sha": "b" * 40, "ref": "main", "repo": {"full_name": "O/R"}},
    }

    def _wake_case(self, *, listed: object = (), known: object = (), get: object = None,
                   run: Mapping[str, object] | None = None) -> dict[str, object]:
        return {"event": "workflow_run", "payload": {"workflow_run": self.WAKE | dict(run or {})},
                "open": listed, "all": known, "get": get}

    def test_a_pull_request_that_closed_or_moved_on_ends_the_run_before_the_analysis(self) -> None:
        """Failing before (#5781): a run that waited until its pull request had closed or got a new head ended as
        failed. Of the 50 newest failed runs of 2026-12-27, 9 ended there, each with its pull request closed."""
        closed = self.PULL | {"state": "closed", "closed_at": "2026-12-22T20:42:30Z"}
        moved = self.PULL | {"head": self.PULL["head"] | {"sha": self.OTHER_HEAD}}
        older = closed | {"number": 5, "closed_at": "2026-12-21T08:00:00Z"}
        gone = "Pull request 7 is no longer open"
        went = f"The head of pull request 7 moved from {self.WAKE_HEAD} to {self.OTHER_HEAD}"
        stale: dict[str, tuple[dict[str, object], list[str]]] = {
            "closed": (self._wake_case(known=[closed, older]), [gone]),
            "new head": (self._wake_case(listed=[moved], known=[moved, older]), [went]),
            "new head, then closed": (self._wake_case(known=[moved | closed | {"head": moved["head"]}]), [gone, went]),
            "closed after the list": (self._wake_case(listed=[self.PULL], get=closed), [gone]),
            "new head after the list": (self._wake_case(listed=[self.PULL], get=moved), [went]),
        }
        out = self._run_resolve({name: case for name, (case, _) in stale.items()})
        for name, (_, reasons) in stale.items():
            with self.subTest(stale=name):
                result = out[name]
                self.assertEqual((result["failed"], result["outputs"]), ([], {"stale": "true"}))
                self.assertEqual(len(result["notices"]), 1)
                for text in (result["notices"][0], result["summary"]):
                    self.assertIn("; ".join(reasons) + f". {self.WAKE_HEAD} was not analysed.", text)
                # A closed pull request cannot be dispatched, so only an open one gets the command.
                self.assertEqual("pull_request_number=7" in result["notices"][0], gone not in reasons)
        self.assertEqual([asked["state"] for asked in out["closed"]["lists"]], ["open", "all"])
        for asked in out["closed"]["lists"]:
            self.assertEqual((asked["head"], asked["base"]), ("O:batch/desk-1", "main"))

    def test_a_stale_run_skips_every_later_step_and_job(self) -> None:
        blocks = _workflow_job_blocks("codeql.yml")
        prepare = blocks["prepare"]
        condition = "${{ steps.target.outputs.stale != 'true' }}"
        names = [line.strip()[len("- name: "):] for line in prepare if line.startswith("      - name: ")]
        later = names[names.index("Resolve exact PR or default-branch target") + 1:]
        self.assertEqual({name: _step_fields("\n".join(_required(_ci_step(prepare, name), name))).get("if")
                          for name in later},
                         {"Fetch and validate the exact source tree": condition,
                          "Decide whether the change can affect the analysis": condition,
                          "Retain source data for isolated CodeQL jobs": "${{ steps.scope.outputs.scan == 'true' }}"})
        # Nothing but the resolve step may say so, and the scope step, which it skips, is what names a scan.
        self.assertEqual(self.text.count('core.setOutput("stale", "true");'), 1)
        self.assertIn("      scan: ${{ steps.scope.outputs.scan }}", prepare)
        context: dict[str, object] = {
            "github": {"event_name": "workflow_run", "repository": THIS_REPOSITORY, "event": {}},
            "needs": {"prepare": {"result": "success", "outputs": {"scan": ""}}, "analyze": {"result": "skipped"}}}
        for job in ("analyze", "upload"):
            with self.subTest(job=job):
                self.assertFalse(_actions_eval(_job_if(blocks[job]), context))

    def test_a_target_that_is_not_stale_still_resolves_or_fails(self) -> None:
        """#5781 is about a pull request that closed or moved on, and nothing else: a run of no pull request, bad
        input, an API error and a dispatch that names a closed pull request must fail as before."""
        closed: dict[str, Any] = self.PULL | {"state": "closed", "closed_at": "2026-12-22T20:42:30Z"}
        later = self.PULL | {"created_at": "2026-12-22T20:33:21Z"}
        moved = self.PULL | {"head": self.PULL["head"] | {"sha": self.OTHER_HEAD}}
        dispatch: dict[str, object] = {"event": "workflow_dispatch", "payload": {"inputs": {"pull_request_number": 7}}}
        unmapped = "does not map to exactly one open PR"
        source = "did not identify an exact source repository, branch, and head SHA"
        broken: dict[str, tuple[dict[str, object], str]] = {
            "no pull request": (self._wake_case(), unmapped),
            "later at the same commit": (self._wake_case(listed=[later], get=later), unmapped),
            "later at another commit": (self._wake_case(known=[later | {"head": moved["head"]}]), unmapped),
            "opened and closed later": (self._wake_case(known=[closed | {"created_at": later["created_at"]}]), unmapped),
            "unknown opening time": (self._wake_case(known=[closed | {"created_at": None}]), unmapped),
            "unknown wake time with a moved head": (self._wake_case(known=[moved], run={"created_at": None}), unmapped),
            "only one that closed before the wake": (
                self._wake_case(known=[closed | {"closed_at": "2026-12-22T20:33:19Z"}]), unmapped),
            "another repository's branch of that name": (
                self._wake_case(known=[closed | {"head": closed["head"] | {"repo": {"full_name": "x/R"}}}]), unmapped),
            "a deleted fork's branch of that name": (
                self._wake_case(known=[closed | {"head": closed["head"] | {"repo": None}}]), unmapped),
            "no creation time": (self._wake_case(known=[closed], run={"created_at": None}), unmapped),
            "two at the exact head": (self._wake_case(listed=[self.PULL, self.PULL]), unmapped),
            "open at the exact head in the second list alone": (self._wake_case(known=[self.PULL]), unmapped),
            "malformed head SHA": (self._wake_case(known=[closed], run={"head_sha": "abc"}), source),
            "no head repository": (self._wake_case(known=[closed], run={"head_repository": None}), source),
            "another event": (self._wake_case(known=[closed], run={"event": "push"}), "did not originate"),
            "first list refused": (self._wake_case(listed=403, known=[closed]), "status 403"),
            "second list refused": (self._wake_case(known=403), "status 403"),
            "second list down": (self._wake_case(known=502), "status 502"),
            "pull request refused": (self._wake_case(listed=[self.PULL], get=403), "status 403"),
            "answer without a head SHA": (
                self._wake_case(listed=[self.PULL], get=self.PULL | {"head": {}}), "exact merge commit"),
            "retargeted": (
                self._wake_case(listed=[self.PULL], get=self.PULL | {"base": self.PULL["base"] | {"ref": "x"}}),
                "default branch"),
            "no merge commit": (
                self._wake_case(listed=[self.PULL], get=self.PULL | {"merge_commit_sha": None}), "exact merge commit"),
            "dispatch names a closed one": (dispatch | {"get": closed}, "pull request 7 is not open"),
            "dispatch refused": (dispatch | {"get": 404}, "status 404"),
        }
        good: dict[str, dict[str, object]] = {
            "wake": self._wake_case(listed=[self.PULL], get=self.PULL), "dispatch": dispatch | {"get": self.PULL}}
        out = self._run_resolve({name: case for name, (case, _) in broken.items()} | good)
        for name, (_, message) in broken.items():
            with self.subTest(broken=name):
                result = out[name]
                self.assertEqual((len(result["failed"]), result["outputs"], result["notices"]), (1, {}, []))
                self.assertIn(message, result["failed"][0])
        for name in good:
            with self.subTest(good=name):
                self.assertEqual((out[name]["failed"], out[name]["notices"]), ([], []))
                self.assertEqual(out[name]["outputs"], {
                    "kind": "pull-request", "ref": "refs/pull/7/merge", "sha": "c" * 40, "pr_number": "7",
                    "base_sha": "b" * 40, "head_sha": self.WAKE_HEAD})

    def test_pull_request_route_text_is_unchanged(self) -> None:
        for fragment in (
            'if (context.eventName === "workflow_run") {',
            'if (!run || run.event !== "pull_request") {',
            "const { data: matches } = await github.rest.pulls.list({",
            '"+refs/pull/${PR_NUMBER}/merge:refs/candidate/merge"',
            'if [ "${TARGET_KIND}" = "pull-request" ]; then',
            'core.setOutput("ref", `refs/pull/${number}/merge`);',
            'if (kind === "pull-request") {',
        ):
            with self.subTest(fragment=fragment):
                self.assertEqual(self.text.count(fragment), 1, fragment)

    def test_every_route_shares_one_analysis_configuration_and_category_scheme(self) -> None:
        self.assertEqual(self.text.count('category: "/language:${{ matrix.language }}/"'), 1)
        self.assertEqual(self.text.count("upload: never"), 1)
        self.assertEqual(self.text.count("trap-caching: false"), 1)
        self.assertEqual(self.text.count("disable-default-queries: false"), 1)
        self.assertEqual(self.text.count("build-mode: none"), 1)

    def test_merge_group_wake_route_analyses_the_queue_commit_as_data(self) -> None:
        self.assertNotIn("ref: ${{ github.sha }}", self.text)
        self.assertNotIn("ref: ${{ github.event.pull_request.head.sha", self.text)
        self.assertEqual(
            self.text.count('if (context.eventName === "workflow_run" && context.payload.workflow_run?.event === "merge_group") {'),
            1,
        )
        self.assertIn('kind === "merge-group"', self.text)
        self.assertIn('elif [ "${TARGET_KIND}" = "merge-group" ]; then', self.text)
        self.assertIn('"+${TARGET_REF}:refs/candidate/merge"', self.text)
        # Upload is by the queue ref and the group SHA, with the same categories as every route.
        self.assertIn("commit_sha: targetSha,", self.text)
        self.assertIn("ref: targetRef,", self.text)

    def test_merge_group_wake_route_checks_the_queue_ref_before_and_after_analysis(self) -> None:
        # Before analysis: the queue ref must name the commit the wake ran on.
        self.assertIn("queued.object.sha !== run.head_sha", self.text)
        # Before upload: the same check against the group SHA carried into the upload job.
        self.assertIn("queued.object.sha !== targetSha", self.text)
        # {ref} percent-encodes the slashes of a queue name (heads%2Fgh-readonly-queue...),
        # so the queue ref is always read through the reserved {+ref} expansion.
        self.assertEqual(
            self.text.count('github.request("GET /repos/{owner}/{repo}/git/ref/{+ref}", {'), 2)
        self.assertNotIn("git/ref/{ref}", self.text)
        # Only this repository's own queue branches are accepted.
        self.assertIn("/^gh-readonly-queue\\/[A-Za-z0-9._\\/-]+$/", self.text)
        self.assertEqual(
            self.text.count("headRepository?.full_name?.toLowerCase() !== `${context.repo.owner}/${context.repo.repo}`.toLowerCase()"),
            1,
        )

    def test_reserved_provenance_context_is_not_named_here(self) -> None:
        self.assertNotIn("Trusted provenance attestation", self.text)


class CodeqlOneCopyTests(unittest.TestCase):
    """The C/C++ and Python legs analyse the candidate's copy alone, not the default-branch checkout beside it.

    With build-mode none these extractors index the job's whole working directory, not only
    the source root. The analyze job checks out the default branch there and downloads the
    candidate's copy into codeql-source/, so the dispatched run 50521624738 indexed every
    C/C++ file and Python module twice, and a candidate source could be analysed against the
    checkout's copy of a header (#5132). Before CodeQL starts, these legs must leave only the
    checkout's .git and the candidate's copy.
    """

    STEP = "Leave only the candidate's copy in the working directory"
    #: What the default-branch checkout tracks in this sample.
    CHECKOUT = (
        ".github/workflows/codeql.yml",
        "Makefile",
        "src/core/nk_a.c",
        "src/core/nk_a.h",
        "tools/ci_paths.py",
    )

    def setUp(self) -> None:
        self.analyze = _workflow_job_blocks("codeql.yml")["analyze"]

    def _step(self) -> list[str]:
        step = _ci_step(self.analyze, self.STEP)
        self.assertIsNotNone(step, "the C/C++ and Python legs must empty the checkout before CodeQL starts")
        assert step is not None
        return step

    def _run(self, copy: Sequence[str] | None, *, untracked: Sequence[str] = (),
             ) -> tuple[subprocess.CompletedProcess[str], list[str]]:
        """Run the step's own script where the job runs it; return what it left there.

        The working directory is a checkout that tracks ``CHECKOUT``, holding ``copy`` under
        codeql-source/ (no such directory when it is None) and ``untracked`` beside it,
        neither known to git.
        """
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        script = _step_script("\n".join(self._step()))
        # No variable of an enclosing git command (a hook runs these tests) may point this
        # run at another repository.
        env = {name: value for name, value in os.environ.items() if not name.upper().startswith("GIT_")}
        env.update({"GIT_CONFIG_GLOBAL": os.devnull, "GIT_CONFIG_SYSTEM": os.devnull})
        # Git for Windows' bash rewrites an argument that starts with "/" into a Windows path;
        # the hosted bash passes the sparse pattern to git as written.
        env.update({"MSYS_NO_PATHCONV": "1", "MSYS2_ARG_CONV_EXCL": "*"})
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary) / "work"
            root.mkdir()
            env["GIT_CEILING_DIRECTORIES"] = _bash_path(temporary)

            def write(relative: str) -> None:
                target = root / relative
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text("x\n", encoding="utf-8")

            def git(*args: str) -> str:
                return subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid",
                                       "-c", "commit.gpgsign=false", *args], cwd=root, env=env, check=True,
                                      capture_output=True, text=True).stdout.strip()

            git("init", "-q", "-b", "main")
            for relative in self.CHECKOUT:
                write(relative)
            git("add", "-A")
            git("commit", "-q", "-m", "the default branch")
            head = git("rev-parse", "HEAD")
            for relative in untracked:
                write(relative)
            if copy is not None:
                (root / "codeql-source").mkdir()
                for relative in copy:
                    write(f"codeql-source/{relative}")
            step = Path(temporary) / "step.sh"
            step.write_text(script, encoding="utf-8", newline="\n")
            done = subprocess.run([bash, _bash_path(step)], cwd=root, env=env, capture_output=True, text=True,
                                  encoding="utf-8", timeout=120, check=False)
            left = sorted(path.relative_to(root).as_posix() + ("/" if path.is_dir() else "")
                          for path in root.rglob("*") if ".git" not in path.relative_to(root).parts[:1])
            # The analysis reads the commit from the checkout's .git, so it must stay whole.
            self.assertEqual(git("rev-parse", "HEAD"), head, "the checkout's .git must stay")
            return done, left

    def test_the_c_cpp_and_python_legs_empty_the_checkout_before_codeql_starts(self) -> None:
        # The actions leg is left out: its extractor reads .github/workflows/ at the top of
        # the working directory only, so without the checkout it would find no workflow.
        step = "\n".join(self._step())
        self.assertIn("        if: ${{ matrix.language == 'c-cpp' || matrix.language == 'python' }}", step)
        names = [line.strip()[len("- name: "):] for line in self.analyze if line.strip().startswith("- name: ")]
        self.assertLess(names.index("Download materialized source data"), names.index(self.STEP))
        self.assertLess(names.index(self.STEP), names.index("Initialize CodeQL"))

    def test_only_the_checkouts_git_and_the_candidates_copy_are_left(self) -> None:
        done, left = self._run(["src/core/nk_a.c", "src/core/nk_a.h", "src/core/nk_b.c", "tools/ci_paths.py",
                                ".github/workflows/codeql.yml"])
        self.assertEqual(done.returncode, 0, done.stderr)
        # Every file of the copy stays, and nothing of the checkout is left beside it.
        self.assertEqual(
            left,
            [
                "codeql-source/",
                "codeql-source/.github/",
                "codeql-source/.github/workflows/",
                "codeql-source/.github/workflows/codeql.yml",
                "codeql-source/src/",
                "codeql-source/src/core/",
                "codeql-source/src/core/nk_a.c",
                "codeql-source/src/core/nk_a.h",
                "codeql-source/src/core/nk_b.c",
                "codeql-source/tools/",
                "codeql-source/tools/ci_paths.py",
            ],
        )

    def test_a_missing_copy_fails_the_leg(self) -> None:
        done, _ = self._run(None)
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("the materialized source directory is missing", done.stderr)

    def test_an_empty_copy_fails_the_leg(self) -> None:
        # Once the checkout is out of the way, an empty copy would leave CodeQL nothing at all.
        done, left = self._run([])
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("the materialized source directory is empty", done.stderr)
        self.assertEqual(left, ["codeql-source/"])

    def test_a_file_the_checkout_does_not_track_fails_the_leg(self) -> None:
        # A leftover of an earlier job on a runner that keeps its working directory: git does
        # not know it, so the sparse checkout leaves it, and the leg must not analyse beside it.
        done, left = self._run(["src/core/nk_a.c"], untracked=["stale/nk_old.c"])
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("the working directory still holds other files: stale", done.stderr)
        self.assertIn("stale/nk_old.c", left)


class CodeqlReadSourcesTests(unittest.TestCase):
    """Each source leg names the files of the candidate's copy that CodeQL did not read (#5827).

    The status page's file count leaves out files of 1,000,000 bytes or more although CodeQL
    analyses them, so it can neither show nor rule out a skipped file. The step compares the
    copy with the read files the SARIF result lists: a missing source fails the leg, a missing
    header or fragment is a named warning unless it is known to be unread.
    """

    STEP = "Require one complete SARIF result for this language"

    def _run(self, language: str, copy: Sequence[str], read: Sequence[str], *,
             query: str) -> subprocess.CompletedProcess[str]:
        """Run the step's own script on a copy of ``copy`` and a result that lists ``read`` under ``query``."""
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        step = _ci_step(_workflow_job_blocks("codeql.yml")["analyze"], self.STEP)
        assert step is not None

        def listed(descriptor: str, uri: str) -> dict[str, object]:
            location = {"physicalLocation": {"artifactLocation": {"uri": uri, "uriBaseId": "%SRCROOT%"}}}
            return {"descriptor": {"id": descriptor}, "locations": [location]}

        # The status page's own list names every file here: the step must not take it for the read files.
        notifications = [listed("cpp/baseline/expected-extracted-files", path) for path in copy]
        notifications += [listed(query, uri) for uri in read]
        document = {"version": "2.1.0", "runs": [
            {"results": [], "invocations": [{"toolExecutionNotifications": notifications}]}]}
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary) / "work"
            for relative in copy:
                target = root / "codeql-source" / relative
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text("x\n", encoding="utf-8")
            results = Path(temporary) / "sarif"
            results.mkdir()
            (results / "result.sarif").write_text(json.dumps(document), encoding="utf-8")
            script = Path(temporary) / "step.sh"
            script.write_text(_step_script("\n".join(step)), encoding="utf-8", newline="\n")
            env = {**os.environ, "SARIF_DIR": str(results), "LANGUAGE": language}
            done = subprocess.run([bash, _bash_path(script)], cwd=root, env=env, capture_output=True, text=True,
                                  encoding="utf-8", timeout=120, check=False)
            written = json.loads((root / "codeql-sarif" / f"{language}.sarif").read_text(encoding="utf-8"))
            self.assertEqual(written["runs"][0]["automationDetails"]["id"], f"/language:{language}/")
            return done

    LEGS = (
        ("c-cpp", "cpp/diagnostics/successfully-extracted-files", ("src/a.c", "src/b.cpp")),
        ("java-kotlin", "java/diagnostics/successfully-extracted-files", ("android/A.java", "android/B.java")),
        ("python", "py/diagnostics/successfully-extracted-files", ("tools/a.py", "tools/b.py")),
    )

    def test_a_result_that_read_every_source_passes(self) -> None:
        for language, query, sources in self.LEGS:
            with self.subTest(language=language):
                # A file of another language is not this leg's business.
                done = self._run(language, [*sources, "README.md", "src/x.S"], sources, query=query)
                self.assertEqual(done.returncode, 0, done.stderr)
                self.assertIn("CodeQL read all 2 sources", done.stdout)
                self.assertNotIn("::warning", done.stdout)

    def test_a_source_that_was_not_read_fails_the_leg_by_name(self) -> None:
        for language, query, sources in self.LEGS:
            with self.subTest(language=language):
                done = self._run(language, sources, sources[:1], query=query)
                self.assertNotEqual(done.returncode, 0)
                self.assertIn(f"CodeQL did not read these sources:\n  '{sources[1]}'", done.stderr)
                self.assertNotIn(sources[0], done.stderr)

    def test_a_result_without_the_list_of_read_files_fails_the_leg(self) -> None:
        for language, _, sources in self.LEGS:
            with self.subTest(language=language):
                done = self._run(language, sources, sources, query="other/diagnostics/renamed")
                self.assertNotEqual(done.returncode, 0)
                self.assertIn("does not list the files CodeQL read", done.stderr)

    def test_an_unread_header_is_a_named_warning_unless_it_is_known(self) -> None:
        query = self.LEGS[0][1]
        copy = ["src/a.c", "src/a.h", "src/new.h", "src/new.inc", "src/rt/env_registry.h", "third_party/x/gpu.h"]
        done = self._run("c-cpp", copy, ["src/a.c", "src/a.h"], query=query)
        self.assertEqual(done.returncode, 0, done.stderr)
        warned = re.findall(r"(?m)^::warning [^:]*::'([^']+)'", done.stdout)
        self.assertEqual(warned, ["src/new.h", "src/new.inc"])
        for known in ("src/rt/env_registry.h", "third_party/x/gpu.h"):
            self.assertIn(f"not read, as expected: '{known}'", done.stdout)

    def test_names_are_compared_after_uri_decoding(self) -> None:
        # CodeQL writes "a b%.c" as "a%20b%25.c".
        done = self._run("c-cpp", ["src/a b%.c"], ["src/a%20b%25.c"], query=self.LEGS[0][1])
        self.assertEqual(done.returncode, 0, done.stderr)

    def test_a_java_file_without_a_class_is_not_required(self) -> None:
        done = self._run("java-kotlin", ["p/A.java", "p/package-info.java"], ["p/A.java"], query=self.LEGS[1][1])
        self.assertEqual(done.returncode, 0, done.stderr)

    def test_the_actions_leg_has_no_source_to_compare(self) -> None:
        done = self._run("actions", ["src/a.c"], [], query="actions/diagnostics/successfully-extracted-files")
        self.assertEqual(done.returncode, 0, done.stderr)


class ClusterFuzzLiteWiringTests(unittest.TestCase):
    """The one fuzz target runs on a pull request only when its inputs change, and nightly."""

    def setUp(self) -> None:
        self.text = _workflow_text("clusterfuzzlite.yml")
        self.on_block = _on_block(self.text)

    def _paths(self) -> list[str]:
        start = self.on_block.index("    paths:")
        paths = []
        for line in self.on_block[start + 1:]:
            if not line.startswith("      - "):
                break
            paths.append(line.strip()[2:].strip('"'))
        return paths

    def test_pull_request_runs_only_for_the_fuzzed_inputs(self) -> None:
        self.assertEqual(
            self._paths(),
            [
                "src/core/nk_json.c",
                "src/core/nk_json.h",
                "tests/fuzzers/**",
                ".clusterfuzzlite/**",
                ".github/workflows/clusterfuzzlite.yml",
            ],
        )

    def test_every_file_the_fuzz_build_compiles_is_a_trigger(self) -> None:
        build = (ROOT / ".clusterfuzzlite" / "build.sh").read_text(encoding="utf-8")
        compiled = re.findall(r"-c (\S+\.c) ", build)
        self.assertIn("src/core/nk_json.c", compiled)
        for source in compiled:
            with self.subTest(source=source):
                self.assertTrue(
                    any(fnmatch.fnmatchcase(source, pattern.replace("**", "*")) for pattern in self._paths()),
                    source,
                )
        parser = (ROOT / "src" / "core" / "nk_json.c").read_text(encoding="utf-8")
        for header in re.findall(r'#include "([^"]+)"', parser):
            with self.subTest(header=header):
                self.assertIn(f"src/core/{header}", self._paths())

    def test_a_pull_request_fuzzes_without_an_api_token(self) -> None:
        """The action's artifact search can page without end and spend the hourly GITHUB_TOKEN budget
        every workflow shares. A refused token ends each search at its first request. The runs that
        save and extend the corpus keep the real one."""
        block = "\n".join(_workflow_job_blocks("clusterfuzzlite.yml")["nk-json"])
        step = _named_step(block, "Run changed-code fuzzing")

        def value(name: str, event: str) -> object:
            found = re.findall(rf"(?m)^ {{10}}{name}: \$\{{\{{ (.+) \}}\}}$", step)
            self.assertEqual(len(found), 1, name)
            return _actions_value(
                found[0], {"github": {"event_name": event}, "secrets": {"GITHUB_TOKEN": "real-token"}})

        for event, token, mode in (
            # Not empty: an empty value could be read as an anonymous request, which is answered.
            ("pull_request", "none", "code-change"),
            ("schedule", "real-token", "batch"),
            ("workflow_dispatch", "real-token", "batch"),
        ):
            with self.subTest(event=event):
                self.assertEqual(value("github-token", event), token)
                self.assertEqual(value("mode", event), mode)
        # No other way in: the action reads the token from this input's environment variable.
        self.assertNotRegex(step, r"(?m)^ {8}env:")
        self.assertNotRegex(self.text, r"(?m)^\s*GITHUB_TOKEN:")

    def test_the_image_copies_only_the_fuzzed_inputs(self) -> None:
        """Docker uses the checkout as the build context, so `COPY .` bakes whatever a local
        working tree holds (build/, logs/, oracle/, place_game_here/, keys/) into an image
        layer; only the files the fuzz target compiles may enter it."""
        dockerfile = (ROOT / ".clusterfuzzlite" / "Dockerfile").read_text(encoding="utf-8")
        copy_lines = [line for line in dockerfile.splitlines() if line.startswith("COPY ")]
        self.assertTrue(copy_lines, dockerfile)
        copied: set[str] = set()
        for line in copy_lines:
            sources = line.split()[1:-1]
            self.assertNotIn(".", sources, "the image must not copy the whole build context")
            copied.update(sources)
        build = (ROOT / ".clusterfuzzlite" / "build.sh").read_text(encoding="utf-8")
        needed = set(re.findall(r"-c (\S+\.c) ", build))
        needed |= {f"src/core/{header}" for header
                   in re.findall(r'#include "([^"]+)"',
                                 (ROOT / "src" / "core" / "nk_json.c").read_text(encoding="utf-8"))}
        self.assertTrue(needed)
        for source in sorted(needed):
            with self.subTest(source=source):
                self.assertIn(source, copied, f"{source} must be copied into the image")

    def test_nightly_and_manual_runs_fuzz_without_a_diff(self) -> None:
        on_text = "\n".join(self.on_block)
        self.assertIn("  schedule:", on_text)
        self.assertIn("  workflow_dispatch:", on_text)
        self.assertIn("mode: ${{ github.event_name == 'pull_request' && 'code-change' || 'batch' }}", self.text)

    def test_a_hang_ends_at_a_step_limit_and_fails_the_check(self) -> None:
        """#5444: a hung artifact lookup in `Build fuzzers` ran to the job's old 20-minute limit."""
        block = "\n".join(_workflow_job_blocks("clusterfuzzlite.yml")["nk-json"])
        steps = {name: _named_step(block, name) for name in re.findall(r"(?m)^ {6}- name: (.+)$", block)}
        self.assertEqual(len(steps), len(re.findall(r"(?m)^ {6}- ", block)), "every step has a name")
        limits = {}
        for name, step in steps.items():
            found = re.findall(r"(?m)^ {8}timeout-minutes: (\d+)$", step)
            self.assertEqual(len(found), 1, f"{name}: expected one step-level timeout-minutes")
            limits[name] = int(found[0])
        self.assertEqual(limits, {"Build fuzzers": 6, "Run changed-code fuzzing": 8})
        job_limits = [int(value) for value in re.findall(r"(?m)^ {4}timeout-minutes: (\d+)$", block)]
        self.assertEqual(job_limits, [16])
        self.assertGreaterEqual(job_limits[0], sum(limits.values()))
        # The fuzzing step's limit leaves room for the longest configured run.
        seconds = re.findall(r"(?m)^ {10}fuzz-seconds: .*&& (\d+) \|\| (\d+) \}\}$", block)
        self.assertEqual(len(seconds), 1)
        self.assertGreater(limits["Run changed-code fuzzing"] * 60, max(int(value) for value in seconds[0]))
        # A limit that is reached must turn the check red.
        self.assertNotIn("continue-on-error", self.text)
        self.assertNotIn("dry-run", self.text)

    def test_the_build_skips_the_coverage_lookup(self) -> None:
        # Nothing here uploads a coverage report, so the lookup can only find nothing or hang.
        # It would choose between targets, and there is one: a second one reopens the choice.
        block = "\n".join(_workflow_job_blocks("clusterfuzzlite.yml")["nk-json"])
        self.assertIn("\n          keep-unaffected-fuzz-targets: true\n", _named_step(block, "Build fuzzers"))
        self.assertNotRegex(self.text, r"(?m)^\s*(mode|sanitizer): .*coverage")
        build = (ROOT / ".clusterfuzzlite" / "build.sh").read_text(encoding="utf-8")
        self.assertEqual(re.findall(r'-o "\$OUT/([^"]+)"', build), ["nk_json_fuzzer"])

    def test_the_check_is_not_a_trust_verdict_producer(self) -> None:
        # A pull request that does not start it must not be left waiting on it.
        verdict = (ROOT / "tools" / "ci_trust_verdict.py").read_text(encoding="utf-8")
        self.assertNotIn("clusterfuzzlite", verdict.lower())


class MergeQueueWakeWiringTests(unittest.TestCase):
    """The CodeQL wake signals merge groups too. It stays signal-only and keys its runs by ref."""

    def setUp(self) -> None:
        self.wake = _workflow_text("codeql-wake.yml")

    def test_wake_triggers_on_pull_requests_and_merge_groups(self) -> None:
        self.assertEqual(
            _on_block(self.wake),
            [
                "  pull_request:",
                "    types: [opened, synchronize, reopened]",
                "  merge_group:",
                "    types: [checks_requested]",
            ],
        )

    def test_wake_keys_merge_group_runs_by_ref_not_by_an_empty_number(self) -> None:
        self.assertIn(
            "  group: codeql-wake-${{ github.event.pull_request.number || github.ref }}\n",
            self.wake,
        )
        self.assertNotIn("codeql-wake-${{ github.event.pull_request.number }}\n", self.wake)
        self.assertIn("cancel-in-progress: true", self.wake)

    def test_wake_stays_signal_only_and_keeps_its_exact_name(self) -> None:
        self.assertIn("name: CodeQL wake\n", self.wake)
        self.assertIn("permissions: {}\n", self.wake)
        self.assertNotIn("actions/checkout", self.wake)
        self.assertNotIn("actions/upload-artifact", self.wake)


# Read-only snapshot of the live `main-minimal` ruleset (id 20662430, last updated
# 2026-10-13T01:50:04-04:00), taken 2026-10-15 with
# `gh api repos/Jstar269/nakagawa-recomp/rulesets/20662430`. Refresh it only by reading the
# ruleset again; nothing in the repository writes to GitHub. Each value is the integration id
# the ruleset pins for that context (15368 is GitHub Actions).
class MainRulesetSnapshot(TypedDict):
    strict_required_status_checks_policy: bool
    required_status_checks: dict[str, int]


MAIN_RULESET_SNAPSHOT: MainRulesetSnapshot = {
    "strict_required_status_checks_policy": True,
    "required_status_checks": {
        "Trusted CI verdict": 15368,
        "CodeQL": 57789,
    },
}

# Not a required check until its producer identity is bound (docs/PROVENANCE_MERGE_GATE.md,
# Maintainer configuration, item 3). Adding it requires that proof, not only this edit.
TRUSTED_PROVENANCE_CONTEXT = "Trusted provenance attestation"


def _prose(text: str) -> str:
    """Collapse line breaks and runs of spaces so a sentence can be matched as one string."""
    return re.sub(r"\s+", " ", text)


def _backticked(fragment: str) -> set[str]:
    return set(re.findall(r"`([^`]+)`", fragment))


class PolicyDeltaLookupWiringTests(unittest.TestCase):
    """Both trusted attestation routes prefer exact nested deltas and retain flat fallback."""

    WORKFLOWS = (
        "provenance-attestation.yml",
        "provenance-attestation-merge-group.yml",
    )

    def test_nested_lookup_precedes_legacy_flat_fallback(self) -> None:
        for name in self.WORKFLOWS:
            with self.subTest(workflow=name):
                text = _workflow_text(name)
                nested_assignment = text.index(
                    'nested_policy_dir="docs/provenance/policy-deltas/${candidate_policy_sha}/${base_policy_sha}"'
                )
                nested_candidate = text.index('${nested_policy_dir}/candidate-policy.json?ref=${authority_sha}')
                nested_authority = text.index('${nested_policy_dir}/policy-delta-authority.json?ref=${authority_sha}')
                nested_candidate_nonempty = text.index(
                    'test -s "${RUNNER_TEMP}/trusted/candidate-policy.json"', nested_authority,
                )
                nested_authority_nonempty = text.index(
                    'test -s "${RUNNER_TEMP}/trusted/policy-delta-authority.json"', nested_authority,
                )
                fallback_assignment = text.index('policy_dir="${flat_policy_dir}"')
                flat_candidate = text.index('${policy_dir}/candidate-policy.json?ref=${authority_sha}',
                                            fallback_assignment)
                flat_authority = text.index('${policy_dir}/policy-delta-authority.json?ref=${authority_sha}',
                                            fallback_assignment)
                self.assertLess(nested_assignment, nested_candidate)
                self.assertLess(nested_candidate, nested_authority)
                self.assertLess(nested_authority, nested_candidate_nonempty)
                self.assertLess(nested_candidate_nonempty, nested_authority_nonempty)
                self.assertLess(nested_authority_nonempty, fallback_assignment)
                self.assertLess(fallback_assignment, flat_candidate)
                self.assertLess(flat_candidate, flat_authority)
                self.assertIn('policy_dir="${nested_policy_dir}"', text)
                self.assertIn('policy_dir="${flat_policy_dir}"', text)
                self.assertIn('test -s "${RUNNER_TEMP}/trusted/candidate-policy.json"', text)
                self.assertIn('test -s "${RUNNER_TEMP}/trusted/policy-delta-authority.json"', text)

    # The stand-in for `gh api`: it answers each nested (both digests) or flat (candidate digest
    # only) record with its content, nothing, or gh's own error line for an HTTP status.
    GH_STUB = (
        '#!/bin/bash\nfor url; do :; done\necho "$url" >> "$NK_TEST_LOG"\n'
        'case "$url" in\n'
        '  *"/$NK_TEST_BASE/"*candidate-policy.json*) answer="$NK_TEST_NESTED_CANDIDATE" ;;\n'
        '  *"/$NK_TEST_BASE/"*) answer="$NK_TEST_NESTED_AUTHORITY" ;;\n'
        '  *) answer="$NK_TEST_FLAT" ;;\n'
        'esac\n'
        'case "$answer" in\n'
        '  ok) echo "{\\"record\\": \\"$url\\"}" ;;\n'
        '  empty) ;;\n'
        '  *) echo "gh: request failed (HTTP $answer)" >&2; exit 1 ;;\n'
        'esac\n'
    )

    def _legacy_lookup(self, nested_candidate: str, nested_authority: str,
                       flat: str) -> tuple[int, str, list[str], str]:
        """Run the workflows' own V1/V2 lookup against the stub; return its status, outputs, URLs and stderr."""
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        snippets = set()
        for name in self.WORKFLOWS:
            text = _workflow_text(name)
            begin, end = "# legacy-policy-delta-lookup:begin", "# legacy-policy-delta-lookup:end"
            self.assertEqual((text.count(begin), text.count(end)), (1, 1), name)
            snippets.add(textwrap.dedent(text[text.index(begin):text.index(end)]))
        self.assertEqual(len(snippets), 1, "the two lookups must not drift apart")
        holder = tempfile.TemporaryDirectory()
        self.addCleanup(holder.cleanup)
        scratch = Path(holder.name)
        (scratch / "bin").mkdir()
        (scratch / "trusted").mkdir()
        stub = scratch / "bin" / "gh"
        stub.write_bytes(self.GH_STUB.encode("utf-8"))
        stub.chmod(0o755)
        for name in ("log", "output"):
            (scratch / name).write_text("", encoding="utf-8")
        env = {
            **os.environ,
            "NK_TEST_STUBS": _bash_path(scratch / "bin"), "NK_TEST_LOG": _bash_path(scratch / "log"),
            "NK_TEST_BASE": "b" * 64, "NK_TEST_NESTED_CANDIDATE": nested_candidate,
            "NK_TEST_NESTED_AUTHORITY": nested_authority, "NK_TEST_FLAT": flat,
            "RUNNER_TEMP": _bash_path(scratch), "GITHUB_OUTPUT": _bash_path(scratch / "output"),
            "TRUSTED_REPO": "example/authority", "authority_sha": "a" * 40,
            "candidate_policy_sha": "c" * 64, "base_policy_sha": "b" * 64,
        }
        script = 'export PATH="$NK_TEST_STUBS:$PATH"\nset -euo pipefail\n' + snippets.pop()
        done = subprocess.run([bash, "-c", script], capture_output=True, text=True, env=env, timeout=60, check=False)
        return (done.returncode, (scratch / "output").read_text(encoding="utf-8"),
                (scratch / "log").read_text(encoding="utf-8").splitlines(), done.stderr)

    def test_only_a_confirmed_absence_of_the_nested_record_takes_the_flat_layout(self) -> None:
        """Failing-before (audit 2026-11-17 F-324e15c6): any error on a nested fetch (a 5xx, a rate-limit 403,
        a network failure) fell through to the flat record, so a transient error fetched a different record
        and the job reported a misleading verdict instead of the lookup error. V4 and V3 already fell back
        on a 404 alone."""
        nested = "docs/provenance/policy-deltas/" + "c" * 64 + "/" + "b" * 64 + "/"
        flat = "docs/provenance/policy-deltas/" + "c" * 64 + "/"
        for answers, took in ((("ok", "ok", "404"), nested), (("404", "ok", "ok"), flat),
                              (("ok", "404", "ok"), flat), (("empty", "empty", "ok"), flat)):
            with self.subTest(answers=answers):
                code, output, urls, err = self._legacy_lookup(*answers)
                self.assertEqual(code, 0, err)
                self.assertTrue(urls[-1].startswith(f"repos/example/authority/contents/{took}"), urls)
                self.assertIn("trusted_candidate_policy=", output)
                self.assertIn("policy_delta_authority=", output)
        for answers in (("502", "ok", "ok"), ("403", "ok", "ok"), ("ok", "500", "ok"), ("ok", "403", "ok")):
            with self.subTest(answers=answers):
                code, output, urls, err = self._legacy_lookup(*answers)
                self.assertEqual(code, 1)
                self.assertEqual(output, "")
                self.assertIn(f"(HTTP {next(answer for answer in answers if answer != 'ok')})", err)
                self.assertIn("failed for a reason other than its absence", err)
                self.assertEqual([url for url in urls if not url.count("b" * 64)], [], "the flat layout was read")
        # No record in either layout: the step fails on the flat fetch, as before.
        self.assertEqual(self._legacy_lookup("404", "ok", "404")[0], 1)


class WorkflowJobLimitsTests(unittest.TestCase):
    """Every job carries its own time limit, and a newer push to a pull request stops its older scan."""

    def test_every_job_sets_a_time_limit(self) -> None:
        # Failing-before (audit 2026-11-17 F-63908bf6): the OSV-Scanner and Scorecard jobs had none, so a hung
        # scan held a runner for GitHub's six-hour default. A job that calls a reusable workflow takes the
        # limits of that workflow's own jobs.
        workflows = sorted((ROOT / ".github" / "workflows").glob("*.y*ml"))
        self.assertTrue(workflows, "no workflow files were discovered")
        for path in workflows:
            with self.subTest(workflow=path.name):
                jobs = _workflow_job_blocks(path.name)
                self.assertTrue(jobs, "no jobs were parsed from the workflow")
                for job, block in jobs.items():
                    with self.subTest(job=job):
                        self.assertTrue(any(re.match(r"^ {4}(timeout-minutes|uses):", line) for line in block))

    def test_a_newer_pull_request_push_cancels_its_older_osv_scan(self) -> None:
        # Failing-before: no concurrency group, so every push started another scan while the older ones ran on.
        # Every run that is not a pull request's is a group of its own, so a landing never cancels a scan.
        code = _uncommented(_workflow_text("osv-scanner.yml"))
        self.assertIn("\nconcurrency:\n"
                      "  group: osv-scanner-${{ github.event.pull_request.number || format('run-{0}', github.run_id) }}\n"
                      "  cancel-in-progress: true\n", code)


class WorkflowDigestGuardTests(unittest.TestCase):
    """A SHA or digest a workflow puts into a ref, a URL or a path is exactly that many lowercase hex digits."""

    #: Each value checked before it is used: (workflow, variable, hex digits).
    GUARDED = (
        ("codeql.yml", "TARGET_SHA", 40), ("codeql.yml", "tree_sha", 40),
        ("provenance-attestation-merge-group.yml", "HEAD_SHA", 40),
        ("provenance-attestation-merge-group.yml", "base_sha", 40),
        ("provenance-attestation-merge-group.yml", "authority_sha", 40),
        ("provenance-attestation-merge-group.yml", "value", 64),
        ("provenance-attestation-merge-group.yml", "v4_name", 64),
        ("provenance-attestation-merge-group.yml", "v3_name", 64),
        ("provenance-attestation.yml", "value", 64),
        ("provenance-attestation.yml", "v4_name", 64),
        ("provenance-attestation.yml", "v3_name", 64),
    )
    # The strict form, and the case-glob form it replaced: [0-9a-f]* matches a hex digit followed by anything.
    STRICT = re.compile(r'(?m)^ *\[\[ "\$\{(\w+)\}" =~ \^\[0-9a-f\]\{(\d+)\}\$ \]\] \|\| \{ echo "[^"]*" >&2; exit 1; \}$')
    CASE = re.compile(r'(?m)^ *case "\$\{(\w+)\}" in\n *\[0-9a-f\]\*\) \[ "\$\{#\1\}" -eq (\d+) \].*\n.*\n *esac$')

    def _guards(self, name: str) -> list[tuple[str, int, str]]:
        code = _uncommented(_workflow_text(name))
        return [(match.group(1), int(match.group(2)), textwrap.dedent(match.group(0)))
                for pattern in (self.STRICT, self.CASE) for match in pattern.finditer(code)]

    def test_no_workflow_takes_a_leading_hex_digit_for_a_hex_string(self) -> None:
        for path in sorted((ROOT / ".github" / "workflows").glob("*.y*ml")):
            with self.subTest(workflow=path.name):
                self.assertNotIn("[0-9a-f]*)", _uncommented(path.read_text(encoding="utf-8")))

    def test_each_guard_refuses_a_value_that_is_not_all_hex_when_run(self) -> None:
        """Failing-before (audit 2026-11-17 F-2acbba1c): each of these accepted ``a`` followed by any characters
        of the right length, '/', '?', '&' and spaces included, although the names go into refs and URLs."""
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        for name, variable, digits in self.GUARDED:
            guards = [script for found, length, script in self._guards(name) if (found, length) == (variable, digits)]
            with self.subTest(workflow=name, variable=variable):
                self.assertTrue(guards, "no guard for this value")
            cases = (("a" * digits, True), (("0123456789abcdef" * 4)[:digits], True),
                     ("a" + "/" * (digits - 1), False), (("a" + "x?& " * digits)[:digits], False),
                     ("A" * digits, False), ("a" * (digits - 1), False), ("a" * (digits + 1), False), ("", False))
            for script in guards:
                for value, accepted in cases:
                    with self.subTest(workflow=name, variable=variable, value=value):
                        done = subprocess.run([bash, "-c", "set -euo pipefail\n" + script], capture_output=True,
                                              text=True, env={**os.environ, variable: value}, timeout=60,
                                              check=False)
                        self.assertEqual(done.returncode == 0, accepted, done.stderr)


class MergeGroupTrustedAuditTests(unittest.TestCase):
    """The merge-group observation audits the group tree with the same trusted publication audit."""

    STEP = "Audit the candidate tree with the trusted publication audit"

    def test_the_group_commit_gets_the_trusted_publication_audit(self) -> None:
        """Failing-before (audit 2026-11-17 F-63173426): only the pull-request attestation ran the default
        branch's publication audit, so a group commit combining queued pull requests, and its binary waivers
        against the group's base, was never audited by the trusted copy."""
        pull_request = "\n".join(_workflow_job_blocks("provenance-attestation.yml")["attest"])
        group = "\n".join(_workflow_job_blocks("provenance-attestation-merge-group.yml")["attest-merge-group"])
        self.assertIn(f"      - name: {self.STEP}", group)
        step = _named_step(group, self.STEP)
        self.assertEqual(_step_script(step), _step_script(_named_step(pull_request, self.STEP)))
        self.assertIn("          HEAD_SHA: ${{ github.event.workflow_run.head_sha }}\n", step)
        self.assertIn("          BASE_SHA: ${{ steps.base.outputs.base_sha }}\n", step)
        self.assertNotIn("        if:", step)
        self.assertLess(group.index("      - name: Generate and verify ephemeral provenance controls"),
                        group.index(f"      - name: {self.STEP}"))
        explain = _named_step(group, "Explain the verdict in plain words")
        self.assertIn('&& [ ! -e "${RUNNER_TEMP}/tree-audit/passed" ]; then\n', explain)
        self.assertIn("### Trusted publication audit: FAIL", explain)


class PagesReferenceRuleTests(unittest.TestCase):
    """The site's local-reference rule lives in tools/test_site_mobile.py alone."""

    def test_the_pages_build_runs_the_one_reference_rule_before_the_browser_install(self) -> None:
        # Failing-before (audit 2026-11-17 F-59f5ade6): the workflow grepped the page with its own copy of the
        # rule, which LOCAL_REF mirrored by hand, and the same job ran the Python rule again.
        job = "\n".join(_workflow_job_blocks("pages.yml")["build"])
        self.assertNotIn("grep -oE", job)
        step = _named_step(job, "Check that every local reference resolves")
        self.assertIn("          NK_SITE_DIR: _site\n", step)
        self.assertIn("python -m unittest -v tools.test_site_mobile.SiteStaticTests.test_every_local_reference_is_"
                      "published\n", step)
        # Still before the browser download, so a missing file fails in seconds.
        self.assertLess(job.index("      - name: Set up Python"),
                        job.index("      - name: Check that every local reference resolves"))
        self.assertLess(job.index("      - name: Check that every local reference resolves"),
                        job.index("      - name: Install Playwright and its headless Chromium"))


class MainRulesetClaimsTests(unittest.TestCase):
    """The written claims about main's required checks, and the aggregate behind them, must match the snapshot."""

    def setUp(self) -> None:
        self.required = set(MAIN_RULESET_SNAPSHOT["required_status_checks"])
        self.strict = MAIN_RULESET_SNAPSHOT["strict_required_status_checks_policy"]

    def test_ci_doc_names_exactly_the_snapshot_required_checks(self) -> None:
        doc = (ROOT / "docs" / "CI.md").read_text(encoding="utf-8")
        candidates = [
            block for block in _markdown_blocks(doc)
            if all(term in block.lower() for term in ("`main`", "ruleset", "requir", "exact pull-request heads"))
        ]
        self.assertTrue(candidates, "docs/CI.md must state required checks for exact main pull-request heads")
        block = candidates[0]
        start = block.lower().find("requir")
        end = block.lower().find("exact pull-request heads", start)
        self.assertGreaterEqual(start, 0)
        self.assertGreater(end, start)
        self.assertEqual(_backticked(block[start:end]), self.required)

    def test_provenance_gate_doc_names_exactly_the_snapshot_required_checks(self) -> None:
        doc = (ROOT / "docs" / "PROVENANCE_MERGE_GATE.md").read_text(encoding="utf-8")
        candidates = [
            block for block in _markdown_blocks(doc)
            if all(term in block.lower() for term in ("main-minimal", "ruleset", "two checks"))
        ]
        self.assertTrue(
            candidates,
            "docs/PROVENANCE_MERGE_GATE.md must state the required main ruleset checks",
        )
        block = candidates[0]
        start = block.lower().find("two checks")
        left = block.find("(", start)
        right = block.find(")", left + 1)
        self.assertGreaterEqual(left, start)
        self.assertGreater(right, left)
        self.assertEqual(_backticked(block[left + 1:right]), self.required)

    def test_provenance_workflow_comment_defers_the_required_list_to_the_docs(self) -> None:
        """The comment cannot list the required checks: one of them is the CI verdict, whose
        context no workflow may name (CI_CONTEXT_COLLISION). It points at docs/CI.md instead,
        and must not keep a stale list of its own."""
        comment = _prose(re.sub(r"(?m)^\s*#", "", _workflow_text("provenance-attestation.yml")))
        self.assertIn("NOT in the branch ruleset's required status checks (docs/CI.md names them", comment)
        self.assertNotRegex(comment, r"which are: ")
        for name in self.required:
            if name != "CodeQL":
                self.assertNotIn(name, comment)

    def test_strict_policy_claims_match_the_snapshot(self) -> None:
        doc = _prose((ROOT / "docs" / "PROVENANCE_MERGE_GATE.md").read_text(encoding="utf-8"))
        claims = re.findall(
            r"`strict_required_status_checks_policy` is (?:already )?\*{0,2}`(true|false)`", doc
        )
        self.assertTrue(claims, "docs/PROVENANCE_MERGE_GATE.md no longer records the strict-policy value")
        self.assertEqual(set(claims), {"true" if self.strict else "false"})

    def test_trusted_provenance_context_is_not_in_the_required_snapshot(self) -> None:
        self.assertNotIn(
            TRUSTED_PROVENANCE_CONTEXT,
            self.required,
            "Trusted provenance attestation may be required only after its producer identity is bound "
            "(docs/PROVENANCE_MERGE_GATE.md, Maintainer configuration, item 3).",
        )

    def test_ci_required_aggregates_exactly_the_results_its_script_reads(self) -> None:
        block = "\n".join(_ci_job_blocks()["ci_required"])
        needs = re.search(r"(?m)^    needs: \[([^\]]*)\]$", block)
        self.assertIsNotNone(needs)
        assert needs is not None
        needed = {job.strip() for job in needs.group(1).split(",")}
        wired = dict(
            re.findall(r"(?m)^      ([A-Z_]+_RESULT): \$\{\{ needs\.([a-z_]+)\.result \}\}$", block)
        )
        read = {result for _name, result, _run in ci_required._GATES} | {
            ci_required._FIXTURE_GATE[1],
            "CLASSIFY_RESULT",
            "HYGIENE_RESULT",
            "PUBLIC_EXPORT_RESULT",
        }
        self.assertEqual(set(wired), read)
        self.assertEqual({wired[key] for key in read}, needed)


class BetterleaksAllowlistTests(unittest.TestCase):
    """Every Betterleaks exception names one file, one rule and one exact value, so a different
    secret-shaped value in the same file, or the same value elsewhere, still fails Hygiene."""

    filter_body: ClassVar[str]

    ALLOWED = betterleaks_canary.PLAYER_STATE_ALLOWED

    CLAUSE = re.compile(
        r'\(attributes\["path"\] == "(?P<path>[^"]+)" &&\s*'
        r'finding\["rule_id"\] == "(?P<rule>[^"]+)" &&\s*'
        r'finding\["secret"\] == (?P<secret>"[^"]+"|\("[^"]+" \+ "[^"]+"\))\)'
    )

    @classmethod
    def setUpClass(cls) -> None:
        text = (ROOT / ".betterleaks.toml").read_text(encoding="utf-8")
        fence = "'" * 3
        match = re.search(r"^filter = " + fence + r"\n(?P<body>.*?)\n" + fence + r"$", text, re.S | re.M)
        if match is None:
            raise AssertionError(".betterleaks.toml has no filter block")
        cls.filter_body = match.group("body")

    def test_every_exception_is_exact_path_rule_and_value(self) -> None:
        clauses = [c.strip() for c in self.filter_body.split("||")]
        self.assertTrue(clauses)
        for clause in clauses:
            with self.subTest(clause=clause[:60]):
                self.assertRegex(clause, r"^" + self.CLAUSE.pattern + r"$")

    def test_player_state_exception_is_the_one_module_name(self) -> None:
        found = [m.groupdict() for m in self.CLAUSE.finditer(self.filter_body)
                 if m.group("path") == "tests/native/test_player_state.c"]
        self.assertEqual(found, [{"path": "tests/native/test_player_state.c",
                                  "rule": "generic-api-key",
                                  "secret": '"' + self.ALLOWED + '"'}])


class BetterleaksCanaryExitCodeTests(unittest.TestCase):
    """tools/betterleaks_canary.py: a positive canary passes only on a detection, a negative one only on a clean scan.

    Betterleaks exits 1 for leaks found and also for a fatal error (a config that does
    not load, a git target that is not a repository). With exit 1 as the positive
    expectation, a canary whose scan never ran printed PASS.
    """

    FAKE = "fake-betterleaks"
    #: The pinned binary's default inline allow markers.
    SCANNER_ALLOW_MARKERS = ("betterleaks" + ":allow", "gitleaks" + ":allow")

    @staticmethod
    def _fake_scanner(*, broken_rule_config: bool, fails: Callable[[list[str]], bool] | None = None,
                      skips_over_limit: Callable[[list[str]], bool] | None = None,
                      limit_message: str = "skipped Git content over a limit", loads_any_config: bool = False,
                      allows_player_state_path: bool = False):
        """A stand-in that answers each canary scan as a working scanner would.

        It mirrors the pinned binary's codes: a leak exits with --exit-code (default 1),
        a clean scan exits 0, and a config that fails to load exits 1 whatever
        --exit-code says. Like the binary, it drops a finding on a line carrying an
        allow marker unless the command passes --no-allow-signatures. A command
        ``fails`` selects ends in a scanner error (exit 1), and one ``skips_over_limit``
        selects logs the binary's size-limit warning and otherwise answers as usual.
        A blob over --git-max-blob-mib in the over-limit repository is skipped with
        ``limit_message``. ``loads_any_config`` accepts a config that is not TOML, and
        ``allows_player_state_path`` drops every finding in the player-state test.
        """
        import betterleaks_canary

        real_run = subprocess.run
        clean_targets = {("fs", "tools/test_history_audit.py"), ("git", ".")}

        def excepted(command: list[str]) -> bool:
            """Whether the given configuration names every value that the scanned commits of the
            exception-origin repository add, as the pinned binary judges an exact exception."""
            if command[1] != "git" or Path(command[2]).name != "exception-origin-repo":
                return False
            revision = next(part.partition("=")[2] for part in command if part.startswith("--revision="))
            patch = real_run(["git", "log", "-p", "--format=", revision], cwd=command[2], capture_output=True,
                             text=True, check=True).stdout
            config = Path(command[command.index("--config") + 1]).read_text(encoding="utf-8")
            return all(value in config for value in re.findall(r'(?m)^\+api_key = "(\w+)"$', patch))

        def marked(command: list[str], cwd: object) -> bool:
            path = Path(str(cwd or ".")) / command[2]
            return (command[1] == "fs" and "--no-allow-signatures" not in command and path.is_file()
                    and any(marker.encode() in path.read_bytes()
                            for marker in BetterleaksCanaryExitCodeTests.SCANNER_ALLOW_MARKERS))

        def loads(config: Path) -> bool:
            try:
                tomllib.loads(config.read_text(encoding="utf-8"))
            except tomllib.TOMLDecodeError:
                return loads_any_config
            return True

        def allowed(command: list[str], cwd: object) -> bool:
            if command[1:3] != ["fs", betterleaks_canary.PLAYER_STATE_TEST]:
                return False
            text = (Path(str(cwd)) / command[2]).read_text(encoding="utf-8")
            return allows_player_state_path or betterleaks_canary.PLAYER_STATE_ALLOWED in text

        def over_limit(command: list[str]) -> bool:
            limit = next((int(part.partition("=")[2]) for part in command
                          if part.startswith("--git-max-blob-mib=")), 64)
            blob = Path(command[2]) / "over-limit.txt"
            return command[1] == "git" and blob.is_file() and blob.stat().st_size > limit << 20

        def fake_run(command, *args, **kwargs):
            if not command or command[0] != BetterleaksCanaryExitCodeTests.FAKE:
                return real_run(command, *args, **kwargs)
            mode, target = command[1], command[2]
            config = Path(command[command.index("--config") + 1])
            if not loads(config) or (broken_rule_config and config != betterleaks_canary.CONFIG):
                return subprocess.CompletedProcess(command, 1, None, "FTL unable to load config\n")
            if fails is not None and fails(command):
                return subprocess.CompletedProcess(command, 1, None, "FTL failed to scan Git repository\n")
            if over_limit(command):
                return subprocess.CompletedProcess(command, 0, None, f"WRN {limit_message}\n")
            log = ""
            if skips_over_limit is not None and skips_over_limit(command):
                log = 'WRN skipped Git content over a limit content="blob size 70000000 exceeds limit 67108864"\n'
            cwd = kwargs.get("cwd")
            if marked(command, cwd) or allowed(command, cwd) or excepted(command) or (mode, target) in clean_targets or (
                mode == "git" and (Path(target).name == "ignored-repo" or
                                   (Path(target).name == "merge-only-repo" and
                                    betterleaks_canary.HISTORY_MERGES not in command))
            ):
                return subprocess.CompletedProcess(command, 0, None, log)
            leak_exit = int(command[command.index("--exit-code") + 1]) if "--exit-code" in command else 1
            return subprocess.CompletedProcess(command, leak_exit, None, log + "WRN leaks found: 1\n")

        return mock.patch.object(betterleaks_canary.subprocess, "run", side_effect=fake_run)

    def test_working_scanner_passes_every_canary(self) -> None:
        import betterleaks_canary

        with self._fake_scanner(broken_rule_config=False), contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(betterleaks_canary.run(self.FAKE), 0)

    def test_history_canary_scans_only_what_head_reaches(self) -> None:
        """The CI checkout fetches other branches, so pin the canary's revision."""
        import betterleaks_canary

        commands: list[list[str]] = []
        with self._fake_scanner(broken_rule_config=False) as fake, contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(betterleaks_canary.run(self.FAKE), 0)
            commands = [call.args[0] for call in fake.call_args_list
                        if call.args and call.args[0] and call.args[0][0] == self.FAKE]
        checkout = [command for command in commands if command[1:3] == ["git", "."]]
        self.assertEqual(len(checkout), 1, commands)
        options = [part for part in checkout[0]
                   if part.startswith(("--include=", "--git-max-blob-mib=", "--revision="))]
        self.assertEqual(options, [*betterleaks_canary.HISTORY_OPTIONS, "--revision=HEAD"])
        for command in commands:
            self.assertTrue(set(betterleaks_canary.DETECTION_ONLY).issubset(command))

    def test_a_scanner_error_fails_a_canary_that_expects_no_leaks(self) -> None:
        """A canary that expects a clean scan passes only on exit 0. Failing-before: the fake scanner failed only
        positive canaries, so a guard that let a scanner error pass where no leak was expected passed every test."""
        import betterleaks_canary

        negatives: dict[str, Callable[[list[str]], bool]] = {
            "deliberate-history-audit-fixture": lambda command: command[1:3] == ["fs", "tools/test_history_audit.py"],
            "ignored-untracked-history": lambda command: (
                command[1] == "git" and Path(command[2]).name == "ignored-repo"),
            "merge-only-secret-without-merge-patches": lambda command: (
                command[1] == "git" and Path(command[2]).name == "merge-only-repo"
                and betterleaks_canary.HISTORY_MERGES not in command),
            "sanitized-history": lambda command: command[1:3] == ["git", "."],
        }
        for label, fails in negatives.items():
            with (self.subTest(label=label), self._fake_scanner(broken_rule_config=False, fails=fails),
                  contextlib.redirect_stdout(io.StringIO())):
                with self.assertRaisesRegex(RuntimeError,
                                            rf"^{re.escape(label)}: expected exit 0, got 1 \(a scanner error"):
                    betterleaks_canary.run(self.FAKE)

    def test_content_skipped_over_a_size_limit_fails_the_canary(self) -> None:
        """Betterleaks skips content over a size limit with only a warning, and the scan still exits as if it were
        complete. Failing-before: the canary read the exit code alone, so a skipped blob read as scanned."""
        import betterleaks_canary

        skipped: dict[str, Callable[[list[str]], bool]] = {
            "sanitized-history": lambda command: command[1:3] == ["git", "."],
            "merge-only-secret-reachable-history": lambda command: (
                command[1] == "git" and Path(command[2]).name == "merge-only-repo"
                and betterleaks_canary.HISTORY_MERGES in command and "--revision=HEAD" in command),
        }
        for label, skips in skipped.items():
            with (self.subTest(label=label), self._fake_scanner(broken_rule_config=False, skips_over_limit=skips),
                  contextlib.redirect_stdout(io.StringIO())):
                with self.assertRaisesRegex(RuntimeError,
                                            rf"^{re.escape(label)}: the scanner skipped content over a size limit"):
                    betterleaks_canary.run(self.FAKE)

    def test_a_reworded_size_limit_warning_fails_the_canary(self) -> None:
        """The canary and the hosted history scan find a skipped blob only by the scanner's warning text.
        Failing-before: no canary made the scanner print it, so an upgrade that reworded it disabled both checks
        and passed."""
        with (self._fake_scanner(broken_rule_config=False, limit_message="omitted a Git blob above the maximum"),
              contextlib.redirect_stdout(io.StringIO())):
            with self.assertRaisesRegex(RuntimeError, r"^over-limit-blob-warning: the scanner did not log"):
                betterleaks_canary.run(self.FAKE)

    def test_only_the_base_commits_exceptions_may_pass_the_canary(self) -> None:
        """#5382: the canary holds both halves of the hosted scan's rule. It must fail when a pull request's own
        exception takes effect (its file read instead of the base's) and when the base's has none."""
        import betterleaks_canary

        real_git = betterleaks_canary.run_git
        for wrong_commit, label, expected in (("HEAD", "exception-added-by-the-head", "99, got 0"),
                                              (None, "exception-from-the-base", "0, got 99")):
            def git(args: list[str], wrong: str | None = wrong_commit, **options: Any) -> Any:
                if args[0] != "show":
                    return real_git(args, **options)
                if wrong is None:
                    return subprocess.CompletedProcess(args, 0, b"[extend]\nuseDefault = true\n")
                return real_git([args[0], wrong + args[1][args[1].index(":"):]], **options)

            with (self.subTest(label=label), self._fake_scanner(broken_rule_config=False),
                  mock.patch.object(betterleaks_canary, "run_git", side_effect=git),
                  contextlib.redirect_stdout(io.StringIO())):
                with self.assertRaisesRegex(RuntimeError, rf"^{label}: expected exit {expected}"):
                    betterleaks_canary.run(self.FAKE)

    def test_a_config_that_does_not_load_must_be_a_scanner_error(self) -> None:
        """Failing-before: only a unit test that skips without the binary checked this."""
        with (self._fake_scanner(broken_rule_config=False, loads_any_config=True),
              contextlib.redirect_stdout(io.StringIO())):
            with self.assertRaisesRegex(RuntimeError, r"^config-that-does-not-load: expected a scanner error"):
                betterleaks_canary.run(self.FAKE)

    def test_the_player_state_exception_must_not_cover_another_value(self) -> None:
        """Failing-before: only a unit test that skips without the binary checked this."""
        with (self._fake_scanner(broken_rule_config=False, allows_player_state_path=True),
              contextlib.redirect_stdout(io.StringIO())):
            with self.assertRaisesRegex(RuntimeError, r"^player-state-path-new-value: expected exit 99, got 0"):
                betterleaks_canary.run(self.FAKE)

    def test_an_inline_allow_marker_cannot_hide_a_canary_secret(self) -> None:
        """Betterleaks drops a finding whose line carries an allow marker unless --no-allow-signatures is given.
        Failing-before: no scan passed the flag and no canary planted a marker, so a commit could mark its own
        secret allowed."""
        import betterleaks_canary

        self.assertIn("--no-allow-signatures", betterleaks_canary.DETECTION_ONLY)
        self.assertEqual(betterleaks_canary.ALLOW_MARKERS, self.SCANNER_ALLOW_MARKERS)
        output = io.StringIO()
        with self._fake_scanner(broken_rule_config=False), contextlib.redirect_stdout(output):
            self.assertEqual(betterleaks_canary.run(self.FAKE), 0)
        for tool in ("betterleaks", "gitleaks"):
            self.assertIn(f"inline-allow-marker-{tool}: PASS", output.getvalue())
        honoured = tuple(flag for flag in betterleaks_canary.DETECTION_ONLY if flag != "--no-allow-signatures")
        with (mock.patch.object(betterleaks_canary, "DETECTION_ONLY", honoured),
              self._fake_scanner(broken_rule_config=False), contextlib.redirect_stdout(io.StringIO())):
            with self.assertRaisesRegex(RuntimeError, r"^inline-allow-marker-betterleaks: expected exit 99, got 0"):
                betterleaks_canary.run(self.FAKE)

    def test_only_linked_checkout_allows_external_git_objects(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            for linked in (False, True):
                with self.subTest(linked=linked):
                    checkout = Path(tmp) / ("linked" if linked else "standalone")
                    checkout.mkdir()
                    git_metadata = checkout / ".git"
                    if linked:
                        git_metadata.write_text("gitdir: linked-worktree\n", encoding="utf-8")
                    else:
                        git_metadata.mkdir()
                    with (
                        mock.patch.object(betterleaks_canary, "ROOT", checkout),
                        self._fake_scanner(broken_rule_config=False) as scanner,
                        contextlib.redirect_stdout(io.StringIO()),
                    ):
                        self.assertEqual(betterleaks_canary.run(self.FAKE), 0)
                    history = [call.args[0] for call in scanner.call_args_list
                               if call.args[0][:3] == [self.FAKE, "git", "."]]
                    self.assertEqual(len(history), 1)
                    self.assertEqual("--allow-external-objects" in history[0], linked)

    def test_config_that_does_not_load_fails_the_positive_canary(self) -> None:
        import betterleaks_canary

        with self._fake_scanner(broken_rule_config=True), contextlib.redirect_stdout(io.StringIO()):
            with self.assertRaisesRegex(RuntimeError, r"fixture-secondary-rule: .*got 1 \(a scanner error"):
                betterleaks_canary.run(self.FAKE)


if __name__ == "__main__":
    unittest.main()
