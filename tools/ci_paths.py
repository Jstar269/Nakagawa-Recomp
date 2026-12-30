# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Classify a change for the path-gated public CI workflow.

The classifier deliberately errs toward running a gate.  It has no game-input
dependencies and can be exercised with ``--files`` in unit tests.  In GitHub
Actions it reads the event payload and the checked-out commit history, then
writes boolean outputs to ``GITHUB_OUTPUT``.

Its one repository dependency is the publication policy.  Whether a path is
published is a fact the policy already owns, so ``_is_public_surface`` asks the
policy rather than maintaining a second, drifting list; it fails closed to "in
the surface" when the policy cannot be read.  It is intentionally not used to
widen ``run_python`` here: every tracked file is published, so that would make
the Python gate unconditional and buy nothing, because the publication audit
already runs ungated in the hygiene jobs on every event.  The output is exported so a
local readiness check can route the same decision, where no ungated equivalent
runs.
"""

from __future__ import annotations

import argparse
import ast
from datetime import datetime
from functools import lru_cache
import json
import os
from pathlib import Path, PurePosixPath
import re
import subprocess
import sys
from typing import TYPE_CHECKING, Callable, Iterable, Literal, Mapping, Sequence, TypedDict
import urllib.request

if TYPE_CHECKING:
    from .publication_policy import Policy


ROOT = Path(__file__).resolve().parents[1]


def _normalise(path: str) -> str:
    normalised = path.replace("\\", "/")
    while normalised.startswith("./"):
        normalised = normalised[2:]
    return normalised


def _is_markdown(path: str) -> bool:
    return PurePosixPath(path).suffix.lower() in {".md", ".mdx", ".markdown"}


def _is_docs(path: str) -> bool:
    return (
        path.startswith("docs/")
        or path.startswith(".github/ISSUE_TEMPLATE/")
        or path.startswith(".github/PULL_REQUEST_TEMPLATE")
        or path in {"README.md", "AGENTS.md", ".github/copilot-instructions.md"}
        or _is_markdown(path)
    )


def _is_workflow_ci(path: str) -> bool:
    logical_path = _logical_tool_path(path) or path
    return (
        logical_path.startswith(".github/workflows/")
        or logical_path.startswith(".github/actions/")
        or logical_path
        in {
            "tools/ci_paths.py",
            "tools/test_ci_paths.py",
            "tools/ci_required.py",
            "tools/test_ci_required.py",
            "tools/ci_test_shards.py",
            "tools/test_ci_test_shards.py",
        }
    )


def _is_dependency_metadata(path: str) -> bool:
    return path in {
        ".github/dependabot.yml",
        ".pre-commit-config.yaml",
        "pyproject.toml",
        "requirements.txt",
        "requirements-dev.txt",
        "Pipfile",
        "Pipfile.lock",
        "poetry.lock",
    } or path.startswith("requirements/")


def _is_installer(path: str) -> bool:
    """Inputs whose Windows Setup build or installation check must run."""

    return (
        path.startswith("assets/installer/")
        or path == "assets/upstream/innosetup.lock.json"
        or path in {
            "tools/build_installer.py",
            "tools/verify_installer.py",
            "tools/stage_install.py",
            "tools/test_installer.py",
            "tools/test_stage_install.py",
            # The CI package step runs the DLL stager, and LICENSE is the installer's licence page.
            "tools/stage_runtime_dlls.py",
            "tools/test_stage_runtime_dlls.py",
            "LICENSE",
        }
    )


GENERATED_PUBLIC_METADATA = frozenset(
    {
        "PUBLIC_EXPORT.json",
        "assets/public_provenance_ledger.json",
        "assets/public_source_profile.json",
    }
)


def _is_generated_public_metadata(path: str) -> bool:
    """True for the derived public metadata the publication gate exists to protect.

    These files are regenerated from the tracked tree by nearly every publish, so
    treating them as unknown paths made ``force_full`` fire on 106 of 111 commits and
    saturated the routing the classifier computes.  They are publication artifacts,
    not an unrecognised file class: recognising them routes the publication gate while
    leaving the fail-closed rule intact for genuinely unknown paths.
    """
    return path in GENERATED_PUBLIC_METADATA


#: The public-export candidate path and the gates it runs (tools/build_public_export.py).
#: A change to any of them routes ``security_publication``, which is what runs the hosted
#: fail-closed export exercise in ci.yml's public_export job: a change that let an
#: uncleared candidate through must meet the check written to catch it before it lands.
PUBLIC_EXPORT_TOOLS = frozenset(
    {
        "tools/build_public_export.py",
        "tools/public_export.py",
        "tools/public_candidate.py",
        "tools/publication_policy.py",
        "tools/history_audit.py",
        "tools/verify_sbom.py",
    }
)


def _is_security_publication(path: str) -> bool:
    logical_path = _logical_tool_path(path) or path
    name = PurePosixPath(logical_path).name
    return (
        logical_path.startswith(".github/ISSUE_TEMPLATE/")
        or name in {"SECURITY.md", "SECURITY.txt", "NOTICE", "NOTICE.md", "LICENSE", "LICENSE.md"}
        or logical_path.startswith("docs/PUBLICATION")
        or logical_path.startswith("docs/LEGAL")
        or logical_path.startswith("docs/provenance/")
        or logical_path == "docs/INDEPENDENCE_CAMPAIGN.md"
        or _is_generated_public_metadata(logical_path)
        or logical_path in {
            "tools/publish_audit.py",
            "tools/generate_sbom.py",
            "tools/verify_key_scrub.py",
            "tools/modified_file_notice_audit.py",
            "tools/provenance_record_gap.py",
        }
        or logical_path in PUBLIC_EXPORT_TOOLS
    )


@lru_cache(maxsize=1)
def _public_policy() -> Policy | None:
    """Load the publication policy once, or ``None`` when it is unreadable.

    Imported lazily so that importing this module never depends on the policy
    parsing cleanly; a broken policy must still let the classifier run and route
    *everything*, which is what ``_is_public_surface`` does on ``None``.
    """
    try:
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import publication_policy

        returned: Policy | None = publication_policy.load_policy(ROOT / "assets" / "public_source_profile.json")
        return returned
    except Exception:
        return None


@lru_cache(maxsize=1)
def _regenerated_outputs() -> frozenset[str] | None:
    """The tracked files ``tools/regen_all.py --check`` regenerates, or ``None`` when unreadable.

    Read from regen_all's own step table, so a new generator is routed without a second
    list here. A skipped step's outputs are left out: ``--check`` never runs those, and
    each has its own gate (its skip reason names it).
    """
    try:
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import regen_all

        return frozenset(output for step in regen_all.STEPS if not step.skip for output in step.outputs)
    except Exception:
        return None


def _is_regenerated_output(path: str) -> bool:
    """True for a file a generator writes; an unreadable step table fails closed (every path).

    A hand edit to one is caught only by the generators' freshness checks, which run in the
    quick checks of a light run and in the Python tooling job of a full run. Routing it to
    the Python job keeps that true for a change that is otherwise documentation only.
    """
    outputs = _regenerated_outputs()
    return outputs is None or path in outputs


@lru_cache(maxsize=1)
def _windows_only_test_modules() -> frozenset[str] | None:
    """The ``tools/test_*.py`` modules whose tests windows_runtime's "Run the Windows-only Python
    tests" step runs, or ``None`` when they cannot be computed.

    Read from ``tools/ci_test_shards.py --windows-only``'s own selection, so the route and the
    step cannot name different modules.
    """
    try:
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import ci_test_shards

        modules = [module for module in ci_test_shards.discover_modules()
                   if module not in ci_test_shards.WINDOWS_ONLY_RUN_ELSEWHERE]
        return frozenset(name.split(".", 1)[0] for name in ci_test_shards.windows_only_tests(modules))
    except Exception:
        return None


def _is_windows_only_test(path: str) -> bool:
    """True for a ``tools/test_*.py`` module holding a test only the Windows job runs; an
    unreadable selection fails closed (every such module).

    The Linux shards skip those tests, so the module's own change routes the Windows job.
    """
    pure = PurePosixPath(_normalise(path))
    if pure.parent != PurePosixPath("tools") or not pure.name.startswith("test_") or pure.suffix != ".py":
        return False
    modules = _windows_only_test_modules()
    return modules is None or pure.stem in modules


@lru_cache(maxsize=1)
def _tests_listed_by_job() -> dict[str, frozenset[str]] | None:
    """The ``tools/test_*.py`` modules ``allowed_skips`` (``tools/ci_test_weights.json``) lists for
    each job's steps, by job, or ``None`` when the list cannot be read.

    The other Python steps skip those tests, and the step an entry names runs them, so this is
    where to read which modules such a step runs.
    """
    try:
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import ci_test_shards

        listed: dict[str, set[str]] = {}
        for entry in ci_test_shards.load_weight_data().allowed_skips:
            if entry.runs_in:
                listed.setdefault(entry.runs_in.partition(": ")[0], set()).update(
                    test.split(".", 1)[0] for test in entry.tests)
        return {job: frozenset(modules) for job, modules in listed.items()}
    except Exception:
        return None


def _is_android_job_test(path: str) -> bool:
    """True for a test module ``android_build`` runs, or the ``tools/<subject>.py`` it tests; an
    unreadable list fails closed (every ``tools/test_*.py`` module).

    The self-hosted pool has no JDK, so on a landing batch the Python shards skip those tests and
    only ``android_build`` runs them (#5498). ``run_native`` is the flag that starts it.
    """
    pure = PurePosixPath(_normalise(path))
    if pure.parent != PurePosixPath("tools") or pure.suffix != ".py":
        return False
    listed = _tests_listed_by_job()
    if listed is None:
        return pure.name.startswith("test_")
    return bool({pure.stem, f"test_{pure.stem}"} & listed.get("android_build", frozenset()))


def _is_public_surface(path: str) -> bool:
    """True when the policy publishes this path.

    Any change to a published path can invalidate the public provenance ledger
    and ``PUBLIC_EXPORT.json``, so it must route the publication and provenance
    integrity gates.  Asking the policy keeps this in step with the surface
    automatically; an unreadable policy fails closed.
    """
    policy = _public_policy()
    if policy is None:
        return True
    try:
        returned: bool = policy.resolve(path).disposition == "included"
        return returned
    except Exception:
        return True


def _is_manager(path: str) -> bool:
    return PurePosixPath(path).suffix.lower() in {".ps1", ".psm1"}


def _is_title_manifest(path: str) -> bool:
    logical_path = _logical_tool_path(path) or path
    return (
        logical_path.startswith("assets/titles/")
        or logical_path == "assets/title_manifest.schema.json"
        or logical_path.startswith("tools/title_")
    )


def _is_build_system(path: str) -> bool:
    logical_path = _logical_tool_path(path) or path
    name = PurePosixPath(logical_path).name
    return (
        logical_path in {"Makefile", "GNUmakefile", "CMakeLists.txt"}
        or logical_path.startswith("mk/")
        or logical_path.startswith("cmake/")
        # tools/build_installer.py builds only the Windows Setup.exe: it routes the
        # installer gate (_is_installer), not the native build.
        or (logical_path.startswith("tools/build") and not _is_installer(logical_path))
        or logical_path.startswith("tools/hst_")
        or logical_path in {
            "tools/nk_doctor.py",
            "tools/nk_doctor_checks.py",
            "tools/nk_doctor_core.py",
            "tools/nk_safety.ps1",
        }
        or logical_path.startswith("tools/pspdev_")
        or name.endswith(".mk")
    )


# ---- Makefile recipe-only routing (#702) ------------------------------------------
#
# A change to the top-level Makefile normally classifies as ``build_system``, which
# routes every gate.  That is right for anything that can change how a shared object,
# flag or rule is built, and wrong for the common edit that only rewrites the recipe
# of one phony tool or test target (``player-ui-regressions``, ``contrib-check``):
# such an edit changes what that target runs, not how any variable, flag, header or
# shared rule is defined.  A file rule that depends on the phony target still runs
# the new recipe, so the narrowed route keeps every native and Windows gate (they
# execute recipes) and only trims Python modules that neither read the Makefile nor
# run make.
#
# ``makefile_recipe_only_targets`` proves that narrower claim structurally or returns
# None.  It parses both revisions into per-line kinds, diffs them line by line, and
# accepts the change only when
#
# * every removed and added line is a comment, a blank line, or a recipe line of an
#   explicit rule whose targets are all literal names declared ``.PHONY``;
# * every unchanged line keeps exactly the same kind and owning targets, so an edit
#   cannot reshape its neighbours (a dropped line continuation, a recipe that now
#   belongs to a different header); and
# * neither revision uses a construct the parser does not model
#   (``.RECIPEPREFIX``, an unterminated ``define``, a recipe line outside a rule).
#
# Everything else -- a variable or flag assignment, a rule header or prerequisite, a
# pattern or static-pattern rule, a file-producing rule's recipe, a conditional, an
# include, a ``.PHONY`` list -- returns None, and the path keeps the full
# ``build_system`` routing.  None is also the answer whenever either revision cannot
# be read.

_MAKE_CONDITIONALS = frozenset({"ifeq", "ifneq", "ifdef", "ifndef", "else", "endif"})
_MAKE_DIRECTIVES = frozenset(
    {"include", "-include", "sinclude", "export", "unexport", "override", "private", "vpath", "undefine"}
)
_MAKE_ASSIGNMENT = re.compile(
    r"^(?P<prefix>(?:(?:override|export|private)\s+)*)(?P<name>[^\s:#=]+)\s*(?P<op>:{1,3}=|\?=|\+=|!=|=)"
)
_MAKE_RULE_HEADER = re.compile(r"^(?P<targets>[^:=#]+?)\s*(?P<colons>::?)(?![=:])(?P<rest>.*)$")
_MAKE_VARIABLE_REF = re.compile(r"\$[({]([A-Za-z0-9_.-]+)[)}]")


class _MakefileUnsupported(ValueError):
    """The Makefile uses a construct this structural classifier does not model."""


def _strip_make_comment(text: str) -> str:
    """Drop an unescaped ``#`` comment from a non-recipe logical line."""

    index = 0
    while True:
        index = text.find("#", index)
        if index < 0:
            return text
        backslashes = len(text[:index]) - len(text[:index].rstrip("\\"))
        if backslashes % 2 == 0:
            return text[:index]
        index += 1


def _continues(line: str) -> bool:
    """True when ``line`` continues onto the next one.

    GNU make joins lines only on an odd number of trailing backslashes; an even
    count is literal backslashes (``C:\\\\``) and ends the line.
    """

    return (len(line) - len(line.rstrip("\\"))) % 2 == 1


_DEFINE_PREFIXES = frozenset({"override", "export", "private"})


def _opens_define(words: Sequence[str]) -> bool:
    """Return whether whitespace-split ``words`` open a ``define`` block.

    The directive may follow any run of ``override``/``export``/``private``
    prefixes; splitting on whitespace accepts tab separators as GNU make does.
    """

    index = 0
    while index < len(words) and words[index] in _DEFINE_PREFIXES:
        index += 1
    return index < len(words) and words[index] == "define"


_RecipeLineKind = tuple[Literal["recipe"], tuple[str, ...], bool]
_SimpleLineKind = tuple[Literal["blank", "comment"]]
_OtherLineKind = tuple[Literal["other"], str]
_RuleHeaderLineKind = tuple[Literal["other"], Literal["rule-header"], tuple[str, ...], str]
_MakefileLineKind = _RecipeLineKind | _SimpleLineKind | _OtherLineKind | _RuleHeaderLineKind


def _makefile_line_kinds(text: str) -> tuple[list[_MakefileLineKind], frozenset[str]]:
    """Return one kind tuple per physical line, and the literal ``.PHONY`` names.

    Kinds are ``("blank",)``, ``("comment",)``, ``("recipe", targets, explicit)``
    and ``("other", detail)``.  ``targets`` is the owning rule's target tuple and
    ``explicit`` is False for pattern, static-pattern and computed-name rules.
    """

    lines = text.split("\n")
    kinds: list[_MakefileLineKind] = []
    context: tuple[tuple[str, ...], bool] | None = None
    phony_words: list[str] = []
    simple_values: dict[str, list[str]] = {}
    assignment_counts: dict[str, int] = {}
    in_define = False
    depth = 0
    index = 0
    while index < len(lines):
        start = index
        logical = lines[index]
        while _continues(logical) and index + 1 < len(lines):
            index += 1
            logical = logical[:-1] + " " + lines[index]
        span = index - start + 1
        index += 1
        raw = lines[start]

        if in_define:
            kinds.extend([("other", "define")] * span)
            words = logical.strip().split()
            if words[:1] == ["endef"]:
                in_define = False
            elif _opens_define(words):
                # GNU make nests define blocks; the first endef would close only
                # the inner one. Not modelled, so refuse to narrow.
                raise _MakefileUnsupported(f"line {start + 1}: nested define")
            continue
        if raw.startswith("\t"):
            if context is None:
                raise _MakefileUnsupported(f"line {start + 1}: recipe line outside a rule")
            kinds.extend([("recipe", context[0], context[1])] * span)
            continue
        stripped = logical.strip()
        if not stripped:
            kinds.extend([("blank",)] * span)
            continue
        if stripped.startswith("#"):
            kinds.extend([("comment",)] * span)
            continue
        if ".RECIPEPREFIX" in stripped:
            raise _MakefileUnsupported(f"line {start + 1}: .RECIPEPREFIX is not modelled")
        code = _strip_make_comment(stripped).strip()
        first = code.split(None, 1)[0] if code else ""
        if first in _MAKE_CONDITIONALS:
            # A conditional may sit inside a recipe; it does not end the rule context.
            if first in {"ifeq", "ifneq", "ifdef", "ifndef"}:
                depth += 1
            elif first == "endif":
                depth -= 1
            kinds.extend([("other", "conditional")] * span)
            continue
        if _opens_define(code.split()):
            in_define = True
            kinds.extend([("other", "define")] * span)
            if code.split()[-1:] == ["endef"]:
                in_define = False
            continue
        context = None
        assignment = _MAKE_ASSIGNMENT.match(code)
        header = _MAKE_RULE_HEADER.match(code)
        if assignment:
            name = assignment.group("name")
            assignment_counts[name] = assignment_counts.get(name, 0) + 1
            if depth == 0 and not assignment.group("prefix") and assignment.group("op") in {"=", ":=", "::="}:
                simple_values[name] = code[assignment.end():].split()
            kinds.extend([("other", "assignment")] * span)
            continue
        if first in _MAKE_DIRECTIVES:
            kinds.extend([("other", "directive")] * span)
            continue
        if header is None:
            kinds.extend([("other", "unparsed")] * span)
            continue
        targets = tuple(header.group("targets").split())
        rest = header.group("rest")
        recipe_part = ""
        if ";" in rest:
            rest, recipe_part = rest.split(";", 1)
        if _MAKE_ASSIGNMENT.match(rest.strip()):
            # ``target: VAR = value`` is a target-specific variable, not a rule; a
            # tab line after it is not modelled as anyone's recipe.
            kinds.extend([("other", "target-variable")] * span)
            continue
        explicit = (
            bool(targets)
            and ":" not in rest
            and not any("%" in target or "$" in target for target in targets)
        )
        if targets == (".PHONY",) and depth == 0:
            # A conditionally declared phony target is not phony in every
            # configuration, so only unconditional declarations count.
            phony_words.extend(rest.split())
        context = (targets, explicit)
        kinds.extend([("other", "rule-header", targets, recipe_part.strip())] * span)

    if in_define:
        raise _MakefileUnsupported("unterminated define")

    phony: set[str] = set()
    for word in phony_words:
        reference = _MAKE_VARIABLE_REF.fullmatch(word)
        if reference is None:
            if "$" not in word:
                phony.add(word)
            continue
        name = reference.group(1)
        # Only a name assigned exactly once, recursively or simply, to literal words
        # is expanded; anything appended, conditional or computed stays unresolved,
        # which keeps its targets out of the phony set and therefore out of the
        # narrow route.
        values = simple_values.get(name)
        if assignment_counts.get(name) == 1 and values is not None and not any("$" in v for v in values):
            phony.update(values)
    return kinds, frozenset(phony)


def makefile_recipe_only_targets(old_text: str, new_text: str) -> tuple[str, ...] | None:
    """Return the phony targets whose recipes alone changed, or None.

    An empty tuple means only comments or blank lines changed.  None means the change
    is not provably recipe-only and must keep the full ``build_system`` routing.
    """

    import difflib

    try:
        old_kinds, old_phony = _makefile_line_kinds(old_text)
        new_kinds, new_phony = _makefile_line_kinds(new_text)
    except (_MakefileUnsupported, RecursionError):
        return None
    if old_phony != new_phony:
        return None

    def narrow(kind: _MakefileLineKind, phony: frozenset[str]) -> bool:
        if kind[0] in {"blank", "comment"}:
            return True
        if kind[0] != "recipe":
            return False
        if not kind[2]:
            return False
        return all(target in phony for target in kind[1])

    old_lines = old_text.split("\n")
    new_lines = new_text.split("\n")
    targets: set[str] = set()
    matcher = difflib.SequenceMatcher(None, old_lines, new_lines, autojunk=False)
    for tag, old_start, old_end, new_start, new_end in matcher.get_opcodes():
        if tag == "equal":
            if old_kinds[old_start:old_end] != new_kinds[new_start:new_end]:
                return None
            continue
        for kinds, phony, start, end in (
            (old_kinds, old_phony, old_start, old_end),
            (new_kinds, new_phony, new_start, new_end),
        ):
            for kind in kinds[start:end]:
                if not narrow(kind, phony):
                    return None
                if kind[0] == "recipe":
                    targets.update(kind[1])
    return tuple(sorted(targets))


def _is_native_runtime(path: str) -> bool:
    suffix = PurePosixPath(path).suffix.lower()
    return (
        path.startswith("src/")
        or path.startswith("include/")
        or path.startswith("assets/vfpu/")
        or path.startswith("assets/shaders/")
        or suffix in {".c", ".cc", ".cpp", ".h", ".hpp"}
        or path in {"driver.c", "recomp.h"}
    )


def _is_native_tool(path: str) -> bool:
    """Return true for Python tools whose output/semantics feed native gates."""

    logical_path = _logical_tool_path(path)
    if logical_path is None:
        return False
    # The pinned corpus smoke checks native presentations with the shared PPM reader.
    if logical_path in {"tools/homebrew_corpus.py", "tools/make_showcase_animation.py"}:
        return True
    name = PurePosixPath(logical_path).name
    prefixes = (
        "analyze",
        "boot_gate",
        "codegen",
        "gen_microtest",
        "gl_",
        "hle_",
        "host_stubs",
        "import_audit",
        "imports",
        "microtest",
        "native_",
        "prxload",
        "psp_import",
        "pspdev",
        "ref_",
        "savedata_",
        "sched_",
        "shader_embed",
        "title_",
        "verify_gates",
        "vfpu_",
    )
    if name.startswith(prefixes) or name.endswith("_c.py"):
        return True
    closure = _native_tool_import_closure()
    if closure is None:
        return True
    return logical_path in closure or any(
        logical_path.startswith(entry) for entry in closure if entry.endswith("/")
    )


#: The code generator and the analyzer, whose modules shape the generated C, and the command
#: (``nk_cli.py``) that builds a game's package in the native, Windows and Android jobs: editing
#: one of them, or a tools module one imports, directly or not, must run those gates.
_NATIVE_TOOL_ROOTS = ("codegen", "analyze", "imports", "nk_cli")


def _tools_module_path(name: str) -> str | None:
    """``tools/<name>.py``, or ``tools/<name>/`` for a package, when it exists in this tree."""

    if (ROOT / "tools" / f"{name}.py").is_file():
        return f"tools/{name}.py"
    if (ROOT / "tools" / name / "__init__.py").is_file():
        return f"tools/{name}/"
    return None


def _tool_imports(source: Path) -> Iterable[str]:
    """Resolve script and package imports to names directly under tools/."""
    depth = len(source.relative_to(ROOT / "tools").parts)
    tree = ast.parse(source.read_text(encoding="utf-8"), filename=str(source))
    for node in ast.walk(tree):
        if isinstance(node, ast.Import):
            for alias in node.names:
                yield alias.name.removeprefix("tools.").split(".", 1)[0]
        elif isinstance(node, ast.ImportFrom):
            if node.level and node.level != depth:
                continue  # Imports within a package are covered by scanning the whole package.
            if not node.module or (not node.level and node.module == "tools"):
                yield from (alias.name for alias in node.names)
            else:
                module = node.module if node.level else node.module.removeprefix("tools.")
                yield module.split(".", 1)[0]


@lru_cache(maxsize=1)
def _native_tool_import_closure() -> frozenset[str] | None:
    """The tools modules ``_NATIVE_TOOL_ROOTS`` load, or None when unreadable.

    Read from the imports themselves, so a new helper module (``entry_frame_balance``,
    ``elf_bounds``) routes the native gates without a name prefix being added here. A
    package is named by its folder (``tools/<name>/``) and counts whole, with what each of
    its modules imports. None makes every tools module a native tool.
    """

    found: set[str] = set()
    pending = [path for path in (_tools_module_path(name) for name in _NATIVE_TOOL_ROOTS) if path]
    try:
        while pending:
            path = pending.pop()
            if path in found:
                continue
            found.add(path)
            sources = sorted((ROOT / path).rglob("*.py")) if path.endswith("/") else [ROOT / path]
            for source in sources:
                for module in _tool_imports(source):
                    target = _tools_module_path(module)
                    if target is not None and target not in found:
                        pending.append(target)
    except (OSError, SyntaxError, UnicodeDecodeError, ValueError):
        return None
    return frozenset(found)


def _logical_tool_path(path: str) -> str | None:
    """Map one ``tools/test_<subject>.py`` path to its logical tool subject.

    The mapping is intentionally one-way and non-recursive: subsystem
    predicates inspect the subject as if it were the implementation file, so a
    test cannot accidentally classify itself through a second test prefix.
    """

    normalised = _normalise(path)
    pure_path = PurePosixPath(normalised)
    if not normalised.startswith("tools/") or pure_path.suffix.lower() != ".py":
        return None
    if not pure_path.name.startswith("test_"):
        return normalised
    return str(pure_path.with_name(pure_path.name[5:]))


def _is_python_tool(path: str) -> bool:
    # Data artefacts under tools/ are inputs and outputs of the Python pipeline,
    # not a separate surface: tools/import_audit_baseline.json is regenerated by
    # hle_manifest.py --write-baseline, and tools/psp_oracle/manifest.json is
    # consumed by the oracle tooling. Leaving them unclassified made every HLE
    # registration change an `unknown_paths` hit, which sets force_full and drags
    # in gates the change cannot affect. The Python gate is the one that actually
    # validates these files -- test_hle_manifest asserts the baseline is current
    # and reproducible -- so classifying them here neither skips nor weakens a
    # check that was doing real work.
    #
    # `tools/README.md` is Markdown, not Python, but it is the *subject* of a
    # Python regression: `tools/test_lint_docs.py` compares its module index
    # against the tracked `tools/` module set and fails closed on drift. Routing
    # the file whose content can break that test is what makes the check enforced
    # rather than advisory -- otherwise the hosted `python_tests` job is skipped
    # for exactly the edit that breaks it, and the check only runs in the change
    # that introduces it. It is named individually instead of through the
    # `markdown` flag so every other Markdown-only edit keeps skipping the Python
    # matrix.
    return (
        path.startswith("tools/")
        and (path.endswith(".py") or path.endswith(".json") or path.endswith(".toml"))
        or path
        in {
            "pyproject.toml",
            "requirements.txt",
            "requirements-dev.txt",
            "Pipfile",
            "Pipfile.lock",
            "poetry.lock",
            "tools/README.md",
        }
    )


#: Python sources whose text can pin a documentation file: every module under tools/, since
#: a test reads a document directly (``ROOT / "docs" / "SETUP.md"``) or runs a tool that does.
#: This classifier and its own test are left out: they name documentation paths only as
#: routing fixtures.
_DOCS_READER_GLOB = "tools/**/*.py"
_DOCS_READER_EXCLUDED = frozenset({"tools/ci_paths.py", "tools/test_ci_paths.py"})
#: Non-tools Python test modules that hosted CI runs in ``native_tools`` and
#: ``windows_runtime`` rather than the Python shards (for example
#: ``tests/native/test_player_ui.py``, run via ``make player-ui-regressions``).
_NATIVE_DOCS_READER_GLOBS = ("tests/native/**/*.py", "tests/**/test_*.py", "tests/**/selftest*.py")
_NAME_CHARACTERS = frozenset("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")


def _code_string_literals(text: str) -> str:
    """Every non-docstring string literal in ``text``, or ``text`` whole when it fails to parse.

    Collects every ``str`` constant in the AST, including the literal parts of f-strings,
    and skips docstrings (the first statement of a module, class or function body when it
    is a string expression). Comments are dropped by ``ast.parse``. An unparseable module
    contributes its whole text so a broken file can only route more, never less.
    """

    try:
        tree = ast.parse(text)
    except (SyntaxError, ValueError, RecursionError):
        return text

    docstring_nodes: set[ast.AST] = set()
    for node in ast.walk(tree):
        if isinstance(node, (ast.Module, ast.ClassDef, ast.FunctionDef, ast.AsyncFunctionDef)) and node.body:
            first = node.body[0]
            if (
                isinstance(first, ast.Expr)
                and isinstance(first.value, ast.Constant)
                and isinstance(first.value.value, str)
            ):
                docstring_nodes.add(first.value)

    return "\n".join(
        node.value
        for node in ast.walk(tree)
        if isinstance(node, ast.Constant) and isinstance(node.value, str) and node not in docstring_nodes
    )


def _read_doc_reader_sources(
    globs: Sequence[str],
    excluded: frozenset[str] = frozenset(),
    *,
    required_dir: str | None = None,
    code_literals_only: bool = False,
) -> str | None:
    """Concatenated text of Python sources matching ``globs``, or None when unreadable."""

    chunks: list[str] = []
    seen: set[Path] = set()
    try:
        if required_dir is not None and not (ROOT / required_dir).is_dir():
            return None
        for pattern in globs:
            for path in sorted(ROOT.glob(pattern)):
                if path in seen or not path.is_file():
                    continue
                if path.relative_to(ROOT).as_posix() in excluded:
                    continue
                seen.add(path)
                text = path.read_text(encoding="utf-8", errors="replace")
                chunks.append(_code_string_literals(text) if code_literals_only else text)
    except OSError:
        return None
    return "\n".join(chunks)


@lru_cache(maxsize=1)
def _docs_reader_sources() -> str | None:
    """Text of every tools Python module that can read a document, or None when unreadable."""

    return _read_doc_reader_sources((_DOCS_READER_GLOB,), _DOCS_READER_EXCLUDED, required_dir="tools")


@lru_cache(maxsize=1)
def _native_docs_reader_sources() -> str | None:
    """Code string literals of every non-tools Python test module, or None when unreadable.

    Narrower than ``_docs_reader_sources`` (which scans whole module text): the native,
    Windows and installer jobs this feeds are the most expensive jobs in the workflow, so
    prose mentions in comments or docstrings (such as ``AGENTS.md``) must not start them.
    """

    return _read_doc_reader_sources(
        _NATIVE_DOCS_READER_GLOBS,
        required_dir="tests",
        code_literals_only=True,
    )


def _names_file(text: str, name: str) -> bool:
    """Whether ``text`` names the file ``name`` whole (``CI.md`` is not in ``PUBLIC_CI.md``)."""

    start = text.find(name)
    while start != -1:
        before = text[start - 1] if start else ""
        end = start + len(name)
        after = text[end] if end < len(text) else ""
        if before not in _NAME_CHARACTERS and before != "." and after not in _NAME_CHARACTERS:
            return True
        start = text.find(name, start + 1)
    return False


@lru_cache(maxsize=256)
def _is_test_read_doc(path: str) -> bool:
    """True for a documentation path whose file name a tools Python module names.

    Such a document can be the subject of a Python test (``test_prereq_fetcher`` pins every
    allowlisted host in docs/SETUP.md), so an edit to it alone must run the Python suite:
    routed to the docs gate only, the hosted ``python_tests`` job was skipped for exactly the
    edit that breaks the test, and main stayed red until the nightly run. The match is on the
    file name, so it errs toward running the suite. A document no module names keeps the
    cheap docs-only route; one a tool reaches only through a glob (``docs/*.md``) is not seen
    here. An unreadable tools tree counts as naming every document.
    """

    sources = _docs_reader_sources()
    if sources is None:
        return True
    return _names_file(sources, PurePosixPath(_normalise(path)).name)


@lru_cache(maxsize=256)
def _is_native_test_read_doc(path: str) -> bool:
    """True for a documentation path named in a code string literal of a non-tools Python test.

    Non-tools Python test modules (such as ``tests/native/test_player_ui.py``, which runs
    ``make player-ui-regressions`` in ``native_tools`` and ``windows_runtime``) are not run
    by the Python shards, so an edit to a document they assert against (for example
    ``docs/PLAYER_UI_DESIGN.md``) must route the native and Windows jobs directly.

    Narrower than its sibling ``_is_test_read_doc``: the native, Windows and installer jobs
    it starts are the most expensive in the workflow, so only names appearing in code string
    literals (not comments or docstrings) count; an unparseable module still contributes its
    whole text, and an unreadable tests tree still counts as naming every document. Uses the
    same whole-file-name match (``_names_file``).
    """

    sources = _native_docs_reader_sources()
    if sources is None:
        return True
    return _names_file(sources, PurePosixPath(_normalise(path)).name)


#: The suffixes of the C and C++ sources the CMake build compiles or includes (``.inc`` files are
#: included by C sources). A change to one runs the quick tier's Linux C compile.
QUICK_C_SUFFIXES = (".c", ".h", ".inc", ".cpp", ".hpp")


def _is_quick_c(path: str) -> bool:
    """True for a path the quick tier's Linux C compile checks (docs/CI.md, "Quick and full checks"):
    a C or C++ source or header anywhere, or a CMake input. That job builds every CMake target in
    the full tier's two configurations, so the build files route it as the sources do."""

    path = _normalise(path)
    name = PurePosixPath(path).name
    return path.endswith(QUICK_C_SUFFIXES) or name == "CMakeLists.txt" or name.endswith(".cmake")


#: The player UI tests' own files outside ``src/player/`` and ``src/ui/``: the regression driver and
#: the C selftests ``make player-ui-tests`` builds (mk/native_ui_tests.mk). tools/test_ci_paths.py
#: checks the list against those recipes.
QUICK_PLAYER_UI_TEST_FILES = frozenset({
    "tests/native/test_player_ui.py",
    "tests/native/osk_overlay_paint_selftest.c",
    "tests/native/test_launcher_secret.c",
    "tests/native/test_overlay_host.c",
    "tests/native/test_overlay_screens.c",
    "tests/native/test_player_screens.c",
    "tests/native/test_player_ui_art.c",
    "tests/native/test_player_ui_music.c",
    "tests/native/test_player_ui_snd0.c",
    "tests/native/test_ui_clip.c",
    "tests/native/test_ui_font_assets.c",
})


def _is_quick_player_ui(path: str) -> bool:
    """True for a path the quick tier's player UI job runs for: the player and the UI toolkit
    (``src/player/``, ``src/ui/``), the UI tests' own files, and a document a native-side Python
    test asserts against (``_is_native_test_read_doc``, such as docs/PLAYER_UI_DESIGN.md)."""

    path = _normalise(path)
    return (
        path.startswith(("src/player/", "src/ui/"))
        or path in QUICK_PLAYER_UI_TEST_FILES
        or (_is_docs(path) and _is_native_test_read_doc(path))
    )


#: Files whose text decides which Python test modules the native and Windows gates run.
#: Those gates normally run make targets and fixed ``unittest`` module names. The
#: OpenGL tests use discovery with a dedicated pattern. The classifier recognises
#: that pattern even when the pull request deletes a matching file.
#: ``tests/`` (the fixture tree included) is listed because a native-side Python driver can import a
#: tools test module (``tests/native/test_player_ui.py`` imports ``test_player_package_route``).
_NATIVE_GATE_SOURCE_GLOBS = (
    "Makefile",
    "GNUmakefile",
    "mk/*.mk",
    "CMakeLists.txt",
    ".github/workflows/*.yml",
    ".github/actions/**/*.yml",
    "tests/**/*.py",
    "tools/*.sh",
    "tools/*.ps1",
)
_NATIVE_GATE_SCRIPT_GLOB = "tools/*.py"


@lru_cache(maxsize=1)
def _native_gate_sources() -> str | None:
    """Text of the build and CI descriptors and tool scripts, or None when unreadable.

    Test modules and this classifier are left out: a test that merely names another test
    is not a gate that runs it. The modules ``allowed_skips`` lists for a step are added, because
    a step can read its tests from that list and name none itself. None makes
    ``_is_unexecuted_test`` answer False, so an unreadable tree keeps every native route.
    """

    listed = _tests_listed_by_job()
    if listed is None:
        return None

    chunks: list[str] = []
    try:
        for pattern in _NATIVE_GATE_SOURCE_GLOBS:
            for path in sorted(ROOT.glob(pattern)):
                chunks.append(path.read_text(encoding="utf-8", errors="replace"))
        for path in sorted(ROOT.glob(_NATIVE_GATE_SCRIPT_GLOB)):
            if path.name.startswith("test_") or path.name in {"ci_paths.py", "mypy_baseline.py"}:
                continue
            chunks.append(path.read_text(encoding="utf-8", errors="replace"))
    except OSError:
        return None
    chunks.extend(sorted(frozenset().union(*listed.values())))
    return "\n".join(chunks)


def _is_unexecuted_test(path: str) -> bool:
    """True for a ``tools/test_*.py`` module that no native or Windows gate runs.

    Such a change is exercised by the Python shards only, so it needs neither the native
    nor the Windows job even when the module's subject (``codegen``, ``hst_*``) is a
    native one. A module any build or CI descriptor or tool script names stays routed, and
    so does a CI classifier test (``_is_workflow_ci``), whose edit changes what CI runs.
    """

    normalised = _normalise(path)
    pure = PurePosixPath(normalised)
    if pure.parent != PurePosixPath("tools") or not pure.name.startswith("test_") or pure.suffix != ".py":
        return False
    if _is_workflow_ci(normalised) or pure.match("test_gl_*.py"):
        return False
    sources = _native_gate_sources()
    if sources is None:
        return False
    # A module that no longer exists (a deleted test) is still run by a descriptor that
    # names it, so the direct name check does not depend on the file being present.
    return pure.stem not in _gate_executed_tests(sources) and not _names_module(sources, pure.stem)


@lru_cache(maxsize=8)
def _identifiers(text: str) -> frozenset[str]:
    return frozenset(re.findall(r"[A-Za-z0-9_]+", text))


def _names_module(text: str, module: str) -> bool:
    """Whether ``text`` names ``module`` as a whole identifier (``test_a`` is not in ``test_a_b``)."""

    return module in _identifiers(text)


@lru_cache(maxsize=8)
def _gate_executed_tests(sources: str) -> frozenset[str]:
    """The ``tools/test_*.py`` modules a native or Windows gate runs, directly or by import.

    A module is run when the gate descriptors and scripts in ``sources`` name it. A module
    that one of those imports, or names as a string (``importlib.import_module``, a
    ``unittest`` target), is run through it, and so on. A module that cannot be parsed
    hides its imports, so every test module counts as run then.
    """

    tools = ROOT / "tools"
    modules = {path.stem for path in tools.glob("test_*.py")}
    executed = {module for module in modules if _names_module(sources, module)}
    pending = sorted(executed)
    while pending:
        module = pending.pop()
        try:
            tree = ast.parse((tools / f"{module}.py").read_text(encoding="utf-8"))
        except (OSError, SyntaxError, ValueError):
            return frozenset(modules)
        names: set[str] = set()
        for node in ast.walk(tree):
            if isinstance(node, ast.Import):
                names.update(alias.name for alias in node.names)
            elif isinstance(node, ast.ImportFrom):
                names.add(node.module or "")
                names.update(alias.name for alias in node.names)
            elif isinstance(node, ast.Constant) and isinstance(node.value, str):
                names.add(node.value)
        for name in names:
            for part in name.split("."):
                if part in modules and part not in executed:
                    executed.add(part)
                    pending.append(part)
    return frozenset(executed)


#: Languages Trusted CodeQL analyses (.github/workflows/codeql.yml). ``c-cpp``,
#: ``java-kotlin`` and ``python`` build nothing (``build-mode: none``), so only their own
#: source files and the workflow definitions the ``actions`` language reads can change a
#: result. The Java leg reads Java sources and Android manifests and nothing else: the
#: workflow removes every other file from its copy, build definitions and Kotlin included.
_CODEQL_SOURCE_SUFFIXES = frozenset(
    {".c", ".cc", ".cpp", ".cxx", ".c++", ".h", ".hh", ".hpp", ".hxx", ".h++", ".inc", ".inl", ".tcc",
     ".java",
     ".py", ".pyi", ".pyw"}
)


def _is_codeql_relevant(path: str) -> bool:
    normalised = _normalise(path)
    name = PurePosixPath(normalised).name
    return (
        PurePosixPath(normalised).suffix.lower() in _CODEQL_SOURCE_SUFFIXES
        or normalised.startswith((".github/workflows/", ".github/actions/", ".github/codeql/"))
        or name in {"action.yml", "action.yaml", "AndroidManifest.xml"}
    )


def codeql_scan_needed(paths: Iterable[str]) -> bool:
    """Whether a pull request's changed paths can change a Trusted CodeQL result.

    Fails closed: no paths, an unreadable history, any C/C++, Java, Python or workflow path
    (a deleted or renamed one included), or a path this function cannot classify with
    confidence (a quoted, escaped or control-character name, or one with leading or
    trailing whitespace) means a full analysis. Only a change made wholly of plainly named
    other files, for example documentation, assets or Makefiles, skips it.
    """

    listed = list(paths)
    if not listed or "<history-unavailable>" in listed:
        return True
    if not all(_is_plain_path(path) for path in listed):
        return True
    return any(_is_codeql_relevant(path) for path in listed)


#: Characters ``git diff`` uses to quote a name it printed without ``-z``.
QUOTING_CHARACTERS = '"'+chr(92)


def _is_plain_path(path: str) -> bool:
    """True when ``path`` is a name whose suffix can be trusted.

    ``git diff`` without ``-z`` prints a name with non-ASCII bytes as a double-quoted,
    octal-escaped string, so the suffix of ``src/<e-acute>.c`` becomes ``.c"``. Callers use
    ``-z``, but a quote, a backslash, a control character or edge whitespace still means
    the name was not read as written.
    """

    return (
        bool(path)
        and path == path.strip()
        and not any(ord(char) < 0x20 or ord(char) == 0x7F or char in QUOTING_CHARACTERS for char in path)
    )


def _printable_paths(paths: Iterable[str]) -> str:
    """The sorted names joined for the job log, each one that is not plain JSON-quoted.

    ``git diff -z`` keeps a newline or carriage return in a name. Printed raw, a line of
    such a name that starts with ``::`` is a workflow command in the job that prints it
    (the trusted CodeQL scope job included), so no raw control character reaches stdout.
    """

    return ",".join(path if _is_plain_path(path) else json.dumps(path) for path in sorted(paths))


def codeql_scope_from_git(base: str, head: str, cwd: Path | None = None) -> list[str]:
    """The paths that differ between a pull request's base and its merge commit."""

    # ``-z`` prints each name verbatim, NUL-terminated, instead of quoting non-ASCII names.
    try:
        result = subprocess.run(
            ["git", "diff", "--name-status", "--find-renames", "-z", base, head],
            cwd=cwd or ROOT,
            check=True,
            capture_output=True,
        )
    except (OSError, subprocess.CalledProcessError):
        return ["<history-unavailable>"]
    return _parse_changed_paths_z(result.stdout.decode("utf-8", errors="replace"))


def _parse_changed_paths_z(output: str) -> list[str]:
    """Parse ``git diff --name-status -z``, keeping both sides of a rename or copy.

    Names are returned exactly as git printed them. Any record that does not parse makes
    the whole answer ``<history-unavailable>``.
    """

    if output and not output.endswith("\0"):
        return ["<history-unavailable>"]
    tokens = output.split("\0")
    if tokens and tokens[-1] == "":
        tokens.pop()
    paths: list[str] = []
    index = 0
    while index < len(tokens):
        status = tokens[index]
        width = 2 if re.fullmatch(r"[RC](?:100|0?[0-9]{1,2})", status) else 1 if re.fullmatch(r"[ACDMTUXB]", status) else 0
        names = tokens[index + 1 : index + 1 + width]
        if width == 0 or len(names) != width or not all(names):
            return ["<history-unavailable>"]
        paths.extend(names)
        index += 1 + width
    return paths


def _is_recognised(path: str) -> bool:
    return any(
        predicate(path)
        for predicate in (
            _is_docs,
            _is_workflow_ci,
            _is_dependency_metadata,
            _is_security_publication,
            _is_manager,
            _is_title_manifest,
            _is_build_system,
            _is_native_runtime,
            _is_python_tool,
            # The Inno script and lock route the installer gate; unrecognised they
            # would force the full matrix the installer-inputs row skips.
            _is_installer,
        )
    )


def _parse_changed_paths(output: str) -> list[str]:
    """Parse ``git diff --name-status`` while retaining rename old/new paths."""

    paths: list[str] = []
    for line in output.splitlines():
        if not line.strip():
            continue
        fields = line.split("\t")
        status = fields[0]
        if re.fullmatch(r"[RC](?:100|0?[0-9]{1,2})", status):
            if len(fields) != 3 or not fields[1] or not fields[2]:
                return ["<history-unavailable>"]
            paths.extend((_normalise(fields[1]), _normalise(fields[2])))
        elif re.fullmatch(r"[ACDMTUXB]", status):
            if len(fields) != 2 or not fields[1]:
                return ["<history-unavailable>"]
            paths.append(_normalise(fields[1]))
        else:
            # Never salvage a path from an unknown or structurally malformed
            # record. One bad record makes the complete classification fail
            # closed to the full matrix.
            return ["<history-unavailable>"]
    return paths


#: Events that always run the complete matrix, whatever the changed paths. A manual
#: dispatch and the nightly schedule ask for the complete contract. A merge-queue group
#: is a candidate for ``main``, so every required check runs on the group commit.
FULL_MATRIX_EVENTS = frozenset({"workflow_dispatch", "merge_group", "schedule"})
# Events whose run on main may write the persisted Windows compiler cache (#735).
COMPILER_CACHE_WRITE_EVENTS = frozenset({"push", "schedule", "workflow_dispatch"})
#: Events that build a title with only the release ZIP's prerequisites (#3458): the nightly
#: schedule and a manual run. The route stages about 290 MB of pinned archives on a cache
#: miss and builds the player and a package, so it stays off pull requests, pushes and a
#: merge group's path to main.
RELEASE_PREREQS_EVENTS = frozenset({"schedule", "workflow_dispatch"})

#: Where the Linux jobs that read ``linux_runner`` run. The self-hosted pool (``nk-wsl``)
#: is a set of ephemeral, one-job runner containers on the maintainer's PC (docs/CI.md,
#: "Self-hosted Linux runners"). It takes only trusted runs: a push to ``main``, a merge
#: group, and the integration desk's batch pull requests. Every other run, a fork's above
#: all, stays on GitHub's hosted image, because a pull request's code would run on the
#: maintainer's machine. The runner refuses any other job itself as well (its job-started
#: hook), so this routing is not the only guard.
HOSTED_LINUX_RUNNER = "ubuntu-24.04"
HOSTED_LINUX_RUNNER_2604 = "ubuntu-26.04"
SELF_HOSTED_LINUX_RUNNER = ("self-hosted", "linux", "x64", "nk-wsl")
SELF_HOSTED_REPOSITORY = "Jstar269/nakagawa-recomp"


def same_repository(name: object, expected: str) -> bool:
    """Whether ``name`` is the repository ``expected``, ignoring letter case.

    GitHub treats owner and repository names as case-insensitive and reports the
    name in its current casing: after the repository was renamed to
    ``Jstar269/Nakagawa-Recomp``, ``GITHUB_REPOSITORY`` and the payloads' ``full_name``
    no longer matched the lower-case constant, so no run was trusted for the pool. Only
    the repository name is folded; refs, branch prefixes, logins and the fork flag are
    still compared exactly. Two different owners never compare equal. Both names must be
    ASCII: Unicode case folding would let a crafted name match (the long s in "Jſtar269",
    the Kelvin sign in "nakagawa"), and GitHub names are ASCII anyway.
    """

    return isinstance(name, str) and name.isascii() and expected.isascii() and name.lower() == expected.lower()


#: Head branches of this repository that may carry an outside contributor's commits: the
#: desk's ``carry/pr-<N>`` branches for locked fork pull requests, and ``desk/`` working
#: branches. Their runs stay on hosted runners even though they live in this repository.
SELF_HOSTED_UNTRUSTED_PREFIXES = ("carry/", "desk/")
#: The pool's supervisor refreshes NK_SELF_HOSTED_HEARTBEAT every two minutes while the
#: pool is healthy. An older heartbeat means the supervisor, the PC or the pool is gone,
#: and trusted runs go back to hosted runners instead of waiting for a runner that will
#: not come. A heartbeat from the future beyond clock skew is not trusted either. A run
#: attempt keeps the variables it was created with, so the age is counted at that moment
#: (``attempt_started``): counted at the classifier's own start, a healthy pool's heartbeat
#: would look as old as the attempt's wait for a runner.
SELF_HOSTED_HEARTBEAT_MAX_AGE = 600
SELF_HOSTED_HEARTBEAT_MAX_SKEW = 120


def trusted_for_self_hosted(
    event_name: str,
    event: Mapping[str, object],
    *,
    repository: str,
    ref: str,
) -> bool:
    """Whether this run may use the self-hosted pool: its code is already the maintainer's.

    True only for this repository's push to ``main``, its merge groups (built from
    pull requests a maintainer enqueued), and a pull request from a branch of this
    repository itself that the repository owner opened and whose event the owner sent,
    unless the branch is one that may carry an outside contributor's commits
    (``SELF_HOSTED_UNTRUSTED_PREFIXES``). Those branches are pushed only with the
    owner's credentials, and their code already runs on the owner's PC. A fork's pull
    request is never trusted, whatever its branch is called; nor is any other event.
    """

    if not same_repository(repository, SELF_HOSTED_REPOSITORY):
        return False
    if event_name == "push":
        return ref == "refs/heads/main"
    if event_name == "merge_group":
        return ref.startswith("refs/heads/gh-readonly-queue/main/")
    if event_name != "pull_request":
        return False
    pull_request = event.get("pull_request")
    if not isinstance(pull_request, dict):
        return False
    head = pull_request.get("head")
    base = pull_request.get("base")
    user = pull_request.get("user")
    if not isinstance(head, dict) or not isinstance(base, dict) or not isinstance(user, dict):
        return False
    head_repo = head.get("repo")
    base_repo = base.get("repo")
    if not isinstance(head_repo, dict) or not isinstance(base_repo, dict):
        return False
    head_ref = head.get("ref")
    sender = event.get("sender")
    owner = SELF_HOSTED_REPOSITORY.split("/", 1)[0]
    return (
        same_repository(head_repo.get("full_name"), repository)
        and same_repository(base_repo.get("full_name"), repository)
        and head_repo.get("fork") is False
        and isinstance(head_ref, str)
        and bool(head_ref)
        and not head_ref.startswith(SELF_HOSTED_UNTRUSTED_PREFIXES)
        and user.get("login") == owner
        and isinstance(sender, dict)
        and sender.get("login") == owner
    )


#: Values of ``NK_SELF_HOSTED_LINUX`` that open the pool. ``on`` takes every trusted run;
#: ``landing`` takes only the runs that land work (``landing_run``), so a small pool on a
#: busy PC is not swamped by every task branch's Draft CI; ``batch`` takes only the desk's
#: own landing runs (``batch_run``), so a Ready pull request's CI stays hosted too and the
#: pool is kept for the batches. Anything else is off.
SELF_HOSTED_SWITCH_ON = "on"
SELF_HOSTED_SWITCH_LANDING = "landing"
SELF_HOSTED_SWITCH_BATCH = "batch"
SELF_HOSTED_SWITCHES = (SELF_HOSTED_SWITCH_ON, SELF_HOSTED_SWITCH_LANDING, SELF_HOSTED_SWITCH_BATCH)
#: Head branches the landing desk opens for a batch of pull requests (``batch/desk-<UTC>``).
SELF_HOSTED_LANDING_PREFIXES = ("batch/",)


def self_hosted_switch(switch: str) -> str:
    """The pool's switch state: ``on``, ``landing``, ``batch``, or ``off`` for any other value."""

    value = switch.strip().lower()
    if value in SELF_HOSTED_SWITCHES:
        return value
    return "off"


def landing_run(event_name: str, event: Mapping[str, object], *, ref: str) -> bool:
    """Whether a run lands work: a push to ``main``, a merge group, a batch, or a Ready pull request.

    The desk lands only Ready pull requests, and a batch is the desk's own branch, so a
    Draft pull request's CI is not a landing run. This only narrows: callers check
    ``trusted_for_self_hosted`` first.
    """

    if event_name == "push":
        return ref == "refs/heads/main"
    if event_name == "merge_group":
        return ref.startswith("refs/heads/gh-readonly-queue/main/")
    if event_name != "pull_request":
        return False
    pull_request = event.get("pull_request")
    if not isinstance(pull_request, dict):
        return False
    head = pull_request.get("head")
    head_ref = head.get("ref") if isinstance(head, dict) else None
    if isinstance(head_ref, str) and head_ref.startswith(SELF_HOSTED_LANDING_PREFIXES):
        return True
    return pull_request.get("draft") is False


def batch_run(event_name: str, event: Mapping[str, object], *, ref: str) -> bool:
    """Whether a run is one of the desk's own landing runs: a push to ``main``, a merge group, or a batch.

    Unlike ``landing_run``, a Ready pull request from a task branch is not one: the desk
    tests it again inside its batch, so in ``batch`` mode its own CI stays hosted. This
    only narrows: callers check ``trusted_for_self_hosted`` first.
    """

    if event_name == "push":
        return ref == "refs/heads/main"
    if event_name == "merge_group":
        return ref.startswith("refs/heads/gh-readonly-queue/main/")
    if event_name != "pull_request":
        return False
    pull_request = event.get("pull_request")
    if not isinstance(pull_request, dict):
        return False
    head = pull_request.get("head")
    head_ref = head.get("ref") if isinstance(head, dict) else None
    return isinstance(head_ref, str) and head_ref.startswith(SELF_HOSTED_LANDING_PREFIXES)


def self_hosted_pool_available(switch: str, heartbeat: str, started: Callable[[], float | None]) -> bool:
    """Whether the pool's switch was open and its heartbeat fresh when this run attempt was created.

    ``started`` gives that moment, or None when it cannot be read, which is not available.
    It is called only when the switch and the heartbeat leave the answer to it.
    """

    if self_hosted_switch(switch) == "off":
        return False
    try:
        beat = int(heartbeat.strip())
    except ValueError:
        return False
    created = started()
    if created is None:
        return False
    age = created - beat
    return -SELF_HOSTED_HEARTBEAT_MAX_SKEW <= age <= SELF_HOSTED_HEARTBEAT_MAX_AGE


#: Trusted CodeQL's hosted image for the analyses (.github/workflows/codeql.yml).
HOSTED_CODEQL_RUNNER = "ubuntu-26.04"


def codeql_trusted_target(
    event_name: str,
    event: Mapping[str, object],
    *,
    repository: str,
    ref: str,
) -> bool:
    """Whether a Trusted CodeQL run analyses a target that is already trusted.

    Trusted CodeQL always runs the default branch's definition and reads the candidate tree
    as data (``build-mode: none``), so no pull request's code or workflow runs in it. It
    still takes the pool only for the targets CI would send there: a push to ``main``, and
    a "CodeQL wake" run (``workflow_run``) of a merge group of ``main`` or of a pull request
    from one of this repository's own branches pushed by the owner (not a branch in
    ``SELF_HOSTED_UNTRUSTED_PREFIXES``). Every other pull request's analysis stays hosted.
    """

    if not same_repository(repository, SELF_HOSTED_REPOSITORY):
        return False
    if event_name == "push":
        return ref == "refs/heads/main"
    if event_name != "workflow_run":
        return False
    run = event.get("workflow_run")
    if not isinstance(run, dict):
        return False
    head_repo = run.get("head_repository")
    actor = run.get("actor")
    head_branch = run.get("head_branch")
    if not isinstance(head_repo, dict) or not isinstance(head_branch, str):
        return False
    if not same_repository(head_repo.get("full_name"), repository):
        return False
    kind = run.get("event")
    if kind == "merge_group":
        return head_branch.startswith("gh-readonly-queue/main/")
    if kind == "pull_request":
        owner = SELF_HOSTED_REPOSITORY.split("/", 1)[0]
        return (
            bool(head_branch)
            and not head_branch.startswith(SELF_HOSTED_UNTRUSTED_PREFIXES)
            and isinstance(actor, dict)
            and actor.get("login") == owner
        )
    return False


class _RunnerPoolKwargs(TypedDict):
    repository: str
    ref: str
    switch: str
    heartbeat: str
    started: Callable[[], float | None]


def codeql_runner(
    event_name: str,
    event: Mapping[str, object],
    *,
    repository: str,
    ref: str,
    switch: str,
    heartbeat: str,
    started: Callable[[], float | None],
) -> str:
    """The ``runs-on`` value, as JSON, for Trusted CodeQL's analyses.

    ``landing`` and ``batch`` take the same targets here (``codeql_landing_target``): a
    wake payload does not say whether its pull request is Ready, so neither mode gives a
    task branch's analysis the pool.
    """

    if (
        codeql_trusted_target(event_name, event, repository=repository, ref=ref)
        and (self_hosted_switch(switch) == SELF_HOSTED_SWITCH_ON or codeql_landing_target(event_name, event, ref=ref))
        and self_hosted_pool_available(switch, heartbeat, started)
    ):
        return json.dumps(list(SELF_HOSTED_LINUX_RUNNER), separators=(",", ":"))
    return json.dumps(HOSTED_CODEQL_RUNNER)


def codeql_landing_target(event_name: str, event: Mapping[str, object], *, ref: str) -> bool:
    """Whether a CodeQL target lands work: a push to ``main``, or a wake of a merge group or batch.

    A "CodeQL wake" payload does not say whether its pull request is a Draft, so in
    ``landing`` and ``batch`` mode only the desk's batch branches and merge groups take the pool. This
    only narrows: callers check ``codeql_trusted_target`` first.
    """

    if event_name == "push":
        return ref == "refs/heads/main"
    run = event.get("workflow_run") if event_name == "workflow_run" else None
    if not isinstance(run, dict):
        return False
    head_branch = run.get("head_branch")
    if not isinstance(head_branch, str):
        return False
    if run.get("event") == "merge_group":
        return head_branch.startswith("gh-readonly-queue/main/")
    return run.get("event") == "pull_request" and head_branch.startswith(SELF_HOSTED_LANDING_PREFIXES)


def linux_runner(
    event_name: str,
    event: Mapping[str, object],
    *,
    repository: str,
    ref: str,
    switch: str,
    heartbeat: str,
    started: Callable[[], float | None],
    hosted: str = HOSTED_LINUX_RUNNER,
) -> str:
    """The ``runs-on`` value, as JSON, for the jobs that read a ``linux_runner*`` output.

    ``hosted`` is the job's own hosted image: ``linux_runner`` falls back to
    ``ubuntu-24.04``, ``linux_runner_2604`` to ``ubuntu-26.04``. The pool's image is
    Ubuntu 24.04 for both.
    """

    mode = self_hosted_switch(switch)
    if mode == SELF_HOSTED_SWITCH_ON:
        admitted = True
    elif mode == SELF_HOSTED_SWITCH_LANDING:
        admitted = landing_run(event_name, event, ref=ref)
    elif mode == SELF_HOSTED_SWITCH_BATCH:
        admitted = batch_run(event_name, event, ref=ref)
    else:
        admitted = False
    if (
        trusted_for_self_hosted(event_name, event, repository=repository, ref=ref)
        and admitted
        and self_hosted_pool_available(switch, heartbeat, started)
    ):
        return json.dumps(list(SELF_HOSTED_LINUX_RUNNER), separators=(",", ":"))
    return json.dumps(hosted)


def _pull_request_base(sha: str, head_sha: object) -> str | None:
    """The commit of the base branch that GitHub's merge commit ``sha`` was made on, or None.

    That is its first parent, once its second is the pull request's head. None for any other
    commit, or when the history cannot be read.
    """

    if not isinstance(head_sha, str) or not head_sha:
        return None
    try:
        result = subprocess.run(
            ["git", "rev-list", "--parents", "-n", "1", sha], cwd=ROOT, check=True, capture_output=True, text=True)
    except (OSError, subprocess.CalledProcessError):
        return None
    commits = result.stdout.split()
    return commits[1] if len(commits) == 3 and commits[2] == head_sha else None


def _diff_endpoints(event_name: str, event: Mapping[str, object]) -> tuple[str, str] | None:
    """Return the ``(left, right)`` revisions this event's change spans, or None.

    None means there is no left revision to diff against: a manual dispatch or
    scheduled run, or a push whose ``before`` is absent or all zeros (a new ref).
    A merge group names both ends of its range in the payload, so it never uses
    the push fallback.

    A pull request is what its merge commit adds to the base it was made on, which can be
    newer than the event's base: diffed against the older one, the merge commit also shows
    what ``main`` changed since (#4888). The event's base is the fallback, and only widens.
    """

    if event_name in {"workflow_dispatch", "schedule"}:
        return None
    sha = os.environ.get("GITHUB_SHA", "HEAD")
    if event_name == "pull_request":
        pull_request = event.get("pull_request")
        base_sha = pull_request.get("base", {}).get("sha") if isinstance(pull_request, dict) else None
        head = pull_request.get("head") if isinstance(pull_request, dict) else None
        merged_onto = _pull_request_base(sha, head.get("sha") if isinstance(head, dict) else None)
        return str(merged_onto or base_sha or "HEAD^"), sha
    if event_name == "merge_group":
        group = event.get("merge_group")
        if not isinstance(group, dict):
            return None
        base_sha = group.get("base_sha")
        head_sha = group.get("head_sha")
        if not isinstance(base_sha, str) or not isinstance(head_sha, str) or not base_sha or not head_sha:
            return None
        return base_sha, head_sha
    left = os.environ.get("GITHUB_EVENT_BEFORE", "") or str(event.get("before") or "")
    if not left or set(left) == {"0"}:
        return None
    return left, sha


def _changed_files_from_git(event_name: str, event: Mapping[str, object]) -> list[str]:
    if event_name in {"workflow_dispatch", "schedule"}:
        return []

    endpoints = _diff_endpoints(event_name, event)
    if endpoints is None:
        if event_name == "merge_group":
            # A merge group always names its range. Without it the change set is
            # unknowable, so fail closed rather than diff one commit as if it were it.
            return ["<history-unavailable>"]
        sha = os.environ.get("GITHUB_SHA", "HEAD")
        result = subprocess.run(
            ["git", "diff-tree", "--root", "--no-commit-id", "--name-status", "-r", sha],
            cwd=ROOT,
            check=True,
            capture_output=True,
            text=True,
        )
        return _parse_changed_paths(result.stdout)
    left, sha = endpoints

    try:
        result = subprocess.run(
            # Name-status keeps deletions and type changes, while retaining
            # both sides of a rename lets a native source renamed into a
            # documentation tree remain native-relevant.
            ["git", "diff", "--name-status", "--find-renames", left, sha],
            cwd=ROOT,
            check=True,
            capture_output=True,
            text=True,
        )
    except (OSError, subprocess.CalledProcessError):
        # A shallow or unusual event checkout should fail closed.  The workflow
        # uses fetch-depth: 0, but treating the current tree as fully relevant is
        # safer than silently skipping a gate when history is unavailable.
        return ["<history-unavailable>"]
    return _parse_changed_paths(result.stdout)


#: The two CI tiers (docs/CI.md, "Quick and full checks"). ``light`` is what the
#: documentation calls the quick checks: classification, hygiene, the export audit and the
#: quick-check job. ``full`` adds every substantive gate the changed paths route. That
#: section gives the measured runner-minutes of each tier.
TIER_LIGHT = "light"
TIER_FULL = "full"
#: ``NK_CI_TIERS``, a repository variable: only this value lets a pull request that is not
#: a Draft run light. Unset, or anything else, every such pull request runs the full
#: checks, as before the tiers existed. Deleting the variable turns the tiers off.
CI_TIERS_ON = "on"
#: A maintainer adds this label to ask for the full checks on one pull request. It decides
#: cost only: tools/ci_trust_verdict.py never reads it, and judges whether ``CI required``
#: succeeded, not why the full checks ran.
FULL_TIER_LABEL = "ci-full-matrix"
#: The variable that carries the job token for the label read below. The workflow sets it
#: on the classify step alone and nothing else reads it, so a test or a local run never
#: calls GitHub by accident.
LABEL_TOKEN_VARIABLE = "NK_CI_LABEL_TOKEN"
#: The same token for the read of the run attempt's creation time (``attempt_started``), under
#: its own name because Trusted CodeQL's runner step makes that read and no label read.
RUN_TOKEN_VARIABLE = "NK_CI_RUN_TOKEN"
GITHUB_READ_TIMEOUT = 15
_REPOSITORY_NAME = re.compile(r"[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+")


def ci_tiers_on(switch: str) -> bool:
    """Whether ``NK_CI_TIERS`` turns the light tier on: exactly ``on``, ignoring case and spaces."""

    return switch.strip().lower() == CI_TIERS_ON


def carries_outside_code(pull_request: Mapping[str, object]) -> bool:
    """Whether a pull request's head can hold commits someone outside the project wrote.

    True for a fork's pull request, and for this repository's ``carry/`` and ``desk/``
    branches (``SELF_HOSTED_UNTRUSTED_PREFIXES``), where the landing desk copies a fork's
    commits. Such a head lands alone on its own commit, never inside a batch branch (which
    the self-hosted pool trusts), so its own run must be the full one. A head whose
    repository or branch cannot be read counts as outside code.
    """

    head = pull_request.get("head")
    base = pull_request.get("base")
    head_repo = head.get("repo") if isinstance(head, dict) else None
    base_repo = base.get("repo") if isinstance(base, dict) else None
    if not isinstance(head, dict) or not isinstance(head_repo, dict) or not isinstance(base_repo, dict):
        return True
    base_name = base_repo.get("full_name")
    if not isinstance(base_name, str) or not same_repository(head_repo.get("full_name"), base_name):
        return True
    if head_repo.get("fork") is not False:
        return True
    head_ref = head.get("ref")
    return not isinstance(head_ref, str) or not head_ref or head_ref.startswith(SELF_HOSTED_UNTRUSTED_PREFIXES)


def pull_request_tier(event: Mapping[str, object], *, switch: str, labels: Iterable[str]) -> str:
    """The tier of a ``pull_request`` run (docs/CI.md, "Quick and full checks").

    ``light`` for a Draft, always: a Draft holds no substantive runner. Otherwise ``full``
    unless the tiers are on (``ci_tiers_on``), and then ``full`` only for a head that lands
    on its own run: a pull request carrying ``FULL_TIER_LABEL``, outside code
    (``carries_outside_code``), and the landing desk's batch branches. Every other head is
    ``light``: its full checks run on the batch that lands it. A payload without a readable
    pull request is ``full``, the tier that cannot understate what a run must cover.

    Nothing here is a trust decision. A light run cannot turn ``CI required`` green
    (tools/ci_required.py), so a wrong answer costs runner time or a wait, never a merge.
    """

    pull_request = event.get("pull_request")
    if not isinstance(pull_request, dict):
        return TIER_FULL
    if pull_request.get("draft"):
        return TIER_LIGHT
    if not ci_tiers_on(switch):
        return TIER_FULL
    if FULL_TIER_LABEL in set(labels):
        return TIER_FULL
    if carries_outside_code(pull_request):
        return TIER_FULL
    head = pull_request.get("head")
    head_ref = head.get("ref") if isinstance(head, dict) else None
    if isinstance(head_ref, str) and head_ref.startswith(SELF_HOSTED_LANDING_PREFIXES):
        return TIER_FULL
    return TIER_LIGHT


def _label_names(labels: object) -> list[str] | None:
    """The names in a GitHub label list, or None when it is not one."""

    if not isinstance(labels, list):
        return None
    names = []
    for label in labels:
        name = label.get("name") if isinstance(label, dict) else None
        if not isinstance(name, str):
            return None
        names.append(name)
    return names


def live_labels(event: Mapping[str, object], *, repository: str, token: str, api_root: str) -> list[str] | None:
    """The pull request's labels as GitHub has them now, or None when they cannot be read.

    A re-run reuses the first attempt's event, so the payload still has the labels of that
    attempt. Reading them when the run starts is what makes "add the label, then re-run
    all jobs" start the full checks. GitHub's answer is not candidate data: no file, title,
    body or branch name of the pull request is consulted.
    """

    pull_request = event.get("pull_request")
    number = pull_request.get("number") if isinstance(pull_request, dict) else None
    if not isinstance(number, int) or isinstance(number, bool) or number <= 0:
        return None
    return _label_names(_github_read(
        f"issues/{number}/labels?per_page=100", repository=repository, token=token, api_root=api_root))


def _github_read(path: str, *, repository: str, token: str, api_root: str) -> object:
    """One GET below ``/repos/<repository>/`` with the job's token, decoded, or None when it fails."""

    root = api_root.rstrip("/")
    if not token or not root.startswith("https://") or not _REPOSITORY_NAME.fullmatch(repository):
        return None
    request = urllib.request.Request(
        f"{root}/repos/{repository}/{path}",
        headers={
            "Accept": "application/vnd.github+json",
            "Authorization": f"Bearer {token}",
            "X-GitHub-Api-Version": "2022-11-28",
            "User-Agent": "nakagawa-recomp-ci-paths",
        },
    )
    try:
        with urllib.request.urlopen(request, timeout=GITHUB_READ_TIMEOUT) as response:
            answer: object = json.loads(response.read().decode("utf-8"))
    except (OSError, ValueError):
        return None
    return answer


def attempt_started(run_id: str, attempt: str, *, repository: str, token: str, api_root: str) -> float | None:
    """When GitHub created this run attempt, as a Unix time, or None when it cannot be read.

    ``run_started_at`` of the attempt: a first attempt's is the run's creation, a re-run's its
    own, and no wait for a runner moves it. No context or default variable holds it. The run
    and attempt numbers are the runner's own variables and the answer is GitHub's, so a pull
    request's files can no more change it than they can the switch or the heartbeat.
    """

    if not all(re.fullmatch(r"[1-9][0-9]*", number, re.ASCII) for number in (run_id, attempt)):
        return None
    answer = _github_read(f"actions/runs/{run_id}/attempts/{attempt}", repository=repository, token=token,
                          api_root=api_root)
    started = answer.get("run_started_at") if isinstance(answer, dict) else None
    if not isinstance(started, str) or not started.endswith("Z"):
        return None
    try:
        return datetime.fromisoformat(started).timestamp()
    except ValueError:
        return None


def _this_attempt_started() -> float | None:
    """``attempt_started`` for the run this process belongs to."""

    return attempt_started(
        os.environ.get("GITHUB_RUN_ID", ""),
        os.environ.get("GITHUB_RUN_ATTEMPT", ""),
        repository=os.environ.get("GITHUB_REPOSITORY", ""),
        token=os.environ.get(RUN_TOKEN_VARIABLE, ""),
        api_root=os.environ.get("GITHUB_API_URL", "https://api.github.com"),
    )


def pull_request_labels(event: Mapping[str, object]) -> tuple[list[str], str]:
    """The labels that decide the tier, and where they were read: GitHub now, else the event payload."""

    pull_request = event.get("pull_request")
    payload = _label_names(pull_request.get("labels") if isinstance(pull_request, dict) else None) or []
    token = os.environ.get(LABEL_TOKEN_VARIABLE, "")
    if not token:
        return payload, "event payload"
    live = live_labels(
        event,
        repository=os.environ.get("GITHUB_REPOSITORY", ""),
        token=token,
        api_root=os.environ.get("GITHUB_API_URL", "https://api.github.com"),
    )
    if live is None:
        return payload, "event payload; the read from GitHub failed"
    return live, "read from GitHub"


def run_tier(event_name: str, event: Mapping[str, object]) -> tuple[str, str]:
    """This run's tier, and a log line naming the labels read for it (empty when none were).

    Only a ``pull_request`` run can be light. The labels are read only for a head that would
    otherwise run light and is not a Draft, the one case where they can change the answer.
    """

    if event_name != "pull_request":
        return TIER_FULL, ""
    switch = os.environ.get("NK_CI_TIERS", "")
    tier = pull_request_tier(event, switch=switch, labels=())
    if tier != TIER_LIGHT or _event_draft(event_name, event):
        return tier, ""
    labels, source = pull_request_labels(event)
    return pull_request_tier(event, switch=switch, labels=labels), f"labels={','.join(sorted(labels))} ({source})"


#: Python shards for the full suite and for a change whose only build-system edit is a
#: recipe-only Makefile edit. By the weights in tools/ci_test_weights.json the full suite's
#: six shards plan to about 622 s each. The Makefile-coupled subset
#: (tools/ci_test_shards.py --select makefile) is nearly the whole suite by measured weight,
#: because most heavy modules run make, and its five plan to about 741 s each.
#: tools/test_ci_test_shards.py holds both plans to an even spread and a longest shard of
#: 15 minutes. The full suite's six add two jobs to a whole CI run (docs/CI.md, "Jobs per run").
PYTHON_SHARDS_FULL = 6
PYTHON_SHARDS_MAKEFILE = 5


_MAKEFILE_INCLUDE_RE = re.compile(r"^[ \t]*include[ \t]+(mk/[A-Za-z0-9_./-]+\.mk)[ \t]*$")


def _is_makefile_source(path: str) -> bool:
    """The root Makefile or one of the ``mk/*.mk`` fragments it includes."""

    return path == "Makefile" or (path.startswith("mk/") and path.endswith(".mk"))


def _makefile_text_at(
    revision: str, path: str = "Makefile", seen: tuple[str, ...] = (), inlined: set[str] | None = None,
) -> str:
    """The Makefile at ``revision`` with each literal ``include mk/<name>.mk`` inlined.

    The root Makefile includes its fragments where their text used to be, so the
    inlined text is the single text GNU Make evaluates.  A fragment that is missing
    at the revision raises, and the caller keeps the full routing.  ``inlined``, when
    given, collects every file whose text was read, the root Makefile included.
    """

    if path in seen:
        raise ValueError(f"include cycle through {path}")
    if inlined is not None:
        inlined.add(path)
    result = subprocess.run(
        ["git", "show", f"{revision}:{path}"],
        cwd=ROOT,
        check=True,
        capture_output=True,
    )
    lines: list[str] = []
    for line in result.stdout.decode("utf-8").split("\n"):
        match = _MAKEFILE_INCLUDE_RE.match(line)
        if match is not None:
            lines.append(_makefile_text_at(revision, match.group(1), seen + (path,), inlined).rstrip("\n"))
        else:
            lines.append(line)
    return "\n".join(lines)


def _makefile_revisions(left: str, right: str, changed: Iterable[str] = ()) -> tuple[str, str] | None:
    texts: list[str] = []
    fragments = {path for path in (_normalise(item) for item in changed)
                 if _is_makefile_source(path) and path != "Makefile"}
    for revision in (left, right):
        inlined: set[str] = set()
        try:
            texts.append(_makefile_text_at(revision, inlined=inlined))
        except (OSError, ValueError, subprocess.CalledProcessError, UnicodeDecodeError):
            return None
        # A changed fragment the Makefile does not inline at this revision (pulled in by
        # ``-include``, by an include with a comment or a variable, or by nothing) is
        # invisible in the inlined text, so equal texts would prove nothing about it.
        if not fragments <= inlined:
            return None
    return texts[0], texts[1]


def makefile_change_from_git(left: str, right: str, changed: Iterable[str] = ()) -> tuple[str, ...] | None:
    """Return ``makefile_recipe_only_targets`` for the Makefile between two revisions.

    None when either revision lacks a readable Makefile, so an added, deleted or
    unreadable Makefile keeps the full build-system routing. ``changed`` is the
    change's paths: a changed ``mk/*.mk`` fragment that is not inlined into the
    Makefile at both revisions makes it None too.
    """

    revisions = _makefile_revisions(left, right, changed)
    if revisions is None:
        return None
    return makefile_recipe_only_targets(*revisions)


def classify(
    paths: Iterable[str],
    *,
    event_name: str = "pull_request",
    draft: bool = False,
    makefile_change: tuple[str, ...] | None = None,
    tier: str = TIER_FULL,
) -> dict[str, str]:
    """Classify ``paths`` into gate decisions.

    ``makefile_change`` is the result of ``makefile_recipe_only_targets`` for this
    change's Makefile edit, or None when there is none or it is not provably
    recipe-only.  Only a non-None value narrows anything, so a caller that cannot
    compute it keeps the full ``build_system`` routing.

    ``tier`` is ``pull_request_tier``'s answer for a pull request. Anything but ``full``
    there, or a Draft, makes the run light: ``allow_substantive`` is false and the
    exported ``tier`` is ``light``, always together. No other event is ever light.
    """

    files = sorted({_normalise(path) for path in paths if path.strip()})
    unknown_paths = any(not _is_recognised(path) for path in files)
    force_full = event_name in FULL_MATRIX_EVENTS or not files or "<history-unavailable>" in files or unknown_paths
    # A full-matrix run is never documentation-only, whatever its paths say.
    docs_only = not force_full and bool(files) and all(
        _is_docs(path) or _is_generated_public_metadata(path) for path in files
    )
    workflow_ci = force_full or any(_is_workflow_ci(path) for path in files)
    dependency_metadata = force_full or any(_is_dependency_metadata(path) for path in files)
    security_publication = force_full or any(_is_security_publication(path) for path in files)
    public_surface = force_full or any(_is_public_surface(path) for path in files)
    manager_powershell = force_full or any(_is_manager(path) for path in files)
    title_manifest = force_full or any(_is_title_manifest(path) for path in files)
    makefile_recipe_only = (
        not force_full and makefile_change is not None and any(_is_makefile_source(path) for path in files)
    )
    build_system = force_full or any(
        _is_build_system(path) and not (makefile_recipe_only and _is_makefile_source(path)) for path in files
    )
    native_runtime = force_full or any(_is_native_runtime(path) for path in files)
    python_tools = force_full or any(_is_python_tool(path) for path in files)
    markdown = force_full or any(_is_markdown(path) for path in files)

    # A tools/test_*.py module no native or Windows gate runs is checked by the Python
    # shards alone, so it does not route the native and Windows jobs even when its subject
    # is a native tool. The exported flags above keep describing the path's subject.
    gated = [path for path in files if not _is_unexecuted_test(path)]
    native_without_recipe = force_full or any(
        _is_native_runtime(path)
        or (_is_build_system(path) and not (makefile_recipe_only and _is_makefile_source(path)))
        or _is_manager(path)
        or _is_title_manifest(path)
        or _is_native_tool(path)
        or _is_workflow_ci(path)
        for path in gated
    )
    # A document a non-tools Python test module names (such as docs/PLAYER_UI_DESIGN.md,
    # asserted by tests/native/test_player_ui.py) is exercised by native_tools and
    # windows_runtime rather than the Python shards, so it routes the native and Windows jobs.
    native_test_read_docs = not force_full and any(
        _is_docs(path) and _is_native_test_read_doc(path) for path in files
    )
    # A recipe-only Makefile edit still runs every native and Windows gate: those are
    # the jobs that execute recipes, and the edited target may be one of them.
    # No other job of a landing batch runs the Android job's own tests, so a change to one of
    # them starts that job, whose condition is this flag.
    run_native = (
        native_without_recipe
        or makefile_recipe_only
        or native_test_read_docs
        or any(_is_android_job_test(path) for path in files)
    )
    # ``security_publication`` was computed and exported but fed no decision at
    # all, so a change to the publication contract itself -- docs/PUBLICATION*,
    # tools/publish_audit.py, the notice audit -- routed no Python gate.  It now
    # routes one.
    #
    # ``public_surface`` deliberately does NOT widen this.  Every tracked file in
    # this repository is published, so routing on it would make ``run_python``
    # unconditional and buy nothing: the publication audit that protects the
    # generated ledger and export runs in the ungated hygiene jobs on every
    # event (see ``PublicationCoverageInvariantTests``).  The output is exported
    # so a local readiness check can route the same decision, where no ungated
    # equivalent runs.
    #
    # A document a tools module names can be the subject of a Python test, so it routes
    # the whole suite too (``_is_test_read_doc``); ``docs_only`` keeps saying what the
    # paths are, as it does for tools/README.md.
    test_read_docs = not force_full and any(
        _is_docs(path) and _is_test_read_doc(path) for path in files
    )
    # A generator's output (docs/HLE_COVERAGE.md, for one) is checked for freshness only by
    # the quick checks of a light run and by the Python tooling job of a full one, so a
    # change to one routes that job even when every path is documentation.
    regenerated_output = any(_is_regenerated_output(path) for path in files)
    python_full = (
        python_tools
        or native_without_recipe
        or workflow_ci
        or security_publication
        or test_read_docs
        or regenerated_output
    )
    run_python = python_full or makefile_recipe_only
    # #702: when the recipe-only Makefile edit is the only reason to run Python, run
    # just the modules that can observe it, on five shards
    # (``PYTHON_SHARDS_MAKEFILE``). Anything else that routes Python restores the
    # complete suite.
    python_scope = "all" if python_full or not makefile_recipe_only else "makefile"
    python_num_shards = PYTHON_SHARDS_FULL if python_scope == "all" else PYTHON_SHARDS_MAKEFILE
    # A test module that holds a Windows-only test also routes the Windows job, whose
    # selftests group runs those tests ("Run the Windows-only Python tests"); it alone
    # routes neither the native job nor the installer.
    run_windows = run_native or any(_is_windows_only_test(path) for path in files)
    # The installer consumes a Windows player package. Every existing Windows
    # runtime input therefore routes it too; installer-only changes also run the
    # Windows runtime build so that job can publish the package artifact.
    run_installer = run_native or any(_is_installer(path) for path in files)
    # A normal main push is already covered by its PR. Workflow changes are
    # exceptional: validate the new workflow itself on the default branch too.
    # A light pull-request run (a Draft, or any head ``pull_request_tier`` calls
    # light) runs only the quick jobs: classification, hygiene and security, the
    # public export audit, the quick-check job and their aggregate, whatever its
    # paths (docs/CI.md, "Quick and full checks"). The run flags above still describe
    # what the paths would route, and tools/ci_required.py never reports a light
    # run green. ``light`` is the one value both ``allow_substantive`` and ``tier``
    # are made from, so the two cannot disagree on a pull request.
    # Only a pull_request event can be light, so no other event is narrowed.
    #
    # On a main push only a changed CI definition, or a change set that cannot be
    # read (no paths, or history unavailable), re-runs the substantive matrix. An
    # unrecognised path does not: it already forced the full matrix on the pull
    # request or batch that carried it, whose tree the push lands, and it made 32 of
    # 79 main pushes repeat that matrix (2026-11-02 to 2026-11-07, docs/CI.md,
    # "Workflow topology"). ``workflow_ci`` itself still includes ``force_full``.
    draft_pull_request = event_name == "pull_request" and draft
    light = event_name == "pull_request" and (draft or tier != TIER_FULL)
    is_main_push = event_name == "push" and os.environ.get("GITHUB_REF") == "refs/heads/main"
    changed_ci_definition = any(_is_workflow_ci(path) for path in files)
    undeterminable_change = not files or "<history-unavailable>" in files
    main_push_full = changed_ci_definition or undeterminable_change
    allow_substantive = not light and (
        event_name in FULL_MATRIX_EVENTS or not is_main_push or main_push_full
    )
    run_main_smoke = is_main_push or event_name in FULL_MATRIX_EVENTS
    # #735: only a run of main's own code on main -- a push, the nightly schedule or
    # a manual dispatch of main -- may save the persisted Windows compiler cache.
    # Pull requests and merge groups only read it.
    save_compiler_cache = (
        event_name in COMPILER_CACHE_WRITE_EVENTS and os.environ.get("GITHUB_REF") == "refs/heads/main"
    )
    # The routed jobs of the quick tier (docs/CI.md, "Quick and full checks"): on a light run each
    # runs the cheap part of a full-tier gate for the files it checks, so a pull request learns of a
    # break before a landing batch does. The selected Python tests follow ``run_python``. Like the
    # other flags these describe the paths on every event; only a light run starts the jobs, and a
    # change the classifier cannot read (``force_full``) routes them all.
    quick_c = force_full or any(_is_quick_c(path) for path in files)
    quick_player_ui = force_full or any(_is_quick_player_ui(path) for path in files)

    return {
        "docs_only": str(docs_only).lower(),
        "python_tools": str(python_tools).lower(),
        "native_runtime": str(native_runtime).lower(),
        "build_system": str(build_system).lower(),
        "manager_powershell": str(manager_powershell).lower(),
        "title_manifest": str(title_manifest).lower(),
        "workflow_ci": str(workflow_ci).lower(),
        "dependency_metadata": str(dependency_metadata).lower(),
        "security_publication": str(security_publication).lower(),
        "public_surface": str(public_surface).lower(),
        "markdown": str(markdown).lower(),
        "makefile_recipe_only": str(makefile_recipe_only).lower(),
        "run_python": str(run_python).lower(),
        "python_scope": python_scope,
        "python_num_shards": str(python_num_shards),
        "python_shards": json.dumps(list(range(python_num_shards)), separators=(",", ":")),
        "run_native": str(run_native).lower(),
        "run_windows": str(run_windows).lower(),
        "run_installer": str(run_installer).lower(),
        "run_release_prereqs": str(event_name in RELEASE_PREREQS_EVENTS).lower(),
        "run_markdown": str(markdown).lower(),
        "run_quick_c": str(quick_c).lower(),
        "run_quick_player_ui": str(quick_player_ui).lower(),
        "run_main_smoke": str(run_main_smoke).lower(),
        "save_compiler_cache": str(save_compiler_cache).lower(),
        "allow_substantive": str(allow_substantive).lower(),
        "draft": str(draft_pull_request).lower(),
        "tier": TIER_LIGHT if light else TIER_FULL,
    }


def _read_event(path: str | None) -> dict[str, object]:
    if not path:
        return {}
    try:
        returned: dict[str, object] = json.loads(Path(path).read_text(encoding="utf-8"))
        return returned
    except (OSError, json.JSONDecodeError):
        return {}


def _event_draft(event_name: str, event: Mapping[str, object]) -> bool:
    if event_name != "pull_request":
        return False
    pull_request = event.get("pull_request")
    return bool(pull_request.get("draft")) if isinstance(pull_request, dict) else False


def _write_outputs(outputs: Mapping[str, str], output_path: str | None) -> None:
    if not output_path:
        return
    with Path(output_path).open("a", encoding="utf-8", newline="\n") as handle:
        for key, value in outputs.items():
            handle.write(f"{key}={value}\n")


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--files", nargs="*", help="changed paths (for local tests)")
    parser.add_argument("--event-name", default=os.environ.get("GITHUB_EVENT_NAME", "pull_request"))
    parser.add_argument("--event-path", default=os.environ.get("GITHUB_EVENT_PATH"))
    parser.add_argument("--github-output", default=os.environ.get("GITHUB_OUTPUT"))
    parser.add_argument(
        "--codeql-runner",
        action="store_true",
        help="write only Trusted CodeQL's analysis runner (runner=...) and classify nothing",
    )
    parser.add_argument(
        "--codeql-scope",
        nargs=2,
        metavar=("BASE", "HEAD"),
        help="write only whether Trusted CodeQL must analyse a pull request (scan=...) and classify nothing",
    )
    args = parser.parse_args(argv)

    if args.codeql_scope:
        changed = codeql_scope_from_git(*args.codeql_scope)
        scan = codeql_scan_needed(changed)
        _write_outputs({"scan": str(scan).lower()}, args.github_output)
        print(f"changed_files={len(changed)}")
        print("changed_paths=" + _printable_paths(changed))
        print(f"scan={str(scan).lower()}")
        return 0

    event = _read_event(args.event_path)
    pool: _RunnerPoolKwargs = {
        "repository": os.environ.get("GITHUB_REPOSITORY", ""),
        "ref": os.environ.get("GITHUB_REF", ""),
        "switch": os.environ.get("NK_SELF_HOSTED_LINUX", ""),
        "heartbeat": os.environ.get("NK_SELF_HOSTED_HEARTBEAT", ""),
        "started": lru_cache(maxsize=None)(_this_attempt_started),
    }
    if args.codeql_runner:
        runner = codeql_runner(args.event_name, event, **pool)
        _write_outputs({"runner": runner}, args.github_output)
        print(f"event={args.event_name}")
        print(f"runner={runner}")
        return 0
    if args.files is not None:
        paths = args.files
    else:
        paths = _changed_files_from_git(args.event_name, event)
    makefile_change: tuple[str, ...] | None = None
    if args.files is None and any(_is_makefile_source(_normalise(path)) for path in paths):
        endpoints = _diff_endpoints(args.event_name, event)
        if endpoints is not None:
            makefile_change = makefile_change_from_git(*endpoints, paths)
    tier, label_note = run_tier(args.event_name, event)
    outputs = classify(
        paths,
        event_name=args.event_name,
        draft=_event_draft(args.event_name, event),
        makefile_change=makefile_change,
        tier=tier,
    )
    outputs["linux_runner"] = linux_runner(args.event_name, event, **pool)
    outputs["linux_runner_2604"] = linux_runner(args.event_name, event, **pool, hosted=HOSTED_LINUX_RUNNER_2604)
    _write_outputs(outputs, args.github_output)
    print(f"event={args.event_name}")
    print(f"changed_files={len(paths)}")
    if paths:
        print("changed_paths=" + _printable_paths(paths))
    if makefile_change is not None:
        print("makefile_recipe_targets=" + ",".join(makefile_change))
    if label_note:
        print(label_note)
    for key, value in outputs.items():
        print(f"{key}={value}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
