# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors
"""The numbers the player's screens and its UI test script give out: each belongs to one name.

Two branches that take the same free number merge without a conflict. This reads the sources, so
it needs no build and answers in under a second."""

from __future__ import annotations

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class PlayerUiIdSourceTests(unittest.TestCase):
    """Two controls with one PLAYER_UI_ID value share a layout element, and the second
    one's screen lays out empty (the title page's Report a problem and Rebuild once did)."""

    @staticmethod
    def scripted_steps(header: str) -> list[tuple[str, int]]:
        """The UI test script's steps with their numbers, counted as C does: a name without a
        number is one more than the name before it."""
        lists = re.findall(r"enum \{([^}]*\bPLAYER_UI_TEST_ACTION_[^}]*)\}", header)
        if len(lists) != 1:
            raise AssertionError(f"{len(lists)} lists of steps in player_ui_test.h, not one")
        steps: list[tuple[str, int]] = []
        for entry in re.sub(r"/\*.*?\*/", "", lists[0], flags=re.S).split(","):
            if not entry.strip():
                continue
            found = re.fullmatch(r"\s*(PLAYER_UI_TEST_ACTION_\w+)(?:\s*=\s*(-?\d+))?\s*", entry)
            if found is None:
                raise AssertionError(f"this test cannot read the step {entry.strip()}")
            number = int(found[2]) if found[2] else steps[-1][1] + 1 if steps else 0
            steps.append((found[1], number))
        return steps

    def test_no_scripted_step_picks_a_number(self) -> None:
        """Only the first step has a number and the rest count on, so two branches that each add a
        step cannot take the same one. Failing before: every step had a number, and six branches
        chose -20261230."""
        header = (ROOT / "src" / "player" / "player_ui_test.h").read_text(encoding="utf-8")
        first = self.scripted_steps(header)[0]
        self.assertLess(first[1], -1000000, "the steps stay far below the player's own event codes")
        picked = re.findall(r"^\s*(PLAYER_UI_TEST_ACTION_\w+)\s*=", header, re.M)
        self.assertEqual(picked, [first[0]], "leave the number of a new step out: it counts on")

    @staticmethod
    def shared_step_numbers(steps: list[tuple[str, int]]) -> list[str]:
        first: dict[int, str] = {}
        return [f"{name} and {first[number]} are both {number}" for name, number in steps
                if first.setdefault(number, name) != name]

    def test_every_scripted_step_has_a_number_of_its_own(self) -> None:
        """Two steps of the UI test script with one number run the first one's action for both.
        Failing before: "Add this game build?" and "Build already running" shared one."""
        header = (ROOT / "src" / "player" / "player_ui_test.h").read_text(encoding="utf-8")
        steps = self.scripted_steps(header)
        self.assertGreater(len(steps), 30)
        self.assertEqual(self.shared_step_numbers(steps), [])

    def test_a_step_number_used_twice_is_named_with_the_step_it_hits(self) -> None:
        for planted in ("A = -5, PLAYER_UI_TEST_ACTION_B = -3, PLAYER_UI_TEST_ACTION_C = -5",
                        "A = -5, /* one more, */ PLAYER_UI_TEST_ACTION_B, PLAYER_UI_TEST_ACTION_C = -5",
                        "A = -5, PLAYER_UI_TEST_ACTION_B = -6, PLAYER_UI_TEST_ACTION_C"):
            with self.subTest(planted=planted):
                steps = self.scripted_steps(f"enum {{\n    PLAYER_UI_TEST_ACTION_{planted},\n}};\n")
                self.assertEqual(self.shared_step_numbers(steps),
                                 ["PLAYER_UI_TEST_ACTION_C and PLAYER_UI_TEST_ACTION_A are both -5"])

    # nk_ui.h's id scheme: the files that allocate element ids, each through its
    # screen's macro.
    ID_FILES = ("src/player/ui/*.c", "src/player/ui/scr_*.h", "src/rt/overlay/*.c",
                "src/rt/overlay/*.h")

    @staticmethod
    def check_families(owner: str, ids: dict[str, int], spans: dict[str, int]) -> list[str]:
        """Problems with one screen's ids: a value used twice, an id inside a family
        that is not its own, or two families that overlap."""
        problems = []
        by_value: dict[int, str] = {}
        for name, value in sorted(ids.items()):
            if value in by_value:
                problems.append(f"{owner}: {name} and {by_value[value]} are both {value:#x}")
            by_value[value] = name
        ranges = sorted((ids[name], ids[name] + span, name) for name, span in spans.items())
        for (_, end, name), (next_start, _, next_name) in zip(ranges, ranges[1:], strict=False):
            if next_start < end:
                problems.append(f"{owner}: families {name} and {next_name} overlap")
        for start, end, family in ranges:
            for name, value in ids.items():
                if name != family and start <= value < end:
                    problems.append(f"{owner}: {name} ({value:#x}) is inside family {family}")
        return problems

    # player_ui_nk.h's ids, in the forms it writes them: `NAME = 0x4501u` and `NAME = NK_UI_ID(...)`
    # in its enum, and `#define NAME NK_UI_ID(...)`, `#define NAME ((NkUiId)(BASE + 0x01u))`.
    SHARED_ID = re.compile(
        r"\b(PLAYER_UI_ID_\w+)(?:\s*=\s*|\s+)(?:(0x[0-9A-Fa-f]+)u"
        r"|NK_UI_ID\(NK_UI_ID_SCREEN_(\w+), (0x[0-9A-Fa-f]+)u\)"
        r"|\(\(NkUiId\)\((PLAYER_UI_ID_\w+) \+ (0x[0-9A-Fa-f]+)u\)\))")

    @classmethod
    def add_shared_ids(cls, header: str, table: dict[str, int], ids: dict[str, dict[str, int]],
                       spans: dict[str, dict[str, int]]) -> list[str]:
        """Puts player_ui_nk.h's ids beside the screens' own, each under the screen its number
        belongs to, and gives the problems with its families: a name ending in _BASE, or one the
        header adds to, that declares no _SPAN; an id made from a family that is past its end or
        that another one made from it has already. An enum name in a form this cannot read is one
        too, so no id goes unchecked."""
        problems = []
        shared: dict[str, int] = {}
        made: dict[str, dict[int, str]] = {}
        for name, value, screen, offset, base, step in cls.SHARED_ID.findall(header):
            if name.endswith("_SPAN"):
                continue
            if value:
                shared[name] = int(value, 16)
            elif screen:
                ids.setdefault(screen, {})[name] = (table[screen] << 24) + int(offset, 16)
            else:
                taken = made.setdefault(base, {}).setdefault(int(step, 16), name)
                if taken != name:
                    problems.append(f"shared: {name} and {taken} are both {base} + {step}")
        read = {found[0] for found in cls.SHARED_ID.findall(header)}
        for name in re.findall(r"^\s+(PLAYER_UI_ID_\w+)\s*(?:=|,|$)", header, re.M):
            if name not in read:
                problems.append(f"shared: the number of {name} is in a form this test cannot read")
        numbers = dict(re.findall(r"^#define (\w+) (0x[0-9A-Fa-f]+|\d+)u\b", header, re.M))
        shared_spans: dict[str, int] = {}
        for name, span in re.findall(r"^#define (PLAYER_UI_ID_\w+)_SPAN (\w+)\b", header, re.M):
            shared_spans[name] = int(numbers.get(span, span).rstrip("u"), 0)
            if name not in shared:
                problems.append(f"shared: {name}_SPAN has no id {name}")
        added = set(re.findall(r"\b(PLAYER_UI_ID_\w+)\s*\+", header))
        for name in sorted(shared):
            if (name.endswith("_BASE") or name in added) and name not in shared_spans:
                problems.append(f"shared: ids are made by adding to {name}, which declares no "
                                f"{name}_SPAN")
        for base, steps in made.items():
            for step, name in steps.items():
                if step >= shared_spans.get(base, step + 1):
                    problems.append(f"shared: {name} is past the span of {base}")
        ids["shared"] = shared
        spans["shared"] = shared_spans
        return problems

    def test_every_screen_id_comes_from_the_central_table(self) -> None:
        """One allocation scheme for every element id (nk_ui.h): a screen's ids are
        NK_UI_ID(screen, offset) through one macro per screen, with the screen's
        byte from the table; each id family made by adding to a base declares a
        _SPAN that holds every id made from it, literal offsets included; no id
        falls inside another's family, and no screen uses one value twice. The ids
        player_ui_nk.h names, screen 0x00's and the screens', are held to the same."""
        header = (ROOT / "src" / "ui" / "nk_ui.h").read_text(encoding="utf-8")
        table = {name: int(value, 16) for name, value in
                 re.findall(r"^#define NK_UI_ID_SCREEN_(\w+) (0x[0-9A-Fa-f]+)u", header, re.M)}
        self.assertEqual(table.pop("SHARED"), 0, "screen 0x00 is the shared ids'")
        self.assertEqual(len(set(table.values())), len(table), "two screens share a byte")
        self.assertTrue(all(0 < byte < 0x80 for byte in table.values()),
                        "0x80 and up belong to nk_ui_child_id")
        ids: dict[str, dict[str, int]] = {}
        spans: dict[str, dict[str, int]] = {}
        problems: list[str] = []
        sources: list[tuple[Path, str]] = []
        for pattern in self.ID_FILES:
            for path in sorted(ROOT.glob(pattern)):
                text = path.read_text(encoding="utf-8")
                sources.append((path, text))
                where = path.relative_to(ROOT).as_posix()
                macros = {}
                for prefix, screen in re.findall(
                        r"^#define (\w+)_ID\(offset\) NK_UI_ID\(NK_UI_ID_SCREEN_(\w+), \(offset\)\)",
                        text, re.M):
                    self.assertIn(screen, table, f"{where}: {prefix}_ID names screen {screen}, "
                                  "which nk_ui.h's table does not have")
                    macros[prefix] = screen
                for name in re.findall(r"^#define (\w+_ID_\w+)\s+0x[0-9A-Fa-f]+u?\b", text, re.M):
                    if not name.endswith("_SPAN"):
                        problems.append(f"{where}: {name} is a raw value; make it with its "
                                        "screen's _ID(offset) macro")
                for name, prefix, offset in re.findall(
                        r"^#define (\w+_ID_\w+)\s+(\w+)_ID\(0x([0-9A-Fa-f]{6})u\)", text, re.M):
                    self.assertIn(prefix, macros, f"{where}: {name} uses {prefix}_ID, which "
                                  "this file does not define")
                    screen = macros[prefix]
                    ids.setdefault(screen, {})[name] = (table[screen] << 24) + int(offset, 16)
                for name, span in re.findall(r"^#define (\w+_ID_\w+)_SPAN (0x[0-9A-Fa-f]+|\d+)u",
                                             text, re.M):
                    owner = next((s for s, named in ids.items() if name in named), None)
                    self.assertIsNotNone(owner, f"{where}: {name}_SPAN has no id {name}")
                    spans.setdefault(str(owner), {})[name] = int(span, 0)
        self.assertGreater(sum(len(named) for named in ids.values()), 200)
        shared_header = ROOT / "src" / "player" / "ui" / "player_ui_nk.h"
        problems += self.add_shared_ids(shared_header.read_text(encoding="utf-8"), table, ids, spans)
        self.assertGreater(len(ids["shared"]), 200)
        self.assertTrue(all(value < 0x01000000 for value in ids["shared"].values()),
                        "the shared ids are screen 0x00's")
        every = {name: screen for screen, named in ids.items() for name in named}
        for path, text in sources:
            where = path.relative_to(ROOT).as_posix()
            for name, literal in re.findall(r"\b(\w+_ID_\w+)\s*\+\s*(0x[0-9A-Fa-f]+|\d+)?", text):
                if name not in every or name.endswith("_SPAN"):
                    continue
                span = spans.get(every[name], {}).get(name)
                if span is None:
                    problems.append(f"{where}: ids are made by adding to {name}, "
                                    f"which declares no {name}_SPAN")
                elif literal and int(literal, 0) >= span:
                    problems.append(f"{where}: {name} + {literal} is past its span {span:#x}")
        for screen, named in ids.items():
            problems += self.check_families(screen, named, spans.get(screen, {}))
        self.assertEqual(problems, [])

    def test_an_id_used_twice_is_named_with_the_one_it_hits(self) -> None:
        """Two branches that take the same free number merge without a conflict. Each planted
        double must name both ids. Failing before: only the first two were seen."""
        header = (ROOT / "src" / "player" / "ui" / "player_ui_nk.h").read_text(encoding="utf-8")
        table = {"CONTROLS": 0x64, "SETTINGS": 0x63}
        last = "    PLAYER_UI_ID_ONLINE_PLAY_SERVER_BASE = 0x4B00u "
        span = "#define PLAYER_UI_ID_CHEATS_ROW_BASE_SPAN 0x10u"
        self.assertEqual((header.count(last), header.count(span)), (1, 1))

        def problems(changed: str) -> list[str]:
            ids: dict[str, dict[str, int]] = {"CONTROLS": {"PAD_ID_DEVICE": 0x64000032}}
            spans: dict[str, dict[str, int]] = {}
            found = self.add_shared_ids(changed, table, ids, spans)
            for screen, named in ids.items():
                found += self.check_families(screen, named, spans.get(screen, {}))
            return found

        self.assertEqual(problems(header), [])
        for planted, hit in (
                ("PLAYER_UI_ID_PLANTED = 0x45C1u,", "PLAYER_UI_ID_SETTINGS_DOC_CREDITS"),
                ("PLAYER_UI_ID_PLANTED = 0x4B05u,", "PLAYER_UI_ID_ONLINE_PLAY_SERVER_BASE"),
                ("PLAYER_UI_ID_PLANTED = 0x4475u,", "PLAYER_UI_ID_CHEATS_ROW_BASE"),
                ("PLAYER_UI_ID_PLANTED = 0x3007u,", "PLAYER_UI_ID_ABOUT_NEWS_LINK_BASE"),
                ("PLAYER_UI_ID_PLANTED = 0x4690u,", "PLAYER_UI_ID_SETTINGS_ENHANCED_PART_MORE"),
                ("PLAYER_UI_ID_PLANTED = NK_UI_ID(NK_UI_ID_SCREEN_CONTROLS, 0x32u),",
                 "PAD_ID_DEVICE")):
            with self.subTest(planted=planted):
                found = problems(header.replace(last, f"    {planted}\n{last}"))
                self.assertEqual(len(found), 1, found)
                self.assertIn("PLAYER_UI_ID_PLANTED", found[0])
                self.assertIn(hit, found[0])
        verify = "#define PLAYER_UI_ID_PLANTED ((NkUiId)(PLAYER_UI_ID_DISC_VERIFY_BASE + 0x02u))\n"
        (problem,) = problems(header.replace(span, verify + span))
        self.assertIn("PLAYER_UI_ID_PLANTED", problem)
        self.assertIn("PLAYER_UI_ID_DISC_VERIFY_HIDE", problem)
        (problem,) = problems(header.replace(last, "    PLAYER_UI_ID_PLANTED,\n" + last))
        self.assertIn("PLAYER_UI_ID_PLANTED", problem)
        (problem,) = problems(header.replace(span, ""))
        self.assertIn("PLAYER_UI_ID_CHEATS_ROW_BASE", problem)

    def test_segmented_rows_declare_the_span_their_options_use(self) -> None:
        """overlay_quick.c's segmented_row makes one id per option by adding to the id
        it is given (id + 1 + option), which the literal `NAME + n` scan above cannot
        see; so each base it is given declares a _SPAN that holds 1 + its option count."""
        header = (ROOT / "src" / "rt" / "overlay" / "nk_overlay.h").read_text(encoding="utf-8")
        quick = (ROOT / "src" / "rt" / "overlay" / "overlay_quick.c").read_text(encoding="utf-8")
        spans = {name: int(span, 0) for name, span in
                 re.findall(r"^#define (NK_OVERLAY_ID_\w+)_SPAN (0x[0-9A-Fa-f]+|\d+)u", header, re.M)}
        counts: dict[str, int] = {}
        for body in re.findall(r"enum \{([^}]*)\}", header):
            members = re.findall(r"^\s*(NK_OVERLAY_\w+)", body, re.M)
            for index, member in enumerate(members):
                if member.endswith("_COUNT"):
                    counts[member] = index
        calls = re.findall(r"segmented_row\(ui, (NK_OVERLAY_ID_\w+),.*?,\s*(NK_OVERLAY_\w+_COUNT),",
                           quick, re.S)
        self.assertGreaterEqual(len(calls), 2, "the scan found no segmented rows")
        for base, count in calls:
            self.assertIn(count, counts, f"{count} is not an enum count in nk_overlay.h")
            self.assertIn(base, spans, f"segmented_row adds to {base}, which declares no {base}_SPAN")
            self.assertGreaterEqual(spans[base], 1 + counts[count],
                                    f"{base}_SPAN {spans[base]:#x} cannot hold 1 + {count}")


if __name__ == "__main__":
    unittest.main()
