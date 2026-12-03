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

This module imports the CI-protected ``enhancement_package``; that module never imports this
one. The version-2 validator and its published form belong to the format pull request
(stage 1); until it lands, ``check_core_package`` checks only the fields this core reads, and a
published version-2 package is refused.
"""

from __future__ import annotations

from collections.abc import Callable, Mapping, Sequence
from fractions import Fraction
import hashlib
import json
import math
import struct
from typing import Any, NoReturn

import enhancement_package as ep

#: The planner epoch of natively planned (not delegated) version-2 plans. Bump it whenever a
#: plan this module produces changes; the tests pin it together with PLAN_CORPUS_DIGEST.
TIMING_PACKAGE_EPOCH = "aot-enhancement-package-v2"

SCHEMA_VERSION = 2
TARGET_INTERVAL = 1
STOCK_INTERVAL_MIN = 1   # only beside another interval (stage 9); alone it is refused
STOCK_INTERVAL_MAX = 8
NOTE_MAX = 160

SITE_TRANSFORMS = ("wait_interval", "count", "step", "decay", "retention", "probability", "gate")
DATA_TRANSFORMS = ("count", "step", "decay", "retention", "probability")
COUNT_BOUNDS = ("first_at", "after")
PROBABILITY_MODELS = ("expected_rate", "one_shot")
RNG_MODES = ("rescale_probability", "unmodified")

#: Inclusive ranges of the integer fields a scaled count may be stored in.
FIELD_TYPES = {
    "u8": (0, 0xFF), "s8": (-0x80, 0x7F), "u16": (0, 0xFFFF), "s16": (-0x8000, 0x7FFF),
    "u32": (0, 0xFFFFFFFF), "s32": (-0x80000000, 0x7FFFFFFF),
}

SITE_KEYS = frozenset({
    "id", "function", "insn_offset", "word_count", "stock_digest", "transform", "note",
    "bound", "field_type", "phase", "model", "integer_split",
})
DATA_SITE_KEYS = frozenset({
    "id", "symbol", "offset", "type", "count", "stock_digest", "transform", "note", "bound", "model",
})
INTERVAL_KEYS = frozenset({"id", "stock_interval", "boundary", "note"})
BOUNDARY_KEYS = frozenset({"function", "insn_offset", "stock_digest"})

#: Which site keys each transform may carry beyond the common ones.
_TRANSFORM_EXTRAS = {
    "wait_interval": frozenset(),
    "count": frozenset({"bound", "field_type", "phase"}),
    "step": frozenset({"phase", "integer_split"}),
    "decay": frozenset(),
    "retention": frozenset(),
    "probability": frozenset({"model"}),
    "gate": frozenset({"phase"}),
}
_COMMON_SITE_KEYS = frozenset({"id", "function", "insn_offset", "word_count", "stock_digest", "transform", "note"})

#: Version-1 transform of each version-2 form at R = 2 (``None``: decided per site).
V1_FORMS = {
    "wait_interval": "vblank_wait_2_to_1",
    "count": "count_x2",
    "step": "step_x0.5",
    "decay": "decay_k_to_1-sqrt(1-k)",
    "retention": "retention_m_to_sqrt(m)",
    "probability": "probability_per_update_x0.5",
    "gate": "gate_30hz",
}

#: Import calls a gate may never skip: they read or drive a clock, the display or audio.
GATE_REFUSED_IMPORT_PREFIXES = (
    "sceRtc", "sceKernelGetSystemTime", "sceKernelLibcTime", "sceKernelLibcClock",
    "sceKernelLibcGettimeofday", "sceDisplay", "sceAudio", "sceSas",
)

#: Every refusal by name. A test refers to each by its name.
REFUSALS = frozenset({
    "schema_version",          # not a version-2 declaration
    "published_v2",            # a published version-2 package: the format pull request reads it
    "unknown_key",             # a key the core does not define, or one its transform does not take
    "logic",                   # the logic block is missing or malformed
    "target_interval",         # the target is not one update per VBLANK
    "several_intervals",       # more than one interval: stage 9
    "stock_interval_range",    # k outside 2..8 for a single interval
    "note_length",             # a note longer than NOTE_MAX characters or not a string
    "transform",               # a transform name the core does not define
    "rng_mode",                # an rng_policy mode with no general form
    "probability_unmodified",  # a probability site under rng_policy unmodified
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
    "word_count",              # a site of other than one word or one lui/ori pair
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


def float_image(transform: str, bits: int, rate: int, where: str, *,
                bound: str | None = None, model: str = "expected_rate") -> int:
    """The image of a float32 constant under a scalar transform, rounded once to float32."""
    if transform in ("decay", "retention"):
        return root_image(transform, bits, rate, where)
    if transform == "probability" and model == "one_shot":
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
    phase = site.get("phase", 0)
    if not isinstance(phase, int) or isinstance(phase, bool) or not 0 <= phase < rate:
        refuse("phase_range", where, f"phase {phase!r} is outside 0..{rate - 1}")
    return {"kind": "gate", "period": rate, "phase": phase}


def _jal_target(pc: int, w: int) -> int:
    return ((pc + 4) & 0xF0000000) | ((w & 0x03FFFFFF) << 2)


def _lui_image(site: Mapping[str, Any], w: int, rate: int, where: str) -> dict[str, Any]:
    """The image of a lone ``lui rt, hi`` float: its immediate when the image's low half is zero,
    else the whole register set from generated C (the resolver checks no ori completes it)."""
    rt = (w >> 16) & 0x1F
    if (w >> 21) & 0x1F or rt == 0:
        refuse("instruction_class", where, "a float lui writes a register other than $zero")
    bits = float_image(site["transform"], (w & 0xFFFF) << 16, rate, where,
                       bound=site.get("bound"), model=site.get("model", "expected_rate"))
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
                        (of ``period``);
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
    is_jalr = op == 0x00 and fn == 0x09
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
        if is_jal or is_jalr or accumulating_imm or accumulating_reg or accumulating_f:
            return _gate(rate, site, where)
        refuse("instruction_class", where, "a gate takes a call or an accumulating update")

    if tf in ("decay", "retention") or (tf == "probability" and site.get("model") == "one_shot"):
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
        if tf == "probability" and op in _IMM_ARITH_OPS:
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
            if site.get("integer_split"):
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
    bits = float_image(tf, _pair_value_bits(where, w0, w1), rate, where,
                       bound=site.get("bound"), model=site.get("model", "expected_rate"))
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
        out = float_image(tf, bits, rate, where, bound=site.get("bound"), model=site.get("model", "expected_rate"))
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
    if tf == "probability" and site.get("model", "expected_rate") == "expected_rate":
        if value % rate:
            refuse("probability_not_divisible", where, f"{dtype} {value} has no exact quotient by {rate}")
        return struct.pack(fmt, value // rate)
    refuse("data_type", where, f"{tf} needs an f32 element, not {dtype}")


# --- the declaration fields the core reads ----------------------------------------------------

def _check_keys(obj: Any, allowed: frozenset[str], required: Sequence[str], where: str) -> None:
    if not isinstance(obj, dict):
        refuse("unknown_key", where, "must be an object")
    unknown = sorted(set(obj) - allowed)
    if unknown:
        refuse("unknown_key", where, f"unknown keys {unknown}")
    missing = [k for k in required if k not in obj]
    if missing:
        refuse("unknown_key", where, f"missing keys {missing}")


def _check_note(obj: Mapping[str, Any], where: str) -> None:
    note = obj.get("note")
    if note is not None and (not isinstance(note, str) or len(note) > NOTE_MAX):
        refuse("note_length", f"{where}.note", f"a note is a string of at most {NOTE_MAX} characters")


def stock_interval(data: Mapping[str, Any]) -> int:
    """The one interval's ``k`` of a checked core declaration."""
    return int(data["logic"]["intervals"][0]["stock_interval"])


def check_core_package(data: Any) -> dict[str, Any]:
    """Check the fields of a version-2 declaration that this core reads, fail-closed by name.

    This is not the version-2 validator (the format pull request, stage 1): root fields the
    core does not read (id, names, capabilities, description) are left to it.
    """
    if not isinstance(data, dict):
        refuse("schema_version", "$", "a package is an object")
    if "published_package" in data:
        refuse("published_v2", "$", "a published version-2 package is read by the format pull request's resolver")
    if data.get("schema_version") != SCHEMA_VERSION or isinstance(data.get("schema_version"), bool):
        refuse("schema_version", "schema_version", f"the core reads schema_version {SCHEMA_VERSION}")
    logic = data.get("logic")
    if not isinstance(logic, dict) or not isinstance(logic.get("intervals"), list) or not logic["intervals"]:
        refuse("logic", "logic", "logic declares target_interval and a list of intervals")
    _check_keys(logic, frozenset({"target_interval", "intervals"}), ("target_interval", "intervals"), "logic")
    if logic["target_interval"] != TARGET_INTERVAL or isinstance(logic["target_interval"], bool):
        refuse("target_interval", "logic.target_interval", "the target is one update per VBLANK (1)")
    if len(logic["intervals"]) != 1:
        refuse("several_intervals", "logic.intervals", "several intervals need the selector (a later stage)")
    interval = logic["intervals"][0]
    _check_keys(interval, INTERVAL_KEYS, ("id", "stock_interval", "boundary"), "logic.intervals[0]")
    _check_note(interval, "logic.intervals[0]")
    k = interval["stock_interval"]
    if not isinstance(k, int) or isinstance(k, bool) or not 2 <= k <= STOCK_INTERVAL_MAX:
        refuse("stock_interval_range", "logic.intervals[0].stock_interval",
               f"a single interval's stock_interval is 2..{STOCK_INTERVAL_MAX} (1 only beside another interval)")
    _check_keys(interval["boundary"], BOUNDARY_KEYS, tuple(sorted(BOUNDARY_KEYS)), "logic.intervals[0].boundary")
    policy = data.get("rng_policy")
    if not isinstance(policy, dict) or policy.get("mode") not in RNG_MODES:
        refuse("rng_mode", "rng_policy.mode", f"version 2 takes an rng_policy mode of {list(RNG_MODES)}")
    unmodified = policy["mode"] == "unmodified"
    seen: set[str] = set()
    for idx, site in enumerate(data.get("sites", ())):
        where = f"sites[{idx}]"
        _check_keys(site, SITE_KEYS, ("id", "function", "insn_offset", "stock_digest", "transform"), where)
        tf = site["transform"]
        if tf not in SITE_TRANSFORMS:
            refuse("transform", f"{where}.transform", f"unknown version-2 transform {tf!r}")
        extra = sorted(set(site) - _COMMON_SITE_KEYS - _TRANSFORM_EXTRAS[tf])
        if extra:
            refuse("unknown_key", where, f"transform {tf} takes no {extra}")
        _check_site_fields(site, where, unmodified)
        if site["id"] in seen:
            refuse("unknown_key", where, f"duplicate site id {site['id']!r}")
        seen.add(site["id"])
    for idx, site in enumerate(data.get("data_sites", ())):
        where = f"data_sites[{idx}]"
        _check_keys(site, DATA_SITE_KEYS, ("id", "symbol", "offset", "type", "count", "stock_digest", "transform"),
                    where)
        if site["transform"] not in DATA_TRANSFORMS:
            refuse("transform", f"{where}.transform", f"unknown version-2 data transform {site['transform']!r}")
        if site["type"] not in ep.DATA_TYPES:
            refuse("data_type", f"{where}.type", f"unknown element type {site['type']!r}")
        if "bound" in site and site["transform"] != "count":
            refuse("unknown_key", where, "only a count takes bound")
        if "model" in site and site["transform"] != "probability":
            refuse("unknown_key", where, "only a probability takes model")
        _check_site_fields(site, where, unmodified)
        if site["id"] in seen:
            refuse("unknown_key", where, f"duplicate site id {site['id']!r}")
        seen.add(site["id"])
    return data


def _check_site_fields(site: Mapping[str, Any], where: str, unmodified: bool) -> None:
    _check_note(site, where)
    if "bound" in site and site["bound"] not in COUNT_BOUNDS:
        refuse("unknown_key", f"{where}.bound", f"bound is one of {list(COUNT_BOUNDS)}")
    if "field_type" in site and site["field_type"] not in FIELD_TYPES:
        refuse("unknown_key", f"{where}.field_type", f"field_type is one of {sorted(FIELD_TYPES)}")
    if "model" in site and site["model"] not in PROBABILITY_MODELS:
        refuse("unknown_key", f"{where}.model", f"model is one of {list(PROBABILITY_MODELS)}")
    if "integer_split" in site and not isinstance(site["integer_split"], bool):
        refuse("unknown_key", f"{where}.integer_split", "integer_split is true or false")
    if "word_count" in site and site["word_count"] not in (1, 2):
        refuse("word_count", f"{where}.word_count", "a site is one word or one lui/ori pair")
    if site["transform"] == "probability" and unmodified:
        refuse("probability_unmodified", where, "rng_policy unmodified leaves every probability as it is")


# --- the resolver and the R = 2 delegation ---------------------------------------------------

_V1_ROOT_KEYS = ep.ROOT_KEYS - {"update_boundary", "sites", "data_sites", "data_files", "ace_parts"}


def _has_v1_form(site: Mapping[str, Any]) -> bool:
    """Whether a version-2 site's declaration says what its version-1 form says at R = 2."""
    tf = site["transform"]
    if tf == "count" and site.get("bound") == "after":
        return False
    if tf == "gate" or tf in ("count", "step"):
        if site.get("phase", 0) != 0:
            return False
    if tf == "step" and site.get("integer_split"):
        return False
    if tf == "probability" and site.get("model", "expected_rate") != "expected_rate":
        return False
    return True


def version1_form(data: Mapping[str, Any]) -> dict[str, Any]:
    """The version-1 declaration a delegated R = 2 package is resolved as.

    Version-2-only keys (logic, notes, bound, field_type, model) are dropped, the one
    interval's boundary becomes update_boundary, and each transform takes its V1_FORMS name.
    """
    out: dict[str, Any] = {key: data[key] for key in sorted(data) if key in _V1_ROOT_KEYS}
    out["schema_version"] = ep.SUPPORTED_SCHEMA_VERSION
    out["update_boundary"] = dict(data["logic"]["intervals"][0]["boundary"])
    keep = ("id", "function", "insn_offset", "word_count", "stock_digest")
    out["sites"] = [dict({k: s[k] for k in keep if k in s}, transform=V1_FORMS[s["transform"]])
                    for s in data.get("sites", ())]
    if data.get("data_sites"):
        dkeep = ("id", "symbol", "offset", "type", "count", "stock_digest")
        out["data_sites"] = [dict({k: s[k] for k in dkeep}, transform=V1_FORMS[s["transform"]])
                             for s in data["data_sites"]]
    return out


def _v1_word_accepts(site: Mapping[str, Any], words: Sequence[int]) -> bool:
    """Whether today's planner has a rewrite for this site's words (its version-1 form exists)."""
    v1 = dict(site, transform=V1_FORMS[site["transform"]])
    try:
        if len(words) == 2:
            ep.plan_float_pair_rewrite(v1, words[0], words[1])
        else:
            ep.plan_site_rewrite(v1, words[0])
    except ep.EnhancementPackageError:
        return False
    return True


def resolve_package(
    data: Mapping[str, Any],
    *,
    executable_sha256: str,
    symbol_to_addr: Mapping[str, int],
    read_words_fn: Callable[[int, int], Sequence[int] | None],
    known_functions: Sequence[int] = (),
    imports: Mapping[int, str] | None = None,
    read_data_fn: Callable[[int, int], bytes | None] | None = None,
) -> dict[str, Any]:
    """Resolve a single-interval version-2 package against its executable, fail-closed.

    Every site is verified (executable digest, function, stock-word digest) and planned at
    ``R = k`` first, so every version-2 refusal applies whatever happens next. Then, when R is
    2 and every site has a version-1 form, the package is resolved by today's resolver
    (``enhancement_package.verify_and_resolve_sites``, its update boundary and data sites) and
    that result is returned unchanged: the same code by construction, with the version-1 epoch.
    Otherwise the native plans are returned with TIMING_PACKAGE_EPOCH.

    Returns ``{"epoch", "rate", "delegated", "boundary", "sites", "data_sites"}``; ``sites``
    maps each rewritten word's address to its entry as the version-1 resolver shapes it.
    """
    validated = check_core_package(dict(data))
    rate = stock_interval(validated)
    if executable_sha256.strip().lower() != validated.get("executable_sha256"):
        _fail("executable_sha256", "Executable SHA-256 mismatch (fail-closed refusal)")
    boundary = validated["logic"]["intervals"][0]["boundary"]
    shim = {"sites": [dict(s, word_count=s.get("word_count", 1)) for s in validated.get("sites", ())],
            "update_boundary": boundary}
    known_set = {int(a) for a in known_functions}
    cache: dict[str, int] = {}
    b_fn = ep._resolve_function_address(shim, boundary["function"], "logic.intervals[0].boundary",
                                        symbol_to_addr, read_words_fn, known_functions, cache)
    b_addr, b_words = ep._read_verified_words(boundary["function"], b_fn, int(boundary["insn_offset"]), 1,
                                              boundary["stock_digest"], "logic.intervals[0].boundary",
                                              read_words_fn, known_set)
    native: dict[int, dict[str, Any]] = {}
    delegable = rate == 2
    for idx, site in enumerate(validated.get("sites", ())):
        path = f"sites[{idx}]({site['id']})"
        count = int(site.get("word_count", 1))
        fn_addr = ep._resolve_function_address(shim, site["function"], path, symbol_to_addr, read_words_fn,
                                               known_functions, cache)
        site_addr, words = ep._read_verified_words(site["function"], fn_addr, int(site["insn_offset"]), count,
                                                   site["stock_digest"], path, read_words_fn, known_set)
        words = [int(w) & 0xFFFFFFFF for w in words]
        if count == 2:
            rewrites = plan_float_pair(site, words[0], words[1], rate)
        else:
            rewrites = [plan_word(site, words[0], rate, pc=site_addr, imports=imports)]
            if rewrites[0]["kind"] == "set_gpr":
                following = read_words_fn(site_addr + 4, 1)
                reg = rewrites[0]["reg"]
                if following and ((following[0] >> 26) & 0x3F) == 0x0D and \
                        ((following[0] >> 21) & 0x1F) == reg and ((following[0] >> 16) & 0x1F) == reg:
                    refuse("lui_completed_by_ori", _site_where(site),
                           "the next ori completes this lui's float: declare word_count 2")
        if delegable and not (_has_v1_form(site) and _v1_word_accepts(site, words)):
            delegable = False
        for i, rewrite in enumerate(rewrites):
            addr = site_addr + 4 * i
            if addr in native:
                _fail(path, f"Duplicate resolved instruction address 0x{addr:08x} (fail-closed refusal)")
            entry = dict(site, fn_addr=fn_addr, site_addr=addr, stock_words=[words[i]], rewrite=rewrite)
            native[addr] = entry
    data_native = _resolve_data_sites(validated, rate, symbol_to_addr, read_data_fn)
    if delegable and any(not _has_v1_form(s) for s in validated.get("data_sites", ())):
        delegable = False
    if delegable:
        v1 = version1_form(validated)
        sites = ep.verify_and_resolve_sites(v1, executable_sha256=executable_sha256,
                                            symbol_to_addr=symbol_to_addr, read_words_fn=read_words_fn,
                                            known_functions=known_functions)
        v1_boundary = ep.verify_and_resolve_update_boundary(v1, symbol_to_addr=symbol_to_addr,
                                                            read_words_fn=read_words_fn,
                                                            known_functions=known_functions)
        data_sites: list[dict[str, Any]] = []
        if v1.get("data_sites"):
            if read_data_fn is None:
                _fail("data_sites", "data sites need the executable's data (fail-closed refusal)")
            data_sites = ep.verify_and_resolve_data_sites(v1, symbol_to_addr=symbol_to_addr,
                                                          read_data_fn=read_data_fn)
        return {"epoch": ep.AOT_ENHANCEMENT_PACKAGE_EPOCH, "rate": rate, "delegated": True,
                "boundary": v1_boundary, "sites": sites, "data_sites": data_sites}
    return {"epoch": TIMING_PACKAGE_EPOCH, "rate": rate, "delegated": False,
            "boundary": {"fn_addr": b_fn, "site_addr": b_addr, "stock_word": int(b_words[0]) & 0xFFFFFFFF},
            "sites": native, "data_sites": data_native}


def _resolve_data_sites(validated: Mapping[str, Any], rate: int, symbol_to_addr: Mapping[str, int],
                        read_data_fn: Callable[[int, int], bytes | None] | None) -> list[dict[str, Any]]:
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
        scaled = b"".join(plan_data_value(site, stock[i:i + size], rate) for i in range(0, length, size))
        out.append({"id": site["id"], "addr": addr, "stock": stock, "data": scaled})
    out.sort(key=lambda e: e["addr"])
    for a, b in zip(out, out[1:], strict=False):
        if a["addr"] + len(a["stock"]) > b["addr"]:
            _fail("data_sites", f"data sites {a['id']} and {b['id']} overlap (fail-closed refusal)")
    return out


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
    ({"id": "S3", "transform": "step", "integer_split": True}, 0x24840002),       # addiu a0, a0, 2
    ({"id": "S4", "transform": "step"}, 0xC4820008),
    ({"id": "D1", "transform": "decay"}, 0x3C013E80),                             # lui at, 0x3e80 (0.25)
    ({"id": "D2", "transform": "retention"}, 0x3C013F40),                         # lui at, 0x3f40 (0.75)
    ({"id": "D3", "transform": "retention"}, 0xC4820008),
    ({"id": "P1", "transform": "probability"}, 0x2862000C),                       # slti v0, v1, 12
    ({"id": "P2", "transform": "probability", "model": "one_shot"}, 0x3C013E00),  # lui at, 0x3e00 (0.125)
    ({"id": "G1", "transform": "gate"}, 0x0C000100),                              # jal
    ({"id": "G2", "transform": "gate", "phase": 1}, 0x0C000100),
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
