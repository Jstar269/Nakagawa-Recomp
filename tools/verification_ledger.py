#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Generate the HLE and VFPU verification ledger from the repository's own evidence records.

For every registered HLE NID and every VFPU instruction form the runtime executes,
the ledger records the strongest evidence that the path behaves as on a PSP, as one
of five classes (strongest first):

    hardware-measured  a committed PSP measurement record names the path
    ppsspp-derived     the path's behaviour is taken from PPSSPP, as its source says
    game-route         a qualified title route exercised the path (public record)
    synthetic          only project-built fixtures or selftests exercise the path
    unverified         no recorded evidence

No class is decided here from judgement. Each one is read from a record another
tool or file already owns (see ``CLASS_SOURCES``); the two small curated tables
below only narrow those records, carry a reason per entry, and are validated in
both directions so a stale entry fails the run.

Outputs, both pinned by ``python tools/regen_all.py --check``:

    docs/HLE_COVERAGE.md     the per-NID and per-form table with summary counts
    src/rt/hle_evidence.h    the unverified NIDs, for the runtime's log-once line

    python tools/verification_ledger.py                  # rewrite both outputs
    python tools/verification_ledger.py --out DOC --header HDR
    python tools/verification_ledger.py --json OUT       # machine-readable ledger
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import json
from pathlib import Path
import re
import sys
from typing import Any

TOOLS = Path(__file__).resolve().parent
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

import hle_manifest  # noqa: E402
import hle_registry_meta as meta  # noqa: E402
import makefile_text  # noqa: E402
import vfpu_coverage_report  # noqa: E402

ROOT = TOOLS.parent
DOC = ROOT / "docs" / "HLE_COVERAGE.md"
HEADER = ROOT / "src" / "rt" / "hle_evidence.h"
FIX_COMMAND = "python tools/regen_all.py"
SCHEMA = 1

CLASSES = ("hardware-measured", "ppsspp-derived", "game-route", "synthetic", "unverified")

CLASS_SOURCES = {
    "hardware-measured": (
        "HLE: a `MEASURED` row of `tools/psp_oracle/manifest.json` whose committed citation names "
        "the API (the `HARDWARE_MEASURED` tier of `tools/hle_manifest.py --evidence-chain`). "
        "VFPU: census evidence tier `H`, or a selftest that compares the form with words a "
        "`MEASURED` oracle row recorded (`VFPU_MEASURED_SELFTESTS`)."
    ),
    "ppsspp-derived": (
        "HLE: PPSSPP is named in the handler's body or in the comment directly above it (except for the "
        "handlers `PPSSPP_MENTIONS_NOT_A_SOURCE` lists, whose comment names PPSSPP for another reason), in its "
        "`tools/hle_registry_meta.py` notes, or in a block comment that `PPSSPP_BLOCKS` ties to a "
        "family of handlers. VFPU: the form's AOT body calls a kernel from the `src/rt/recomp.c` section derived "
        "from PPSSPP's table-based kernels (`assets/vfpu/PROVENANCE.json`)."
    ),
    "game-route": "No public, title-free record of the NIDs or forms a qualified title route exercised exists.",
    "synthetic": (
        "HLE: an executable host test enters the NID (`src/rt/intr_conformance.h` cells or "
        "`tests/native/hle_thread_selftest.c` dispatch beyond an unconditional stop), or the handler's notes cite a `tools/test_*.py` "
        "module, a Makefile target, a synthetic fixture or a `tests/native` selftest function that "
        "enters that NID in a call an assertion checks, in a file a Makefile selftest target builds "
        "(see Limits). VFPU: the census lists a differential test (synthetic corpus, fuzz or interpreter "
        "selftest)."
    ),
    "unverified": "None of the above, or the NID routes to a generic success handler.",
}

#: Handlers whose own comment names PPSSPP, but not as the source of what the handler does.
#: Each entry must match the comment rule; otherwise it is stale and the run fails.
PPSSPP_MENTIONS_NOT_A_SOURCE = {
    "h_ExitGame": "PPSSPP is cited for the NID's argument signature only, not for what the handler does",
}

#: Block comments in the runtime HLE sources that state a PPSSPP derivation for a whole family
#: of handlers. A block covers the handlers with `prefix` defined after `anchor` and before the
#: next `/* ---- ` section banner. The anchor must occur once, its comment must name PPSSPP, and
#: it must still cover at least one registered handler.
PPSSPP_BLOCKS = (
    {
        "anchor": "sceMpeg (PSMF video): faithful port in src/rt/mpeg.c (from PPSSPP)",
        "prefix": "h_Mpeg",
        "reason": "sceMpeg banner: wrappers over the PPSSPP sceMpeg port in src/rt/mpeg.c",
    },
    {
        "anchor": "Ported semantics from PPSSPP",
        "prefix": "h_Atrac",
        "reason": "sceAtrac block: stream bookkeeping ported from PPSSPP sceAtrac.cpp",
    },
    {
        "anchor": "derived-translated: the handle lifecycle",
        "prefix": "h_Mp3",
        "reason": "sceMp3 block: derived-translated from PPSSPP at a pinned revision",
    },
    {
        "anchor": "sceNetAdhoc (PDP / PTP / PollSocket / SocketAlert)",
        "prefix": "h_NetAdhoc",
        "reason": "sceNetAdhoc block (#1139): derived-translated from PPSSPP rev 3bc60270 (fail-closed offline)",
    },
    {
        "anchor": "sceNetAdhocMatching (over PDP socket, PPSSPP/PSP wire compatible)",
        "prefix": "h_NetAdhocMatching",
        "reason": "sceNetAdhocMatching block (#1139): derived-translated from PPSSPP rev 3bc60270 (fail-closed offline)",
    },
)

#: Census differential tests that compare a form with words a PSP measured. The census
#: lists them as differential coverage; the cited oracle row is what makes them hardware
#: evidence. Each test must appear in the census and each oracle row must be MEASURED.
VFPU_MEASURED_SELFTESTS = {
    "vfpu-interp-selftest:check_vfpu_forms_measured": {
        "oracle_id": "PSP-VFPU-FORMS-001",
        "reason": "compares the AOT body and the interpreter with the result words the PSP-3000 run recorded",
    },
    "vfpu-interp-selftest:check_vfpu_compare_measured_words": {
        "oracle_id": "PSP-VFPU-CMP-001",
        "reason": "runs vscmp.s, vsge.s and vslt.s through the AOT body and the interpreter on the 15 "
                  "measured operand pairs and compares the 45 result words",
    },
    "vfpu-interp-selftest:check_psp_measured_funnel": {
        "oracle_id": "PSP-VFPU-FUNNEL-001",
        "reason": "replays every pass-0 vfad/vavg cell (.p/.t/.q, three S prefixes) through the interpreter, "
                  "which the generated code routes to",
    },
    "vfpu-interp-selftest:check_psp_measured_sort": {
        "oracle_id": "PSP-VFPU-SORT-001",
        "reason": "replays every pass-0 vsrt1-4.q cell through the interpreter, which the generated code routes to",
    },
    "vfpu-interp-selftest:check_psp_measured_forms2": {
        "oracle_id": "PSP-VFPU-FORMS2-001",
        "reason": "replays pass 0 of the vrnd*, vf2h and vc2i log through the interpreter, which the generated "
                  "code routes to",
    },
    "vfpu-interp-selftest:check_vrexp2_measured_words": {
        "oracle_id": "PSP-VFPU-TRANSCENDENTAL-001",
        "reason": "compares vrexp2.s in the AOT body and the interpreter with the 63 measured result words",
    },
    "vfpu-interp-selftest:check_vfpu_cc_write_mask": {
        "oracle_id": "PSP-VFPU-CCCMOV-001",
        "reason": "mtvc then mfvc on VFPU_CC reads back written & 0x3f in the interpreter lane, as the "
                  "cc-roundtrip cells of the PSP-3000 run recorded; the generated lane is emitted directly and "
                  "only tools/test_codegen_vfpu_fallback.py pins its text",
    },
    "vfpu-interp-selftest:check_vcmp_denormal_operands": {
        "oracle_id": "PSP-VFPU-CCCMOV-001",
        "reason": "runs vcmp.q (all 16 conditions) on the signed-zero and denormal operand set through the AOT "
                  "body and the interpreter and compares VFPU_CC with the measured vcmp cells",
    },
    "vfpu-interp-selftest:check_quad_wb_measured": {
        "oracle_id": "PSP-VFPU-QUADWB-001",
        "reason": "runs lv.q and sv.q with the write-back flag at the measured offsets and the four-store run "
                  "through the interpreter (the generated aligned path is inline and is not run here), and "
                  "compares the base register and the addressed words with the measured reads",
    },
    "vfpu-interp-selftest:check_vfpu_basic_arith_measured": {
        "oracle_id": "PSP-VFPU-BASICARITH-001",
        "reason": "runs vadd, vsub, vmul, vscl, vdiv.s, vmin and vmax over the 20 measured operand classes "
                  "(all 400 ordered pairs) through the AOT body and the interpreter, and the literal cells "
                  "quoted from the run",
    },
    "vfpu-interp-selftest:check_vfpu_unary_arith_measured": {
        "oracle_id": "PSP-VFPU-BASICARITH-001",
        "reason": "runs vmov, vabs, vneg, vidt, vzero and vone at .s/.p/.q over the 20 measured operands "
                  "through the AOT body and the interpreter",
    },
    "vfpu-interp-selftest:check_vus2i_vs2i_measured_words": {
        "oracle_id": "PSP-VFPU-VUS2I-001",
        "reason": "runs vus2i and vs2i at .s/.p over the twelve measured source words through the AOT body and "
                  "the interpreter and compares the output words",
    },
    "vfpu-interp-selftest:check_vus2i_t_measured": {
        "oracle_id": "PSP-VFPU-RESERVED-001",
        "reason": "replays vus2i-t-p0 (0xd03a8008, C200, C000, identity prefixes) through the AOT body and "
                  "the interpreter against the published four result words",
    },
    "vfpu-interp-selftest:check_vfpu_wide_dot_measured": {
        "oracle_id": "PSP-VFPU-WIDEDOT-001",
        "reason": "replays cells of the PSP-3000 vfpu-wide-dot-matrix run (vdot, vhdp, vcrsp, vqmul, vtfm4, "
                  "vhtfm4, vmmul, vmmov, vrot and the constant fills) through the AOT body and the interpreter",
    },
    "vfpu-interp-selftest:check_vfpu_overlap_measured": {
        "oracle_id": "PSP-VFPU-OVERLAP-001",
        "reason": "checks the four destination words and register checksum of all 683 overlap and prefix "
                  "cells against the interpreter and generated bodies",
    },
    "vfpu-interp-selftest:check_vfpu_prefix_rest_measured": {
        "oracle_id": "PSP-VFPU-PREFIX-004",
        "reason": "replays the PSP-3000 vfpu-prefix-rest run through the AOT body and the interpreter: 52 forms with "
                  "and without prefixes, 15 of them over an operand, and vsbz.s and vlgb.s of 32 values",
    },
    "vfpu-interp-selftest:check_vocp_vcrs_measured": {
        "oracle_id": "PSP-VFPU-WIDEROPS-001",
        "reason": "runs vocp.s/.q over the 20 measured specials and the vcrs.t finite, NaN, inf and denormal "
                  "cells through the AOT body and the interpreter",
    },
    "vfpu-interp-selftest:check_vfim_measured": {
        "oracle_id": "PSP-VFPU-PREFIX-001",
        "reason": "runs vfim.s of the eight measured halves and the recorded D-prefix mask and saturation "
                  "cells through the AOT body and the interpreter",
    },
    "vfpu-interp-selftest:check_vf2i_measured_cells": {
        "oracle_id": "PSP-VFPU-CONVERT-001",
        "reason": "runs vf2in, vf2iz, vf2iu and vf2id.s on the measured denormal and negative quiet NaN cells "
                  "through the AOT body and the interpreter under all four host rounding modes",
    },
}

#: The `src/rt/recomp.c` section whose kernels carry the PPSSPP table-kernel derivation.
VFPU_PPSSPP_KERNEL_SECTION = "VFPU transcendental kernels"
RECOMP_C = ROOT / "src" / "rt" / "recomp.c"

#: Dispositions whose words the runtime refuses at the issue #326 boundary: no path executes.
#: The census owns the set, so a new boundary disposition reaches both tools at once.
VFPU_REFUSED_DISPOSITIONS = vfpu_coverage_report.REFUSED_DISPOSITIONS

#: Evidence citations in hle_registry_meta that name an executable project-built test. A
#: `tests/native` citation counts only through `native_selftest_citation` (#4591).
SYNTHETIC_EVIDENCE_RE = re.compile(
    r"^(?:tests/native/\w*selftest\w*\.c|tools/test_\w+\.py|Makefile|tests/fixtures/(?:display_smoke|production_smoke)/[\w./]+)"
    r"(?=$|[:\s])"
)
NATIVE_SELFTEST_DIR = "tests/native/"
_NATIVE_SELFTEST_SOURCE_RE = re.compile(r"(?<![\w./-])tests/native/\w*selftest\w*\.c(?![\w.-])")
#: A `tests/native` citation that names one test function: `tests/native/<file>.c:<function>`.
_NATIVE_CITATION_RE = re.compile(r"(?P<path>tests/native/\w*selftest\w*\.c):(?P<function>[A-Za-z_]\w*)")
#: The assertions the cited native selftests check a result with: a false first argument counts
#: a failure and the selftest exits nonzero (`CHECK` in the media selftests, `expect` in the
#: thread and scheduler selftests). A call that no checked argument holds or reads asserts nothing.
NATIVE_ASSERTIONS = ("CHECK", "expect")
#: A runtime test entry that only returns one handler's result:
#: `uint32_t sr_hle_test_io_sync(CpuState *s) { return h_IoSync(s); }`.
_FORWARDER_RE = re.compile(
    r"^uint32_t[ \t]+(?P<wrapper>sr_hle_test_\w+)[ \t]*\([ \t]*CpuState[ \t]*\*[ \t]*(?P<arg>\w+)[ \t]*\)"
    r"\s*\{\s*return[ \t]+(?P<handler>h_\w+)[ \t]*\([ \t]*(?P=arg)[ \t]*\)[ \t]*;\s*\}",
    re.MULTILINE,
)
_FORWARDER_CALL_RE = re.compile(r"\b(?P<wrapper>sr_hle_test_\w+)[ \t]*\(")
#: The start of a statement that stores a call's result: `uint32_t r = ` or `r = (uint32_t)`.
_RESULT_STORE_RE = re.compile(
    r"\s*(?:(?:const\s+)?[A-Za-z_]\w*[\s*]+)?(?P<var>[A-Za-z_]\w*)\s*=\s*(?:\(\s*[A-Za-z_]\w*\s*\)\s*)?"
)
_C_WORD_RE = re.compile(r"[A-Za-z_]\w*")
_MAKE_COMPILER_RE = re.compile(r"\$[({](?:[A-Z_]*CC|CXX|[A-Z_]*CXX)[)}]|(?<![\w./-])(?:gcc|g\+\+|clang(?:\+\+)?|cc|c\+\+)(?![\w./-])")

#: GNU Make text the build-rule reader needs: an assignment, a `define`, a conditional, a
#: variable reference (`$(NAME)`, `${NAME}`, `$(NAME:%.c=%.o)`), a rule head, a target-specific
#: assignment after a rule's colon, and a line that only calls a Make function.
_MAKE_ASSIGNMENT_RE = re.compile(
    r"^(?:(?:override|export|private|unexport)[ \t]+)*(?P<name>[A-Za-z_][\w.-]*)[ \t]*"
    r"(?::::=|::=|:=|\?=|\+=|!=|=)(?P<value>.*)$"
)
_MAKE_DEFINE_RE = re.compile(r"^(?:(?:override|export|private)[ \t]+)*define[ \t]+(?P<name>[A-Za-z_][\w.-]*)")
_MAKE_CONDITIONAL_RE = re.compile(r"^[ \t]*(?:ifeq|ifneq|ifdef|ifndef|else|endif)\b")
_MAKE_REFERENCE_RE = re.compile(r"\$[({](?P<name>[A-Za-z_][\w.-]*)(?::[^(){}]*)?[)}]")
_MAKE_WHOLE_REFERENCE_RE = re.compile(r"\$[({](?P<name>[A-Za-z_][\w.-]*)[)}]")
_MAKE_RULE_RE = re.compile(r"^(?P<targets>[^:=#;\t][^:=#;]*?)[ \t]*::?(?!=)(?P<rest>.*)$")
_MAKE_TARGET_ASSIGNMENT_RE = re.compile(
    r"^[ \t]*(?:(?:override|export|private)[ \t]+)*[A-Za-z_][\w.-]*[ \t]*(?::::=|::=|:=|\?=|\+=|!=|=)"
)
_MAKE_FUNCTION_LINE_RE = re.compile(r"^\$[({](?:eval|call|info|warning|error|foreach|if|shell|file)[ \t]")
#: Evidence citations that describe a hardware run in prose or point at the oracle docs.
HARDWARE_NOTE_RE = re.compile(r"hardware|HARDWARE_ORACLE|psp_oracle", re.IGNORECASE)

_BANNER_RE = re.compile(r"^/\* ---- ", re.MULTILINE)
_KERNEL_DEF_RE = re.compile(r"^float[ \t]+(sr_vfpu_\w+)[ \t]*\(", re.MULTILINE)


class LedgerError(RuntimeError):
    """An input the ledger depends on is missing, inconsistent or stale."""


# ---------------------------------------------------------------------------
# Source scanning
# ---------------------------------------------------------------------------


def _banner_name(banner: str) -> str:
    first = banner.split("\n", 1)[0][len("/* ---- ") :]
    name = re.split(r"\s+-{3,}|:|\*/", first, maxsplit=1)[0]
    return name.strip()


def _sections(raw: str) -> list[tuple[int, str, str]]:
    """(start offset, name, banner comment text) of each `/* ---- ` section, in order."""
    out = []
    for m in _BANNER_RE.finditer(raw):
        end = raw.find("*/", m.start())
        banner = raw[m.start() : len(raw) if end < 0 else end + 2]
        out.append((m.start(), _banner_name(banner), banner))
    return out


def _comment_above(lines: list[str], def_line: int) -> str:
    """The comment block that ends on the line directly above a definition, or ''."""
    k = def_line - 1
    if k < 0:
        return ""
    if lines[k].rstrip().endswith("*/"):
        j = k
        while j >= 0 and "/*" not in lines[j]:
            j -= 1
        return "\n".join(lines[max(j, 0) : k + 1])
    j = k
    while j >= 0 and lines[j].lstrip().startswith("//"):
        j -= 1
    return "\n".join(lines[j + 1 : k + 1])


def _handler_spans(raw: str) -> list[tuple[str, int, int]]:
    """(handler, definition offset, body end) for each active handler definition in `raw`.

    The definition grammar and brace matching are hle_manifest.handler_spans, so a handler
    the manifest registers and classifies is the same handler this ledger credits.
    """
    spans = []
    for name, start, opening, closing in hle_manifest.handler_spans(hle_manifest.active_source(raw)):
        if closing >= len(raw):
            raise LedgerError(f"unbalanced handler body at offset {opening}")
        spans.append((name, start, closing + 1))
    return spans


def ppsspp_handler_comments(sources: list[tuple[str, str]]) -> dict[str, set[str]]:
    """Handler -> source paths where PPSSPP is named in its body or the comment directly above it.

    A mention above a group of handlers or on a shared helper is not attributed here;
    `PPSSPP_BLOCKS` names the few block comments that cover a whole family.
    """
    found: dict[str, set[str]] = {}
    for path, raw in sources:
        lines = raw.split("\n")
        for name, start, end in _handler_spans(raw):
            if "PPSSPP" in _comment_above(lines, raw.count("\n", 0, start)) or "PPSSPP" in raw[start:end]:
                found.setdefault(name, set()).add(path)
    return found


def ppsspp_block_handlers(
    sources: list[tuple[str, str]],
    registered: set[str],
    blocks: tuple[dict[str, str], ...] = PPSSPP_BLOCKS,
) -> dict[str, list[str]]:
    """Handler -> reasons of the `blocks` that cover it, failing closed on a stale entry."""
    covered: dict[str, list[str]] = {}
    for block in blocks:
        anchor, prefix, reason = block["anchor"], block["prefix"], block.get("reason", "")
        if not reason.strip():
            raise LedgerError(f"PPSSPP_BLOCKS entry {anchor!r} has no reason")
        hits = [(path, raw) for path, raw in sources if anchor in raw]
        if len(hits) != 1 or hits[0][1].count(anchor) != 1:
            raise LedgerError(f"PPSSPP_BLOCKS anchor {anchor!r} must occur exactly once in the runtime HLE sources")
        path, raw = hits[0]
        at = raw.find(anchor)
        opener = raw.rfind("/*", 0, at)
        closer = raw.find("*/", at)
        if opener < 0 or closer < 0 or raw.find("*/", opener, at) >= 0 or "PPSSPP" not in raw[opener:closer]:
            raise LedgerError(f"PPSSPP_BLOCKS anchor {anchor!r} is not inside a comment that names PPSSPP")
        banner = _BANNER_RE.search(raw, closer)
        stop = banner.start() if banner else len(raw)
        names = sorted(
            {name for name, start, _ in _handler_spans(raw) if at < start < stop and name.startswith(prefix)}
            & registered
        )
        if not names:
            raise LedgerError(f"PPSSPP_BLOCKS entry {anchor!r} covers no registered {prefix}* handler in {path}")
        for name in names:
            covered.setdefault(name, []).append(reason)
    return covered


def _meta_text(handler: str) -> str:
    value = meta.HANDLER_METADATA.get(handler)
    if not isinstance(value, dict):
        return ""
    parts: list[str] = []
    for item in value.values():
        parts.extend(item if isinstance(item, list) else [str(item)])
    return "\n".join(parts)


class _MakeRule:
    """One explicit rule of the build text: its target words, prerequisite text and recipe lines."""

    def __init__(self, targets: list[str], prerequisites: str) -> None:
        self.targets = targets
        self.prerequisites = prerequisites
        self.recipe: list[str] = []


def _make_logical_lines(text: str) -> list[str]:
    """`text` with each backslash-newline continuation joined into one line."""
    lines: list[str] = []
    pending = ""
    for line in text.split("\n"):
        line = line.rstrip("\r")
        trailing = len(line) - len(line.rstrip("\\"))
        if trailing % 2:
            pending += line[:-1] + " "
            continue
        lines.append(pending + line)
        pending = ""
    if pending:
        lines.append(pending)
    return lines


def _make_model(text: str) -> tuple[dict[str, list[str]], list[_MakeRule]]:
    """The variables (every value any assignment or `define` gives each name) and explicit rules of `text`.

    Both arms of every conditional are read, and a comment is dropped (in a recipe too, which can
    only lose a name). Target-specific assignments, pattern rules' patterns and Make functions
    are read as plain text.
    """
    variables: dict[str, list[str]] = {}
    rules: list[_MakeRule] = []
    rule: _MakeRule | None = None
    define: str | None = None
    depth = 0
    body: list[str] = []
    for line in _make_logical_lines(text):
        if define is not None:
            stripped = line.strip()
            if _MAKE_DEFINE_RE.match(stripped):
                depth += 1
            elif stripped == "endef" or stripped.startswith("endef "):
                if depth == 0:
                    variables.setdefault(define, []).append("\n".join(body))
                    define, body = None, []
                    continue
                depth -= 1
            body.append(line.split("#", 1)[0])
            continue
        if line.startswith("\t") and rule is not None:
            rule.recipe.append(line.split("#", 1)[0])
            continue
        code = line.split("#", 1)[0].rstrip()
        if not code.strip() or _MAKE_CONDITIONAL_RE.match(code):
            continue
        rule = None
        heading = _MAKE_DEFINE_RE.match(code.strip())
        if heading:
            define, depth = heading.group("name"), 0
            continue
        assignment = _MAKE_ASSIGNMENT_RE.match(code.strip())
        if assignment:
            variables.setdefault(assignment.group("name"), []).append(assignment.group("value"))
            continue
        if _MAKE_FUNCTION_LINE_RE.match(code.strip()):
            continue
        head = _MAKE_RULE_RE.match(code)
        if head is None or _MAKE_TARGET_ASSIGNMENT_RE.match(head.group("rest")):
            continue
        prerequisites, _, inline = head.group("rest").partition(";")
        rule = _MakeRule(head.group("targets").split(), prerequisites.replace("|", " "))
        if inline.strip():
            rule.recipe.append(inline)
        rules.append(rule)
    return variables, rules


def _make_holders(variables: dict[str, list[str]], token: re.Pattern[str]) -> set[str]:
    """The variables whose value holds `token`, directly or through a variable it references."""
    holders = {name for name, values in variables.items() if any(token.search(v) for v in values)}
    refs = {name: {m.group("name") for v in values for m in _MAKE_REFERENCE_RE.finditer(v)}
            for name, values in variables.items()}
    changed = True
    while changed:
        changed = False
        for name, referenced in refs.items():
            if name not in holders and referenced & holders:
                holders.add(name)
                changed = True
    return holders


def _make_keys(word: str, variables: dict[str, list[str]], seen: frozenset[str] = frozenset()) -> set[str]:
    """`word` and, when it is one whole `$(NAME)` reference, every word NAME's values expand to."""
    keys = {word}
    whole = _MAKE_WHOLE_REFERENCE_RE.fullmatch(word)
    if whole and whole.group("name") not in seen:
        name = whole.group("name")
        for value in variables.get(name, []):
            for part in value.split():
                keys |= _make_keys(part, variables, seen | {name})
    return keys


def _make_selftest_rules(variables: dict[str, list[str]], rules: list[_MakeRule]) -> set[int]:
    """The indexes of the rules a selftest target reaches.

    A selftest target is a literal target whose name contains `selftest` and whose rule has a
    recipe; it reaches each rule of every target its prerequisites name, transitively.
    """
    cache: dict[str, set[str]] = {}

    def keys(word: str) -> set[str]:
        if word not in cache:
            cache[word] = _make_keys(word, variables)
        return cache[word]

    by_target: dict[str, list[int]] = {}
    for index, rule in enumerate(rules):
        for target in rule.targets:
            for key in keys(target):
                by_target.setdefault(key, []).append(index)
    todo = [
        index for index, rule in enumerate(rules)
        if rule.recipe and any("selftest" in t and "$" not in t for t in rule.targets)
    ]
    reached = set(todo)
    while todo:
        rule = rules[todo.pop()]
        for word in rule.prerequisites.split():
            for key in keys(word):
                for index in by_target.get(key, []):
                    if index not in reached:
                        reached.add(index)
                        todo.append(index)
    return reached


def _recipe_runs_compiler(recipe: list[str], compilers: set[str]) -> bool:
    """Whether a recipe runs a compiler: one of its commands starts with a compiler name, or with
    a variable that holds one (`$(CC) ...`, `$(COMPILE) ...`), after the `@ - +` prefixes and any
    leading `NAME=value` words. A compiler named in the text of an `echo` (`@echo SKIP gcc
    unavailable`) is not run."""
    text = re.sub(r"\\\n[ \t]*", " ", "\n".join(recipe))
    for command in re.split(r"&&|\|\||[;|\n]", text):
        words = re.sub(r"^[@+\-\s]+", "", command).split()
        while words and re.fullmatch(r"[A-Za-z_]\w*=\S*", words[0]):
            words.pop(0)
        if not words:
            continue
        word = words[0]
        whole = _MAKE_WHOLE_REFERENCE_RE.fullmatch(word)
        if _MAKE_COMPILER_RE.fullmatch(word) or (whole is not None and whole.group("name") in compilers):
            return True
    return False


def built_native_selftests(root: Path = ROOT) -> frozenset[str]:
    """The `tests/native` selftest sources that exist and that a selftest target builds.

    The build text is the root Makefile with its `mk/*.mk` fragments inlined
    (`makefile_text.read_makefile`). A source counts when a rule whose recipe runs a compiler as a command
    names it in its prerequisites or recipe, directly or through the variables those read, and a selftest target
    (`_make_selftest_rules`) reaches that rule. A name in a comment, or in a variable no such
    rule reads, does not count, so a moved, deleted, never-built or orphaned file is not
    evidence. A selftest that only a `tools/test_*.py` module compiles counts through that
    module's own citation.
    """
    text = makefile_text.read_makefile(root)
    variables, rules = _make_model(text)
    compilers = _make_holders(variables, _MAKE_COMPILER_RE)
    reads = []
    for index in sorted(_make_selftest_rules(variables, rules)):
        rule = rules[index]
        # A recipe that never invokes a compiler, directly or through a variable (an echo, a
        # skip), builds nothing.
        if rule.recipe and _recipe_runs_compiler(rule.recipe, compilers):
            read = "\n".join([rule.prerequisites, *rule.recipe])
            reads.append((read, {m.group("name") for m in _MAKE_REFERENCE_RE.finditer(read)}))
    built: set[str] = set()
    for path in sorted(set(_NATIVE_SELFTEST_SOURCE_RE.findall(text))):
        if not (root / path).is_file():
            continue
        token = re.compile(r"(?<![\w./-])" + re.escape(path) + r"(?![\w.-])")
        holders = _make_holders(variables, token)
        if any(token.search(read) or referenced & holders for read, referenced in reads):
            built.add(path)
    return frozenset(built)


@dataclass(frozen=True)
class NativeEntries:
    """What one native selftest function enters in an asserted call.

    `nids` are the NIDs it hands to `sr_syscall` or a dispatch helper
    (`hle_manifest.selftest_dispatches`); `handlers` are the handlers whose
    `sr_hle_test_*` forwarder it calls.
    """

    nids: frozenset[int]
    handlers: frozenset[str]


def production_test_forwarders(sources: list[tuple[str, str]]) -> dict[str, str]:
    """`sr_hle_test_*` entry -> handler, for each runtime entry whose whole body returns one handler's result."""
    forwarders: dict[str, str] = {}
    for _path, raw in sources:
        for m in _FORWARDER_RE.finditer(hle_manifest.selftest_code(raw)):
            forwarders[m.group("wrapper")] = m.group("handler")
    return forwarders


def _argument_spans(code: str, open_paren: int) -> list[tuple[int, int]]:
    """(start, end) of each top-level argument of the call whose `(` is at `open_paren`."""
    spans: list[tuple[int, int]] = []
    depth, start = 0, open_paren + 1
    for i in range(open_paren, len(code)):
        c = code[i]
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
            if depth == 0:
                spans.append((start, i))
                return spans
        elif c == "," and depth == 1:
            spans.append((start, i))
            start = i + 1
    return spans


def _assertion_helpers(code: str, functions: list[hle_manifest.SelftestFunction]) -> dict[str, set[int]]:
    """Assertion -> the indexes of the arguments it checks.

    `NATIVE_ASSERTIONS` check their first argument. A function that hands one of its own
    parameters to a checked argument of an assertion checks that parameter too
    (`b1_expect(got, want, what)` calls `expect(got == want, what)`), found to a fixed point.
    """
    checked: dict[str, set[int]] = {name: {0} for name in NATIVE_ASSERTIONS}
    bodies = [(f, code.index("{", f.start)) for f in functions if any(p and p != "void" for p in f.params)]
    changed = True
    while changed:
        changed = False
        call = re.compile(r"\b(" + "|".join(map(re.escape, sorted(checked))) + r")[ \t]*\(")
        for f, body in bodies:
            for m in call.finditer(code, body, f.end):
                args = _argument_spans(code, m.end() - 1)
                for index in checked[m.group(1)]:
                    if index >= len(args):
                        continue
                    for position, param in enumerate(f.params):
                        if (param and param != "void" and position not in checked.get(f.name, set())
                                and re.search(r"\b" + re.escape(param) + r"\b", code[args[index][0]:args[index][1]])):
                            checked.setdefault(f.name, set()).add(position)
                            changed = True
    return checked


def _asserted(code: str, start: int, end: int, stop: int, assertions: list[tuple[int, int]]) -> bool:
    """Whether the call at `code[start:end]` sits in a checked argument of an assertion, or
    stores its result in a variable that a checked argument after it (before `stop`, the end of
    its function) reads."""
    if any(a <= start and end <= b for a, b in assertions):
        return True
    statement = max(code.rfind(c, 0, start) for c in ";{}") + 1
    store = _RESULT_STORE_RE.fullmatch(code, statement, start)
    if store is None:
        return False
    name = re.escape(store.group("var"))
    variable = re.compile(r"\b" + name + r"\b")
    # The assertion that first reads it must see this call's result: the variable is not
    # assigned again, incremented or handed out by address before then.
    changed = re.compile(
        r"\b" + name + r"[ \t\r\n]*(?:(?:[-+*/%&|^]|<<|>>)?=(?!=)|\+\+|--)|(?:\+\+|--)[ \t\r\n]*" + name + r"\b|&[ \t]*"
        + name + r"\b"
    )
    reads = sorted((a, b) for a, b in assertions if end <= a < stop and variable.search(code, a, b))
    return bool(reads) and changed.search(code, end, reads[0][0]) is None


def _returns_stored_result(body: str, ret: int, name: str, call: str) -> bool:
    """Whether the `return name;` at `body[ret]` hands back the result a forwarding `call` stored in
    `name`: the last such store comes before it, and `name` is not assigned again, incremented
    or handed out by address in between (`r = sr_syscall(...); r = 0u; return r;`)."""
    quoted = re.escape(name)
    stores = list(re.finditer(r"\b" + quoted + r"[ \t\r\n]*=[^=;]*\b" + call, body[:ret]))
    if not stores:
        return False
    changed = re.compile(
        r"\b" + quoted + r"[ \t\r\n]*(?:(?:[-+*/%&|^]|<<|>>)?=(?!=)|\+\+|--)|(?:\+\+|--)[ \t\r\n]*" + quoted + r"\b|&[ \t]*"
        + quoted + r"\b"
    )
    return changed.search(body, stores[-1].end(), ret) is None


def _result_forwarders(code: str, functions: list[hle_manifest.SelftestFunction]) -> set[str]:
    """`sr_syscall` and each function whose body returns a dispatch's result, found to a fixed point.

    A helper that makes the call and drops the result (`(void)sr_syscall(...); return 0;`)
    cannot make an assertion on its return value a check of the operation.
    """
    forwarding = {"sr_syscall"}
    changed = True
    while changed:
        changed = False
        call = "(?:" + "|".join(map(re.escape, sorted(forwarding))) + r")[ \t\r\n]*\("
        for f in functions:
            if f.name in forwarding:
                continue
            body = code[code.index("{", f.start) : f.end]
            for ret in re.finditer(r"\breturn\b(?P<expr>[^;]*);", body):
                expr = ret.group("expr")
                value = re.fullmatch(r"[ \t\r\n]*(?:\([ \t]*[A-Za-z_]\w*[ \t]*\)[ \t]*)?([A-Za-z_]\w*)[ \t\r\n]*", expr)
                if re.search(r"\b" + call, expr) or (
                    value is not None and _returns_stored_result(body, ret.start(), value.group(1), call)
                ):
                    forwarding.add(f.name)
                    changed = True
                    break
    return forwarding


def native_selftest_entries(raw: str, forwarders: dict[str, str]) -> dict[str, NativeEntries]:
    """Test function -> what it enters in an asserted call, for each function `main` reaches in `raw`.

    A function enters a NID when `hle_manifest.selftest_dispatches` finds a dispatch of it in the
    function's own body, and enters a handler when its body calls that handler's forwarder. The
    call counts only inside an argument an assertion checks (`_assertion_helpers`), or when it
    stores its result in a variable that such an argument later in the function reads. A NID
    that only a table, a registration check or an unasserted call names is not entered.
    """
    code = hle_manifest.selftest_code(raw)
    functions = hle_manifest.selftest_functions(code)
    checked = _assertion_helpers(code, functions)
    assertion_call = re.compile(r"\b(" + "|".join(map(re.escape, sorted(checked))) + r")[ \t]*\(")
    names = {f.name for f in functions}
    calls: dict[str, set[str]] = {}
    call_site = re.compile(r"\b(" + "|".join(map(re.escape, sorted(names))) + r")[ \t\r\n]*\(") if names else None
    for f in functions:
        # A call, not a mention: `(void)test_x;` or a name in a table runs nothing.
        found = {m.group(1) for m in call_site.finditer(code, f.start, f.end)} if call_site else set()
        calls.setdefault(f.name, set()).update(found)
    reached = {"main"} if "main" in names else set()
    todo = list(reached)
    while todo:
        for callee in calls.get(todo.pop(), set()) - reached:
            reached.add(callee)
            todo.append(callee)
    dispatches = hle_manifest.selftest_dispatches(raw)
    forwarding = _result_forwarders(code, functions)
    entries: dict[str, NativeEntries] = {}
    for f in functions:
        if f.name not in reached or f.name == "main":
            continue
        assertions = []
        for m in assertion_call.finditer(code, code.index("{", f.start), f.end):
            args = _argument_spans(code, m.end() - 1)
            assertions += [args[i] for i in checked[m.group(1)] if i < len(args)]
        nids = {
            nid
            for d in dispatches
            if f.start <= d.start < f.end and d.callee in forwarding
            and _asserted(code, d.start, d.end, f.end, assertions)
            for nid in d.exact
        }
        handlers = {
            forwarders[m.group("wrapper")]
            for m in _FORWARDER_CALL_RE.finditer(code, f.start, f.end)
            if m.group("wrapper") in forwarders
            and _asserted(code, m.start(), hle_manifest.selftest_call_end(code, m.end() - 1), f.end, assertions)
        }
        if nids or handlers:
            old = entries.get(f.name)
            if old is not None:
                nids |= old.nids
                handlers |= old.handlers
            entries[f.name] = NativeEntries(frozenset(nids), frozenset(handlers))
    return entries


def native_selftest_evidence(
    root: Path = ROOT,
    sources: list[tuple[str, str]] | None = None,
    cited: set[str] | None = None,
) -> dict[tuple[str, str], NativeEntries]:
    """(`tests/native` path, function) -> what it enters, for the cited selftests a selftest target builds.

    `cited` defaults to the files `tools/hle_registry_meta.py` evidence cites; `sources` to the
    runtime HLE sources, read for the `sr_hle_test_*` forwarders.
    """
    if cited is None:
        cited = {
            m.group("path")
            for evidence in meta.HANDLER_EVIDENCE.values()
            for citation in evidence
            if (m := _NATIVE_CITATION_RE.match(citation))
        }
    forwarders = production_test_forwarders(hle_manifest.runtime_hle_sources() if sources is None else sources)
    evidence: dict[tuple[str, str], NativeEntries] = {}
    for path in sorted(cited & built_native_selftests(root)):
        raw = (root / path).read_text(encoding="utf-8")
        for function, entered in native_selftest_entries(raw, forwarders).items():
            evidence[(path, function)] = entered
    return evidence


def native_selftest_citation(
    citation: str,
    native: dict[tuple[str, str], NativeEntries],
    nid: int,
    handler: str,
    sole_route: bool,
) -> bool:
    """Whether a `tests/native` citation is evidence for `nid` (#4591).

    It must name one function of a built selftest (`native_selftest_evidence`) that enters
    `nid` itself, or that calls `handler`'s forwarder when `nid` is the only NID routed to
    `handler`. A NID that shares its handler with another, such as an alias the registry does
    not declare, needs a test that enters that NID.
    """
    match = _NATIVE_CITATION_RE.fullmatch(citation)
    if match is None:
        return False
    entered = native.get((match.group("path"), match.group("function")))
    if entered is None:
        return False
    return nid in entered.nids or (sole_route and handler in entered.handlers)


def registry_test_citations(
    evidence: list[str],
    native: dict[tuple[str, str], NativeEntries],
    nid: int,
    handler: str,
    sole_route: bool,
) -> list[str]:
    """The citations in `evidence` that name an executable project-built test of `nid`."""
    tests = []
    for citation in evidence:
        match = SYNTHETIC_EVIDENCE_RE.match(citation)
        if match is None:
            continue
        if match.group(0).startswith(NATIVE_SELFTEST_DIR) and not native_selftest_citation(
            citation, native, nid, handler, sole_route
        ):
            continue
        tests.append(citation)
    return tests


def ppsspp_vfpu_kernels(recomp_text: str) -> tuple[str, ...]:
    """Kernels defined in the recomp.c section that records the PPSSPP table-kernel derivation."""
    sections = _sections(recomp_text)
    for index, (start, name, banner) in enumerate(sections):
        if name != VFPU_PPSSPP_KERNEL_SECTION:
            continue
        if "PPSSPP" not in banner:
            raise LedgerError(f"src/rt/recomp.c section {name!r} no longer names PPSSPP in its banner")
        stop = sections[index + 1][0] if index + 1 < len(sections) else len(recomp_text)
        kernels = tuple(sorted(set(_KERNEL_DEF_RE.findall(recomp_text[start:stop]))))
        if not kernels:
            raise LedgerError(f"src/rt/recomp.c section {name!r} defines no sr_vfpu_* kernel")
        return kernels
    raise LedgerError(f"src/rt/recomp.c has no {VFPU_PPSSPP_KERNEL_SECTION!r} section")


# ---------------------------------------------------------------------------
# Curated-table validation
# ---------------------------------------------------------------------------


def validate_ppsspp_exclusions(
    handlers: set[str],
    mentions: dict[str, set[str]],
    exclusions: dict[str, str] | None = None,
) -> None:
    exclusions = PPSSPP_MENTIONS_NOT_A_SOURCE if exclusions is None else exclusions
    for handler, reason in sorted(exclusions.items()):
        if handler not in handlers:
            raise LedgerError(f"PPSSPP_MENTIONS_NOT_A_SOURCE names {handler!r}, which no registration routes to")
        if not mentions.get(handler):
            raise LedgerError(
                f"PPSSPP_MENTIONS_NOT_A_SOURCE entry {handler!r} is stale: its comment no longer names PPSSPP"
            )
        if not reason.strip():
            raise LedgerError(f"PPSSPP_MENTIONS_NOT_A_SOURCE entry {handler!r} has no reason")


def validate_vfpu_measured_selftests(
    census_tests: set[str],
    oracle: dict,
    table: dict[str, dict[str, str]] | None = None,
) -> None:
    table = VFPU_MEASURED_SELFTESTS if table is None else table
    measured = {t.get("id"): t for t in oracle.get("tests", []) if t.get("hardware_evidence") == "MEASURED"}
    for test, entry in sorted(table.items()):
        if test not in census_tests:
            raise LedgerError(f"VFPU_MEASURED_SELFTESTS names {test!r}, which no census row lists")
        if entry.get("oracle_id") not in measured:
            raise LedgerError(
                f"VFPU_MEASURED_SELFTESTS entry {test!r} cites {entry.get('oracle_id')!r}, "
                "which is not a MEASURED row of tools/psp_oracle/manifest.json"
            )
        if not str(entry.get("reason", "")).strip():
            raise LedgerError(f"VFPU_MEASURED_SELFTESTS entry {test!r} has no reason")


# ---------------------------------------------------------------------------
# Classification
# ---------------------------------------------------------------------------


def classify_hle(
    chain: dict,
    mentions: dict[str, set[str]],
    blocks: dict[str, list[str]],
    native: dict[tuple[str, str], NativeEntries] | None = None,
) -> list[dict]:
    subsystems = {r["nid"]: r["subsystem"] for r in chain["_manifest"]["registrations"]}
    routes: dict[str, int] = {}
    for e in chain["entries"]:
        routes[e["registration"]["handler"]] = routes.get(e["registration"]["handler"], 0) + 1
    rows = []
    for e in chain["entries"]:
        reg = e["registration"]
        handler = reg["handler"]
        ex = e["exercised"]
        ppsspp: list[str] = []
        if mentions.get(handler) and handler not in PPSSPP_MENTIONS_NOT_A_SOURCE:
            ppsspp.append("handler comment names PPSSPP")
        ppsspp += blocks.get(handler, [])
        if "PPSSPP" in _meta_text(handler):
            ppsspp.append("registry notes name PPSSPP")
        evidence = meta.HANDLER_EVIDENCE.get(handler, [])
        if native is None and any(c.startswith(NATIVE_SELFTEST_DIR) for c in evidence):
            native = native_selftest_evidence()
        tests = registry_test_citations(evidence, native or {}, int(e["nid"], 16), handler, routes[handler] == 1)
        if reg["classification"] == "fake_success":
            cls, basis = "unverified", "generic success handler; performs none of the API contract"
        elif e["evidence_tier"] == "HARDWARE_MEASURED":
            cls, basis = "hardware-measured", "PSP oracle " + ", ".join(ex["psp_oracle_probes"])
        elif ppsspp:
            cls, basis = "ppsspp-derived", "; ".join(ppsspp)
        elif e["evidence_tier"] == "HOST_TESTED":
            parts = []
            if ex["conformance_cells"]:
                parts.append("conformance cells")
            if ex["hle_selftest_dispatch"]:
                parts.append("HLE selftest dispatch")
            if not parts:
                # The evidence chain says HOST_TESTED but names no host test: the records disagree.
                raise LedgerError(f"{e['canonical_name']} ({e['nid']}) is HOST_TESTED with no conformance "
                                  "cell or selftest dispatch recorded")
            cls, basis = "synthetic", " and ".join(parts)
        elif tests and not reg.get("stop_only"):
            cls, basis = "synthetic", "registry evidence `" + tests[0].split(" ", 1)[0] + "`"
        else:
            cls, basis = "unverified", "no recorded evidence"
        # A cell the oracle manifest maps to this API is a linked measurement, whole or partial: the
        # class stays the strongest the function earns, and the basis names the exact cells.
        cells = ex.get("psp_oracle_cells", [])
        if cells and cls != "hardware-measured":
            basis += "; PSP-measured cells only: " + ", ".join(
                f"`{c['call']}` {c['cell']} ({c['oracle_id']} `{c['case']}`)" for c in cells
            )
        notes = [x for x in meta.HANDLER_EVIDENCE.get(handler, []) if HARDWARE_NOTE_RE.search(x)]
        rows.append(
            {
                "nid": e["nid"],
                "name": e["canonical_name"],
                "handler": handler,
                "subsystem": subsystems.get(e["nid"]),
                "class": cls,
                "basis": basis,
                "unlinked_hardware_note": bool(notes) and cls != "hardware-measured" and not cells,
            }
        )
    return sorted(rows, key=lambda r: r["nid"])


def classify_vfpu(census: dict, kernels: tuple[str, ...]) -> tuple[list[dict], int]:
    import vfpu_coverage_report

    kernel_call = re.compile(r"\b(" + "|".join(re.escape(k) for k in kernels) + r")\s*\(")
    rows = []
    refused = 0
    for row in census["rows"]:
        disposition = row["compatibility_disposition"]
        if disposition in VFPU_REFUSED_DISPOSITIONS:
            refused += 1
            continue
        tests = row["differential_tests"]
        measured = sorted(VFPU_MEASURED_SELFTESTS[t]["oracle_id"] for t in tests if t in VFPU_MEASURED_SELFTESTS)
        semantic = sorted({h["oracle_id"] for h in row["hardware_measured"] if h["kind"] == "semantic"})
        body = str(vfpu_coverage_report._classify_aot(int(row["canonical_word"], 16))["aot_emitted"])
        called = sorted(set(kernel_call.findall(body)))
        if row["evidence_tier"] == "H":
            if not semantic:
                # Census tier H claims a hardware measurement the row does not name.
                raise LedgerError(f"VFPU census row {row['canonical_word']} is tier H with no semantic "
                                  "hardware-measured entry")
            cls, basis = "hardware-measured", "census tier H: " + ", ".join(semantic)
        elif measured:
            cls, basis = "hardware-measured", "selftest pinned to " + ", ".join(measured)
        elif called:
            cls, basis = "ppsspp-derived", "calls " + ", ".join(f"`{k}`" for k in called)
        elif tests:
            cls, basis = "synthetic", ", ".join(f"`{t}`" for t in tests)
        else:
            cls, basis = "unverified", "no recorded evidence"
        rows.append(
            {
                "form_id": row["form_id"],
                "opcode": row["opcode"],
                "canonical_word": row["canonical_word"],
                "vector_size": row["vector_size"],
                "disposition": disposition,
                "class": cls,
                "basis": basis,
            }
        )
    return sorted(rows, key=lambda r: r["form_id"]), refused


#: Opcode bits (31..26) are always part of a form's mask; bits 25..0 are tested one at a time.
VFPU_WORD_BITS = 26
#: Random words checked inside each widened mask (fixed seed, so the output is reproducible).
VFPU_CUBE_SAMPLES = 256


def vfpu_unverified_masks(vfpu_rows: list[dict]) -> list[dict]:
    """The ``(mask, match)`` word patterns of the ``unverified`` VFPU forms.

    A census form is not a word pattern: its row key holds the decoder's behaviour, and the
    census visits a sampled set of words. This derives a pattern from that evidence and
    checks it, so the runtime and codegen can name the form of a word they meet:

    1. The form's visited words (rebuilt from ``vfpu_coverage_report.systematic_records``)
       give a base pattern: the bits all of them share.
    2. A bit stays in the mask only if flipping it in some visited word changes the census row
       (the census classifies the flipped word again with the production decoder probe).
       Every other bit is free.
    3. ``VFPU_CUBE_SAMPLES`` random words inside the pattern are classified again; each must
       land in an ``unverified`` census row, or the run fails.
    4. No word the census visited may match a pattern unless its row is unverified.

    The pattern is evidence about the words tested, not a proof over all 2^32 words.
    Rows that share one pattern share one entry."""
    import random

    import vfpu_coverage_report as census_mod

    class_of_form = {row["form_id"]: row["class"] for row in vfpu_rows}
    groups: dict[tuple, list[int]] = {}
    for record in census_mod.systematic_records():
        groups.setdefault(census_mod.row_key(record), []).append(int(record["word"]))
    form_of_key = {key: census_mod.form_id_of(key, min(words)) for key, words in groups.items()}
    unverified_keys = {key for key, form in form_of_key.items() if class_of_form.get(form) == "unverified"}
    missing = sorted(f for f, c in class_of_form.items() if c == "unverified" and f not in form_of_key.values())
    if missing:
        raise LedgerError("unverified VFPU form with no visited word: " + ", ".join(missing))
    visited = {word: key for key, words in groups.items() for word in words}

    def keys_of(words: list[int]) -> dict[int, tuple]:
        if not words:
            return {}
        return {int(r["word"]): census_mod.row_key(r) for r in census_mod.classify_words(words)}

    # Each classify_words call compiles the decoder probe once, so every form's bit flips go
    # through one call and every form's samples through a second.
    ordered_keys = sorted(unverified_keys, key=lambda k: form_of_key[k])
    flips = keys_of(sorted({
        w ^ (1 << b) for key in ordered_keys for w in groups[key] for b in range(VFPU_WORD_BITS)
    }))
    rng = random.Random(0x1877)
    drawn: list[tuple[tuple, int, int, list[int]]] = []
    for key in ordered_keys:
        words = sorted(groups[key])
        shared = 0xFFFFFFFF
        for word in words:
            shared &= ~(word ^ words[0])
        mask = 0xFC000000
        for bit in range(VFPU_WORD_BITS):
            if not (shared >> bit) & 1:
                continue  # the visited words already differ here, so it cannot be tested apart
            if any(flips[w ^ (1 << bit)] != key for w in words):
                mask |= 1 << bit
        match = words[0] & mask
        free = ~mask & 0x03FFFFFF
        samples = sorted({match | (rng.getrandbits(32) & free) for _ in range(VFPU_CUBE_SAMPLES)})
        drawn.append((key, mask, match, samples))
    sampled = keys_of(sorted({w for *_, samples in drawn for w in samples}))
    patterns: dict[tuple[int, int], set[str]] = {}
    for key, mask, match, samples in drawn:
        stray = sorted(w for w in samples if sampled[w] not in unverified_keys)
        if stray:
            raise LedgerError(
                f"VFPU form {form_of_key[key]}: pattern {mask:08x}/{match:08x} holds words outside the "
                f"unverified forms, for example 0x{stray[0]:08x}"
            )
        patterns.setdefault((mask, match), set()).add(form_of_key[key])
    result: list[dict[str, Any]] = [
        {"mask": mask, "match": match, "forms": sorted(forms)} for (mask, match), forms in sorted(patterns.items())
    ]
    for word, key in visited.items():
        if key in unverified_keys:
            continue
        for entry in result:
            if word & entry["mask"] == entry["match"]:
                raise LedgerError(
                    f"VFPU pattern {entry['mask']:08x}/{entry['match']:08x} matches the verified word 0x{word:08x}"
                )
    return result


def build_ledger() -> dict:
    sources = hle_manifest.runtime_hle_sources()
    manifest = hle_manifest.build_manifest()
    chain = hle_manifest.build_evidence_chain(manifest)
    chain["_manifest"] = manifest
    registered = {r["handler"] for r in manifest["registrations"]}
    mentions = ppsspp_handler_comments(sources)
    validate_ppsspp_exclusions(registered, mentions)
    blocks = ppsspp_block_handlers(sources, registered)
    hle_rows = classify_hle(chain, mentions, blocks, native_selftest_evidence(sources=sources))

    import vfpu_coverage_report

    census = vfpu_coverage_report.build_census()
    oracle = json.loads(hle_manifest.PSP_ORACLE_MANIFEST.read_text(encoding="utf-8"))
    validate_vfpu_measured_selftests({t for r in census["rows"] for t in r["differential_tests"]}, oracle)
    kernels = ppsspp_vfpu_kernels(RECOMP_C.read_text(encoding="utf-8"))
    vfpu_rows, refused = classify_vfpu(census, kernels)

    cited = {v["oracle_id"] for v in VFPU_MEASURED_SELFTESTS.values()}
    cited |= {h["oracle_id"] for r in census["rows"] for h in r["hardware_measured"]}
    unlinked_vfpu = sorted(
        t["id"]
        for t in oracle.get("tests", [])
        if t.get("hardware_evidence") == "MEASURED" and t.get("id", "").startswith("PSP-VFPU-") and t["id"] not in cited
    )
    for row in (*hle_rows, *vfpu_rows):
        if row["class"] not in CLASSES:
            raise LedgerError(f"unknown evidence class {row['class']!r}")
    return {
        "schema": SCHEMA,
        "classes": list(CLASSES),
        "summary": {
            "hle": {c: sum(1 for r in hle_rows if r["class"] == c) for c in CLASSES},
            "vfpu": {c: sum(1 for r in vfpu_rows if r["class"] == c) for c in CLASSES},
            "vfpu_refused_forms": refused,
        },
        "vfpu_measured_rows_not_linked": unlinked_vfpu,
        "hle": hle_rows,
        "vfpu": vfpu_rows,
        "vfpu_unverified_masks": vfpu_unverified_masks(vfpu_rows),
    }


# ---------------------------------------------------------------------------
# Rendering
# ---------------------------------------------------------------------------


def _cell(text: object) -> str:
    return str(text).replace("|", "\\|")


def render_markdown(ledger: dict) -> str:
    hle, vfpu = ledger["summary"]["hle"], ledger["summary"]["vfpu"]
    out = [
        "# HLE and VFPU verification ledger",
        "",
        f"<!-- Generated by tools/verification_ledger.py. Do not hand-edit; regenerate with {FIX_COMMAND}. -->",
        "",
        "For each registered HLE NID and each VFPU instruction form the runtime executes, this page records",
        "the strongest evidence that the path behaves as it does on a PSP. Use it to choose which HLE to",
        "replace with LLE first and to see which paths no evidence backs. A class describes the evidence for",
        "a path, not whether the path is correct.",
        "",
        "## Evidence classes",
        "",
        "Classes are listed strongest first. A path takes the first class whose source names it, except",
        "that an HLE NID routed to a generic success handler is always `unverified`.",
        "",
        "| Class | Source |",
        "| --- | --- |",
    ]
    out += [f"| `{c}` | {_cell(CLASS_SOURCES[c])} |" for c in CLASSES]
    out += [
        "",
        "## Summary",
        "",
        "| Class | HLE NIDs | VFPU forms |",
        "| --- | ---: | ---: |",
    ]
    out += [f"| `{c}` | {hle[c]} | {vfpu[c]} |" for c in CLASSES]
    out += [
        f"| total | {sum(hle.values())} | {sum(vfpu.values())} |",
        "",
        f"The VFPU census also lists {ledger['summary']['vfpu_refused_forms']} forms the runtime refuses at the",
        "issue #326 boundary (`unsupported-encoding` and `supported-opcode-form-unmodeled`). No path executes",
        "them, so they carry no class; `python tools/vfpu_coverage_report.py --format json` lists them as",
        "the rows with those dispositions.",
        "",
        "## Limits",
        "",
        "- `game-route` is empty: the repository has no public, title-free record of the NIDs or forms a",
        "  qualified title route exercised. The import-stub census needs private inputs and its output is",
        "  never committed.",
        "- A PPSSPP mention above a group of handlers, or on a shared helper, is not attributed to each",
        "  handler unless `PPSSPP_BLOCKS` in `tools/verification_ledger.py` ties it to a handler family.",
        "  Shared plumbing that every path uses (argument passing, VFPU prefix application) is not",
        "  counted, because it would give every path the same class.",
        "- Hardware runs described only in `tools/hle_registry_meta.py` notes count only when",
        "  `tools/psp_oracle/manifest.json` links them (its `case_apis` cells); a row ending `unlinked hardware",
        "  note` carries such a note, and a row ending `PSP-measured cells only` names the exact cells measured,",
        "  not the whole function.",
        "- A `tests/native` citation in `tools/hle_registry_meta.py` counts for a NID only when it names one",
        "  function (`path:function`) that `main` calls (a name that is only mentioned is not a call) and",
        "  that enters that NID itself: it hands the NID to `sr_syscall` or to a helper that returns its",
        "  result, or calls a `sr_hle_test_*` entry that only returns the handler's result when no other NID",
        "  routes to that handler. A NID read from a table counts only through a literal index. The call",
        "  has to sit in the checked argument of a `CHECK` or `expect` assertion (or a helper that passes it",
        "  to one), or store its result in a variable that the first such argument reads, with no assignment",
        "  to the variable in between. A Makefile rule whose recipe runs a compiler as a command (a compiler",
        "  named in an `echo` is not run), directly or through a variable, must name the file, directly or",
        "  through the variables it reads, and a target whose name contains `selftest` and that has a",
        "  recipe must reach that rule through prerequisites. A",
        "  registration table, a call no assertion checks, an overwritten or dropped result, an unrelated",
        "  function, another NID of the same handler, an unused variable, a recipe that only echoes and a",
        "  comment earn nothing. The ledger does not judge what an assertion compares, does not follow a NID",
        "  through a coroutine or a callback, and does not prove that the recipe runs the binary it builds.",
    ]
    if ledger["vfpu_measured_rows_not_linked"]:
        ids = ", ".join(f"`{i}`" for i in ledger["vfpu_measured_rows_not_linked"])
        out += [
            f"- Measured VFPU oracle rows that no census form cites yet: {ids}. Their forms keep the class",
            "  their census row gives until the census links them.",
        ]
    out += [
        "",
        "At run time `sr_syscall` logs one line the first time each `unverified` NID with a handler is",
        "called: `HLE: unverified: <name> (NID 0x<nid>) has no recorded evidence (docs/HLE_COVERAGE.md)`.",
        "Controlled refusals already log their own line once.",
        "",
        "The SAS reverb (`__sceSasRevType`, `__sceSasRevParam`, `__sceSasRevEVOL` and `__sceSasRevVON`) is played",
        "in stereo output, for all nine types. `test_sas_reverb_cells` compares 82 measured cells sample for sample.",
        "In four-channel output the game gets its effect sends as they are. A PSP gives them so at effect volume 0; what it",
        "does above that is not measured. The first request there with an active effect type, wet output on and a positive wet volume",
        "on either side logs `SAS_REVERB_UNMODELED` once per process",
        "([#3413](https://github.com/Jstar269/nakagawa-recomp/issues/3413)).",
        "",
        "VFPU forms are reported by word pattern, because a census form is not a word range. For each",
        "`unverified` form the ledger derives the `(mask, match)` word patterns in `src/rt/hle_evidence.h`:",
        "a bit is in the mask only if flipping it changes the form under the production decoder probe, and",
        "random words inside each pattern are classified again and must stay unverified. The patterns are",
        "evidence about the words tested, not a proof over every word. Each pattern is shown in the log as",
        "its opcode's mnemonic and the census form ids, for example `lv.s [vfpu-32-c8000000-...]`. Under",
        "`--lle-cpu` the interpreter floor logs",
        "`VFPU: unverified: first use of <forms> (word 0x<word>) at 0x<pc>: no recorded evidence` once per",
        "pattern when it executes a matching VFPU load or store (primary opcodes 0x32, 0x35, 0x36, 0x3a,",
        "0x3d, 0x3e); the patterns for opcodes 0x34 and 0x3f are not memory operations, so only the",
        "translated-code line below can name them. For translated code the build lists, for each pattern,",
        "the lowest-addressed word it translated, and the generated start-up code makes the runtime print",
        "`VFPU: unverified: translated code uses <forms> (word 0x<word>) at 0x<pc>: no recorded evidence`",
        "once per pattern; no check runs on the hot path. Both lines only log. A title that translates one of",
        "these forms gets one extra `sr_vfpu_report_unverified_uses` call in its generated start-up code;",
        "a title that translates none has generated code unchanged.",
        "",
        "## HLE NIDs",
        "",
        "| NID | Name | Subsystem | Class | Basis |",
        "| --- | --- | --- | --- | --- |",
    ]
    for r in ledger["hle"]:
        basis = r["basis"] + ("; unlinked hardware note" if r["unlinked_hardware_note"] else "")
        out.append(f"| `{r['nid']}` | `{r['name']}` | {r['subsystem'] or '-'} | `{r['class']}` | {_cell(basis)} |")
    out += [
        "",
        "## Offline infrastructure (#4323)",
        "",
        "WLAN is on with no access point connected. No call opens a host connection.",
        "These are public import names. The private Elite Squadron menu route still needs two tries.",
        "The sources below apply only to the cases they cover. They do not change the evidence classes above.",
        "",
        "| Import | Sources | Limits |",
        "| --- | --- | --- |",
    ]
    for row in sorted(ledger["hle"], key=lambda r: r["name"]):
        name = row["name"]
        if name.startswith(("sceNet", "sceHttp", "sceSsl", "sceWlan")) and not name.startswith("sceNetAdhoc"):
            handler = row["handler"]
            sources = " ".join(meta.HANDLER_EVIDENCE.get(handler, []))
            limit = meta.HANDLER_LIMITATIONS.get(handler) or meta.HANDLER_METADATA[handler]["description"]
            out.append(f"| `{name}` | {_cell(sources) or '-'} | {_cell(limit)} |")
    out += ["", "| Import | Why it stops by name |", "| --- | --- |"]
    out += [f"| `{name}` | {reason} |" for name, reason in sorted(meta.OFFLINE_STOPS.items())]
    out += [
        "",
        "## VFPU forms",
        "",
        "| Form | Opcode | Word | Size | Disposition | Class | Basis |",
        "| --- | --- | --- | --- | --- | --- | --- |",
    ]
    for r in ledger["vfpu"]:
        size = "-" if r["vector_size"] is None else str(r["vector_size"])
        out.append(
            f"| `{r['form_id']}` | `{r['opcode']}` | `{r['canonical_word']}` | {size} | "
            f"`{r['disposition']}` | `{r['class']}` | {_cell(r['basis'])} |"
        )
    return "\n".join(out) + "\n"


# What a run log shows for a pattern: the mnemonic of its primary opcode, then the census form ids.
# The two opcode groups that are not memory operations have no single mnemonic.
VFPU_OPCODE_NAMES = {
    0x32: "lv.s",
    0x35: "lvl.q/lvr.q",
    0x36: "lv.q",
    0x3A: "sv.s",
    0x3D: "svl.q/svr.q",
    0x3E: "sv.q",
}


def _vfpu_pattern_label(pattern: dict) -> str:
    opcode = (int(pattern["match"]) >> 26) & 0x3F
    name = VFPU_OPCODE_NAMES.get(opcode, f"VFPU opcode 0x{opcode:02x}")
    return f"{name} [{' '.join(pattern['forms'])}]"


def render_header(ledger: dict) -> str:
    nids = sorted(int(r["nid"], 16) for r in ledger["hle"] if r["class"] == "unverified")
    masks = ledger["vfpu_unverified_masks"]
    out = [
        "// SPDX-License-Identifier: GPL-3.0-or-later",
        "// Copyright (C) 2026 the Nakagawa Recomp authors",
        "",
        "/* Registered HLE NIDs and VFPU instruction forms whose evidence class is `unverified`",
        " * (docs/HLE_COVERAGE.md). Generated by tools/verification_ledger.py; do not edit.",
        f" * Regenerate with {FIX_COMMAND}.",
        " * sr_syscall logs the first call of each NID; sr_vfpu_note_unverified (src/rt/guest_interp.c) logs",
        " * the first use of each VFPU load or store form the interpreter floor runs, and",
        " * sr_vfpu_report_unverified_uses names the forms codegen translated; tools/codegen.py reads the",
        " * VFPU table to list a title's forms.",
        " * A source defines SR_EVIDENCE_NO_NIDS or SR_EVIDENCE_NO_VFPU before including to leave one out. */",
        "#ifndef SR_HLE_EVIDENCE_H",
        "#define SR_HLE_EVIDENCE_H",
        "#include <stdint.h>",
        "",
        "#ifndef SR_EVIDENCE_NO_NIDS",
        f"#define SR_HLE_UNVERIFIED_NID_COUNT {len(nids)}u",
        "/* Sorted ascending for binary search. */",
        f"static const uint32_t sr_hle_unverified_nids[{max(len(nids), 1)}] = {{",
    ]
    out += [f"    0x{n:08x}u," for n in nids] or ["    0u, /* empty: SR_HLE_UNVERIFIED_NID_COUNT is 0 */"]
    out += [
        "};",
        "#endif",
        "",
        "#ifndef SR_EVIDENCE_NO_VFPU",
        "/* A word is in a form when (word & mask) == match. `forms` lists the ledger rows' form ids. */",
        "typedef struct { uint32_t mask; uint32_t match; const char *forms; } SrVfpuUnverifiedForm;",
        f"#define SR_VFPU_UNVERIFIED_FORM_COUNT {len(masks)}u",
        f"static const SrVfpuUnverifiedForm sr_vfpu_unverified_forms[{max(len(masks), 1)}] = {{",
    ]
    out += [
        f'    {{ 0x{m["mask"]:08x}u, 0x{m["match"]:08x}u, "{_vfpu_pattern_label(m)}" }},' for m in masks
    ] or ['    { 0u, 0u, "" }, /* empty: SR_VFPU_UNVERIFIED_FORM_COUNT is 0 */']
    out += ["};", "#endif", "", "#endif", ""]
    return "\n".join(out)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--out", type=Path, default=DOC, help="Markdown ledger path")
    parser.add_argument("--header", type=Path, default=HEADER, help="generated runtime header path")
    parser.add_argument("--json", type=Path, default=None, help="also write the ledger as JSON")
    args = parser.parse_args(argv)
    try:
        ledger = build_ledger()
    except (LedgerError, hle_manifest.ManifestError, OSError) as error:
        print(f"verification_ledger: {error}", file=sys.stderr)
        return 1
    except RuntimeError as error:  # vfpu_coverage_report.CensusError and friends
        print(f"verification_ledger: VFPU census: {error}", file=sys.stderr)
        return 1
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(render_markdown(ledger), encoding="utf-8", newline="\n")
    args.header.parent.mkdir(parents=True, exist_ok=True)
    args.header.write_text(render_header(ledger), encoding="utf-8", newline="\n")
    if args.json is not None:
        args.json.write_text(json.dumps(ledger, indent=2, sort_keys=True) + "\n", encoding="utf-8", newline="\n")
    hle = ", ".join(f"{k}={v}" for k, v in ledger["summary"]["hle"].items())
    vfpu = ", ".join(f"{k}={v}" for k, v in ledger["summary"]["vfpu"].items())
    print(f"verification_ledger: HLE {hle}; VFPU {vfpu} -> {args.out}, {args.header}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
