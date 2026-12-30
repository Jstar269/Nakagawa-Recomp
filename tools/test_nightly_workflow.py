# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors
"""The nightly dev build's workflow (#5104): when it runs, what it may touch, what it checks and how it publishes.

The scan and the two scripts that talk to GitHub are run for real, against made-up packages and a stand-in for
``gh`` that records every call, so nothing here reaches the network.
"""

from __future__ import annotations

import hashlib
import re
import subprocess
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

from test_ci_test_shards import _bash_path, _posix_sh_env, _step_bash  # noqa: E402
from test_public_ci_wiring import (  # noqa: E402
    _job_if, _step_script, _workflow_env_value, _workflow_job_blocks, _workflow_text)

NIGHTLY = "nightly.yml"
RELEASE = "provenance-attestation.yml"
HEAD = "a" * 40
OLD = "b" * 40
NAME = f"nightly-20261230-{HEAD[:7]}"
FILES = [f"nakagawa-recomp-{NAME}-{kind}{end}" for kind in ("windows-x64.zip", "linux-x64.tar.gz")
         for end in ("", ".sha256")]

# Answers the reads from the files the test wrote, and appends every call to calls.txt.
GH = r"""#!/bin/sh
printf '%s\n' "$*" | tr '\n' ' ' >> "$FAKE/calls.txt"
echo >> "$FAKE/calls.txt"
case "$*" in
  *"$FAIL_ON"*) echo "gh: made-up failure (HTTP 500)" >&2; exit 1 ;;
  *"-X "*|"release "*) exit 0 ;;
  *git/ref/tags/nightly*) file=tag ;;
  *releases/tags/nightly*"(.id)"*) file=assets ;;
  *releases/tags/nightly*) file=release ;;
  *releases/latest*tag_name*) file=latest ;;
  *releases/latest*) file=sources ;;
  */compare/*) file=compare ;;
  *contents/assets/prereq_manifest.json*latest-tag*) file=pins-latest ;;
  *contents/assets/prereq_manifest.json*) file=pins-head ;;
  *) echo "unexpected call: $*" >&2; exit 1 ;;
esac
if [ ! -f "$FAKE/$file" ]; then echo "gh: Not Found (HTTP 404)" >&2; exit 1; fi
cat "$FAKE/$file"
"""


def step(name: str, job: str, step_name: str) -> str:
    """One named step of one job, without the comment lines that belong to the next step."""
    block = _workflow_job_blocks(name)[job]
    first = block.index(f"      - name: {step_name}")
    last = next((i for i in range(first + 1, len(block)) if re.match(r" {6}(- name: |#)", block[i])), len(block))
    return "\n".join(block[first:last]).rstrip()


def permissions(job: str) -> dict[str, str]:
    block = _workflow_job_blocks(NIGHTLY)[job]
    first = block.index("    permissions:") + 1
    found = {}
    for line in block[first:]:
        match = re.fullmatch(r" {6}([a-z-]+): (\w+)", line)
        if not match:
            break
        found[match[1]] = match[2]
    return found


class NightlyRulesTests(unittest.TestCase):
    def setUp(self) -> None:
        self.text = _workflow_text(NIGHTLY)
        self.jobs = {name: "\n".join(block) for name, block in _workflow_job_blocks(NIGHTLY).items()}

    def test_it_starts_once_a_night_or_by_hand_and_only_for_main(self) -> None:
        triggers = self.text[self.text.index("\non:\n") + 5:self.text.index("\npermissions:")]
        self.assertEqual(re.findall(r"^ {2}(\w+):", triggers, re.M), ["schedule", "workflow_dispatch"])
        self.assertEqual(re.findall(r'- cron: "(.+)"', triggers), ["20 6 * * *"])
        self.assertEqual(_job_if(_workflow_job_blocks(NIGHTLY)["plan"]).strip(),
                         "github.repository == 'Jstar269/Nakagawa-Recomp' && github.ref == 'refs/heads/main'")

    def test_every_later_job_waits_for_the_plan_and_the_checks_hold_back_publishing(self) -> None:
        needs = {name: re.search(r"^ {4}needs: \[(.+)\]$", text, re.M) for name, text in self.jobs.items()}
        found = {name: match[1].split(", ") if match else [] for name, match in needs.items()}
        self.assertEqual(found, {
            "plan": [], "windows": ["plan"], "linux": ["plan"],
            "check_windows": ["plan", "windows"], "check_linux": ["plan", "linux"],
            "attest": ["plan", "check_windows", "check_linux"], "publish": ["plan", "attest"]})
        for name in found.keys() - {"plan"}:
            with self.subTest(job=name):
                self.assertEqual(_job_if(_workflow_job_blocks(NIGHTLY)[name]).strip(),
                                 "needs.plan.outputs.build == 'true'")
        self.assertNotIn("continue-on-error", self.text)

    def test_only_publishing_may_write_and_only_attesting_may_attest(self) -> None:
        self.assertIn("\npermissions: {}\n", self.text)
        read = {"contents": "read"}
        self.assertEqual({name: permissions(name) for name in self.jobs}, {
            "plan": read, "windows": read, "linux": read, "check_windows": read, "check_linux": read,
            "attest": {"attestations": "write", "id-token": "write"}, "publish": {"contents": "write"}})

    def test_the_jobs_with_rights_run_no_project_code(self) -> None:
        for name in ("attest", "publish"):
            with self.subTest(job=name):
                self.assertNotIn("actions/checkout", self.jobs[name])
                self.assertNotRegex(self.jobs[name], r"python|\bmake\b|NK_NIGHTLY|unzip|tar -x")

    def test_no_secret_no_setting_and_no_kept_login(self) -> None:
        self.assertNotRegex(self.text, r"\bsecrets\.|\bvars\.|^ {4}environment:")
        self.assertEqual(self.text.count("actions/checkout@"), 2)
        self.assertEqual(self.text.count("persist-credentials: false"), 2)

    def test_one_run_at_a_time_and_every_job_has_a_limit(self) -> None:
        self.assertIn("\nconcurrency:\n  group: nightly-dev-build\n  cancel-in-progress: false\n", self.text)
        for name, text in self.jobs.items():
            with self.subTest(job=name):
                self.assertRegex(text, r"(?m)^ {4}timeout-minutes: \d+$")

    def test_every_action_is_the_pin_the_other_workflows_use(self) -> None:
        others = "".join(path.read_text(encoding="utf-8")
                         for path in (ROOT / ".github" / "workflows").glob("*.yml") if path.name != NIGHTLY)
        used = re.findall(r"uses: (\S+@.+)", self.text)
        self.assertGreater(len(used), 8)
        for use in used:
            with self.subTest(use=use):
                self.assertRegex(use, r"@[0-9a-f]{40} # v")
                self.assertIn(use, others)

    def test_the_build_steps_and_pins_are_the_release_jobs(self) -> None:
        copied = {
            "windows": ("candidate_binary_l2", [
                "Set up Windows CPython 3.15.3", "Set up MSYS2 UCRT64",
                "Pin the Windows Python toolchain (CPython 3.15.3)", "Install SDL3 from the Windows prerequisite lock",
                "Keep only the UCRT64 toolchain on PATH", "Record the toolchain used for these binaries"]),
            "linux": ("candidate_linux_binary_l2", [
                "Confirm the glibc baseline of this runner", "Set up CPython 3.15.3",
                "Install the build tools and the desktop development packages",
                "Build the pinned SDL3 with the desktop backends",
                "Build the pinned SDL3_ttf with vendored FreeType and HarfBuzz",
                "Record the toolchain used for these binaries"])}
        for job, (release_job, names) in copied.items():
            for name in names:
                with self.subTest(job=job, step=name):
                    self.assertEqual(step(NIGHTLY, job, name), step(RELEASE, release_job, name))
        release = "\n".join(_workflow_job_blocks(RELEASE)["candidate_linux_binary_l2"])
        pins = re.compile(r"^ {6}((?:SDL3_\w+|NK_LINUX_GLIBC): .+)$", re.M)
        self.assertEqual(len(pins.findall(release)), 5)
        self.assertEqual(pins.findall(self.jobs["linux"]), pins.findall(release))
        for key in ("NK_APT_MIRRORS", "NK_APT_INSTALL"):
            with self.subTest(value=key):
                self.assertEqual(_workflow_env_value(NIGHTLY, key), _workflow_env_value("ci.yml", key))

    def test_both_packages_are_portable_audited_and_checked(self) -> None:
        for name, writer in (("windows", "--portable-zip"), ("linux", "--portable-tar")):
            with self.subTest(job=name):
                self.assertIn(': > "$bundle/bin/portable.txt"', self.jobs[name])
                self.assertIn(writer, self.jobs[name])
                self.assertIn("--artifact-reference", self.jobs[name])
                self.assertIn(f'bash -c "$NK_NIGHTLY_CHECK" nk-check {name}-x64', self.jobs[f"check_{name}"])
        self.assertIn("--approved-prereqs", self.jobs["windows"])
        check = _workflow_env_value(NIGHTLY, "NK_NIGHTLY_CHECK")
        for part in ('python -c "$NK_NIGHTLY_SCAN"', "sha256sum --check --strict", "--screenshot",
                     "--prepare", "PREPARE_RESULT status=PASS disc_id=$disc", "bin/portable.txt", "NIGHTLY_NOT_PORTABLE"):
            with self.subTest(part=part):
                self.assertIn(part, check)


class NightlyScanTests(unittest.TestCase):
    def setUp(self) -> None:
        holder = tempfile.TemporaryDirectory()
        self.addCleanup(holder.cleanup)
        self.package = Path(holder.name)
        (self.package / "source").mkdir()
        (self.package / "bin" / "font").mkdir(parents=True)
        for index in range(1000):
            (self.package / "source" / f"{index}.txt").write_bytes(b"")

    def scan(self) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, "-c", _workflow_env_value(NIGHTLY, "NK_NIGHTLY_SCAN"), str(self.package),
             "D:\\a\\_temp", "/opt/build/work"], capture_output=True, text=True)

    def test_it_uses_the_release_guides_file_kinds(self) -> None:
        guide = (ROOT / "docs" / "PREVIEW_RELEASE.md").read_text(encoding="utf-8")
        kinds = re.search(r"\$_\.Extension -match '\^\\\.\((.+?)\)\$'", guide)
        assert kinds is not None
        self.assertIn(f'r"\\.({kinds[1]})$"', _workflow_env_value(NIGHTLY, "NK_NIGHTLY_SCAN"))

    def test_a_clean_package_passes(self) -> None:
        (self.package / "bin" / "font" / "nk_latin.pgf").write_bytes(b"")
        (self.package / "source" / "note.txt").write_bytes(b"C:\\x\\private\\y")
        (self.package / "toolchain.json").write_bytes(b"D:/a/_temp/msys64")
        result = self.scan()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_each_planted_fault_is_named(self) -> None:
        for name, data, code in (
                ("source/game.iso", b"", "NIGHTLY_FORBIDDEN_FILE"), ("bin/user.KEY", b"", "NIGHTLY_FORBIDDEN_FILE"),
                ("bin/font/other.pgf", b"", "NIGHTLY_FORBIDDEN_FILE"),
                ("bin/a.dll", rb"\C:\work\private\x", "NIGHTLY_PRIVATE_PATH"),
                ("bin/b.json", b'"d:\\\\A\\\\_temp\\\\x"', "NIGHTLY_PRIVATE_PATH"),
                ("toolchain.json", b"C:/me/private/gcc", "NIGHTLY_PRIVATE_PATH"),
                ("bin/c", b"\0/opt/build/work/x", "NIGHTLY_PRIVATE_PATH")):
            with self.subTest(name=name):
                (self.package / name).write_bytes(data)
                result = self.scan()
                (self.package / name).unlink()
                self.assertEqual(result.returncode, 1)
                self.assertIn(f"{code}: {name}", result.stdout)

    def test_the_files_inside_the_two_archives_are_scanned(self) -> None:
        (self.package / "prereqs").mkdir()
        for pack, member, data, found in (
                ("source.zip", "source/tools/game.iso", b"", "NIGHTLY_FORBIDDEN_FILE: source/tools/game.iso"),
                ("source.zip", "source/note.txt", b"C:/me/private/x", None),
                ("prereqs/build-tools.zip", "prereqs/a/user.key", b"", "NIGHTLY_FORBIDDEN_FILE: prereqs/a/user.key"),
                ("prereqs/build-tools.zip", "prereqs/a.txt", b"C:/me/private/x", "NIGHTLY_PRIVATE_PATH: prereqs/a.txt")):
            with self.subTest(pack=pack, member=member):
                with zipfile.ZipFile(self.package / pack, "w", zipfile.ZIP_DEFLATED) as held:
                    held.writestr(member, data)
                result = self.scan()
                (self.package / pack).unlink()
                self.assertEqual(result.returncode, 1 if found else 0, result.stdout + result.stderr)
                self.assertIn(found or "status=PASS files=1002", result.stdout)

    def test_an_empty_package_is_no_pass(self) -> None:
        for path in (self.package / "source").iterdir():
            path.unlink()
        self.assertNotEqual(self.scan().returncode, 0)


class NightlyGitHubTests(unittest.TestCase):
    """The plan's and the publishing job's own scripts, against a stand-in for ``gh``."""

    def setUp(self) -> None:
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        assert bash is not None
        self.bash = bash
        holder = tempfile.TemporaryDirectory()
        self.addCleanup(holder.cleanup)
        self.root = Path(holder.name)
        (self.root / "stubs").mkdir()
        (self.root / "stubs" / "gh").write_bytes(GH.encode())
        (self.root / "stubs" / "gh").chmod(0o755)
        (self.root / "nightly").mkdir()
        self.outputs: dict[str, str] = {}

    def write(self, name: str, value: str) -> None:
        (self.root / name).write_text(value, encoding="utf-8", newline="\n")

    def published(self) -> None:
        """Last night's nightly: its tag, its page and its files, one of them named as tonight's."""
        self.write("tag", OLD)
        self.write("compare", "ahead")
        self.write("release", "nightly prerelease=true draft=false")
        self.write("assets", f"11 nakagawa-recomp-nightly-20261229-bbbbbbb-windows-x64.zip\n12 {FILES[0]}\n")

    def run_script(self, script: str, **more: str) -> tuple[subprocess.CompletedProcess[str], list[str]]:
        folder = _bash_path(self.root)
        (self.root / "script.sh").write_bytes(script.encode())
        environment = _posix_sh_env() or {}
        environment.update(GH_TOKEN="none", GH_REPO="o/r", GITHUB_SHA=HEAD, GITHUB_SERVER_URL="https://github.com",
                           FAKE=folder, FAIL_ON="never", RUNNER_TEMP=folder, GITHUB_OUTPUT=f"{folder}/output",
                           GITHUB_STEP_SUMMARY=f"{folder}/summary")
        environment.update(more)
        result = subprocess.run(
            [self.bash, "-c", f'cd "{folder}" && PATH="{folder}/stubs:$PATH" && export PATH && bash script.sh'],
            env=environment, capture_output=True, text=True, encoding="utf-8")
        calls = self.root / "calls.txt"
        found = calls.read_text(encoding="utf-8").splitlines() if calls.is_file() else []
        output = self.root / "output"
        if output.is_file():
            self.outputs = dict(line.split("=", 1) for line in output.read_text(encoding="utf-8").splitlines())
        return result, [line.strip() for line in found]

    def publish(self, **more: str) -> tuple[subprocess.CompletedProcess[str], list[str]]:
        for name in FILES[::2]:
            data = name.encode()
            (self.root / "nightly" / name).write_bytes(data)
            (self.root / "nightly" / f"{name}.sha256").write_bytes(
                f"{hashlib.sha256(data).hexdigest()}  {name}\n".encode())
        script = _step_script(step(NIGHTLY, "publish", "Renew the pre-release"))
        result, calls = self.run_script(script, **{
            "NAME": NAME, "DATE": "2026-12-30", "TITLE_DATE": "December 30, 2026", "SHORT": HEAD[:7],
            "SOURCES_URL": "https://example.org/sources.zip", **more})
        return result, [call for call in calls if call.startswith("release ") or " -X " in call]

    def test_renewing_uploads_first_and_deletes_the_old_files_last(self) -> None:
        self.published()
        result, writes = self.publish()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual([call.replace(_bash_path(self.root), "T") for call in writes], [
            f"release upload nightly {' '.join(FILES)} --clobber",
            f"api -X PATCH repos/o/r/git/refs/tags/nightly -f sha={HEAD} -F force=false --silent",
            "release edit nightly --title Nightly dev build, December 30, 2026 --notes-file T/notes.md "
            "--prerelease --latest=false",
            "api -X DELETE repos/o/r/releases/assets/11 --silent"])
        notes = (self.root / "notes.md").read_text(encoding="utf-8")
        self.assertIn(f"name this build: 2026-12-30, {HEAD[:7]}.", notes)
        self.assertIn("[prerequisite sources](https://example.org/sources.zip)", notes)

    def test_the_first_run_creates_a_pre_release_that_is_not_the_latest(self) -> None:
        result, writes = self.publish()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(len(writes), 1, writes)
        self.assertTrue(writes[0].startswith(f"release create nightly {FILES[0]} "), writes)
        self.assertIn(f"--target {HEAD} ", writes[0])
        self.assertTrue(writes[0].endswith("--prerelease --latest=false"), writes)

    def test_it_changes_nothing_when_something_is_not_as_expected(self) -> None:
        for reason, change, more in (
                ("main went elsewhere", {"compare": "diverged"}, {}),
                ("this commit is older", {"compare": "behind"}, {}),
                ("a full release", {"release": "nightly prerelease=false draft=false"}, {}),
                ("a draft", {"release": "nightly prerelease=true draft=true"}, {}),
                ("another release", {"release": "v0.1.0 prerelease=true draft=false"}, {}),
                ("GitHub does not answer", {}, {"FAIL_ON": "releases/tags/nightly"}),
                ("a missing file", {}, {"SOURCES_URL": ""})):
            with self.subTest(reason=reason):
                (self.root / "calls.txt").unlink(missing_ok=True)
                self.published()
                for name, value in change.items():
                    self.write(name, value)
                result, writes = self.publish(**more)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(writes, [])

    def test_a_failure_on_the_way_leaves_the_old_files(self) -> None:
        self.published()
        for failing in ("release upload", "-X PATCH", "release edit"):
            with self.subTest(failing=failing):
                (self.root / "calls.txt").unlink(missing_ok=True)
                result, writes = self.publish(FAIL_ON=failing)
                self.assertNotEqual(result.returncode, 0)
                self.assertFalse([call for call in writes if "DELETE" in call])

    def plan(self, **more: str) -> dict[str, str]:
        script = _step_script(step(NIGHTLY, "plan", "Name the build, and see whether there is anything new"))
        (self.root / "output").unlink(missing_ok=True)
        result, _calls = self.run_script(script, **{"FORCE": "false", **more})
        self.assertEqual(result.returncode, 0, result.stderr)
        return self.outputs

    def test_the_plan_skips_only_a_finished_nightly_of_this_commit(self) -> None:
        self.write("latest", "latest-tag\n")
        self.write("pins-latest", "same\n")
        self.write("pins-head", "same\n")
        self.write("sources", "https://example.org/sources.zip\n")
        self.assertEqual(self.plan()["build"], "true")
        self.write("tag", OLD)
        self.write("release", "true")
        self.assertEqual(self.plan()["build"], "true")
        self.write("tag", HEAD)
        self.assertEqual(self.plan()["build"], "false")
        self.assertEqual(self.plan(FORCE="true")["build"], "true")
        self.write("release", "false")
        found = self.plan()
        self.assertEqual(found["build"], "true")
        self.assertRegex(found["name"], rf"^nightly-20\d{{6}}-{HEAD[:7]}$")
        self.assertRegex(found["title_date"], r"^[A-Z][a-z]+ \d{1,2}, 20\d\d$")
        self.assertEqual(found["sources_url"], "https://example.org/sources.zip")

    def test_changed_prerequisites_need_a_source_archive_of_their_own(self) -> None:
        self.write("latest", "latest-tag\n")
        self.write("pins-latest", "one\n")
        self.write("pins-head", "two\n")
        self.write("sources", "https://example.org/sources.zip\n")
        self.assertEqual(self.plan()["sources_url"], "")
        self.assertIn("if: ${{ needs.plan.outputs.sources_url == '' }}",
                      step(NIGHTLY, "windows", "Write the prerequisite source archive, when no release offers these pins"))


if __name__ == "__main__":
    unittest.main()
