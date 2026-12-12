#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""The root Makefile as one text, with its ``mk/*.mk`` fragments inlined.

The root ``Makefile`` includes its fragments with a literal ``include mk/<name>.mk`` line at the point where the
text used to be, so GNU Make evaluates the files in the same order as before the split (#1531). Tests and tools
that read the build text for a variable, a target or a recipe line read it through :func:`read_makefile` and see
the same single text, in the same order, wherever the line lives now.
"""

from __future__ import annotations

import re
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

_INCLUDE_RE = re.compile(r"^(?P<indent>[ \t]*)-?include[ \t]+(?P<path>mk/[A-Za-z0-9_./-]+\.mk)[ \t]*$")


def _inline(root: Path, path: Path, seen: tuple[Path, ...], encoding: str, errors: str) -> str:
    if path in seen:
        raise ValueError(f"include cycle through {path}")
    text = path.read_text(encoding=encoding, errors=errors)
    out: list[str] = []
    for line in text.split("\n"):
        match = _INCLUDE_RE.match(line)
        if match is not None and (root / match.group("path")).is_file():
            out.append(_inline(root, root / match.group("path"), seen + (path,), encoding, errors).rstrip("\n"))
        else:
            out.append(line)
    return "\n".join(out)


def read_makefile(root: Path | None = None, encoding: str = "utf-8", errors: str = "strict") -> str:
    """The root ``Makefile`` of ``root`` (the repository by default) with every ``include mk/*.mk`` inlined."""
    base = ROOT if root is None else Path(root)
    return _inline(base, base / "Makefile", (), encoding, errors)


def makefile_paths(root: Path | None = None) -> list[Path]:
    """The root ``Makefile`` and every ``mk/*.mk`` fragment, in a stable order."""
    base = ROOT if root is None else Path(root)
    return [base / "Makefile", *sorted((base / "mk").glob("*.mk"))]


@dataclass(frozen=True)
class SelftestObjectRules:
    """One ``$(eval $(call nk_selftest_rules,...))`` rule set of ``mk/selftests.mk`` (#4169).

    The set compiles each ``.c`` word of ``inputs`` to an object of its own beneath ``folder``
    with the flags variable ``flags``, and its compile record writes ``<folder>/link.rsp``: the
    objects of every input, in input order, with each non-``.c`` input (an object another rule
    builds) as it is. A link that names :attr:`response_file` links exactly those inputs. Each
    field is the Makefile text of that argument, unexpanded (``$(HLE_THREAD_SELFTEST_OBJ_DIR)``).
    """

    folder: str
    flags: str
    inputs: str

    @property
    def response_file(self) -> str:
        """The operand a link names to read the objects: ``@<folder>/link.rsp``."""
        return f"@{self.folder}/link.rsp"


_SELFTEST_RULES_CALL = "$(call nk_selftest_rules,"
#: The texts that make a link of ``@<folder>/link.rsp`` link the objects of the set's inputs, compiled with its
#: flags variable. A rule set whose define has lost one of them no longer means what
#: :func:`selftest_object_rules` reports, so the reader stops instead of guessing.
_SELFTEST_RULES_SHAPE = (
    "nk_selftest_objs = $(foreach input,$(2),$(if $(filter %.c,$(input)),$(call nk_selftest_obj,$(1),$(input)),$(input)))",
    "$(1)/compile.cmd: export NK_SELFTEST_OBJS = $(call nk_selftest_objs,$(1),$(3))",
    "(record.parent / 'link.rsp').write_text(os.environ['NK_SELFTEST_OBJS']",
    "$(foreach source,$(filter %.c,$(3)),",
    "$$(CC) $$($(2)) $$(DEPFLAGS) -c $(source) -o $$@",
)


def _call_arguments(text: str, start: int) -> list[str]:
    """The comma-separated arguments of the ``$(call ...`` that opens at ``start``, nesting respected."""
    depth = 0
    arguments: list[str] = []
    current: list[str] = []
    index = start + len("$(call ")
    while index < len(text):
        char = text[index]
        if char in "({":
            depth += 1
        elif char in ")}":
            if depth == 0:
                arguments.append("".join(current).strip())
                return arguments
            depth -= 1
        elif char == "," and depth == 0:
            arguments.append("".join(current).strip())
            current = []
            index += 1
            continue
        current.append(char)
        index += 1
    raise ValueError(f"unterminated $(call nk_selftest_rules,...) at offset {start}")


def selftest_object_rules(makefile: str) -> list[SelftestObjectRules]:
    """Every per-object selftest rule set in ``makefile`` (the text :func:`read_makefile` returns).

    A selftest link that reads ``@<folder>/link.rsp`` names no source on its own line; this is
    how a reader of the build text finds what it links (:func:`with_selftest_link_inputs`).
    Raises ``ValueError`` when the text calls ``nk_selftest_rules`` but its define no longer
    writes the response file from the inputs' objects or compiles them with the named flags.
    """
    text = makefile.replace("\\\n", " ")
    found: list[SelftestObjectRules] = []
    start = text.find(_SELFTEST_RULES_CALL)
    while start != -1:
        arguments = _call_arguments(text, start)
        if len(arguments) < 4:
            raise ValueError(f"nk_selftest_rules needs a folder, a flags variable and inputs: {arguments!r}")
        found.append(SelftestObjectRules(folder=arguments[1], flags=arguments[2], inputs=arguments[3]))
        start = text.find(_SELFTEST_RULES_CALL, start + 1)
    if found:
        missing = [shape for shape in _SELFTEST_RULES_SHAPE if shape not in text]
        if missing:
            raise ValueError("nk_selftest_rules changed shape; teach tools/makefile_text.py the new one: "
                             + "; ".join(missing))
    return found


def with_selftest_link_inputs(command: str, rules: list[SelftestObjectRules]) -> str:
    """``command`` with the inputs of each selftest rule set whose response file it names appended.

    The appended text is the set's inputs argument, unexpanded, so a reader resolves it through
    the Makefile's variables as it does any other word of the command.
    """
    operands = command.split()
    words = [rule.inputs for rule in rules if rule.response_file in operands]
    return " ".join([command, *words]) if words else command
