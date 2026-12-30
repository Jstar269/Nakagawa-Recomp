#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Verify public GitHub Issue and PR references in tracked documentation.

The audit checks:

* full ``github.com/Jstar269/Nakagawa-Recomp/{issues,pull}/N`` URLs, in any letter
  case, are checked in every tracked Markdown document;
* shorthand ``#N`` references are checked in explicitly current-facing documents
  (including ``.github/copilot-instructions.md``);
* in docs/STATUS.md ``## Live work areas``, a clause that says work remains must not
  cite a closed issue or a closed or merged PR, so a merged fix cannot silently leave
  the summary presenting the closed tracker item it resolved as remaining work. A
  docs/STATUS.md without that section is itself a finding, not a silent pass;
* in current-facing documents, a clause that says work is "in the works", and a
  table column headed "Tracking", must not cite a closed issue or a closed or
  merged PR: the work it points at is finished, so the pointer misleads readers.

Historical evidence documents may intentionally preserve pre-export tracker numbers. A 404 in
one of those documents is reported as historical evidence rather than silently reclassified as a
current public issue. If the sanitized public tracker has reused the number, the historical live
URL fails closed instead of linking readers to an unrelated object. A live URL in such a
document is accepted only when Git shows its line was committed after the public item was
created: the author could then have meant that item, so it is not taken for a reused pre-export
number. A line Git cannot date (uncommitted, in a root or shallow-clone boundary commit, or no
Git) stays a collision. The commit date is the only evidence, so text older than its commit
passes: a later commit that rewraps or re-commits an older line, or moves it in from another
file, dates it anew. ``--strict`` additionally fails when the live GitHub query itself cannot
run.
"""

from __future__ import annotations

import argparse
import datetime
import json
import os
import pathlib
import re
import subprocess
import sys
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import hle_sources  # noqa: E402

CURRENT_FACING_DOCS = {
    "README.md",
    "AGENTS.md",
    "docs/STATUS.md",
    ".github/copilot-instructions.md",
    "CONTRIBUTING.md",
    "NOTICE.md",
    "assets/README.md",
    "assets/titles/README.md",
    "docs/README.md",
    "docs/SETUP.md",
    "docs/CI.md",
    "docs/PUBLICATION_READINESS.md",
    "docs/PUBLIC_SOURCE_PROFILE.md",
    "docs/DCO_POLICY.md",
    "docs/YOUR_OWN_GAMES.md",
    "font/README.md",
    "src/rt/gpu_sdl3vk/README.md",
    "tools/README.md",
}

# These documents are intentionally excluded by the public source profile. Keep them
# separate from actual current-facing docs while preserving their shorthand audit coverage.
PRIVATE_EXCLUDED_DOCS = {
    "docs/KEY_HISTORY_SCRUB.md",
    "docs/PGD_AMCTRL_REVIEW_PACKET.md",
    "docs/PGD_KEYS.md",
    "docs/PGF_LICENSE_REVIEW_PACKET.md",
}

SHORTHAND_AUDIT_DOCS = CURRENT_FACING_DOCS | PRIVATE_EXCLUDED_DOCS

HISTORICAL_EVIDENCE_DOCS = {
    "docs/STATUS_HISTORY.md",
    "docs/ROADMAP.md",
    "docs/HARDWARE_ORACLE.md",
    "docs/archive/IMPORT_AUDIT.md",
    "docs/NEXT_SESSION.md",
    "docs/PHASE5_HARDWARE_EVIDENCE.md",
    "docs/PSP_INTR_WAITS_MATRIX.md",
    "docs/AUDIO_OUTPUT_ACCEPTANCE_20260807.md",
    "docs/COVERAGE_LEDGER.md",
    "docs/archive/TOOLCHAIN_BASELINE_2026-08.md",
    "docs/archive/ISSUE196_DIRECT_XB.md",
    "docs/provenance/MODIFIED_FILE_NOTICES.md",
}

# GitHub resolves the owner and repository name in any letter case, so the canonical
# ``Jstar269/Nakagawa-Recomp`` and the lowercase spelling both name this tracker.
REPOSITORY_PAT = r"(?i:Jstar269/nakagawa-recomp)"
FULL_URL_PAT = re.compile(
    rf"https://github\.com/{REPOSITORY_PAT}/(issues|pull)/(\d+)\b"
)
# GitHub answers ``issues/N-suffix`` with a redirect to an unrelated filtered list and
# ``issues/N/suffix`` with a 404, so those tails are malformed, not references to N.
# ``pull/N/<path>`` (for example ``/files``) is valid GitHub and stays a PR reference.
MALFORMED_TRACKER_URL_PAT = re.compile(
    rf"https://github\.com/{REPOSITORY_PAT}/"
    r"(?:issues/(?P<issue>\d+)(?:[A-Za-z_-]|/\w)|pull/(?P<pull>\d+)[A-Za-z_-])[^\s)\]>]*"
)
# Any GitHub issue/PR link, Markdown-labelled or bare. Such a link is checked by the URL rules
# (including its own label), so its numbers are masked before shorthand matching. A bare
# ``#N`` elsewhere on the same line is still this repository's shorthand and is still checked.
TRACKER_LINK_PAT = re.compile(
    r"(?:\[[^\]\n]*\]\()?https://github\.com/[^\s/]+/[^\s/]+/(?:issues|pull)/\d+[^\s)]*\)?"
)
# Shorthand references must look like tracker prose, not Markdown headings such as "# 1".
SHORTHAND_PAT = re.compile(r"(?<![A-Fa-f0-9_#])#(\d+)\b")
STATUS_DOC = "docs/STATUS.md"
# docs/STATUS.md "Live work areas" bullets name the work that remains and link the live
# issue that tracks it. A clause there saying work remains must not point at a closed
# issue/PR; that is how an "Open" summary row once went stale against the closed #38 after
# its fix merged.
LIVE_WORK_SECTION = "## Live work areas"
# The docs/STATUS.md sections this audit checks. A missing one is a named finding: the
# summary's layout changed, and the check would otherwise run on nothing and pass.
STATUS_AUDITED_SECTIONS = (LIVE_WORK_SECTION,)
REMAINING_WORK_PAT = re.compile(r"\bremains?\b.*\bwork\b", re.IGNORECASE)
IN_THE_WORKS_PAT = re.compile(r"\bin the works\b", re.IGNORECASE)
# A clause ends at a sentence stop or semicolon followed by whitespace; the
# periods inside link URLs are never followed by whitespace.
CLAUSE_SPLIT_PAT = re.compile(r"(?<=[.;])\s+")
LIST_ITEM_PAT = re.compile(r"^\s*(?:[-*+]|\d+[.)])\s")
TABLE_SEPARATOR_PAT = re.compile(r"^\|?\s*:?-{3,}")


def get_tracked_markdown_files(repo_root: pathlib.Path = ROOT) -> list[pathlib.Path]:
    """Return tracked Markdown files, using Git as the authority when available."""
    try:
        res = subprocess.run(
            ["git", "ls-files", "*.md"],
            cwd=repo_root,
            capture_output=True,
            text=True,
            check=True,
        )
        files = [repo_root / line for line in res.stdout.splitlines() if line.strip()]
        if files:
            return sorted(files)
    except (OSError, subprocess.SubprocessError):
        pass

    return sorted(
        path
        for path in repo_root.rglob("*.md")
        if ".git" not in path.relative_to(repo_root).parts
    )


def fetch_public_issues_map() -> dict[int, dict] | None:
    """Fetch all public Issues/PRs, including merged-state metadata, with pagination."""
    issues_map: dict[int, dict] = {}
    page = 1
    headers = {
        "Accept": "application/vnd.github+json",
        "User-Agent": "nakagawa-recomp-doc-link-audit",
        "X-GitHub-Api-Version": "2022-11-28",
    }
    token = os.environ.get("GITHUB_TOKEN")
    if token:
        headers["Authorization"] = f"Bearer {token}"

    # Past 1,000 items GitHub rejects page-number pagination for unauthenticated requests
    # (HTTP 422), so follow the cursor URL each response names in its Link header.
    url = (
        "https://api.github.com/repos/Jstar269/nakagawa-recomp/issues"
        f"?state=all&per_page=100&page={page}"
    )
    while url:
        req = urllib.request.Request(url, headers=headers)
        try:
            with urllib.request.urlopen(req, timeout=10) as resp:
                data = json.loads(resp.read().decode("utf-8"))
                next_url = _next_link(getattr(resp, "headers", None))
        except Exception as err:
            print(f"Network query to GitHub API failed: {err}", file=sys.stderr)
            return None

        if not isinstance(data, list):
            print("GitHub API returned an unexpected non-list response", file=sys.stderr)
            return None
        if not data:
            break

        for item in data:
            num = item["number"]
            pull_meta = item.get("pull_request")
            is_pr = pull_meta is not None
            issues_map[num] = {
                "number": num,
                "is_pr": is_pr,
                "type": "PR" if is_pr else "Issue",
                "state": item["state"],
                "merged_at": pull_meta.get("merged_at") if is_pr else None,
                "created_at": item.get("created_at"),
                "title": item["title"],
                "url": item["html_url"],
            }

        if next_url:
            url = next_url
        elif len(data) < 100:
            break
        else:
            page += 1
            url = (
                "https://api.github.com/repos/Jstar269/nakagawa-recomp/issues"
                f"?state=all&per_page=100&page={page}"
            )

    return issues_map


def _parse_timestamp(value: object) -> datetime.datetime | None:
    """Parse a GitHub ISO 8601 timestamp such as ``2026-11-30T16:47:31Z``, or return None."""
    if not isinstance(value, str):
        return None
    try:
        return datetime.datetime.fromisoformat(value.replace("Z", "+00:00"))
    except ValueError:
        return None


def line_committed_at(repo_root: pathlib.Path, rel: str, line: int) -> datetime.datetime | None:
    """Return when Git first committed the current text of a line, or None if it cannot say.

    None covers an uncommitted line, a line in a boundary commit (the root commit, or the
    oldest commit of a shallow clone, which would otherwise date every line as recent), and
    any Git failure. Callers treat None as "not known to postdate anything".
    """
    # blame.showRoot=true would stop marking the root commit as a boundary and date every
    # pre-export line; the output is decoded as UTF-8 because a line or a commit summary may hold
    # characters the Windows locale codec cannot decode.
    try:
        res = subprocess.run(
            [
                "git", "-c", "blame.showRoot=false",
                "blame", "--porcelain", "-L", f"{line},{line}", "--", rel,
            ],
            cwd=repo_root,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            check=True,
        )
    except (OSError, subprocess.SubprocessError):
        return None
    lines = res.stdout.splitlines()
    if not lines or set(lines[0].split(" ", 1)[0]) <= {"0"}:
        return None
    if "boundary" in lines:
        return None
    for entry in lines:
        if entry.startswith("committer-time "):
            try:
                return datetime.datetime.fromtimestamp(
                    int(entry.split(" ", 1)[1]), datetime.timezone.utc
                )
            except ValueError:
                return None
    return None


def is_shallow_repository(repo_root: pathlib.Path) -> bool:
    """True when the checkout at ``repo_root`` is a shallow clone, so its history is incomplete."""
    try:
        res = subprocess.run(
            ["git", "rev-parse", "--is-shallow-repository"],
            cwd=repo_root,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            check=True,
        )
    except (OSError, subprocess.SubprocessError):
        return False
    return res.stdout.strip() == "true"


def _written_after_item_existed(
    repo_root: pathlib.Path, rel: str, line: int, obj: dict
) -> bool:
    """True when Git shows the line was committed after the public item was created."""
    created = _parse_timestamp(obj.get("created_at"))
    if created is None:
        return False
    committed = line_committed_at(repo_root, rel, line)
    return committed is not None and committed > created


def _next_link(headers) -> str | None:
    """Return the rel="next" URL from a GitHub Link header, if there is one."""
    link = headers.get("Link") if headers is not None else None
    if not isinstance(link, str):
        return None
    for part in link.split(","):
        section = part.split(";")
        if len(section) >= 2 and section[1].strip() == 'rel="next"':
            target = section[0].strip()
            if target.startswith("<") and target.endswith(">"):
                return target[1:-1]
    return None


def public_status_label(obj: dict) -> str:
    """Return the canonical tracker label for a live public object."""
    if not obj["is_pr"]:
        return "OPEN ISSUE" if obj["state"] == "open" else "CLOSED ISSUE"
    if obj["state"] == "open":
        return "OPEN PR"
    return "MERGED PR" if obj.get("merged_at") else "CLOSED PR"


def _mask_tracker_links(text: str) -> str:
    """Blank out GitHub issue/PR links (keeping offsets) so only bare shorthand is matched."""
    return TRACKER_LINK_PAT.sub(lambda match: " " * len(match.group(0)), text)


def _canonical_url_matches(line: str) -> list[re.Match[str]]:
    """Return full-URL matches on ``line``, excluding malformed tails."""
    malformed = {match.start() for match in MALFORMED_TRACKER_URL_PAT.finditer(line)}
    return [match for match in FULL_URL_PAT.finditer(line) if match.start() not in malformed]


def _tracker_numbers(text: str) -> list[int]:
    """Return this repository's issue/PR numbers cited in ``text``, in order."""
    numbers = [int(match.group(2)) for match in _canonical_url_matches(text)]
    numbers += [int(match.group(1)) for match in SHORTHAND_PAT.finditer(_mask_tracker_links(text))]
    return numbers


def _table_cells(line: str) -> list[str]:
    return [cell.strip() for cell in line.strip().strip("|").split("|")]


def stale_in_the_works_findings(
    rel: str, text: str, issues_map: dict[int, dict]
) -> list[tuple[str, int, str, str, bool]]:
    """Report finished work that a current document still presents as pending.

    Prose is read as blocks (a paragraph or a list item) split into clauses; a
    clause saying "in the works" may cite only open issues/PRs. Table cells are
    clauses of their own, and a column headed "Tracking" may cite only open items.
    """
    findings: list[tuple[str, int, str, str, bool]] = []

    def check(numbers: list[int], line_no: int, where: str) -> None:
        for num in dict.fromkeys(numbers):
            obj = issues_map.get(num)
            if obj is None or obj.get("state") == "open":
                continue
            findings.append(
                (
                    rel,
                    line_no,
                    f"#{num}",
                    (
                        f"STALE IN-THE-WORKS POINTER: {where} cites #{num}, a public "
                        f"{public_status_label(obj)}; cite the open item that tracks the "
                        "remaining work, or describe the finished work plainly"
                    ),
                    False,
                )
            )

    def check_clauses(text_block: str, line_no: int) -> None:
        for clause in CLAUSE_SPLIT_PAT.split(text_block):
            if IN_THE_WORKS_PAT.search(clause):
                check(_tracker_numbers(clause), line_no, "an 'in the works' clause")

    block: list[str] = []
    block_start = 0
    tracking_column: int | None = None
    in_table = False
    in_fenced_code = False

    def flush() -> None:
        if block:
            check_clauses(" ".join(part.strip() for part in block), block_start)
            block.clear()

    for idx, line in enumerate(text.splitlines(), 1):
        stripped = line.strip()
        if stripped.startswith("```") or stripped.startswith("~~~"):
            flush()
            in_fenced_code = not in_fenced_code
            continue
        if in_fenced_code:
            continue
        if stripped.startswith("|"):
            flush()
            cells = _table_cells(stripped)
            if not in_table:
                tracking_column = next(
                    (i for i, cell in enumerate(cells) if cell.lower() == "tracking"), None
                )
            elif not TABLE_SEPARATOR_PAT.match(stripped):
                for cell in cells:
                    check_clauses(cell, idx)
                if tracking_column is not None and tracking_column < len(cells):
                    check(_tracker_numbers(cells[tracking_column]), idx, "the Tracking column")
            in_table = True
            continue
        in_table = False
        tracking_column = None
        if not stripped or stripped.startswith("#"):
            flush()
            continue
        if LIST_ITEM_PAT.match(line):
            flush()
        if not block:
            block_start = idx
        block.append(line)
    flush()
    return findings


def status_findings(text: str, issues_map: dict[int, dict]) -> list[tuple[str, int, str, str, bool]]:
    """Check docs/STATUS.md: every audited section exists, and live work cites open items.

    A ``## Live work areas`` block (a paragraph or a list item) is split into clauses; a
    clause saying work remains may cite only open issues/PRs.
    """
    findings: list[tuple[str, int, str, str, bool]] = []
    lines = text.splitlines()
    headings = {line.strip() for line in lines if line.startswith("## ")}
    for section in STATUS_AUDITED_SECTIONS:
        if section not in headings:
            findings.append(
                (
                    STATUS_DOC,
                    1,
                    section,
                    (
                        f"MISSING AUDITED SECTION: {STATUS_DOC} has no '{section}' heading, so "
                        "the check for it would run on nothing; restore the heading or retarget "
                        "tools/audit_public_issue_links.py"
                    ),
                    False,
                )
            )

    def check_block(block_text: str, line_no: int) -> None:
        for clause in CLAUSE_SPLIT_PAT.split(block_text):
            if not REMAINING_WORK_PAT.search(clause):
                continue
            for num in dict.fromkeys(_tracker_numbers(clause)):
                obj = issues_map.get(num)
                if obj is None or obj.get("state") == "open":
                    continue
                findings.append(
                    (
                        STATUS_DOC,
                        line_no,
                        f"#{num}",
                        (
                            f"STALE LIVE WORK POINTER: a '{LIVE_WORK_SECTION[3:]}' clause says work "
                            f"remains but cites #{num}, a public {public_status_label(obj)}; cite "
                            "the open item that tracks the remaining work, or describe the finished "
                            "work plainly"
                        ),
                        False,
                    )
                )

    in_section = False
    block: list[str] = []
    block_start = 0

    def flush() -> None:
        if block:
            check_block(" ".join(block), block_start)
            block.clear()

    for idx, line in enumerate(lines, 1):
        stripped = line.strip()
        if line.startswith("## "):
            flush()
            in_section = stripped == LIVE_WORK_SECTION
            continue
        if not in_section:
            continue
        if not stripped or stripped.startswith("#"):
            flush()
            continue
        if LIST_ITEM_PAT.match(line):
            flush()
        if not block:
            block_start = idx
        block.append(stripped)
    flush()
    return findings


def audit_markdown_files(
    repo_root: pathlib.Path, issues_map: dict[int, dict]
) -> list[tuple[str, int, str, str, bool]]:
    """Audit tracked Markdown for dead, mismatched, or stale public tracker references."""
    findings: list[tuple[str, int, str, str, bool]] = []

    for doc_path in get_tracked_markdown_files(repo_root):
        try:
            rel = doc_path.relative_to(repo_root).as_posix()
        except ValueError:
            rel = doc_path.name

        is_current_doc = rel in SHORTHAND_AUDIT_DOCS
        is_historical_doc = rel in HISTORICAL_EVIDENCE_DOCS
        in_fenced_code = False

        text = doc_path.read_text(encoding="utf-8")
        for idx, line in enumerate(text.splitlines(), 1):
            stripped = line.lstrip()
            if stripped.startswith("```") or stripped.startswith("~~~"):
                in_fenced_code = not in_fenced_code

            url_matches = _canonical_url_matches(line)
            for match in MALFORMED_TRACKER_URL_PAT.finditer(line):
                number = match.group("issue") or match.group("pull")
                findings.append(
                    (
                        rel,
                        idx,
                        match.group(0),
                        (
                            f"MALFORMED PUBLIC TRACKER URL: GitHub does not resolve this to #{number}; "
                            f"cite the canonical issue or PR URL for #{number}"
                        ),
                        False,
                    )
                )

            for match in url_matches:
                url_type, num_str = match.group(1), match.group(2)
                num = int(num_str)
                raw = match.group(0)

                if num not in issues_map:
                    if is_historical_doc:
                        findings.append(
                            (
                                rel,
                                idx,
                                raw,
                                f"HISTORICAL EVIDENCE REFERENCE #{num} (404 on public)",
                                True,
                            )
                        )
                    else:
                        findings.append(
                            (
                                rel,
                                idx,
                                raw,
                                f"DEAD / UNRESOLVED PUBLIC REFERENCE #{num}",
                                False,
                            )
                        )
                    continue

                obj = issues_map[num]
                if is_historical_doc and not _written_after_item_existed(
                    repo_root, rel, idx, obj
                ):
                    shallow_hint = (
                        "; no commit date because this is a shallow clone, so fetch the "
                        "full history"
                        if is_shallow_repository(repo_root)
                        else ""
                    )
                    findings.append(
                        (
                            rel,
                            idx,
                            raw,
                            (
                                f"HISTORICAL NUMBER COLLISION: #{num} now resolves to "
                                f"public {obj['type']} ({obj['title']}); preserve the old "
                                "number as plain historical text instead of a live URL "
                                "(a line committed after the item was created is accepted)"
                                f"{shallow_hint}"
                            ),
                            False,
                        )
                    )
                    continue

                expected_is_pr = url_type == "pull"
                if obj["is_pr"] != expected_is_pr:
                    actual_type = "PR" if obj["is_pr"] else "Issue"
                    findings.append(
                        (
                            rel,
                            idx,
                            raw,
                            f"TYPE MISMATCH: URL says '{url_type}' but #{num} is a public {actual_type}",
                            False,
                        )
                    )
                else:
                    findings.append(
                        (
                            rel,
                            idx,
                            raw,
                            f"LIVE PUBLIC {obj['type']} (#{num}: {obj['title']} [{obj['state']}])",
                            True,
                        )
                    )

            # Shorthand checks apply to current prose, not fenced examples or Markdown headings.
            if is_current_doc and not in_fenced_code and not stripped.startswith("#"):
                for match in SHORTHAND_PAT.finditer(_mask_tracker_links(line)):
                    num = int(match.group(1))
                    raw = f"#{num}"
                    if num not in issues_map:
                        findings.append(
                            (
                                rel,
                                idx,
                                raw,
                                f"DEAD / UNRESOLVED SHORTHAND PUBLIC REFERENCE #{num} in current doc {rel}",
                                False,
                            )
                        )
                    else:
                        obj = issues_map[num]
                        findings.append(
                            (
                                rel,
                                idx,
                                raw,
                                f"LIVE SHORTHAND #{num} -> {obj['type']} ({obj['title']})",
                                True,
                            )
                        )

        if rel in CURRENT_FACING_DOCS:
            findings.extend(stale_in_the_works_findings(rel, text, issues_map))
        if rel == STATUS_DOC:
            findings.extend(status_findings(text, issues_map))

    return findings


def stop_issue_findings(root: pathlib.Path, issues_map: dict[int, dict]) -> list[tuple[str, int, str, str, bool]]:
    """Stop and build links must still be open, even if the code predates closure."""
    findings = []
    relay = r"nk_shared_relayed_stop\(.*, (\d+)u\)|issue=(\d+)"
    patterns = {
        **dict.fromkeys(hle_sources.RUNTIME_HLE_SOURCES, relay),
        "src/player/player_state.c": r', (?:true|false), (\d+)u}|issues\[\] = \{ ([\d, ]+)',
        "src/rt/recomp.c": r"dispatch_record_semantic_stop_issue\(.*, (\d+)u\)",
        "src/rt/sched.c": relay,
        "tools/nk_cli.py": (r"allowed = \{([\d, ]+)}|(?:issues|fail_stage\(|return )[^;\n]*?\[([\d, ]{3,})]"
                            r"|raise ExperimentalProfileBuildError\(\s*[^,]+,\s*(\d+),"),
        "tools/codegen.py": r'(?:"null code pointer at base|"code pointer |"not modelled,|no null-page guard).*?#(\d+)',
        "tools/nk_core/iso_inspect.py": r'"issues": \[([\d, ]+)]',
        "tools/title_codegen_plan.py": r'"tracking_issue": (\d+)|"fonts: .*?#(\d+)',
        "tools/title_qualification.py": r"LAUNCH_FAILURE_ISSUES = \[([\d, ]+)]",
        "tools/compat_table.py": r"CAUSE_ISSUES.*?= \{([^}]*)}|DEFAULT_CAUSE_ISSUE = (\d+)",
        "assets/failure_codes.json": r'"issue": (\d+)',
        "assets/bringup_report.schema.json": r'"enum": \[([\d, ]+)]',
    }
    for rel, pattern in patterns.items():
        path = root / rel
        if not path.is_file():
            continue
        source = path.read_text(encoding="utf-8")
        matches = list(re.finditer(pattern, source))
        # Only the import classifiers return issue numbers. Ignore other numeric returns.
        for body in re.finditer(r"^(?:unsigned hle_import_stop_issue|def _import_stop_issue)\(.*\n(?:[ \t].*\n)+",
                                source, re.M):
            matches.extend(re.compile(r"return (\d+)u?;? *$", re.M).finditer(source, *body.span()))
        for match in matches:
            line = source.count("\n", 0, match.start()) + 1
            for raw in re.findall(r"\d+", match.group(match.lastindex or 0)):
                if int(raw):
                    item = issues_map.get(int(raw), {})
                    ok = item.get("state") == "open" and not item.get("is_pr")
                    findings.append((rel, line, "#" + raw, "stop link requires an open issue", ok))
    return findings


def main() -> int:
    parser = argparse.ArgumentParser(description="Public GitHub Issue & PR link verification")
    parser.add_argument("--repo-root", type=pathlib.Path, default=ROOT, help="Repository root path")
    parser.add_argument(
        "--strict",
        action="store_true",
        help="Fail if the live GitHub query cannot run; dead current references always fail",
    )
    args = parser.parse_args()

    issues_map = fetch_public_issues_map()
    if issues_map is None:
        if args.strict:
            print("Public Link Audit: FAIL (network query failed in --strict mode)", file=sys.stderr)
            return 1
        print("Public Link Audit: SKIPPED (GitHub API unavailable)", file=sys.stderr)
        return 0

    findings = audit_markdown_files(args.repo_root, issues_map)
    findings.extend(stop_issue_findings(args.repo_root, issues_map))
    failed = [finding for finding in findings if not finding[4]]
    historical = [finding for finding in findings if finding[3].startswith("HISTORICAL EVIDENCE")]

    print("\n--- PUBLIC ISSUE & PR LINK AUDIT ---")
    print(f"Tracked Markdown files checked: {len(get_tracked_markdown_files(args.repo_root))}")
    print(f"Total issue/PR references evaluated: {len(findings)}")
    print(f"Historical 404 references preserved: {len(historical)}")

    if failed:
        print(f"\nDEAD / MISMATCHED / STALE REFERENCES DETECTED ({len(failed)}):", file=sys.stderr)
        for rel, idx, raw, desc, _ in failed:
            print(f"  [FAIL] {rel}:{idx} -> {raw} ({desc})", file=sys.stderr)
        print("\nPublic Link Audit: FAIL", file=sys.stderr)
        return 1

    print(
        "Public Link Audit: PASS "
        "(current-facing references are live/type-correct; historical evidence remains explicitly scoped)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
