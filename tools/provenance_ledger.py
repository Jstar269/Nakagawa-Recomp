#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2025-2026 the psp-recomp authors
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Build and validate the explicit public provenance ledger.

The publication policy answers *whether* a path may be considered.  This
ledger answers *what evidence supports* that consideration.  Every included
tracked path is expanded to an individual record with a content hash; a new
path therefore cannot become publishable merely by editing the policy and
refreshing ``PUBLIC_EXPORT.json``.

The ledger is evidence, not an authorization source.  Publication gates should
load a trusted copy supplied by the release process and compare the candidate's
ledger blob to it before using its records.

Classification is fail-closed:

* a path-specific record in the detailed development ledger is the only way an
  implementation-bearing path is attested (``project_authored_attested``,
  ``upstream_derived``, ``generated_from_public_source``, or ``unresolved``);
* wildcard records such as ``tools/*`` are never expanded, so adding a new tool
  cannot inherit an old blanket authorship attestation without its own record;
* documentation, configuration, public factual metadata, and non-executable
  synthetic fixtures keep narrow deterministic classifications; executable
  paths may keep one only while their trusted bytes and claim are frozen, and
  require an exact record before their bytes change;
* any other path -- in particular an unrecorded implementation path under
  ``src/``, ``tools/``, or another implementation tree -- resolves to ``unresolved``, and the
  generator refuses to write release evidence while any included path is
  unresolved.

``--check`` validates the checked-in ledger structurally (coverage, resolution,
content hashes) and cannot authenticate attestation claims by itself: without
the detailed development ledger it states that attestations are unverified.
Only the release flow asserts attestation -- either by regenerating the ledger
from the detailed ledger or by supplying an externally trusted copy.

The detailed development ledger may stay outside the public tree and is never
synthesized when absent.

Two mutually exclusive workflows mutate this evidence:

* ``refresh-reviewed`` refreshes the content hash of an *existing* trusted
  public path whose authority (exact record or deterministic class) is
  already established.  It refuses any path that is not already in the
  trusted tree;
* ``refresh-reviewed`` additionally accepts an *independently blessed
  candidate policy* (``--trusted-candidate-policy``) paired with a
  ``--policy-delta-authority`` document that binds the exact semantic delta
  (include/exclude path-list changes only in V1) against the baseline
  policy.  The trusted baseline is always validated under the baseline
  trusted policy; the candidate output is validated under the blessed
  candidate policy, and the policy ledger entry and ``PUBLIC_EXPORT.json``
  are regenerated from the blessed bytes.  Neither the candidate tree nor
  the candidate's own ledger can authorize the delta: the blessed file and
  its authority are external inputs selected by the independent executor;
* ``admit-new-reviewed`` establishes the initial trusted authority for a
  *genuinely new* exact path.  It refuses any path that is already in the
  trusted tree (that is a refresh), refuses mixed batches, and requires an
  external *admission authority* document -- never candidate-authored -- that
  independently names the exact path and the exact SHA-256 of the bytes an
  independent reviewer approved.  Candidate bytes therefore can never create
  their own authority: policy include, ledger entry, and export are all
  mechanical outputs derived from the external trusted policy, the external
  admission authority, and the external trusted ledger.  A duplicate
  ``reviewed_blobs`` approval is optional; ``--require-reviewed-blobs`` keeps
  the former higher-assurance admission policy available when explicitly
  requested.

All mutations write their generated control files (publication policy where
applicable, provenance ledger, export) through one transactional helper: every
output is computed and validated first, staged next to its target, promoted
only after all stages succeed, and rolled back if any promotion fails, so the
candidate worktree ends in either the complete old state or the complete new
state -- never a hybrid.
"""

from __future__ import annotations

import argparse
import ast
import functools
import hashlib
import json
import os
import re
from pathlib import Path, PurePosixPath
import subprocess
import sys
import tempfile
import unicodedata
from dataclasses import dataclass
from typing import Any

try:
    from .nk_core.git_isolation import isolated_git_env
    from .public_export import build_control_document as _build_control_document
    from .public_export import build_document as _build_export_document
    from .public_export import index_files as _index_files
    from .public_export import write_document as _write_json_document
    from .publication_policy import load_policy as _load_publication_policy
except ImportError:
    from nk_core.git_isolation import isolated_git_env  # type: ignore[no-redef]
    from public_export import build_control_document as _build_control_document  # type: ignore[no-redef]
    from public_export import build_document as _build_export_document  # type: ignore[no-redef]
    from public_export import index_files as _index_files  # type: ignore[no-redef]
    from public_export import write_document as _write_json_document  # type: ignore[no-redef]
    from publication_policy import load_policy as _load_publication_policy  # type: ignore[no-redef]

ROOT = Path(__file__).resolve().parent.parent
POLICY_PATH = ROOT / "assets" / "public_source_profile.json"
IMPLEMENTATION_LEDGER = ROOT / "docs" / "provenance" / "IMPLEMENTATION_PROVENANCE.json"
DEFAULT_OUTPUT = ROOT / "assets" / "public_provenance_ledger.json"

# The refresh command is deliberately narrower than the public ledger schema.
# These are the only classes that can describe implementation-bearing content;
# configuration, documentation, fixtures, and unresolved paths must use their
# own deterministic or human-review workflow.
REFRESHABLE_CLASSES = frozenset({
    "project_authored_attested",
    "upstream_derived",
    "generated_from_public_source",
})
# Existing public documentation, configuration, metadata, and non-executable
# synthetic fixture paths can be refreshed mechanically when their trusted
# baseline already carries the same deterministic class. Executable paths in
# this set retain it only while their trusted bytes remain frozen; changing
# their bytes requires an exact detailed-ledger record.
DETERMINISTIC_REFRESH_CLASSES = frozenset({
    "synthetic_fixture",
    "public_factual_metadata",
    "reviewed_configuration",
    "reviewed_documentation",
    "reviewed_other",
})
REFRESH_CONTROL_PATHS = frozenset({
    "assets/public_provenance_ledger.json",
    "PUBLIC_EXPORT.json",
    "assets/public_source_profile.json",
    "assets/release_manifest.json",
})

ALLOWED_CLASSES = frozenset({
    "project_authored_attested",
    "upstream_derived",
    "generated_from_public_source",
    "synthetic_fixture",
    "public_factual_metadata",
    "reviewed_configuration",
    "reviewed_documentation",
    "reviewed_other",
    "unresolved",
})

#: External policy-delta authority schema (``--policy-delta-authority``).
POLICY_DELTA_KIND = "policy-delta-authority"
POLICY_DELTA_SCHEMA_VERSION = 1
#: V2 is V1 plus rule changes, each bound to the exact before and after value
#: of its field. A path-only delta keeps using V1.
POLICY_DELTA_RULE_SCHEMA_VERSION = 2

#: Deterministic handling is reserved for data/documentation/config material
#: that a path rule alone can certify.  The surfaces below are executable,
#: test, build, or security-sensitive tooling even when a filename/directory
#: heuristic would label them configuration, fixtures, or documentation; adding
#: or changing one of these surfaces requires implementation-grade authority
#: (an exact trusted detailed record), never a deterministic class.
#: ``is_implementation_path`` already covers
#: ``src/``/``tools/`` and source/script suffixes; these rules close the
#: remaining classifier escapes (executable scripts under ``docs/`` or
#: ``tests/fixtures/``, CI workflow/action YAML, Make/CMake/build fragments,
#: pre-commit surfaces, Windows batch files).
HARDENED_ADMISSION_PREFIXES = (".github/workflows/", ".github/actions/", ".pre-commit/")
HARDENED_ADMISSION_NAMES = frozenset({
    "Makefile", "CMakeLists.txt", "meson.build",
    ".pre-commit-config.yaml", ".pre-commit-config.yml",
})
#: Besides batch and build fragments, the source languages ``is_implementation_path`` does not
#: name: Java/Kotlin and Gradle build scripts, assembly, GPU shaders, and the installer script
#: and Windows resource script the build compiles.  The suffix is compared lower-cased, so
#: ``.s`` covers the preprocessed ``.S`` form too: PSP probe assembly under ``tests/fixtures/``
#: is assembled and run, so a change to it needs an exact trusted record like any source.
HARDENED_ADMISSION_SUFFIXES = frozenset({
    ".cmd", ".bat", ".cmake", ".mk",
    ".java", ".kt", ".kts", ".gradle",
    ".s", ".asm",
    ".glsl", ".comp", ".vert", ".frag", ".hlsl",
    ".iss", ".rc",
})


def _admission_requires_implementation(path: str) -> bool:
    """True when adding or changing a path needs implementation-grade authority.

    Executable tests/tools, source/script files, CI workflows and actions,
    build and packaging fragments, and pre-commit hook/config surfaces must
    never use a deterministic class merely because their path looks like
    documentation, configuration, or a synthetic fixture.
    """
    if is_implementation_path(path):
        return True
    if path.startswith(HARDENED_ADMISSION_PREFIXES):
        return True
    name = PurePosixPath(path).name
    if name in HARDENED_ADMISSION_NAMES:
        return True
    return PurePosixPath(path).suffix.lower() in HARDENED_ADMISSION_SUFFIXES


# ---------------------------------------------------------------------------
# The test-file class rule (owner decision 2026-11-28, #3231)
# ---------------------------------------------------------------------------
#
# A new project Python test needs no exact record in the private detailed
# ledger, no admission and no policy-delta entry when this rule admits it. The
# rule is trusted code: the hosted attestation runs the default branch's copy of
# it, so a pull request cannot change the rule it is judged by. It reads the
# path, the candidate's bytes and the rest of the candidate tree, and every
# condition below can only withhold the rule: no byte a candidate writes grants
# anything. A path the rule does not admit takes the per-path route unchanged,
# and an exact trusted record, when one exists, still decides the path's claim.
# The attestation applies the rule at every head to every unrecorded path of
# the rule's shape, not only when the file's own bytes change, because another
# file can start to use it later.
#
# What it establishes, and only that: the file is a unittest module (its
# module-level code is imports, assignments, definitions, the ``sys.path``
# set-up tests use and a ``unittest.main()`` entry point), it carries the
# project's own header and no other notice or origin wording, and no file other
# than a test, a document or the provenance controls names its module. Its
# screen for encoded data refuses the long-run shapes listed below and a
# per-file budget of short ones; it is a screen for honest disclosure, not a
# proof that no data is hidden, and the docs say what it cannot see. Native
# tests, test data under ``tests/fixtures/``, headers, helpers and harnesses
# keep the per-path route: a native test is linked by build files whose test
# and product targets this rule cannot tell apart.

#: The paths the rule can cover: ``tools/test_<name>.py`` (lower-case words joined by single ``_``).
TEST_RULE_PATHS = (re.compile(r"tools/test_[a-z0-9]+(?:_[a-z0-9]+)*\.py"),)
#: A larger test is admitted per path, where a reviewer looks at its bytes once.
TEST_RULE_MAX_BYTES = 1 << 20
#: The names ``tools/policy_sync.py --apply`` never adds on its own (fonts, binary formats,
#: PGF/PGD, keys and secrets, oracle and private-input names) take the per-path route.
TEST_RULE_HIGH_RISK_NAMES = (
    re.compile(r"(?:^|/)font/", re.IGNORECASE),
    re.compile(r"\.(?:pgf|ttf|otf|bin|dat|prx|elf|iso|cso|pbp|psar|sfo|gim|vag|pmf|at3)$", re.IGNORECASE),
    re.compile(r"pg[df]", re.IGNORECASE),
    re.compile(r"(?:key|vkey|kirk|amctrl|secret|token)", re.IGNORECASE),
    re.compile(r"(?:oracle|memstick|original_game|place_game_here)", re.IGNORECASE),
)
#: The project's own header, exactly: an optional shebang, the licence line, the copyright line.
_TEST_RULE_HEADER = re.compile(
    r"(?:#!/usr/bin/env python3\n)?"
    r"# SPDX-License-Identifier: GPL-3\.0-or-later\n"
    r"# Copyright \(C\) 20[0-9][0-9](?:-20[0-9][0-9])? the Nakagawa Recomp authors\n"
)
#: Words between which a comment may break a phrase: whitespace and comment markers.
_SEP = r"[\s#/*'\"]+"
#: After the header: a second licence or copyright notice, licence wording or a licence name,
#: an author line, or wording that says the text came from elsewhere.
_TEST_RULE_NOTICE = re.compile(
    r"(?i:spdx-license-identifier|copyright|©|\(c\)\s*[0-9]{4}"
    r"|permission" + _SEP + r"is" + _SEP + r"hereby" + _SEP + r"granted"
    r"|licen[cs]ed" + _SEP + r"under|all" + _SEP + r"rights" + _SEP + r"reserved"
    r"|without" + _SEP + r"(?:any" + _SEP + r")?warranty|redistribution" + _SEP + r"and" + _SEP + r"use"
    r"|\bauthor(?:s|ed)?\s*:"
    r"|\b(?:ported|translated|adapted|copied|lifted)" + _SEP + r"(?:\w+" + _SEP + r")?from\b"
    r"|\b(?:a" + _SEP + r")?port" + _SEP + r"of\b)"
    r"|\(C\)\s"
    r"|\b(?:MIT|BSD|ISC|Apache|Mozilla|MPL|GPL|LGPL|AGPL|CC-BY|CC0|Unlicense|Zlib|WTFPL)"
    r"(?:[ -]?(?i:licen[cs]e)|-?[0-9])"
    r"|(?i:(?:\b(?:based" + _SEP + r"on|derived" + _SEP + r"from|taken" + _SEP + r"from|imported" + _SEP
    + r"from|borrowed" + _SEP + r"from|courtesy" + _SEP + r"of)))" + _SEP + r"[A-Z]"
    # The same wording, any case, before the name of a project tests are commonly taken from.
    r"|(?i:(?:\b(?:based" + _SEP + r"on|from|same" + _SEP + r"(?:cases|tests|vectors|values|checks)" + _SEP
    + r"as|port(?:ed)?" + _SEP + r"(?:of|from)|courtesy" + _SEP + r"of)" + _SEP + r"(?:the" + _SEP + r")?"
    r"(?:ppsspp|jpcsp|uofw|pspsdk|pspdev|ffmpeg|mame|rpcs3|dolphin|libretro|psplink)\b))"
    r"|@author\b|\b[Ww]ritten" + _SEP + r"by" + _SEP + r"[A-Z]|(?i:(?:\boriginal\s*:\s*https?://))"
    r"|(?i:(?:\(c\)\s+[a-z]))"
)
#: Encoded data the screen refuses outright: a long run of a base64 or hex alphabet, a long run
#: of character escapes, a long list of numbers, or a long token with no whitespace in it.
_TEST_RULE_ALPHABET_RUN = re.compile(r"[A-Za-z0-9+/=]{24,}")
_TEST_RULE_ESCAPE_RUN = re.compile(r"(?:\\(?:x[0-9a-fA-F]{2}|[0-7]{3}|u[0-9a-fA-F]{4}|U[0-9a-fA-F]{8})){8,}")
_TEST_RULE_NUMBER = re.compile(r"(?<![\w.])(?:0[xX][0-9a-fA-F]+|[0-9]+)[uUlL]*\s*,")
_TEST_RULE_LIST_GAP = re.compile(r"\s*(?:#[^\n]*\n\s*)*")
_TEST_RULE_LONG_TOKEN = re.compile(r"\S{400,}")
#: One run longer than these is refused; so is a file whose runs of at least the minimum
#: lengths above add up to more than ``TEST_RULE_DATA_BUDGET`` characters (or list items).
TEST_RULE_ALPHABET_RUN_MAX = 200
TEST_RULE_ESCAPE_RUN_MAX = 128
TEST_RULE_LIST_RUN_MAX = 256
TEST_RULE_LIST_RUN_MIN = 16
#: A run of letters alone this long counts against the budget too (the project's tests keep
#: under 900 characters of such runs in a file).
TEST_RULE_LETTER_RUN_MIN = 32
TEST_RULE_DATA_BUDGET = 8192
#: A character a reader cannot see or that changes how text displays: controls (other than tab
#: and newline), format characters such as bidi overrides and zero-width spaces, private-use,
#: surrogate and unassigned code points.
_TEST_RULE_HIDDEN_CATEGORIES = frozenset({"Cc", "Cf", "Co", "Cs", "Cn"})
#: Files that may name a covered test's module without making it implementation: documents
#: (Markdown and reStructuredText anywhere, plain text only under docs/, never a build file such
#: as CMakeLists.txt) and the provenance controls, which only describe it, and the CI shard weights.
_TEST_RULE_NAMING_EXEMPT_SUFFIXES = (".md", ".rst")
_TEST_RULE_NAMING_EXEMPT_TEXT_PREFIX = "docs/"
_TEST_RULE_NAMING_EXEMPT_PATHS = frozenset({
    "assets/public_source_profile.json",
    "assets/public_provenance_ledger.json",
    "PUBLIC_EXPORT.json",
    "tools/ci_test_weights.json",
})
#: Module-level calls a test may make outside a definition: putting a directory on ``sys.path``.
_TEST_RULE_MODULE_CALLS = frozenset({("sys", "path", "insert"), ("sys", "path", "append")})
#: Calls code that runs at import time may not make: a function the module itself defines, a
#: lambda, and builtins or library calls that print, run code, reach a name indirectly or
#: leave the process. This is a list of known shapes, not a proof (docs, "What it cannot see").
_TEST_RULE_IMPORT_TIME_BUILTINS = frozenset({
    "print", "exec", "eval", "compile", "__import__", "input", "breakpoint", "exit", "quit",
    "getattr", "setattr", "delattr", "globals", "vars", "locals",
})
_TEST_RULE_IMPORT_TIME_MODULES = frozenset({"subprocess", "runpy", "pty", "code"})
_TEST_RULE_IMPORT_TIME_CALLS = frozenset({
    ("os", "system"), ("os", "popen"), ("os", "execv"), ("os", "execvp"), ("os", "spawnv"),
    ("sys", "exit"), ("unittest", "main"),
})
#: The unittest base classes a test case derives from.
_TEST_RULE_CASE_BASES = frozenset({"TestCase", "IsolatedAsyncioTestCase"})
#: The public evidence of a path the rule admitted (no path-specific record exists).
TEST_RULE_EVIDENCE = {
    "source": "test-file class rule",
    "statement": (
        "no path-specific record; the trusted test-file class rule admitted this file at the attested head: "
        "a unittest module under the project's own GPL-3.0-or-later header, with no further notice or "
        "origin wording, none of the encoded-data shapes the rule screens for, and no file other than a "
        "test or a document naming its module"
    ),
}


def is_rule_test_path(path: str) -> bool:
    """True when ``path`` has a shape the test-file class rule can cover (its bytes still decide)."""
    return (
        any(pattern.fullmatch(path) for pattern in TEST_RULE_PATHS)
        and not any(pattern.search(path) for pattern in TEST_RULE_HIGH_RISK_NAMES)
    )


def _dotted(node: ast.expr) -> tuple[str, ...] | None:
    """``a.b.c`` as ``("a", "b", "c")``, or ``None`` for any other expression."""
    parts: list[str] = []
    while isinstance(node, ast.Attribute):
        parts.append(node.attr)
        node = node.value
    if not isinstance(node, ast.Name):
        return None
    parts.append(node.id)
    return tuple(reversed(parts))


def _is_main_guard(test: ast.expr) -> bool:
    """``__name__ == "__main__"``, in either operand order."""
    if not (isinstance(test, ast.Compare) and len(test.ops) == 1 and isinstance(test.ops[0], ast.Eq)):
        return False
    pair = (test.left, test.comparators[0])
    return any(
        isinstance(name, ast.Name) and name.id == "__name__"
        and isinstance(value, ast.Constant) and value.value == "__main__"
        for name, value in (pair, pair[::-1])
    )


def _python_test_structure_refusal(text: str) -> str | None:
    """Why a Python file is not a plain unittest module, or ``None`` when it is one.

    It parses the file and runs nothing. The module's top level holds only a docstring,
    imports, assignments to plain names, function and class definitions, ``sys.path``
    set-up, ``try`` blocks of imports and a ``__name__ == "__main__"`` block that only calls
    ``unittest.main()``. ``unittest`` (or ``TestCase``) is bound by its import alone and never
    rebound, and a class derived from ``unittest.TestCase`` (directly or through classes the
    module defines) has a ``test`` method.
    """
    try:
        tree = ast.parse(text)
    except (SyntaxError, ValueError, RecursionError, MemoryError):
        return "the file does not parse as Python"

    unittest_names: set[str] = set()
    case_names: set[str] = set()
    for node in ast.walk(tree):
        if isinstance(node, ast.Import):
            for alias in node.names:
                if alias.asname == "unittest" and alias.name != "unittest":
                    return "the file binds the name unittest to something other than the unittest module"
                if alias.asname is None and alias.name.split(".")[0] == "unittest" or alias.name == "unittest":
                    unittest_names.add("unittest")
        elif isinstance(node, ast.ImportFrom):
            for alias in node.names:
                bound = alias.asname or alias.name
                if bound in ("unittest", *_TEST_RULE_CASE_BASES) and not (
                    node.module == "unittest" and node.level == 0 and alias.asname is None
                    and alias.name in _TEST_RULE_CASE_BASES
                ):
                    return f"the file binds {bound} to something other than unittest's own"
                if node.module == "unittest" and node.level == 0 and alias.name in _TEST_RULE_CASE_BASES:
                    case_names.add(bound)
        elif isinstance(node, (ast.Name, ast.Attribute)) and isinstance(node.ctx, (ast.Store, ast.Del)):
            dotted = _dotted(node)
            if dotted and dotted[0] in ("unittest", *_TEST_RULE_CASE_BASES, "__name__"):
                return f"the file assigns to {'.'.join(dotted)}"
        elif isinstance(node, (ast.Global, ast.Nonlocal)) and {"unittest", "__name__"} & set(node.names):
            return "the file rebinds unittest or __name__"
        elif isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef)) and node.name in (
            "unittest", *_TEST_RULE_CASE_BASES,
        ):
            return f"the file defines its own {node.name}"
        elif isinstance(node, ast.arg) and node.arg in ("unittest", *_TEST_RULE_CASE_BASES):
            return f"the file binds {node.arg} as a parameter"

    module_functions = {
        node.name for node in tree.body if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef))
    }
    # A module-level name bound to one of those, a listed builtin or a lambda is an alias of it.
    changed_aliases = True
    while changed_aliases:
        changed_aliases = False
        for node in tree.body:
            if isinstance(node, ast.Assign) and (
                isinstance(node.value, ast.Lambda) or (isinstance(node.value, ast.Name) and (
                    node.value.id in module_functions or node.value.id in _TEST_RULE_IMPORT_TIME_BUILTINS
                ))
            ):
                for target in node.targets:
                    if isinstance(target, ast.Name) and target.id not in module_functions:
                        module_functions.add(target.id)
                        changed_aliases = True

    def import_time_call_refusal(value: ast.AST, local_functions: frozenset[str] = frozenset()) -> str | None:
        for inner in ast.walk(value):
            if not isinstance(inner, ast.Call):
                continue
            dotted = _dotted(inner.func)
            if isinstance(inner.func, ast.Lambda) or (dotted is not None and len(dotted) == 1 and (
                dotted[0] in module_functions or dotted[0] in local_functions
                or dotted[0] in _TEST_RULE_IMPORT_TIME_BUILTINS
            )) or (dotted is not None and (
                dotted[0] in _TEST_RULE_IMPORT_TIME_MODULES or dotted[:2] in _TEST_RULE_IMPORT_TIME_CALLS
            )):
                return (
                    "the module calls a function it defines, a lambda, or a call that prints, runs code or "
                    "exits, at import time"
                )
        return None

    def is_sys_path_guard(node: ast.If) -> bool:
        test = node.test
        return (
            import_time_call_refusal(test) is None
            and isinstance(test, ast.Compare) and len(test.ops) == 1 and isinstance(test.ops[0], ast.NotIn)
            and _dotted(test.comparators[0]) == ("sys", "path")
            and all(
                isinstance(inner, ast.Expr) and isinstance(inner.value, ast.Call)
                and _dotted(inner.value.func) in _TEST_RULE_MODULE_CALLS
                for inner in node.body
            )
        )

    def applied(decorator: ast.expr) -> ast.Call:
        # A decorator is called with what it decorates, so its own expression is a callee.
        return ast.Call(func=decorator, args=[], keywords=[])

    def definition_refusal(
        node: ast.FunctionDef | ast.AsyncFunctionDef, local_functions: frozenset[str] = frozenset(),
    ) -> str | None:
        # A definition runs its decorators, default values and annotations when it is made.
        arguments = node.args
        evaluated: list[ast.AST] = [*map(applied, node.decorator_list), *arguments.defaults]
        evaluated += [default for default in arguments.kw_defaults if default is not None]
        evaluated += [
            argument.annotation
            for argument in (*arguments.posonlyargs, *arguments.args, *arguments.kwonlyargs,
                             arguments.vararg, arguments.kwarg)
            if argument is not None and argument.annotation is not None
        ]
        if node.returns is not None:
            evaluated.append(node.returns)
        for part in evaluated:
            refusal = import_time_call_refusal(part, local_functions)
            if refusal is not None:
                return refusal
        return None

    def class_refusal(node: ast.ClassDef) -> str | None:
        # A class statement runs its decorators, bases, keywords and whole body when it is made.
        # A metaclass is called with the class it makes, so it is a callee as a decorator is.
        keywords = [applied(keyword.value) if keyword.arg == "metaclass" else keyword.value for keyword in node.keywords]
        for part in (*map(applied, node.decorator_list), *node.bases, *keywords):
            refusal = import_time_call_refusal(part)
            if refusal is not None:
                return refusal
        local_functions = frozenset(
            item.name for item in node.body if isinstance(item, (ast.FunctionDef, ast.AsyncFunctionDef))
        )
        for position, item in enumerate(node.body):
            if isinstance(item, (ast.FunctionDef, ast.AsyncFunctionDef)):
                refusal = definition_refusal(item, local_functions)
            elif isinstance(item, ast.ClassDef):
                refusal = class_refusal(item)
            elif isinstance(item, ast.Pass) or (
                position == 0 and isinstance(item, ast.Expr) and isinstance(item.value, ast.Constant)
                and isinstance(item.value.value, str)
            ):
                refusal = None
            elif isinstance(item, (ast.Assign, ast.AnnAssign)):
                targets = item.targets if isinstance(item, ast.Assign) else [item.target]
                if not all(isinstance(element, ast.Name) for target in targets
                           for element in (target.elts if isinstance(target, ast.Tuple) else [target])):
                    refusal = "a class body assigns to something other than a plain name"
                elif item.value is not None:
                    refusal = import_time_call_refusal(item.value, local_functions)
                else:
                    refusal = None
            else:
                refusal = f"a class body runs a {type(item).__name__} statement at import time"
            if refusal is not None:
                return refusal
        return None

    def statement_refusal(node: ast.stmt, index: int) -> str | None:
        if isinstance(node, ast.ImportFrom) and any(alias.name == "*" for alias in node.names):
            return "the module imports * from another module (the names it binds cannot be read)"
        if isinstance(node, (ast.Import, ast.ImportFrom)):
            return None
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)):
            return definition_refusal(node)
        if isinstance(node, ast.ClassDef):
            return class_refusal(node)
        if isinstance(node, ast.Expr):
            if index == 0 and isinstance(node.value, ast.Constant) and isinstance(node.value.value, str):
                return None
            if isinstance(node.value, ast.Call) and _dotted(node.value.func) in _TEST_RULE_MODULE_CALLS:
                return import_time_call_refusal(ast.Tuple(
                    elts=[*node.value.args, *(keyword.value for keyword in node.value.keywords)], ctx=ast.Load(),
                ))
            return "the module runs a statement at import time (only definitions, imports and sys.path set-up may)"
        if isinstance(node, (ast.Assign, ast.AnnAssign)):
            targets = node.targets if isinstance(node, ast.Assign) else [node.target]
            names = [element for target in targets
                     for element in (target.elts if isinstance(target, ast.Tuple) else [target])]
            if not all(isinstance(name, ast.Name) for name in names):
                return "the module assigns to something other than a plain name at import time"
            return import_time_call_refusal(node.value) if node.value is not None else None
        if isinstance(node, ast.Try) and not getattr(node, "finalbody", None):
            for block in (node.body, node.orelse, *(handler.body for handler in node.handlers)):
                for inner in block:
                    if not isinstance(inner, (ast.Import, ast.ImportFrom, ast.Assign, ast.AnnAssign, ast.Pass)):
                        return "a module-level try block does more than import"
                    if isinstance(inner, (ast.Assign, ast.AnnAssign)) and statement_refusal(inner, 1) is not None:
                        return "a module-level try block does more than import"
            return None
        if isinstance(node, ast.If) and not node.orelse and is_sys_path_guard(node):
            return None
        if (
            isinstance(node, ast.If) and not node.orelse and isinstance(node.test, ast.Name)
            and node.test.id == "TYPE_CHECKING"
            and all(isinstance(inner, (ast.Import, ast.ImportFrom)) for inner in node.body)
        ):
            return None
        if isinstance(node, ast.If) and _is_main_guard(node.test):
            if node.orelse or not node.body:
                return "the file's script entry point does more than run unittest.main()"
            for inner in node.body:
                if not (
                    isinstance(inner, ast.Expr) and isinstance(inner.value, ast.Call)
                    and (_dotted(inner.value.func) == ("unittest", "main") and "unittest" in unittest_names)
                ):
                    return "the file's script entry point does more than run unittest.main()"
                arguments = [*inner.value.args, *(keyword.value for keyword in inner.value.keywords)]
                if import_time_call_refusal(ast.Tuple(elts=arguments, ctx=ast.Load())) is not None:
                    return "the file's script entry point does more than run unittest.main()"
            return None
        return f"the module runs a {type(node).__name__} statement at import time"

    for index, node in enumerate(tree.body):
        refusal = statement_refusal(node, index)
        if refusal is not None:
            return refusal

    classes = {node.name: node for node in tree.body if isinstance(node, ast.ClassDef)}
    cases: set[str] = set()
    changed = True
    while changed:
        changed = False
        for name, node in classes.items():
            if name in cases:
                continue
            for base in node.bases:
                dotted = _dotted(base)
                if (
                    (dotted is not None and len(dotted) == 2 and dotted[0] in unittest_names
                     and dotted[1] in _TEST_RULE_CASE_BASES)
                    or (dotted is not None and len(dotted) == 1 and (dotted[0] in case_names or dotted[0] in cases))
                ):
                    cases.add(name)
                    changed = True
                    break

    def has_test_method(name: str, seen: frozenset[str] = frozenset()) -> bool:
        node = classes[name]
        if any(isinstance(item, (ast.FunctionDef, ast.AsyncFunctionDef)) and item.name.startswith("test")
               for item in node.body):
            return True
        return any(
            isinstance(base, ast.Name) and base.id in cases and base.id not in seen
            and has_test_method(base.id, seen | {name})
            for base in node.bases
        )

    if not any(has_test_method(name) for name in cases):
        return "the file defines no unittest.TestCase subclass with a test method"
    return None


def _longest_runs(text: str) -> tuple[int, int, int, int]:
    """(longest alphabet run, longest escape run, longest number list, total data budget used).

    Every scan is linear in the file's length.
    """
    budget = 0
    alphabet = 0
    for match in _TEST_RULE_ALPHABET_RUN.finditer(text):
        run = match.end() - match.start()
        alphabet = max(alphabet, run)
        # Words and CamelCase names count against the longest run only; a run with a digit, a
        # "+" or a "/" in it, or a run of letters longer than a name, is encoded-looking and
        # counts against the budget too.
        if run >= TEST_RULE_LETTER_RUN_MIN or any(
            character.isdigit() or character in "+/" for character in match.group(0)
        ):
            budget += run
    escapes = 0
    for match in _TEST_RULE_ESCAPE_RUN.finditer(text):
        run = match.group(0).count("\\")
        escapes = max(escapes, run)
        budget += match.end() - match.start()
    longest_list = 0
    run = 0
    last_end = -1
    for match in _TEST_RULE_NUMBER.finditer(text):
        if last_end >= 0 and _TEST_RULE_LIST_GAP.fullmatch(text, last_end, match.start()):
            run += 1
        else:
            if run >= TEST_RULE_LIST_RUN_MIN:
                budget += run
            run = 1
        longest_list = max(longest_list, run)
        last_end = match.end()
    if run >= TEST_RULE_LIST_RUN_MIN:
        budget += run
    return alphabet, escapes, longest_list, budget


def _data_refusal(text: str) -> str | None:
    """Why the file's text looks like it carries encoded data, or ``None``."""
    alphabet, escapes, longest_list, budget = _longest_runs(text)
    if alphabet > TEST_RULE_ALPHABET_RUN_MAX:
        return f"the file has a base64 or hex run of {alphabet} characters"
    if escapes > TEST_RULE_ESCAPE_RUN_MAX:
        return f"the file has a run of {escapes} character escapes"
    if longest_list > TEST_RULE_LIST_RUN_MAX:
        return f"the file has a list of {longest_list} numbers"
    if budget > TEST_RULE_DATA_BUDGET:
        return f"the file's encoded-looking runs add up to {budget}, more than {TEST_RULE_DATA_BUDGET}"
    if _TEST_RULE_LONG_TOKEN.search(text) is not None:
        return "the file has a run of 400 or more characters with no whitespace"
    return None


#: One index for the last tree read, since the attestation asks about every covered test of a
#: tree; it is reused only while the tree holds exactly the same objects under the same paths.
_NAMING_INDEX: list[tuple[tuple[tuple[str, bytes], ...], dict[bytes, list[str]]]] = []
_NAMING_TOKEN = re.compile(rb"test_[a-z0-9_]+")
#: A backslash before a line break, as bytes (a line continuation in C, make and shell).
_SPLICE_CRLF = bytes((0x5C, 0x0D, 0x0A))
_SPLICE_LF = bytes((0x5C, 0x0A))


def _naming_exempt(path: str) -> bool:
    """True for a document or control that may name a covered test without using it."""
    if path in _TEST_RULE_NAMING_EXEMPT_PATHS or path.endswith(_TEST_RULE_NAMING_EXEMPT_SUFFIXES):
        return True
    return (
        path.startswith(_TEST_RULE_NAMING_EXEMPT_TEXT_PREFIX) and path.endswith(".txt")
        and PurePosixPath(path).name.lower() != "cmakelists.txt"
    )


def _naming_index(blobs: dict[str, bytes]) -> dict[bytes, list[str]]:
    """Each ``test_*`` word, mapped to the files outside tests, documents and controls naming it.

    Backslash-newline continuations are removed first, so a name a preprocessor or a shell
    would splice back together is still seen.
    """
    for cached_items, cached_index in _NAMING_INDEX:
        if len(cached_items) == len(blobs) and all(blobs.get(key) is value for key, value in cached_items):
            return cached_index
    index: dict[bytes, list[str]] = {}
    for other, data in blobs.items():
        if _naming_exempt(other) or any(shape.fullmatch(other) for shape in TEST_RULE_PATHS):
            continue
        # Case is folded (a case-insensitive file system opens tools/Test_Widget.py as the
        # covered file), and NUL bytes are dropped so UTF-16 or UTF-32 text is read as well.
        folded = data.lower()
        if b"\x00" in folded:
            folded = folded.replace(b"\x00", b"")
        if b"test_" not in folded:
            continue
        for token in set(_NAMING_TOKEN.findall(folded.replace(_SPLICE_CRLF, b"").replace(_SPLICE_LF, b""))):
            index.setdefault(token, []).append(other)
    _NAMING_INDEX[:] = [(tuple(blobs.items()), index)]
    return index


def _test_module_users(path: str, blobs: dict[str, bytes]) -> list[str]:
    """Files other than tests, documents and the controls that name the test module at ``path``.

    Any mention counts (an import in any form, a string naming the module or the file, a
    build or CI line running it): a file that names it can use it, and only a test or a
    document may. A name built at run time from pieces is not seen.
    """
    return sorted(_naming_index(blobs).get(PurePosixPath(path).stem.lower().encode(), []))


@functools.lru_cache(maxsize=512)
def _test_content_refusal(data: bytes) -> str | None:
    """Why a covered test's own bytes fail the rule, or ``None`` (size, text, header, notices,
    data and structure; the naming check needs the tree and is separate).

    The answer depends on the bytes alone, so it is kept: a generator that classifies the same
    tree many times parses each test once.
    """
    if len(data) > TEST_RULE_MAX_BYTES:
        return f"the file is larger than {TEST_RULE_MAX_BYTES} bytes"
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError:
        return "the file is not UTF-8 text"
    hidden = sorted(
        character for character in set(text)
        if character not in "\n\t" and (
            unicodedata.category(character) in _TEST_RULE_HIDDEN_CATEGORIES
            or (character != " " and unicodedata.category(character) == "Zs")
        )
    )
    if hidden:
        return f"the file holds a control, format or unassigned character, or an unusual space (U+{ord(hidden[0]):04X})"
    header = _TEST_RULE_HEADER.match(text)
    if header is None:
        return "the file does not open with the project's own SPDX GPL-3.0-or-later and copyright lines"
    notice = _TEST_RULE_NOTICE.search(text, header.end())
    if notice is not None:
        return f"the file carries a further notice, licence name or origin wording ({notice.group(0)!r})"
    data_refusal = _data_refusal(text)
    if data_refusal is not None:
        return data_refusal
    return _python_test_structure_refusal(text)


def rule_refusal_for_test_file(path: str, blobs: dict[str, bytes]) -> str | None:
    """Why the test-file class rule does not admit ``path`` as ``blobs`` carry it, or ``None`` when it does.

    ``blobs`` is the whole candidate tree (path to bytes): the rule also refuses a test that
    a file other than a test or a document names, since that file could make it
    implementation. Every refusal leaves the path on the per-path route.
    """
    if not any(pattern.fullmatch(path) for pattern in TEST_RULE_PATHS):
        return "the path is not tools/test_<name>.py"
    if any(pattern.search(path) for pattern in TEST_RULE_HIGH_RISK_NAMES):
        return "the name is one policy_sync.py --apply never adds on its own (font, binary, PGF/PGD, key, oracle)"
    data = blobs.get(path)
    if data is None:
        return "the candidate tree does not carry the file"
    content = _test_content_refusal(data)
    if content is not None:
        return content
    users = _test_module_users(path, blobs)
    if users:
        return f"{users[0]} names it, and only a test or a document may"
    return None


def rule_admits_test_file(path: str, blobs: dict[str, bytes]) -> bool:
    """True when the test-file class rule admits ``path`` with the bytes ``blobs`` carry."""
    return rule_refusal_for_test_file(path, blobs) is None


# ---------------------------------------------------------------------------
# The documentation class rule (owner decision 2026-11-30, #3275)
# ---------------------------------------------------------------------------
#
# A new project-authored documentation page needs no admission and no
# policy-delta entry when this rule admits it, as a test does under the
# test-file class rule. A page needs no exact record in any case (documentation
# is a deterministic class), so the rule only takes the page out of the profile
# change the attestation asks an authority for. It is trusted code like the
# test-file rule: the hosted attestation runs the default branch's copy, and
# every condition can only withhold it. It covers new files only: a removed or
# renamed page still needs the maintainer's admission for the path it leaves.
#
# What it establishes, and only that: the page is a Markdown file in docs/ or an
# allow-listed area of it, with a name outside the excluded and high-risk ones,
# listed in docs/README.md's document status table (the row tools/lint_docs.py
# asks every page for), plain UTF-8 text with LF line endings, no licence,
# copyright or SPDX notice, no origin or quotation wording and no quoted block,
# no data URI, no active HTML element and none of the encoded-data shapes the
# test-file rule screens for. Pages carry no header (owner decision 2026-11-30),
# so nothing in the page itself says it is the project's; the rule relies on the
# origin screen and on the content gates every head already runs (both
# publication-audit legs and tools/lint_docs.py: no local path or private data).
# The index row is the candidate's own text, so it can only withhold the rule,
# never widen it. It is a screen for honest disclosure, not a proof, as the docs
# say.

#: The areas of docs/ whose new pages the rule can cover, besides docs/ itself. The
#: provenance, archive and cleanroom areas, and media and images, keep the per-path route.
DOC_RULE_AREAS = ("decisions", "research")
#: ``docs/<name>.md`` or ``docs/<area>/<name>.md``: letters and digits in words joined by
#: single ``_`` or ``-``.
DOC_RULE_PATHS = (
    re.compile(r"docs/(?:(?:" + "|".join(DOC_RULE_AREAS) + r")/)?[A-Za-z0-9]+(?:[_-][A-Za-z0-9]+)*\.md"),
)
#: Names that state provenance or licence terms, in any letter case, take the per-path route.
DOC_RULE_EXCLUDED_NAMES = frozenset({
    "provenance.md", "credits.md", "notice.md", "license.md", "licence.md", "copying.md", "authors.md",
})
DOC_RULE_MAX_BYTES = TEST_RULE_MAX_BYTES
#: Wording that marks text as quoted or reproduced from elsewhere, beyond the test-file rule's
#: origin wording.
_DOC_RULE_QUOTED = re.compile(
    r"\b(?:quoted|excerpted|reproduced|reprinted|verbatim)" + _SEP + r"(?:\w+" + _SEP + r")?from\b", re.IGNORECASE
)
#: A data URI (an image or any file inlined into the page).
_DOC_RULE_DATA_URI = re.compile(r"\bdata:[a-z]+/[-+.a-z0-9]+(?:;[^,\s]*)?,", re.IGNORECASE)
#: An HTML element that runs, embeds or restyles anything: Markdown text has no use for one. The
#: first group acts even bare; the second only with an attribute, so a placeholder such as
#: ``<link>`` or ``<frame>`` in prose is no element.
_DOC_RULE_ACTIVE_HTML = re.compile(
    r"(?i:<\s*(?:script|style|iframe|object|embed|applet|svg|math|form)[\s/>]"
    r"|<\s*(?:link|meta|base|frame|input|img|a)\s[^>]*\bon[a-z]+\s*="
    r"|<\s*(?:link|meta|base|frame|input)\s[^>]*=)"
)
#: A Markdown block quote: lines whose first non-space character (after at most three spaces)
#: is ``>``. One that opens with a bold label (``> **Status:** ...``) or a GitHub alert
#: (``> [!NOTE]`` and its siblings) is a note of the page's own, the project's two note forms;
#: any other block quote marks text as quoted.
_DOC_RULE_BLOCKQUOTE = re.compile(r" {0,3}>")
_DOC_RULE_NOTE = re.compile(r" {0,3}> ?(?:\*\*|\[!(?:NOTE|TIP|IMPORTANT|WARNING|CAUTION)\])")
_DOC_RULE_FENCE = re.compile(r" {0,3}(`{3,}|~{3,})")
#: The page index: tools/lint_docs.py asks every tracked page for a row in its document status table.
DOC_RULE_INDEX = "docs/README.md"


@functools.lru_cache(maxsize=64)
def _doc_index_rows(data: bytes) -> frozenset[str]:
    """The docs-relative names the index's status table has a row for, read as tools/lint_docs.py reads them."""
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError:
        return frozenset()
    return frozenset(line.split("|")[1].strip().strip("`") for line in text.split("\n") if line.startswith("| `"))


def is_rule_doc_path(path: str) -> bool:
    """True when ``path`` has a shape the documentation class rule can cover (its bytes still decide)."""
    return (
        any(pattern.fullmatch(path) for pattern in DOC_RULE_PATHS)
        and PurePosixPath(path).name.lower() not in DOC_RULE_EXCLUDED_NAMES
        and not any(pattern.search(path) for pattern in TEST_RULE_HIGH_RISK_NAMES)
    )


def _doc_quote_refusal(text: str) -> str | None:
    """Why the page holds a quoted block outside fenced code, or ``None`` (a note is no quote)."""
    fence = ""
    in_quote = False
    for number, line in enumerate(text.split("\n"), start=1):
        opened = _DOC_RULE_FENCE.match(line)
        if fence:
            if opened and opened.group(1)[0] == fence[0] and len(opened.group(1)) >= len(fence) \
                    and not line[opened.end():].strip():
                fence = ""
            continue
        if opened:
            fence = opened.group(1)
            in_quote = False
            continue
        if not _DOC_RULE_BLOCKQUOTE.match(line):
            in_quote = False
            continue
        if not in_quote and not _DOC_RULE_NOTE.match(line):
            return f"line {number} opens a quoted block (a '>' line that is not a bold-labelled note or an alert)"
        in_quote = True
    return None


@functools.lru_cache(maxsize=512)
def _doc_content_refusal(data: bytes) -> str | None:
    """Why a covered page's own bytes fail the documentation class rule, or ``None``."""
    if len(data) > DOC_RULE_MAX_BYTES:
        return f"the file is larger than {DOC_RULE_MAX_BYTES} bytes"
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError:
        return "the file is not UTF-8 text"
    hidden = sorted(
        character for character in set(text)
        if character not in "\n\t" and (
            unicodedata.category(character) in _TEST_RULE_HIDDEN_CATEGORIES
            or (character != " " and unicodedata.category(character) == "Zs")
        )
    )
    if hidden:
        return (
            "the file holds a control (such as CR or NUL), format (such as a byte-order mark) or unassigned "
            f"character, or an unusual space (U+{ord(hidden[0]):04X})"
        )
    notice = _TEST_RULE_NOTICE.search(text) or _DOC_RULE_QUOTED.search(text)
    if notice is not None:
        return f"the file carries a notice, licence name, origin or quotation wording ({notice.group(0)!r})"
    data_uri = _DOC_RULE_DATA_URI.search(text)
    if data_uri is not None:
        return f"the file inlines data ({data_uri.group(0)!r})"
    html = _DOC_RULE_ACTIVE_HTML.search(text)
    if html is not None:
        return f"the file holds an active HTML element ({html.group(0)!r})"
    quote = _doc_quote_refusal(text)
    if quote is not None:
        return quote
    return _data_refusal(text)


def rule_refusal_for_doc_file(path: str, blobs: dict[str, bytes]) -> str | None:
    """Why the documentation class rule does not admit ``path`` as ``blobs`` carry it, or ``None``.

    ``blobs`` is the whole candidate tree: a page another path matches under case and Unicode
    folding is refused, since a case-insensitive checkout would open one as the other, and so is
    a page the tree's ``docs/README.md`` does not list.
    """
    if not any(pattern.fullmatch(path) for pattern in DOC_RULE_PATHS):
        return "the path is not docs/<name>.md or docs/<area>/<name>.md in an allow-listed area " \
               f"({', '.join(DOC_RULE_AREAS)})"
    if PurePosixPath(path).name.lower() in DOC_RULE_EXCLUDED_NAMES:
        return "the name states provenance or licence terms (PROVENANCE, CREDITS, NOTICE, LICENSE, COPYING, AUTHORS)"
    if any(pattern.search(path) for pattern in TEST_RULE_HIGH_RISK_NAMES):
        return "the name is one policy_sync.py --apply never adds on its own (font, binary, PGF/PGD, key, oracle)"
    data = blobs.get(path)
    if data is None:
        return "the candidate tree does not carry the file"
    folded = _fold(path)
    twins = sorted(other for other in blobs if other != path and _fold(other) == folded)
    if twins:
        return f"{twins[0]} collides with it under case and Unicode folding"
    if path[len("docs/"):] not in _doc_index_rows(blobs.get(DOC_RULE_INDEX, b"")):
        return f"{DOC_RULE_INDEX} has no row for the page in its document status table (tools/lint_docs.py asks for one)"
    return _doc_content_refusal(data)


def rule_admits_doc_file(path: str, blobs: dict[str, bytes]) -> bool:
    """True when the documentation class rule admits ``path`` with the bytes ``blobs`` carry."""
    return rule_refusal_for_doc_file(path, blobs) is None


# Issue forms, game descriptions and Ace packages (owner decision 2026-12-28, #5197).
_FORM_PATH = re.compile(r"\.github/ISSUE_TEMPLATE/[a-z]+(?:_[a-z]+)*\.yml")
_DECLARATIONS = {
    ".github/ISSUE_TEMPLATE/": "issue form",
    "assets/titles/": "title",
    "assets/enhancements/": "Ace",
}


def new_file_rule(path: str) -> str:
    for prefix, rule in _DECLARATIONS.items():
        if path.startswith(prefix):
            return rule
    return "documentation" if path.startswith("docs/") else "test-file"


def _form_yaml(text: str) -> Any:
    """Read the forms' two-space block mappings, lists and literal text. Refuse other YAML."""
    lines = [(len(line) - len(line.lstrip(" ")), line.strip()) for line in reversed(text.split("\n"))
             if line.strip() and not line.lstrip().startswith("#")]

    def block(indent: int) -> Any:
        if not lines or lines[-1][0] != indent:
            raise ValueError("missing YAML value or wrong indentation")
        sequence = lines[-1][1].startswith("- ")
        result: Any = [] if sequence else {}
        while lines and lines[-1][0] >= indent:
            level, item = lines.pop()
            if level != indent or sequence != item.startswith("- "):
                raise ValueError("mixed YAML blocks or wrong indentation")
            if sequence:
                value = item[2:]
                if re.match(r"[a-z_]+:(?: |$)", value):
                    lines.append((indent + 2, value))
                    result.append(block(indent + 2))
                    continue
            else:
                key, sep, value = item.partition(":")
                if not sep or not re.fullmatch("[a-z_]+", key) or (value and not value.startswith(" ")):
                    raise ValueError("invalid YAML key")
                if key in result:
                    raise ValueError("duplicate YAML key")
                value = value.lstrip()
                if not value:
                    result[key] = block(indent + 2)
                    continue
                if key in ("labels", "assignees", "projects") and value.startswith("[") and value.endswith("]"):
                    items = [part.strip() for part in value[1:-1].split(",")]
                    if not all(re.fullmatch(r'("[\w./-]+"|[\w./-]+)', part) for part in items):
                        raise ValueError("unsupported YAML list")
                    result[key] = items
                    continue
                if value in ("|", "|-"):
                    if not lines or lines[-1][0] != indent + 2:
                        raise ValueError("wrong literal indentation")
                    while lines and lines[-1][0] >= indent + 2:
                        lines.pop()
                    result[key] = "|"
                    continue
            if re.fullmatch(r"'(?:[^']|'')*'|\"[^\"\\]*\"", value):
                value = value[1:-1]
            elif not value or value[0] in "-?:,[]{}#&*!|>'\"%@\x60" or re.search(r":(?: |$)| #", value):
                raise ValueError("unsupported YAML scalar")
            if sequence:
                result.append(value)
            else:
                result[key] = value
        return result

    return block(0)


def _form_refusal(data: bytes) -> str | None:
    reason = _doc_content_refusal(data)
    if reason:
        return reason
    text = data.decode("utf-8")
    if re.search(r"[\t\u2028\u2029]", text):
        return "unsupported YAML whitespace"
    try:
        form = _form_yaml(text)
    except (ValueError, RecursionError) as error:
        return f"invalid issue form YAML: {error}"
    keys = {"name", "description", "title", "labels", "assignees", "projects", "type", "body"}
    if not isinstance(form, dict) or form.keys() - keys:
        return "the form must be a mapping with only issue form keys"
    if not all(isinstance(form.get(key), str) and form[key] for key in ("name", "description")):
        return "the form needs a name and description"
    if not isinstance(form.get("body"), list) or not form["body"]:
        return "the form needs a nonempty body list"
    for item in form["body"]:
        if not isinstance(item, dict) or item.get("type") not in (
            "markdown", "textarea", "input", "dropdown", "checkboxes",
        ):
            return "each body item needs a supported type"
    # Permit plain repository URLs and Markdown links to them. Reject ambiguous link syntax.
    local = r"https://github\.com/jstar269/nakagawa-recomp(?:/(?!\.\.)[a-z0-9_.-]+)*/?(?:#[a-z0-9_-]+)?"
    screened = re.sub(r"\]\(" + local + r"\)", "", text, flags=re.I | re.ASCII)
    screened = re.sub(r"(?<!\S)" + local + r"(?=\s|$)", "", screened, flags=re.I | re.ASCII)
    if re.search(r"(?i)//|www\.|[\w+.-]+:\S|\]\s*[(\[:]|[<>\\&@]|\w+/\w+#", screened):
        return "the form may link outside this repository"
    return None


def _json_refusal(name: str, data: bytes, *, title: bool) -> str | None:
    # Like the rule itself, validators and schemas come from the trusted checkout, never blobs.
    if __package__:
        from . import enhancement_package, json_schema_subset, title_manifest
    else:
        import enhancement_package  # type: ignore[no-redef]
        import json_schema_subset  # type: ignore[no-redef]
        import title_manifest  # type: ignore[no-redef]

    stem = name.removesuffix(".json")
    if not name.endswith(".json") or not (
        title_manifest.DISC_ID_RE.fullmatch(stem) if title else re.fullmatch(enhancement_package.PACKAGE_FILE_STEM, stem)
    ):
        return "the name must use a disc ID for a title or a lowercase disc ID and kind for an Ace package"
    try:
        text = data.decode("utf-8")
        document = title_manifest.loads_manifest(text)
        decoded = json.dumps(document, ensure_ascii=False, allow_nan=False)
    except UnicodeDecodeError:
        return "the file is not UTF-8 text"
    except (ValueError, RecursionError):
        return "invalid JSON, duplicate keys or excessive nesting"
    pending: list[Any] = [document]
    while pending:
        value = pending.pop()
        if isinstance(value, dict):
            pending.extend(value)
            pending.extend(value.values())
        elif isinstance(value, list):
            pending.extend(value)
        elif isinstance(value, str) and len(value) > 512:
            return "a JSON string exceeds 512 characters"
    reason = _data_refusal(text) or _data_refusal(decoded)
    if reason:
        return reason
    schema = "title_manifest" if title else "enhancement_package"
    try:
        raw = (ROOT / "assets" / f"{schema}.schema.json").read_bytes()
        json_schema_subset.DeclarationValidator(json.loads(raw)).validate(document)
    except (OSError, ValueError, RecursionError, json_schema_subset.SchemaDefinitionError):
        return f"the file did not pass the trusted {schema} schema"
    try:
        if title:
            title_manifest.validate_manifest(document)
            if document.get("disc", {}).get("id") != stem:
                return "the name does not match the title's disc ID"
        else:
            enhancement_package.validate_package(document)
            if document.get("status") == "experimental":
                # The audit passes over an Experimental package, so only the lane's own fields qualify here:
                # a site's plain digest gives its instruction away, and a file patch carries bytes.
                site_data = enhancement_package.TIMING_PACKAGE_KEYS | enhancement_package.OPTIONAL_TIMING_PACKAGE_KEYS
                if document.keys() & (site_data - {"executable_sha256"}):
                    return "an Experimental package with sites, data files or file patches needs a maintainer"
                for where, value in enhancement_package._published_strings(document, "$"):
                    if not where.endswith(".address") and any(
                            pattern.search(value) for pattern, _ in enhancement_package._PUBLISHED_TEXT_REFUSED):
                        return "the text of an Experimental package holds an address, an instruction or encoded bytes"
            else:
                if enhancement_package.published_package_findings(document):
                    return "the package must pass the published package checks"
                if not name.startswith(document["disc_id"].lower() + "-"):
                    return "the name does not match the package's disc ID"
    except (ValueError, TypeError, OverflowError, RecursionError):
        return f"the trusted {schema} validator refused the file"
    return None


def rule_admits_new_file(path: str, blobs: dict[str, bytes]) -> bool:
    """True when a class rule admits this new public path."""
    return rule_refusal_for_new_file(path, blobs) is None


def rule_refusal_for_new_file(path: str, blobs: dict[str, bytes]) -> str | None:
    """The refusal of the class rule whose shape the path has."""
    rule = new_file_rule(path)
    if rule == "documentation":
        return rule_refusal_for_doc_file(path, blobs)
    if rule == "test-file":
        return rule_refusal_for_test_file(path, blobs)
    name = path.split("/", 2)[2]
    if any(p.search(path) for p in TEST_RULE_HIGH_RISK_NAMES):
        return "the name is one policy_sync.py --apply never adds on its own"
    if path not in blobs:
        return "the candidate tree does not carry the file"
    if len(blobs[path]) > 65536:
        return "the file is larger than 65536 bytes"
    folded = _fold(path)
    if any(other != path and _fold(other) == folded for other in blobs):
        return "the path collides with another under case and Unicode folding"
    if rule == "issue form":
        if name == "config.yml" or not _FORM_PATH.fullmatch(path):
            return "the name must be lowercase words joined by underscores, never config.yml"
        return _form_refusal(blobs[path])
    return _json_refusal(name, blobs[path], title=rule == "title")


_RULE_ENTRIES: list[tuple[bytes, frozenset[str]]] = []


def rule_entries(blobs: dict[str, bytes]) -> frozenset[str]:
    """The paths whose committed ledger entry in ``blobs`` is the rule's (no path-specific record)."""
    raw = blobs.get("assets/public_provenance_ledger.json")
    if raw is None:
        return frozenset()
    for cached_raw, cached in _RULE_ENTRIES:
        if cached_raw is raw:
            return cached
    result = _parse_rule_entries(raw)
    _RULE_ENTRIES[:] = [(raw, result)]
    return result


def _parse_rule_entries(raw: bytes) -> frozenset[str]:
    try:
        document = json.loads(raw.decode("utf-8"))
        return frozenset(
            entry["path"] for entry in document.get("entries", [])
            if isinstance(entry, dict) and isinstance(entry.get("path"), str)
            and isinstance(entry.get("evidence"), dict)
            and entry["evidence"].get("source") == TEST_RULE_EVIDENCE["source"]
            and entry["evidence"].get("record_id") is None
        )
    except (UnicodeDecodeError, json.JSONDecodeError, AttributeError, TypeError):
        return frozenset()


def _ledger_is_readable(raw: bytes | None) -> bool:
    """True when ``raw`` is a ledger document with an entry list (what ``rule_entries`` reads)."""
    if raw is None:
        return False
    try:
        document = json.loads(raw.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError):
        return False
    return isinstance(document, dict) and isinstance(document.get("entries"), list)


def rule_listed_paths(blobs: dict[str, bytes], recorded) -> frozenset[str]:
    """The paths of ``blobs`` that stand on the test-file class rule alone and are re-judged at every head.

    These are the entries the committed ledger lists under the rule. When the tree carries no
    readable ledger, nothing the candidate wrote can say which tests are the rule's, so every
    path of the rule's shape with no record in ``recorded`` that the rule admits in ``blobs``
    counts: deleting the ledger never takes a test out of the re-judging.
    """
    if _ledger_is_readable(blobs.get("assets/public_provenance_ledger.json")):
        return rule_entries(blobs)
    for cached_blobs, cached_recorded, cached_size, cached in _RULE_LISTED:
        if cached_blobs is blobs and cached_recorded is recorded and cached_size == len(blobs):
            return cached
    result = frozenset(
        path for path in blobs
        if is_rule_test_path(path) and path not in recorded and rule_admits_test_file(path, blobs)
    )
    _RULE_LISTED[:] = [(blobs, recorded, len(blobs), result)]
    return result


_RULE_LISTED: list[tuple[dict[str, bytes], object, int, frozenset[str]]] = []


def split_rule_test_files(
    baseline_document: dict,
    candidate_document: dict,
    *,
    base_blobs: dict[str, bytes],
    candidate_blobs: dict[str, bytes],
    base_disposition,
    candidate_disposition,
) -> tuple[dict, list[str], list[str]]:
    """Take the files the class rules admit out of a profile change.

    Returns ``(residual candidate profile, rule-added paths, rule-removed paths)``. A path the
    candidate profile adds is a rule's when it is new to the base tree, the base profile does
    not classify it, the candidate profile includes it and a trusted class rule admits its bytes
    (``rule_admits_new_file``). Only a test is ever removed by a rule:
    a removed page still needs an authority. A path the
    candidate profile drops is the rule's when the base ledger lists it under the rule (it has
    no path-specific record), the candidate tree no longer carries it and the candidate profile
    does not classify it; a recorded test's removal still needs an authority, which also
    withdraws its record. The residual profile is the candidate's with those paths put back as
    the base had them; whatever else changed is left for a policy-delta authority to approve.
    ``base_disposition`` and ``candidate_disposition`` map a path to its
    ``resolve(...).disposition`` under the base and the candidate policy.
    """
    delta = _classify_policy_delta(baseline_document, candidate_document)
    added = [
        path for path in delta["include_added"]
        if path not in base_blobs
        and base_disposition(path) == "unclassified"
        and candidate_disposition(path) == "included"
        and rule_admits_new_file(path, candidate_blobs)
    ]
    by_rule = rule_entries(base_blobs)
    removed = [
        path for path in delta["include_removed"]
        if is_rule_test_path(path)
        and path in by_rule
        and path not in candidate_blobs
        and candidate_disposition(path) == "unclassified"
    ]
    residual = dict(candidate_document)
    includes = candidate_document.get("include_paths", [])
    residual["include_paths"] = sorted((set(includes) - set(added)) | set(removed))
    return residual, added, removed


def _policy_value_equal(baseline: object, candidate: object) -> bool:
    """Canonical value equality for policy fields other than the path lists.

    Dict key order is normalized (it is not semantically meaningful); list
    order is preserved, so reordering ``exclude_globs``/``exclude_prefixes`` --
    whose order changes resolution -- surfaces as a rule change rather than
    silently passing.  ``include_paths``/``exclude_paths`` are compared as sets
    in ``_classify_policy_delta`` because the policy loader treats them as
    sets.
    """
    return (
        json.dumps(baseline, sort_keys=True, ensure_ascii=False)
        == json.dumps(candidate, sort_keys=True, ensure_ascii=False)
    )


def _classify_policy_delta(baseline_document: dict, candidate_document: dict) -> dict:
    """Classify the semantic delta between two policy documents.

    V1 explicitly classifies include/exclude path-list mutations element by
    element and reports every other changed top-level field as a rule change.
    Returned keys are exactly ``include_added``, ``include_removed``,
    ``exclude_added``, ``exclude_removed``, and ``rule_changes``.
    """
    baseline_includes = set(baseline_document.get("include_paths", []))
    candidate_includes = set(candidate_document.get("include_paths", []))
    baseline_excludes = set(baseline_document.get("exclude_paths", []))
    candidate_excludes = set(candidate_document.get("exclude_paths", []))
    rule_changes = []
    for key in sorted(set(baseline_document) | set(candidate_document)):
        if key in ("include_paths", "exclude_paths"):
            continue
        if key not in candidate_document or key not in baseline_document:
            rule_changes.append(key)
            continue
        if not _policy_value_equal(baseline_document[key], candidate_document[key]):
            rule_changes.append(key)
    return {
        "include_added": sorted(candidate_includes - baseline_includes),
        "include_removed": sorted(baseline_includes - candidate_includes),
        "exclude_added": sorted(candidate_excludes - baseline_excludes),
        "exclude_removed": sorted(baseline_excludes - candidate_excludes),
        "rule_changes": rule_changes,
    }


def policy_rule_value_sha256(document: dict, key: str) -> str | None:
    """Digest of one policy field's value, in the canonical form ``_policy_value_equal`` compares.

    ``None`` means the field is absent from that document.
    """
    if key not in document:
        return None
    return hashlib.sha256(
        json.dumps(document[key], sort_keys=True, ensure_ascii=False).encode("utf-8")).hexdigest()


def _is_sha256(value: object) -> bool:
    return isinstance(value, str) and len(value) == 64 and all(
        character in "0123456789abcdef" for character in value)


def _read_rule_changes(
    entries: object, *, baseline_policy_bytes: bytes, candidate_policy_bytes: bytes,
) -> list[str]:
    """Check V2 rule changes against both policies and return their field names.

    Each entry is ``{"key", "baseline_sha256", "candidate_sha256"}``: the field and
    the digests of its exact value before and after (``null`` when absent on that
    side). A name alone would let an authority approve any replacement of the
    field; the two digests bind the one replacement the maintainer reviewed.
    """
    if not isinstance(entries, list) or not entries:
        raise RefreshError(
            "POLICY_DELTA_AUTHORITY_INVALID",
            "V2 rule_changes must list at least one bound rule change; a path-only delta uses V1",
        )
    try:
        baseline_document = json.loads(baseline_policy_bytes.decode("utf-8"))
        candidate_document = json.loads(candidate_policy_bytes.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        raise RefreshError("POLICY_DELTA_AUTHORITY_INVALID", f"cannot read a bound policy: {error}") from error
    if not isinstance(baseline_document, dict) or not isinstance(candidate_document, dict):
        raise RefreshError("POLICY_DELTA_AUTHORITY_INVALID", "bound policies must be JSON objects")
    keys = []
    for entry in entries:
        if not isinstance(entry, dict) or set(entry) != {"key", "baseline_sha256", "candidate_sha256"}:
            raise RefreshError(
                "POLICY_DELTA_AUTHORITY_INVALID",
                "each V2 rule change must carry exactly key, baseline_sha256 and candidate_sha256",
            )
        key = entry["key"]
        if not isinstance(key, str) or not key or key in ("include_paths", "exclude_paths"):
            raise RefreshError(
                "POLICY_DELTA_AUTHORITY_INVALID",
                f"rule change key {key!r} must name a policy field other than the path lists",
            )
        if key in keys:
            raise RefreshError("POLICY_DELTA_AUTHORITY_INVALID", f"rule change {key!r} is listed twice")
        for side in ("baseline_sha256", "candidate_sha256"):
            if entry[side] is not None and not _is_sha256(entry[side]):
                raise RefreshError(
                    "POLICY_DELTA_AUTHORITY_INVALID",
                    f"rule change {key!r} {side} must be a lowercase sha256 or null",
                )
        if entry["baseline_sha256"] == entry["candidate_sha256"]:
            raise RefreshError(
                "POLICY_DELTA_AUTHORITY_INVALID",
                f"rule change {key!r} binds the same value on both sides",
            )
        for side, document in (("baseline_sha256", baseline_document), ("candidate_sha256", candidate_document)):
            actual = policy_rule_value_sha256(document, key)
            if entry[side] != actual:
                raise RefreshError(
                    "POLICY_DELTA_RULE_VALUE_MISMATCH",
                    f"rule change {key!r} binds a different {side.split('_')[0]} value; actual sha256 is {actual}",
                )
        keys.append(key)
    return keys


def _read_policy_delta_authority(
    path: Path,
    *,
    candidate_root: Path,
    baseline_policy_bytes: bytes,
    candidate_policy_bytes: bytes,
) -> dict:
    """Read and validate the external policy-delta authority document.

    The authority binds the exact baseline digest, the exact blessed candidate
    policy digest, and the exact allowed semantic delta.  V1 refuses any
    allowed rule change: rule/control fields are bound by key name only, which
    is too weak to authorize a whole replacement of that rule surface -- the
    candidate policy must differ from the baseline only by explicit
    include/exclude path-list entries.  V2 carries rule changes, each bound to
    the digests of its field's exact baseline and candidate values
    (``_read_rule_changes``).  Either version returns the same normalized
    delta, with ``rule_changes`` as field names, so callers compare it with
    ``_classify_policy_delta`` unchanged.
    """
    trusted = _external_input(path, candidate_root=candidate_root, label="policy delta authority")
    document = _read_json_file(trusted, code="POLICY_DELTA_AUTHORITY_INVALID")
    if document.get("kind") != POLICY_DELTA_KIND:
        raise RefreshError(
            "POLICY_DELTA_AUTHORITY_INVALID",
            f"policy delta authority must declare kind {POLICY_DELTA_KIND!r}",
        )
    schema_version = document.get("schema_version")
    if type(schema_version) is not int or schema_version not in (
            POLICY_DELTA_SCHEMA_VERSION, POLICY_DELTA_RULE_SCHEMA_VERSION):
        raise RefreshError(
            "POLICY_DELTA_AUTHORITY_INVALID",
            f"policy delta authority schema_version must be {POLICY_DELTA_SCHEMA_VERSION} "
            f"or {POLICY_DELTA_RULE_SCHEMA_VERSION}",
        )
    expected_baseline = document.get("baseline_policy_sha256")
    if not isinstance(expected_baseline, str) or len(expected_baseline) != 64 \
            or any(character not in "0123456789abcdef" for character in expected_baseline):
        raise RefreshError(
            "POLICY_DELTA_AUTHORITY_INVALID",
            "policy delta authority has no lowercase baseline_policy_sha256",
        )
    expected_candidate = document.get("candidate_policy_sha256")
    if not isinstance(expected_candidate, str) or len(expected_candidate) != 64 \
            or any(character not in "0123456789abcdef" for character in expected_candidate):
        raise RefreshError(
            "POLICY_DELTA_AUTHORITY_INVALID",
            "policy delta authority has no lowercase candidate_policy_sha256",
        )
    actual_baseline = hashlib.sha256(baseline_policy_bytes).hexdigest()
    if expected_baseline != actual_baseline:
        raise RefreshError(
            "POLICY_DELTA_BASELINE_DIGEST_MISMATCH",
            f"policy delta authority binds a different baseline policy; actual sha256 is {actual_baseline}",
        )
    actual_candidate = hashlib.sha256(candidate_policy_bytes).hexdigest()
    if expected_candidate != actual_candidate:
        raise RefreshError(
            "POLICY_DELTA_CANDIDATE_DIGEST_MISMATCH",
            f"policy delta authority binds a different candidate policy; actual sha256 is {actual_candidate}",
        )
    allowed = document.get("allowed_delta")
    if not isinstance(allowed, dict):
        raise RefreshError(
            "POLICY_DELTA_AUTHORITY_INVALID",
            "policy delta authority must carry an allowed_delta object",
        )
    expected_keys = {"include_added", "include_removed", "exclude_added", "exclude_removed", "rule_changes"}
    path_keys = expected_keys - {"rule_changes"}
    if set(allowed) != expected_keys or not all(
        isinstance(allowed[key], list) and all(isinstance(item, str) for item in allowed[key])
        for key in (path_keys if schema_version == POLICY_DELTA_RULE_SCHEMA_VERSION else expected_keys)
    ):
        raise RefreshError(
            "POLICY_DELTA_AUTHORITY_INVALID",
            "allowed_delta must carry exactly the five delta keys, path lists as string lists",
        )
    if schema_version == POLICY_DELTA_SCHEMA_VERSION:
        if allowed["rule_changes"]:
            raise RefreshError(
                "POLICY_DELTA_AUTHORITY_INVALID",
                "V1 refuses rule/control policy changes: allowed rule_changes must be empty; "
                "a rule change needs a V2 authority that binds its values",
            )
        rule_changes: list[str] = []
    else:
        rule_changes = _read_rule_changes(
            allowed["rule_changes"],
            baseline_policy_bytes=baseline_policy_bytes,
            candidate_policy_bytes=candidate_policy_bytes,
        )
    normalized = {key: sorted(set(allowed[key])) for key in sorted(path_keys)}
    normalized["rule_changes"] = sorted(rule_changes)
    return dict(sorted(normalized.items()))


# ---------------------------------------------------------------------------
# Policy-delta authority V3: the path change, not the base bytes (#1673)
# ---------------------------------------------------------------------------
#
# A V1/V2 authority binds the exact base and candidate profile digests, so it
# expires as soon as any other path-adding pull request lands and every open
# one needs a re-key. A V3 authority records only what this pull request
# changes in the profile:
#
# * each added include path with the SHA-256 of the exact bytes its admission
#   approved;
# * the removed include paths and the exclude-list changes;
# * each changed rule field with the digests of its value before and after,
#   as V2 binds them.
#
# It lives in the private authority at ``docs/provenance/policy-deltas-v3/``
# under the SHA-256 of its own canonical bytes. The verifier never trusts a
# name: it derives the document from the base profile, the candidate profile
# and the candidate's blobs, and requires the supplied bytes to equal that
# derivation exactly. So the authority is valid on any base on which the pull
# request's own change is still exactly the approved change, and invalid on any
# base where it is not: an added path already published there, a removed or
# excluded path whose precondition moved, a rule whose earlier value changed, a
# new file whose bytes differ from the approved digest, or any other profile
# edit. Each is refused with its own code.

POLICY_DELTA_V3_SCHEMA_VERSION = 3
#: Where the private authority keeps V3 documents, each named ``<sha256 of its bytes>.json``.
POLICY_DELTA_V3_DIR = "docs/provenance/policy-deltas-v3"
#: Paths no policy delta may name: the generated controls, the profile itself and the release manifest.
POLICY_DELTA_FORBIDDEN_PATHS = frozenset({
    "assets/public_provenance_ledger.json",
    "PUBLIC_EXPORT.json",
    "assets/public_source_profile.json",
    "assets/release_manifest.json",
})
_V3_KEYS = frozenset({
    "kind", "schema_version", "include_added", "include_removed",
    "exclude_added", "exclude_removed", "rule_changes",
})
_V3_PATH_LISTS = ("include_removed", "exclude_added", "exclude_removed")


def canonical_profile_bytes(document: dict) -> bytes:
    """Serialize a profile with sorted, unique path lists, two-space JSON and one final LF.

    This is the one canonical profile form: ``admit_paths.py`` writes it, ``--merge-profile``
    writes it, and a V3 authority accepts only a candidate profile already in it.
    """
    canonical = dict(document)
    for field in ("include_paths", "exclude_paths"):
        paths = canonical.get(field)
        if not isinstance(paths, list) or not all(isinstance(path, str) for path in paths):
            raise ValueError(f"profile {field} must be a list of strings")
        canonical[field] = sorted(set(paths))
    return (json.dumps(canonical, indent=2, ensure_ascii=False) + "\n").encode("utf-8")


def policy_delta_v3_bytes(document: dict) -> bytes:
    """The canonical bytes of a V3 authority: sorted keys, two-space JSON, one final LF."""
    return (json.dumps(document, indent=2, sort_keys=True, ensure_ascii=False) + "\n").encode("utf-8")


def policy_delta_v3_name(raw: bytes) -> str:
    """The file name a V3 authority is stored under: the SHA-256 of its bytes."""
    return hashlib.sha256(raw).hexdigest()


def _fold(path: str) -> str:
    return unicodedata.normalize("NFC", path).casefold()


def _v3_path(path: object) -> str:
    exact = _exact_path(path, code="POLICY_DELTA_AUTHORITY_INVALID")
    if unicodedata.normalize("NFC", exact) != exact or any(ord(character) < 0x20 for character in exact):
        raise RefreshError("POLICY_DELTA_AUTHORITY_INVALID", f"policy delta path is not NFC text: {exact!r}")
    if exact in POLICY_DELTA_FORBIDDEN_PATHS:
        raise RefreshError(
            "POLICY_DELTA_PATH_FORBIDDEN",
            f"a policy delta cannot name the generated control or profile path {exact}",
        )
    return exact


def derive_policy_delta_v3(
    baseline_document: dict,
    candidate_document: dict,
    digest_of,
) -> dict:
    """The V3 authority document for the profile change from ``baseline_document`` to ``candidate_document``.

    ``digest_of(path)`` returns the SHA-256 an added path is bound to (the verifier hashes the
    candidate's blob; an admission passes the digest it records), or ``None`` when the
    candidate does not carry the file. Raises ``RefreshError`` when the change is empty,
    names a forbidden or malformed path, or adds a path whose file is missing.
    """
    delta = _classify_policy_delta(baseline_document, candidate_document)
    if not any(delta.values()):
        raise RefreshError("POLICY_DELTA_EMPTY", "the candidate profile equals the base profile")
    added = []
    for raw_path in delta["include_added"]:
        path = _v3_path(raw_path)
        digest = digest_of(path)
        if digest is None:
            raise RefreshError(
                "POLICY_DELTA_ADDED_PATH_MISSING",
                f"the candidate profile publishes {path}, which the candidate tree does not carry",
            )
        added.append({"path": path, "sha256": digest})
    document: dict = {
        "kind": POLICY_DELTA_KIND,
        "schema_version": POLICY_DELTA_V3_SCHEMA_VERSION,
        "include_added": added,
    }
    for key in _V3_PATH_LISTS:
        document[key] = [_v3_path(path) for path in delta[key]]
    document["rule_changes"] = [
        {
            "key": key,
            "baseline_sha256": policy_rule_value_sha256(baseline_document, key),
            "candidate_sha256": policy_rule_value_sha256(candidate_document, key),
        }
        for key in delta["rule_changes"]
    ]
    return document


def _read_policy_delta_v3_document(raw: bytes) -> dict:
    """Parse a V3 authority strictly; the shape only, not its truth against any profile."""
    return _read_derived_delta_document(
        raw,
        version=POLICY_DELTA_V3_SCHEMA_VERSION,
        added_entry_valid=lambda item: (
            isinstance(item, dict) and set(item) == {"path", "sha256"} and _is_sha256(item["sha256"])
        ),
        added_entry_shape="include_added entries carry exactly a path and a lowercase sha256",
    )


def _read_derived_delta_document(raw: bytes, *, version: int, added_entry_valid, added_entry_shape: str) -> dict:
    """Parse a V3 or V4 authority strictly: every list, rule and added entry, not its truth."""
    def reject_duplicates(pairs: list[tuple[str, object]]) -> dict:
        result: dict = {}
        for key, value in pairs:
            if key in result:
                raise RefreshError("POLICY_DELTA_AUTHORITY_INVALID", f"duplicate key {key!r} in a V{version} authority")
            result[key] = value
        return result

    try:
        document = json.loads(raw.decode("utf-8"), object_pairs_hook=reject_duplicates)
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        raise RefreshError("POLICY_DELTA_AUTHORITY_INVALID", f"cannot read the V3 authority: {error}") from error
    if not isinstance(document, dict) or set(document) != _V3_KEYS:
        raise RefreshError(
            "POLICY_DELTA_AUTHORITY_INVALID", f"a V{version} authority carries exactly {sorted(_V3_KEYS)}",
        )
    if document["kind"] != POLICY_DELTA_KIND or document["schema_version"] != version:
        raise RefreshError("POLICY_DELTA_AUTHORITY_INVALID", f"not a V{version} policy-delta authority")
    added = document["include_added"]
    if not isinstance(added, list) or not all(added_entry_valid(item) for item in added):
        raise RefreshError("POLICY_DELTA_AUTHORITY_INVALID", added_entry_shape)
    lists = {"include_added": [_v3_path(item["path"]) for item in added]}
    for key in _V3_PATH_LISTS:
        if not isinstance(document[key], list):
            raise RefreshError("POLICY_DELTA_AUTHORITY_INVALID", f"{key} must be a list of paths")
        lists[key] = [_v3_path(path) for path in document[key]]
    for key, paths in lists.items():
        if paths != sorted(set(paths)):
            raise RefreshError("POLICY_DELTA_AUTHORITY_INVALID", f"{key} must be sorted and free of duplicates")
    # A path may sit in two lists only as a move between the include and exclude lists.
    if set(lists["include_added"]) & set(lists["include_removed"]) or \
            set(lists["exclude_added"]) & set(lists["exclude_removed"]) or \
            set(lists["include_added"]) & set(lists["exclude_added"]) or \
            set(lists["include_removed"]) & set(lists["exclude_removed"]):
        raise RefreshError("POLICY_DELTA_AUTHORITY_INVALID", "a path appears in two lists that contradict each other")
    rules = document["rule_changes"]
    if not isinstance(rules, list):
        raise RefreshError("POLICY_DELTA_AUTHORITY_INVALID", "rule_changes must be a list")
    keys = []
    for entry in rules:
        if not isinstance(entry, dict) or set(entry) != {"key", "baseline_sha256", "candidate_sha256"}:
            raise RefreshError(
                "POLICY_DELTA_AUTHORITY_INVALID",
                "each rule change carries exactly key, baseline_sha256 and candidate_sha256",
            )
        key = entry["key"]
        if not isinstance(key, str) or not key or key in ("include_paths", "exclude_paths"):
            raise RefreshError("POLICY_DELTA_AUTHORITY_INVALID", f"rule change key {key!r} is not a rule field")
        for side in ("baseline_sha256", "candidate_sha256"):
            if entry[side] is not None and not _is_sha256(entry[side]):
                raise RefreshError("POLICY_DELTA_AUTHORITY_INVALID", f"rule change {key!r} {side} is not a sha256")
        if entry["baseline_sha256"] == entry["candidate_sha256"]:
            raise RefreshError("POLICY_DELTA_AUTHORITY_INVALID", f"rule change {key!r} binds no change")
        keys.append(key)
    if keys != sorted(set(keys)):
        raise RefreshError("POLICY_DELTA_AUTHORITY_INVALID", "rule_changes must be sorted by key, each key once")
    if not any(lists.values()) and not keys:
        raise RefreshError("POLICY_DELTA_AUTHORITY_INVALID", f"a V{version} authority must record at least one change")
    return document


def is_policy_delta_v3(raw: bytes) -> bool:
    """True when ``raw`` declares itself a V3 authority (it may still be invalid)."""
    try:
        document = json.loads(raw.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError):
        return False
    return isinstance(document, dict) and document.get("schema_version") == POLICY_DELTA_V3_SCHEMA_VERSION


def _explain_v3_difference(supplied: dict, derived: dict, *, baseline_document: dict) -> RefreshError:
    """Name the first way an approved V3 change differs from this candidate's change."""
    base_includes = set(baseline_document.get("include_paths", []))
    base_excludes = set(baseline_document.get("exclude_paths", []))
    approved = {item["path"]: item["sha256"] for item in supplied["include_added"]}
    actual = {item["path"]: item["sha256"] for item in derived["include_added"]}
    for path in sorted(set(approved) - set(actual)):
        if path in base_includes:
            return RefreshError("POLICY_DELTA_PATH_EXISTS", f"{path} is already published by the base profile")
        return RefreshError("POLICY_DELTA_UNAUTHORIZED", f"the approved change adds {path}; this profile does not")
    for path in sorted(set(actual) - set(approved)):
        return RefreshError("POLICY_DELTA_UNAUTHORIZED", f"this profile adds {path}, which the approved change does not")
    for path in sorted(approved):
        if approved[path] != actual[path]:
            return RefreshError(
                "POLICY_DELTA_ADDED_BYTES_MISMATCH",
                f"{path} carries bytes with sha256 {actual[path]}; the admission approved {approved[path]}",
            )
    preconditions = {
        "include_removed": (lambda path: path in base_includes, "is not published by the base profile"),
        "exclude_added": (lambda path: path not in base_excludes, "is already excluded by the base profile"),
        "exclude_removed": (lambda path: path in base_excludes, "is not excluded by the base profile"),
    }
    for key, (holds, failure) in preconditions.items():
        for path in sorted(set(supplied[key]) ^ set(derived[key])):
            if path in supplied[key] and not holds(path):
                return RefreshError("POLICY_DELTA_BASE_MISMATCH", f"{key} {path} {failure}")
            return RefreshError("POLICY_DELTA_UNAUTHORIZED", f"{key} differs from the approved change at {path}")
    approved_rules = {entry["key"]: entry for entry in supplied["rule_changes"]}
    actual_rules = {entry["key"]: entry for entry in derived["rule_changes"]}
    for key in sorted(set(approved_rules) | set(actual_rules)):
        if key not in approved_rules or key not in actual_rules:
            return RefreshError("POLICY_DELTA_UNAUTHORIZED", f"rule field {key!r} changes differently from the approval")
        for side in ("baseline_sha256", "candidate_sha256"):
            if approved_rules[key][side] != actual_rules[key][side]:
                return RefreshError(
                    "POLICY_DELTA_RULE_VALUE_MISMATCH",
                    f"rule field {key!r} has a different {side.split('_')[0]} value; "
                    f"actual sha256 is {actual_rules[key][side]}",
                )
    return RefreshError("POLICY_DELTA_AUTHORITY_NOT_CANONICAL", "the V3 authority is not in canonical form")


def verify_policy_delta_v3(
    raw: bytes,
    *,
    baseline_policy_bytes: bytes,
    candidate_policy_bytes: bytes,
    base_blobs: dict[str, bytes],
    candidate_blobs: dict[str, bytes],
    candidate_policy,
) -> dict:
    """Check a V3 authority against this exact candidate and base; return the normalized delta.

    The return value has the V1/V2 shape (path lists, rule-change names), equal to
    ``_classify_policy_delta`` of the two profiles, so every downstream check is unchanged.
    """
    supplied = _read_policy_delta_v3_document(raw)
    try:
        baseline_document = json.loads(baseline_policy_bytes.decode("utf-8"))
        candidate_document = json.loads(candidate_policy_bytes.decode("utf-8"))
        canonical = canonical_profile_bytes(candidate_document)
    except (UnicodeDecodeError, json.JSONDecodeError, ValueError, AttributeError) as error:
        raise RefreshError("CANDIDATE_POLICY_INVALID", f"cannot read the profiles: {error}") from error
    if canonical != candidate_policy_bytes:
        raise RefreshError(
            "CANDIDATE_POLICY_NOT_CANONICAL",
            "the candidate profile is not in canonical form (sorted path lists, two-space JSON, one final LF)",
        )
    derived = derive_policy_delta_v3(
        baseline_document, candidate_document,
        lambda path: hashlib.sha256(candidate_blobs[path]).hexdigest() if path in candidate_blobs else None,
    )
    if raw != policy_delta_v3_bytes(derived):
        raise _explain_v3_difference(supplied, derived, baseline_document=baseline_document)
    _check_derived_delta_preconditions(
        derived, base_blobs=base_blobs, candidate_blobs=candidate_blobs, candidate_policy=candidate_policy,
    )
    return _normalized_derived_delta(derived)


def _check_derived_delta_preconditions(
    derived: dict, *, base_blobs: dict[str, bytes], candidate_blobs: dict[str, bytes], candidate_policy,
) -> None:
    """Preconditions a V3 or V4 derivation alone does not imply."""
    folded: dict[str, Any] = {}
    for path in candidate_blobs:
        folded.setdefault(_fold(path), []).append(path)
    for item in derived["include_added"]:
        path = item["path"]
        if path in base_blobs:
            raise RefreshError(
                "POLICY_DELTA_PATH_EXISTS",
                f"{path} already exists in the base tree; a policy delta publishes only new files",
            )
        if len(folded[_fold(path)]) > 1:
            raise RefreshError(
                "POLICY_DELTA_PATH_COLLISION",
                f"{path} collides with {sorted(folded[_fold(path)])} under case and Unicode folding",
            )
    for path in derived["exclude_removed"]:
        if path in candidate_blobs and candidate_policy.resolve(path).disposition == "unclassified":
            raise RefreshError(
                "POLICY_DELTA_UNCLASSIFIED_PATH",
                f"removing the exclusion of {path} leaves it unclassified; include it or keep it excluded",
            )


def _normalized_derived_delta(derived: dict) -> dict:
    """The V1/V2 shape of a derived V3 or V4 delta (path lists, rule-change names)."""
    normalized = {
        "include_added": [item["path"] for item in derived["include_added"]],
        **{key: list(derived[key]) for key in _V3_PATH_LISTS},
        "rule_changes": [entry["key"] for entry in derived["rule_changes"]],
    }
    return dict(sorted(normalized.items()))


# ---------------------------------------------------------------------------
# Policy-delta authority V4: added paths bound to their origin claim (2026-11-02)
# ---------------------------------------------------------------------------
#
# A V3 authority binds every added path to the SHA-256 of its admitted bytes, so
# any edit before the pull request lands -- a hook trimming a final blank line,
# one type annotation -- moves the derived name, the lookup misses, and the path
# needs a whole new admission. The pin bought no safety: once a path lands, an
# edit to it needs only its exact trusted record, never a new admission.
#
# A V4 authority binds each added path to what the admission decided, its origin
# claim, and binds bytes only where the bytes are the claim:
#
# * ``claim`` is derived from the trusted detailed ledger alone by
#   :func:`admission_claim`: the public class, the exact record id, and that
#   record's classification, upstream, upstream revision and upstream licence.
#   The candidate cannot influence it. Changing the record changes the claim,
#   and only a new admission records a new one;
# * ``binding`` is ``"claim"`` or ``"bytes"``. A ``"bytes"`` entry also carries
#   the SHA-256 of the admitted bytes. ``admit_paths.py`` writes it by default
#   for a ``third_party`` origin, a file imported byte-identical from an
#   upstream revision; changing such a file needs a new admission that records
#   it as a LOCAL DELTA (``"claim"``);
# * the removed paths, exclude-list changes and rule changes exactly as V3.
#
# It is stored as ``docs/provenance/policy-deltas-v4/<key>.json``, where the key
# is the SHA-256 of the *selector*: the document with each added entry reduced
# to its path (:func:`policy_delta_v4_key`). The selector depends on the two
# profiles alone, so an edit to an added file leaves the name, and the decision
# it selects, unchanged. The name still only selects: the verifier derives the
# whole document again -- selector, claims and, for ``"bytes"`` entries,
# digests -- and requires the supplied bytes to equal it exactly.

POLICY_DELTA_V4_SCHEMA_VERSION = 4
#: Where the private authority keeps V4 documents, each named ``<sha256 of its selector>.json``.
POLICY_DELTA_V4_DIR = "docs/provenance/policy-deltas-v4"
#: How a V4 authority binds an added path: to its origin claim alone, or to its exact bytes too.
POLICY_DELTA_BINDINGS = ("claim", "bytes")
#: The trusted record fields an origin claim carries besides the public class and the record id.
ADMISSION_CLAIM_RECORD_FIELDS = ("upstream", "upstream_revision", "upstream_license")
_CLAIM_KEYS = frozenset({"classification", "record_id", "record_classification", *ADMISSION_CLAIM_RECORD_FIELDS})


def admission_claim(path: str, record: dict | None) -> dict:
    """The origin claim a V4 authority binds ``path`` to, from its exact trusted record (or none).

    It is the class the gate derives (``_class_for``) and, when that derivation consulted the
    record, the record's id, classification, upstream, upstream revision and upstream licence.
    The admission and the verifier both call this with the same exact record from the trusted
    detailed ledger, so they agree byte for byte while the record is unchanged.
    """
    classification, evidence = _class_for(path, record)
    if classification == "unresolved":
        raise RefreshError(
            "POLICY_DELTA_CLAIM_UNRESOLVED",
            f"{path} has no resolvable origin claim in the trusted detailed ledger; it cannot be admitted",
        )
    consulted = record if record is not None and evidence.get("record_id") is not None else None
    claim: dict = {
        "classification": classification,
        "record_id": consulted["id"] if consulted is not None else None,
        "record_classification": consulted.get("classification") if consulted is not None else None,
    }
    for field in ADMISSION_CLAIM_RECORD_FIELDS:
        claim[field] = consulted.get(field) if consulted is not None else None
    return claim


def policy_delta_v4_selector(baseline_document: dict, candidate_document: dict) -> dict:
    """The claim-free part of a V4 authority: the profile change, each added path by name alone."""
    document = derive_policy_delta_v3(baseline_document, candidate_document, lambda _path: "0" * 64)
    document["schema_version"] = POLICY_DELTA_V4_SCHEMA_VERSION
    document["include_added"] = [item["path"] for item in document["include_added"]]
    return document


def policy_delta_v4_key(baseline_document: dict, candidate_document: dict) -> str:
    """The file name (without ``.json``) of the V4 authority for this profile change."""
    selector = policy_delta_v4_selector(baseline_document, candidate_document)
    return hashlib.sha256(policy_delta_v3_bytes(selector)).hexdigest()


def derive_policy_delta_v4(
    baseline_document: dict,
    candidate_document: dict,
    *,
    digest_of,
    claim_of,
    binding_of,
) -> dict:
    """The V4 authority document for the profile change from ``baseline_document`` to ``candidate_document``.

    ``digest_of(path)`` returns the SHA-256 of the candidate's file (``None`` when the candidate
    does not carry it), ``claim_of(path)`` the path's :func:`admission_claim`, and
    ``binding_of(path)`` ``"claim"`` or ``"bytes"``. Raises ``RefreshError`` as
    ``derive_policy_delta_v3`` does, and for an unknown binding or an unresolvable claim.
    """
    document = policy_delta_v4_selector(baseline_document, candidate_document)
    added = []
    for path in document["include_added"]:
        digest = digest_of(path)
        if digest is None:
            raise RefreshError(
                "POLICY_DELTA_ADDED_PATH_MISSING",
                f"the candidate profile publishes {path}, which the candidate tree does not carry",
            )
        binding = binding_of(path)
        if binding not in POLICY_DELTA_BINDINGS:
            raise RefreshError("POLICY_DELTA_AUTHORITY_INVALID", f"{path} has unknown binding {binding!r}")
        entry: dict = {"path": path, "binding": binding, "claim": claim_of(path)}
        if binding == "bytes":
            entry["sha256"] = digest
        added.append(entry)
    document["include_added"] = added
    return document


def _v4_added_entry_valid(item: object) -> bool:
    if not isinstance(item, dict) or item.get("binding") not in POLICY_DELTA_BINDINGS:
        return False
    keys = {"path", "binding", "claim"} | ({"sha256"} if item["binding"] == "bytes" else set())
    if set(item) != keys or (item["binding"] == "bytes" and not _is_sha256(item["sha256"])):
        return False
    claim = item["claim"]
    return (
        isinstance(claim, dict) and set(claim) == _CLAIM_KEYS
        and isinstance(claim["classification"], str) and claim["classification"] != "unresolved"
        and (claim["record_id"] is None or isinstance(claim["record_id"], str))
    )


def _read_policy_delta_v4_document(raw: bytes) -> dict:
    """Parse a V4 authority strictly; the shape only, not its truth against any profile."""
    return _read_derived_delta_document(
        raw,
        version=POLICY_DELTA_V4_SCHEMA_VERSION,
        added_entry_valid=_v4_added_entry_valid,
        added_entry_shape=(
            "include_added entries carry exactly a path, a binding (claim or bytes), a claim with "
            f"{sorted(_CLAIM_KEYS)}, and a lowercase sha256 for a bytes binding only"
        ),
    )


def is_policy_delta_v4(raw: bytes) -> bool:
    """True when ``raw`` declares itself a V4 authority (it may still be invalid)."""
    try:
        document = json.loads(raw.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError):
        return False
    return isinstance(document, dict) and document.get("schema_version") == POLICY_DELTA_V4_SCHEMA_VERSION


def is_derived_policy_delta(raw: bytes) -> bool:
    """True for a V3 or V4 authority: the verifier derives it from the profiles, with no blessed copy."""
    return is_policy_delta_v3(raw) or is_policy_delta_v4(raw)


def _explain_v4_difference(supplied: dict, derived: dict, *, baseline_document: dict) -> RefreshError:
    """Name the first way an approved V4 change differs from this candidate's change."""
    approved = {item["path"]: item for item in supplied["include_added"]}
    actual = {item["path"]: item for item in derived["include_added"]}
    if set(approved) == set(actual):
        for path in sorted(approved):
            want, have = approved[path], actual[path]
            for field in sorted(_CLAIM_KEYS):
                if want["claim"][field] != have["claim"][field]:
                    return RefreshError(
                        "POLICY_DELTA_CLAIM_MISMATCH",
                        f"{path}: the admission recorded {field} {want['claim'][field]!r}, but the trusted "
                        f"ledger now gives {have['claim'][field]!r}; an origin claim changes only through "
                        "a new admission",
                    )
            if want.get("sha256") != have.get("sha256"):
                return RefreshError(
                    "POLICY_DELTA_ADDED_BYTES_MISMATCH",
                    f"{path} was admitted as a byte-identical import (sha256 {want['sha256']}) and now "
                    f"carries sha256 {have['sha256']}; restore the imported bytes, or admit it again as a "
                    "LOCAL DELTA",
                )

    # Path sets, list preconditions and rule values: the V3 explanation, with each added entry
    # (whose claim and binding are compared above) reduced to its path and one placeholder digest.
    def as_v3(document: dict) -> dict:
        return {**document, "include_added": [
            {"path": item["path"], "sha256": "0" * 64} for item in document["include_added"]
        ]}
    return _explain_v3_difference(as_v3(supplied), as_v3(derived), baseline_document=baseline_document)


def verify_policy_delta_v4(
    raw: bytes,
    *,
    baseline_policy_bytes: bytes,
    candidate_policy_bytes: bytes,
    base_blobs: dict[str, bytes],
    candidate_blobs: dict[str, bytes],
    candidate_policy,
    claim_of,
) -> dict:
    """Check a V4 authority against this exact candidate, base and trusted ledger; return the normalized delta.

    ``claim_of(path)`` is :func:`admission_claim` over the trusted detailed ledger's exact
    record for ``path``. The supplied document chooses only each added path's binding; every
    other byte is derived here and must match.
    """
    supplied = _read_policy_delta_v4_document(raw)
    try:
        baseline_document = json.loads(baseline_policy_bytes.decode("utf-8"))
        candidate_document = json.loads(candidate_policy_bytes.decode("utf-8"))
        canonical = canonical_profile_bytes(candidate_document)
    except (UnicodeDecodeError, json.JSONDecodeError, ValueError, AttributeError) as error:
        raise RefreshError("CANDIDATE_POLICY_INVALID", f"cannot read the profiles: {error}") from error
    if canonical != candidate_policy_bytes:
        raise RefreshError(
            "CANDIDATE_POLICY_NOT_CANONICAL",
            "the candidate profile is not in canonical form (sorted path lists, two-space JSON, one final LF)",
        )
    bindings = {item["path"]: item["binding"] for item in supplied["include_added"]}
    derived = derive_policy_delta_v4(
        baseline_document, candidate_document,
        digest_of=lambda path: hashlib.sha256(candidate_blobs[path]).hexdigest() if path in candidate_blobs else None,
        claim_of=claim_of,
        # A path the approval does not name is derived claim-bound; the path sets then differ.
        binding_of=lambda path: bindings.get(path, "claim"),
    )
    if raw != policy_delta_v3_bytes(derived):
        raise _explain_v4_difference(supplied, derived, baseline_document=baseline_document)
    _check_derived_delta_preconditions(
        derived, base_blobs=base_blobs, candidate_blobs=candidate_blobs, candidate_policy=candidate_policy,
    )
    return _normalized_derived_delta(derived)


def verify_derived_policy_delta(
    raw: bytes,
    *,
    baseline_policy_bytes: bytes,
    candidate_policy_bytes: bytes,
    base_blobs: dict[str, bytes],
    candidate_blobs: dict[str, bytes],
    candidate_policy,
    claim_of,
) -> dict:
    """Verify a V3 (byte-bound) or V4 (claim-bound) authority, whichever ``raw`` declares."""
    if is_policy_delta_v4(raw):
        return verify_policy_delta_v4(
            raw, baseline_policy_bytes=baseline_policy_bytes, candidate_policy_bytes=candidate_policy_bytes,
            base_blobs=base_blobs, candidate_blobs=candidate_blobs, candidate_policy=candidate_policy,
            claim_of=claim_of,
        )
    return verify_policy_delta_v3(
        raw, baseline_policy_bytes=baseline_policy_bytes, candidate_policy_bytes=candidate_policy_bytes,
        base_blobs=base_blobs, candidate_blobs=candidate_blobs, candidate_policy=candidate_policy,
    )


def _control_path(root: Path, relative: str, *, code: str) -> Path:
    """Return ``root/relative``, refusing any symlinked component below ``root``.

    The generated control files live at fixed, policy-named paths inside the
    candidate worktree.  A candidate that turns one of those names -- or a
    directory on the way to one -- into a symlink would redirect a mechanical
    write to a path the operator never named.  Containment already refuses a
    redirect that *leaves* the worktree; this refuses the alias itself, so a
    generated control always lands on the literal path the policy names and
    can never be steered onto another candidate file.
    """
    current = root
    for part in PurePosixPath(relative).parts:
        current = current / part
        if current.is_symlink():
            raise RefreshError(
                code,
                f"candidate control path {relative} is a symlink or lies below one",
            )
    return current


def _write_controls_atomic(writes: list[tuple[Path, bytes]], *, code: str) -> None:
    """Transactionally replace a group of generated control files.

    All bytes are computed by the caller before this helper runs.  The helper
    creates every parent directory, stages every file next to its target,
    promotes the staged files one by one with ``os.replace``, and attempts to
    roll the already-promoted files back to their original bytes if any
    promotion fails.

    This is staged multi-file replacement with rollback on *detected*
    promotion failure -- not crash/power-loss durability, and not a guarantee
    of complete-old-or-complete-new under every OS/storage failure: if the
    rollback itself fails, or on power loss or a crash between promotions, the
    worktree can hold a hybrid.  That residual is fail-closed downstream rather
    than trusted: the external attestation re-validates the ledger/export/policy
    digest cross-checks, so partially written controls are rejected instead of
    being read as authority.  No fsync durability is claimed.

    Every target must be absent or a regular file.  A symlink -- or any other
    non-regular entry -- is refused rather than followed, so a generated
    control file is never written through an alias to some other path.  The
    staging file is created inside the target's own directory and written
    through the descriptor ``tempfile`` opened for it, never reopened by name,
    so no window exists in which the staged path could be swapped between
    creation and write.

    The bytes written are the generated public control artifacts: the
    provenance ledger, the export manifest, and (for admission) the extended
    publication policy.  Each is derived only from the external trusted inputs
    and the candidate tree's own *public* blobs, and each is committed to the
    public repository verbatim, so no private material can reach a staged
    file.  ``tools/test_provenance_ledger.py`` asserts that payload provenance
    and these alias/cleanup properties directly, rather than asserting them
    here in prose.
    """
    if not writes:
        return
    resolved: list[tuple[Path, bytes]] = []
    for target, content in writes:
        if not isinstance(content, bytes):
            raise RefreshError(code, "atomic output content must be bytes")
        if target.is_symlink():
            raise RefreshError(code, "atomic output target is a symlink")
        absolute = target.resolve()
        if absolute.exists() and not absolute.is_file():
            raise RefreshError(code, "atomic output target is not a regular file")
        if any(absolute == other for other, _ in resolved):
            raise RefreshError(code, "atomic output group repeats a target file")
        resolved.append((absolute, content))
    originals: list[tuple[Path, bytes | None]] = []
    staged: list[tuple[Path, Path]] = []
    try:
        for target, _ in resolved:
            target.parent.mkdir(parents=True, exist_ok=True)
            originals.append((target, target.read_bytes() if target.exists() else None))
        for target, content in resolved:
            with tempfile.NamedTemporaryFile(
                prefix=".provenance-stage-", suffix=".tmp", dir=str(target.parent),
                mode="wb", delete=False,
            ) as handle:
                # Register the staged path *before* writing to it: a failed or
                # partial write must still be swept by the ``finally`` below,
                # never left beside the control file it was staging for.
                staged.append((target, Path(handle.name)))
                handle.write(content)
        promoted: list[Path] = []
        try:
            for target, temporary_path in staged:
                os.replace(temporary_path, target)
                promoted.append(target)
        except OSError as error:
            restore_errors = []
            for target, original in originals:
                if target not in promoted:
                    continue
                try:
                    if original is None:
                        target.unlink(missing_ok=True)
                    else:
                        rollback_path: Path | None = None
                        try:
                            with tempfile.NamedTemporaryFile(
                                prefix=".provenance-rollback-", suffix=".tmp",
                                dir=str(target.parent), mode="wb", delete=False,
                            ) as handle:
                                rollback_path = Path(handle.name)
                                handle.write(original)
                            os.replace(rollback_path, target)
                        finally:
                            if rollback_path is not None:
                                rollback_path.unlink(missing_ok=True)
                except OSError as restore_error:
                    restore_errors.append(str(restore_error))
            detail = f"{error}"
            if restore_errors:
                detail += "; rollback additionally failed: " + "; ".join(restore_errors)
            raise RefreshError(code, f"cannot write generated public artifacts ({detail})") from error
    finally:
        for _target, temporary_path in staged:
            temporary_path.unlink(missing_ok=True)



def _git(*args: str) -> str:
    result = subprocess.run(
        ["git", *args],
        cwd=ROOT,
        env=isolated_git_env(root=ROOT),
        capture_output=True,
        # Git writes path names as UTF-8 bytes, whatever the host's locale encoding is.
        encoding="utf-8",
        check=True,
    )
    return result.stdout


def _tracked_paths() -> list[str]:
    # NUL-separated, as in _index_blobs: the newline listing C-quotes a non-ASCII name,
    # which then matches no policy path and drops out of the ledger without an error.
    return sorted(path for path in _git("ls-files", "-z").split("\0") if path)


def _index_blobs() -> dict[str, bytes]:
    """Read every index blob in one batch, avoiding a process per file.

    This is the reader the export is computed over: each ``ls-files -s`` record
    is split at its tab (a leading space stays in the path), only blob modes are
    read (a gitlink names a commit, not content of this tree), and a short,
    mismatched or failed ``cat-file`` response raises instead of skipping a path.
    """
    return dict(_index_files(ROOT))


def _implementation_records(implementation_ledger: Path = IMPLEMENTATION_LEDGER) -> dict[str, dict]:
    """Map exact path -> record from the detailed development ledger.

    Fail-closed by construction: a record is honored only when the path appears
    verbatim in one of the record's ``paths`` entries.  Wildcard patterns such as
    ``tools/*`` are deliberately never expanded; a newly added tool therefore
    cannot inherit an old blanket authorship attestation without an explicit,
    path-specific record of its own.
    """
    if not implementation_ledger.is_file():
        return {}
    data = json.loads(implementation_ledger.read_text(encoding="utf-8"))
    records: dict[str, dict] = {}
    for record in data.get("records", []):
        if not isinstance(record, dict):
            continue
        for path in record.get("paths", []):
            if isinstance(path, str) and "*" not in path:
                records[path] = record
    return records


#: Deterministic non-implementation rules.  These describe what a file *is* by
#: its path shape (documentation, configuration, synthetic fixture, public
#: metadata) and need no path-specific ledger record.  They are deliberately
#: narrow: a path that matches none of them is implementation-bearing or
#: otherwise substantive, and that case requires explicit evidence.
DOCUMENTATION_SUFFIXES = (".md", ".txt")
DOCUMENTATION_NAMES = frozenset({"README.md", "NOTICE.md", "LICENSE"})
CONFIGURATION_SUFFIXES = (".json", ".jsonc", ".yaml", ".yml", ".toml", ".lock", ".prisma")
CONFIGURATION_PREFIXES = (".github/", "mk/")
CONFIGURATION_NAMES = frozenset({
    ".clang-format", ".clangd", ".editorconfig", ".gitattributes", ".gitignore", "Makefile",
})

#: Suffixes whose content is project implementation rather than documentation,
#: configuration, or synthetic fixtures.  Used to name the fail-closed outcome
#: precisely; the classification decision itself simply defaults to
#: ``unresolved`` for anything the deterministic rules do not cover.
IMPLEMENTATION_SUFFIXES = frozenset({
    ".c", ".h", ".cpp", ".hpp", ".cc", ".cxx", ".py", ".ps1", ".sh",
    ".ts", ".tsx", ".mjs", ".mts", ".js", ".css",
})


def is_implementation_path(path: str) -> bool:
    """True when the path's content is project implementation or tooling.

    ``src/`` and ``tools/`` are implementation by location; other paths count
    when they carry a source/script suffix.  ``mk/`` and root ``Makefile`` are
    build configuration and are deliberately not counted here.
    """
    if path.startswith(("src/", "tools/")):
        return True
    return PurePosixPath(path).suffix.lower() in IMPLEMENTATION_SUFFIXES


def _is_configuration_path(path: str) -> bool:
    """Narrow deterministic configuration rule.

    Matches CI/template prefixes (``.github/``), build fragments (``mk/``),
    configuration extensions, well-known configuration filenames, dotfiles, and
    config-shaped files. Source-bearing suffixes remain implementation even
    beside configuration files.
    """
    if path.startswith(CONFIGURATION_PREFIXES):
        return True
    if path.endswith(CONFIGURATION_SUFFIXES):
        return True
    name = PurePosixPath(path).name
    if name in CONFIGURATION_NAMES:
        return True
    if name.startswith("."):
        return True
    return ".config." in name and name.count(".") >= 2


MISSING_RECORD_EVIDENCE = {
    "source": "missing path-specific provenance record",
    "statement": (
        "no path-specific record exists in the detailed implementation ledger; "
        "independent authorship or derivation cannot be attested without one"
    ),
}


def _record_independent_class(path: str) -> tuple[str, dict] | None:
    """Return the class for a path decided *before* any record is consulted.

    These paths are classified by the path itself, so a detailed record must
    not change the evidence attached to them.  Both the full generator and the
    refresh path consult this first, which is what keeps them agreeing: when
    they disagreed, an otherwise-identical entry was reported by the verifier
    as CLAIM_UNBACKED because one path emitted a record_id and the other did
    not.
    """
    if path == "font/README.md":
        return "reviewed_documentation", {
            "source": "public documentation review",
            "statement": "generic user-supplied optional font instructions; unresolved font binaries and license packet are excluded",
        }
    return None


def _class_for(path: str, record: dict | None, blobs: dict[str, bytes] | None = None) -> tuple[str, dict]:
    """The public class and evidence of ``path``: its exact record's, or the deterministic one.

    ``blobs`` (the tree the entry describes) lets a path of the test-file class rule's shape
    with no record carry the rule's evidence, which is given only when the rule admits those
    bytes; without ``blobs``, or when the rule refuses them, such a path gets the census
    evidence every unrecorded test path had before the rule. The class is the same either way.
    """
    fixed = _record_independent_class(path)
    if fixed is not None:
        return fixed
    if record:
        classification = record.get("classification")
        evidence = {
            "source": "docs/provenance/IMPLEMENTATION_PROVENANCE.json",
            "record_id": record.get("id"),
            "evidence_tier": record.get("evidence_tier"),
        }
        if classification in ("derived-translated", "upstream-third-party"):
            upstream = record.get("upstream") or "documented upstream family"
            return "upstream_derived", {**evidence, "upstream": upstream,
                                         "upstream_paths": record.get("upstream_paths", []),
                                         "upstream_revision": record.get("upstream_revision"),
                                         "license": record.get("upstream_license") or "see NOTICE.md",
                                         "modification_status": public_label(classification)}
        if classification == "derived-data":
            return "generated_from_public_source", {**evidence, "generator": "documented public-source data path",
                                                       "source_family": record.get("upstream") or "public PSP data"}
        # A project-owned generated artifact: emitted by a tracked generator
        # from tracked public project inputs, so it is recomputable rather
        # than hand-authored.  Without this branch the classification had no
        # mapping at all and fell through to the fail-closed "unresolved",
        # which stopped the generator from writing any ledger.
        if classification == "generated-project-owned":
            return "generated_from_public_source", {**evidence,
                                                    "generator": "project-owned generator; recomputable from tracked public inputs",
                                                    "source_family": "tracked public project inputs"}
        if classification == "unresolved":
            return "unresolved", {**evidence, "reason": "implementation ledger marks provenance unresolved"}
        if classification in ("behavior-informed", "project-authored-independent"):
            return "project_authored_attested", {**evidence, "authorship": public_label(classification),
                                                   "upstream_attribution": record.get("upstream")}

    # A path of the test-file class rule's shape with no exact record that the rule admits:
    # the attestation accepts it only while the rule still admits it (at every head once the
    # ledger lists it so), so its evidence says that rule, not a path review, stands behind it.
    if blobs is not None and is_rule_test_path(path) and rule_admits_test_file(path, blobs):
        return "synthetic_fixture", dict(TEST_RULE_EVIDENCE)
    # The root ``fixtures/`` prefix stays while a trusted base can still carry the tree there:
    # a refresh classes the base's entries with this rule too.
    if path.startswith(("fixtures/", "tests/fixtures/")) or (
        "/test_" in path and not _FORM_PATH.fullmatch(path)
    ):
        return "synthetic_fixture", {"source": "path-reviewed fixture/test census",
                                      "statement": "fixture or test data is synthetic and contains no retail bytes"}
    if path.startswith("docs/") or path.endswith(DOCUMENTATION_SUFFIXES) or path in DOCUMENTATION_NAMES:
        return "reviewed_documentation", {"source": "public documentation review", "statement": "generic/public documentation; no private operational evidence"}
    if path.startswith("assets/titles/"):
        return "public_factual_metadata", {"source": "title-manifest schema and public PSP metadata review",
                                            "statement": "manifest contains user-supplied title metadata, not retail content"}
    if _is_configuration_path(path):
        return "reviewed_configuration", {"source": "configuration review", "statement": "configuration or dependency metadata reviewed for public release"}
    # Fail closed: no specific record and no deterministic non-implementation
    # rule.  An implementation-bearing path must never receive a blanket
    # ``project_authored_attested`` attestation merely because it is unrecorded.
    return "unresolved", dict(MISSING_RECORD_EVIDENCE)


def build_ledger(
    output: Path = DEFAULT_OUTPUT,
    *,
    implementation_ledger: Path = IMPLEMENTATION_LEDGER,
) -> dict:
    if not implementation_ledger.is_file():
        raise RuntimeError(
            "detailed development provenance ledger is not present; the checked-in public ledger "
            "is release evidence and must not be regenerated from broad defaults"
        )
    if output.resolve() == DEFAULT_OUTPUT.resolve():
        # The committed ledger is the claims form the hosted generator derives
        # (tools/provenance_refresh.py); this development ledger is hashed and its
        # claims come from the in-tree detailed ledger, so it is never that file.
        raise RuntimeError(
            "refusing to overwrite the committed public ledger; pass --output, and refresh the "
            "committed ledger with tools/provenance_refresh.py"
        )
    policy = json.loads(POLICY_PATH.read_text(encoding="utf-8"))
    included = set(policy.get("include_paths", []))
    tracked = _tracked_paths()
    records = _implementation_records(implementation_ledger)
    blobs = _index_blobs()
    entries: list[dict] = []
    for path in tracked:
        if path not in included:
            continue
        classification, evidence = _class_for(path, records.get(path), blobs)
        entry = {
            "path": path,
            "classification": classification,
            "evidence": evidence,
        }
        if path not in ("assets/public_provenance_ledger.json", "PUBLIC_EXPORT.json"):
            # The index blob is the content: a worktree file is never mixed in, and a tracked
            # path deleted from the worktree is still hashed from the index.
            if path not in blobs:
                raise RuntimeError(f"tracked path has no index blob: {path}")
            entry["sha256"] = hashlib.sha256(blobs[path]).hexdigest()
        entries.append(entry)
    unresolved = sorted(e["path"] for e in entries if e["classification"] == "unresolved")
    if unresolved:
        shown = ", ".join(unresolved[:10])
        if len(unresolved) > 10:
            shown += f" ... and {len(unresolved) - 10} more"
        raise RuntimeError(
            "refusing to generate public provenance evidence while included path(s) have "
            "no path-specific provenance record ("
            f"{len(unresolved)} unresolved): {shown}"
        )
    document = {
        "schema_version": 1,
        "generated_by": "tools/provenance_ledger.py",
        "policy_profile": policy.get("name"),
        "classification_vocabulary": sorted(ALLOWED_CLASSES),
        "entries": entries,
    }
    output.parent.mkdir(parents=True, exist_ok=True)
    _write_json_document(output, document)
    return document


#: Schema of the committed ledger that carries claims only (#1673). Its entries hold
#: ``path``, ``classification`` and ``evidence`` and no ``sha256``, so editing a public
#: file no longer rewrites a ledger line that every other pull request also touches.
#: Content binding does not depend on it: the hosted attestation regenerates the hashed
#: ledger from the candidate's blobs and the trusted authority, and requires the committed
#: claims to equal :func:`claims_ledger` of that output byte for byte.
CLAIMS_LEDGER_SCHEMA_VERSION = 2


def claims_ledger(document: dict) -> dict:
    """Return the claims-only committed form of a hashed ledger document.

    Every tool that writes ``assets/public_provenance_ledger.json`` writes this form. It
    drops each entry's ``sha256`` and the ``refresh`` and ``admission`` audit blocks: a block
    names one candidate tree, so it rewrote the same lines on every landing, and it cannot
    reconcile against a claims ledger anyway. The verifier compares a committed claims ledger
    with this function's output for the hashed ledger it generates.
    """
    claims = json.loads(json.dumps(document, ensure_ascii=False))
    claims["schema_version"] = CLAIMS_LEDGER_SCHEMA_VERSION
    claims.pop("refresh", None)
    claims.pop("admission", None)
    for entry in claims.get("entries", []):
        if isinstance(entry, dict):
            entry.pop("sha256", None)
    returned: dict[str, Any] = claims
    return returned


def claims_ledger_bytes(document: dict) -> bytes:
    """The committed bytes of :func:`claims_ledger`."""
    return _canonical_json_bytes(claims_ledger(document))


def is_claims_ledger(document: dict) -> bool:
    """True when ``document`` declares the claims-only committed schema."""
    return isinstance(document, dict) and document.get("schema_version") == CLAIMS_LEDGER_SCHEMA_VERSION


def validate_ledger(document: dict, *, require_hashes: bool = True, require_resolved: bool = False) -> list[str]:
    errors: list[str] = []
    entries = document.get("entries")
    if not isinstance(entries, list):
        return ["ledger entries must be a list"]
    # A claims ledger carries no hash at all: a half-converted file, some entries hashed and
    # some not, is refused rather than read as either form.
    claims_form = is_claims_ledger(document)
    if claims_form:
        require_hashes = False
        for entry in entries:
            if isinstance(entry, dict) and "sha256" in entry:
                errors.append(f"claims ledger carries a content hash for {entry.get('path')}")
    seen: set[str] = set()
    for entry in entries:
        if not isinstance(entry, dict) or not isinstance(entry.get("path"), str):
            errors.append("ledger contains malformed entry")
            continue
        path = entry["path"]
        if path in seen:
            errors.append(f"duplicate ledger path: {path}")
        seen.add(path)
        if entry.get("classification") not in ALLOWED_CLASSES:
            errors.append(f"unsupported provenance class for {path}")
        if require_resolved and entry.get("classification") == "unresolved":
            errors.append(f"unresolved provenance is not release evidence: {path}")
        if not isinstance(entry.get("evidence"), dict) or not entry["evidence"]:
            errors.append(f"missing explicit provenance evidence for {path}")
        if require_hashes and path not in ("assets/public_provenance_ledger.json", "PUBLIC_EXPORT.json"):
            digest = entry.get("sha256")
            if not isinstance(digest, str) or len(digest) != 64:
                errors.append(f"missing content hash for {path}")
    return errors


class RefreshError(RuntimeError):
    """A fail-closed error raised by the trusted refresh workflow."""

    def __init__(self, code: str, message: str) -> None:
        super().__init__(message)
        self.code = code


@dataclass(frozen=True)
class _TreeSnapshot:
    """The immutable Git-tree view used by a refresh operation."""

    repo_root: Path
    selector: str
    tree_sha: str
    blobs: dict[str, bytes]
    worktree_root: Path | None = None


def _canonical_json_bytes(document: dict) -> bytes:
    return (json.dumps(document, indent=2, ensure_ascii=False) + "\n").encode("utf-8")


def _git_at(repo_root: Path, *args: str) -> bytes:
    result = subprocess.run(
        ["git", *args],
        cwd=repo_root,
        env=isolated_git_env(root=repo_root),
        capture_output=True,
        check=False,
    )
    if result.returncode:
        detail = result.stderr.decode("utf-8", errors="replace").strip()
        raise RefreshError("GIT_ERROR", detail or f"git {' '.join(args)} failed")
    return result.stdout


def _tree_blobs(repo_root: Path, tree_sha: str) -> dict[str, bytes]:
    """Read a complete immutable tree using Git's object database."""

    raw = _git_at(repo_root, "ls-tree", "-r", "-z", "--full-tree", tree_sha)
    requests: list[tuple[str, str]] = []
    seen_paths: set[str] = set()
    for item in raw.split(b"\0"):
        if not item:
            continue
        try:
            metadata, raw_path = item.split(b"\t", 1)
            mode, kind, object_id = metadata.split()
        except ValueError as error:
            raise RefreshError("TRUSTED_TREE_INVALID", "Git tree contains a malformed entry") from error
        if kind != b"blob":
            raise RefreshError("TRUSTED_TREE_INVALID", "refresh supports regular Git blobs only")
        # A symlink is a blob too (mode 120000) whose content is its target, so its bytes are not
        # a file's.  provenance_attest_verify refuses the same tree (#3658).
        if mode not in (b"100644", b"100755"):
            raise RefreshError(
                "TRUSTED_TREE_INVALID",
                "tree contains a non-regular file (symlink or special mode); refresh reads regular "
                "file content only",
            )
        try:
            path = raw_path.decode("utf-8")
        except UnicodeDecodeError as error:
            raise RefreshError("TRUSTED_TREE_INVALID", "Git tree contains a non-UTF-8 path") from error
        if not path or path in seen_paths:
            raise RefreshError("TRUSTED_TREE_INVALID", "Git tree contains a duplicate or empty path")
        seen_paths.add(path)
        requests.append((path, object_id.decode("ascii")))

    if not requests:
        return {}

    proc = subprocess.Popen(
        ["git", "cat-file", "--batch"], cwd=repo_root,
        env=isolated_git_env(root=repo_root),
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )
    assert proc.stdin and proc.stdout
    stdout, stderr = proc.communicate(("".join(f"{oid}\n" for _, oid in requests)).encode("ascii"))
    if proc.returncode:
        detail = stderr.decode("utf-8", errors="replace").strip()
        raise RefreshError("GIT_ERROR", detail or "git cat-file --batch failed")

    blobs: dict[str, bytes] = {}
    position = 0
    for path, _ in requests:
        header_end = stdout.find(b"\n", position)
        if header_end < 0:
            raise RefreshError("TRUSTED_TREE_INVALID", "Git returned a truncated blob response")
        header = stdout[position:header_end].split()
        position = header_end + 1
        if len(header) < 3 or header[1] != b"blob":
            raise RefreshError("TRUSTED_TREE_INVALID", "Git tree contains a missing or non-blob object")
        try:
            size = int(header[2])
        except ValueError as error:
            raise RefreshError("TRUSTED_TREE_INVALID", "Git returned a malformed blob size") from error
        content = stdout[position:position + size]
        if len(content) != size:
            raise RefreshError("TRUSTED_TREE_INVALID", "Git returned a truncated blob")
        blobs[path] = content
        position += size + 1  # the batch protocol terminates each blob with LF
    return blobs


def _path_is_within(path: Path, root: Path, *, resolve: bool) -> bool:
    try:
        candidate = path.resolve() if resolve else path.absolute()
        base = root.resolve() if resolve else root.absolute()
        candidate.relative_to(base)
        return True
    except (OSError, ValueError):
        return False


def _resolve_tree_selector(
    selector: str,
    *,
    default_repo: Path,
    role: str,
) -> _TreeSnapshot:
    """Resolve a clean worktree or Git tree-ish to exact blob bytes."""

    selector_path = Path(selector)
    worktree_root: Path | None = None
    repo_root = default_repo.resolve()
    git_selector = selector
    if selector_path.exists():
        if not selector_path.is_dir():
            raise RefreshError(f"{role.upper()}_TREE_INVALID", f"{role} tree selector is not a directory")
        try:
            repo_root = Path(
                _git_at(selector_path, "rev-parse", "--show-toplevel")
                .decode("utf-8")
                .strip()
            ).resolve()
        except (UnicodeDecodeError, OSError) as error:
            raise RefreshError(f"{role.upper()}_TREE_INVALID", f"cannot resolve {role} worktree") from error
        status = _git_at(repo_root, "status", "--porcelain=v1", "--untracked-files=all").decode(
            "utf-8", errors="replace"
        ).strip()
        if status:
            raise RefreshError(
                f"{role.upper()}_TREE_DIRTY",
                f"{role} worktree must be clean before its tree can be trusted",
            )
        worktree_root = repo_root
        git_selector = "HEAD"

    try:
        tree_sha = _git_at(repo_root, "rev-parse", f"{git_selector}^{{tree}}").decode("ascii").strip()
    except (UnicodeDecodeError, RefreshError) as error:
        if isinstance(error, RefreshError):
            raise RefreshError(
                f"{role.upper()}_TREE_INVALID", f"cannot resolve {role} tree selector"
            ) from error
        raise RefreshError(f"{role.upper()}_TREE_INVALID", f"cannot resolve {role} tree selector") from error
    if len(tree_sha) != 40:
        raise RefreshError(f"{role.upper()}_TREE_INVALID", f"{role} selector did not resolve to a Git tree")
    return _TreeSnapshot(
        repo_root=repo_root,
        selector=selector,
        tree_sha=tree_sha,
        blobs=_tree_blobs(repo_root, tree_sha),
        worktree_root=worktree_root,
    )


def _read_json_file(path: Path, *, code: str) -> dict:
    try:
        document = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
        raise RefreshError(code, "trusted input is missing, unreadable, or invalid JSON") from error
    if not isinstance(document, dict):
        raise RefreshError(code, "trusted input must be a JSON object")
    return document


def _exact_path(path: object, *, code: str) -> str:
    if not isinstance(path, str) or not path:
        raise RefreshError(code, "authorization must name a non-empty exact path")
    if "\\" in path or path.startswith("/") or PurePosixPath(path).is_absolute():
        raise RefreshError(code, f"path is not a repository-relative POSIX path: {path!r}")
    # Brackets are valid literal path characters in dynamic route paths.
    # dynamic route directory named ``[id]``).  Only glob operators are
    # treated as wildcard authorization here; bracketed paths are still
    # required to match an exact path in the trusted tree.
    if any(character in path for character in "*?"):
        raise RefreshError(code, f"wildcard authorization is forbidden: {path!r}")
    pure = PurePosixPath(path)
    if pure.as_posix() != path or any(part in ("", ".", "..") for part in pure.parts):
        raise RefreshError(code, f"path is not an exact file path: {path!r}")
    return path


def _external_input(path: Path, *, candidate_root: Path, label: str) -> Path:
    """Require a trusted input to be outside both lexical and resolved candidate paths."""

    if not path.is_file():
        raise RefreshError("TRUSTED_INPUT_MISSING", f"{label} is unavailable")
    if _path_is_within(path, candidate_root, resolve=False) or _path_is_within(path, candidate_root, resolve=True):
        raise RefreshError("TRUSTED_INPUT_CANDIDATE_CONTROLLED", f"{label} is inside the candidate tree")
    return path.resolve()


def _ledger_entry_map(document: dict, *, label: str) -> dict[str, dict]:
    entries = document.get("entries")
    if not isinstance(entries, list):
        raise RefreshError("TRUSTED_LEDGER_INVALID", f"{label} does not contain public ledger entries")
    result: dict[str, dict] = {}
    for entry in entries:
        if not isinstance(entry, dict):
            raise RefreshError("TRUSTED_LEDGER_INVALID", f"{label} contains a malformed entry")
        path = _exact_path(entry.get("path"), code="TRUSTED_LEDGER_INVALID")
        if path in result:
            raise RefreshError("TRUSTED_LEDGER_INVALID", f"{label} contains duplicate path {path}")
        result[path] = entry
    return result


def _validate_public_snapshot(
    document: dict,
    *,
    tree: _TreeSnapshot,
    policy,
    label: str,
) -> dict[str, dict]:
    if is_claims_ledger(document):
        # A claims ledger binds no bytes, so it can never anchor a refresh. The committed
        # ledger is in this form; a trusted snapshot is a hashed generation.
        raise RefreshError(
            "TRUSTED_LEDGER_UNHASHED",
            f"{label} is a claims-only ledger (schema {CLAIMS_LEDGER_SCHEMA_VERSION}) and binds no content; "
            "pass a hashed trusted snapshot or the detailed ledger",
        )
    errors = validate_ledger(document, require_hashes=True, require_resolved=True)
    if errors:
        raise RefreshError("TRUSTED_LEDGER_INVALID", f"{label}: {errors[0]}")
    if document.get("policy_profile") not in (None, policy.name):
        raise RefreshError("TRUSTED_LEDGER_POLICY_MISMATCH", f"{label} names a different policy profile")
    # ``refresh`` is audit ancestry, not an identity claim about the tree that
    # carries this document.  ``refresh-reviewed`` records the trusted tree it
    # read and the candidate tree it read *before* writing the regenerated
    # ledger and export, so a shipped ledger's recorded trees can never equal
    # the tree that then contains those regenerated bytes.  Requiring equality
    # here made every generated snapshot permanently unusable as the next
    # baseline while adding no authority: a snapshot is bound to a tree below,
    # by requiring every non-control entry hash to equal that tree's blob.
    # Content is the anchor; the recorded tree ids stay informational.
    entries = _ledger_entry_map(document, label=label)
    tree_paths = set(tree.blobs)
    included = {
        path for path in tree_paths if policy.resolve(path).disposition == "included"
    }
    for path in sorted(tree_paths - included):
        raise RefreshError(
            "TRUSTED_TREE_PUBLIC_BOUNDARY",
            f"trusted tree contains a path outside the explicitly included public scope: {path}",
        )
    if set(entries) != included:
        missing = sorted(included - set(entries))
        extra = sorted(set(entries) - included)
        detail = f"missing {missing[0]}" if missing else f"unexpected {extra[0]}"
        raise RefreshError("TRUSTED_LEDGER_COVERAGE", f"{label} does not exactly cover the trusted public tree ({detail})")

    for path, entry in entries.items():
        if path in ("assets/public_provenance_ledger.json", "PUBLIC_EXPORT.json"):
            continue
        expected = hashlib.sha256(tree.blobs[path]).hexdigest()
        if entry.get("sha256") != expected:
            raise RefreshError(
                "TRUSTED_LEDGER_TREE_MISMATCH",
                f"{label} hash does not match the trusted tree for {path}",
            )
    return entries


def _detailed_records(document: dict) -> dict[str, dict]:
    records = document.get("records")
    if not isinstance(records, list):
        raise RefreshError("TRUSTED_LEDGER_INVALID", "trusted detailed ledger does not contain records")
    result: dict[str, dict] = {}
    for record in records:
        if not isinstance(record, dict):
            raise RefreshError("TRUSTED_LEDGER_INVALID", "trusted detailed ledger contains a malformed record")
        paths = record.get("paths")
        if not isinstance(paths, list):
            raise RefreshError("TRUSTED_LEDGER_INVALID", "trusted detailed ledger record has no paths list")
        if not isinstance(record.get("id"), str) or not record["id"]:
            raise RefreshError("TRUSTED_LEDGER_INVALID", "trusted detailed ledger record has no stable id")
        for raw_path in paths:
            if not isinstance(raw_path, str):
                raise RefreshError("TRUSTED_LEDGER_INVALID", "trusted detailed ledger contains a non-string path")
            # Patterns remain deliberately inert.  They can never authorize a
            # refresh; an exact path must be present in its own record.
            if any(character in raw_path for character in "*?"):
                continue
            path = _exact_path(raw_path, code="TRUSTED_LEDGER_INVALID")
            if path in result and result[path] != record:
                raise RefreshError("TRUSTED_LEDGER_INVALID", f"duplicate exact detailed record for {path}")
            result[path] = record
    return result


#: The evidence field that carries the public label of a record-backed entry, per public class.
PUBLIC_LABEL_FIELDS = {
    "project_authored_attested": "authorship",
    "upstream_derived": "modification_status",
}

#: The public label each label set gives a record-backed entry, keyed by the trusted record's own
#: classification (docs/provenance/INDEPENDENCE_MODEL.md). The label is derived, never free text,
#: and states no more than the record's class. ``v1`` gave both project-authored classes
#: "independent implementation record" and both upstream classes "modified_or_translated", which
#: overstated a behavior-informed record and a byte-identical import (audit 2026-11-17,
#: F-cb647ba8 and F-a366d392). ``v2`` names the record's class instead. The two sets differ only
#: in this text: a public claim is the classification and the record id, which neither changes.
PUBLIC_LABEL_SETS: dict[str, dict[str, str]] = {
    "v1": {
        "project-authored-independent": "independent implementation record",
        "behavior-informed": "independent implementation record",
        "derived-translated": "modified_or_translated; see trusted record",
        "upstream-third-party": "modified_or_translated; see trusted record",
    },
    "v2": {
        "project-authored-independent": "project-authored-independent record",
        "behavior-informed": "project-authored, behavior-informed record",
        "derived-translated": "modified_or_translated; see trusted record",
        "upstream-third-party": "upstream-third-party record; byte-identical or LOCAL DELTA status is not recorded here",
    },
}

#: The label set the generators emit. The hosted attestation runs the default branch's copy of
#: the verifier, so a new set is accepted (``PUBLIC_LABEL_SETS``) before any generator emits it.
#: ``v1`` stays accepted while a pull request branched before ``v2`` can still carry it.
PUBLIC_LABEL_SET = "v2"


def public_class_of_detailed(record_classification: str) -> str:
    """The public class a record of this detailed classification gives a path (``_class_for``)."""
    classification, _ = _class_for("", {"classification": record_classification, "id": None})
    return classification


def public_label(record_classification: object, label_set: str = PUBLIC_LABEL_SET) -> str | None:
    """The public label ``label_set`` gives an entry backed by a record of this classification."""
    if not isinstance(record_classification, str):
        return None
    return PUBLIC_LABEL_SETS[label_set].get(record_classification)


def _known_public_labels(label_set: str | None = None) -> set[str]:
    sets = [PUBLIC_LABEL_SETS[label_set]] if label_set else list(PUBLIC_LABEL_SETS.values())
    return {label for labels in sets for label in labels.values()}


def _label_field(entry: object) -> str | None:
    """The evidence field that holds ``entry``'s public label, if its class carries one."""
    if not isinstance(entry, dict) or not isinstance(entry.get("classification"), str):
        return None
    return PUBLIC_LABEL_FIELDS.get(entry["classification"])


def public_label_set_of(document: object) -> str:
    """The label set a public ledger's labels belong to, the emitted set first.

    Only the strings a set defines are considered; a document whose labels fit no single set is
    given the emitted set, so the verifier's regeneration reports it as a mismatch.
    """
    used: set[str] = set()
    entries = document.get("entries") if isinstance(document, dict) else None
    known = _known_public_labels()
    for entry in entries if isinstance(entries, list) else []:
        evidence = entry.get("evidence") if isinstance(entry, dict) else None
        field = _label_field(entry)
        if isinstance(evidence, dict) and field and evidence.get(field) in known:
            used.add(evidence[field])
    for label_set in [PUBLIC_LABEL_SET] + sorted(set(PUBLIC_LABEL_SETS) - {PUBLIC_LABEL_SET}):
        if used <= _known_public_labels(label_set):
            return label_set
    return PUBLIC_LABEL_SET


def relabel_public_ledger(document: dict, records: dict[str, dict], label_set: str) -> dict:
    """Give every record-backed entry of ``document`` the label ``label_set`` derives.

    ``records`` maps each exact path to its trusted record. An entry is relabelled only when it
    already carries a label some set defines and its record id is that exact record's, so a
    claim, a record id or any other evidence field never changes here.
    """
    known = _known_public_labels()
    for entry in document.get("entries", []):
        if not isinstance(entry, dict):
            continue
        field = _label_field(entry)
        evidence = entry.get("evidence")
        path = entry.get("path")
        record = records.get(path) if isinstance(path, str) else None
        if not field or not isinstance(evidence, dict) or not isinstance(record, dict):
            continue
        if evidence.get(field) not in known or evidence.get("record_id") != record.get("id"):
            continue
        label = public_label(record.get("classification"), label_set)
        if label is not None:
            evidence[field] = label
    return document


def _refresh_class_for(
    path: str, record: dict | None, *, label_set: str = PUBLIC_LABEL_SET,
) -> tuple[str, dict]:
    fixed = _record_independent_class(path)
    if fixed is not None:
        return fixed
    classification, _ = _class_for(path, record)
    if not record:
        return classification, {"source": "trusted detailed implementation ledger"}
    # Do not copy arbitrary detailed-ledger fields into public evidence.  In
    # particular, upstream paths and operational notes may be private.  The
    # exact record id is retained because it is the machine-comparable trust
    # anchor, while descriptive values remain deliberately generic.
    evidence = {
        "source": "docs/provenance/IMPLEMENTATION_PROVENANCE.json",
        "record_id": record["id"],
        "evidence_tier": record.get("evidence_tier"),
    }
    label = public_label(record.get("classification"), label_set)
    if classification == "project_authored_attested":
        evidence.update({"authorship": label, "upstream_attribution": None})
    elif classification == "upstream_derived":
        evidence.update({
            "upstream": "documented upstream family",
            # The SPDX identifier is public (it is in the file header) and the
            # publication audit checks the header against it.
            "license": record.get("upstream_license") or "see NOTICE.md",
            "modification_status": label,
        })
    elif classification == "generated_from_public_source":
        evidence.update({
            "generator": "documented public-source data path",
            "source_family": "public source data",
        })
    return classification, evidence


def _refresh_class_allowed(path: str, classification: object) -> bool:
    """Return whether a trusted baseline class may be hash-refreshed.

    Implementation classes are allowed only through the trusted detailed
    ledger.  Deterministic classes are allowed only when the path itself still
    resolves to that same deterministic class; a candidate cannot relabel an
    implementation path as configuration or documentation to bypass the
    provenance gate.
    """
    if classification in REFRESHABLE_CLASSES:
        return True
    return (
        classification in DETERMINISTIC_REFRESH_CLASSES
        and _class_for(path, None)[0] == classification
    )


def _ledger_from_detailed(
    *,
    tree: _TreeSnapshot,
    policy,
    records: dict[str, dict],
) -> dict:
    entries: list[dict] = []
    included = sorted(path for path in tree.blobs if policy.resolve(path).disposition == "included")
    for path in included:
        classification, evidence = _refresh_class_for(path, records.get(path))
        if classification == "unresolved":
            raise RefreshError(
                "TRUSTED_PATH_UNQUALIFIED",
                f"trusted detailed ledger has no exact qualifying record for {path}",
            )
        entry = {"path": path, "classification": classification, "evidence": evidence}
        if path not in ("assets/public_provenance_ledger.json", "PUBLIC_EXPORT.json"):
            entry["sha256"] = hashlib.sha256(tree.blobs[path]).hexdigest()
        entries.append(entry)
    document = {
        "schema_version": 1,
        "generated_by": "tools/provenance_ledger.py",
        "policy_profile": policy.name,
        "classification_vocabulary": sorted(ALLOWED_CLASSES),
        "entries": entries,
    }
    errors = validate_ledger(document, require_hashes=True, require_resolved=True)
    if errors:
        raise RefreshError("TRUSTED_LEDGER_INVALID", errors[0])
    return document


def _public_scope(tree: _TreeSnapshot, policy) -> set[str]:
    return {path for path in tree.blobs if policy.resolve(path).disposition == "included"}


def _validate_candidate_against_trusted(
    *,
    candidate: _TreeSnapshot,
    trusted: _TreeSnapshot,
    policy,
    candidate_policy,
    candidate_policy_bytes: bytes,
    refreshed_paths: set[str],
) -> None:
    """Validate the candidate tree under its own (possibly blessed) policy.

    ``policy`` is the baseline trusted policy used to validate the trusted
    side; ``candidate_policy`` is the policy under which the candidate tree and
    its refreshed output will be judged.  They are the same object when no
    policy delta is being crossed, and deliberately distinct when a blessed
    candidate policy is supplied -- the trusted baseline is never validated
    under the new policy, and the candidate tree is never validated under the
    old one.
    """
    if trusted.blobs.get("assets/public_source_profile.json") is None:
        raise RefreshError("TRUSTED_TREE_PUBLIC_BOUNDARY", "trusted tree has no canonical publication policy")
    candidate_blob_policy = candidate.blobs.get("assets/public_source_profile.json")
    if candidate_blob_policy is None:
        raise RefreshError("CANDIDATE_POLICY_MISSING", "candidate tree has no publication policy")
    if candidate_blob_policy != candidate_policy_bytes:
        raise RefreshError(
            "CANDIDATE_POLICY_MISMATCH",
            "candidate policy differs from the blessed candidate policy bytes",
        )

    candidate_paths = set(candidate.blobs)
    trusted_paths = set(trusted.blobs)
    outside_scope = sorted(
        path for path in trusted_paths if policy.resolve(path).disposition != "included"
    )
    if outside_scope:
        raise RefreshError(
            "TRUSTED_TREE_PUBLIC_BOUNDARY",
            f"trusted tree contains a path outside the explicitly included public scope: {outside_scope[0]}",
        )
    # Path-set drift is reported before boundary classification so a candidate
    # that adds a genuinely new path is told to use ``admit-new-reviewed``
    # rather than being misread as a policy-boundary violation.
    added = sorted(candidate_paths - trusted_paths)
    removed = sorted(trusted_paths - candidate_paths)
    if added:
        implementation_added = [
            path for path in added if _admission_requires_implementation(path)
        ]
        if implementation_added:
            raise RefreshError(
                "NEW_PATH_REFUSED",
                f"candidate adds implementation path {implementation_added[0]}; "
                "admit-new-reviewed is the route for a genuinely new exact path",
            )
        raise RefreshError(
            "CANDIDATE_PUBLIC_BOUNDARY",
            f"candidate adds a path outside the trusted tree: {added[0]}; "
            "admit-new-reviewed is the route for a genuinely new exact path",
        )
    if removed:
        raise RefreshError("CANDIDATE_TREE_SCOPE_CHANGED", f"candidate removes a path from the trusted tree: {removed[0]}")
    candidate_outside = sorted(
        path for path in candidate_paths
        if candidate_policy.resolve(path).disposition != "included"
    )
    if candidate_outside:
        raise RefreshError(
            "CANDIDATE_PUBLIC_BOUNDARY",
            "candidate tree contains a path the blessed candidate policy does not include: "
            f"{candidate_outside[0]}",
        )

    if _public_scope(candidate, candidate_policy) != _public_scope(trusted, policy):
        raise RefreshError("CANDIDATE_PUBLIC_BOUNDARY", "candidate public scope differs from the trusted tree")

    for path in sorted(candidate_paths - refreshed_paths):
        if path in ("assets/public_provenance_ledger.json", "PUBLIC_EXPORT.json"):
            # These are the generated outputs of this operation.  Their
            # candidate bytes are intentionally ignored and replaced from the
            # external authority below; they are never trusted as inputs.
            continue
        if path == "assets/public_source_profile.json":
            # The publication policy is a mechanical output too when this
            # refresh crosses a blessed policy delta: its candidate bytes were
            # already bound above to the blessed candidate policy bytes and its
            # ledger entry/export are regenerated from them.  Without a blessed
            # delta the earlier equality check already proved the candidate
            # policy byte-identical to the trusted policy.
            continue
        if candidate.blobs[path] != trusted.blobs[path]:
            raise RefreshError(
                "CANDIDATE_TREE_STALE",
                f"candidate changed unrequested path {path}; refresh paths must be explicit",
            )


def _refresh_document(
    *,
    trusted_document: dict,
    candidate: _TreeSnapshot,
    trusted: _TreeSnapshot,
    policy,
    refreshed_paths: list[str],
    detailed_records: dict[str, dict] | None,
    candidate_policy_bytes: bytes | None = None,
) -> dict:
    if detailed_records is not None:
        baseline_entries = _ledger_entry_map(trusted_document, label="trusted detailed baseline") if "entries" in trusted_document else None
        if baseline_entries is None:
            document = _ledger_from_detailed(tree=trusted, policy=policy, records=detailed_records)
        else:
            document = trusted_document
            for path in refreshed_paths:
                classification, _ = _refresh_class_for(path, detailed_records.get(path))
                upgrades_changed_executable = (
                    trusted.blobs[path] != candidate.blobs[path]
                    and _admission_requires_implementation(path)
                    and path in detailed_records
                    and classification in REFRESHABLE_CLASSES
                )
                if (
                    classification != baseline_entries[path].get("classification")
                    and not upgrades_changed_executable
                ):
                    raise RefreshError("TRUSTED_PATH_UNQUALIFIED", f"detailed record class disagrees for {path}")
    else:
        document = trusted_document

    entries = _ledger_entry_map(document, label="trusted ledger")
    for path in refreshed_paths:
        entry = entries.get(path)
        if entry is None:
            raise RefreshError("TRUSTED_PATH_MISSING", f"trusted ledger has no exact entry for {path}")
        if not _refresh_class_allowed(path, entry.get("classification")):
            raise RefreshError(
                "TRUSTED_PATH_UNQUALIFIED",
                f"{path} has non-implementation provenance class {entry.get('classification')!r}",
            )
        content_changed = trusted.blobs[path] != candidate.blobs[path]
        # A test the test-file class rule admits, with no exact record, keeps its deterministic
        # class across an edit while the rule still admits its new bytes.
        rule_admitted = (
            (detailed_records is None or path not in detailed_records)
            and entry.get("classification") == "synthetic_fixture"
            and rule_admits_test_file(path, candidate.blobs)
        )
        requires_exact_record = (
            content_changed and _admission_requires_implementation(path) and not rule_admitted
        )
        refreshes_implementation = entry.get("classification") in REFRESHABLE_CLASSES
        if refreshes_implementation or requires_exact_record:
            if detailed_records is None:
                raise RefreshError(
                    "TRUSTED_RECORD_REQUIRED",
                    f"changed executable or implementation path requires the trusted detailed ledger: {path}",
                )
            if path not in detailed_records:
                raise RefreshError(
                    "TRUSTED_PATH_MISSING",
                    f"trusted detailed ledger has no exact record for {path}",
                )
        if requires_exact_record:
            if detailed_records is None:
                raise RefreshError(
                    "TRUSTED_RECORD_REQUIRED",
                    f"changed executable or implementation path requires the trusted detailed ledger: {path}",
                )
            classification, _ = _refresh_class_for(path, detailed_records[path])
            if classification not in REFRESHABLE_CLASSES:
                raise RefreshError(
                    "TRUSTED_PATH_UNQUALIFIED",
                    f"exact trusted record for {path} is not implementation-grade",
                )
        if (
            detailed_records is not None
            and path not in detailed_records
            and _class_for(path, None)[0] == "unresolved"
        ):
            raise RefreshError("TRUSTED_PATH_MISSING", f"trusted detailed ledger has no exact record for {path}")

    output = json.loads(json.dumps(document, ensure_ascii=False))
    # A refresh supersedes the ledger's current per-path provenance, so any
    # earlier ``admission`` ancestry block is stale after this operation: the
    # admission transaction audit lives in the external authority and in the
    # commit that carried the admission, not as an indefinitely growing second
    # history inside the canonical ledger.  The ``refresh`` block below records
    # this operation instead.
    output.pop("admission", None)
    output_entries = {entry["path"]: entry for entry in output["entries"]}
    for path in refreshed_paths:
        if detailed_records is not None and path in detailed_records:
            classification, evidence = _refresh_class_for(path, detailed_records[path])
            output_entries[path]["classification"] = classification
            output_entries[path]["evidence"] = evidence
        output_entries[path]["sha256"] = hashlib.sha256(candidate.blobs[path]).hexdigest()
    if candidate_policy_bytes is not None:
        # The publication policy is a mechanical output of this operation when
        # a blessed candidate policy is crossed: its ledger entry must track
        # the blessed bytes the candidate tree carries, not the baseline bytes
        # the trusted snapshot recorded.  The candidate's own ledger entry for
        # the policy is never read, so it cannot authorize anything here.
        policy_entry = output_entries.get("assets/public_source_profile.json")
        if policy_entry is None:
            raise RefreshError("TRUSTED_LEDGER_INVALID", "trusted ledger has no entry for the publication policy")
        policy_entry["sha256"] = hashlib.sha256(candidate_policy_bytes).hexdigest()
    output["refresh"] = {
        "workflow": "refresh-reviewed",
        "trusted_tree": trusted.tree_sha,
        "candidate_tree": candidate.tree_sha,
        "refreshed_paths": refreshed_paths,
    }
    errors = validate_ledger(output, require_hashes=True, require_resolved=True)
    if errors:
        raise RefreshError("REFRESH_OUTPUT_INVALID", errors[0])
    for path, entry in output_entries.items():
        if path in ("assets/public_provenance_ledger.json", "PUBLIC_EXPORT.json"):
            continue
        expected = hashlib.sha256(candidate.blobs[path]).hexdigest()
        if entry.get("sha256") != expected:
            raise RefreshError("REFRESH_OUTPUT_INVALID", f"output hash does not match candidate bytes for {path}")
    returned: dict[str, Any] = output
    return returned


def _refresh_export_bytes(
    *,
    candidate: _TreeSnapshot,
    policy,
    ledger_bytes: bytes,
) -> bytes:
    manifest = candidate.blobs.get("assets/release_manifest.json")
    if manifest is None:
        raise RefreshError("CANDIDATE_MANIFEST_MISSING", "candidate tree has no release manifest")
    if "assets/public_provenance_ledger.json" not in candidate.blobs or "PUBLIC_EXPORT.json" not in candidate.blobs:
        raise RefreshError("CANDIDATE_CONTROL_MISSING", "candidate tree has no public ledger or export control file")
    files = []
    for path, raw in sorted(candidate.blobs.items()):
        if path == "assets/public_provenance_ledger.json":
            raw = ledger_bytes
        elif path == "PUBLIC_EXPORT.json":
            raw = b""
        files.append((path, raw))
    document = _build_export_document(
        policy,
        files,
        candidate_tree=candidate.tree_sha,
        provenance_ledger=ledger_bytes,
        manifest=manifest,
    )
    # Only the policy-derived control form is written; the tree-wide digests and
    # the commit id are recomputed at verification time.  See
    # public_export.build_control_document.
    return _canonical_json_bytes(_build_control_document(document))


def _trusted_claims(trusted_ledger_path: Path):
    """``claim_of`` for a V4 authority: :func:`admission_claim` over the trusted detailed ledger.

    A public snapshot carries no records, so no V4 claim can be derived from it and every
    lookup fails closed.
    """
    document = _read_json_file(trusted_ledger_path, code="TRUSTED_LEDGER_INVALID")
    records = _detailed_records(document) if "records" in document else None

    def claim_of(path: str) -> dict:
        if records is None:
            raise RefreshError(
                "POLICY_DELTA_CLAIM_UNVERIFIABLE",
                "a V4 policy delta binds origin claims, which only the trusted detailed ledger can derive",
            )
        return admission_claim(path, records.get(path))
    return claim_of

def refresh_reviewed(
    *,
    trusted_ledger: Path,
    candidate_tree: str,
    trusted_tree: str,
    paths: list[str],
    output: Path | None = None,
    export_output: Path | None = None,
    trusted_policy: Path,
    trusted_manifest: Path | None = None,
    trusted_baseline_ledger: Path | None = None,
    trusted_candidate_policy: Path | None = None,
    policy_delta_authority: Path | None = None,
) -> dict:
    """Refresh explicit hashes using only external trusted inputs.

    ``trusted_ledger`` may be a release-controlled public ledger snapshot, or an
    external detailed development ledger containing exact ``records``.  The
    latter is converted from the immutable trusted tree; an optional external
    baseline snapshot preserves its existing public entry objects.  No trusted
    input may be read from the candidate tree.

    By default the candidate's publication policy must equal the trusted tree's
    policy.  A refresh may instead cross an *independently blessed* candidate
    policy delta: the executor supplies ``--trusted-candidate-policy`` (the
    exact blessed bytes, never read from the candidate) and
    ``--policy-delta-authority`` (an external document binding the baseline and
    candidate digests plus the exact allowed semantic delta).  The trusted
    baseline is always validated under the baseline policy and the candidate
    output under the blessed candidate policy; only explicit include/exclude
    path-list deltas are representable in V1, and the policy ledger entry plus
    ``PUBLIC_EXPORT.json`` are regenerated from the blessed bytes.
    """

    normalized_paths = sorted({_exact_path(path, code="REFRESH_PATH_NOT_EXACT") for path in paths})
    if not normalized_paths:
        raise RefreshError("REFRESH_PATH_REQUIRED", "at least one exact refresh path is required")
    for path in normalized_paths:
        if path in REFRESH_CONTROL_PATHS:
            raise RefreshError("REFRESH_PATH_FORBIDDEN", f"generated/control path cannot be refreshed: {path}")
        if not is_implementation_path(path) and _class_for(path, None)[0] not in DETERMINISTIC_REFRESH_CLASSES:
            raise RefreshError(
                "REFRESH_PATH_NOT_REFRESHABLE",
                f"refresh-reviewed requires an implementation record or deterministic public path: {path}",
            )
    if trusted_candidate_policy is not None and policy_delta_authority is None:
        raise RefreshError(
            "POLICY_DELTA_ARGUMENT_REQUIRED",
            "--trusted-candidate-policy needs --policy-delta-authority",
        )

    candidate = _resolve_tree_selector(candidate_tree, default_repo=ROOT, role="candidate")
    controlled_root = (candidate.worktree_root or candidate.repo_root).resolve()
    trusted = _resolve_tree_selector(trusted_tree, default_repo=candidate.repo_root, role="trusted")
    if trusted.worktree_root is not None and (
        _path_is_within(trusted.worktree_root, controlled_root, resolve=False)
        or _path_is_within(trusted.worktree_root, controlled_root, resolve=True)
    ):
        raise RefreshError(
            "TRUSTED_TREE_CANDIDATE_CONTROLLED",
            "trusted tree worktree is inside the candidate tree",
        )

    trusted_ledger_path = _external_input(trusted_ledger, candidate_root=controlled_root, label="trusted ledger")
    trusted_policy_path = _external_input(trusted_policy, candidate_root=controlled_root, label="trusted policy")
    trusted_baseline_path = None
    if trusted_baseline_ledger is not None:
        trusted_baseline_path = _external_input(
            trusted_baseline_ledger, candidate_root=controlled_root, label="trusted baseline ledger"
        )
    trusted_manifest_path = None
    if trusted_manifest is not None:
        trusted_manifest_path = _external_input(
            trusted_manifest, candidate_root=controlled_root, label="trusted manifest"
        )

    try:
        policy = _load_publication_policy(trusted_policy_path)
    except Exception as error:
        raise RefreshError("TRUSTED_POLICY_INVALID", "trusted policy is invalid") from error
    policy_raw = trusted_policy_path.read_bytes()
    if trusted.blobs.get("assets/public_source_profile.json") != policy_raw:
        raise RefreshError("TRUSTED_POLICY_MISMATCH", "trusted tree does not contain the trusted policy bytes")

    # -- optional blessed candidate policy + bounded delta ------------------
    # The baseline trusted policy governs everything on the trusted side; the
    # blessed candidate policy (byte-for-byte external, never inferred from the
    # candidate) governs the candidate side.  The delta authority binds the
    # exact baseline and candidate digests and the exact allowed semantic
    # delta, so a whole replacement policy cannot ride along merely because
    # its hash was provided.
    candidate_policy = policy
    candidate_policy_raw = policy_raw
    policy_delta: dict | None = None
    v3_raw: bytes | None = None
    if policy_delta_authority is not None:
        v3_raw = _external_input(
            policy_delta_authority, candidate_root=controlled_root, label="policy delta authority",
        ).read_bytes()
        if not is_derived_policy_delta(v3_raw):
            v3_raw = None
        elif trusted_candidate_policy is not None:
            raise RefreshError(
                "POLICY_DELTA_ARGUMENT_REQUIRED",
                "a V3 or V4 policy delta authority derives the candidate profile; pass no --trusted-candidate-policy",
            )
        if v3_raw is None and trusted_candidate_policy is None:
            raise RefreshError(
                "POLICY_DELTA_ARGUMENT_REQUIRED",
                "a V1 or V2 policy delta authority needs --trusted-candidate-policy",
            )
    if v3_raw is not None:
        # The approved change is checked against this exact base and candidate; the
        # candidate's own profile bytes are then the blessed bytes.
        blessed_policy_raw = candidate.blobs.get("assets/public_source_profile.json")
        if blessed_policy_raw is None:
            raise RefreshError("CANDIDATE_POLICY_MISSING", "candidate tree has no publication policy")
        if blessed_policy_raw == policy_raw:
            raise RefreshError(
                "POLICY_DELTA_EMPTY",
                "candidate policy equals the baseline policy; supply no policy delta when no delta exists",
            )
        with tempfile.TemporaryDirectory(prefix="nakagawa-v3-policy-") as scratch:
            policy_file = Path(scratch) / "candidate-policy.json"
            policy_file.write_bytes(blessed_policy_raw)
            try:
                candidate_policy = _load_publication_policy(policy_file)
            except Exception as error:
                raise RefreshError("CANDIDATE_POLICY_INVALID", "candidate policy is invalid") from error
        policy_delta = verify_derived_policy_delta(
            v3_raw,
            baseline_policy_bytes=policy_raw,
            candidate_policy_bytes=blessed_policy_raw,
            base_blobs=trusted.blobs,
            candidate_blobs=candidate.blobs,
            candidate_policy=candidate_policy,
            claim_of=_trusted_claims(trusted_ledger_path),
        )
        candidate_policy_raw = blessed_policy_raw
    elif trusted_candidate_policy is not None:
        blessed_policy_path = _external_input(
            trusted_candidate_policy, candidate_root=controlled_root, label="trusted candidate policy")
        blessed_policy_raw = blessed_policy_path.read_bytes()
        if blessed_policy_raw == policy_raw:
            raise RefreshError(
                "POLICY_DELTA_EMPTY",
                "blessed candidate policy equals the baseline policy; supply no --trusted-candidate-policy when no delta exists",
            )
        try:
            candidate_policy = _load_publication_policy(blessed_policy_path)
        except Exception as error:
            raise RefreshError("CANDIDATE_POLICY_INVALID", "blessed candidate policy is invalid") from error
        if policy_delta_authority is None:
            raise RefreshError(
                "POLICY_DELTA_ARGUMENT_REQUIRED",
                "--trusted-candidate-policy needs --policy-delta-authority",
            )
        allowed_delta = _read_policy_delta_authority(
            policy_delta_authority,
            candidate_root=controlled_root,
            baseline_policy_bytes=policy_raw,
            candidate_policy_bytes=blessed_policy_raw,
        )
        computed_delta = _classify_policy_delta(
            json.loads(policy_raw.decode("utf-8")),
            json.loads(blessed_policy_raw.decode("utf-8")),
        )
        if computed_delta != allowed_delta:
            raise RefreshError(
                "POLICY_DELTA_UNAUTHORIZED",
                "policy delta differs from the independently approved delta; "
                f"computed={computed_delta} allowed={allowed_delta}",
            )
        policy_delta = computed_delta
        candidate_policy_raw = blessed_policy_raw

    _validate_candidate_against_trusted(
        candidate=candidate,
        trusted=trusted,
        policy=policy,
        candidate_policy=candidate_policy,
        candidate_policy_bytes=candidate_policy_raw,
        refreshed_paths=set(normalized_paths),
    )
    for path in normalized_paths:
        if path not in trusted.blobs:
            raise RefreshError(
                "NEW_PATH_REFUSED",
                f"refresh path is not present in the trusted tree: {path}; "
                "admit-new-reviewed is the route for a genuinely new exact path",
            )
        if path not in candidate.blobs:
            raise RefreshError("CANDIDATE_PATH_MISSING", f"refresh path is not present in the candidate tree: {path}")
        if candidate_policy.resolve(path).disposition != "included":
            raise RefreshError("REFRESH_PATH_NOT_PUBLIC", f"refresh path is not explicitly public: {path}")

    trusted_document = _read_json_file(trusted_ledger_path, code="TRUSTED_LEDGER_INVALID")
    detailed_records: dict[str, dict] | None = None
    if "entries" in trusted_document and "records" in trusted_document:
        raise RefreshError("TRUSTED_LEDGER_INVALID", "trusted ledger cannot mix public entries and detailed records")
    if "entries" in trusted_document:
        # The trusted baseline snapshot is validated under the *baseline*
        # trusted policy -- never under a blessed candidate policy.
        _validate_public_snapshot(
            trusted_document, tree=trusted, policy=policy, label="trusted ledger"
        )
    elif "records" in trusted_document:
        detailed_records = _detailed_records(trusted_document)
        for path in normalized_paths:
            if path not in detailed_records and _class_for(path, None)[0] == "unresolved":
                raise RefreshError("TRUSTED_PATH_MISSING", f"trusted detailed ledger has no exact record for {path}")
        if trusted_baseline_path is not None:
            trusted_document = _read_json_file(trusted_baseline_path, code="TRUSTED_LEDGER_INVALID")
            _validate_public_snapshot(
                trusted_document, tree=trusted, policy=policy, label="trusted baseline ledger"
            )
    else:
        raise RefreshError("TRUSTED_LEDGER_INVALID", "trusted ledger must contain entries or detailed records")

    if trusted_manifest_path is not None:
        candidate_manifest = candidate.blobs.get("assets/release_manifest.json")
        trusted_tree_manifest = trusted.blobs.get("assets/release_manifest.json")
        trusted_manifest_raw = trusted_manifest_path.read_bytes()
        if trusted_tree_manifest != trusted_manifest_raw:
            raise RefreshError("TRUSTED_MANIFEST_MISMATCH", "trusted tree differs from the trusted manifest")
        if candidate_manifest != trusted_manifest_raw:
            raise RefreshError("TRUSTED_MANIFEST_MISMATCH", "candidate manifest differs from trusted manifest")

    document = _refresh_document(
        trusted_document=trusted_document,
        candidate=candidate,
        trusted=trusted,
        policy=policy,
        refreshed_paths=normalized_paths,
        detailed_records=detailed_records,
        candidate_policy_bytes=candidate_policy_raw if policy_delta is not None else None,
    )
    if policy_delta is not None:
        document["refresh"]["policy_delta"] = policy_delta
        document["refresh"]["blessed_candidate_policy_sha256"] = hashlib.sha256(candidate_policy_raw).hexdigest()
    ledger_bytes = _canonical_json_bytes(document)
    export_bytes = _refresh_export_bytes(
        candidate=candidate, policy=candidate_policy, ledger_bytes=ledger_bytes)

    if output is None:
        if candidate.worktree_root is None:
            raise RefreshError("REFRESH_OUTPUT_REQUIRED", "--output is required when candidate-tree is a ref")
        output = candidate.worktree_root / "assets" / "public_provenance_ledger.json"
    if export_output is None:
        if candidate.worktree_root is None:
            raise RefreshError("REFRESH_OUTPUT_REQUIRED", "--export-output is required when candidate-tree is a ref")
        export_output = candidate.worktree_root / "PUBLIC_EXPORT.json"
    output = output.resolve()
    export_output = export_output.resolve()
    if output == export_output:
        raise RefreshError("REFRESH_OUTPUT_INVALID", "ledger and export outputs must be different files")
    trusted_inputs = [
        path for path in (
            trusted_ledger_path, trusted_policy_path, trusted_baseline_path,
            trusted_manifest_path,
        ) if path is not None
    ]
    if policy_delta is not None:
        if policy_delta_authority is None:
            raise RefreshError(
                "POLICY_DELTA_ARGUMENT_REQUIRED",
                "a policy delta requires --policy-delta-authority",
            )
        trusted_inputs.append(_external_input(
            policy_delta_authority, candidate_root=controlled_root, label="policy delta authority"))
        if trusted_candidate_policy is not None:
            trusted_inputs.append(_external_input(
                trusted_candidate_policy, candidate_root=controlled_root, label="trusted candidate policy"))
    if candidate.worktree_root is not None:
        candidate_root = candidate.worktree_root.resolve()
        if not _path_is_within(output, candidate_root, resolve=True) or not _path_is_within(export_output, candidate_root, resolve=True):
            raise RefreshError("REFRESH_OUTPUT_INVALID", "outputs for a worktree candidate must stay inside that candidate")
    if trusted.worktree_root is not None:
        trusted_root = trusted.worktree_root.resolve()
        if _path_is_within(output, trusted_root, resolve=True) or _path_is_within(export_output, trusted_root, resolve=True):
            raise RefreshError("REFRESH_OUTPUT_INVALID", "outputs must not overwrite the trusted tree")
    for output_path in (output, export_output):
        if any(output_path == trusted_input.resolve() for trusted_input in trusted_inputs):
            raise RefreshError("REFRESH_OUTPUT_INVALID", "output would overwrite a trusted input")
    if candidate.worktree_root is not None:
        standard_output = _control_path(
            candidate.worktree_root, "assets/public_provenance_ledger.json",
            code="REFRESH_OUTPUT_INVALID").resolve()
        standard_export = _control_path(
            candidate.worktree_root, "PUBLIC_EXPORT.json",
            code="REFRESH_OUTPUT_INVALID").resolve()
        if output != standard_output or export_output != standard_export:
            raise RefreshError("REFRESH_OUTPUT_INVALID", "worktree outputs must be the canonical public ledger and export")
    else:
        for output_path in (output, export_output):
            if _path_is_within(output_path, candidate.repo_root, resolve=True):
                relative = output_path.relative_to(candidate.repo_root.resolve()).as_posix()
                if relative in candidate.blobs and relative not in ("assets/public_provenance_ledger.json", "PUBLIC_EXPORT.json"):
                    raise RefreshError("REFRESH_OUTPUT_INVALID", "output would overwrite a candidate source path")

    _write_controls_atomic(
        [(output, ledger_bytes), (export_output, export_bytes)], code="REFRESH_OUTPUT_ERROR")
    return {
        "candidate_tree": candidate.tree_sha,
        "trusted_tree": trusted.tree_sha,
        "paths": normalized_paths,
        "output": output,
        "export_output": export_output,
        "ledger": document,
    }


# ---------------------------------------------------------------------------
# Trusted admission of genuinely new public paths (``admit-new-reviewed``)
# ---------------------------------------------------------------------------
#
# ``refresh-reviewed`` changes hashes for paths a trusted baseline already
# authorizes. A genuinely new path has no baseline authority at all, so
# admitting one is a different operation with a different trust requirement:
# the candidate that introduced the bytes must not be the source of the
# authority that admits them.
#
# The new command therefore takes an external *admission authority* document
# that independently names each exact path together with the exact SHA-256 of
# the bytes an independent reviewer approved. Path + bytes + class are the
# whole admission; the command derives the policy include, the ledger entry,
# and the export from that authority plus the external trusted policy and
# ledger, and it refuses every softer form of authority: wildcards,
# directories, prefix/extension records, candidate-authored ledger entries,
# candidate policy/export bytes, and authority that names different paths or
# different bytes than the candidate actually carries.
#
# Authority classes are distinct:
#
# * deterministic public material -- documentation, data fixtures, and
#   configuration that is neither executable nor security-sensitive -- is
#   admitted from the independent path+hash review alone; the deterministic
#   classifier derives the class and the entry carries no record id.  A
#   filename/directory can never lift an executable test, tool script, CI
#   workflow/action, build fragment, or pre-commit surface onto a
#   deterministic class: those require implementation-grade authority
#   regardless of where they sit;
# * implementation/source paths require, in addition, an exact record in the
#   external trusted detailed ledger.  The admission document independently
#   binds the exact candidate digest, so a second ``reviewed_blobs`` approval
#   would duplicate the same per-admission decision and is optional.  The
#   private authority -- not the candidate -- still supplies path authority.
#   The admission statement's ``record_id`` must equal the exact covering
#   record's id; its
#   ``origin_kind``/``origin``/``license`` fields are *descriptive reviewer
#   metadata* -- the reviewer must have considered them, but they never
#   authorize anything: the public entry's class, origin, and license claims
#   derive from the trusted detailed record alone;
# * prohibited/private classes are unadmittable: any path the trusted policy
#   excludes fails closed here.
#
# No identity is invented: the output records the trusted/candidate trees,
# the admitted paths, and a SHA-256 of the admission-authority bytes for
# audit ancestry, and never fabricates a person, DCO trailer, or attestation.

ADMISSION_KIND = "admission-authority"
ADMISSION_SCHEMA_VERSION = 1

#: Origin shapes an implementation-class admission must declare.  The value is
#: reviewed by the independent authority, never inferred from the candidate.
ADMISSION_ORIGIN_KINDS = frozenset({"authored_from_scratch", "derived_adapted", "third_party"})


def _read_admission_authority(
    path: Path,
    *,
    candidate_root: Path,
    requested: set[str],
) -> dict[str, dict]:
    """Read and validate the external admission authority document.

    Returns ``{path: statement}`` where every statement names an exact path
    with an exact lowercase SHA-256 and a supported public classification.
    The authority must live outside the candidate tree and must name exactly
    the requested path set -- no extras (an authority for path A cannot admit
    path B) and no omissions.

    ``origin_kind``/``origin``/``license`` are descriptive reviewer metadata:
    the admission requires them for implementation classes so the independent
    reviewer demonstrably considered origin and license, but they never flow
    into public evidence and never authorize a class.  ``record_id`` (when an
    implementation class names one) must equal the exact covering trusted
    detailed record, and deterministic classes must not carry one.
    """
    trusted = _external_input(path, candidate_root=candidate_root, label="admission authority")
    document = _read_json_file(trusted, code="ADMISSION_AUTHORITY_INVALID")
    if document.get("kind") != ADMISSION_KIND:
        raise RefreshError(
            "ADMISSION_AUTHORITY_INVALID",
            f"admission authority must declare kind {ADMISSION_KIND!r}",
        )
    if document.get("schema_version") != ADMISSION_SCHEMA_VERSION:
        raise RefreshError(
            "ADMISSION_AUTHORITY_INVALID",
            f"admission authority schema_version must be {ADMISSION_SCHEMA_VERSION}",
        )
    statements = document.get("reviewed_new_paths")
    if not isinstance(statements, list) or not statements:
        raise RefreshError(
            "ADMISSION_AUTHORITY_INVALID",
            "admission authority carries no reviewed_new_paths statements",
        )
    result: dict[str, dict] = {}
    for statement in statements:
        if not isinstance(statement, dict):
            raise RefreshError("ADMISSION_AUTHORITY_INVALID", "admission statement is malformed")
        entry_path = _exact_path(statement.get("path"), code="ADMISSION_AUTHORITY_INVALID")
        digest = statement.get("sha256")
        if not isinstance(digest, str) or len(digest) != 64 or any(c not in "0123456789abcdef" for c in digest):
            raise RefreshError(
                "ADMISSION_AUTHORITY_INVALID", f"admission statement for {entry_path} has no lowercase sha256"
            )
        classification = statement.get("classification")
        if classification not in ALLOWED_CLASSES or classification == "unresolved":
            raise RefreshError(
                "ADMISSION_AUTHORITY_INVALID",
                f"admission statement for {entry_path} names unsupported classification {classification!r}",
            )
        if entry_path in result:
            raise RefreshError(
                "ADMISSION_AUTHORITY_INVALID", f"admission authority names {entry_path} more than once"
            )
        result[entry_path] = {
            "sha256": digest,
            "classification": classification,
            "origin_kind": statement.get("origin_kind"),
            "origin": statement.get("origin"),
            "license": statement.get("license"),
            "record_id": statement.get("record_id"),
        }
    if set(result) != requested:
        missing = sorted(requested - set(result))
        extra = sorted(set(result) - requested)
        detail = (
            f"missing {missing[0]!r}" if missing else f"unexpected {extra[0]!r}"
        )
        raise RefreshError(
            "ADMISSION_AUTHORITY_SCOPE",
            f"admission authority must name exactly the requested paths ({detail})",
        )
    return result


def _blob_approval_map(document: dict) -> dict[tuple[str, str], dict]:
    """Map ``(path, sha256)`` to a legacy strict-mode blob approval.

    Normal admission uses the external admission authority's exact path/hash
    statement and does not need this duplicate metadata.  The map remains for
    ``--require-reviewed-blobs`` compatibility.
    """
    approvals: dict[tuple[str, str], dict] = {}
    entries = document.get("reviewed_blobs")
    if not isinstance(entries, list):
        return approvals
    for entry in entries:
        if not isinstance(entry, dict):
            continue
        path = entry.get("path")
        digest = entry.get("sha256")
        if not isinstance(path, str) or not isinstance(digest, str):
            continue
        if any(character in path for character in "*?"):
            raise RefreshError("TRUSTED_LEDGER_INVALID", "a blob approval path contains a wildcard")
        path = _exact_path(path, code="TRUSTED_LEDGER_INVALID")
        if len(digest) != 64 or any(c not in "0123456789abcdef" for c in digest):
            raise RefreshError("TRUSTED_LEDGER_INVALID", f"a blob approval for {path} has no lowercase sha256")
        key = (path, digest)
        if key in approvals:
            raise RefreshError("TRUSTED_LEDGER_INVALID", f"duplicate blob approval for {path} at one digest")
        approvals[key] = entry
    return approvals


def _extended_policy_bytes(trusted_policy: Path, admitted_paths: set[str]) -> tuple[bytes, dict]:
    """Mechanically extend the external trusted policy with the admitted paths.

    The include addition is a deterministic consequence of the admission
    authority naming those exact paths; it is generated here, never accepted
    from the candidate.  Exclusion rules are untouched, so an excluded path
    can never become include-eligible through this route.
    """
    document = _read_json_file(trusted_policy, code="TRUSTED_POLICY_INVALID")
    document["include_paths"] = sorted(set(document["include_paths"]) | set(admitted_paths))
    document["exclude_paths"] = sorted(set(document["exclude_paths"]))
    return _canonical_json_bytes(document), document


def admit_new_reviewed(
    *,
    trusted_ledger: Path,
    admission_authority: Path,
    candidate_tree: str,
    trusted_tree: str,
    paths: list[str],
    trusted_policy: Path,
    trusted_manifest: Path | None = None,
    trusted_baseline_ledger: Path | None = None,
    require_exact_blob_approvals: bool = False,
) -> dict:
    """Admit genuinely new exact public paths from external trusted inputs only.

    Every input that carries authority -- the trusted ledger, the trusted
    policy, the optional trusted manifest, and the admission authority -- must
    live outside the candidate tree.  The candidate's own ledger, policy,
    export, and provenance records are never trusted inputs; the candidate
    policy is accepted only when it is semantically exactly the external
    trusted policy plus include entries for the admitted paths, and its
    ledger/export bytes are regenerated mechanically from the trusted inputs.
    """

    raw_paths = [_exact_path(path, code="ADMISSION_PATH_NOT_EXACT") for path in paths]
    if len(raw_paths) != len(set(raw_paths)):
        raise RefreshError("ADMISSION_PATH_DUPLICATE", "requested admission paths must not repeat")
    normalized_paths = sorted(set(raw_paths))
    if not normalized_paths:
        raise RefreshError("ADMISSION_PATH_REQUIRED", "at least one exact new path is required")
    for path in normalized_paths:
        if path in REFRESH_CONTROL_PATHS:
            raise RefreshError("ADMISSION_PATH_FORBIDDEN", f"generated/control path cannot be admitted: {path}")
        if is_implementation_path(path) and not path.startswith(("src/", "tools/")):
            # Root-level scripts are implementation by suffix too; nothing to
            # special-case -- the classifier decides below.
            pass

    candidate = _resolve_tree_selector(candidate_tree, default_repo=ROOT, role="candidate")
    controlled_root = (candidate.worktree_root or candidate.repo_root).resolve()
    trusted = _resolve_tree_selector(trusted_tree, default_repo=candidate.repo_root, role="trusted")
    if trusted.worktree_root is not None and (
        _path_is_within(trusted.worktree_root, controlled_root, resolve=False)
        or _path_is_within(trusted.worktree_root, controlled_root, resolve=True)
    ):
        raise RefreshError(
            "TRUSTED_TREE_CANDIDATE_CONTROLLED",
            "trusted tree worktree is inside the candidate tree",
        )

    trusted_ledger_path = _external_input(trusted_ledger, candidate_root=controlled_root, label="trusted ledger")
    trusted_policy_path = _external_input(trusted_policy, candidate_root=controlled_root, label="trusted policy")
    trusted_baseline_path = None
    if trusted_baseline_ledger is not None:
        trusted_baseline_path = _external_input(
            trusted_baseline_ledger, candidate_root=controlled_root, label="trusted baseline ledger"
        )
    trusted_manifest_path = None
    if trusted_manifest is not None:
        trusted_manifest_path = _external_input(
            trusted_manifest, candidate_root=controlled_root, label="trusted manifest"
        )
    authority = _read_admission_authority(
        admission_authority,
        candidate_root=controlled_root,
        requested=set(normalized_paths),
    )
    authority_path = _external_input(admission_authority, candidate_root=controlled_root, label="admission authority")
    authority_bytes = authority_path.read_bytes()

    try:
        policy = _load_publication_policy(trusted_policy_path)
    except Exception as error:
        raise RefreshError("TRUSTED_POLICY_INVALID", "trusted policy is invalid") from error
    policy_raw = trusted_policy_path.read_bytes()
    if trusted.blobs.get("assets/public_source_profile.json") != policy_raw:
        raise RefreshError("TRUSTED_POLICY_MISMATCH", "trusted tree does not contain the trusted policy bytes")

    # -- per-path admission preconditions ----------------------------------
    for path in normalized_paths:
        if path in trusted.blobs:
            raise RefreshError(
                "ADMISSION_PATH_EXISTING",
                f"{path} is already present in the trusted tree; use refresh-reviewed for an existing path",
            )
        if path not in candidate.blobs:
            raise RefreshError("CANDIDATE_PATH_MISSING", f"admission path is not present in the candidate tree: {path}")
        disposition = policy.resolve(path).disposition
        if disposition == "excluded":
            raise RefreshError(
                "ADMISSION_PATH_EXCLUDED",
                f"{path} is excluded by the trusted publication policy and cannot be admitted",
            )
        if disposition == "included":
            raise RefreshError(
                "ADMISSION_POLICY_MISMATCH",
                f"{path} is already included by the trusted policy but absent from the trusted tree",
            )
        candidate_hash = hashlib.sha256(candidate.blobs[path]).hexdigest()
        statement = authority[path]
        if statement["sha256"] != candidate_hash:
            raise RefreshError(
                "ADMISSION_HASH_MISMATCH",
                f"admission authority approved different bytes for {path}; candidate hash is {candidate_hash}",
            )

    # -- candidate tree differs from trusted only by the admitted paths -----
    candidate_paths = set(candidate.blobs)
    trusted_paths = set(trusted.blobs)
    removed = sorted(trusted_paths - candidate_paths)
    if removed:
        raise RefreshError("CANDIDATE_TREE_SCOPE_CHANGED", f"candidate removes a path from the trusted tree: {removed[0]}")
    added = sorted(candidate_paths - trusted_paths)
    if added != normalized_paths:
        unexpected = sorted(set(added) - set(normalized_paths))
        raise RefreshError(
            "ADMISSION_TREE_SCOPE",
            f"candidate adds a path outside the admitted set: {unexpected[0] if unexpected else added[0]}",
        )
    for path in sorted(candidate_paths & trusted_paths):
        if path in REFRESH_CONTROL_PATHS:
            # Policy is validated semantically below; ledger and export are
            # regenerated outputs whose candidate bytes are never trusted.
            continue
        if candidate.blobs[path] != trusted.blobs[path]:
            raise RefreshError(
                "CANDIDATE_TREE_STALE",
                f"candidate changed unrequested path {path}; admission changes must be explicit",
            )

    # -- candidate policy is the trusted policy plus exactly the admits -----
    extended_bytes, extended_document = _extended_policy_bytes(trusted_policy_path, set(normalized_paths))
    with tempfile.NamedTemporaryFile("w", suffix=".json", delete=False, encoding="utf-8") as _tmp_policy:
        _tmp_policy.write(extended_bytes.decode("utf-8"))
        _tmp_policy_path = Path(_tmp_policy.name)
    try:
        extended_policy = _load_publication_policy(_tmp_policy_path)
    finally:
        _tmp_policy_path.unlink(missing_ok=True)

    candidate_policy_raw = candidate.blobs.get("assets/public_source_profile.json")
    if candidate_policy_raw is None:
        raise RefreshError("CANDIDATE_POLICY_MISSING", "candidate tree has no publication policy")
    try:
        candidate_policy_document = json.loads(candidate_policy_raw.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        raise RefreshError("ADMISSION_POLICY_MISMATCH", "candidate policy is not valid JSON") from error
    if candidate_policy_document != extended_document:
        raise RefreshError(
            "ADMISSION_POLICY_MISMATCH",
            "candidate policy must equal the trusted policy plus include entries for exactly the admitted paths",
        )

    if trusted_manifest_path is not None:
        candidate_manifest = candidate.blobs.get("assets/release_manifest.json")
        trusted_tree_manifest = trusted.blobs.get("assets/release_manifest.json")
        trusted_manifest_raw = trusted_manifest_path.read_bytes()
        if trusted_tree_manifest != trusted_manifest_raw:
            raise RefreshError("TRUSTED_MANIFEST_MISMATCH", "trusted tree differs from the trusted manifest")
        if candidate_manifest != trusted_manifest_raw:
            raise RefreshError("TRUSTED_MANIFEST_MISMATCH", "candidate manifest differs from trusted manifest")

    # -- trusted ledger: public snapshot and/or detailed development ledger ---
    # The detailed ledger carries ``records`` (path authority).  Its optional
    # ``reviewed_blobs`` history is only consulted when the caller explicitly
    # requests the former duplicate exact-digest gate.
    trusted_document = _read_json_file(trusted_ledger_path, code="TRUSTED_LEDGER_INVALID")
    detailed_records: dict[str, dict] | None = None
    approvals: dict[tuple[str, str], dict] = {}
    has_entries = "entries" in trusted_document
    has_records = "records" in trusted_document
    if has_entries and has_records:
        raise RefreshError("TRUSTED_LEDGER_INVALID", "trusted ledger cannot mix public entries and detailed records")
    if has_entries:
        _validate_public_snapshot(trusted_document, tree=trusted, policy=extended_policy, label="trusted ledger")
    elif has_records:
        detailed_records = _detailed_records(trusted_document)
        if require_exact_blob_approvals:
            approvals = _blob_approval_map(trusted_document)
        if trusted_baseline_path is not None:
            trusted_document = _read_json_file(trusted_baseline_path, code="TRUSTED_LEDGER_INVALID")
            _validate_public_snapshot(trusted_document, tree=trusted, policy=extended_policy, label="trusted baseline ledger")
    else:
        raise RefreshError("TRUSTED_LEDGER_INVALID", "trusted ledger must contain entries or detailed records")

    # -- per-path class + authority ----------------------------------------
    new_entries: list[dict] = []
    implementation_admitted = False
    for path in normalized_paths:
        statement = authority[path]
        classification = statement["classification"]
        candidate_hash = hashlib.sha256(candidate.blobs[path]).hexdigest()
        derived_class, derived_evidence = _class_for(path, None)
        if classification in DETERMINISTIC_REFRESH_CLASSES:
            # Deterministic admission certifies what a path *is* from its path
            # shape alone.  Executable tests/tools, source/script files, CI
            # workflows and actions, build/packaging fragments, and pre-commit
            # hook/config surfaces are never certifiable that way -- a filename
            # or directory can no more make an executable test "synthetic data"
            # than it can relabel an implementation file as documentation.  The
            # reviewer must instead supply implementation-grade authority (an
            # exact detailed record).
            if _admission_requires_implementation(path):
                raise RefreshError(
                    "ADMISSION_CLASS_ESCAPE",
                    f"{path} is executable/security-sensitive tooling and cannot be admitted on a "
                    f"deterministic {classification!r} class; implementation-class admission requires "
                    "an exact trusted record",
                )
            if statement.get("record_id") is not None:
                raise RefreshError(
                    "ADMISSION_AUTHORITY_RECORD_UNBOUND",
                    f"deterministic admission for {path} must not carry a record_id; its class derives "
                    "from the path rule alone",
                )
            if derived_class != classification or derived_class == "unresolved":
                raise RefreshError(
                    "ADMISSION_CLASS_MISMATCH",
                    f"{path} is not {classification}; deterministic classification derives {derived_class!r}",
                )
            evidence = derived_evidence
        else:
            if classification not in REFRESHABLE_CLASSES:
                raise RefreshError(
                    "ADMISSION_CLASS_MISMATCH",
                    f"{path} cannot be admitted as {classification!r}",
                )
            implementation_admitted = True
            if detailed_records is None:
                raise RefreshError(
                    "TRUSTED_RECORD_REQUIRED",
                    f"implementation-class admission requires the trusted detailed ledger: {path}",
                )
            record = detailed_records.get(path)
            if record is None:
                raise RefreshError(
                    "TRUSTED_PATH_MISSING",
                    f"trusted detailed ledger has no exact record for {path}",
                )
            if statement["origin_kind"] not in ADMISSION_ORIGIN_KINDS:
                raise RefreshError(
                    "ADMISSION_AUTHORITY_INCOMPLETE",
                    f"implementation admission for {path} must declare a supported origin_kind",
                )
            if not isinstance(statement["origin"], str) or not statement["origin"].strip():
                raise RefreshError(
                    "ADMISSION_AUTHORITY_INCOMPLETE",
                    f"implementation admission for {path} must declare an origin statement",
                )
            if not isinstance(statement["license"], str) or not statement["license"].strip():
                raise RefreshError(
                    "ADMISSION_AUTHORITY_INCOMPLETE",
                    f"implementation admission for {path} must declare a license basis",
                )
            public_class, evidence = _refresh_class_for(path, record)
            if public_class != classification:
                raise RefreshError(
                    "ADMISSION_CLASS_MISMATCH",
                    f"trusted detailed record class {public_class!r} disagrees with admitted {classification!r} for {path}",
                )
            expected_record = record["id"]
            # The admission authority's record_id must name the exact covering
            # detailed record; one unbound id lets authority text drift from
            # the trust anchor it claims to cite.
            if statement.get("record_id") != expected_record:
                raise RefreshError(
                    "ADMISSION_AUTHORITY_RECORD_UNBOUND",
                    f"admission authority for {path} must cite the exact covering record {expected_record!r}",
                )
            if require_exact_blob_approvals:
                approval = approvals.get((path, candidate_hash))
                if approval is None:
                    raise RefreshError(
                        "BLOB_UNAPPROVED",
                        f"implementation-class admission requires an exact reviewed-blob approval for {path} at sha256 {candidate_hash}",
                    )
                if approval.get("record_id") != expected_record:
                    raise RefreshError(
                        "BLOB_APPROVAL_RECORD_MISMATCH",
                        f"blob approval for {path} cites a record that is not the exact covering record",
                    )
                approved_class, _ = _class_for(path, {"classification": approval.get("classification"), "id": None})
                if approved_class != classification:
                    raise RefreshError(
                        "BLOB_APPROVAL_CLASS_MISMATCH",
                        f"blob approval for {path} authorizes class {approved_class!r}, not {classification!r}",
                    )
        entry = {"path": path, "classification": classification, "evidence": evidence,
                 "sha256": candidate_hash}
        new_entries.append(entry)

    # -- compose the output ledger -----------------------------------------
    # Baseline entries come from the public snapshot (``has_entries``, or the
    # snapshot paired with a detailed ledger via ``trusted_baseline_path``) so
    # an admission changes only what it must; with a detailed ledger alone the
    # baseline is regenerated from the trusted tree and its records.
    if has_entries or trusted_baseline_path is not None:
        document = json.loads(json.dumps(trusted_document, ensure_ascii=False))
    else:
        assert detailed_records is not None
        generated = _ledger_from_detailed(tree=trusted, policy=extended_policy, records=detailed_records)
        document = json.loads(json.dumps(generated, ensure_ascii=False))
    document_entries = {entry["path"]: entry for entry in document["entries"]}
    for path in normalized_paths:
        if path in document_entries:
            raise RefreshError("TRUSTED_PATH_MISSING", f"trusted ledger already carries an entry for {path}")
    # The publication policy is itself a mechanical output of this command (it
    # gains include entries for exactly the admitted paths), so its ledger
    # entry must track the regenerated bytes rather than the trusted policy
    # bytes the snapshot recorded.
    policy_entry = document_entries.get("assets/public_source_profile.json")
    if policy_entry is None:
        raise RefreshError("TRUSTED_LEDGER_INVALID", "trusted ledger has no entry for the publication policy")
    policy_entry["sha256"] = hashlib.sha256(extended_bytes).hexdigest()
    document["entries"] = sorted(document["entries"] + new_entries, key=lambda entry: entry["path"])
    document["admission"] = {
        "workflow": "admit-new-reviewed",
        "trusted_tree": trusted.tree_sha,
        "candidate_tree": candidate.tree_sha,
        "admitted_paths": normalized_paths,
        "authority_sha256": hashlib.sha256(authority_bytes).hexdigest(),
    }
    errors = validate_ledger(document, require_hashes=True, require_resolved=True)
    if errors:
        raise RefreshError("ADMISSION_OUTPUT_INVALID", errors[0])
    # Bind every admitted entry to the exact bytes the authority approved.
    # Existing snapshot entries were already bound to the trusted tree above,
    # and every non-admitted candidate path is byte-identical to that tree, so
    # no further all-entries sweep is needed -- control-file entries describe
    # the trusted bytes, which legitimately differ from the regenerated ones.
    for entry in new_entries:
        actual = hashlib.sha256(candidate.blobs[entry["path"]]).hexdigest()
        if entry["sha256"] != actual:
            raise RefreshError("ADMISSION_OUTPUT_INVALID",
                               f"output hash does not match candidate bytes for {entry['path']}")

    ledger_bytes = _canonical_json_bytes(document)
    export_bytes = _refresh_export_bytes(candidate=candidate, policy=extended_policy, ledger_bytes=ledger_bytes)

    # -- write the three mechanical outputs --------------------------------
    if candidate.worktree_root is None:
        raise RefreshError("ADMISSION_OUTPUT_REQUIRED", "admission requires a clean candidate worktree to write its outputs")
    candidate_root = candidate.worktree_root.resolve()
    trusted_inputs = [
        path for path in (
            trusted_ledger_path, trusted_policy_path, trusted_baseline_path,
            trusted_manifest_path, authority_path,
        ) if path is not None
    ]
    written: dict[str, bytes] = {
        "assets/public_provenance_ledger.json": ledger_bytes,
        "PUBLIC_EXPORT.json": export_bytes,
        "assets/public_source_profile.json": extended_bytes,
    }
    targets: list[tuple[Path, bytes]] = []
    for relative, bytes_value in written.items():
        target = _control_path(
            candidate_root, relative, code="ADMISSION_OUTPUT_INVALID").resolve()
        if not _path_is_within(target, candidate_root, resolve=True):
            raise RefreshError("ADMISSION_OUTPUT_INVALID", "output escapes the candidate worktree")
        if any(target == trusted_input.resolve() for trusted_input in trusted_inputs):
            raise RefreshError("ADMISSION_OUTPUT_INVALID", "output would overwrite a trusted input")
        targets.append((target, bytes_value))
    _write_controls_atomic(targets, code="ADMISSION_OUTPUT_ERROR")
    return {
        "candidate_tree": candidate.tree_sha,
        "trusted_tree": trusted.tree_sha,
        "paths": normalized_paths,
        "implementation_admitted": implementation_admitted,
        "ledger": document,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "command", nargs="?", choices=("refresh-reviewed", "admit-new-reviewed"),
    )
    parser.add_argument("--output", type=Path, default=None)
    parser.add_argument(
        "--implementation-ledger",
        type=Path,
        default=IMPLEMENTATION_LEDGER,
        help=(
            "trusted detailed development ledger; may remain outside the public tree "
            "and its path is never written to generated output"
        ),
    )
    parser.add_argument("--check", action="store_true")
    parser.add_argument(
        "--trusted-ledger",
        type=Path,
        help=(
            "refresh-reviewed / admit-new-reviewed: external trusted public ledger snapshot or "
            "detailed ledger; never read from the candidate tree"
        ),
    )
    parser.add_argument(
        "--trusted-baseline-ledger",
        type=Path,
        help="refresh-reviewed / admit-new-reviewed: optional external public snapshot paired with a detailed ledger",
    )
    parser.add_argument(
        "--candidate-tree",
        type=str,
        help="refresh-reviewed / admit-new-reviewed: clean candidate worktree path or immutable Git tree-ish",
    )
    parser.add_argument(
        "--trusted-tree",
        type=str,
        help="refresh-reviewed / admit-new-reviewed: maintainer-selected baseline worktree path or immutable Git tree-ish",
    )
    parser.add_argument(
        "--trusted-policy",
        type=Path,
        help="refresh-reviewed / admit-new-reviewed: external trusted publication policy",
    )
    parser.add_argument(
        "--trusted-manifest",
        type=Path,
        help="refresh-reviewed / admit-new-reviewed: optional external trusted release manifest",
    )
    parser.add_argument(
        "--admission-authority",
        type=Path,
        help=(
            "admit-new-reviewed: external admission-authority document naming each exact new path, "
            "its approved SHA-256, and its public classification; never read from the candidate tree"
        ),
    )
    parser.add_argument(
        "--require-reviewed-blobs", action="store_true",
        help=(
            "admit implementation paths only when the legacy trusted reviewed_blobs "
            "entry also matches; the external admission-authority path and hash are "
            "normally sufficient"
        ),
    )
    parser.add_argument(
        "--trusted-candidate-policy",
        type=Path,
        help=(
            "refresh-reviewed: external blessed copy of the candidate publication policy bytes when a "
            "refresh crosses an independently reviewed policy delta; never read from the candidate tree"
        ),
    )
    parser.add_argument(
        "--policy-delta-authority",
        type=Path,
        help=(
            "refresh-reviewed: external policy-delta-authority document binding the baseline and "
            "candidate policy digests and the exact allowed semantic delta; required together with "
            "--trusted-candidate-policy"
        ),
    )
    parser.add_argument(
        "--export-output",
        type=Path,
        help="refresh-reviewed: output path for the regenerated PUBLIC_EXPORT.json",
    )
    parser.add_argument(
        "--paths",
        nargs="+",
        help=(
            "refresh-reviewed / admit-new-reviewed: explicit exact implementation paths to refresh "
            "or exact new public paths to admit"
        ),
    )
    args = parser.parse_args(argv)
    if args.command == "admit-new-reviewed":
        if args.trusted_candidate_policy is not None or args.policy_delta_authority is not None:
            print(
                "provenance ledger admission: ADMISSION_ARGUMENT_REJECTED: "
                "--trusted-candidate-policy/--policy-delta-authority belong to refresh-reviewed only",
                file=sys.stderr,
            )
            return 1
        missing = [
            name for name, value in (
                ("--trusted-ledger", args.trusted_ledger),
                ("--admission-authority", args.admission_authority),
                ("--candidate-tree", args.candidate_tree),
                ("--trusted-tree", args.trusted_tree),
                ("--trusted-policy", args.trusted_policy),
                ("--paths", args.paths),
            ) if value is None
        ]
        if missing:
            print(
                f"provenance ledger admission: ADMISSION_ARGUMENT_REQUIRED: missing {', '.join(missing)}",
                file=sys.stderr,
            )
            return 1
        try:
            result = admit_new_reviewed(
                trusted_ledger=args.trusted_ledger,
                admission_authority=args.admission_authority,
                candidate_tree=args.candidate_tree,
                trusted_tree=args.trusted_tree,
                paths=args.paths,
                trusted_policy=args.trusted_policy,
                trusted_manifest=args.trusted_manifest,
                trusted_baseline_ledger=args.trusted_baseline_ledger,
                require_exact_blob_approvals=args.require_reviewed_blobs,
            )
        except RefreshError as error:
            print(f"provenance ledger admission: {error.code}: {error}", file=sys.stderr)
            return 1
        print(
            "provenance ledger admission: admitted "
            f"{len(result['paths'])} exact new path(s); generated "
            f"{len(result['ledger']['entries'])} entries; candidate_tree={result['candidate_tree']}"
        )
        return 0
    if args.command == "refresh-reviewed":
        if args.admission_authority is not None:
            print(
                "provenance ledger refresh: REFRESH_ARGUMENT_REJECTED: "
                "--admission-authority belongs to admit-new-reviewed only",
                file=sys.stderr,
            )
            return 1
        missing = [
            name for name, value in (
                ("--trusted-ledger", args.trusted_ledger),
                ("--candidate-tree", args.candidate_tree),
                ("--trusted-tree", args.trusted_tree),
                ("--trusted-policy", args.trusted_policy),
                ("--paths", args.paths),
            ) if value is None
        ]
        if missing:
            print(
                f"provenance ledger refresh: REFRESH_ARGUMENT_REQUIRED: missing {', '.join(missing)}",
                file=sys.stderr,
            )
            return 1
        try:
            result = refresh_reviewed(
                trusted_ledger=args.trusted_ledger,
                candidate_tree=args.candidate_tree,
                trusted_tree=args.trusted_tree,
                paths=args.paths,
                output=args.output,
                export_output=args.export_output,
                trusted_policy=args.trusted_policy,
                trusted_manifest=args.trusted_manifest,
                trusted_baseline_ledger=args.trusted_baseline_ledger,
                trusted_candidate_policy=args.trusted_candidate_policy,
                policy_delta_authority=args.policy_delta_authority,
            )
        except RefreshError as error:
            print(f"provenance ledger refresh: {error.code}: {error}", file=sys.stderr)
            return 1
        print(
            "provenance ledger refresh: generated "
            f"{len(result['ledger']['entries'])} entries for {len(result['paths'])} exact path(s); "
            f"candidate_tree={result['candidate_tree']}"
        )
        return 0
    if args.check:
        check_output = args.output or DEFAULT_OUTPUT
        if not check_output.is_file():
            print(
                "provenance ledger: checked-in public ledger is absent",
                file=sys.stderr,
            )
            return 1
        document = json.loads(check_output.read_text(encoding="utf-8"))
    else:
        if not args.implementation_ledger.is_file():
            print(
                "provenance ledger: detailed development ledger is absent; refusing to synthesize "
                "public provenance from broad defaults (use --check on the checked-in ledger)",
                file=sys.stderr,
            )
            return 1
        try:
            document = build_ledger(
                args.output or DEFAULT_OUTPUT,
                implementation_ledger=args.implementation_ledger,
            )
        except RuntimeError as error:
            print(f"provenance ledger: {error}", file=sys.stderr)
            return 1
    errors = validate_ledger(document, require_resolved=True)
    if errors:
        for message in errors:
            print(f"provenance ledger: {message}", file=sys.stderr)
        return 1
    print(f"provenance ledger: {'checked' if args.check else 'generated'} {len(document['entries'])} explicit entries")
    if args.check and not args.implementation_ledger.is_file():
        print(
            "provenance ledger: note: detailed development ledger is absent; the checked-in ledger is "
            "validated structurally (entries, classes, resolution; it carries claims, not content "
            "hashes) but attestation claims are not "
            "authenticated here -- attestation is asserted by the release flow against the detailed "
            "development ledger or an externally trusted copy",
            file=sys.stderr,
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())


# Public names for the admission decisions that other provenance tools share
# (tools/provenance_record_gap.py); the verifier's existing imports keep the
# underscore names.
admission_requires_implementation = _admission_requires_implementation
class_for = _class_for
