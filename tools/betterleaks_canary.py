#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Exercise the pinned Betterleaks policy with synthetic, non-secret canaries.

The script deliberately constructs secret-shaped values from hashes at runtime,
so no credential-shaped literal is committed.  It is an explicit security gate,
not part of the ordinary Python unit-test discovery: the caller must provide the
Betterleaks binary installed from the immutable pre-commit revision.
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import zipfile

try:
    from .nk_core.git_isolation import run_git
except ImportError:
    from nk_core.git_isolation import run_git  # type: ignore[no-redef]


ROOT = Path(__file__).resolve().parent.parent
CONFIG = ROOT / ".betterleaks.toml"
# Betterleaks exits 1 both for "leaks found" and for a fatal error such as a config
# that does not load or a git target that is not a repository. Every scan passes
# --exit-code with this distinct value, so a positive canary passes only on a real
# detection and any other code is reported as a scanner failure.
LEAKS_FOUND_EXIT = 99

# Keep these aligned with the hook and hosted history scan. Betterleaks drops a
# finding whose line carries an inline allow marker unless --no-allow-signatures
# is given, so without it a commit could wave its own secret through.
DETECTION_ONLY = ("--redact", "--validate=false", "--analyze=false", "--no-allow-signatures")
HISTORY_MERGES = "--include=merges"
# History scans skip a blob over 64 MiB by default. GitHub refuses a file over
# 100 MiB, so at this limit no pushed blob is skipped.
HISTORY_MAX_BLOB = "--git-max-blob-mib=100"
HISTORY_OPTIONS = (HISTORY_MERGES, HISTORY_MAX_BLOB)
# Betterleaks logs this for content over any of its size limits, and the scan
# still exits as if complete; the canary and the hosted history scan fail on it.
LIMIT_SKIP = "skipped Git content over a limit"
# The player-state test's allowed module name (.betterleaks.toml), split so that this
# file holds no scanner-shaped literal.
PLAYER_STATE_TEST = "tests/native/test_player_state.c"
PLAYER_STATE_ALLOWED = "libadler." + "1951" + "c218" + ".prx"
# The file that holds the exceptions, at the root of a scanned repository.
CONFIG_NAME = CONFIG.name
# The scanner's default allow markers, built here so that no tracked line carries one.
ALLOW_MARKERS = ("betterleaks" + ":allow", "gitleaks" + ":allow")


def _material(seed: str, length: int) -> str:
    value = ""
    counter = 0
    while len(value) < length:
        value += hashlib.sha256(f"{seed}-{counter}".encode("utf-8")).hexdigest()
        counter += 1
    return value[:length]


def _scan(
    binary: str,
    mode: str,
    target: str,
    *,
    config: Path = CONFIG,
    extra: tuple[str, ...] = (),
    cwd: Path | None = None,
) -> subprocess.CompletedProcess[str]:
    command = [
        binary,
        mode,
        target,
        "--config",
        str(config),
        *DETECTION_ONLY,
        "--exit-code",
        str(LEAKS_FOUND_EXIT),
        *extra,
    ]
    return subprocess.run(
        command,
        cwd=cwd or ROOT,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
        check=False,
    )


def _limit_skips(result: subprocess.CompletedProcess[str]) -> list[str]:
    return [line for line in (result.stderr or "").splitlines() if LIMIT_SKIP in line]


def _require(label: str, result: subprocess.CompletedProcess[str], *, leaks: bool) -> None:
    expected = LEAKS_FOUND_EXIT if leaks else 0
    actual = result.returncode
    skipped = _limit_skips(result)
    if skipped:
        raise RuntimeError(f"{label}: the scanner skipped content over a size limit, so the scan is incomplete\n"
                           + "\n".join(skipped[:5]))
    if actual != expected:
        kind = "" if actual in (0, LEAKS_FOUND_EXIT) else " (a scanner error, not a scan verdict)"
        stderr = "\n".join((result.stderr or "").strip().splitlines()[-5:])
        detail = f"\n{stderr}" if stderr else ""
        raise RuntimeError(f"{label}: expected exit {expected}, got {actual}{kind}{detail}")
    print(f"{label}: PASS")


def _require_limit_warning(label: str, result: subprocess.CompletedProcess[str]) -> None:
    """Require the warning that this script and the hosted history scan search for."""
    if not _limit_skips(result):
        raise RuntimeError(f"{label}: the scanner did not log {LIMIT_SKIP!r} for a blob over its size limit "
                           f"(exit {result.returncode}), so the checks for a skipped blob no longer work")
    if result.returncode != 0:
        raise RuntimeError(f"{label}: expected exit 0 for a skipped blob, got {result.returncode}")
    print(f"{label}: PASS")


def _require_scanner_error(label: str, result: subprocess.CompletedProcess[str]) -> None:
    if result.returncode in (0, LEAKS_FOUND_EXIT):
        raise RuntimeError(f"{label}: expected a scanner error, got the scan verdict {result.returncode}")
    print(f"{label}: PASS")


def _write_synthetic_fixture(path: Path, content: str) -> None:
    """Write a hash-derived fixture through a disposable helper process.

    The parent never stores the synthetic credential-shaped payload through a
    normal application file-write sink; the helper receives it only on stdin
    and writes into the already-private temporary directory.  Nothing is
    logged, and the fixture is removed with the surrounding temp directory.
    """
    helper = (
        "from pathlib import Path; import sys; "
        "Path(sys.argv[1]).write_text(sys.stdin.read(), encoding='utf-8')"
    )
    subprocess.run(
        [sys.executable, "-c", helper, str(path)],
        input=content,
        text=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        check=True,
    )


def _config_with_exceptions(*exceptions: tuple[str, str]) -> str:
    """The scanner's own rules with exact (path, value) exceptions, in .betterleaks.toml's form."""
    clauses = " ||\n".join(
        f'(attributes["path"] == "{path}" &&\n finding["rule_id"] == "generic-api-key" &&\n'
        f' finding["secret"] == "{value}")'
        for path, value in exceptions
    )
    return f"minVersion = \"2.0.0\"\nfilter = '''\n{clauses}\n'''\n\n[extend]\nuseDefault = true\n"


def _build_canaries(directory: Path) -> list[tuple[str, str]]:
    classic = "gh" + "p_" + _material("classic-pat", 36)
    fine_grained = "github" + "_pat_" + _material("fine-grained-pat", 82)
    api_key = _material("generic-api-key", 48)
    aws_access = ("AK" + "IA" + _material("aws-access", 16)).upper()
    aws_secret = _material("aws-secret", 40)
    bearer = _material("bearer-token", 48)
    generic = _material("generic-credential", 64)
    private_header = "-----BEGIN " + "RSA " + "PRIVATE KEY-----"
    private_footer = "-----END " + "RSA " + "PRIVATE KEY-----"
    return [
        ("classic-github-pat", f'token = "{classic}"\n'),
        ("fine-grained-github-pat", f'token = "{fine_grained}"\n'),
        ("generic-api-key", f'api_key = "{api_key}"\n'),
        (
            "aws-access-secret",
            f'aws_access_key_id = "{aws_access}"\naws_secret_access_key = "{aws_secret}"\n',
        ),
        ("bearer-token-assignment", f'bearer_token = "{bearer}"\n'),
        ("high-entropy-credential", f'credential = "{generic}"\n'),
        (
            "synthetic-private-key",
            f"{private_header}\n{_material('private-key', 64)}\n{private_footer}\n",
        ),
    ]


def run(binary: str) -> int:
    if not CONFIG.is_file():
        raise RuntimeError(f"missing Betterleaks config: {CONFIG}")
    with tempfile.TemporaryDirectory(prefix="nakagawa-betterleaks-") as raw:
        temp_root = Path(raw)

        for label, content in _build_canaries(temp_root):
            case = temp_root / f"{label}.txt"
            _write_synthetic_fixture(case, content)
            _require(label, _scan(binary, "fs", str(case)), leaks=True)

        # An inline allow marker on the secret's own line must not hide it.
        for marker in ALLOW_MARKERS:
            tool = marker.split(":")[0]
            marked = temp_root / f"allow-marker-{tool}.txt"
            _write_synthetic_fixture(marked, f'api_key = "{_material(marker, 48)}"  # {marker}\n')
            _require(f"inline-allow-marker-{tool}", _scan(binary, "fs", str(marked)), leaks=True)

        # The scanner must inspect encoded and archive-contained content when
        # the caller explicitly enables the documented traversal depths.
        encoded = temp_root / "encoded.txt"
        encoded.write_text(
            base64.b64encode(f'api_key = "{_material("encoded", 48)}"\n'.encode()).decode(),
            encoding="ascii",
        )
        _require(
            "base64-decoded-secret",
            _scan(binary, "fs", str(encoded), extra=("--max-decode-depth", "5")),
            leaks=True,
        )

        archive = temp_root / "archive.zip"
        with zipfile.ZipFile(archive, "w") as bundle:
            bundle.writestr("nested/secret.txt", f'api_key = "{_material("archive", 48)}"\n')
        _require(
            "archive-contained-secret",
            _scan(binary, "fs", str(archive), extra=("--max-archive-depth", "2")),
            leaks=True,
        )

        # The checked-in fixture is intentionally synthetic and must be
        # filtered; the filter is value- and path-specific, not tools/*.
        _require(
            "deliberate-history-audit-fixture",
            _scan(binary, "fs", "tools/test_history_audit.py"),
            leaks=False,
        )

        markdown = temp_root / "README.md"
        markdown.write_text(
            f"# Synthetic canary\n\napi_key = {_material('markdown', 48)}\n",
            encoding="utf-8",
        )
        _require("markdown-secret", _scan(binary, "fs", str(markdown)), leaks=True)

        unusual_path = temp_root / "path-without-a-source-extension"
        unusual_path.write_text(
            f"credential = {_material('unusual-path', 64)}\n",
            encoding="utf-8",
        )
        _require("unusual-filename", _scan(binary, "fs", str(unusual_path)), leaks=True)

        unsafe_tools = temp_root / "tools"
        unsafe_tools.mkdir()
        (unsafe_tools / "unsafe.py").write_text(
            f'api_key = "{_material("tools-unsafe", 48)}"\n', encoding="utf-8"
        )
        _require("tools-path-variation", _scan(binary, "fs", str(unsafe_tools)), leaks=True)

        mixed_case_dir = temp_root / "mixed-case"
        mixed_case_dir.mkdir()
        mixed_case_path = mixed_case_dir / "ToKeN.TXT"
        mixed_case_path.write_text(
            f'api_key = "{_material("mixed-case-path", 48)}"\n', encoding="utf-8"
        )
        _require("mixed-case-path-variation", _scan(binary, "fs", str(mixed_case_path)), leaks=True)

        moved_fixture = temp_root / "fixtures" / "history-audit-copy.py"
        moved_fixture.parent.mkdir()
        deliberate_value = "gh" + "p_" + "123456789012345678901234567890123456"
        _write_synthetic_fixture(
            moved_fixture,
            f'token = "{deliberate_value}"\n',
        )
        _require("moved-outside-fixture-path", _scan(binary, "fs", str(moved_fixture)), leaks=True)

        # The player-state exception covers one value at one path, not the path.
        player_state = temp_root / "player-state"
        player_state_test = player_state / PLAYER_STATE_TEST
        player_state_test.parent.mkdir(parents=True)
        for label, value, leaks in (
            ("player-state-allowed-value", PLAYER_STATE_ALLOWED, False),
            ("player-state-path-new-value", "libadler." + "7e3a" + "90d4" + ".prx", True),
        ):
            _write_synthetic_fixture(player_state_test, f'    assert(strcmp(key, "{value}") == 0);\n')
            _require(label, _scan(binary, "fs", PLAYER_STATE_TEST, cwd=player_state), leaks=leaks)

        # A config that does not load must not read as a verdict, or a scan that never
        # ran could pass a canary.
        broken_config = temp_root / "broken.betterleaks.toml"
        broken_config.write_text("[[rules]\nid =\n", encoding="utf-8")
        _require_scanner_error(
            "config-that-does-not-load", _scan(binary, "fs", str(markdown), config=broken_config)
        )

        # The same fixture path must not suppress a different value.
        value_repo = temp_root / "value-scope-repo"
        value_fixture = value_repo / "tools" / "test_history_audit.py"
        value_fixture.parent.mkdir(parents=True)
        _write_synthetic_fixture(
            value_fixture,
            f'token = "{"gh" + "p_" + _material("different-fixture-value", 36)}"\n',
        )
        for args in (("init", "-q"),):
            run_git(args, cwd=value_repo, check=True, capture_output=True)
        run_git(
            ["add", "tools/test_history_audit.py"],
            cwd=value_repo,
            check=True,
            capture_output=True,
        )
        run_git(
            ["commit", "-qm", "different synthetic fixture"],
            cwd=value_repo,
            check=True,
        )
        _require("fixture-path-new-value", _scan(binary, "git", str(value_repo)), leaks=True)

        # A second rule matching the allowed value at the allowed path must
        # still report. This proves the project exception is rule-scoped rather
        # than a blanket exemption for that path/value pair.
        rule_config = temp_root / "rule-scope.betterleaks.toml"
        rule_config.write_text(
            CONFIG.read_text(encoding="utf-8")
            + """
[[rules]]
id = "synthetic-secondary-rule"
description = "Synthetic secondary rule for exception-scope testing"
regex = '''(ghp_[0-9]{36})'''
keywords = ["ghp_"]
""",
            encoding="utf-8",
        )
        rule_repo = temp_root / "rule-scope-repo"
        rule_fixture = rule_repo / "tools" / "test_history_audit.py"
        rule_fixture.parent.mkdir(parents=True)
        _write_synthetic_fixture(rule_fixture, f'token = "{deliberate_value}"\n')
        for args in (("init", "-q"),):
            run_git(args, cwd=rule_repo, check=True, capture_output=True)
        run_git(
            ["add", "tools/test_history_audit.py"],
            cwd=rule_repo,
            check=True,
            capture_output=True,
        )
        run_git(
            ["commit", "-qm", "exact synthetic fixture"],
            cwd=rule_repo,
            check=True,
        )
        _require(
            "fixture-secondary-rule",
            _scan(binary, "git", str(rule_repo), config=rule_config),
            leaks=True,
        )

        # Git mode intentionally covers committed history, not ignored or
        # untracked working-tree bytes.  The directory mode remains the
        # publication-critical check for that local state; record both halves
        # so a future CLI/config change cannot silently alter the contract.
        ignored_repo = temp_root / "ignored-repo"
        ignored_repo.mkdir()
        for args in (("init", "-q"),):
            run_git(args, cwd=ignored_repo, check=True, capture_output=True)
        (ignored_repo / ".gitignore").write_text("ignored.txt\n", encoding="utf-8")
        run_git(["add", ".gitignore"], cwd=ignored_repo, check=True, capture_output=True)
        run_git(["commit", "-qm", "ignore synthetic canary"], cwd=ignored_repo, check=True)
        ignored = ignored_repo / "ignored.txt"
        ignored.write_text(
            f'api_key = "{_material("ignored-untracked", 48)}"\n', encoding="utf-8"
        )
        _require("ignored-untracked-directory", _scan(binary, "fs", str(ignored)), leaks=True)
        _require("ignored-untracked-history", _scan(binary, "git", str(ignored_repo)), leaks=False)

        # Prove the history path is not merely a current-tree check: put a
        # positive synthetic value in an ancestor commit and remove it before
        # scanning the resulting repository.
        ancestor = temp_root / "ancestor-repo"
        ancestor.mkdir()
        for args in (("init", "-q"),):
            run_git(args, cwd=ancestor, check=True, capture_output=True)
        (ancestor / "base.txt").write_text("base\n", encoding="utf-8")
        run_git(["add", "base.txt"], cwd=ancestor, check=True, capture_output=True)
        run_git(["commit", "-qm", "base"], cwd=ancestor, check=True)
        ancestor_base = run_git(
            ["rev-parse", "HEAD"], cwd=ancestor, check=True, capture_output=True, text=True
        ).stdout.strip()
        historical = ancestor / "historical.txt"
        historical.write_text(f'api_key = "{_material("ancestor", 48)}"\n', encoding="utf-8")
        run_git(["add", "historical.txt"], cwd=ancestor, check=True, capture_output=True)
        run_git(["commit", "-qm", "synthetic canary"], cwd=ancestor, check=True)
        historical.unlink()
        run_git(["commit", "-qam", "remove synthetic canary"], cwd=ancestor, check=True)
        _require("ancestor-only-secret", _scan(binary, "git", str(ancestor)), leaks=True)
        # The hosted options on a pull request's ordinary commits: --include adds merge
        # patches to the commits scanned, and must not replace them.
        _require(
            "ancestor-only-secret-pull-request-range",
            _scan(
                binary,
                "git",
                str(ancestor),
                extra=(*HISTORY_OPTIONS, f"--revision={ancestor_base}..HEAD"),
            ),
            leaks=True,
        )

        # The hosted history scan also reads the exceptions of a pull request's base commit
        # (ci.yml, "Scan reachable sanitized Git history with Betterleaks"): one that is there
        # takes effect, one that the pull request adds beside its own value does not (#5382).
        origin = temp_root / "exception-origin-repo"
        origin.mkdir()
        run_git(["init", "-q"], cwd=origin, check=True, capture_output=True)
        by_base = ("by-base.txt", _material("excepted-by-the-base", 48))
        by_head = ("by-head.txt", _material("excepted-by-the-head", 48))
        commits: dict[str, str] = {}
        for name, path, content in (
            ("base", CONFIG_NAME, _config_with_exceptions(by_base)),
            ("value-the-base-allows", by_base[0], f'api_key = "{by_base[1]}"\n'),
            ("own-exception", CONFIG_NAME, _config_with_exceptions(by_base, by_head)),
            ("value-it-allows-itself", by_head[0], f'api_key = "{by_head[1]}"\n'),
        ):
            (origin / path).write_text(content, encoding="utf-8")
            run_git(["add", path], cwd=origin, check=True, capture_output=True)
            run_git(["commit", "-qm", name], cwd=origin, check=True)
            commits[name] = run_git(
                ["rev-parse", "HEAD"], cwd=origin, check=True, capture_output=True, text=True
            ).stdout.strip()
        base_config = temp_root / "exception-origin-base.toml"
        base_config.write_bytes(run_git(
            ["show", f"{commits['base']}:{CONFIG_NAME}"], cwd=origin, check=True, capture_output=True
        ).stdout)
        for label, config, head, leaks in (
            ("exception-from-the-base", base_config, "value-the-base-allows", False),
            # Adding an exception is no finding of its own, or none could ever land.
            ("exception-added-without-a-value", base_config, "own-exception", False),
            ("exception-added-by-the-head", base_config, "value-it-allows-itself", True),
            # The same exception counts once its own file is read: only its origin decided above.
            ("exception-read-from-the-head", origin / CONFIG_NAME, "value-it-allows-itself", False),
        ):
            _require(
                label,
                _scan(
                    binary,
                    "git",
                    str(origin),
                    config=config,
                    extra=(*HISTORY_OPTIONS, f"--revision={commits['base']}..{commits[head]}"),
                ),
                leaks=leaks,
            )

        # A blob over the limit is skipped with only a warning, even with a secret in it.
        # Make the pinned scanner print that warning, so a reworded one fails here and
        # does not silently disable the checks that search for it.
        over_limit = temp_root / "over-limit-repo"
        over_limit.mkdir()
        run_git(["init", "-q"], cwd=over_limit, check=True, capture_output=True)
        (over_limit / "over-limit.txt").write_text(
            "filler\n" * 200_000 + f'api_key = "{_material("over-limit", 48)}"\n', encoding="utf-8"
        )
        run_git(["add", "over-limit.txt"], cwd=over_limit, check=True, capture_output=True)
        run_git(["commit", "-qm", "blob over 1 MiB"], cwd=over_limit, check=True)
        _require_limit_warning(
            "over-limit-blob-warning",
            _scan(
                binary,
                "git",
                str(over_limit),
                extra=(HISTORY_MERGES, "--git-max-blob-mib=1", "--revision=HEAD"),
            ),
        )

        # A value typed only while resolving a merge conflict, and removed in the
        # next commit, lives only in the merge patch. Use the same merge and
        # revision options as hosted CI, for a pull request and for all of HEAD.
        merged = temp_root / "merge-only-repo"
        merged.mkdir()
        run_git(["init", "-q", "-b", "trunk"], cwd=merged, check=True, capture_output=True)
        conflicted = merged / "conflicted.txt"
        conflicted.write_text("base\n", encoding="utf-8")
        run_git(["add", "conflicted.txt"], cwd=merged, check=True, capture_output=True)
        run_git(["commit", "-qm", "base"], cwd=merged, check=True)
        run_git(["checkout", "-qb", "upstream"], cwd=merged, check=True, capture_output=True)
        conflicted.write_text("upstream\n", encoding="utf-8")
        run_git(["commit", "-qam", "upstream change"], cwd=merged, check=True)
        upstream = run_git(
            ["rev-parse", "HEAD"], cwd=merged, check=True, capture_output=True, text=True
        ).stdout.strip()
        run_git(["checkout", "-q", "trunk"], cwd=merged, check=True, capture_output=True)
        conflicted.write_text("topic\n", encoding="utf-8")
        run_git(["commit", "-qam", "topic change"], cwd=merged, check=True)
        conflict = run_git(["merge", "-q", "upstream"], cwd=merged, check=False, capture_output=True)
        if conflict.returncode == 0:
            raise RuntimeError("merge-only canary: the synthetic merge did not conflict")
        conflicted.write_text(
            f'resolved\napi_key = "{_material("merge-resolution", 48)}"\n', encoding="utf-8"
        )
        run_git(["add", "conflicted.txt"], cwd=merged, check=True, capture_output=True)
        run_git(["commit", "-qm", "merge upstream"], cwd=merged, check=True)
        conflicted.write_text("resolved\n", encoding="utf-8")
        run_git(["commit", "-qam", "remove synthetic canary"], cwd=merged, check=True)
        _require(
            "merge-only-secret-without-merge-patches",
            _scan(binary, "git", str(merged), extra=("--revision=HEAD",)),
            leaks=False,
        )
        for label, revisions in (
            ("merge-only-secret-pull-request-range", f"{upstream}..HEAD"),
            ("merge-only-secret-reachable-history", "HEAD"),
        ):
            _require(
                label,
                _scan(
                    binary,
                    "git",
                    str(merged),
                    extra=(*HISTORY_OPTIONS, f"--revision={revisions}"),
                ),
                leaks=True,
            )

        # Scan only what HEAD reaches, even when the checkout has other refs.
        # A linked developer worktree keeps objects in the shared Git directory.
        history_args: tuple[str, ...] = (*HISTORY_OPTIONS, "--revision=HEAD")
        if (ROOT / ".git").is_file():
            history_args += ("--allow-external-objects",)
        _require(
            "sanitized-history",
            _scan(binary, "git", ".", extra=history_args),
            leaks=False,
        )
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--betterleaks",
        default=os.environ.get("BETTERLEAKS_BIN", "betterleaks"),
        help="Betterleaks executable (default: BETTERLEAKS_BIN or PATH)",
    )
    args = parser.parse_args(argv)
    try:
        return run(args.betterleaks)
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        print(f"betterleaks canary: FAIL: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
