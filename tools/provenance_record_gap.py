#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Inventory the tracked paths that have no exact trusted provenance record.

Adding or editing an implementation-bearing path needs an exact,
implementation-grade record in the detailed development ledger.  That ledger
lives in a private repository: a contributor cannot create a record, and a
maintainer has to admit paths one batch at a time.  The result is that editing
an ordinary, already-merged file -- a CI workflow, a pinned dependency lock --
fails the merge-path gate with ``TRUSTED_PATH_MISSING``, which reads as "your
change is wrong" when in fact the only remedy is a maintainer admission.

This tool answers the batch question: which tracked paths would fail that way
today?  It classifies with the gate's own code, never a second copy of it:

* ``provenance_ledger.admission_requires_implementation`` decides whether a
  path needs implementation-grade authority at all;
* ``provenance_attest_verify._backing`` reports how strongly the authority
  speaks about a path -- ``exact``, ``deterministic``, ``blanket`` or ``none``;
* the publication policy decides which tracked paths are on the public surface.

The default source of truth is the committed *public* ledger, which discloses a
``record_id`` only for a path an exact trusted record already covers.  That is
the same answer the gate derives, read from a file that is in the repository, so
the inventory can be produced by anyone -- including the maintainer -- without
the private input ever entering a contributor's hands.  Pass
``--trusted-ledger`` to ask the private authority directly instead: the
record-coverage answer and the path classifications then come from the
authority, not from the candidate-editable public projection.

Three modes, with different exit behaviour:

* default: print the inventory and exit 0;
* ``--check-records``: print the inventory and exit non-zero while any tracked
  public path has no exact trusted record (the admission inventory, not a merge
  gate);
* ``--check``: the disposition ratchet.  It does not compare record coverage at
  all; it fails closed when an upstream-derived production path has no
  independence-campaign owner and disposition and is not in the reviewed
  baseline (or the baseline holds a stale entry).

With ``--check``, ``--admission-pending-base REF`` (the local commit and push hooks)
reports a path that has no record at all, that ``merge-base(HEAD, REF)`` does not
carry, and whose name is not high-risk, as awaiting the maintainer's admission
instead of failing: a branch may be pushed before it (rules relief, owner decision
2026-12-01, as in ``policy_sync.py``). A path that the ledger calls upstream-derived
keeps failing, new or not, and so does a new path that Git finds to be a renamed or
copied one of those: the failure names both. A hosted run (``GITHUB_ACTIONS=true``) ignores the option.

``--check`` and ``--check-records`` are mutually exclusive: passing both exits 2
without running either gate, so run them as two invocations.

This tool never edits a ledger, a policy, or any other control.  It prints an
inventory; a human decides what to admit.  For an upstream-derived production
gap, the inventory also reports whether the maintained independence campaign
names an owner and an explicit disposition.  That roadmap annotation is
planning evidence only; it never authorizes a provenance admission.
"""

from __future__ import annotations

import argparse
import fnmatch
import json
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))

try:
    from . import provenance_attest_verify as verifier  # noqa: E402
    from . import policy_sync, provenance_ledger  # noqa: E402
    from .publication_policy import load_policy  # noqa: E402
except ImportError:  # pragma: no cover - direct script execution
    import policy_sync  # type: ignore[no-redef]  # noqa: E402
    import provenance_attest_verify as verifier  # type: ignore[no-redef]  # noqa: E402
    import provenance_ledger  # type: ignore[no-redef]  # noqa: E402
    from publication_policy import load_policy  # type: ignore[no-redef]  # noqa: E402

LEDGER_PATH = "assets/public_provenance_ledger.json"
POLICY_PATH = "assets/public_source_profile.json"
INDEPENDENCE_PLAN_PATH = "docs/INDEPENDENCE_CAMPAIGN.md"
ADMISSION_DOC_PATH = "docs/PUBLICATION_READINESS.md"

_CAMPAIGN_INVENTORY_ROW = re.compile(r"^\|\s*(G\d+)\s*\|\s*(.*?)\s*\|")
_CAMPAIGN_TARGET = re.compile(r"^\s*-\s+\*\*(G\d+)\b")
#: The bold heading of a target item, ``- **G10 software GE → (a), late.**``; the text
#: after the arrow is the group's own verdict.
_CAMPAIGN_HEADING = re.compile(r"^\s*-\s+\*\*G\d+\b[^*]*?→\s*(.*?)\*\*")
#: The start of any Markdown list item, bulleted or numbered, at any indentation.  It
#: ends the item before it: an indented item is a new item, not a continuation line.
_LIST_ITEM = re.compile(r"^\s*(?:[-*+]|\d+[.)])(?:\s|$)")
_VERDICT = re.compile(r"^\(([abc])\)")
_CODE_SPAN = re.compile(r"`([^`]+)`")
_PRODUCTION_PREFIXES = ("src/", "tools/")
#: Third-party notices and format documents under the production prefixes are not
#: code an independence campaign would rewrite, so the disposition ratchet and the
#: independence annotation skip them; a vendored dependency's licence or notice
#: file must never have to be pruned from the baseline when it is relocated.
_NON_CODE_SUFFIXES = (".md", ".txt")
#: The class names a gap row may carry: the gate's own deterministic classes, in a fixed
#: order. A row takes its class from this tuple (``_known_class``), never from a ledger.
_GAP_CLASSES: tuple[str, ...] = tuple(sorted(provenance_ledger.ALLOWED_CLASSES))
#: The keys an ``independence`` annotation may carry (``independence_metadata`` and the
#: missing-disposition default), in the order they are printed.
_INDEPENDENCE_KEYS = ("status", "owner", "disposition", "reason", "source")


def _known_class(value: object) -> str | None:
    """``value`` as the matching name in ``_GAP_CLASSES``, or ``None`` when it names no class.

    The result is the constant from ``_GAP_CLASSES``, not ``value`` itself, so whatever else a
    ledger's classification field holds never reaches the inventory's output.
    """
    for name in _GAP_CLASSES:
        if value == name:
            return name
    return None


def _gap_row(path: str, deterministic_class: str, independence: dict[str, object] | None) -> dict[str, object]:
    """One inventory row, projected to exactly the fields the output prints, each a plain string."""
    row: dict[str, object] = {
        "path": str(path),
        "reason": "no exact trusted record",
        "deterministic_class": deterministic_class,
    }
    if independence is not None:
        row["independence"] = {
            key: str(independence[key]) for key in _INDEPENDENCE_KEYS if key in independence
        }
    return row


def _is_production_code(path: str) -> bool:
    return path.startswith(_PRODUCTION_PREFIXES) and not path.endswith(_NON_CODE_SUFFIXES)


def _campaign_groups(plan_text: str) -> dict[str, tuple[str, ...]]:
    """Return the source paths named by each independence campaign group.

    The campaign is deliberately prose, but its inventory table already uses
    stable group IDs and code spans for the paths it owns.  Keeping this small
    parser here makes a newly reported path fail closed when it is absent from
    that maintained inventory instead of silently treating the record gap as
    an owned independence item.
    """
    groups: dict[str, tuple[str, ...]] = {}
    for line in plan_text.splitlines():
        match = _CAMPAIGN_INVENTORY_ROW.match(line)
        if match is None:
            continue
        paths = tuple(
            span for span in _CODE_SPAN.findall(match.group(2))
            if span.startswith(_PRODUCTION_PREFIXES)
        )
        if paths:
            groups[match.group(1)] = paths
    return groups


def _campaign_targets(plan_text: str) -> dict[str, str]:
    """Return the explicit disposition for each campaign group.

    A group's verdict is the one its own heading names after the arrow.  Its item
    runs to the first line that is not an indented continuation, and a line that
    starts a list item, at any indentation, is never a continuation: the prose
    after the list, the next item and a ``(c)`` mentioned in passing never decide
    it.  An item that names an interim ``bounded-(c)`` disposition is a bounded
    exclusion whatever its eventual verdict.  A ``split`` heading has no single
    verdict: it counts as a rewrite when any part of its item is an ``(a)``, else
    as an LLE replacement when one is a ``(b)``.
    """
    lines = plan_text.splitlines()
    targets: dict[str, str] = {}
    for start, line in enumerate(lines):
        match = _CAMPAIGN_TARGET.match(line)
        if match is None:
            continue
        stop = start + 1
        while (
            stop < len(lines) and lines[stop][:1] in (" ", "\t") and lines[stop].strip()
            and _LIST_ITEM.match(lines[stop]) is None
        ):
            stop += 1
        block = " ".join(lines[start:stop])
        heading = _CAMPAIGN_HEADING.match(line)
        verdict_text = heading.group(1) if heading else ""
        verdict = _VERDICT.match(verdict_text)
        token = verdict.group(1) if verdict else None
        if token is None and "evidence, not rewrite" not in verdict_text:
            token = "a" if "(a)" in block else "b" if "(b)" in block else None
        if "bounded-(c)" in block or token == "c":
            targets[match.group(1)] = "bounded-exclusion"
        elif token == "a":
            targets[match.group(1)] = "clean-room-rewrite"
        elif token == "b":
            targets[match.group(1)] = "LLE-replacement"
        elif "evidence, not rewrite" in block:
            targets[match.group(1)] = "evidence-hardening"
    return targets


def _campaign_index(campaign_path: Path) -> tuple[dict[str, tuple[str, ...]], dict[str, str]] | None:
    """Parse the campaign once: its groups' paths and their dispositions, or ``None`` if unreadable."""
    try:
        plan_text = campaign_path.read_text(encoding="utf-8")
    except OSError:
        return None
    return _campaign_groups(plan_text), _campaign_targets(plan_text)


def independence_metadata(
    path: str,
    *,
    campaign_path: Path = ROOT / INDEPENDENCE_PLAN_PATH,
    campaign: tuple[dict[str, tuple[str, ...]], dict[str, str]] | None = None,
) -> dict[str, object] | None:
    """Find the maintained owner/disposition for a production path.

    A group ID is the campaign owner for this inventory slice.  ``None`` is a
    deliberate fail-closed result: a new upstream-derived production path must
    first be named in the campaign inventory and given an explicit disposition
    (including a bounded exclusion) before it can be treated as planned work.
    ``campaign`` is the already-parsed :func:`_campaign_index` of ``campaign_path``.
    """
    if campaign is None:
        campaign = _campaign_index(campaign_path)
    if campaign is None:
        return None
    groups, targets = campaign
    for group, patterns in groups.items():
        if not any(fnmatch.fnmatchcase(path, pattern) for pattern in patterns):
            continue
        disposition = targets.get(group)
        if disposition is None:
            return None
        return {
            "status": "mapped",
            "owner": group,
            "disposition": disposition,
            "source": INDEPENDENCE_PLAN_PATH,
        }
    return None


def tracked_paths(repo: Path = ROOT) -> list[str]:
    result = subprocess.run(
        ["git", "ls-files", "-z"],
        cwd=repo, capture_output=True, check=True,
    )
    return sorted(
        item.decode("utf-8", errors="surrogateescape")
        for item in result.stdout.split(b"\0")
        if item
    )


def exact_paths_from_public_ledger(ledger_path: Path, *, document: dict | None = None) -> set[str]:
    """Paths the committed public ledger already attributes to a record.

    The public ledger names a ``record_id`` only where the trusted authority
    supplies an exact, implementation-grade record for that path; every other
    entry carries a deterministic statement about what the file *is*.  A path
    is therefore "covered" exactly when its public entry is content-gated.
    ``document`` is the already-parsed ledger, when the caller has it.
    """
    if document is None:
        document = json.loads(ledger_path.read_text(encoding="utf-8"))
    covered: set[str] = set()
    for entry in document.get("entries", []):
        if not isinstance(entry, dict) or not isinstance(entry.get("path"), str):
            continue
        classification, record_id = verifier._claim(entry)
        if classification in verifier.IMPLEMENTATION_CLASSES and record_id:
            covered.add(entry["path"])
    return covered


def public_classifications(ledger_path: Path, *, document: dict | None = None) -> dict[str, str]:
    """Return the public ledger's path classifications for gap diagnostics."""
    if document is None:
        document = json.loads(ledger_path.read_text(encoding="utf-8"))
    return {
        entry["path"]: entry["classification"]
        for entry in document.get("entries", [])
        if isinstance(entry, dict)
        and isinstance(entry.get("path"), str)
        and isinstance(entry.get("classification"), str)
    }


def classifications_from_trusted_ledger(trusted_ledger: Path) -> dict[str, str]:
    """Path classifications the private authority assigns through exact records."""
    exact, _patterns, _ids = verifier.load_trusted_records(trusted_ledger.read_bytes())
    return {
        path: provenance_ledger.class_for(path, record)[0]
        for path, record in exact.items()
    }


def exact_paths_from_trusted_ledger(trusted_ledger: Path) -> set[str]:
    """Ask the private authority directly (maintainer-side, optional)."""
    exact, _patterns, _ids = verifier.load_trusted_records(trusted_ledger.read_bytes())
    return {
        path for path, record in exact.items()
        if provenance_ledger.class_for(path, record)[0] in verifier.IMPLEMENTATION_CLASSES
    }


def record_gaps(
    *,
    repo: Path = ROOT,
    covered: set[str] | None = None,
    ledger_classes: dict[str, str] | None = None,
) -> list[dict[str, object]]:
    """Return the tracked public paths that no exact trusted record covers.

    ``covered`` is the set of paths the authority speaks about exactly.  When it
    is ``None`` the committed public ledger is used.  ``ledger_classes`` (from
    ``--trusted-ledger``) takes precedence over the public projection for the
    reported class, as in :func:`disposition_gaps`.  A ledger's class is used only
    when it names one of the gate's classes; otherwise the path's deterministic
    class is reported.  Each row is projected to its printed fields (``_gap_row``).
    """
    ledger_path = repo / LEDGER_PATH
    document = json.loads(ledger_path.read_text(encoding="utf-8"))
    if covered is None:
        covered = exact_paths_from_public_ledger(ledger_path, document=document)
    classifications = public_classifications(ledger_path, document=document)
    campaign_path = repo / INDEPENDENCE_PLAN_PATH
    campaign = _campaign_index(campaign_path)
    policy = load_policy(repo / POLICY_PATH)
    gaps: list[dict[str, object]] = []
    for path in tracked_paths(repo):
        if policy.resolve(path).disposition != "included":
            continue
        if not provenance_ledger.admission_requires_implementation(path):
            continue
        if path in covered:
            continue
        classification = _known_class((ledger_classes or {}).get(path))
        if classification is None:
            classification = _known_class(classifications.get(path))
        if classification is None:
            classification, _evidence = provenance_ledger.class_for(path, None)
        independence: dict[str, object] | None = None
        if _is_production_code(path) and classification in {
            "upstream_derived",
            "unresolved",
        }:
            metadata = independence_metadata(path, campaign_path=campaign_path, campaign=campaign)
            independence = metadata or {
                "status": "missing",
                "reason": "no explicit campaign owner or disposition",
                "source": INDEPENDENCE_PLAN_PATH,
            }
        gaps.append(_gap_row(path, classification, independence))
    return gaps


#: Known upstream-derived production paths with no explicit roadmap disposition
#: in docs/INDEPENDENCE_CAMPAIGN.md, grouped by owner issue.  This baseline is a
#: strict ratchet: a listed gap is permitted only while it remains unresolved and
#: must be removed once the campaign gives it a disposition.  Any unlisted gap
#: fails closed, and so does any stale entry.
_KNOWN_DISPOSITION_GAP_GROUPS: tuple[tuple[str, str, tuple[str, ...]], ...] = (
    (
        "#355",
        "decryption primitives and tables (AES, amctrl, Kirk, KLE, LZRC, NPUMDIMG, PRX, SHA-1, built-in keys) have no independence campaign group yet",
        (
            "src/core/nk_psp_aes.c",
            "src/core/nk_psp_aes.h",
            "src/core/nk_psp_amctrl.c",
            "src/core/nk_psp_amctrl.h",
            "src/core/nk_psp_builtin_keys.c",
            "src/core/nk_psp_builtin_keys.h",
            "src/core/nk_psp_kirk.c",
            "src/core/nk_psp_kirk.h",
            "src/core/nk_psp_kle.c",
            "src/core/nk_psp_kle.h",
            "src/core/nk_psp_lzrc.c",
            "src/core/nk_psp_lzrc.h",
            "src/core/nk_psp_npumdimg.c",
            "src/core/nk_psp_npumdimg.h",
            "src/core/nk_psp_prx.c",
            "src/core/nk_psp_prx.h",
            "src/core/nk_psp_sha1.c",
            "src/core/nk_psp_sha1.h",
        ),
    ),
    (
        "#355",
        "vendored LGPL ATRAC3+ decoder and its selftest have no independence campaign group yet",
        (
            "src/rt/atrac3p/atrac3p_api.c",
            "src/rt/atrac3p/atrac3p_api.h",
            "src/rt/atrac3p/libavcodec/atrac.c",
            "src/rt/atrac3p/libavcodec/atrac.h",
            "src/rt/atrac3p/libavcodec/atrac3plus.c",
            "src/rt/atrac3p/libavcodec/atrac3plus.h",
            "src/rt/atrac3p/libavcodec/atrac3plus_data.h",
            "src/rt/atrac3p/libavcodec/atrac3plusdec.c",
            "src/rt/atrac3p/libavcodec/atrac3plusdsp.c",
            "src/rt/atrac3p/libavcodec/avcodec.h",
            "src/rt/atrac3p/libavcodec/avfft.h",
            "src/rt/atrac3p/libavcodec/bitstream.c",
            "src/rt/atrac3p/libavcodec/config.h",
            "src/rt/atrac3p/libavcodec/fft-internal.h",
            "src/rt/atrac3p/libavcodec/fft.h",
            "src/rt/atrac3p/libavcodec/fft_float.c",
            "src/rt/atrac3p/libavcodec/fft_init_table.c",
            "src/rt/atrac3p/libavcodec/fft_table.h",
            "src/rt/atrac3p/libavcodec/fft_template.c",
            "src/rt/atrac3p/libavcodec/get_bits.h",
            "src/rt/atrac3p/libavcodec/internal.h",
            "src/rt/atrac3p/libavcodec/mathops.h",
            "src/rt/atrac3p/libavcodec/mdct_float.c",
            "src/rt/atrac3p/libavcodec/mdct_template.c",
            "src/rt/atrac3p/libavcodec/put_bits.h",
            "src/rt/atrac3p/libavcodec/sinewin.c",
            "src/rt/atrac3p/libavcodec/sinewin.h",
            "src/rt/atrac3p/libavcodec/sinewin_tablegen.h",
            "src/rt/atrac3p/libavcodec/version.h",
            "src/rt/atrac3p/libavcodec/vlc.h",
            "src/rt/atrac3p/libavutil/attributes.h",
            "src/rt/atrac3p/libavutil/avassert.h",
            "src/rt/atrac3p/libavutil/avconfig.h",
            "src/rt/atrac3p/libavutil/avutil.h",
            "src/rt/atrac3p/libavutil/bswap.h",
            "src/rt/atrac3p/libavutil/channel_layout.h",
            "src/rt/atrac3p/libavutil/common.h",
            "src/rt/atrac3p/libavutil/config.h",
            "src/rt/atrac3p/libavutil/dynarray.h",
            "src/rt/atrac3p/libavutil/error.h",
            "src/rt/atrac3p/libavutil/float_dsp.c",
            "src/rt/atrac3p/libavutil/float_dsp.h",
            "src/rt/atrac3p/libavutil/intmath.c",
            "src/rt/atrac3p/libavutil/intmath.h",
            "src/rt/atrac3p/libavutil/intreadwrite.h",
            "src/rt/atrac3p/libavutil/libm.h",
            "src/rt/atrac3p/libavutil/log.h",
            "src/rt/atrac3p/libavutil/log2_tab.c",
            "src/rt/atrac3p/libavutil/macros.h",
            "src/rt/atrac3p/libavutil/mathematics.h",
            "src/rt/atrac3p/libavutil/mem.c",
            "src/rt/atrac3p/libavutil/mem.h",
            "src/rt/atrac3p/libavutil/mem_internal.h",
            "src/rt/atrac3p/libavutil/qsort.h",
            "src/rt/atrac3p/libavutil/reverse.c",
            "src/rt/atrac3p/libavutil/reverse.h",
            "src/rt/atrac3p/libavutil/thread.h",
            "src/rt/atrac3p/libavutil/version.h",
        ),
    ),
    (
        "#354",
        "host shell glue awaiting the host-shell independence lane",
        (
            "src/rt/funcdiff.c",
            "src/rt/gui.c",
            "src/rt/osk_win.c",
        ),
    ),
    (
        "#359",
        "extracted HLE power handlers awaiting the HLE independence lane",
        (
            "src/rt/hle_power.c",
            "src/rt/hle_power.h",
        ),
    ),
    (
        "#355",
        "trace, microtest and codegen-gate tooling has no independence campaign group yet",
        (
            "tools/codegen_gate.py",
            "tools/funcdiff_cmp.py",
            "tools/gen_microtest.py",
            "tools/microtest_gate.py",
            "tools/nidseq.py",
            "tools/ppm2png.py",
            "tools/ppmdiff.py",
            "tools/test_codegen_gate_b_encoding.py",
            "tools/test_hle_manifest.py",
            "tools/test_savedata_spans.py",
            "tools/tracediff.py",
            "tools/vfpu_fuzz_gen.py",
        ),
    ),
)

KNOWN_DISPOSITION_GAPS: dict[str, dict[str, str]] = {
    path: {"issue": issue, "reason": reason}
    for issue, reason, paths in _KNOWN_DISPOSITION_GAP_GROUPS
    for path in paths
}


def disposition_gaps(
    *,
    repo: Path = ROOT,
    trusted_classifications: dict[str, str] | None = None,
) -> list[dict[str, object]]:
    """Return every upstream-derived production path with no campaign disposition.

    Unlike :func:`record_gaps` this does not depend on record coverage: an
    upstream-derived path needs a roadmap disposition whether or not a trusted
    record already covers it, so admitting a record never hides the gap.

    ``trusted_classifications`` (from ``--trusted-ledger``) takes precedence over
    the committed public projection, so a contributor cannot silence the ratchet
    by reclassifying a path in the tracked public ledger when the authority is
    consulted.
    """
    classifications = public_classifications(repo / LEDGER_PATH)
    campaign_path = repo / INDEPENDENCE_PLAN_PATH
    campaign = _campaign_index(campaign_path)
    policy = load_policy(repo / POLICY_PATH)
    gaps: list[dict[str, object]] = []
    for path in tracked_paths(repo):
        if not _is_production_code(path):
            continue
        if policy.resolve(path).disposition != "included":
            continue
        classification = (trusted_classifications or {}).get(path)
        if classification is None:
            classification = classifications.get(path)
        if classification is None:
            classification, _evidence = provenance_ledger.class_for(path, None)
        if classification not in {"upstream_derived", "unresolved"}:
            continue
        if independence_metadata(path, campaign_path=campaign_path, campaign=campaign) is not None:
            continue
        gaps.append({
            "path": path,
            "deterministic_class": classification,
            "independence": {
                "status": "missing",
                "reason": "no explicit campaign owner or disposition",
                "source": INDEPENDENCE_PLAN_PATH,
            },
        })
    return gaps


def validate_baseline(baseline: dict[str, dict[str, str]]) -> None:
    """Validate that every baseline entry carries an owner issue and reason."""
    for path, entry in baseline.items():
        if not isinstance(entry, dict):
            raise ValueError(f"baseline entry for {path!r} must be a dictionary")
        owner = entry.get("issue")
        reason = entry.get("reason")
        if not isinstance(owner, str) or not re.fullmatch(r"#[1-9][0-9]*", owner):
            raise ValueError(f"baseline entry for {path!r} missing owner issue (#N)")
        if not reason or not isinstance(reason, str) or not reason.strip():
            raise ValueError(f"baseline entry for {path!r} missing reason")


def check_disposition_gaps(
    gaps: list[dict[str, object]],
    *,
    baseline: dict[str, dict[str, str]] | None = None,
) -> tuple[list[str], list[str]]:
    """Check gaps against the disposition ratchet baseline.

    Returns (unlisted_gaps, stale_baseline_entries).
    - unlisted_gaps: upstream-derived production paths with status=missing that
      are not recorded in the baseline.
    - stale_baseline_entries: baseline paths that are no longer missing gaps.
    """
    if baseline is None:
        baseline = KNOWN_DISPOSITION_GAPS

    missing_gaps = {
        str(gap["path"])
        for gap in gaps
        if isinstance(independence := gap.get("independence"), dict)
        and independence.get("status") == "missing"
    }

    baseline_paths = set(baseline.keys())
    unlisted = sorted(missing_gaps - baseline_paths)
    stale = sorted(baseline_paths - missing_gaps)
    return unlisted, stale


def paths_without_record(gaps: list[dict[str, object]]) -> set[str]:
    """The gaps of a path that no ledger entry speaks for: ``unresolved``, never ``upstream_derived``.

    Such a path waits for the maintainer's admission. Only what is known to be derived from upstream belongs in
    the independence campaign.
    """
    return {str(gap["path"]) for gap in gaps if gap.get("deterministic_class") == "unresolved"}


def from_upstream_since(repo: Path, ref: str) -> dict[str, tuple[str, str]] | None:
    """New path -> (``renamed`` or ``copied``, the upstream-derived path it comes from), since the merge base.

    The index is compared with ``merge-base(HEAD, ref)``, so a rename counts whether it is staged, committed or
    spread over several commits. Whether the old path is derived from upstream is read from the merge base's own
    ledger: the branch's may have dropped the old path with the rename. ``None`` when the base, its ledger or the
    comparison cannot be read. Git calls two files alike from half of their lines on; ``--find-copies-harder``
    also finds the copy of a file that the branch leaves as it is.
    """
    def git(*args: str) -> bytes | None:
        run = subprocess.run(["git", *args], cwd=repo, capture_output=True, check=False)
        return run.stdout if run.returncode == 0 else None

    if not ref.strip() or ref.startswith("-"):
        return None
    base = (git("merge-base", "HEAD", ref) or b"").decode("ascii", errors="replace").strip()
    ledger = git("show", f"{base}:{LEDGER_PATH}") if base else None
    changes = git("diff", "--cached", "--no-ext-diff", "--no-relative", "--name-status", "-z", "--diff-filter=CR",
                  "--find-renames", "--find-copies-harder", "-l0", base) if ledger is not None else None
    if ledger is None or changes is None:
        return None
    try:
        classes = public_classifications(Path(LEDGER_PATH), document=json.loads(ledger))
    except (ValueError, AttributeError):
        return None
    fields = [item.decode("utf-8", errors="surrogateescape") for item in changes.split(b"\0")[:-1]]
    found: dict[str, tuple[str, str]] = {}
    for kind, old, new in zip(fields[0::3], fields[1::3], fields[2::3], strict=True):
        if classes.get(old) == "upstream_derived":
            found[new] = ("renamed" if kind.startswith("R") else "copied", old)
    return found


def admission_pending(unlisted: list[str], without_record: set[str], base: frozenset[str] | None,
                      from_upstream: dict[str, tuple[str, str]] | None) -> list[str]:
    """The unlisted paths that only await admission: no record, new since ``base``, no high-risk name, and no
    upstream-derived file under a new name.

    ``base`` is every path of the merge base and ``from_upstream`` what `from_upstream_since` found; with either
    ``None``, because it cannot be read, nothing is pending.
    """
    if base is None or from_upstream is None:
        return []
    return [path for path in unlisted
            if path in without_record and path not in base and path not in from_upstream
            and not policy_sync.is_high_risk(path)]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--repo", type=Path, default=ROOT)
    parser.add_argument(
        "--trusted-ledger", type=Path, default=None,
        help="external detailed implementation ledger; when supplied, the exact-record answer "
             "and (for --check) the path classifications come from the authority instead of "
             "the committed public projection",
    )
    parser.add_argument("--json", action="store_true", help="emit the inventory as JSON")
    parser.add_argument(
        "--check", action="store_true",
        help="disposition ratchet: fail closed if an upstream-derived production path lacks a "
             "roadmap disposition and is not in the reviewed baseline (does not check record "
             "coverage; use --check-records for that)",
    )
    parser.add_argument(
        "--check-records", action="store_true",
        help="record-coverage gate: exit non-zero while any tracked public path has no exact "
             "trusted record (an admission inventory, not a merge gate)",
    )
    parser.add_argument(
        "--admission-pending-base", metavar="REF", default=None,
        help="local hooks, with --check: a path without any record, absent from merge-base(HEAD, REF), with a "
             "name that is not high-risk and not a renamed or copied upstream-derived file, awaits admission and "
             "does not fail the check; ignored on a hosted runner (GITHUB_ACTIONS=true)",
    )
    args = parser.parse_args(sys.argv[1:] if argv is None else argv)
    if args.admission_pending_base is not None and (not args.check or args.trusted_ledger is not None):
        print("provenance_record_gap: --admission-pending-base goes with --check alone, not with "
              "--check-records or --trusted-ledger", file=sys.stderr)
        return 2
    if args.check and args.check_records:
        # The two gates report separately; combining them would let the first verdict
        # hide the second, so run them as two invocations.
        print("provenance_record_gap: --check and --check-records are separate gates; "
              "run them as two invocations", file=sys.stderr)
        return 2

    repo = args.repo.resolve()
    source = "committed public ledger (projection of the private authority)"
    covered = None
    ledger_classes = None
    if args.trusted_ledger is not None:
        covered = exact_paths_from_trusted_ledger(args.trusted_ledger)
        ledger_classes = classifications_from_trusted_ledger(args.trusted_ledger)
        source = "trusted authority (--trusted-ledger)"

    gaps = record_gaps(repo=repo, covered=covered, ledger_classes=ledger_classes)

    if args.json:
        print(json.dumps({"source": source, "gap_count": len(gaps), "paths": gaps}, indent=2))
    else:
        print(f"record gap inventory (source: {source})")
        print(f"{len(gaps)} tracked public path(s) have no exact trusted record; editing or "
              f"adding one of them fails with TRUSTED_PATH_MISSING until a maintainer admits it.")
        for gap in gaps:
            print(f"  {gap['path']}  [{gap['deterministic_class']}]")
            independence = gap.get("independence")
            if isinstance(independence, dict) and independence.get("status") == "missing":
                print("    independence: missing campaign owner/disposition")
        if gaps:
            print("\nBatch admission: one trusted record covering all of these paths clears them "
                  "together; per-path records are equally acceptable and are the stronger form.")

    if args.check:
        validate_baseline(KNOWN_DISPOSITION_GAPS)
        open_gaps = disposition_gaps(repo=repo, trusted_classifications=ledger_classes)
        unlisted, stale = check_disposition_gaps(open_gaps, baseline=KNOWN_DISPOSITION_GAPS)
        without_record = paths_without_record(open_gaps)
        from_upstream: dict[str, tuple[str, str]] | None = {}
        if unlisted and args.admission_pending_base is not None:
            hosted = policy_sync.hosted_runner()
            base = None if hosted else policy_sync.base_paths(repo, args.admission_pending_base)
            if hosted:
                print("--admission-pending-base is ignored on a hosted runner (GITHUB_ACTIONS=true); every "
                      "path without a disposition stays a failure", file=sys.stderr)
            else:
                from_upstream = from_upstream_since(repo, args.admission_pending_base)
            if not hosted and (base is None or from_upstream is None):
                print(f"no admission-pending base (merge-base of HEAD and {args.admission_pending_base!r} cannot "
                      "be read); every path without a disposition stays a failure", file=sys.stderr)
            pending = admission_pending(unlisted, without_record, base, from_upstream)
            for path in pending:
                print(f"ADMISSION_PENDING (warning): {path}: new on this branch and without a record yet; the push "
                      "may go ahead, and hosted CI stays red until the maintainer admits it")
            unlisted = [path for path in unlisted if path not in pending]
        if unlisted or stale:
            if unlisted:
                print(
                    f"provenance_record_gap: FAIL -- {len(unlisted)} production path(s) have no record or no "
                    f"roadmap disposition:",
                    file=sys.stderr,
                )
                for path in unlisted:
                    if from_upstream and path in from_upstream:
                        how, old = from_upstream[path]
                        print(f"  {path} ({how} from {old}, which is derived from upstream; add the new path to its "
                              f"owner group and disposition in {INDEPENDENCE_PLAN_PATH})", file=sys.stderr)
                        continue
                    advice = (
                        f"no record: a new file waits for the maintainer's admission, {ADMISSION_DOC_PATH} "
                        "(\"Pushing before admission\"); a file that had a record has lost it"
                        if path in without_record else
                        f"status=missing; derived from upstream: add owner group and disposition to {INDEPENDENCE_PLAN_PATH}"
                    )
                    print(f"  {path} ({advice})", file=sys.stderr)
            if stale:
                print(
                    f"provenance_record_gap: FAIL -- {len(stale)} baseline entry/entries are stale "
                    f"(resolved; remove from baseline):",
                    file=sys.stderr,
                )
                for path in stale:
                    print(f"  {path}", file=sys.stderr)
            return 1
        print(f"provenance_record_gap: PASS -- no unlisted upstream-derived production gaps without "
              f"roadmap disposition ({len(KNOWN_DISPOSITION_GAPS)} known gap(s) in the reviewed baseline)")
        return 0

    if args.check_records:
        return 1 if gaps else 0

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
