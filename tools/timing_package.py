#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Frame-rate rescale packages for any stock rate: the k-general core, one interval.

A version-2 timing package declares its title's stock interval ``k``: how many VBLANKs one
logic update takes in the unmodified game (2 for 30 updates a second, 3 for 20, 4 for 15).
With the package on, every update takes one VBLANK, so every transform uses the one ratio
``R = k`` (issue #3291, design revision 2, stage 3). Today's format (version 1) is the case
``R = 2``.

This module holds:

- the exact mathematics: count, step and probability images, the decay and retention roots
  correctly rounded to float32 from exact rational arithmetic, the integer split, and the gate
  phase rule with its per-interval phase counter;
- the mechanical transforms of one instruction word or one lui/ori float pair for any ``R``;
- data sites for any ``R``;
- the resolver, with the ``R = 2`` delegation: a single-interval ``R = 2`` package whose every
  site has a version-1 form is resolved by ``enhancement_package.verify_and_resolve_sites``
  itself, so it generates today's code by construction;
- the planner epoch of version 2, pinned by a digest of a synthetic corpus in the tests.

Every condition a formula needs is checked; a site that fails one is refused by a name in
REFUSALS, with the form that would work where there is one. Nothing here knows a title.

- the author's commands: ``draft`` a package from an executable, ``add`` a site to it, ``check``
  every site against the executable, and compare the ``rates`` of two sampled runs
  (docs/ENHANCEMENT_CONTRACT.md section 9.11, "Writing a package").

This module imports the CI-protected ``enhancement_package``; that module never imports this
one. What a declaration may say, and its published form, are that module's rules
(``validate_package``, ``resolve_published_package``); what this core cannot plan yet is refused
as ``not_planned``.
"""

from __future__ import annotations

import argparse
from collections.abc import Callable, Mapping, Sequence
import copy
import dataclasses
from fractions import Fraction
import hashlib
import json
import math
import os
from pathlib import Path
import re
import struct
import sys
from typing import Any, NoReturn

import enhancement_package as ep

#: The planner epoch of natively planned (not delegated) version-2 plans. Bump it whenever a
#: plan this module produces changes; the tests pin it together with PLAN_CORPUS_DIGEST.
TIMING_PACKAGE_EPOCH = "aot-enhancement-package-v2"

SCHEMA_VERSION = ep.SCHEMA_VERSION_2
TARGET_INTERVAL = ep.V2_TARGET_INTERVAL
STOCK_INTERVAL_MIN = 1   # only beside another interval (stage 9); alone it is refused
STOCK_INTERVAL_MAX = ep.V2_STOCK_INTERVAL_MAX

#: The transforms this module plans itself, at any R. The format's other names
#: (ep.V2_SITE_TRANSFORMS) are built only at R = 2, through their version-1 form.
SITE_TRANSFORMS = ("wait_interval", "count", "step", "decay", "retention", "probability", "probability_once", "gate")
DATA_TRANSFORMS = ("count", "step", "decay", "retention", "probability", "probability_once")
COUNT_BOUNDS = ep.V2_COUNT_BOUNDS

#: Inclusive ranges of the integer fields a scaled count may be stored in.
FIELD_TYPES = {
    "u8": (0, 0xFF), "s8": (-0x80, 0x7F), "u16": (0, 0xFFFF), "s16": (-0x8000, 0x7FFF),
    "u32": (0, 0xFFFFFFFF), "s32": (-0x80000000, 0x7FFFFFFF),
}

#: Site fields whose meaning only the version-1 planner has so far.
_VERSION_1_PLAN_FIELDS = ("operand", "low_insn_offset", "stock_values", "stock_value_digests", "requires")

#: Import calls a gate may never skip: they read or drive a clock, the display or audio.
GATE_REFUSED_IMPORT_PREFIXES = (
    "sceRtc", "sceKernelGetSystemTime", "sceKernelLibcTime", "sceKernelLibcClock",
    "sceKernelLibcGettimeofday", "sceDisplay", "sceAudio", "sceSas",
)

#: Every refusal by name. A test refers to each by its name.
REFUSALS = frozenset({
    "schema_version",          # not a version-2 declaration
    "published_v2",            # a published package that was not resolved against its executable first
    "several_intervals",       # more than one interval: stage 9
    "not_planned",             # a form the format has and this core cannot plan at this rate yet
    "boundary_missing",        # a rewrite that runs on some updates only, and no boundary to count them
    "phase_range",             # a gate phase outside 0..R-1
    "bound_missing",           # a count whose instruction does not decide its bound
    "field_overflow",          # a scaled count that leaves its declared field type
    "immediate_range",         # an image that does not fit the 16-bit immediate
    "wait_immediate",          # a wait whose immediate is not the stock interval
    "count_accumulator",       # an accumulating count update other than a countdown by 1
    "mask_rate",               # an andi period mask under a rate that is not a power of two
    "shift_rate",              # an sll under a rate that is not a power of two, or a bound it cannot add
    "step_not_divisible",      # an integer step (not an accumulator) with no exact quotient
    "probability_not_divisible",  # an integer threshold with no exact quotient
    "one_shot_integer",        # a one-shot probability on an integer threshold
    "float_domain",            # a decay, retention or one-shot probability outside (0, 1), or not finite
    "image_not_normal",        # a float image that is not a normal float32
    "lui_completed_by_ori",    # a lone lui whose register an ori completes: declare word_count 2
    "gate_on_clock_import",    # a gate on a clock, RTC, audio or display import call
    "instruction_class",       # an instruction the transform has no rewrite for
    "data_type",               # a data transform the element type cannot carry
})


class TimingRefusal(ep.EnhancementPackageError):
    """A fail-closed refusal of a version-2 site or declaration, by name (REFUSALS)."""

    def __init__(self, refusal: str, where: str, message: str) -> None:
        if refusal not in REFUSALS:
            raise ValueError(f"unknown refusal name {refusal!r}")
        self.refusal = refusal
        self.where = where
        super().__init__(f"{where}: {message} [{refusal}] (fail-closed refusal)")


def refuse(refusal: str, where: str, message: str) -> NoReturn:
    raise TimingRefusal(refusal, where, message)


def _fail(path: str, message: str) -> NoReturn:
    """A fail-closed refusal shared with the version-1 resolver (digest, symbol or address)."""
    raise ep.EnhancementPackageError(f"{path}: {message}")


# --- exact float32 ---------------------------------------------------------------------------

F32_BIAS = 127
_F32_FRACTION_BITS = 23


def f32_exact(bits: int) -> Fraction:
    """The exact value of a finite float32."""
    value = struct.unpack("<f", struct.pack("<I", bits & 0xFFFFFFFF))[0]
    if not math.isfinite(value):
        raise ValueError(f"float32 0x{bits & 0xFFFFFFFF:08x} is not finite")
    return Fraction(value)


def f32_is_normal(bits: int) -> bool:
    exponent = (bits >> 23) & 0xFF
    return 0 < exponent < 0xFF


def f32_nearest(value: Fraction) -> int | None:
    """``value`` rounded once to the nearest float32 (ties to even), as bits.

    Returns ``None`` when the result is not a normal float32 (overflow or the subnormal range);
    zero gives +0.0 or -0.0 by sign.
    """
    sign = 0x80000000 if value < 0 else 0
    a = abs(value)
    if a == 0:
        return sign
    e = a.numerator.bit_length() - a.denominator.bit_length()
    if a < Fraction(2) ** e:
        e -= 1
    elif a >= Fraction(2) ** (e + 1):
        e += 1
    scaled = a / Fraction(2) ** (e - _F32_FRACTION_BITS)  # in [2^23, 2^24)
    n = scaled.numerator // scaled.denominator
    rem = scaled - n
    if rem > Fraction(1, 2) or (rem == Fraction(1, 2) and n & 1):
        n += 1
    if n == 1 << 24:
        n = 1 << 23
        e += 1
    if not -126 <= e <= 127:
        return None
    return sign | ((e + F32_BIAS) << 23) | (n - (1 << 23))


def _f32_double(bits: int) -> float:
    returned: float = struct.unpack("<f", struct.pack("<I", bits & 0xFFFFFFFF))[0]
    return returned


def _f32_bits_of_double(value: float) -> int:
    returned: int = struct.unpack("<I", struct.pack("<f", value))[0]
    return returned


def _root_compare(kind: str, x: Fraction, rate: int, c: Fraction) -> int:
    """The sign of (image - c) for the exact image of ``x`` under ``kind``, c in (0, 1)."""
    if kind == "retention":
        # image = x^(1/R): image < c  <=>  x < c^R
        diff = x - c ** rate
    else:
        # decay image = 1 - (1 - x)^(1/R): image < c  <=>  1 - x > (1 - c)^R
        diff = (1 - c) ** rate - (1 - x)
    return (diff > 0) - (diff < 0)


def root_image(kind: str, bits: int, rate: int, where: str = "root_image") -> int:
    """The decay ``1 - (1 - d)^(1/R)`` or retention ``m^(1/R)`` of a float32, correctly rounded.

    The rounding is decided with exact rational comparisons against the midpoints between
    neighbouring float32 values, so the result is the float32 nearest the real image (ties to
    even, which an irrational image never meets). ``kind`` is ``decay`` or ``retention``; a
    one-shot probability uses ``decay``.
    """
    if kind not in ("decay", "retention"):
        raise ValueError(kind)
    if rate < 1:
        raise ValueError(rate)
    try:
        x = f32_exact(bits)
    except ValueError:
        refuse("float_domain", where, f"float32 0x{bits & 0xFFFFFFFF:08x} is not finite")
    if not 0 < x < 1 or not f32_is_normal(bits):
        refuse("float_domain", where, f"{kind} needs a normal float in (0, 1), got {float(x)!r}")
    if rate == 1:
        return bits & 0xFFFFFFFF
    xd = float(x)
    guess = xd ** (1.0 / rate) if kind == "retention" else -math.expm1(math.log1p(-xd) / rate)
    y = _f32_bits_of_double(guess)
    while True:
        if not f32_is_normal(y) or not f32_is_normal(y - 1) or not f32_is_normal(y + 1):
            refuse("image_not_normal", where, f"the {kind} image of {xd!r} at R = {rate} is not a normal float32")
        here = f32_exact(y)
        lo = (f32_exact(y - 1) + here) / 2
        hi = (here + f32_exact(y + 1)) / 2
        below = _root_compare(kind, x, rate, lo)
        if below < 0 or (below == 0 and y & 1):
            y -= 1
            continue
        above = _root_compare(kind, x, rate, hi)
        if above > 0 or (above == 0 and y & 1):
            y += 1
            continue
        return y


# --- the scalar images -----------------------------------------------------------------------

def count_image(n: int, rate: int, bound: str) -> int:
    """A count of ``n`` updates at ``R`` VBLANKs per update, in one-VBLANK updates.

    ``first_at`` (the event first holds at ``x == n``) gives ``R n``; ``after`` (``x > n``, or a
    countdown that ends below zero) gives ``R n + R - 1``, so the event first holds at the same
    instant as in stock (``R (n + 1)`` updates in).
    """
    if bound not in COUNT_BOUNDS:
        raise ValueError(bound)
    return rate * n + (rate - 1 if bound == "after" else 0)


def split_step(step: int, rate: int) -> tuple[int, ...]:
    """An integer step spread over the ``R`` updates of one stock update.

    Update ``i`` of each block adds ``ceil((i + 1) s / R) - ceil(i s / R)``: the amounts sum to
    ``s``, so the value is exact at every block end (2 over 3 updates: 1, 1, 0).
    """
    def ceil_div(a: int, b: int) -> int:
        return -((-a) // b)
    return tuple(ceil_div((i + 1) * step, rate) - ceil_div(i * step, rate) for i in range(rate))


def gate_runs(update_index: int, rate: int, phase: int) -> bool:
    """A gated site runs on update ``update_index`` of its interval when the index is ``phase`` mod R.

    Phase 0 (the default) is today's even-update rule at R = 2. A gated consumer that runs after
    the scaled producers it reads takes phase ``R - 1``.
    """
    if not 0 <= phase < rate:
        raise ValueError(phase)
    return update_index % rate == phase


class PhaseCounter:
    """The phase counter of one interval: reset when the interval is entered, ticked at its
    boundary once per update. A global count's parity cannot be reset per interval, so version 2
    keeps one counter per interval."""

    def __init__(self, rate: int) -> None:
        if not STOCK_INTERVAL_MIN <= rate <= STOCK_INTERVAL_MAX:
            raise ValueError(rate)
        self.rate = rate
        self.phase = 0

    def enter(self) -> None:
        self.phase = 0

    def tick(self) -> None:
        self.phase = (self.phase + 1) % self.rate

    def runs(self, phase: int) -> bool:
        return gate_runs(self.phase, self.rate, phase)


def _is_power_of_two(n: int) -> bool:
    return n > 0 and not n & (n - 1)


def _log2(n: int) -> int:
    return n.bit_length() - 1


def float_image(transform: str, bits: int, rate: int, where: str, *, bound: str | None = None) -> int:
    """The image of a float32 constant under a scalar transform, rounded once to float32."""
    if transform in ("decay", "retention"):
        return root_image(transform, bits, rate, where)
    if transform == "probability_once":
        return root_image("decay", bits, rate, where)
    try:
        x = f32_exact(bits)
    except ValueError:
        refuse("float_domain", where, f"float32 0x{bits & 0xFFFFFFFF:08x} is not finite")
    if transform == "count":
        if bound is None:
            refuse("bound_missing", where, "a count needs bound first_at or after")
        image = x * rate + (rate - 1 if bound == "after" else 0)
    elif transform in ("step", "probability"):
        image = x / rate
    else:
        raise ValueError(transform)
    out = f32_nearest(image)
    if out is None or (image != 0 and not f32_is_normal(out)):
        refuse("image_not_normal", where, f"the {transform} image of {float(x)!r} at R = {rate} is not a normal float32")
    return out


# --- instruction words -----------------------------------------------------------------------

_IMM_ARITH_OPS = (0x08, 0x09, 0x0A, 0x0B)   # addi, addiu, slti, sltiu
_INT_LOAD_OPS = (0x20, 0x21, 0x23, 0x24, 0x25)  # lb, lh, lw, lbu, lhu


def _with_imm(w: int, imm: int) -> int:
    return (w & 0xFFFF0000) | (imm & 0xFFFF)


def _site_where(site: Mapping[str, Any]) -> str:
    return f"site {site.get('id', '?')}"


def _check_field(site: Mapping[str, Any], value: int, where: str) -> None:
    field = site.get("field_type")
    if field is None:
        return
    lo, hi = FIELD_TYPES[field]
    if not lo <= value <= hi:
        refuse("field_overflow", where, f"the scaled count {value} does not fit its {field} field")


def _gate(rate: int, site: Mapping[str, Any], where: str) -> dict[str, Any]:
    phase = site.get("gate_phase", 0)
    if not isinstance(phase, int) or isinstance(phase, bool) or not 0 <= phase < rate:
        refuse("phase_range", where, f"gate_phase {phase!r} is outside 0..{rate - 1}")
    return {"kind": "gate", "period": rate, "phase": phase}


def _jal_target(pc: int, w: int) -> int:
    return ((pc + 4) & 0xF0000000) | ((w & 0x03FFFFFF) << 2)


def _lui_image(site: Mapping[str, Any], w: int, rate: int, where: str) -> dict[str, Any]:
    """The image of a lone ``lui rt, hi`` float: its immediate when the image's low half is zero,
    else the whole register set from generated C (the resolver checks no ori completes it)."""
    rt = (w >> 16) & 0x1F
    if (w >> 21) & 0x1F or rt == 0:
        refuse("instruction_class", where, "a float lui writes a register other than $zero")
    bits = float_image(site["transform"], (w & 0xFFFF) << 16, rate, where, bound=site.get("bound"))
    if bits & 0xFFFF == 0:
        return {"kind": "word", "word": _with_imm(w, bits >> 16)}
    return {"kind": "set_gpr", "reg": rt, "value": bits}


def plan_word(site: Mapping[str, Any], w: int, rate: int, *, pc: int = 0,
              imports: Mapping[int, str] | None = None) -> dict[str, Any]:
    """The one defined rewrite of a verified stock word at ``R = rate``.

    Returned kinds (contract section 9.2 names the version-1 ones):
      ``word``          execute ``word`` instead of the stock word;
      ``set_gpr``       after a lone float lui, set GPR ``reg`` to the 32 bits ``value``;
      ``gate``          execute the stock word on the updates whose phase counter is ``phase``
                        (of ``period``); a call with ``press`` also runs in an update that hands the
                        title a new button press, or while the byte at ``press_flag`` from $a0 is set;
      ``split``         execute ``words[p]`` on the update whose phase counter is ``p``;
      ``scale_int_reg`` after the stock load, GPR ``reg`` becomes ``reg * factor + add``;
      ``scale_f_reg``, ``scale_v_reg``  after the stock load, the FPR or VFPU register becomes
                        ``x * factor + add``;
      ``div_f_reg``, ``div_v_reg``  after the stock load, the register is divided by ``divisor``;
      ``div_f_addend``  run ``fd = fd +/- ft`` with ``ft`` divided by ``divisor``;
      ``map_f_reg``, ``map_v_reg``  after the stock instruction, map the register by ``map``
                        (``decay`` or ``retention``) at root ``root``.
    Every other (transform, instruction) pair is refused by name.
    """
    where = _site_where(site)
    w = int(w) & 0xFFFFFFFF
    tf = site["transform"]
    op = (w >> 26) & 0x3F
    rs = (w >> 21) & 0x1F
    rt = (w >> 16) & 0x1F
    rd = (w >> 11) & 0x1F
    sa = (w >> 6) & 0x1F
    fn = w & 0x3F
    imm16 = w & 0xFFFF
    simm16 = imm16 - 0x10000 if imm16 & 0x8000 else imm16
    is_jal = op == 0x03
    is_fpu_s = op == 0x11 and rs == 0x10
    vt = rt | ((w & 3) << 5)
    accumulating_imm = op in (0x08, 0x09) and rt != 0 and rt == rs
    accumulating_reg = op == 0x00 and fn in (0x20, 0x21, 0x22, 0x23) and rd != 0 and rd in (rs, rt)
    accumulating_f = is_fpu_s and fn in (0x00, 0x01) and sa in (rd, rt)

    if tf == "wait_interval":
        if op in _IMM_ARITH_OPS + (0x0D,) and simm16 == rate:
            return {"kind": "word", "word": _with_imm(w, TARGET_INTERVAL)}
        refuse("wait_immediate", where, f"a wait_interval site takes an immediate equal to the stock interval {rate}")

    if tf == "gate":
        if is_jal and imports:
            name = imports.get(_jal_target(pc, w))
            if name is not None and name.startswith(GATE_REFUSED_IMPORT_PREFIXES):
                refuse("gate_on_clock_import", where,
                       f"a gate would skip the import call {name}, which reads or drives a clock, the display or audio")
        if is_jal or (not site.get("runs_on_press")
                      and (accumulating_imm or accumulating_reg or accumulating_f)):
            gate = _gate(rate, site, where)
            if site.get("runs_on_press"):
                gate["press"] = True
                if "press_flag_offset" in site:
                    gate["press_flag"] = int(site["press_flag_offset"])
            return gate
        refuse("instruction_class", where,
               "a gate with runs_on_press takes a jal" if site.get("runs_on_press") else
               "a gate takes a jal or an accumulating update; a call through a register (jalr) has no gate, "
               "so gate the calls inside its function instead")

    if tf in ("decay", "retention", "probability_once"):
        mapping = "retention" if tf == "retention" else "decay"
        if op == 0x0F:
            return _lui_image(site, w, rate, where)
        if op == 0x31:
            return {"kind": "map_f_reg", "reg": rt, "map": mapping, "root": rate}
        if op == 0x32:
            return {"kind": "map_v_reg", "vreg": vt, "map": mapping, "root": rate}
        if is_fpu_s and fn == 0x06 and rt == 0 and sa != rd:
            return {"kind": "map_f_reg", "reg": sa, "map": mapping, "root": rate}
        if mapping == "retention" and is_fpu_s and fn in (0x00, 0x01, 0x02, 0x03):
            return {"kind": "map_f_reg", "reg": sa, "map": mapping, "root": rate}
        if tf == "probability_once" and op in _IMM_ARITH_OPS:
            refuse("one_shot_integer", where, "a one-shot probability has no exact image on an integer threshold; "
                                              "gate the roll instead")
        refuse("instruction_class", where, f"{tf} takes the lui of a float, an lwc1, an lv.s or a mov.s")

    if tf == "count":
        if accumulating_imm:
            if simm16 == -1:
                return _gate(rate, site, where)
            refuse("count_accumulator", where, "an accumulating count update rescales only as a countdown by 1 (a gate)")
        if op == 0x0C:  # andi period mask 2^n - 1: the instruction decides the bound
            if imm16 == 0 or imm16 & (imm16 + 1):
                refuse("instruction_class", where, "an andi period mask is 2^n - 1")
            if not _is_power_of_two(rate):
                refuse("mask_rate", where, f"a period mask cannot scale by {rate}; compare a counter with the "
                                           f"scaled period instead")
            mask = (imm16 + 1) * rate - 1
            if mask > 0xFFFF:
                refuse("immediate_range", where, f"the scaled mask 0x{mask:x} does not fit 16 bits")
            return {"kind": "word", "word": _with_imm(w, mask)}
        bound = site.get("bound")
        if bound is None:
            refuse("bound_missing", where, "this instruction does not decide when the event first holds: "
                                           "declare bound first_at (x == n) or after (x > n)")
        add = rate - 1 if bound == "after" else 0
        if op in _IMM_ARITH_OPS:
            if simm16 <= 0:
                refuse("instruction_class", where, "a count immediate is positive")
            image = count_image(simm16, rate, bound)
            _check_field(site, image, where)
            if image > 0x7FFF:
                refuse("immediate_range", where, f"the scaled count {image} does not fit a 16-bit immediate")
            return {"kind": "word", "word": _with_imm(w, image)}
        if op == 0x0F:
            return _lui_image(site, w, rate, where)
        if op == 0x00 and fn == 0x00 and w != 0:
            if not _is_power_of_two(rate) or add:
                refuse("shift_rate", where, "an sll scales a count only by a power of two, with bound first_at")
            new_sa = sa + _log2(rate)
            if new_sa > 31:
                refuse("immediate_range", where, "the scaled shift exceeds 31")
            return {"kind": "word", "word": (w & ~(0x1F << 6)) | (new_sa << 6)}
        if op in _INT_LOAD_OPS and rt != 0:
            return {"kind": "scale_int_reg", "reg": rt, "factor": rate, "add": add}
        if op == 0x31:
            return {"kind": "scale_f_reg", "reg": rt, "factor": rate, "add": add}
        if op == 0x32:
            return {"kind": "scale_v_reg", "vreg": vt, "factor": rate, "add": add}
        refuse("instruction_class", where, "a count takes an immediate, a float lui, an sll, an andi mask, "
                                           "an integer load, an lwc1 or an lv.s")

    if tf in ("step", "probability"):
        if accumulating_imm and tf == "step":
            if simm16 % rate == 0 and simm16 != 0:
                return {"kind": "word", "word": _with_imm(w, simm16 // rate)}
            if site.get("split"):
                return {"kind": "split", "period": rate,
                        "words": [_with_imm(w, a) for a in split_step(simm16, rate)]}
            return _gate(rate, site, where)
        if accumulating_reg and tf == "step" and fn in (0x21, 0x23):
            return _gate(rate, site, where)
        if op in _IMM_ARITH_OPS:
            if simm16 <= 0 or simm16 % rate:
                name = "step_not_divisible" if tf == "step" else "probability_not_divisible"
                refuse(name, where, f"immediate {simm16} has no exact quotient by {rate}; gate the site instead")
            return {"kind": "word", "word": _with_imm(w, simm16 // rate)}
        if op == 0x0C and tf == "step":
            if imm16 == 0 or imm16 & (imm16 + 1):
                refuse("instruction_class", where, "an andi period mask is 2^n - 1")
            if not _is_power_of_two(rate) or (imm16 + 1) < rate:
                refuse("mask_rate", where, f"a period mask cannot divide by {rate}")
            return {"kind": "word", "word": _with_imm(w, (imm16 + 1) // rate - 1)}
        if op == 0x0F:
            return _lui_image(site, w, rate, where)
        if op == 0x00 and fn == 0x00 and w != 0 and tf == "step":
            if not _is_power_of_two(rate) or sa < _log2(rate):
                refuse("shift_rate", where, f"an sll by {sa} has no exact quotient by {rate}")
            return {"kind": "word", "word": (w & ~(0x1F << 6)) | ((sa - _log2(rate)) << 6)}
        if op == 0x31:
            return {"kind": "div_f_reg", "reg": rt, "divisor": rate}
        if op == 0x32:
            return {"kind": "div_v_reg", "vreg": vt, "divisor": rate}
        if is_fpu_s and fn in (0x00, 0x01) and sa == rd and rt != rd:
            return {"kind": "div_f_addend", "reg": rt, "divisor": rate}
        refuse("instruction_class", where, f"{tf} has no rewrite for this instruction")

    refuse("transform", where, f"unknown transform {tf!r}")


def _pair_value_bits(where: str, w0: int, w1: int) -> int:
    rt = (w0 >> 16) & 0x1F
    if (w0 >> 26) != 0x0F or (w0 >> 21) & 0x1F or rt == 0:
        refuse("instruction_class", where, "a two-word site starts with lui")
    if (w1 >> 26) != 0x0D or (w1 >> 21) & 0x1F != rt or (w1 >> 16) & 0x1F != rt:
        refuse("instruction_class", where, "a two-word site ends with ori of the lui's register")
    return ((w0 & 0xFFFF) << 16) | (w1 & 0xFFFF)


def plan_float_pair(site: Mapping[str, Any], w0: int, w1: int, rate: int) -> list[dict[str, Any]]:
    """The rewrite of a float built by ``lui rt, hi`` then ``ori rt, rt, lo``: the image, rounded once."""
    where = _site_where(site)
    w0, w1 = int(w0) & 0xFFFFFFFF, int(w1) & 0xFFFFFFFF
    tf = site["transform"]
    if tf not in DATA_TRANSFORMS:
        refuse("instruction_class", where, f"a float pair takes a scalar transform, not {tf}")
    bits = float_image(tf, _pair_value_bits(where, w0, w1), rate, where, bound=site.get("bound"))
    return [{"kind": "word", "word": _with_imm(w0, bits >> 16)},
            {"kind": "word", "word": _with_imm(w1, bits & 0xFFFF)}]


# --- data sites ------------------------------------------------------------------------------

def plan_data_value(site: Mapping[str, Any], raw: bytes, rate: int) -> bytes:
    """Rescale one little-endian data element of a version-2 data site at ``R = rate``."""
    where = f"data site {site.get('id', '?')}"
    tf, dtype = site["transform"], site["type"]
    size, fmt = ep.DATA_TYPES[dtype]
    if dtype == "f32":
        (bits,) = struct.unpack("<I", raw)
        out = float_image(tf, bits, rate, where, bound=site.get("bound"))
        return struct.pack("<I", out)
    (value,) = struct.unpack(fmt, raw)
    if tf == "count":
        bound = site.get("bound")
        if bound is None:
            refuse("bound_missing", where, "a count needs bound first_at or after")
        image = count_image(value, rate, bound)
        lo, hi = FIELD_TYPES[dtype]
        if not lo <= image <= hi:
            refuse("field_overflow", where, f"the scaled count {image} does not fit its {dtype} element")
        return struct.pack(fmt, image)
    if tf == "step":
        if value % rate:
            refuse("step_not_divisible", where, f"{dtype} {value} has no exact quotient by {rate}")
        return struct.pack(fmt, value // rate)
    if tf == "probability":
        if value % rate:
            refuse("probability_not_divisible", where, f"{dtype} {value} has no exact quotient by {rate}")
        return struct.pack(fmt, value // rate)
    refuse("data_type", where, f"{tf} needs an f32 element, not {dtype}")


# --- the declaration, as this core reads it ---------------------------------------------------

def stock_interval(data: Mapping[str, Any]) -> int:
    """The one interval's ``k`` of a checked core declaration."""
    return int(data["logic"]["intervals"][0]["stock_interval"])


def check_core_package(data: Any) -> dict[str, Any]:
    """Validate a version-2 declaration (``ep.validate_package``) and check that this core reads
    its shape: one interval, and stock digests in plain form. ``data`` is not changed."""
    if not isinstance(data, Mapping) or data.get("schema_version") != SCHEMA_VERSION:
        refuse("schema_version", "schema_version", f"this planner reads schema_version {SCHEMA_VERSION}")
    validated: dict[str, Any] = ep.validate_package(copy.deepcopy(dict(data)))
    if ep.is_published_package(validated):
        refuse("published_v2", "$", "a published package is resolved against its executable first")
    if len(validated["logic"]["intervals"]) != 1:
        refuse("several_intervals", "logic.intervals", "a package with several stock intervals cannot be built yet; "
                                                       "a package with one interval can")
    return validated


def _has_v1_form(site: Mapping[str, Any]) -> bool:
    """Whether the declaration of a site, data site or data-file cell says what its version-1 form
    says at R = 2."""
    transform = site["transform"]
    if transform not in ep.V2_RENAMED_TRANSFORMS and transform != "value_reference":
        return False
    if site.get("bound") == "after" or site.get("gate_phase", 0) or site.get("split"):
        return False
    if site.get("order") == "explicit":
        return False
    # The version-1 planner knows no field_type, so only a site this module also plans has it checked.
    return "field_type" not in site or not _native_gap(site)


def _native_gap(site: Mapping[str, Any]) -> str | None:
    """What keeps this module from planning a code site itself, or ``None``."""
    if site["transform"] not in SITE_TRANSFORMS:
        return f"transform {site['transform']}"
    return next((key for key in _VERSION_1_PLAN_FIELDS if key in site), None)


def _refuse_not_planned(where: str, what: str, rate: int, blockers: Sequence[str] = ()) -> NoReturn:
    if blockers:
        refuse("not_planned", where, f"{what} can be built only in a package whose every site has a version 1 form; "
                                     f"{', '.join(blockers)} has none")
    refuse("not_planned", where, f"{what} cannot be built yet at a stock interval of {rate}")


# --- the resolver and the R = 2 delegation ---------------------------------------------------

_V1_ROOT_KEYS = ep.ROOT_KEYS - {"update_boundary", "sites", "data_sites", "data_files"}


def _v1_entry(entry: Mapping[str, Any]) -> dict[str, Any]:
    """A site, data site or data-file cell in version-1 words, without its version-2-only fields."""
    out = {key: value for key, value in entry.items() if key not in ep._V2_SITE_ONLY_KEYS}
    out["transform"] = ep.V2_SITE_TRANSFORMS[entry["transform"]]
    if "off_phase_condition" in out:
        out["odd_phase_condition"] = out.pop("off_phase_condition")
    return out


def version1_form(data: Mapping[str, Any]) -> dict[str, Any]:
    """The version-1 declaration a delegated R = 2 package is resolved as.

    Version-2-only keys (logic, notes, bound, field_type) are dropped, the one interval's boundary
    becomes update_boundary, and each transform and random-number mode takes its version-1 name.
    """
    out: dict[str, Any] = {key: data[key] for key in sorted(data) if key in _V1_ROOT_KEYS}
    out["schema_version"] = ep.SUPPORTED_SCHEMA_VERSION
    if data["rng_policy"]["mode"] == "subtick":
        out["rng_policy"] = dict(data["rng_policy"], mode="subtick_30hz")
    boundary = data["logic"]["intervals"][0].get("boundary")
    if boundary is not None:
        out["update_boundary"] = dict(boundary)
    out["sites"] = [_v1_entry(site) for site in data.get("sites", ())]
    if data.get("data_sites"):
        out["data_sites"] = [_v1_entry(site) for site in data["data_sites"]]
    if data.get("data_files"):
        out["data_files"] = [dict(entry, cells=[_v1_entry(cell) for cell in entry["cells"]])
                             for entry in data["data_files"]]
    return out


def _v1_word_accepts(site: Mapping[str, Any], words: Sequence[int]) -> bool:
    """Whether today's planner has a rewrite for this site's words (its version-1 form exists)."""
    v1 = _v1_entry(site)
    try:
        if len(words) == 2:
            ep.plan_float_pair_rewrite(v1, words[0], words[1])
        else:
            ep.plan_site_rewrite(v1, words[0])
    except ep.EnhancementPackageError:
        return False
    return True


def _refuse_clock_gate(site: Mapping[str, Any], w: int, pc: int, imports: Mapping[int, str] | None) -> None:
    """Refuse a gate of any kind on a call that would skip a clock, the display or audio."""
    if site["transform"] not in ep.V2_GATE_TRANSFORMS or (w >> 26) != 0x03 or not imports:
        return
    name = imports.get(_jal_target(pc, w))
    if name is not None and name.startswith(GATE_REFUSED_IMPORT_PREFIXES):
        refuse("gate_on_clock_import", _site_where(site),
               f"a gate would skip the import call {name}, which reads or drives a clock, the display or audio")


def import_names(stubs: Mapping[int, tuple[str, int]]) -> dict[int, str]:
    """``{stub address: name}`` of an executable's imports (``imports.parse_imports``), for the
    clock check: the library's own name where that already decides it, else the function's."""
    import gen_nidnames  # noqa: PLC0415 - only a build and the check command need the table

    corpus = json.loads((Path(__file__).resolve().parent / "nid_corpus.json").read_text(encoding="utf-8"))
    names = gen_nidnames.nid_names(corpus)
    return {addr: library if library.startswith(GATE_REFUSED_IMPORT_PREFIXES) else names.get(nid, library)
            for addr, (library, nid) in stubs.items()}


def _plan_site(site: Mapping[str, Any], words: Sequence[int], site_addr: int, rate: int,
               imports: Mapping[int, str] | None,
               read_words_fn: Callable[[int, int], Sequence[int] | None]) -> list[dict[str, Any]]:
    """The native rewrite of each word of a verified site."""
    if len(words) == 2:
        return plan_float_pair(site, words[0], words[1], rate)
    rewrite = plan_word(site, words[0], rate, pc=site_addr, imports=imports)
    if rewrite["kind"] == "set_gpr":
        following = read_words_fn(site_addr + 4, 1)
        reg = rewrite["reg"]
        if following and ((following[0] >> 26) & 0x3F) == 0x0D and \
                ((following[0] >> 21) & 0x1F) == reg and ((following[0] >> 16) & 0x1F) == reg:
            refuse("lui_completed_by_ori", _site_where(site),
                   "the next ori completes this lui's float: declare word_count 2")
    return [rewrite]


def resolve_package(
    data: Mapping[str, Any],
    *,
    executable_sha256: str,
    symbol_to_addr: Mapping[str, int],
    read_words_fn: Callable[[int, int], Sequence[int] | None],
    known_functions: Sequence[int] = (),
    imports: Mapping[int, str] | None = None,
    read_data_fn: Callable[[int, int], bytes | None] | None = None,
    read_const_fn: Callable[[int, int], bytes | None] | None = None,
    problems: list[str] | None = None,
) -> dict[str, Any]:
    """Resolve a single-interval version-2 package against its executable, fail-closed.

    Every site is verified (executable digest, function, stock-word digest) and planned at
    ``R = k`` first, so every version-2 refusal applies whatever happens next. Then, when R is
    2 and every site has a version-1 form, the package is resolved by today's resolver
    (``enhancement_package.verify_and_resolve_sites``, its update boundary and data sites) and
    that result is returned unchanged: the same code by construction, with the version-1 epoch.
    Otherwise the native plans are returned with TIMING_PACKAGE_EPOCH.

    A refusal is raised, unless ``problems`` is a list: then each site's refusal is appended to it
    and the next site is read, so an author sees them all at once. A result with problems is a
    report, never something to build.

    Returns ``{"epoch", "rate", "delegated", "version_1", "boundary", "sites", "data_sites"}``;
    ``sites`` maps each rewritten word's address to its entry as the version-1 resolver shapes it,
    and ``version_1`` is the delegated declaration, or ``None``.
    """
    def report(exc: ep.EnhancementPackageError) -> None:
        if problems is None:
            raise exc
        problems.append(str(exc))

    validated = check_core_package(data)
    rate = stock_interval(validated)
    if executable_sha256.strip().lower() != validated["executable_sha256"]:
        _fail("executable_sha256", "Executable SHA-256 mismatch (fail-closed refusal)")
    boundary = validated["logic"]["intervals"][0].get("boundary")
    shim: dict[str, Any] = {"sites": validated["sites"]}
    known_set = {int(a) for a in known_functions}
    cache: dict[str, int] = {}
    resolved_boundary: dict[str, int] | None = None
    if boundary is not None:
        shim["update_boundary"] = boundary
        try:
            resolved_boundary = _resolve_boundary(shim, symbol_to_addr, read_words_fn, known_functions, cache)
        except ep.EnhancementPackageError as exc:
            report(exc)
    native: dict[int, dict[str, Any]] = {}
    v1_only: list[tuple[str, str]] = []   # sites only the version-1 resolver plans
    blockers: list[str] = []              # sites with no version-1 form
    for idx, site in enumerate(validated["sites"]):
        path = f"sites[{idx}]({site['id']})"
        try:
            count = int(site["word_count"])
            fn_addr = ep._resolve_function_address(shim, site["function"], path, symbol_to_addr, read_words_fn,
                                                   known_functions, cache)
            site_addr, read = ep._read_verified_words(site["function"], fn_addr, int(site["insn_offset"]), count,
                                                      site["stock_digest"], path, read_words_fn, known_set)
            words = [int(w) & 0xFFFFFFFF for w in read]
            _refuse_clock_gate(site, words[0], site_addr, imports)
            gap = _native_gap(site)
            if gap is not None:
                if rate != 2:
                    _refuse_not_planned(_site_where(site), gap, rate)
                if _has_v1_form(site):
                    v1_only.append((_site_where(site), gap))
                else:
                    blockers.append(site["id"])
                    _refuse_not_planned(_site_where(site), gap, rate)
                continue
            rewrites = _plan_site(site, words, site_addr, rate, imports, read_words_fn)
            if boundary is None and any(rewrite["kind"] in ("gate", "split") for rewrite in rewrites):
                refuse("boundary_missing", _site_where(site),
                       f"this rewrite runs on one update in {rate}: the interval must declare its boundary, "
                       "where each logic update begins")
            if not (_has_v1_form(site) and _v1_word_accepts(site, words)):
                blockers.append(site["id"])
            for i, rewrite in enumerate(rewrites):
                addr = site_addr + 4 * i
                if addr in native:
                    _fail(path, f"Duplicate resolved instruction address 0x{addr:08x} (fail-closed refusal)")
                if resolved_boundary is not None and addr == resolved_boundary["site_addr"]:
                    _fail(path, "the boundary is also a rewritten site (fail-closed refusal)")
                native[addr] = dict(site, fn_addr=fn_addr, site_addr=addr, stock_words=[words[i]], rewrite=rewrite)
        except ep.EnhancementPackageError as exc:
            report(exc)
    data_native: list[dict[str, Any]] = []
    try:
        data_native = _resolve_data_sites(validated, rate, symbol_to_addr, read_data_fn, blockers, v1_only)
    except ep.EnhancementPackageError as exc:
        report(exc)
    for entry in validated.get("data_files", ()):
        where = f"data file {entry['id']}"
        if entry["format"] == "binary" or not all(_has_v1_form(cell) for cell in entry["cells"]):
            blockers.append(entry["id"])
        if entry["format"] == "csv":
            v1_only.append((where, "a csv data file"))
        elif any(cell["transform"] not in DATA_TRANSFORMS for cell in entry["cells"]):
            v1_only.append((where, "a euler_accel cell"))
    if "ace_parts" in validated:
        v1_only.append(("ace_parts", "an Ace part"))
    if rate == 2 and not blockers and not problems:
        v1 = version1_form(validated)
        try:
            return _resolve_as_version_1(v1, executable_sha256=executable_sha256, symbol_to_addr=symbol_to_addr,
                                         read_words_fn=read_words_fn, known_functions=known_functions,
                                         read_data_fn=read_data_fn, read_const_fn=read_const_fn)
        except ep.EnhancementPackageError as exc:
            report(exc)
    for where, what in v1_only:
        if rate != 2 or blockers:
            try:
                _refuse_not_planned(where, what, rate, blockers if rate == 2 else ())
            except TimingRefusal as exc:
                report(exc)
    return {"epoch": TIMING_PACKAGE_EPOCH, "rate": rate, "delegated": False, "version_1": None,
            "boundary": resolved_boundary, "sites": native, "data_sites": data_native}


def _resolve_boundary(shim: Mapping[str, Any], symbol_to_addr: Mapping[str, int],
                      read_words_fn: Callable[[int, int], Sequence[int] | None],
                      known_functions: Sequence[int], cache: dict[str, int]) -> dict[str, int]:
    path = "logic.intervals[0].boundary"
    boundary = shim["update_boundary"]
    fn_addr = ep._resolve_function_address(shim, boundary["function"], path, symbol_to_addr, read_words_fn,
                                           known_functions, cache)
    site_addr, words = ep._read_verified_words(boundary["function"], fn_addr, int(boundary["insn_offset"]), 1,
                                               boundary["stock_digest"], path, read_words_fn,
                                               {int(a) for a in known_functions})
    word = int(words[0]) & 0xFFFFFFFF
    if _is_control(word, site_addr):
        _fail(path, "a control transfer cannot begin a logic update (fail-closed refusal)")
    return {"fn_addr": fn_addr, "site_addr": site_addr, "stock_word": word}


def _is_control(word: int, addr: int) -> bool:
    return ep._is_jump(word) or ep._branch_target(word, addr) is not None


def _resolve_as_version_1(v1: Mapping[str, Any], *, executable_sha256: str, symbol_to_addr: Mapping[str, int],
                          read_words_fn: Any, known_functions: Sequence[int], read_data_fn: Any,
                          read_const_fn: Any) -> dict[str, Any]:
    sites = ep.verify_and_resolve_sites(v1, executable_sha256=executable_sha256, symbol_to_addr=symbol_to_addr,
                                        read_words_fn=read_words_fn, known_functions=known_functions,
                                        read_const_fn=read_const_fn)
    boundary = ep.verify_and_resolve_update_boundary(v1, symbol_to_addr=symbol_to_addr, read_words_fn=read_words_fn,
                                                     known_functions=known_functions)
    data_sites: list[dict[str, Any]] = []
    if v1.get("data_sites"):
        data_sites = ep.verify_and_resolve_data_sites(v1, symbol_to_addr=symbol_to_addr, read_data_fn=read_data_fn)
    return {"epoch": ep.AOT_ENHANCEMENT_PACKAGE_EPOCH, "rate": 2, "delegated": True, "version_1": v1,
            "boundary": boundary, "sites": sites, "data_sites": data_sites}


def _resolve_data_sites(validated: Mapping[str, Any], rate: int, symbol_to_addr: Mapping[str, int],
                        read_data_fn: Callable[[int, int], bytes | None] | None,
                        blockers: list[str], v1_only: list[tuple[str, str]]) -> list[dict[str, Any]]:
    """Digest-check and rescale every data site at ``R = rate``, as the version-1 resolver shapes them."""
    out: list[dict[str, Any]] = []
    if not validated.get("data_sites"):
        return out
    if read_data_fn is None:
        raise ep.EnhancementPackageError("data_sites: data sites need the executable's data (fail-closed refusal)")
    for idx, site in enumerate(validated["data_sites"]):
        path = f"data_sites[{idx}]({site['id']})"
        if site["symbol"] not in symbol_to_addr:
            _fail(f"{path}.symbol", f"Cannot resolve data symbol {site['symbol']!r} (fail-closed refusal)")
        size = ep.DATA_TYPES[site["type"]][0]
        addr = int(symbol_to_addr[site["symbol"]]) + int(site["offset"])
        if addr % size:
            _fail(path, f"0x{addr & 0xFFFFFFFF:08x} is not aligned to its {size}-byte element (fail-closed refusal)")
        length = size * int(site["count"])
        stock = read_data_fn(addr, length)
        if stock is None or len(stock) != length:
            _fail(path, f"not {length} bytes of initialised data (fail-closed refusal)")
        stock = bytes(stock)
        if hashlib.sha256(stock).hexdigest() != site["stock_digest"]:
            _fail(f"{path}.stock_digest", "Stock data digest mismatch (fail-closed refusal)")
        if not _has_v1_form(site):
            blockers.append(site["id"])
        if site["transform"] not in DATA_TRANSFORMS:
            if rate != 2 or not _has_v1_form(site):
                _refuse_not_planned(f"data site {site['id']}", f"transform {site['transform']}", rate)
            v1_only.append((f"data site {site['id']}", f"transform {site['transform']}"))
            continue
        scaled = b"".join(plan_data_value(site, stock[i:i + size], rate) for i in range(0, length, size))
        out.append({"id": site["id"], "addr": addr, "stock": stock, "data": scaled})
    out.sort(key=lambda e: e["addr"])
    for a, b in zip(out, out[1:], strict=False):
        if a["addr"] + len(a["stock"]) > b["addr"]:
            _fail("data_sites", f"data sites {a['id']} and {b['id']} overlap (fail-closed refusal)")
    return out


def rescale_binary_file(entry: Mapping[str, Any], stock: bytes, rate: int) -> bytes:
    """Apply a validated ``binary`` data file to the stock bytes of its file, fail-closed: each cell's
    elements by the rules of a data site."""
    where = f"data_files({entry['id']})"
    if hashlib.sha256(stock).hexdigest() != entry["sha256"]:
        _fail(where, f"{entry['path']} does not match its sha256 (fail-closed refusal)")
    out = bytearray(stock)
    for idx, cell in enumerate(entry["cells"]):
        size = ep.DATA_TYPES[cell["type"]][0]
        end = int(cell["offset"]) + size * int(cell["count"])
        if end > len(stock):
            _fail(where, f"cell {idx} ends at byte {end}, past the end of {entry['path']} (fail-closed refusal)")
        site = dict(cell, id=f"{entry['id']}.cells[{idx}]")
        for at in range(int(cell["offset"]), end, size):
            out[at:at + size] = plan_data_value(site, stock[at:at + size], rate)
    return bytes(out)


def package_symbols(data: Mapping[str, Any], symbols: Mapping[str, int]) -> dict[str, int]:
    """The names a private package resolves with: ``symbols`` and its own inline ``site_map``.
    A name the two place at different addresses refuses the package."""
    inline = {name: int(address, 16) for name, address in data.get("site_map", {}).items()}
    differing = sorted(name for name, address in inline.items()
                       if name in symbols and int(symbols[name]) & 0xFFFFFFFF != address)
    if differing:
        _fail("site_map", f"the package's site_map and the symbol map give {differing} different addresses")
    return {**symbols, **inline}


# --- the planner epoch -----------------------------------------------------------------------

#: A synthetic corpus of (site, word) pairs that covers every plan kind. Its digest at R = 2, 3
#: and 4 is pinned with TIMING_PACKAGE_EPOCH in the tests: a change to any plan fails the pin
#: until the epoch is bumped. The planner module's bytes are in no AOT key, so this is what
#: enforces the bump.
PLAN_CORPUS: tuple[tuple[dict[str, Any], int], ...] = (
    ({"id": "W", "transform": "wait_interval"}, 0x2C420000),                       # sltiu v0, v0, k
    ({"id": "C1", "transform": "count", "bound": "first_at"}, 0x2862002D),         # slti v0, v1, 45
    ({"id": "C2", "transform": "count", "bound": "after"}, 0x2862002D),
    ({"id": "C3", "transform": "count"}, 0x2484FFFF),                             # addiu a0, a0, -1
    ({"id": "C4", "transform": "count", "bound": "after"}, 0x8C850010),           # lw a1, 16(a0)
    ({"id": "C5", "transform": "count", "bound": "first_at"}, 0xC4820008),        # lwc1 f2, 8(a0)
    ({"id": "S1", "transform": "step"}, 0x3C013FC0),                              # lui at, 0x3fc0 (1.5)
    ({"id": "S2", "transform": "step"}, 0x2484000C),                              # addiu a0, a0, 12
    ({"id": "S3", "transform": "step", "split": True}, 0x24840002),       # addiu a0, a0, 2
    ({"id": "S4", "transform": "step"}, 0xC4820008),
    ({"id": "D1", "transform": "decay"}, 0x3C013E80),                             # lui at, 0x3e80 (0.25)
    ({"id": "D2", "transform": "retention"}, 0x3C013F40),                         # lui at, 0x3f40 (0.75)
    ({"id": "D3", "transform": "retention"}, 0xC4820008),
    ({"id": "P1", "transform": "probability"}, 0x2862000C),                       # slti v0, v1, 12
    ({"id": "P2", "transform": "probability_once"}, 0x3C013E00),  # lui at, 0x3e00 (0.125)
    ({"id": "G1", "transform": "gate"}, 0x0C000100),                              # jal
    ({"id": "G2", "transform": "gate", "gate_phase": 1}, 0x0C000100),
    ({"id": "G3", "transform": "gate", "runs_on_press": True, "press_flag_offset": 4}, 0x0C000100),
)


def plan_corpus_digest() -> str:
    """The SHA-256 of the corpus plans at R = 2, 3 and 4 (the epoch pin's input)."""
    plans = []
    for rate in (2, 3, 4):
        for site, word in PLAN_CORPUS:
            if site["transform"] == "wait_interval":
                word |= rate  # the wait's immediate is the stock interval itself
            plans.append([rate, site["id"], plan_word(site, word, rate)])
    blob = json.dumps(plans, sort_keys=True, separators=(",", ":")).encode()
    return hashlib.sha256(blob).hexdigest()


# --- the author's commands -------------------------------------------------------------------

@dataclasses.dataclass
class Executable:
    """What the commands read of one executable, at the address the build loads it."""

    sha256: str
    elf: Any
    symbols: dict[str, int]
    stubs: dict[int, tuple[str, int]]
    read_words: Any
    read_data: Any


def _hex(text: str) -> int:
    return int(text, 16)


def load_executable(path: Path, base: int | None) -> Executable:
    from analyze import Elf  # noqa: PLC0415 - only the commands read an executable
    from imports import parse_imports  # noqa: PLC0415

    raw = ep._read_executable_bytes(path)
    if base is None and len(raw) >= 18 and struct.unpack_from("<H", raw, 16)[0] != 2:
        raise ep.EnhancementPackageError(
            f"{path.name} can be loaded at any address: give --base, the address the build loads it at "
            "(08804000 for most games), so that the package's addresses match the build's")
    try:
        elf = Elf(raw, base=base)
        # As codegen's primary_import_map: a fixed image with no module information imports nothing.
        stubs = {} if elf.reloc is None and elf.sec(".rodata.sceModuleInfo") is None else parse_imports(elf)
    except ValueError as exc:
        raise ep.EnhancementPackageError(f"cannot read executable {path.name}: {exc}") from exc
    read_words, read_data = ep.elf_readers(elf)
    return Executable(hashlib.sha256(raw).hexdigest(), elf, ep.extract_elf_func_symbols(elf), stubs,
                      read_words, read_data)


def _resolve_for_author(package: Mapping[str, Any], path: Path, exe: Executable, data_root: Path | None,
                        problems: list[str] | None) -> dict[str, Any]:
    """resolve_package as a build calls it, except that a build also knows every function entry."""
    data, symbols = _author_view(package, path, exe, data_root)
    plan = resolve_package(data, executable_sha256=exe.sha256, symbol_to_addr=symbols, read_words_fn=exe.read_words,
                           imports=import_names(exe.stubs), read_data_fn=exe.read_data,
                           read_const_fn=ep.elf_constant_reader(exe.elf), problems=problems)
    files = plan["version_1"] or data
    for entry in files.get("data_files", ()):
        try:
            if data_root is None:
                _fail(f"data_files({entry['id']})", "give --data-root, the title's extracted files")
            stock = ep.find_data_file(entry, data_root)
            if plan["delegated"]:
                ep.transform_data_file(entry, stock)
            elif entry["format"] == "binary":
                rescale_binary_file(entry, stock, plan["rate"])
        except ep.EnhancementPackageError as exc:
            if problems is None:
                raise
            problems.append(str(exc))
    return plan


def _author_view(package: Mapping[str, Any], path: Path, exe: Executable,
                 data_root: Path | None) -> tuple[Mapping[str, Any], dict[str, int]]:
    """The declaration with plain digests, and the names its sites resolve with."""
    if ep.is_published_package(package):
        resolved: tuple[dict[str, Any], dict[str, int]] = ep.resolve_published_package(
            package, executable=exe.elf.data, read_words_fn=exe.read_words, read_data_fn=exe.read_data,
            data_root=data_root)
        return resolved
    symbols = dict(exe.symbols)
    sidecar = path.with_suffix(".symbols.json")
    if sidecar.is_file():
        symbols.update(ep.load_symbol_map(sidecar))
    return package, package_symbols(package, symbols)


_LOADED = "the loaded value"


def describe_rewrite(rewrite: Mapping[str, Any], stock_word: int, rate: int) -> str:
    """One rewrite in words, for the check command."""
    kind: str = rewrite["kind"]
    if kind == "word":
        old, new = stock_word & 0xFFFF, rewrite["word"] & 0xFFFF
        if stock_word >> 26 == 0x0F:
            return f"upper half 0x{old:04x} becomes 0x{new:04x}"
        if stock_word >> 26 == 0:
            return f"shift {(stock_word >> 6) & 31} becomes {(rewrite['word'] >> 6) & 31}"
        if stock_word >> 26 in (0x0C, 0x0D):
            return f"0x{old:04x} becomes 0x{new:04x}"
        return f"{ep._sx16(old)} becomes {ep._sx16(new)}"
    if kind == "set_gpr":
        return f"float {_f32_double((stock_word & 0xFFFF) << 16):g} becomes {_f32_double(rewrite['value']):g}"
    if kind == "gate":
        text = f"runs on 1 update in {rewrite.get('period', 2)}"
        if rewrite.get("phase"):
            text += f", phase {rewrite['phase']}"
        return text + (", and on a button press" if rewrite.get("press") else "")
    if kind == "split":
        return "adds " + ", ".join(str(ep._sx16(word & 0xFFFF)) for word in rewrite["words"]) + " in turn"
    if kind.startswith("scale_") and "add" in rewrite:
        return f"{_LOADED} times {rewrite['factor']}" + (f" plus {rewrite['add']}" if rewrite["add"] else "")
    if kind in ("div_f_reg", "div_v_reg"):
        return f"{_LOADED} divided by {rewrite['divisor']}"
    if kind == "div_f_addend":
        return f"the added value divided by {rewrite['divisor']}"
    if kind in ("map_f_reg", "map_v_reg"):
        return f"{rewrite['map']} spread over {rate} updates"
    return kind.replace("_", " ")


def _check_main(args: argparse.Namespace) -> int:
    package = ep.load_package(args.package)
    ep.validate_package(copy.deepcopy(package))
    if package["schema_version"] != SCHEMA_VERSION:
        raise ep.EnhancementPackageError("this command checks schema_version 2 packages; a build checks a "
                                         "schema_version 1 package against its executable")
    exe = load_executable(args.elf, args.base)
    problems: list[str] = []
    plan = _resolve_for_author(package, args.package, exe, args.data_root, problems)
    for addr, site in sorted(plan["sites"].items()):
        print(f"  {site['id']}: {site['transform']} at {site['function']}+0x{addr - site['fn_addr']:x}: "
              f"{describe_rewrite(site['rewrite'], site['stock_words'][0], plan['rate'])}")
    for data_site in plan["data_sites"]:
        print(f"  {data_site['id']}: {len(data_site['data'])} bytes of data rescaled")
    for problem in problems:
        print(f"  PROBLEM {problem}", file=sys.stderr)
    if problems:
        print(f"check: FAIL: {len(problems)} problem(s) in {args.package.name}", file=sys.stderr)
        return 1
    if plan["boundary"] is None:
        print("  no update boundary: nothing in this package may run on some updates only")
    print(f"check: OK: {args.package.name}: {60 / plan['rate']:g} updates a second become 60, "
          f"{len(plan['sites'])} rewritten word(s), {len(plan['data_sites'])} data site(s)")
    return 0


_AT_RE = re.compile(r"([A-Za-z_][A-Za-z0-9_]*)(?:\+(0[xX][0-9A-Fa-f]+|[0-9]+))?\Z")


def _write_package(path: Path, package: Mapping[str, Any]) -> None:
    """Replace the file in one step, so a stopped write never leaves half a package."""
    temporary = path.with_name(path.name + ".tmp")
    temporary.write_text(json.dumps(package, indent=2) + "\n", encoding="utf-8", newline="\n")
    os.replace(temporary, path)


def _add_main(args: argparse.Namespace) -> int:
    package = ep.load_package(args.package)
    if ep.is_published_package(package):
        raise ep.EnhancementPackageError("a published package is not edited: add the site to the private package "
                                         "and publish that again")
    validated = check_core_package(package)
    match = _AT_RE.match(args.at)
    if match is None:
        raise ep.EnhancementPackageError(f"--at takes NAME+OFFSET, for example unit_move+0x20, got {args.at!r}")
    name, offset = match.group(1), int(match.group(2) or "0", 0)
    exe = load_executable(args.elf, args.base)
    if exe.sha256 != validated["executable_sha256"]:
        _fail("executable_sha256", f"{args.elf.name} is not the executable this package is for")
    if args.address is not None:
        package.setdefault("site_map", {})[name] = f"0x{args.address:08x}"
    _, symbols = _author_view(package, args.package, exe, None)
    if name not in symbols:
        raise ep.EnhancementPackageError(f"no symbol map names {name!r}: give --address, where it starts")
    start = symbols[name] + offset
    site: dict[str, Any] = {"id": args.id}
    if args.type is not None:
        stock = exe.read_data(start, ep.DATA_TYPES[args.type][0] * args.count)
        if stock is None:
            raise ep.EnhancementPackageError(f"{args.at} is not {args.count} {args.type} value(s) of initialised data")
        site.update(symbol=name, offset=offset, type=args.type, count=args.count,
                    stock_digest=hashlib.sha256(stock).hexdigest())
        key = "data_sites"
    else:
        words = exe.read_words(start, args.words)
        if words is None:
            raise ep.EnhancementPackageError(f"{args.at} is not code of {args.elf.name}")
        site.update(function=name, insn_offset=offset, stock_digest=ep.compute_stock_words_digest(words))
        if args.words != 1:
            site["word_count"] = args.words
        key = "sites"
    site["transform"] = args.transform
    for field in ("bound", "field_type", "gate_phase", "split", "runs_on_press", "press_flag_offset", "note"):
        value = getattr(args, field)
        if value is not None and value is not False:
            site[field] = value
    package.setdefault(key, []).append(site)
    ep.validate_package(copy.deepcopy(package))
    # Plan the new site by itself: a problem of an older site is the check command's to report.
    alone = {field: value for field, value in package.items() if field not in ("data_files", "ace_parts", "data_sites")}
    alone.update({"sites": [], key: [site]})
    plan = _resolve_for_author(alone, args.package, exe, None, None)
    _write_package(args.package, package)
    for entry in plan["sites"].values():
        print(f"add: {args.id}: {describe_rewrite(entry['rewrite'], entry['stock_words'][0], plan['rate'])}")
    print(f"add: wrote {args.id} to {args.package.name}")
    return 0


def draft_package(words: Mapping[int, int], imports: Mapping[int, int], *, function_starts: Sequence[int] = (),
                  package_id: str, title_id: str, executable_sha256: str, game_version: str,
                  interval: int | None = None) -> tuple[dict[str, Any], list[str]]:
    """A version-2 package with an executable's frame-pacing waits, for any stock interval, and
    what the author should look at. It holds none of the title's own frame-counted constants."""
    draft = ep.draft_timing_package(words, imports, function_starts=function_starts,
                                    stock_intervals=range(2, STOCK_INTERVAL_MAX + 1))
    review = [f"{wait['api']} called at 0x{wait['call']:08x}: no transform rewrites this wait"
              for wait in draft["unexplained_waits"]]
    pacing = draft["pacing_sites"]
    # A counter no VBLANK handler counts is more likely something else, unless nothing better is there.
    sure = [site for site in pacing if site["kind"] != "vblank_counter_poll" or site["handler_registered"]]
    if sure:
        review += [f"compare with {site['stock_interval']} at 0x{site['address']:08x}: its counter is not counted "
                   "by a VBLANK handler, so it is left out" for site in pacing if site not in sure]
        pacing = sure
    found = sorted({site["stock_interval"] for site in pacing})
    if not found:
        raise ep.EnhancementPackageError("No frame-pacing wait was recognised; nothing to draft.")
    if interval is None:
        if len(found) != 1:
            raise ep.EnhancementPackageError(
                f"waits of {', '.join(map(str, found))} VBLANKs were found: choose the one the game's logic runs at "
                "with --stock-interval")
        interval = found[0]
    chosen = [site for site in pacing if site["stock_interval"] == interval]
    if not chosen:
        raise ep.EnhancementPackageError(f"no wait of {interval} VBLANKs was found, only of "
                                         f"{', '.join(map(str, found))}")
    review += [f"wait of {site['stock_interval']} VBLANKs at 0x{site['address']:08x} is left out"
               for site in pacing if site not in chosen]
    site_map: dict[str, str] = {}

    def name(fn: int) -> str:
        label = f"draft_fn_{fn:08x}"
        site_map[label] = f"0x{fn:08x}"
        return label

    logic_interval: dict[str, Any] = {"id": "game", "stock_interval": interval}
    package: dict[str, Any] = {
        "schema_version": SCHEMA_VERSION, "id": package_id, "display_name": "60 FPS game logic (draft)",
        "version": "0.1.0", "experimental": True, "category": "timing_frame_presentation",
        "target_title_id": title_id, "capabilities": [ep.V2_CAPABILITY], "game_version": game_version,
        "executable_sha256": executable_sha256,
        "logic": {"target_interval": TARGET_INTERVAL, "intervals": [logic_interval]},
        "rng_policy": {"mode": "rescale_probability",
                       "reason": "Draft: confirm against the title's per-update random rolls before use."},
        "site_map": site_map,
        "sites": [{"id": f"pacing_{i}", "function": name(site["function"]), "insn_offset": site["insn_offset"],
                   "stock_digest": ep.compute_stock_words_digest([words[site["address"]]]),
                   "transform": "wait_interval", "note": "Frame pacing wait."}
                  for i, site in enumerate(chosen, 1)],
    }
    waits = {site["function"] for site in chosen}
    callers = [cand["function"] for cand in draft["boundary_candidates"]
               if cand["function"] not in waits
               and any(ep._jal_target(call, words[call]) in waits for call in cand["calls"])]
    if len(callers) == 1 and callers[0] in words and not _is_control(words[callers[0]], callers[0]):
        logic_interval["boundary"] = {"function": name(callers[0]), "insn_offset": 0,
                                      "stock_digest": ep.compute_stock_words_digest([words[callers[0]]])}
        review.append(f"boundary 0x{callers[0]:08x}: confirm that this function runs once per logic update")
    else:
        review.append("boundary not chosen: the wait is called from "
                      + (", ".join(f"0x{fn:08x}" for fn in callers) or "no direct call")
                      + "; declare where one logic update begins before adding a gate")
    ep.validate_package(copy.deepcopy(package))
    return package, review


def _draft_main(args: argparse.Namespace) -> int:
    from analyze import exec_ranges  # noqa: PLC0415

    if args.out.exists():
        raise ep.EnhancementPackageError(f"{args.out.name} already exists; a draft never replaces a package")
    exe = load_executable(args.elf, args.base)
    words: dict[int, int] = {}
    for lo, hi in exec_ranges(exe.elf):
        raw = exe.elf.read_at_vaddr(lo, hi - lo)
        if raw is not None:
            words.update((lo + off, int.from_bytes(raw[off:off + 4], "little")) for off in range(0, len(raw) - 3, 4))
    package, review = draft_package(
        words, {addr: nid for addr, (_library, nid) in exe.stubs.items()}, function_starts=sorted(exe.symbols.values()),
        package_id=args.id, title_id=args.title_id, executable_sha256=exe.sha256, game_version=args.game_version,
        interval=args.stock_interval)
    _write_package(args.out, package)
    for line in review:
        print(f"review: {line}")
    interval = stock_interval(package)
    print(f"draft: wrote {args.out.name}: {60 / interval:g} updates a second (one per {interval} VBLANKs), "
          f"{len(package['sites'])} pacing site(s)")
    return 0


def _rates_main(args: argparse.Namespace, rest: Sequence[str]) -> int:
    """Section 9.7's comparison with the stock rate the package declares."""
    package = ep.validate_package(ep.load_package(args.package))
    if package["category"] != "timing_frame_presentation":
        _fail("category", "this is not a frame-rate package")
    rate = stock_interval(check_core_package(package)) if package["schema_version"] == SCHEMA_VERSION else 2
    result: int = ep.main(["--compare-rates", str(args.stock_csv), str(args.enhanced_csv),
                           f"--stock-hz={60 / rate!r}", "--enhanced-hz=60", *rest])
    return result


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Draft, extend and check a 60 FPS logic package for any stock rate.")
    commands = parser.add_subparsers(dest="command", required=True)

    def executable_options(command: argparse.ArgumentParser) -> None:
        command.add_argument("--base", type=_hex, metavar="HEX", help="The address the build loads the executable at.")

    draft = commands.add_parser("draft", help="Start a package from the frame-pacing wait of an executable.")
    draft.add_argument("elf", type=Path, help="The decrypted executable.")
    executable_options(draft)
    draft.add_argument("--title-id", required=True, help="The library title_id the package targets.")
    draft.add_argument("--out", type=Path, required=True, help="The package to write.")
    draft.add_argument("--id", default="draft-60hz", help="Package id (default draft-60hz).")
    draft.add_argument("--game-version", default="1.00", help="Game version (default 1.00).")
    draft.add_argument("--stock-interval", type=int, choices=range(2, STOCK_INTERVAL_MAX + 1),
                       help="VBLANKs per logic update, when the executable has waits of several lengths.")

    add = commands.add_parser("add", help="Add one site to a private package; it is planned before it is written.")
    add.add_argument("package", type=Path)
    add.add_argument("--elf", type=Path, required=True, help="The decrypted executable.")
    executable_options(add)
    add.add_argument("--id", required=True, help="The new site's id.")
    add.add_argument("--at", required=True, metavar="NAME+OFFSET", help="Where the site is.")
    add.add_argument("--address", type=_hex, metavar="HEX", help="Where NAME starts, when no symbol map names it yet.")
    add.add_argument("--transform", required=True, choices=SITE_TRANSFORMS)
    add.add_argument("--words", type=int, default=1, choices=(1, 2), help="2 for a lui/ori float pair.")
    add.add_argument("--type", choices=sorted(ep.DATA_TYPES), help="Add a data site of this element type.")
    add.add_argument("--count", type=int, default=1, help="Elements of a data site.")
    add.add_argument("--bound", choices=COUNT_BOUNDS)
    add.add_argument("--field-type", choices=sorted(FIELD_TYPES))
    add.add_argument("--gate-phase", type=int)
    add.add_argument("--split", action="store_true")
    add.add_argument("--runs-on-press", action="store_true")
    add.add_argument("--press-flag-offset", type=int)
    add.add_argument("--note")

    check = commands.add_parser("check", help="Check every site of a package against the executable.")
    check.add_argument("package", type=Path)
    check.add_argument("--elf", type=Path, required=True, help="The decrypted executable.")
    executable_options(check)
    check.add_argument("--data-root", type=Path, help="The title's extracted files, for data_files.")

    rates = commands.add_parser("rates", help="Compare a stock and an enhanced run at the package's own stock rate.",
                                epilog="Further options are those of enhancement_package.py --compare-rates, "
                                       "such as --event and --phase.")
    rates.add_argument("package", type=Path)
    rates.add_argument("stock_csv", type=Path)
    rates.add_argument("enhanced_csv", type=Path)

    args, rest = parser.parse_known_args(argv)
    if rest and args.command != "rates":
        parser.error(f"unrecognized arguments: {' '.join(rest)}")
    try:
        if args.command == "rates":
            return _rates_main(args, rest)
        return {"draft": _draft_main, "add": _add_main, "check": _check_main}[args.command](args)
    except ep.EnhancementPackageError as exc:
        print(f"{args.command}: FAIL: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
