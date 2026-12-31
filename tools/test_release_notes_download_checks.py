# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""The download checks in the v0.1.0 release notes, run as a player would run them (#4539).

Each PowerShell block of **Checking your download** in ``docs/RELEASE_NOTES_v0.1.0.md`` is run unchanged (only the
commit placeholder is filled in) against a synthetic package whose ``SHA256SUMS.txt`` comes from the production writer
``stage_install.write_sha256sums``. The package holds a file with a non-ASCII name, which the writer lists in UTF-8
without a byte order mark. Each block must end with one line that starts with ``PASSED`` only when every listed file
was found and matched and the folder holds nothing else, and with ``FAILED`` otherwise: a missing file, an empty or
missing list, a changed file, an extra file (hidden or not), a folder that cannot be fully listed, or any one failed
attestation among later successes. ``gh`` is a stand-in on ``PATH`` that accepts a file only when its SHA-256 is one it
was told was attested, so no network or GitHub sign-in is used.

A block runs as a whole script (``-Command``) and, for some cases, also as prompt input (``-File -``), where
PowerShell runs each complete statement as soon as it has read it, as a console does with pasted lines. A block that
is not one statement can then print ``PASSED`` before its checks have run.

Windows PowerShell 5.1 and PowerShell 7 each have their own three tests, so a shell that is not installed shows as
three skipped tests, never as a pass. Finding a shell and running a block both start it without an inherited
``PSModulePath`` and, on Linux and macOS, with ``HOME`` and the XDG folders pointed inside a temporary folder. Nothing
changes where PowerShell keeps its caches on Windows. Each shell gets a copy of the environment, and after each run the
test checks that its own environment is unchanged (#4721).

Two more tests need no shell: they pin the SmartScreen advice in ``docs/FIRST_GAME.md``, to go on only past an
unrecognized-app warning and to stop on a malware warning, a reported threat or an antivirus detection (#4826), and the
notes' own stop rule and link to that advice (#4828).
"""

from __future__ import annotations

from collections.abc import Mapping
from functools import cache
import hashlib
import json
import os
from pathlib import Path
import re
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
GUIDE = ROOT / "docs" / "FIRST_GAME.md"
SECTION = "## Checking your download"
GUIDE_SECTION = "## 3. Extract and start"
ZIP_NAME = "nakagawa-recomp-0.1.0-windows-x64.zip"
COMMIT_PLACEHOLDER = "<the full 40-character commit>"
COMMIT = "0123456789abcdef0123456789abcdef01234567"
REPO = "Jstar269/Nakagawa-Recomp"
SIGNER = "Jstar269/Nakagawa-Recomp/.github/workflows/provenance-attestation.yml"
PACKAGE = {
    "bin/nakagawa_player.exe": b"synthetic player bytes",
    "bin/SDL3.dll": b"synthetic SDL3 bytes",
    "bin/demos/demo one/demo.exe": b"synthetic demo bytes",
    "bin/licences/\u00e9chantillon.txt": b"synthetic non-ASCII name",
    "README.txt": b"synthetic readme",
}
EXTRA = b"synthetic extra file"
# What prompt input echoes back: the prompt with the statement it read, and each continuation line.
ECHO = re.compile(r"^(PS .*?>( |$)|>>( |$))")
# Terminal control that PowerShell 7 on Linux writes around each line it reads as prompt input (the cursor-key mode,
# ESC[?1h and ESC[?1l, on hosted CI): a console acts on it and shows nothing, so it is not part of what was printed.
TERMINAL_CONTROL = re.compile(r"\x1b(\[[0-?]*[ -/]*[@-~]|[=>])")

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


def shell_env(base: Mapping[str, str], home: Path) -> dict[str, str]:
    """``base`` for a new PowerShell window: no ``PSModulePath``, and on Linux and macOS a home inside ``home``.

    Without PSModulePath each shell builds its own default, as a new window does; one inherited from PowerShell 7 would
    make Windows PowerShell 5.1 load 7's modules.
    """
    child = {key: value for key, value in base.items() if key.casefold() != "psmodulepath"}
    if os.name != "nt":
        for key, sub in (("HOME", ""), ("XDG_CACHE_HOME", ".cache"), ("XDG_DATA_HOME", ".local/share"),
                         ("XDG_CONFIG_HOME", ".config")):
            (home / sub).mkdir(parents=True, exist_ok=True)
            child[key] = str(home / sub)
    return child


@cache
def find_shell(command: str, edition: str) -> tuple[str | None, str]:
    """The path of ``command`` when it is PowerShell of ``edition``, else ``None`` and the reason."""
    path = shutil.which(command)
    if path is None:
        return None, f"{command} is not on PATH"
    with tempfile.TemporaryDirectory() as home:
        done = subprocess.run([path, "-NoProfile", "-NonInteractive", "-Command", "$PSVersionTable.PSEdition"],
                              env=shell_env(os.environ, Path(home) / "home"), capture_output=True, text=True,
                              timeout=120)
    found = done.stdout.strip()
    if found != edition:
        return None, f"{path} reports PowerShell edition {found!r}, not {edition!r}"
    return path, ""


def make_package(folder: Path) -> Path:
    """A synthetic extracted package with its production ``SHA256SUMS.txt``."""
    stage = folder / "nakagawa-recomp-0.1.0-windows-x64"
    for name, data in PACKAGE.items():
        path = stage / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
    stage_install.write_sha256sums(stage)
    return stage


def add_hidden_file(folder: Path) -> str:
    """Add a file that PowerShell lists only with ``-Force``; return its name."""
    path = folder / ".hidden.dll"
    path.write_bytes(EXTRA)
    if os.name == "nt":
        import ctypes

        hidden = 0x2  # FILE_ATTRIBUTE_HIDDEN
        if not ctypes.windll.kernel32.SetFileAttributesW(str(path), hidden):  # type: ignore[attr-defined]
            raise OSError(f"cannot hide {path}")
    return path.name


def switch_backup_right(on: bool) -> bool:
    """Windows: turn this process's backup right on or off, and return whether that changed it.

    What it starts inherits that. With the right on, a program can list any folder. MSYS2 turns it on for all it starts
    as an administrator, such as this test on a hosted runner; a shell that a player opens has it off.
    """
    import ctypes
    from ctypes import wintypes

    advapi32 = ctypes.WinDLL("advapi32", use_last_error=True)  # type: ignore[attr-defined]
    # TOKEN_PRIVILEGES with one entry: how many, the right's LUID (two numbers), SE_PRIVILEGE_ENABLED or nothing.
    wanted, before = (wintypes.DWORD * 4)(1, 0, 0, 2 if on else 0), (wintypes.DWORD * 4)()
    token, size = wintypes.HANDLE(), wintypes.DWORD()
    this_process, adjust_and_query = wintypes.HANDLE(-1), 0x28
    done = advapi32.OpenProcessToken(this_process, adjust_and_query, ctypes.byref(token))
    if done:
        done = (advapi32.LookupPrivilegeValueW(None, "SeBackupPrivilege", ctypes.byref(wanted, 4)) and
                advapi32.AdjustTokenPrivileges(token, False, wanted, ctypes.sizeof(before), before, ctypes.byref(size)))
    error = ctypes.get_last_error()  # type: ignore[attr-defined]
    if token:
        ctypes.WinDLL("kernel32").CloseHandle(token)  # type: ignore[attr-defined]
    if not done:
        raise OSError(f"cannot switch the backup right: Windows error {error}")
    # `before` holds an entry only when the right changed. An account that has no such right changes nothing.
    return bool(before[0])


def deny_listing(folder: Path) -> tuple[bool, str]:
    """Make ``folder`` unlistable for this user, undone at cleanup; False and why when that is not possible."""
    if os.name == "nt":
        user = subprocess.run(["whoami"], capture_output=True, text=True, check=True).stdout.strip()
        subprocess.run(["icacls", str(folder), "/deny", f"{user}:(RD)"], capture_output=True, check=True)
        return True, user
    if os.geteuid() == 0:
        return False, "root can list any folder"
    folder.chmod(0)
    return True, ""


def allow_listing(folder: Path, user: str) -> None:
    if os.name == "nt":
        subprocess.run(["icacls", str(folder), "/remove:d", user], capture_output=True, check=True)
    else:
        folder.chmod(0o755)


def last_line(output: str) -> str:
    lines = [line for line in output.splitlines() if line.strip()]
    return lines[-1] if lines else ""


def printed_by_prompt_input(stdout: str) -> str:
    """What a block run as prompt input printed: its echoed source and the terminal control around it removed."""
    text = TERMINAL_CONTROL.sub("", stdout)
    return "".join(line for line in text.splitlines(keepends=True) if not ECHO.match(line))


# The two shells a player may open: the command, the edition it must report, and the tests' name for it.
WINDOWS_POWERSHELL = ("powershell", "Desktop")
POWERSHELL_7 = ("pwsh", "Core")


class DownloadChecksTest(unittest.TestCase):
    """Every block ends with an unambiguous PASSED or FAILED line, in each shell on its own."""

    def setUp(self) -> None:
        self.blocks = notes_blocks()
        self.assertEqual(len(self.blocks), 3, "the section has the ZIP, list and attestation blocks")
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.temp = Path(temp.name)
        # Each shell gets its own copy of the environment: nothing a test does reaches this process's own.
        self.environment = dict(os.environ)
        # Without the backup right, as a player's shell, a folder that is closed to this account stays closed.
        if os.name == "nt" and switch_backup_right(False):
            self.addCleanup(switch_backup_right, True)

    def use_shell(self, shell: tuple[str, str]) -> None:
        """Run the blocks in ``shell``, or skip this test, visibly, when it is not installed."""
        path, reason = find_shell(*shell)
        if path is None:
            self.skipTest(reason)
        self.shell = path

    def test_zip_check_windows_powershell(self) -> None:
        self.use_shell(WINDOWS_POWERSHELL)
        self.zip_check()

    def test_zip_check_powershell_7(self) -> None:
        self.use_shell(POWERSHELL_7)
        self.zip_check()

    def test_listed_files_check_windows_powershell(self) -> None:
        self.use_shell(WINDOWS_POWERSHELL)
        self.listed_files_check()

    def test_listed_files_check_powershell_7(self) -> None:
        self.use_shell(POWERSHELL_7)
        self.listed_files_check()

    def test_attestation_check_windows_powershell(self) -> None:
        self.use_shell(WINDOWS_POWERSHELL)
        self.attestation_check()

    def test_attestation_check_powershell_7(self) -> None:
        self.use_shell(POWERSHELL_7)
        self.attestation_check()

    def run_block(self, block: str, cwd: Path, env: dict | None = None, *,
                  prompt: bool = False) -> subprocess.CompletedProcess:
        """Run ``block`` in a new shell: whole, or with ``prompt`` as prompt input, one statement at a time."""
        child = shell_env(os.environ if env is None else env, self.temp / "home")
        if prompt:
            # A blank line ends the input, as Enter on an empty prompt does.
            args, stdin = ["-File", "-"], block + "\n"
        else:
            args, stdin = ["-Command", block], None
        done = subprocess.run([self.shell, "-NoProfile", "-NonInteractive", *args], cwd=cwd, env=child, input=stdin,
                              capture_output=True, encoding="utf-8", errors="replace", timeout=300)
        if prompt:
            # Keep only what the block printed, so its echoed source cannot count as its result.
            done.stdout = printed_by_prompt_input(done.stdout)
        # Names only: a value can be a path or a secret, and the failure message would print it.
        changed = sorted(key for key in {*os.environ, *self.environment}
                         if os.environ.get(key) != self.environment.get(key))
        self.assertEqual(changed, [], "the test changed its own environment")
        return done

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

    def zip_check(self) -> None:
        package = make_package(self.temp / "pkg")
        archive = self.temp / ZIP_NAME
        with zipfile.ZipFile(archive, "w") as out:
            for path in sorted(package.rglob("*")):
                if path.is_file():
                    out.write(path, path.relative_to(package).as_posix())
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
        for case, (verdict, zip_bytes, sums_text) in cases.items():
            with self.subTest(case=case):
                folder = self.zip_folder(case, zip_bytes=zip_bytes, sums=sums_text)
                self.assert_result(self.run_block(self.blocks[0], folder), verdict)
        for case in ("good", "changed"):
            with self.subTest(case=f"prompt-{case}"):
                verdict, zip_bytes, sums_text = cases[case]
                folder = self.zip_folder(f"prompt-{case}", zip_bytes=zip_bytes, sums=sums_text)
                self.assert_result(self.run_block(self.blocks[0], folder, prompt=True), verdict)

    def fresh_package(self, case: str) -> Path:
        return make_package(self.temp / "list" / case)

    def listed_files_check(self) -> None:
        block = self.blocks[1]
        with self.subTest(case="good"):
            # The good package holds bin/licences/échantillon.txt, listed in UTF-8 without a byte order mark.
            done = self.run_block(block, self.fresh_package("good"))
            self.assert_result(done, "PASSED",
                               f"all {len(PACKAGE)} listed files were found and match, and there are no other files")

        with self.subTest(case="changed"):
            stage = self.fresh_package("changed")
            (stage / "bin/SDL3.dll").write_bytes(b"changed")
            self.assert_result(self.run_block(block, stage), "FAILED", "does not match: bin/SDL3.dll")

        with self.subTest(case="prompt-good"):
            done = self.run_block(block, self.fresh_package("prompt-good"), prompt=True)
            self.assert_result(done, "PASSED", f"all {len(PACKAGE)} listed files were found and match")

        with self.subTest(case="prompt-extra-file"):
            stage = self.fresh_package("prompt-extra")
            (stage / "bin/extra.dll").write_bytes(EXTRA)
            self.assert_result(self.run_block(block, stage, prompt=True), "FAILED", "not on the list: bin/extra.dll")

        with self.subTest(case="changed-non-ascii"):
            stage = self.fresh_package("changed-non-ascii")
            (stage / "bin/licences/\u00e9chantillon.txt").write_bytes(b"changed")
            self.assert_result(self.run_block(block, stage), "FAILED", "1 problem(s)")

        with self.subTest(case="missing-file"):
            stage = self.fresh_package("missing")
            (stage / "bin/demos/demo one/demo.exe").unlink()
            self.assert_result(self.run_block(block, stage), "FAILED", "missing: bin/demos/demo one/demo.exe")

        with self.subTest(case="empty-list"):
            stage = self.fresh_package("empty")
            (stage / stage_install.SUMS_NAME).write_bytes(b"")
            self.assert_result(self.run_block(block, stage), "FAILED", "SHA256SUMS.txt lists no files")

        with self.subTest(case="no-list"):
            stage = self.fresh_package("nolist")
            (stage / stage_install.SUMS_NAME).unlink()
            self.assert_result(self.run_block(block, stage), "FAILED",
                               "SHA256SUMS.txt is missing or cannot be read", "SHA256SUMS.txt lists no files")

        with self.subTest(case="unreadable-line"):
            stage = self.fresh_package("badline")
            sums = stage / stage_install.SUMS_NAME
            sums.write_bytes(sums.read_bytes() + b"not a checksum line\n")
            self.assert_result(self.run_block(block, stage), "FAILED",
                               "unreadable line in SHA256SUMS.txt: not a checksum line")

        with self.subTest(case="extra-file"):
            stage = self.fresh_package("extra")
            (stage / "bin/extra.dll").write_bytes(EXTRA)
            self.assert_result(self.run_block(block, stage), "FAILED", "not on the list: bin/extra.dll")

        with self.subTest(case="extra-hidden-file"):
            stage = self.fresh_package("hidden")
            name = add_hidden_file(stage / "bin")
            self.assert_result(self.run_block(block, stage), "FAILED", f"not on the list: bin/{name}")

        with self.subTest(case="folder-cannot-be-listed"):
            stage = self.fresh_package("denied")
            denied = stage / "bin" / "demos"
            denied_ok, user = deny_listing(denied)
            if not denied_ok:
                self.skipTest(user)
            self.addCleanup(allow_listing, denied, user)
            self.assert_result(self.run_block(block, stage), "FAILED", "the folder cannot be fully read")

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

    def calls(self, log: Path) -> int:
        return len(log.read_text(encoding="utf-8").splitlines())

    def attestation_check(self) -> None:
        block = self.blocks[2]
        self.assertEqual(block.count(COMMIT_PLACEHOLDER), 1, "the commit placeholder appears once")
        filled = block.replace(COMMIT_PLACEHOLDER, COMMIT)
        digests = {name: hashlib.sha256(data).hexdigest() for name, data in PACKAGE.items() if name.startswith("bin/")}
        with self.subTest(case="good"):
            folder = self.temp / "gh" / "good"
            stage = make_package(folder)
            env, log = self.gh_env(folder, set(digests.values()))
            self.assert_result(self.run_block(filled, stage, env), "PASSED",
                               f"all {len(digests)} files under bin verified")
            self.assertEqual(self.calls(log), len(digests))

        # Each file in turn is the one that fails, so one case fails first and is followed by successes.
        for number, failing in enumerate(sorted(digests)):
            with self.subTest(case=f"one-fails-{number}"):
                folder = self.temp / "gh" / f"fail-{number}"
                stage = make_package(folder)
                env, log = self.gh_env(folder, {d for n, d in digests.items() if n != failing})
                done = self.run_block(filled, stage, env)
                # Windows PowerShell 5.1 prints in the console code page, so name a non-ASCII file by its ASCII tail.
                self.assert_result(done, "FAILED", str(Path(failing)) if failing.isascii() else "chantillon.txt")
                self.assertEqual(self.calls(log), len(digests))

        # As prompt input: every file is still checked, and one that fails still fails the check (#4539 review).
        prompt_cases: tuple[tuple[str, str | None], ...] = (("prompt-good", None),
                                                            ("prompt-one-fails", "bin/SDL3.dll"))
        for case, rejected in prompt_cases:
            with self.subTest(case=case):
                folder = self.temp / "gh" / case
                stage = make_package(folder)
                env, log = self.gh_env(folder, {d for n, d in digests.items() if n != rejected})
                done = self.run_block(filled, stage, env, prompt=True)
                if rejected is None:
                    self.assert_result(done, "PASSED", f"all {len(digests)} files under bin verified")
                else:
                    self.assert_result(done, "FAILED", str(Path(rejected)))
                self.assertEqual(self.calls(log), len(digests))

        with self.subTest(case="hidden-unattested-file"):
            folder = self.temp / "gh" / "hidden"
            stage = make_package(folder)
            name = add_hidden_file(stage / "bin")
            env, log = self.gh_env(folder, set(digests.values()))
            self.assert_result(self.run_block(filled, stage, env), "FAILED", name)
            self.assertEqual(self.calls(log), len(digests) + 1)

        with self.subTest(case="bin-cannot-be-listed"):
            folder = self.temp / "gh" / "denied"
            stage = make_package(folder)
            denied = stage / "bin" / "demos"
            denied_ok, user = deny_listing(denied)
            if not denied_ok:
                self.skipTest(user)
            self.addCleanup(allow_listing, denied, user)
            env, log = self.gh_env(folder, set(digests.values()))
            self.assert_result(self.run_block(filled, stage, env), "FAILED",
                               "the files under bin cannot all be listed")
            self.assertEqual(self.calls(log), 0)

        with self.subTest(case="empty-bin"):
            folder = self.temp / "gh" / "empty"
            stage = make_package(folder)
            shutil.rmtree(stage / "bin")
            (stage / "bin").mkdir()
            env, log = self.gh_env(folder, set(digests.values()))
            self.assert_result(self.run_block(filled, stage, env), "FAILED", "there are no files under bin")
            self.assertEqual(self.calls(log), 0)

        with self.subTest(case="placeholder-left"):
            folder = self.temp / "gh" / "placeholder"
            stage = make_package(folder)
            env, log = self.gh_env(folder, set(digests.values()))
            self.assert_result(self.run_block(block, stage, env), "FAILED",
                               "Commit is not a full 40-character commit")
            self.assertEqual(self.calls(log), 0)

        with self.subTest(case="no-gh"):
            folder = self.temp / "gh" / "nogh"
            stage = make_package(folder)
            env, _ = self.gh_env(folder, set(digests.values()), with_gh=False)
            self.assert_result(self.run_block(filled, stage, env), "FAILED", "the GitHub CLI (gh) is not installed")


class SmartScreenWordingTest(unittest.TestCase):
    """The SmartScreen advice keeps its safety rules (#4826) and is written out once (#4828); needs no shell.

    The first-game guide holds the advice. The notes keep the stop rule and link to the guide.
    If the release-day comment's rewrite changes these sentences, change them here on purpose.
    """

    def test_the_guide_says_go_on_only_past_an_unrecognized_app_warning_and_stop_on_a_threat(self) -> None:
        text = GUIDE.read_text(encoding="utf-8")
        start = text.index(GUIDE_SECTION)
        advice = " ".join(text[start:text.index("\n## ", start + 1)].split())
        for sentence in ("Go on only if SmartScreen says the app is unrecognized.",
                         "If Windows or your antivirus says the file might be malicious, reports a threat, or "
                         "quarantines a file, stop and don't run it, even if the checks pass.",
                         "Choose **More info** and then **Run anyway** only when every check passed, any signature "
                         "check you ran succeeded, and no antivirus flagged the file.",
                         "don't turn SmartScreen or your antivirus off."):
            with self.subTest(sentence=sentence):
                self.assertIn(sentence, advice)

    def test_the_notes_keep_the_stop_rule_and_link_to_the_guide(self) -> None:
        text = NOTES.read_text(encoding="utf-8")
        start = text.index(SECTION)
        advice = " ".join(text[start:text.index("```powershell", start)].split())
        for sentence in ("Do the checks below first.",
                         "(FIRST_GAME.md#3-extract-and-start) says when it is safe to go on past the warning.",
                         "If Windows or your antivirus reports a threat, stop and don't run the file, even if the "
                         "checks below pass."):
            with self.subTest(sentence=sentence):
                self.assertIn(sentence, advice)
        self.assertNotIn("Run anyway", advice, "the way past the warning is written out in the guide only")


class PromptInputOutputTest(unittest.TestCase):
    """Prompt input's echo is removed whatever terminal control PowerShell writes around it; needs no shell."""

    # PowerShell 7's prompt-input output on a hosted Ubuntu runner, as the failing run of pull request #4579 shows it
    # (the prompt's folder shortened to its last part).
    HOSTED_LINUX = ("\x1b[?1lPS nakagawa-recomp-0.1.0-windows-x64> \x1b[?1h& {\n"
                    "\x1b[?1l>> \x1b[?1h    $Failed = @()\n"
                    "\x1b[?1l>> \x1b[?1h    Write-Output \"PASSED: all $($Files.Count) files under bin verified\"\n"
                    "\x1b[?1lPASSED: all 4 files under bin verified\n")

    def test_the_result_line_is_the_last_line_once_terminal_control_is_removed(self) -> None:
        printed = printed_by_prompt_input(self.HOSTED_LINUX)
        self.assertEqual(printed, "PASSED: all 4 files under bin verified\n")
        self.assertTrue(last_line(printed).startswith("PASSED"))
        self.assertEqual(printed.count("PASSED"), 1, "an echoed PASSED in the source does not count")

    def test_output_without_terminal_control_keeps_its_bytes(self) -> None:
        plain = "PS zip> & {\n>>     $Zip = 'a.zip'\nFAILED: the SHA-256 of a.zip does not match\n"
        self.assertEqual(printed_by_prompt_input(plain), "FAILED: the SHA-256 of a.zip does not match\n")


if __name__ == "__main__":
    unittest.main()
