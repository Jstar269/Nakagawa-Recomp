# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors
"""The nightly dev build's workflow (#5104): when it runs, what it may touch, what it checks and how it publishes.

The scan and the two scripts that talk to GitHub are run for real, against made-up packages and a stand-in for
``gh`` that records every call, so nothing here reaches the network.
"""

from __future__ import annotations

import hashlib
import json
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
UPDATING = "Nightly build: being updated"
APK = f"nakagawa-recomp-{NAME}-android-arm64.apk"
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
    if "    permissions: {}" in block:
        return {}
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
            "android": ["plan"], "sign_android": ["plan", "android"],
            "attest": ["plan", "check_windows", "check_linux", "sign_android"],
            "publish": ["plan", "attest", "sign_android"]})
        build = "needs.plan.outputs.build == 'true'"
        gates = {
            "sign_android": f"!cancelled() && needs.plan.result == 'success' && {build} && "
                            "github.repository == 'Jstar269/Nakagawa-Recomp' && github.ref == 'refs/heads/main' && "
                            "(github.event_name == 'schedule' || github.event_name == 'workflow_dispatch')",
            "attest": f"!cancelled() && {build} && needs.check_windows.result == 'success' && "
                      "needs.check_linux.result == 'success' && needs.sign_android.result == 'success'",
            "publish": f"!cancelled() && {build} && needs.attest.result == 'success'",
        }
        for name in found.keys() - {"plan"}:
            with self.subTest(job=name):
                self.assertEqual(_job_if(_workflow_job_blocks(NIGHTLY)[name]), gates.get(name, build))
        self.assertNotIn("continue-on-error", self.text)

    def test_only_publishing_may_write_and_only_attesting_may_attest(self) -> None:
        self.assertIn("\npermissions: {}\n", self.text)
        read = {"contents": "read"}
        self.assertEqual({name: permissions(name) for name in self.jobs}, {
            "plan": read, "windows": read, "linux": read, "check_windows": read, "check_linux": read,
            "android": read, "sign_android": {},
            "attest": {"attestations": "write", "id-token": "write"}, "publish": {"contents": "write"}})

    def test_the_jobs_with_rights_run_no_project_code(self) -> None:
        for name in ("attest", "publish"):
            with self.subTest(job=name):
                self.assertNotIn("actions/checkout", self.jobs[name])
                self.assertNotRegex(self.jobs[name], r"python|\bmake\b|NK_NIGHTLY|unzip|tar -x")

    def test_only_the_isolated_signer_has_access_to_the_key(self) -> None:
        signer = self.jobs["sign_android"]
        self.assertNotRegex(self.text.replace(signer, ""), r"(?m)\bsecrets\b|\bvars\.|^ {4}environment:")
        self.assertEqual(self.text.count("actions/checkout@"), 3)
        self.assertEqual(self.text.count("persist-credentials: false"), 3)
        self.assertIn("    environment: nightly-android\n", signer)
        for path in (ROOT / ".github/workflows").glob("*.y*ml"):
            if path.name != NIGHTLY:
                self.assertNotIn("nightly-android", path.read_text(encoding="utf-8").lower(), path.name)
        self.assertEqual(re.findall(r"uses: ([^@]+)@", signer), ["actions/download-artifact", "actions/upload-artifact"])
        self.assertNotRegex(signer, r"gradle|checkout|cache|set -x|adb ")
        secrets = ["NK_NIGHTLY_ANDROID_KEYSTORE", "NK_NIGHTLY_ANDROID_PASSWORD"]
        self.assertEqual(re.findall(r"secrets\.(\w+)", signer), secrets * 2)
        self.assertIn("--ks-key-alias nakagawa-nightly --ks-pass env:PASSWORD --key-pass env:PASSWORD", signer)
        self.assertIn("apksigner\" verify --print-certs", signer)
        self.assertIn("zipalign\" -c -P 16 4", signer)
        self.assertIn("out/*.apk\n            out/*.apk.sha256", signer)
        self.assertIn("nightly/*.apk", self.jobs["attest"])
        self.assertIn("    outputs:\n      signed: ${{ steps.ready.outputs.enabled }}\n", signer)
        self.assertIn("        id: ready\n", step(NIGHTLY, "sign_android", "Check for the nightly key"))
        self.assertIn("NAME: ${{ needs.plan.outputs.name }}", self.jobs["publish"])
        self.assertIn("ANDROID: ${{ needs.sign_android.outputs.signed }}", self.jobs["publish"])
        for name in ("publish", "attest"):
            self.assertIn("pattern: nightly-*", self.jobs[name])
            self.assertNotIn("unsigned-android", self.jobs[name])

    def test_the_unsigned_build_uses_the_ci_toolchain_and_release_checks(self) -> None:
        for name in ("Install the pinned Android SDK packages", "Install Temurin JDK for Gradle",
                     "Install the pinned Gradle distribution", "Set up Python"):
            self.assertEqual(step(NIGHTLY, "android", name), step("ci.yml", "android_build", name))
        for part in ("assembleRelease -Pnk.abis=arm64-v8a --dependency-verification strict",
                     "NAME: ${{ needs.plan.outputs.name }}", '"-Pnk.nightly.versionName=$NAME"',
                     'NK_ANDROID_ALIGNMENT_REQUIRED: "1"', "AndroidApkPageAlignmentTests", "name: unsigned-android"):
            self.assertIn(part, self.jobs["android"])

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

    def test_linux_archive_targets_the_older_system_and_runs_the_game_it_built(self) -> None:
        # #5866. The eight frames come from tools/test_player_package_route.py's display guest.
        for job in ("linux", "check_linux"):
            with self.subTest(job=job):
                self.assertIn("    runs-on: ubuntu-22.04", self.jobs[job].splitlines())
        build = self.jobs["linux"]
        audit = 'python tools/linux_portable.py --check-bin "$RUNNER_TEMP/bundle/bin"'
        self.assertLess(build.index("Stage the player and its runtime files"), build.index(audit))
        self.assertLess(build.index(audit), build.index("Write the Linux archive"))
        check = _workflow_env_value(NIGHTLY, "NK_NIGHTLY_CHECK")
        self.assertLess(check.index("PREPARE_RESULT status=PASS"), check.index("--headless-launch"))
        self.assertIn("--headless-accept-presented-frames=8", check)
        self.assertIn('"--launch-title=$disc"', check)

    def test_linux_play_needs_the_checkpoint_and_a_successful_player(self) -> None:
        bash, reason = _step_bash()
        if bash is None:
            self.skipTest(reason)
        assert bash is not None
        check = _workflow_env_value(NIGHTLY, "NK_NIGHTLY_CHECK")
        start = check.index('if [ "$kind" = linux-x64 ]; then')
        play = check[start:check.index("\nfi", start) + 3]
        # src/player/main.c reports this only when the child reached the requested frame.
        passed = "[PLAYER] HEADLESS_ACCEPTANCE status=PASS presented_frames=8 child_exit=42"
        script = """set -euo pipefail
kind=linux-x64 player=player disc=TEST00001 clean=(env -i)
timeout() { echo "$message"; return "$status"; }
message=$1 status=$2
""" + play
        for message, status in ((passed, 0), (passed, 8), ("", 0), (passed.replace("PASS", "FAIL"), 0),
                                (passed.replace("=8", "=7"), 0), (passed.replace("42", "420"), 0)):
            with self.subTest(message=message, status=status), tempfile.TemporaryDirectory() as folder:
                result = subprocess.run([bash, "-c", script, "check", message, str(status)], cwd=folder,
                                        capture_output=True, text=True, timeout=30, env=_posix_sh_env())
                self.assertEqual(result.returncode == 0, message == passed and status == 0, result.stderr)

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
            "NAME": NAME, "DATE": "2026-12-30", "SHORT": HEAD[:7],
            "SOURCES_URL": "https://example.org/sources.zip", **more})
        return result, [call for call in calls if call.startswith("release ") or " -X " in call]

    def test_only_missing_inputs_omit_the_apk(self) -> None:
        script = _step_script(step(NIGHTLY, "sign_android", "Check for the nightly key"))
        for key, pin, build, expected in (
                ("false", "a" * 64, "failure", "key or password"),
                ("true", "", "success", "fingerprint"),
                ("true", "short", "success", "fail"),
                ("true", "a" * 64, "failure", "fail"),
                ("true", "a" * 64, "success", "sign")):
            with self.subTest(key=key, pin=pin, build=build):
                result, _ = self.run_script(script, HAVE_KEY=key, NK_NIGHTLY_ANDROID_CERT_SHA256=pin, BUILD=build)
                self.assertEqual(result.returncode == 0, expected != "fail")
                self.assertEqual(self.outputs.get("enabled"), "true" if expected == "sign" else None)
                if expected not in ("sign", "fail"):
                    self.assertEqual(len(result.stdout.splitlines()), 1)
                    self.assertIn(expected, result.stdout)

    def test_the_signer_checks_badging_and_removes_the_key_even_on_failure(self) -> None:
        tools = self.root / "build-tools/37.0.0"
        tools.mkdir(parents=True)
        signer = """test -s "$3" || exit 9
[ "$STATUS" = 0 ] || exit "$STATUS"
while [ "$1" != --out ]; do shift || exit 1; done
cp "$3" "$2"
"""
        for tool, body in (("aapt2", 'echo "$BADGING"'), ("apksigner", signer)):
            path = tools / tool
            path.write_bytes(f"#!/bin/sh\n{body}\n".encode())
            path.chmod(0o755)
        sdk = _bash_path(self.root)
        check = _step_script(step(NIGHTLY, "sign_android", "Check the app ID, version and labels"))
        # Android build-tools 37.0.0, aapt2 dump badging and apksigner verify --print-certs.
        app = "io.github.jstar269.nakagawa"
        badge = (f"package: name='{app}.nightly' versionCode='20261230' versionName='{NAME}'\n"
                 "application: label='Nakagawa Nightly' icon=''\n"
                 f"launchable-activity: name='{app}.LauncherActivity'  label='Nakagawa Nightly' icon=''")
        for data in (badge, badge.replace(".nightly", ""), badge.replace("20261230", "20261229", 1),
                     badge.replace(NAME, "nightly"), badge.replace("Nakagawa Nightly", "Nakagawa"),
                     badge.replace("Nakagawa Nightly", "Nakagawa", 1),
                     badge.replace("  label='Nakagawa Nightly'", "  label='Nakagawa'")):
            result, _ = self.run_script(check, NAME=NAME, BADGING=data, ANDROID_HOME=sdk)
            self.assertEqual(result.returncode == 0, data == badge, result.stderr)
        sign = _step_script(step(NIGHTLY, "sign_android", "Sign with the nightly key"))
        (self.root / "input").mkdir()
        self.write("input/app-release-unsigned.apk", "app")
        for status in ("2", "0"):
            result, _ = self.run_script(sign, STORE="dGVzdA==", ANDROID_HOME=sdk, STATUS=status)
            self.assertEqual(result.returncode, int(status), result.stderr)
            self.assertFalse(list(self.root.glob("key.*")))
            self.assertEqual(result.stdout + result.stderr, "")
        self.assertEqual((self.root / "signed.apk").read_bytes(), b"app")

    def test_a_bad_signature_or_another_signer_never_reaches_the_output_folder(self) -> None:
        script = _step_script(step(NIGHTLY, "sign_android", "Check the signed APK and write its checksum"))
        tools = self.root / "build-tools/37.0.0"
        tools.mkdir(parents=True)
        for tool, body in (("zipalign", "exit 0"), ("apksigner", 'echo "$CERTS"; exit "$STATUS"')):
            path = tools / tool
            path.write_bytes(f"#!/bin/sh\n{body}\n".encode())
            path.chmod(0o755)
        self.write("signed.apk", "app")
        pin = "a" * 64
        digest = f"V3.0 Signer: certificate SHA-256 digest: {pin}"
        for certs, status in ((digest, "1"), (digest + "a", "0"), (digest.replace(pin, "b" * 64), "0"),
                              (digest + "\n" + digest.replace("V3.0 Signer:", "Signer #2"), "0"), (digest, "0")):
            with self.subTest(certs=certs, status=status):
                result, _ = self.run_script(script, ANDROID_HOME=_bash_path(self.root), NAME=NAME,
                                            NK_NIGHTLY_ANDROID_CERT_SHA256=pin, CERTS=certs, STATUS=status)
                valid = certs == digest and status == "0"
                self.assertEqual(result.returncode == 0, valid, result.stderr)
                self.assertEqual((self.root / "out").exists(), valid)
        out = self.root / "out"
        self.assertEqual(sorted(p.name for p in out.iterdir()), [APK, APK + ".sha256"])
        self.assertEqual((out / APK).read_bytes(), b"app")
        checksum = f"{hashlib.sha256(b'app').hexdigest()}  {APK}\n"
        self.assertEqual((out / (APK + ".sha256")).read_bytes(), checksum.encode())

    def test_a_signed_apk_and_its_checksum_go_on_the_page_together(self) -> None:
        self.write(f"nightly/{APK}", "signed")
        self.write(f"nightly/{APK}.sha256", f"{hashlib.sha256(b'signed').hexdigest()}  {APK}\n")
        result, writes = self.publish(ANDROID="true")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(f" {APK} {APK}.sha256 ", writes[0])
        self.assertIn(f"--title {NAME} ", writes[0])
        notes = (self.root / "notes.md").read_text(encoding="utf-8")
        self.assertTrue(notes.startswith(NAME + "\n<!-- android=true sources=false -->"))

    def test_publish_checks_each_pair_even_when_the_count_is_right(self) -> None:
        checksum = f"{hashlib.sha256(b'app').hexdigest()}  {APK}\n"
        for data, digest in ((None, None), (None, checksum), ("app", None), ("changed", checksum),
                             ("app", checksum.replace(APK, FILES[0]))):
            with self.subTest(data=data, digest=digest):
                for name, value in ((APK, data), (APK + ".sha256", digest)):
                    self.write("nightly/" + (name if value else name + ".other"), value or "")
                result, writes = self.publish(ANDROID="true")
                for path in (self.root / "nightly").iterdir():
                    path.unlink()
                (self.root / "calls.txt").unlink(missing_ok=True)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(writes, [])

    def test_renewing_names_the_new_build_only_when_every_file_fits(self) -> None:
        self.published()
        result, writes = self.publish()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual([call.replace(_bash_path(self.root), "T") for call in writes], [
            f"release edit nightly --title {UPDATING} --prerelease --latest=false",
            f"release upload nightly {' '.join(FILES)} --clobber",
            f"api -X PATCH repos/o/r/git/refs/tags/nightly -f sha={HEAD} -F force=false --silent",
            "api -X DELETE repos/o/r/releases/assets/11 --silent",
            f"release edit nightly --title {NAME} --notes-file T/notes.md "
            "--prerelease --latest=false"])
        notes = (self.root / "notes.md").read_text(encoding="utf-8")
        self.assertTrue(notes.startswith(NAME + "\n<!-- android=false sources=false -->"))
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
                ("a missing APK", {}, {"ANDROID": "true"}),
                ("a missing file", {}, {"SOURCES_URL": ""})):
            with self.subTest(reason=reason):
                (self.root / "calls.txt").unlink(missing_ok=True)
                self.published()
                for name, value in change.items():
                    self.write(name, value)
                result, writes = self.publish(**more)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(writes, [])

    def test_a_failure_on_the_way_leaves_no_title_that_names_a_build(self) -> None:
        self.published()
        for failing, deletes in (("release upload", 0), ("-X PATCH", 0), ("-X DELETE", 1), ("--notes-file", 1)):
            with self.subTest(failing=failing):
                (self.root / "calls.txt").unlink(missing_ok=True)
                result, writes = self.publish(FAIL_ON=failing)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(len([call for call in writes if "DELETE" in call]), deletes)
                # The page keeps this title, which the next night's plan does not take for a finished build.
                self.assertIn(f"--title {UPDATING} ", writes[0])
                self.assertIn(failing, writes[-1])
        (self.root / "calls.txt").unlink(missing_ok=True)
        result, writes = self.publish(FAIL_ON=f"--title {UPDATING}")
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(len(writes), 1, writes)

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
        notes = NAME + "\n<!-- android=false sources=false -->"

        def check(names: list[str], build: str, body: str = notes, state: str = "uploaded") -> None:
            assets = [{"name": name, "state": state} for name in names]
            self.write("release", json.dumps({"name": NAME, "body": body, "assets": assets}))
            with self.subTest(body=body, names=names, state=state):
                self.assertEqual(self.plan()["build"], build)

        check(FILES, "true")
        self.write("tag", HEAD)
        check(FILES, "false")
        android = notes.replace("android=false", "android=true")
        full = FILES + [APK, APK + ".sha256"]
        check(full, "false", android)
        check(full, "true")
        check(FILES, "true", android)
        for missing in full:
            check([name for name in full if name != missing], "true", android)
        check(FILES, "true", state="starter")
        for unfinished in full:
            assets = [{"name": name, "state": "starter" if name == unfinished else "uploaded"} for name in full]
            self.write("release", json.dumps({"name": NAME, "body": android, "assets": assets}))
            with self.subTest(unfinished=unfinished):
                self.assertEqual(self.plan()["build"], "true")
        self.write("release", json.dumps({"name": UPDATING, "body": android, "assets": [
            {"name": name, "state": "uploaded"} for name in full]}))
        self.assertEqual(self.plan()["build"], "true")
        check(FILES, "true", NAME)
        check(FILES, "true", notes.replace("20261230", "20261229"))
        check([name.replace("20261230", "20261229") for name in FILES], "true")
        check(FILES + [name.replace("20261230", "20261229") for name in full[-2:]], "true", android)
        local = notes.replace("sources=false", "sources=true")
        sources = f"nakagawa-recomp-{NAME}-prerequisite-sources.zip"
        check(FILES, "true", local)
        check(FILES + [sources], "true", local)
        check(FILES + [sources, sources + ".sha256"], "false", local)
        self.assertEqual(self.plan(FORCE="true")["build"], "true")
        self.write("release", "{}")
        found = self.plan()
        self.assertEqual(found["build"], "true")
        self.assertRegex(found["name"], rf"^nightly-20\d{{6}}-{HEAD[:7]}$")
        self.assertEqual(found["date"].replace("-", ""), found["name"].split("-")[1])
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
