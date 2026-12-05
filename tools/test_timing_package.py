# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Tests of the k-general rescale core (tools/timing_package.py, issue #3291 stage 3).

Every value is synthetic. Each transform, gate and random-number rule is checked at R = 2, 3
and 4 against the identity the design gives, with exact rational references; each refusal is
checked by its name; and the R = 2 delegation is checked by comparing full resolve results with
today's resolver.
"""

from __future__ import annotations

import copy
import decimal
from fractions import Fraction
import hashlib
import json
from pathlib import Path
import random
import re
import struct
import sys
from typing import Any
import unittest

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import enhancement_package as ep
import timing_package as tp

RATES = (2, 3, 4)
DIGEST = ep.compute_stock_words_digest

# Synthetic Allegrex words.
NOP = 0x00000000
JR_RA = 0x03E00008
SLTI_45 = 0x2862002D        # slti v0, v1, 45
SLTI_12 = 0x2862000C        # slti v0, v1, 12
SLTI_8 = 0x28620008         # slti v0, v1, 8
COUNTDOWN = 0x2484FFFF      # addiu a0, a0, -1
ADDIU_ACC = 0x24840000      # addiu a0, a0, imm
LW = 0x8C850010             # lw a1, 16(a0)
LWC1 = 0xC4820008           # lwc1 f2, 8(a0)
LV_S = 0xC8820008           # lv.s S000-ish, 8(a0)
LUI_AT = 0x3C010000         # lui at, imm
ORI_AT = 0x34210000         # ori at, at, imm
ANDI = 0x30420000           # andi v0, v0, imm
SLL = 0x00021080            # sll v0, v0, 2
SLTIU_WAIT = 0x2C420000     # sltiu v0, v0, imm
JAL_3000 = 0x0C000C00       # jal 0x3000
ADD_S_ACC = 0x46020000 | (1 << 11) | (1 << 6)   # add.s f1, f1, f2
MOV_S = 0x46000006 | (2 << 11) | (3 << 6)       # mov.s f3, f2
SW = 0xAC850000             # sw a1, 0(a0)


def f32(value: float) -> int:
    bits: int = struct.unpack("<I", struct.pack("<f", value))[0]
    return bits


def exact(bits: int) -> Fraction:
    value: Fraction = tp.f32_exact(bits)
    return value


def lui(value: float) -> int:
    bits = f32(value)
    assert bits & 0xFFFF == 0, value
    return LUI_AT | (bits >> 16)


def site(sid: str, transform: str, **extra: Any) -> dict[str, Any]:
    return dict({"id": sid, "transform": transform}, **extra)


def plan(transform: str, word: int, rate: int, **extra: Any) -> dict[str, Any]:
    planned: dict[str, Any] = tp.plan_word(site("S", transform, **extra), word, rate)
    return planned


def reference_round(value: Fraction) -> int:
    """An independent float32 rounding: the nearest of the double's float32 and its neighbours."""
    guess = f32(float(value))
    best = min((guess - 1, guess, guess + 1), key=lambda b: (abs(exact(b) - value), b & 1))
    return best


def decimal_image(kind: str, bits: int, rate: int) -> Fraction:
    """The decay or retention image to 60 significant digits, by decimal arithmetic."""
    with decimal.localcontext() as ctx:
        ctx.prec = 60
        x = decimal.Decimal(exact(bits).numerator) / decimal.Decimal(exact(bits).denominator)
        root = (x if kind == "retention" else 1 - x) ** (decimal.Decimal(1) / rate)
        return Fraction(root if kind == "retention" else 1 - root)


class TestExactFloat32(unittest.TestCase):
    def test_nearest_rounds_once_to_even(self) -> None:
        self.assertEqual(tp.f32_nearest(Fraction(1, 3)), 0x3EAAAAAB)
        self.assertEqual(tp.f32_nearest(Fraction(3, 2)), 0x3FC00000)
        half_ulp = Fraction(1, 2 ** 24)
        self.assertEqual(tp.f32_nearest(1 + half_ulp), 0x3F800000)               # tie: even stays
        self.assertEqual(tp.f32_nearest(1 + 3 * half_ulp), 0x3F800002)           # tie: odd rounds up
        self.assertEqual(tp.f32_nearest(-Fraction(1, 3)), 0xBEAAAAAB)
        self.assertEqual(tp.f32_nearest(Fraction(0)), 0)
        self.assertIsNone(tp.f32_nearest(Fraction(2) ** 128))                    # overflow
        self.assertIsNone(tp.f32_nearest(Fraction(1, 2 ** 127)))                 # subnormal range
        rng = random.Random(3291)
        for _ in range(500):
            value = Fraction(rng.randrange(1, 10 ** 9), rng.randrange(1, 10 ** 9))
            self.assertEqual(tp.f32_nearest(value), reference_round(value), value)

    def test_root_images_are_correctly_rounded(self) -> None:
        rng = random.Random(91)
        for rate in RATES:
            for kind in ("decay", "retention"):
                for _ in range(150):
                    bits = rng.randrange(0x30000000, 0x3F800000)  # normal floats in (0, 1)
                    got = tp.root_image(kind, bits, rate)
                    want = reference_round(decimal_image(kind, bits, rate))
                    self.assertEqual(got, want, (kind, rate, hex(bits)))

    def test_root_images_meet_their_identities_exactly(self) -> None:
        for rate in RATES:
            for q in (Fraction(3, 4), Fraction(1, 2), Fraction(7, 8), Fraction(5, 8)):
                m = tp.f32_nearest(q ** rate)
                assert m is not None and exact(m) == q ** rate
                self.assertEqual(exact(tp.root_image("retention", m, rate)), q)
                d = tp.f32_nearest(1 - q ** rate)
                assert d is not None and exact(d) == 1 - q ** rate
                self.assertEqual(exact(tp.root_image("decay", d, rate)), 1 - q)

    def test_composition_r4_is_r2_twice(self) -> None:
        for q in (Fraction(3, 4), Fraction(7, 8), Fraction(1, 2)):
            m = tp.f32_nearest(q ** 4)
            d = tp.f32_nearest(1 - q ** 4)
            assert m is not None and d is not None
            self.assertEqual(tp.root_image("retention", m, 4),
                             tp.root_image("retention", tp.root_image("retention", m, 2), 2))
            self.assertEqual(tp.root_image("decay", d, 4), tp.root_image("decay", tp.root_image("decay", d, 2), 2))
        for n in range(1, 40):
            for bound in tp.COUNT_BOUNDS:
                self.assertEqual(tp.count_image(n, 4, bound),
                                 tp.count_image(tp.count_image(n, 2, bound), 2, bound))
        for u in range(64):
            self.assertEqual(tp.gate_runs(u, 4, 0), tp.gate_runs(u, 2, 0) and tp.gate_runs(u // 2, 2, 0))


    def test_f32_is_normal_excludes_the_infinite_and_nan_exponents(self) -> None:
        # Exponent 0xFF is infinity or NaN, and exponent 0 the subnormal range.
        self.assertFalse(tp.f32_is_normal(0x7F800000))
        self.assertFalse(tp.f32_is_normal(0xFF800000))
        self.assertFalse(tp.f32_is_normal(0x7FC00000))
        self.assertFalse(tp.f32_is_normal(0x007FFFFF))
        self.assertTrue(tp.f32_is_normal(0x00800000))

    def test_root_image_domain_excludes_one(self) -> None:
        for kind in ("decay", "retention"):
            with self.assertRaises(tp.TimingRefusal) as ctx:
                tp.root_image(kind, f32(1.0), 3)
            self.assertEqual(ctx.exception.refusal, "float_domain")


class TestCountStepAndGate(unittest.TestCase):
    def test_count_image_fires_at_the_stock_instant(self) -> None:
        for rate in RATES:
            for n in range(1, 30):
                # first_at: the stock event first holds at x == n, n stock updates in.
                self.assertEqual(tp.count_image(n, rate, "first_at"), rate * n)
                # after: the stock event first holds at x == n + 1; the image first holds at n' + 1.
                image = tp.count_image(n, rate, "after")
                self.assertEqual(image, rate * n + rate - 1)
                self.assertEqual(image + 1, rate * (n + 1))

    def test_count_words_at_each_rate(self) -> None:
        for rate in RATES:
            first = plan("count", SLTI_45, rate, bound="first_at")
            self.assertEqual(first, {"kind": "word", "word": (SLTI_45 & ~0xFFFF) | 45 * rate})
            after = plan("count", SLTI_45, rate, bound="after")
            self.assertEqual(after["word"] & 0xFFFF, 45 * rate + rate - 1)
            self.assertEqual(plan("count", COUNTDOWN, rate), {"kind": "gate", "period": rate, "phase": 0})
            self.assertEqual(plan("count", LW, rate, bound="after"),
                             {"kind": "scale_int_reg", "reg": 5, "factor": rate, "add": rate - 1})
            self.assertEqual(plan("count", LWC1, rate, bound="first_at"),
                             {"kind": "scale_f_reg", "reg": 2, "factor": rate, "add": 0})
            lui_count = plan("count", lui(1.5), rate, bound="first_at")
            got = lui_count["word"] << 16 & 0xFFFF0000 if lui_count["kind"] == "word" else lui_count["value"]
            self.assertEqual(exact(got), Fraction(3, 2) * rate)
        self.assertEqual(plan("count", ANDI | 7, 2)["word"] & 0xFFFF, 15)
        self.assertEqual(plan("count", ANDI | 7, 4)["word"] & 0xFFFF, 31)
        self.assertEqual((plan("count", SLL, 4, bound="first_at")["word"] >> 6) & 0x1F, 4)

    def test_step_words_at_each_rate(self) -> None:
        for rate in RATES:
            exact_step = plan("step", ADDIU_ACC | 12, rate)
            self.assertEqual(exact_step["word"] & 0xFFFF, 12 // rate)
            self.assertEqual(plan("step", ADDIU_ACC | 1, rate), {"kind": "gate", "period": rate, "phase": 0})
            self.assertEqual(plan("step", LWC1, rate), {"kind": "div_f_reg", "reg": 2, "divisor": rate})
            self.assertEqual(plan("step", ADD_S_ACC, rate), {"kind": "div_f_addend", "reg": 2, "divisor": rate})
            img = plan("step", lui(1.0), rate)
            bits = (img["word"] & 0xFFFF) << 16 if img["kind"] == "word" else img["value"]
            self.assertEqual(bits, tp.f32_nearest(Fraction(1, rate)))
        # 1.0 / 3 needs the whole register: set from generated C, rounded once.
        self.assertEqual(plan("step", lui(1.0), 3), {"kind": "set_gpr", "reg": 1, "value": 0x3EAAAAAB})
        self.assertEqual(plan("step", lui(1.5), 3), {"kind": "word", "word": lui(0.5)})
        # A step that does not divide: the gate by default, the split as an opt-in.
        self.assertEqual(plan("step", ADDIU_ACC | 2, 3), {"kind": "gate", "period": 3, "phase": 0})
        split = plan("step", ADDIU_ACC | 2, 3, integer_split=True)
        self.assertEqual([w & 0xFFFF for w in split["words"]], [1, 1, 0])

    def test_split_is_exact_at_every_block_end(self) -> None:
        self.assertEqual(tp.split_step(2, 3), (1, 1, 0))
        for rate in RATES:
            for s in range(-9, 10):
                amounts = tp.split_step(s, rate)
                self.assertEqual(len(amounts), rate)
                self.assertEqual(sum(amounts), s)
                for i in range(rate + 1):
                    # never more than one unit from the exact share of the block so far
                    self.assertLess(abs(sum(amounts[:i]) - Fraction(s * i, rate)), 1)

    def test_float_pair_images_round_once(self) -> None:
        for rate in RATES:
            value = 0x3F8CCCCD  # 1.1f
            w0, w1 = LUI_AT | (value >> 16), ORI_AT | (value & 0xFFFF)
            for transform, image in (("step", exact(value) / rate), ("count", exact(value) * rate)):
                extra = {"bound": "first_at"} if transform == "count" else {}
                out = tp.plan_float_pair(site("F", transform, **extra), w0, w1, rate)
                bits = ((out[0]["word"] & 0xFFFF) << 16) | (out[1]["word"] & 0xFFFF)
                self.assertEqual(bits, reference_round(image))

    def test_gate_phase_rule_and_counter(self) -> None:
        for rate in RATES:
            for phase in range(rate):
                runs = [u for u in range(rate * 10) if tp.gate_runs(u, rate, phase)]
                self.assertEqual(runs, list(range(phase, rate * 10, rate)))
                self.assertEqual(plan("gate", JAL_3000, rate, phase=phase),
                                 {"kind": "gate", "period": rate, "phase": phase})
            counter = tp.PhaseCounter(rate)
            seen = []
            for _ in range(rate + 1):
                seen.append(counter.runs(rate - 1))
                counter.tick()
            self.assertEqual(seen, [False] * (rate - 1) + [True, False])
            counter.enter()
            self.assertTrue(counter.runs(0))
        # R = 2, phase 0 is today's even-update rule ((updates & 1) == 0).
        for u in range(16):
            self.assertEqual(tp.gate_runs(u, 2, 0), (u & 1) == 0)

    def test_wait_interval_at_each_rate(self) -> None:
        for rate in RATES:
            self.assertEqual(plan("wait_interval", SLTIU_WAIT | rate, rate),
                             {"kind": "word", "word": SLTIU_WAIT | 1})


class TestDecayAndProbability(unittest.TestCase):
    def test_decay_and_retention_words(self) -> None:
        for rate in RATES:
            for kind in ("decay", "retention"):
                out = plan(kind, lui(0.25), rate)
                bits = (out["word"] & 0xFFFF) << 16 if out["kind"] == "word" else out["value"]
                self.assertEqual(bits, tp.root_image(kind, f32(0.25), rate))
                self.assertEqual(plan(kind, LWC1, rate), {"kind": "map_f_reg", "reg": 2, "map": kind, "root": rate})
                self.assertEqual(plan(kind, MOV_S, rate)["reg"], 3)
        # 1 - (1 - 0.75)^(1/2) = 0.5 fits a lui exactly.
        self.assertEqual(plan("decay", lui(0.75), 2), {"kind": "word", "word": lui(0.5)})

    def test_probability_rules(self) -> None:
        for rate in RATES:
            # expected events per stock update kept: R updates at p / R.
            p = Fraction(3, 8)
            img = plan("probability", lui(0.375), rate)
            bits = (img["word"] & 0xFFFF) << 16 if img["kind"] == "word" else img["value"]
            self.assertEqual(bits, tp.f32_nearest(p / rate))
            self.assertEqual(rate * (p / rate), p)
            # integer threshold of rand() % N < t
            self.assertEqual(plan("probability", SLTI_12, rate)["word"] & 0xFFFF, 12 // rate)
            # one shot: at least one trigger in R updates has the stock chance, exactly.
            q = Fraction(3, 4)
            p_once = tp.f32_nearest(1 - q ** rate)
            assert p_once is not None
            image = tp.float_image("probability", p_once, rate, "t", model="one_shot")
            self.assertEqual(exact(image), 1 - q)
            self.assertEqual(1 - (1 - exact(image)) ** rate, exact(p_once))
            self.assertEqual(plan("probability", LWC1, rate, model="one_shot"),
                             {"kind": "map_f_reg", "reg": 2, "map": "decay", "root": rate})
            # The two models agree to first order: they differ by less than p^2.
            small = f32(1 / 64)
            rate_model = exact(tp.float_image("probability", small, rate, "t"))
            shot_model = exact(tp.float_image("probability", small, rate, "t", model="one_shot"))
            self.assertLess(abs(rate_model - shot_model), exact(small) ** 2)
        self.assertEqual(plan("probability", SLTI_8, 4)["word"] & 0xFFFF, 2)


class TestRefusalsByName(unittest.TestCase):
    """Each refusal in REFUSALS, raised by name by the condition the design says it guards."""

    def _refused(self, name: str, fn: Any) -> None:
        with self.subTest(refusal=name):
            with self.assertRaises(tp.TimingRefusal) as ctx:
                fn()
            self.assertEqual(ctx.exception.refusal, name, str(ctx.exception))
            self.covered.add(name)

    def setUp(self) -> None:
        self.covered: set[str] = set()

    def _pkg(self, **changes: Any) -> dict[str, Any]:
        pkg = copy.deepcopy(_package(3, [site("C", "count", function="syn_fn", insn_offset=0,
                                              stock_digest="0" * 64, bound="first_at")]))
        pkg.update(changes)
        return pkg

    def test_every_refusal_has_a_named_case(self) -> None:
        r = self._refused
        r("schema_version", lambda: tp.check_core_package(self._pkg(schema_version=1)))
        r("published_v2", lambda: tp.check_core_package(self._pkg(published_package=True)))
        r("unknown_key", lambda: tp.check_core_package(self._pkg(
            sites=[site("G", "gate", function="f", insn_offset=0, stock_digest="0" * 64, bound="after")])))
        r("logic", lambda: tp.check_core_package(self._pkg(logic={"intervals": []})))
        logic = self._pkg()["logic"]
        r("target_interval", lambda: tp.check_core_package(self._pkg(logic=dict(logic, target_interval=2))))
        two = dict(logic, intervals=logic["intervals"] * 2)
        r("several_intervals", lambda: tp.check_core_package(self._pkg(logic=two)))
        for k in (1, 9, True):
            bad = copy.deepcopy(logic)
            bad["intervals"][0]["stock_interval"] = k
            r("stock_interval_range", lambda bad=bad: tp.check_core_package(self._pkg(logic=bad)))
        long_note = self._pkg()
        long_note["sites"][0]["note"] = "n" * (tp.NOTE_MAX + 1)
        r("note_length", lambda: tp.check_core_package(long_note))
        at_limit = self._pkg()
        at_limit["sites"][0]["note"] = "n" * tp.NOTE_MAX
        tp.check_core_package(at_limit)
        r("transform", lambda: tp.check_core_package(self._pkg(
            sites=[site("X", "count_x2", function="f", insn_offset=0, stock_digest="0" * 64)])))
        r("rng_mode", lambda: tp.check_core_package(self._pkg(rng_policy={"mode": "subtick_30hz", "reason": "r"})))
        r("probability_unmodified", lambda: tp.check_core_package(self._pkg(
            rng_policy={"mode": "unmodified", "reason": "r"},
            sites=[site("P", "probability", function="f", insn_offset=0, stock_digest="0" * 64)])))
        for rate in RATES:
            r("phase_range", lambda rate=rate: plan("gate", JAL_3000, rate, phase=rate))
            r("phase_range", lambda rate=rate: plan("gate", JAL_3000, rate, phase=-1))
            r("bound_missing", lambda rate=rate: plan("count", SLTI_45, rate))
            r("bound_missing", lambda rate=rate: plan("count", LW, rate))
            r("wait_immediate", lambda rate=rate: plan("wait_interval", SLTIU_WAIT | (rate + 1), rate))
            r("count_accumulator", lambda rate=rate: plan("count", ADDIU_ACC | 1, rate))
            r("immediate_range", lambda rate=rate: plan("count", 0x28627FFF, rate, bound="first_at"))
            r("one_shot_integer", lambda rate=rate: plan("probability", SLTI_12, rate, model="one_shot"))
            r("float_domain", lambda rate=rate: plan("decay", lui(1.5), rate))
            r("float_domain", lambda rate=rate: plan("retention", LUI_AT, rate))
            r("instruction_class", lambda rate=rate: plan("count", SW, rate, bound="first_at"))
            r("instruction_class", lambda rate=rate: plan("gate", SLTI_45, rate))
        r("field_overflow", lambda: plan("count", 0x28620050, 4, bound="first_at", field_type="u8"))
        plan("count", 0x2862003F, 4, bound="first_at", field_type="u8")  # 252 fits
        r("mask_rate", lambda: plan("count", ANDI | 7, 3))
        r("shift_rate", lambda: plan("count", SLL, 3, bound="first_at"))
        r("shift_rate", lambda: plan("count", SLL, 2, bound="after"))
        r("step_not_divisible", lambda: plan("step", 0x28620007, 3))
        r("probability_not_divisible", lambda: plan("probability", SLTI_8, 3))
        r("image_not_normal", lambda: plan("step", LUI_AT | 0x0080, 4))  # 2^-126 / 4 is subnormal
        r("lui_completed_by_ori", lambda: _resolve(_package(3, [
            _code_site("S", "step", 0)]), {0x2000: lui(1.0), 0x2004: ORI_AT | 0x1234}))
        r("gate_on_clock_import", lambda: tp.plan_word(site("G", "gate"), JAL_3000, 3, pc=0x2000,
                                                       imports={0x3000: "sceRtcGetCurrentTick"}))
        r("word_count", lambda: tp.check_core_package(self._pkg(
            sites=[site("C", "count", function="f", insn_offset=0, stock_digest="0" * 64, word_count=3)])))
        r("data_type", lambda: tp.plan_data_value(site("D", "decay", type="u16"), b"\x01\x00", 3))
        self.assertEqual(self.covered, set(tp.REFUSALS))

    def test_gate_on_other_imports_is_allowed(self) -> None:
        self.assertEqual(tp.plan_word(site("G", "gate"), JAL_3000, 3, pc=0x2000,
                                      imports={0x3000: "sceKernelDelayThread"})["kind"], "gate")

    def test_a_boundary_takes_no_note(self) -> None:
        pkg = self._pkg()
        pkg["logic"]["intervals"][0]["boundary"]["note"] = "x"
        self._refused("unknown_key", lambda: tp.check_core_package(pkg))

    def test_a_site_missing_a_required_key_is_refused(self) -> None:
        pkg = self._pkg()
        del pkg["sites"][0]["stock_digest"]
        self._refused("unknown_key", lambda: tp.check_core_package(pkg))

    def test_duplicate_site_ids_are_refused(self) -> None:
        first = site("C", "count", function="syn_fn", insn_offset=0, stock_digest="0" * 64, bound="first_at")
        self._refused("unknown_key", lambda: tp.check_core_package(self._pkg(sites=[first, dict(first)])))

    def test_a_field_type_names_an_integer_field(self) -> None:
        pkg = self._pkg()
        pkg["sites"][0]["field_type"] = "u64"
        self._refused("unknown_key", lambda: tp.check_core_package(pkg))

    def test_a_probability_site_may_choose_the_one_shot_model(self) -> None:
        pkg = self._pkg(sites=[site("P", "probability", function="f", insn_offset=0, stock_digest="0" * 64,
                                   model="one_shot")])
        tp.check_core_package(pkg)

    def test_word_count_two_is_accepted(self) -> None:
        pkg = self._pkg()
        pkg["sites"][0]["word_count"] = 2
        tp.check_core_package(pkg)

    def test_target_interval_true_is_not_the_target(self) -> None:
        logic = self._pkg()["logic"]
        self._refused("target_interval",
                      lambda: tp.check_core_package(self._pkg(logic=dict(logic, target_interval=True))))


class TestEdgesOfTheRules(unittest.TestCase):
    """The edge of each rule the cases above leave open: the carry of a rounding, the normal-float
    domain, the instruction forms a rule names and their neighbours, and the ranges of the
    immediates, masks and shifts a rewrite produces."""

    def _refused(self, name: str, fn: Any) -> None:
        with self.assertRaises(tp.TimingRefusal) as ctx:
            fn()
        self.assertEqual(ctx.exception.refusal, name, str(ctx.exception))

    def test_rounding_carries_into_the_exponent(self) -> None:
        # 2 - 2^-25 lies above the midpoint between the largest float below 2 and 2.
        self.assertEqual(tp.f32_nearest(2 - Fraction(1, 2 ** 25)), 0x40000000)
        self.assertEqual(tp.f32_nearest(1 - Fraction(1, 2 ** 26)), 0x3F800000)

    def test_root_images_keep_to_normal_floats(self) -> None:
        for kind in ("decay", "retention"):
            # A subnormal constant is outside the domain, whatever the rate.
            self._refused("float_domain", lambda kind=kind: tp.root_image(kind, 0x00000001, 2))
            self._refused("float_domain", lambda kind=kind: tp.root_image(kind, 0x007FFFFF, 1))
            # R = 1 is the identity, down to the smallest normal float.
            self.assertEqual(tp.root_image(kind, 0x00800000, 1), 0x00800000)
        # The decay of 2^-125 at R = 2 rounds to the smallest normal float, whose lower midpoint
        # is in the subnormal range: refused rather than decided against a subnormal neighbour.
        self._refused("image_not_normal", lambda: tp.root_image("decay", 0x01000000, 2))

    def test_float_count_after_and_the_lui_low_half(self) -> None:
        for rate in RATES:
            image = tp.float_image("count", f32(1.5), rate, "t", bound="after")
            self.assertEqual(exact(image), Fraction(3, 2) * rate + rate - 1)
        # 0x3C010000 * 3 is 0x3CC18000: a low half with a zero low byte still needs the register.
        self.assertEqual(plan("count", LUI_AT | 0x3C01, 3, bound="first_at"),
                         {"kind": "set_gpr", "reg": 1, "value": 0x3CC18000})
        self._refused("instruction_class", lambda: plan("step", 0x3C003F80, 2))  # lui $zero

    def test_gate_rule_and_counter_ranges(self) -> None:
        for rate in RATES:
            with self.assertRaises(ValueError):
                tp.gate_runs(0, rate, rate)
            with self.assertRaises(ValueError):
                tp.gate_runs(0, rate, -1)
        for rate in (0, tp.STOCK_INTERVAL_MAX + 1):
            with self.assertRaises(ValueError):
                tp.PhaseCounter(rate)
        self._refused("phase_range", lambda: plan("gate", JAL_3000, 2, phase=True))

    def test_accumulating_forms(self) -> None:
        addu_v0_v1_v0 = 0x00621021   # addu v0, v1, v0: the destination is the second source
        add_v0_v0_v1 = 0x00431020    # add v0, v0, v1: the trapping form
        for rate in RATES:
            self.assertEqual(plan("step", addu_v0_v1_v0, rate)["kind"], "gate")
            self._refused("instruction_class", lambda rate=rate: plan("step", add_v0_v0_v1, rate))
            # addiu $zero, $zero, -1 accumulates nothing.
            self._refused("instruction_class",
                          lambda rate=rate: plan("count", 0x2400FFFF, rate, bound="first_at"))
            # A countdown by more than one is not a gate.
            self._refused("count_accumulator", lambda rate=rate: plan("count", ADDIU_ACC | 0xFFFE, rate))
            # A step of 0 adds nothing and stays as it is, under the gate.
            self.assertEqual(plan("step", ADDIU_ACC, rate), {"kind": "gate", "period": rate, "phase": 0})
            # add.s f1, f1, f1 has no separate addend to divide.
            add_s_same = 0x46000000 | (1 << 16) | (1 << 11) | (1 << 6)
            self._refused("instruction_class", lambda rate=rate, w=add_s_same: plan("step", w, rate))

    def test_float_moves_and_arithmetic(self) -> None:
        mov_s_self = 0x46000006 | (2 << 11) | (2 << 6)   # mov.s f2, f2
        for rate in RATES:
            self._refused("instruction_class", lambda rate=rate: plan("retention", mov_s_self, rate))
            self.assertEqual(plan("retention", ADD_S_ACC, rate)["kind"], "map_f_reg")
            self._refused("instruction_class", lambda rate=rate: plan("decay", ADD_S_ACC, rate))

    def test_immediates_masks_and_shifts_at_their_ranges(self) -> None:
        self._refused("instruction_class", lambda: plan("count", ANDI, 2))          # andi 0
        self.assertEqual(plan("count", ANDI | 0x7FFF, 2)["word"] & 0xFFFF, 0xFFFF)  # andi zero-extends
        self._refused("instruction_class", lambda: plan("count", 0x28620000, 2, bound="first_at"))
        sll_30 = (SLL & ~(0x1F << 6)) | (30 << 6)
        self._refused("immediate_range", lambda: plan("count", sll_30, 4, bound="first_at"))
        self.assertEqual((plan("count", sll_30, 2, bound="first_at")["word"] >> 6) & 0x1F, 31)
        self._refused("instruction_class", lambda: plan("count", 0x8C800010, 2, bound="first_at"))  # lw $zero
        self._refused("step_not_divisible", lambda: plan("step", 0x2862FFFC, 2))  # slti v0, v1, -4
        self._refused("mask_rate", lambda: plan("step", ANDI | 1, 4))
        sll_1 = (SLL & ~(0x1F << 6)) | (1 << 6)
        self._refused("shift_rate", lambda: plan("step", sll_1, 4))

    def test_float_pairs_and_data_elements(self) -> None:
        value = 0x3F8CCCCD
        w0 = LUI_AT | (value >> 16)
        ori_other = 0x34410000 | (value & 0xFFFF)   # ori at, v0, lo: another source register
        self._refused("instruction_class", lambda: tp.plan_float_pair(site("F", "step"), w0, ori_other, 2))
        ori_at = ORI_AT | (value & 0xFFFF)
        for tf in ("wait_interval", "gate"):
            self._refused("instruction_class",
                          lambda tf=tf: tp.plan_float_pair(site("F", tf), w0, ori_at, 2))
        self._refused("field_overflow", lambda: tp.plan_data_value(
            site("D", "count", type="s8", bound="first_at"), struct.pack("<b", -100), 2))
        self.assertEqual(tp.plan_data_value(site("D", "count", type="s8", bound="first_at"),
                                            struct.pack("<b", -64), 2), struct.pack("<b", -128))
        self._refused("data_type", lambda: tp.plan_data_value(
            site("D", "probability", type="u16", model="one_shot"), b"\x04\x00", 2))

    def test_a_note_is_a_string(self) -> None:
        pkg = _package(3, [site("C", "count", function="f", insn_offset=0, stock_digest="0" * 64,
                                bound="first_at", note=5)])
        self._refused("note_length", lambda: tp.check_core_package(pkg))

    def test_stock_interval_range_ends_at_eight(self) -> None:
        top = _package(tp.STOCK_INTERVAL_MAX, [])
        self.assertEqual(tp.stock_interval(tp.check_core_package(top)), 8)
        self.assertEqual(tp.PhaseCounter(8).rate, 8)
        over = copy.deepcopy(top)
        over["logic"]["intervals"][0]["stock_interval"] = 9
        self._refused("stock_interval_range", lambda: tp.check_core_package(over))

    def test_a_note_is_at_most_160_characters(self) -> None:
        pkg = _package(3, [site("C", "count", function="f", insn_offset=0, stock_digest="0" * 64,
                               bound="first_at")])
        pkg["sites"][0]["note"] = "n" * 160
        tp.check_core_package(pkg)
        pkg["sites"][0]["note"] = "n" * 161
        self._refused("note_length", lambda: tp.check_core_package(pkg))

    def test_wait_interval_takes_an_ori(self) -> None:
        ori_wait = 0x34000000 | 3   # ori v0, $zero, 3
        self.assertEqual(plan("wait_interval", ori_wait, 3), {"kind": "word", "word": 0x34000000 | 1})

    def test_gate_takes_a_jalr(self) -> None:
        self.assertEqual(plan("gate", 0x0320F809, 2), {"kind": "gate", "period": 2, "phase": 0})  # jalr ra, t9

    def test_gate_takes_an_add_s_whose_sources_are_the_same(self) -> None:
        add_s_f3_f2_f2 = 0x46000000 | (2 << 16) | (3 << 11) | (2 << 6)   # add.s f3, f2, f2
        self.assertEqual(plan("gate", add_s_f3_f2_f2, 3), {"kind": "gate", "period": 3, "phase": 0})

    def test_a_count_mask_must_be_all_ones(self) -> None:
        self._refused("instruction_class", lambda: plan("count", ANDI | 5, 2))

    def test_a_count_immediate_at_the_top_of_the_field(self) -> None:
        # slti v0, v1, 0x3FFF at R = 2 with bound after: 2 * 0x3FFF + 1 = 0x7FFF, the largest immediate.
        self.assertEqual(plan("count", 0x28623FFF, 2, bound="after")["word"] & 0xFFFF, 0x7FFF)

    def test_a_count_in_a_narrow_field_at_its_top(self) -> None:
        self.assertEqual(plan("count", 0x28620055, 3, bound="first_at", field_type="u8")["word"] & 0xFFFF, 255)

    def test_a_step_of_zero_has_no_quotient(self) -> None:
        self._refused("step_not_divisible", lambda: plan("step", 0x28620000, 3))

    def test_a_step_mask_equal_to_the_rate(self) -> None:
        self.assertEqual(plan("step", ANDI | 3, 4), {"kind": "word", "word": ANDI & 0xFFFF0000})

    def test_a_step_mask_image(self) -> None:
        self.assertEqual(plan("step", ANDI | 7, 4)["word"] & 0xFFFF, 1)

    def test_a_step_shift_equal_to_the_log_of_the_rate(self) -> None:
        sll_2 = (SLL & ~(0x1F << 6)) | (2 << 6)
        self.assertEqual(plan("step", sll_2, 4)["word"], SLL & ~(0x1F << 6))

    def test_a_step_shift_image(self) -> None:
        sll_3 = (SLL & ~(0x1F << 6)) | (3 << 6)
        self.assertEqual(plan("step", sll_3, 4)["word"], (SLL & ~(0x1F << 6)) | (1 << 6))

    def test_a_float_pair_starts_with_a_lui_into_a_register(self) -> None:
        zero_pair = 0x34000000   # ori $zero, $zero, 0
        self._refused("instruction_class", lambda: tp.plan_float_pair(site("F", "step"), 0x3C000000, zero_pair, 2))

    def test_a_float_pair_keeps_the_high_half_of_its_lui(self) -> None:
        negative = 0x3C01BF80   # lui at, 0xBF80: -1.0
        out = tp.plan_float_pair(site("F", "step"), negative, ORI_AT, 2)
        self.assertEqual(((out[0]["word"] & 0xFFFF) << 16) | (out[1]["word"] & 0xFFFF), f32(-0.5))

    def test_a_u32_element_counts_to_the_top_of_the_field(self) -> None:
        self.assertEqual(tp.plan_data_value(site("D", "count", type="u32", bound="first_at"),
                                            struct.pack("<I", 0x40000000), 2), struct.pack("<I", 0x80000000))

    def test_a_data_step_divides_by_the_rate(self) -> None:
        self.assertEqual(tp.plan_data_value(site("D", "step", type="u16"), struct.pack("<H", 4), 4),
                         struct.pack("<H", 1))
        self.assertEqual(tp.plan_data_value(site("D", "step", type="u16"), struct.pack("<H", 8), 4),
                         struct.pack("<H", 2))

    def test_a_gate_on_a_display_import_is_refused(self) -> None:
        self._refused("gate_on_clock_import",
                      lambda: tp.plan_word(site("G", "gate"), JAL_3000, 2, pc=0x2000,
                                           imports={0x3000: "sceDisplaySetFrameBuf"}))

    def test_a_jal_target_is_in_the_region_of_its_delay_slot(self) -> None:
        # pc + 4 crosses into region 0x10000000, so the target is 0x10003000 and not 0x3000.
        self._refused("gate_on_clock_import",
                      lambda: tp.plan_word(site("G", "gate"), JAL_3000, 3, pc=0x0FFFFFFC,
                                           imports={0x10003000: "sceRtcGetCurrentTick"}))

    def test_the_phase_counter_wraps_at_the_rate(self) -> None:
        counter = tp.PhaseCounter(3)
        seen = []
        for _ in range(7):
            seen.append(counter.phase)
            counter.tick()
        self.assertEqual(seen, [0, 1, 2, 0, 1, 2, 0])


# --- the resolver and the delegation ---------------------------------------------------------

BOUNDARY_WORD = JR_RA


def _package(k: int, sites: list[dict[str, Any]], data_sites: list[dict[str, Any]] | None = None,
             **extra: Any) -> dict[str, Any]:
    pkg: dict[str, Any] = {
        "schema_version": 2, "id": "syn.core", "display_name": "Synthetic core",
        "version": "0.1.0", "experimental": True, "category": "timing_frame_presentation",
        "target_title_id": "synthetic-core-v1", "capabilities": ["logic_rescale"],
        "game_version": "1.00", "executable_sha256": "a" * 64,
        "logic": {"target_interval": 1, "intervals": [
            {"id": "game", "stock_interval": k,
             "boundary": {"function": "syn_loop", "insn_offset": 0, "stock_digest": DIGEST([BOUNDARY_WORD])}}]},
        "rng_policy": {"mode": "rescale_probability", "reason": "Synthetic rolls, one per update."},
        "sites": sites,
    }
    if data_sites:
        pkg["data_sites"] = data_sites
    pkg.update(extra)
    return pkg


def _code_site(sid: str, transform: str, offset: int, **extra: Any) -> dict[str, Any]:
    return dict({"id": sid, "function": "syn_fn", "insn_offset": offset, "stock_digest": "",
                 "transform": transform, "note": f"Synthetic {transform} site."}, **extra)


def _with_digests(pkg: dict[str, Any], words: dict[int, int]) -> dict[str, Any]:
    for s in pkg["sites"]:
        n = int(s.get("word_count", 1))
        s["stock_digest"] = DIGEST([words[0x2000 + s["insn_offset"] + 4 * i] for i in range(n)])
    return pkg


SYMBOLS = {"syn_loop": 0x1000, "syn_fn": 0x2000, "syn_table": 0x8000}


def _resolve(pkg: dict[str, Any], words: dict[int, int], data: bytes = b"", **kw: Any) -> dict[str, Any]:
    exe = {0x1000: BOUNDARY_WORD, 0x1004: NOP}
    exe.update(words)
    _with_digests(pkg, exe)

    def read(addr: int, n: int) -> list[int] | None:
        out = [exe.get(addr + 4 * i) for i in range(n)]
        return None if any(w is None for w in out) else [int(w) for w in out if w is not None]

    def read_data(addr: int, n: int) -> bytes | None:
        off = addr - 0x8000
        return data[off:off + n] if 0 <= off and off + n <= len(data) else None

    result: dict[str, Any] = tp.resolve_package(pkg, executable_sha256="a" * 64, symbol_to_addr=SYMBOLS,
                                                read_words_fn=read, read_data_fn=read_data, **kw)
    return result


# A function whose every site has a version-1 form at R = 2.
V1_FORM_WORDS = {
    0x2000: SLTI_45, 0x2004: COUNTDOWN, 0x2008: 0x3C013E80, 0x200C: NOP, 0x2010: JAL_3000, 0x2014: NOP,
    0x2018: LWC1, 0x201C: SLTI_12, 0x2020: SLTIU_WAIT | 2, 0x2024: 0x3C013F40, 0x2028: NOP,
}  # 0x2008: lui at, 0x3e80 (0.25); 0x2024: lui at, 0x3f40 (0.75)
V1_FORM_SITES = [
    ("C1", "count", 0x00, {"bound": "first_at"}, "count_x2"),
    ("C2", "count", 0x04, {}, "count_x2"),
    ("D1", "decay", 0x08, {}, "decay_k_to_1-sqrt(1-k)"),
    ("G1", "gate", 0x10, {}, "gate_30hz"),
    ("S1", "step", 0x18, {}, "step_x0.5"),
    ("P1", "probability", 0x1C, {}, "probability_per_update_x0.5"),
    ("W1", "wait_interval", 0x20, {}, "vblank_wait_2_to_1"),
    ("M1", "retention", 0x24, {}, "retention_m_to_sqrt(m)"),
]
TABLE = struct.pack("<4H", 10, 20, 30, 40) + struct.pack("<2f", 0.5, 0.25)


def _data_sites(*, count_bound: str = "first_at") -> list[dict[str, Any]]:
    return [
        {"id": "T1", "symbol": "syn_table", "offset": 0, "type": "u16", "count": 4, "transform": "count",
         "bound": count_bound, "stock_digest": hashlib.sha256(TABLE[:8]).hexdigest(), "note": "Cooldowns."},
        {"id": "T2", "symbol": "syn_table", "offset": 8, "type": "f32", "count": 2, "transform": "step",
         "stock_digest": hashlib.sha256(TABLE[8:]).hexdigest(), "note": "Speeds."},
    ]


def _v2_form_package(k: int, **site_changes: dict[str, Any]) -> dict[str, Any]:
    sites = [_code_site(sid, tf, off, **dict(extra, **site_changes.get(sid, {})))
             for sid, tf, off, extra, _v1 in V1_FORM_SITES]
    return _package(k, sites, _data_sites())


def _hand_written_v1_package() -> dict[str, Any]:
    """The same title's package as today's format states it, written out by hand."""
    return {
        "schema_version": 1, "id": "syn.core", "display_name": "Synthetic core",
        "version": "0.1.0", "experimental": True, "category": "timing_frame_presentation",
        "target_title_id": "synthetic-core-v1", "capabilities": ["logic_rescale"],
        "game_version": "1.00", "executable_sha256": "a" * 64,
        "rng_policy": {"mode": "rescale_probability", "reason": "Synthetic rolls, one per update."},
        "update_boundary": {"function": "syn_loop", "insn_offset": 0, "stock_digest": DIGEST([BOUNDARY_WORD])},
        "sites": [{"id": sid, "function": "syn_fn", "insn_offset": off,
                   "stock_digest": DIGEST([V1_FORM_WORDS[0x2000 + off]]), "transform": v1}
                  for sid, _tf, off, _extra, v1 in V1_FORM_SITES],
        "data_sites": [
            {"id": "T1", "symbol": "syn_table", "offset": 0, "type": "u16", "count": 4, "transform": "count_x2",
             "stock_digest": hashlib.sha256(TABLE[:8]).hexdigest()},
            {"id": "T2", "symbol": "syn_table", "offset": 8, "type": "f32", "count": 2, "transform": "step_x0.5",
             "stock_digest": hashlib.sha256(TABLE[8:]).hexdigest()},
        ],
    }


class TestResolverAndDelegation(unittest.TestCase):
    def _today(self) -> dict[str, Any]:
        v1 = _hand_written_v1_package()
        exe = {0x1000: BOUNDARY_WORD, 0x1004: NOP, **V1_FORM_WORDS}

        def read(addr: int, n: int) -> list[int] | None:
            out = [exe.get(addr + 4 * i) for i in range(n)]
            return None if any(w is None for w in out) else [int(w) for w in out if w is not None]

        return {
            "sites": ep.verify_and_resolve_sites(v1, executable_sha256="a" * 64, symbol_to_addr=SYMBOLS,
                                                 read_words_fn=read),
            "boundary": ep.verify_and_resolve_update_boundary(v1, symbol_to_addr=SYMBOLS, read_words_fn=read),
            "data_sites": ep.verify_and_resolve_data_sites(
                v1, symbol_to_addr=SYMBOLS, read_data_fn=lambda a, n: TABLE[a - 0x8000:a - 0x8000 + n]),
        }

    def test_r2_with_version1_forms_resolves_as_today(self) -> None:
        got = _resolve(_v2_form_package(2), dict(V1_FORM_WORDS), TABLE)
        today = self._today()
        self.assertTrue(got["delegated"])
        self.assertEqual(got["epoch"], ep.AOT_ENHANCEMENT_PACKAGE_EPOCH)
        self.assertEqual(got["sites"], today["sites"])
        self.assertEqual(got["boundary"], today["boundary"])
        self.assertEqual(got["data_sites"], today["data_sites"])
        # The comparison has teeth: the native planner rounds this decay once over the whole
        # register, where today's lui rewrite keeps 16 bits.
        native = tp.plan_word(site("D1", "decay"), lui(0.25), 2)
        self.assertNotEqual(native, today["sites"][0x2008]["rewrite"])

    def test_version1_form_is_the_hand_written_package(self) -> None:
        pkg = _with_digests(_v2_form_package(2), dict(V1_FORM_WORDS))
        self.assertEqual(tp.version1_form(pkg), _hand_written_v1_package())

    def test_r2_without_a_version1_form_is_planned_natively(self) -> None:
        for changes in ({"G1": {"phase": 1}}, {"C1": {"bound": "after"}}):
            with self.subTest(changes=changes):
                got = _resolve(_v2_form_package(2, **changes), dict(V1_FORM_WORDS), TABLE)
                self.assertFalse(got["delegated"])
                self.assertEqual(got["epoch"], tp.TIMING_PACKAGE_EPOCH)
        got = _resolve(_v2_form_package(2, G1={"phase": 1}), dict(V1_FORM_WORDS), TABLE)
        self.assertEqual(got["sites"][0x2010]["rewrite"], {"kind": "gate", "period": 2, "phase": 1})
        # A data site with no version-1 form (a count with bound after) also plans natively.
        pkg = _v2_form_package(2)
        pkg["data_sites"] = _data_sites(count_bound="after")
        got = _resolve(pkg, dict(V1_FORM_WORDS), TABLE)
        self.assertFalse(got["delegated"])
        self.assertEqual(struct.unpack("<4H", got["data_sites"][0]["data"]), (21, 41, 61, 81))
        # A word today's planner refuses (an odd accumulating step) has no version-1 form.
        words = dict(V1_FORM_WORDS)
        words[0x2004] = ADDIU_ACC | 3
        pkg = _v2_form_package(2)
        pkg["sites"][1] = _code_site("C2", "step", 0x04)
        got = _resolve(pkg, words, TABLE)
        self.assertFalse(got["delegated"])
        self.assertEqual(got["sites"][0x2004]["rewrite"], {"kind": "gate", "period": 2, "phase": 0})

    def test_r3_and_r4_native_plans(self) -> None:
        for rate in (3, 4):
            words = dict(V1_FORM_WORDS)
            words[0x2020] = SLTIU_WAIT | rate
            words[0x201C] = 0x28620000 | (3 * rate)
            got = _resolve(_v2_form_package(rate), words, TABLE)
            self.assertFalse(got["delegated"])
            self.assertEqual(got["rate"], rate)
            self.assertEqual(got["boundary"], {"fn_addr": 0x1000, "site_addr": 0x1000, "stock_word": BOUNDARY_WORD})
            rw = {addr: e["rewrite"] for addr, e in got["sites"].items()}
            self.assertEqual(rw[0x2000]["word"] & 0xFFFF, 45 * rate)
            self.assertEqual(rw[0x2004], {"kind": "gate", "period": rate, "phase": 0})
            self.assertEqual(rw[0x2020]["word"] & 0xFFFF, 1)
            self.assertEqual(rw[0x201C]["word"] & 0xFFFF, 3)
            self.assertEqual(rw[0x2018], {"kind": "div_f_reg", "reg": 2, "divisor": rate})
            d_bits = rw[0x2008]["value"] if rw[0x2008]["kind"] == "set_gpr" else (rw[0x2008]["word"] & 0xFFFF) << 16
            self.assertEqual(d_bits, tp.root_image("decay", f32(0.25), rate))
            table = got["data_sites"]
            self.assertEqual(struct.unpack("<4H", table[0]["data"]), tuple(rate * v for v in (10, 20, 30, 40)))
            self.assertEqual(struct.unpack("<2I", table[1]["data"]),
                             tuple(tp.f32_nearest(Fraction(v) / rate) for v in (0.5, 0.25)))

    def test_stock_mismatch_and_wrong_executable_refuse(self) -> None:
        pkg = _v2_form_package(3)
        words = dict(V1_FORM_WORDS)
        words[0x2020] = SLTIU_WAIT | 3
        words[0x201C] = 0x28620009
        _resolve(copy.deepcopy(pkg), words, TABLE)
        with self.assertRaisesRegex(ep.EnhancementPackageError, "SHA-256 mismatch"):
            tp.resolve_package(_with_digests(copy.deepcopy(pkg), {0x1000: BOUNDARY_WORD, **words}),
                               executable_sha256="b" * 64, symbol_to_addr=SYMBOLS, read_words_fn=lambda a, n: None)
        bad = _with_digests(copy.deepcopy(pkg), {0x1000: BOUNDARY_WORD, **words})
        bad["sites"][0]["stock_digest"] = "0" * 64
        exe = {0x1000: BOUNDARY_WORD, **words}
        with self.assertRaisesRegex(ep.EnhancementPackageError, "Stock instruction digest mismatch"):
            tp.resolve_package(bad, executable_sha256="a" * 64, symbol_to_addr=SYMBOLS,
                               read_words_fn=lambda a, n: [exe[a + 4 * i] for i in range(n)],
                               read_data_fn=lambda a, n: TABLE[a - 0x8000:a - 0x8000 + n])


    def test_r2_two_word_site_delegates(self) -> None:
        value = 0x3F8CCCCD   # 1.1f
        words = {0x2000: LUI_AT | (value >> 16), 0x2004: ORI_AT | (value & 0xFFFF)}
        got = _resolve(_package(2, [_code_site("F1", "step", 0x00, word_count=2)]), words)
        self.assertTrue(got["delegated"])
        self.assertEqual(sorted(got["sites"]), [0x2000, 0x2004])

    def test_an_integer_split_plans_natively(self) -> None:
        pkg = _v2_form_package(2)
        pkg["sites"][1] = _code_site("C2", "step", 0x04, integer_split=True)
        words = dict(V1_FORM_WORDS)
        words[0x2004] = ADDIU_ACC | 6
        self.assertFalse(_resolve(pkg, words, TABLE)["delegated"])

    def test_an_executable_digest_may_carry_surrounding_space(self) -> None:
        pkg = _with_digests(_v2_form_package(2), dict(V1_FORM_WORDS))
        exe = {0x1000: BOUNDARY_WORD, 0x1004: NOP, **V1_FORM_WORDS}

        def read(addr: int, n: int) -> list[int] | None:
            out = [exe.get(addr + 4 * i) for i in range(n)]
            return None if any(w is None for w in out) else [int(w) for w in out if w is not None]

        got = tp.resolve_package(pkg, executable_sha256="  " + "A" * 64 + "\n", symbol_to_addr=SYMBOLS,
                                 read_words_fn=read,
                                 read_data_fn=lambda a, n: TABLE[a - 0x8000:a - 0x8000 + n])
        self.assertTrue(got["delegated"])

    def test_two_sites_at_one_address_are_refused(self) -> None:
        pkg = _package(3, [_code_site("A", "count", 0x00, bound="first_at"), _code_site("B", "step", 0x00)])
        with self.assertRaisesRegex(ep.EnhancementPackageError, "Duplicate resolved instruction address"):
            _resolve(pkg, {0x2000: SLTI_45})

    def test_a_u16_data_site_may_start_at_offset_two(self) -> None:
        element = TABLE[2:6]
        data_sites = [{"id": "T", "symbol": "syn_table", "offset": 2, "type": "u16", "count": 2,
                       "transform": "count", "bound": "first_at",
                       "stock_digest": hashlib.sha256(element).hexdigest()}]
        got = _resolve(_package(2, [], data_sites, rng_policy={"mode": "unmodified", "reason": "No rolls."}),
                       {}, TABLE)
        self.assertEqual(struct.unpack("<2H", got["data_sites"][0]["data"]), (40, 60))

    def test_a_short_data_read_is_refused(self) -> None:
        # A site of four u16 elements whose digest matches six bytes: the read is short either way.
        data_sites = [{"id": "T", "symbol": "syn_table", "offset": 0, "type": "u16", "count": 4,
                       "transform": "count", "bound": "first_at",
                       "stock_digest": hashlib.sha256(TABLE[:6]).hexdigest()}]
        pkg = _with_digests(_package(3, [], data_sites), {})
        exe = {0x1000: BOUNDARY_WORD}

        def read(addr: int, n: int) -> list[int] | None:
            return [exe[addr]] if addr in exe else None

        with self.assertRaisesRegex(ep.EnhancementPackageError, "bytes of initialised data"):
            tp.resolve_package(pkg, executable_sha256="a" * 64, symbol_to_addr=SYMBOLS, read_words_fn=read,
                               read_data_fn=lambda a, n: TABLE[a - 0x8000:a - 0x8000 + 6])


class TestShippedPackagesAndEpoch(unittest.TestCase):
    INVERSE = {v1: v2 for v2, v1 in tp.V1_FORMS.items()}

    def test_shipped_packages_round_trip_through_the_version1_form(self) -> None:
        """The delegation hands today's resolver the shipped sites unchanged, key for key."""
        for name in ("ucus98701-60hz.json", "ucus98744-60hz.json"):
            shipped = json.loads((ROOT / "assets" / "enhancements" / name).read_text(encoding="utf-8"))
            convertible = [s for s in shipped["sites"]
                           if s["transform"] in self.INVERSE and set(s) <= {"id", "function", "insn_offset",
                                                                            "word_count", "stock_digest",
                                                                            "transform"}]
            self.assertGreater(len(convertible), 5, name)
            v2 = {"schema_version": 2, "executable_sha256": shipped["executable_sha256"],
                  "logic": {"target_interval": 1, "intervals": [
                      {"id": "game", "stock_interval": 2, "boundary": shipped["update_boundary"]}]},
                  "rng_policy": shipped["rng_policy"],
                  "sites": [dict(s, transform=self.INVERSE[s["transform"]], note="Label.") for s in convertible]}
            back = tp.version1_form(v2)
            self.assertEqual(back["sites"], convertible)
            self.assertEqual(back["update_boundary"], shipped["update_boundary"])

    def test_epoch_is_pinned_with_the_corpus_digest(self) -> None:
        # A change to any plan of the corpus changes this digest: bump TIMING_PACKAGE_EPOCH with it.
        self.assertEqual(tp.TIMING_PACKAGE_EPOCH, "aot-enhancement-package-v2")
        self.assertNotEqual(tp.TIMING_PACKAGE_EPOCH, ep.AOT_ENHANCEMENT_PACKAGE_EPOCH)
        self.assertEqual(tp.plan_corpus_digest(),
                         "600b3b3c2742976f75a1aafc2a52838c4879cda02e5be15ea1ce9d1d0f7f9b34")

    def test_enhancement_package_does_not_import_the_core(self) -> None:
        source = (ROOT / "tools" / "enhancement_package.py").read_text(encoding="utf-8")
        self.assertIsNone(re.search(r"^\s*(import|from)\s+timing_package\b", source, re.MULTILINE))


if __name__ == "__main__":
    unittest.main()
