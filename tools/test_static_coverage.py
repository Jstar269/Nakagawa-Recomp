# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Static coverage: analyze.static_coverage, codegen's coverage report, the build report.

The fixture is a synthetic ELF32/MIPS executable written here: a translatable function
whose branch skips one word, and a callee the code generator cannot translate (a COP0
move with reserved bits set). The analyzer also starts a function at the skipped word, so
the unowned-word count is checked through the API with the two real entries only.
"""

from __future__ import annotations

import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
import unittest.mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import analyze  # noqa: E402
import analyze_cfg  # noqa: E402
import title_codegen_plan  # noqa: E402
from test_codegen_entry_semantics import _synthetic_elf  # noqa: E402

ENTRY = 0x00010000
CALLEE = 0x00010020
UNOWNED = 0x00010014
WORDS = {
    0x00010000: 0x27BDFFF0,                          # addiu sp, sp, -16
    0x00010004: 0x0C000000 | (CALLEE >> 2),          # jal CALLEE
    0x00010008: 0x00000000,                          # nop (delay slot)
    0x0001000C: 0x10000002,                          # b 0x00010018, skipping UNOWNED
    0x00010010: 0x00000000,                          # nop (delay slot)
    UNOWNED: 0x24020001,                             # addiu v0, zero, 1: no edge reaches it
    0x00010018: 0x03E00008,                          # jr ra
    0x0001001C: 0x27BD0010,                          # addiu sp, sp, 16 (delay slot)
    CALLEE: 0x40026008,                              # mfc0 with reserved bits: Unsupported
    0x00010024: 0x03E00008,                          # jr ra
    0x00010028: 0x00000000,                          # nop
}


class StaticCoverageTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory(prefix="static_coverage_")
        cls.work = Path(cls._tmp.name)
        cls.elf_path = cls.work / "cov.elf"
        cls.elf_path.write_bytes(_synthetic_elf(WORDS, ENTRY))
        cls.result = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "codegen.py"), str(cls.elf_path),
             str(cls.work / "cov_recomp.c")],
            cwd=ROOT, capture_output=True, text=True,
        )
        cls.report_path = cls.work / "cov_recomp_coverage.json"

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    def analysis(self):
        elf = analyze.Elf(str(self.elf_path))
        starts, ranges = analyze.analyze(elf)
        return elf, starts, ranges

    def test_codegen_writes_the_report_and_log_line(self):
        self.assertEqual(self.result.returncode, 0, self.result.stderr + self.result.stdout)
        self.assertTrue(self.report_path.is_file())
        line = next(line for line in self.result.stdout.splitlines()
                    if line.startswith("CODEGEN_COVERAGE "))
        self.assertIn("functions_interpreter=1", line)

    def test_report_counts_translated_and_interpreter_words(self):
        report = json.loads(self.report_path.read_text(encoding="ascii"))
        self.assertEqual(report["schema_version"], 1)
        (image,) = report["images"]
        self.assertEqual(image["image"], "executable")
        total = report["total"]
        # ENTRY, the analyzer's entry at UNOWNED, and CALLEE.
        self.assertEqual(total["functions"], 3)
        self.assertEqual(total["functions_translated"], 2)
        self.assertEqual(total["functions_interpreter"], 1)
        self.assertEqual(total["unowned_words"], 0)
        self.assertEqual(image["owner_conflict_words"], 2)   # the shared jr ra and its slot
        self.assertEqual(total["owned_words"],
                         total["translated_words"] + total["interpreter_words"]
                         + total["other_owned_words"])
        self.assertEqual(total["interpreter_words"], 3)   # the callee's three words
        self.assertEqual(total["translated_words"], 8)
        self.assertEqual(total["translated_share"],
                         round(total["translated_words"] / total["owned_words"], 6))
        self.assertEqual(image["owned_bytes"], image["owned_words"] * 4)

    def test_the_word_classes_add_up_to_the_executable_span(self):
        elf, starts, ranges = self.analysis()
        cov = analyze.static_coverage(elf, ranges, starts)
        self.assertEqual(cov["executable_words"],
                         cov["owned_words"] + cov["unowned_words"] + cov["padding_words"])
        # Nothing was translated or interpreted: every owned word is "other".
        self.assertEqual(cov["other_owned_words"], cov["owned_words"])

    def test_a_word_no_entry_reaches_is_unowned(self):
        elf, _starts, ranges = self.analysis()
        cov = analyze.static_coverage(elf, ranges, [ENTRY, CALLEE], translated={ENTRY},
                                      interpreted={CALLEE})
        self.assertEqual(cov["unowned_words"], 1)
        self.assertEqual(cov["unowned_bytes"], 4)
        self.assertEqual(cov["translated_words"], 7)
        self.assertEqual(cov["interpreter_words"], 3)
        self.assertEqual(cov["other_owned_words"], 0)

    def test_a_word_with_one_translated_owner_counts_as_translated(self):
        elf, starts, ranges = self.analysis()
        both = analyze.static_coverage(elf, ranges, starts, translated={CALLEE},
                                       interpreted={CALLEE, ENTRY})
        self.assertEqual(both["functions_translated"], 1)
        self.assertEqual(both["functions_interpreter"], 1)   # ENTRY only: translation wins

    def test_build_report_reader(self):
        self.assertIsNone(title_codegen_plan._read_static_coverage(self.work / "missing.json"))
        total = title_codegen_plan._read_static_coverage(self.report_path)
        self.assertEqual(total["functions"], 3)
        bad = self.work / "bad_coverage.json"
        bad.write_text('{"images": []}\n', encoding="ascii")
        with self.assertRaises(title_codegen_plan.PackageRouteError):
            title_codegen_plan._read_static_coverage(bad)
        self.assertTrue(title_codegen_plan._is_aot_output("game_recomp_coverage.json", "game"))


class _Words:
    """A flat run of words from SHARED_BASE, read as the CFG reads an image."""

    def __init__(self, words):
        self.words = words

    def read_at_vaddr(self, address, size):
        index = (address - SHARED_BASE) >> 2
        if size % 4 or address & 3 or index < 0 or index + size // 4 > len(self.words):
            return None
        return b"".join(w.to_bytes(4, "little") for w in self.words[index:index + size // 4])


SHARED_BASE = 0x08900000


def _reference_static_coverage(state, translated, interpreted):
    """static_coverage's word counts as written before #3462: the sorted owners of each node."""
    interpreted = frozenset(interpreted) - frozenset(translated)
    classes, translated_words, interpreter_words = {}, 0, 0
    for index in range(state.node_count):
        name = state._classification(index)
        classes[name] = classes.get(name, 0) + 1
        owners = state._owners_for_index(index)
        if not owners:
            continue
        if any(owner in translated for owner in owners):
            translated_words += 1
        elif all(owner in interpreted for owner in owners):
            interpreter_words += 1
    return classes, translated_words, interpreter_words


class SharedOwnersCoverageTests(unittest.TestCase):
    """Words that many entries own (#3462): one module of a title had words with hundreds of
    owners each, and static_coverage sorted each word's owners twice."""

    @staticmethod
    def _image(entries):
        """Each entry branches into one shared run of words, so every entry owns all of it; one
        word no entry reaches, and a zero word, close the image."""
        words = []
        for k in range(entries):
            words += [0x10000000 | ((2 * (entries - k) - 1) & 0xFFFF), 0]  # b shared; nop
        words += [0x24020001] * 30 + [0x03E00008, 0]                       # shared: ...; jr ra
        words += [0x24020002, 0]                                           # unowned; padding
        image = _Words(words)
        starts = [SHARED_BASE + 8 * k for k in range(entries)]
        ranges = [(SHARED_BASE, SHARED_BASE + 4 * len(words))]
        return image, starts, ranges

    def test_shared_words_count_as_before(self):
        import random
        rng = random.Random(3462)
        image, starts, ranges = self._image(40)
        state = analyze_cfg.canonical_cfg_state(image, ranges=ranges, entries=starts)
        self.assertEqual(len(state.multi_owner_masks), 32)
        for _ in range(40):
            translated = set(rng.sample(starts, rng.randint(0, 3)))
            interpreted = set(rng.sample(starts, rng.randint(0, 40)))
            with self.subTest(translated=sorted(translated), interpreted=sorted(interpreted)):
                cov = analyze.static_coverage(image, ranges, starts, translated=translated,
                                              interpreted=interpreted)
                classes, translated_words, interpreter_words = _reference_static_coverage(
                    state, translated, interpreted)
                self.assertEqual(
                    (cov["owner_conflict_words"], cov["interior_entry_words"],
                     cov["unowned_words"], cov["padding_words"], cov["owned_words"]),
                    (classes.get("owner-conflict", 0), classes.get("interior-entry", 0),
                     classes.get("unowned-executable", 0), classes.get("padding", 0),
                     sum(classes.get(c, 0) for c in ("owned", "interior-entry", "owner-conflict"))))
                self.assertEqual((cov["translated_words"], cov["interpreter_words"]),
                                 (translated_words, interpreter_words))

    def test_random_graphs_count_as_the_owners_of_each_word_do(self):
        """The summary static_coverage keeps of a word's owners gives the counts the full owner
        sets give: calls, tail transfers, loops, entries inside other bodies and unowned words."""
        import random
        rng = random.Random(5708)
        seen = dict.fromkeys(("owned", "owner-conflict", "interior-entry", "unowned-executable",
                              "padding"), 0)
        for _ in range(400):
            size = rng.randint(4, 40)
            words = []
            for at in range(size):
                offset = (rng.randint(0, size - 1) - at - 1) & 0xFFFF
                target = (SHARED_BASE + 4 * rng.randint(0, size - 1)) >> 2 & 0x03FFFFFF
                words.append(rng.choice((
                    0, 0x24020001, 0x24020001, 0x24020001, 0x03E00008, 0x01000008,
                    0x11000000 | offset, 0x51000000 | offset, 0x10000000 | offset,
                    0x04110000 | offset, 0x08000000 | target, 0x0C000000 | target)))
            image = _Words(words)
            ranges = [(SHARED_BASE, SHARED_BASE + 4 * size)]
            starts = [SHARED_BASE + 4 * k for k in rng.sample(range(size), rng.randint(1, 4))]
            translated = {s for s in starts if rng.random() < 0.4}
            interpreted = {s for s in starts if rng.random() < 0.6}
            with self.subTest(words=[f"{w:08x}" for w in words], starts=starts,
                              translated=translated, interpreted=interpreted):
                state = analyze_cfg.canonical_cfg_state(image, ranges=ranges, entries=starts)
                classes, translated_words, interpreter_words = _reference_static_coverage(
                    state, translated, interpreted)
                for name, count in classes.items():
                    seen[name] += count
                cov = analyze.static_coverage(image, ranges, starts, translated=translated,
                                              interpreted=interpreted)
                self.assertEqual(
                    (cov["owner_conflict_words"], cov["interior_entry_words"],
                     cov["unowned_words"], cov["padding_words"]),
                    tuple(classes.get(c, 0) for c in ("owner-conflict", "interior-entry",
                                                      "unowned-executable", "padding")))
                self.assertEqual((cov["translated_words"], cov["interpreter_words"]),
                                 (translated_words, interpreter_words))
        self.assertGreater(min(seen.values()), 100, seen)

    def test_the_walk_does_not_grow_with_the_owners_of_a_word(self):
        """A region many entries reach is walked a fixed number of times, not once for each
        entry: the edges looked at are counted through the kinds set each one is tested with."""
        looked_at = [0]

        class CountingKinds(frozenset):
            def __contains__(self, kind):
                looked_at[0] += 1
                return super().__contains__(kind)

        kinds = CountingKinds(analyze_cfg._CFG_NON_OWNING_KINDS)
        for entries in (40, 400):
            image, starts, ranges = self._image(entries)
            looked_at[0] = 0
            with unittest.mock.patch.object(analyze_cfg, "_CFG_NON_OWNING_KINDS", kinds):
                cov = analyze.static_coverage(image, ranges, starts, translated={starts[-1]},
                                              interpreted=set(starts[:-1]))
            self.assertEqual((cov["owner_conflict_words"], cov["translated_words"]), (32, 34))
            # Two edges of each entry's own branch, and the 32 shared words four times at most.
            # With one walk for each entry the shared words alone were 31 x entries.
            self.assertLessEqual(looked_at[0], 2 * entries + 4 * 32)

    def test_no_word_sorts_its_owners(self):
        image, starts, ranges = self._image(40)
        sorted_owners = []
        stock = analyze_cfg.CanonicalCfgState._owners_for_index

        def counting(state, index):
            sorted_owners.append(index)
            return stock(state, index)

        with unittest.mock.patch.object(analyze_cfg.CanonicalCfgState, "_owners_for_index",
                                        counting):
            cov = analyze.static_coverage(image, ranges, starts, translated={starts[0]},
                                          interpreted=set(starts[1:]))
        # Before #3462 every node sorted its owners twice: 2 x 114 calls here.
        self.assertEqual(sorted_owners, [])
        self.assertEqual((cov["translated_words"], cov["interpreter_words"]), (32 + 2, 78))


if __name__ == "__main__":
    unittest.main()
