# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""The download checks in the v0.1.0 release notes, run as a player would run them (#4539).

Each PowerShell block of **Checking your download** in ``docs/RELEASE_NOTES_v0.1.0.md`` is run unchanged (only the
commit placeholder is filled in) in Windows PowerShell 5.1 and in PowerShell 7, whichever are installed, against a
synthetic package whose ``SHA256SUMS.txt`` comes from the production writer ``stage_install.write_sha256sums``. Each
block must end with one line that starts with ``PASSED`` only when every listed file was found and matched, and with
``FAILED`` otherwise: a missing file, an empty or missing list, a changed file, or any one failed attestation among
later successes. ``gh`` is a stand-in on ``PATH`` that accepts a file only when its SHA-256 is one it was told was
attested, so no network or GitHub sign-in is used. A shell that is not installed is reported SKIP, never a pass.
"""

from __future__ import annotations

from functools import partial
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest
import zipfile

TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parent
sys.path.insert(0, str(TOOLS))

import stage_install  # noqa: E402

NOTES = ROOT / "docs" / "RELEASE_NOTES_v0.1.0.md"
SECTION = "## Checking your download"
ZIP_NAME = "nakagawa-recomp-0.1.0-windows-x64.zip"
COMMIT_PLACEHOLDER = "<the full 40-character commit>"
COMMIT = "0123456789abcdef0123456789abcdef01234567"
REPO = "Jstar269/Nakagawa-Recomp"
SIGNER = "Jstar269/Nakagawa-Recomp/.github/workflows/provenance-attestation.yml"
PACKAGE = {
    "bin/nakagawa_player.exe": b"synthetic player bytes",
    "bin/SDL3.dll": b"synthetic SDL3 bytes",
    "bin/demos/demo one/demo.exe": b"synthetic demo bytes",
    "README.txt": b"synthetic readme",
}

# The stand-in for the GitHub CLI: it checks the exact arguments the notes pass and accepts a file only when its
# SHA-256 is listed as attested in the state file, logging every call.
GH_STUB = """\
import hashlib, json, os, sys
state = json.loads(open(os.environ["NK_GH_STUB_STATE"], encoding="utf-8").read())
args = sys.argv[1:]
with open(state["log"], "a", encoding="utf-8") as log:
    log.write(json.dumps(args) + "\\n")
expected_tail = ["--repo", state["repo"], "--signer-workflow", state["signer"],
                 "--source-ref", "refs/heads/main", "--source-digest", state["commit"]]
if len(args) != 3 + len(expected_tail) or args[:2] != ["attestation", "verify"] or args[3:] != expected_tail:
    sys.exit(2)
with open(args[2], "rb") as handle:
    digest = hashlib.sha256(handle.read()).hexdigest()
sys.exit(0 if digest in state["attested"] else 1)
"""


def notes_blocks() -> list[str]:
    """The PowerShell blocks of the notes' download section, in order, without their list indent."""
    text = NOTES.read_text(encoding="utf-8")
    start = text.index(SECTION)
    end = text.find("\n## ", start + len(SECTION))
    section = text[start:end if end != -1 else len(text)]
    blocks = []
    lines = section.splitlines()
    index = 0
    while index < len(lines):
        if lines[index].strip() == "```powershell":
            body = []
            index += 1
            while lines[index].strip() != "```":
                body.append(lines[index])
                index += 1
            blocks.append(textwrap.dedent("\n".join(body)) + "\n")
        index += 1
    return blocks


def installed_shells() -> list[str]:
    """Windows PowerShell 5.1 and PowerShell 7, whichever this machine has."""
    found = []
    for name in ("powershell", "pwsh"):
        path = shutil.which(name)
        if path:
            found.append(path)
    return found


def make_package(folder: Path) -> Path:
    """A synthetic extracted package with its production ``SHA256SUMS.txt``."""
    stage = folder / "nakagawa-recomp-0.1.0-windows-x64"
    for name, data in PACKAGE.items():
        path = stage / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
    stage_install.write_sha256sums(stage)
    return stage


def last_line(output: str) -> str:
    lines = [line for line in output.splitlines() if line.strip()]
    return lines[-1] if lines else ""


class DownloadChecksTest(unittest.TestCase):
    """Every block ends with an unambiguous PASSED or FAILED line."""

    def setUp(self) -> None:
        self.shells = installed_shells()
        if not self.shells:
            self.skipTest("neither Windows PowerShell nor PowerShell 7 is installed")
        self.blocks = notes_blocks()
        self.assertEqual(len(self.blocks), 3, "the section has the ZIP, list and attestation blocks")
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.temp = Path(temp.name)

    def run_block(self, shell: str, block: str, cwd: Path, env: dict | None = None) -> subprocess.CompletedProcess:
        # A player opens a new PowerShell window. Without PSModulePath each shell builds its own default, as a new
        # window does; one inherited from PowerShell 7 would make Windows PowerShell 5.1 load 7's modules.
        child = {key: value for key, value in (os.environ if env is None else env).items()
                 if key.casefold() != "psmodulepath"}
        return subprocess.run([shell, "-NoProfile", "-NonInteractive", "-Command", block], cwd=cwd, env=child,
                              capture_output=True, text=True, timeout=300)

    def assert_result(self, done: subprocess.CompletedProcess, verdict: str, *fragments: str) -> None:
        detail = f"stdout:\n{done.stdout}\nstderr:\n{done.stderr}"
        self.assertTrue(last_line(done.stdout).startswith(verdict), detail)
        self.assertEqual(done.stdout.count("PASSED"), 1 if verdict == "PASSED" else 0, detail)
        for fragment in fragments:
            self.assertIn(fragment, done.stdout, detail)

    def zip_folder(self, case: str, *, zip_bytes: bytes | None, sums: str | None) -> Path:
        folder = self.temp / "zip" / case
        folder.mkdir(parents=True)
        if zip_bytes is not None:
            (folder / ZIP_NAME).write_bytes(zip_bytes)
        if sums is not None:
            (folder / f"{ZIP_NAME}.sha256").write_bytes(sums.encode("utf-8"))
        return folder

    def test_zip_check(self) -> None:
        package = make_package(self.temp / "pkg")
        archive = self.temp / ZIP_NAME
        with zipfile.ZipFile(archive, "w") as out:
            for path in sorted(package.rglob("*")):
                if path.is_file():
                    out.write(path, path.relative_to(package.parent).as_posix())
        data = archive.read_bytes()
        # The release recipe writes "<hash>  <name>" and a newline with Set-Content (CRLF on Windows).
        sums = f"{hashlib.sha256(data).hexdigest()}  {ZIP_NAME}\r\n"
        cases = {
            "good": ("PASSED", data, sums),
            "changed": ("FAILED", data + b"!", sums),
            "no-checksum-file": ("FAILED", data, None),
            "empty-checksum-file": ("FAILED", data, ""),
            "no-zip": ("FAILED", None, sums),
            "nothing": ("FAILED", None, None),
        }
        for shell in self.shells:
            for case, (verdict, zip_bytes, sums_text) in cases.items():
                with self.subTest(shell=shell, case=case):
                    folder = self.zip_folder(f"{Path(shell).stem}-{case}", zip_bytes=zip_bytes, sums=sums_text)
                    self.assert_result(self.run_block(shell, self.blocks[0], folder), verdict)

    def fresh_package(self, tag: str, case: str) -> Path:
        return make_package(self.temp / "list" / f"{tag}-{case}")

    def test_listed_files_check(self) -> None:
        for shell in self.shells:
            tag = Path(shell).stem
            fresh = partial(self.fresh_package, tag)

            with self.subTest(shell=shell, case="good"):
                done = self.run_block(shell, self.blocks[1], fresh("good"))
                self.assert_result(done, "PASSED", f"all {len(PACKAGE)} listed files were found and match")

            with self.subTest(shell=shell, case="changed"):
                stage = fresh("changed")
                (stage / "bin/SDL3.dll").write_bytes(b"changed")
                self.assert_result(self.run_block(shell, self.blocks[1], stage), "FAILED",
                                   "does not match: bin/SDL3.dll")

            with self.subTest(shell=shell, case="missing-file"):
                stage = fresh("missing")
                (stage / "bin/demos/demo one/demo.exe").unlink()
                self.assert_result(self.run_block(shell, self.blocks[1], stage), "FAILED",
                                   "missing: bin/demos/demo one/demo.exe")

            with self.subTest(shell=shell, case="empty-list"):
                stage = fresh("empty")
                (stage / stage_install.SUMS_NAME).write_bytes(b"")
                self.assert_result(self.run_block(shell, self.blocks[1], stage), "FAILED",
                                   "SHA256SUMS.txt lists no files")

            with self.subTest(shell=shell, case="no-list"):
                stage = fresh("nolist")
                (stage / stage_install.SUMS_NAME).unlink()
                self.assert_result(self.run_block(shell, self.blocks[1], stage), "FAILED",
                                   "SHA256SUMS.txt is missing or cannot be read", "SHA256SUMS.txt lists no files")

            with self.subTest(shell=shell, case="unreadable-line"):
                stage = fresh("badline")
                sums = stage / stage_install.SUMS_NAME
                sums.write_bytes(sums.read_bytes() + b"not a checksum line\n")
                self.assert_result(self.run_block(shell, self.blocks[1], stage), "FAILED",
                                   "unreadable line in SHA256SUMS.txt: not a checksum line")

    def gh_env(self, folder: Path, attested: set[str], *, with_gh: bool = True) -> tuple[dict, Path]:
        """An environment whose PATH starts with the ``gh`` stand-in, or holds no ``gh`` at all."""
        stub_dir = folder / "stub"
        stub_dir.mkdir(parents=True)
        log = folder / "gh-calls.jsonl"
        log.write_text("", encoding="utf-8")
        state = folder / "gh-state.json"
        state.write_text(json.dumps({"log": str(log), "repo": REPO, "signer": SIGNER, "commit": COMMIT,
                                     "attested": sorted(attested)}), encoding="utf-8")
        (stub_dir / "gh_stub.py").write_text(GH_STUB, encoding="utf-8")
        if os.name == "nt":
            (stub_dir / "gh.cmd").write_text(
                f'@"{sys.executable}" "{stub_dir / "gh_stub.py"}" %*\r\n@exit /b %ERRORLEVEL%\r\n', encoding="utf-8")
        else:
            launcher = stub_dir / "gh"
            launcher.write_text(f'#!/bin/sh\nexec "{sys.executable}" "{stub_dir / "gh_stub.py"}" "$@"\n',
                                encoding="utf-8")
            launcher.chmod(0o755)
        env = dict(os.environ)
        env["NK_GH_STUB_STATE"] = str(state)
        if with_gh:
            env["PATH"] = str(stub_dir) + os.pathsep + env.get("PATH", "")
        else:
            empty = folder / "no-gh"
            empty.mkdir()
            system = [str(Path(os.environ.get("SystemRoot", "C:/Windows")) / "System32")] if os.name == "nt" else []
            env["PATH"] = os.pathsep.join([str(empty), *system])
        return env, log

    def test_attestation_check(self) -> None:
        block = self.blocks[2]
        self.assertEqual(block.count(COMMIT_PLACEHOLDER), 1, "the commit placeholder appears once")
        filled = block.replace(COMMIT_PLACEHOLDER, COMMIT)
        digests = {name: hashlib.sha256(data).hexdigest() for name, data in PACKAGE.items() if name.startswith("bin/")}
        for shell in self.shells:
            tag = Path(shell).stem
            with self.subTest(shell=shell, case="good"):
                folder = self.temp / "gh" / f"{tag}-good"
                stage = make_package(folder)
                env, log = self.gh_env(folder, set(digests.values()))
                self.assert_result(self.run_block(shell, filled, stage, env), "PASSED",
                                   f"all {len(digests)} files under bin verified")
                self.assertEqual(len(log.read_text(encoding="utf-8").splitlines()), len(digests))

            # Each file in turn is the one that fails, so one case fails first and is followed by successes.
            for number, failing in enumerate(sorted(digests)):
                with self.subTest(shell=shell, case=f"one-fails-{failing}"):
                    folder = self.temp / "gh" / f"{tag}-fail-{number}"
                    stage = make_package(folder)
                    env, log = self.gh_env(folder, {d for n, d in digests.items() if n != failing})
                    done = self.run_block(shell, filled, stage, env)
                    self.assert_result(done, "FAILED", str(Path(failing)))
                    self.assertEqual(len(log.read_text(encoding="utf-8").splitlines()), len(digests))

            with self.subTest(shell=shell, case="empty-bin"):
                folder = self.temp / "gh" / f"{tag}-empty"
                stage = make_package(folder)
                shutil.rmtree(stage / "bin")
                (stage / "bin").mkdir()
                env, log = self.gh_env(folder, set(digests.values()))
                self.assert_result(self.run_block(shell, filled, stage, env), "FAILED",
                                   "there are no files under bin")
                self.assertEqual(log.read_text(encoding="utf-8"), "")

            with self.subTest(shell=shell, case="placeholder-left"):
                folder = self.temp / "gh" / f"{tag}-placeholder"
                stage = make_package(folder)
                env, log = self.gh_env(folder, set(digests.values()))
                self.assert_result(self.run_block(shell, block, stage, env), "FAILED",
                                   "Commit is not a full 40-character commit")
                self.assertEqual(log.read_text(encoding="utf-8"), "")

            with self.subTest(shell=shell, case="no-gh"):
                folder = self.temp / "gh" / f"{tag}-nogh"
                stage = make_package(folder)
                env, _ = self.gh_env(folder, set(digests.values()), with_gh=False)
                self.assert_result(self.run_block(shell, filled, stage, env), "FAILED",
                                   "the GitHub CLI (gh) is not installed")


if __name__ == "__main__":
    unittest.main()
