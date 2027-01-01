# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2025-2026 the psp-recomp authors
# Copyright (C) 2026 the Nakagawa Recomp authors
# Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
# Modified by Nakagawa Recomp contributors, 2026-08-10.
# See NOTICE.md for upstream lineage and modification provenance.

"""MIPS to C; consumes ``analyze.py``'s function boundaries and splits the output
into ``<g>_recomp_<n>.c`` chunks.

``main`` takes ``<elf> <out.c>`` (or ``--env-elf <out.c>``) and emits the translated
guest as a chain of generated translation units.  The chunk count follows the
discovered function count and ``--funcs-per-chunk``/``--target-chunk-bytes``; it is
never a fixed per-title constant.
"""

import argparse
import bisect
import contextlib
import dataclasses
import hashlib
import struct
import re
import os
import sys
from collections import Counter
from dataclasses import dataclass, field as dataclass_field
from io import BufferedReader, RawIOBase, TextIOWrapper
from typing import Any

# The packaged Windows embeddable interpreter can omit this script's directory
# from its fixed ``._pth`` search path. Restore it before importing local tools.
_TOOLS_DIRECTORY = os.path.dirname(os.path.abspath(__file__))
if _TOOLS_DIRECTORY not in sys.path:
    sys.path.insert(0, _TOOLS_DIRECTORY)

# Import the local analyzer
import build_profile
import code_capture
from analyze import (
    analyze, Elf, in_ranges, exec_ranges, import_stub_placement, resolve_extra_spans, span_index,
    canonical_cfg_gate, canonical_cfg_json, canonical_cfg_report,
    check_code_overlay, code_overlay_elf, code_overlay_layout, data_section_words,
    ends_in_padding, is_code_overlay, is_fixed_overlay, static_coverage, branch_kind,
    BRANCH_UNCOND, REGIMM_LINK_RT, is_cond_branch, is_jal_pc_read, leaves_named_code, merge_spans,
    reserved_encoding, seeds_in_analysis, spans_without, _gpr_writes,
)
from codegen_hst_stubs import HST_CUSTOM_STUBS
from host_stubs import HST_SIMPLE_STUBS
import codegen_llvm
import compat_overrides
import enhancement_package
import timing_package
import entry_frame_balance
import miss_seeds
from imports import ImportTableError, format_boundary
from lowering_plan import DCACHE_GPU_NOTICES


CPU_STATE_ABI_VERSION = 3
EMITTED_OWNERSHIP_SCHEMA_VERSION = 1


@dataclass
class CodegenOptions:
    """The command-line switches that change the C a run emits.

    ``_translate`` creates one instance for each invocation, turns options on from the command
    line, and passes it to emitters. The defaults reproduce the historical output byte for byte.
    Each field comment is the contract of its switch.
    """

    # LLE CPU mode (PR 2): when True, generated SYSCALL/BREAK raise guest
    # exceptions via sr_cpu_raise_exception instead of the default HLE path
    # (sr_raw_syscall/sr_break). Set by --lle-cpu; default False preserves
    # byte-for-byte HLE behavior. MFC0/MTC0/ERET have no prior HLE behavior
    # (they were untranslatable) and emit helper calls in both modes.
    lle_cpu: bool = False
    cheat_variant: bool = dataclass_field(default=False, kw_only=True)

    # The validated disc identity from the normal native package builder. An absent
    # option preserves existing codegen callers' original output.
    timing_run_identity: tuple[str, str] | None = dataclass_field(default=None, kw_only=True)

    # LLE import seam (PR 3): when True, generated import stubs route through
    # sr_import_call(s, nid, stub_pc) instead of calling sr_syscall(s, nid)
    # directly, so the stub honors the per-domain HLE/LLE selection in
    # src/rt/domain_mode.h. Set by --lle-import-seam; default False preserves
    # byte-for-byte HLE stubs. In HLE mode the seam tail-calls sr_syscall with
    # identical effects; the stub keys off s->flow_kind (the PR 2 pattern),
    # never off the seam return, because legitimate HLE errors are nonzero.
    lle_import_seam: bool = False

    # Entry splitting. A body normally owns every
    # instruction it reaches by a conditional branch, including another entry's code, so
    # each entry of a large branch-connected region translates its own copy of the region
    # (one title: 6,539 entries in a 1.33M-instruction region). A body whose walk would
    # exceed this many instructions instead stops at every other entry: a conditional
    # branch into one, taken or not taken, becomes a TAIL transfer to that entry's own
    # body (#855), as `j` and straight-line fall-through already are. Bodies within the
    # budget are byte-identical to the unsplit output. 0 splits every body; None never
    # splits. Set by --region-split-threshold=N|off.
    region_split_threshold: int | None = 32768

    # TD-27 stale-code detection (tools/codegen.py side of the SR_STALE_DETECT
    # gate). When True, codegen emits one compact (address, entry word, word
    # count, FNV-1a) record per translated primary-image function into
    # sr_register_all(), and routes the `cache` op through
    # sr_stale_note_cache_op() instead of the default no-op. Set by
    # --stale-detect; default False preserves byte-for-byte output. Only the
    # primary image is recorded: extra modules are translated at build time but
    # never copied into guest RAM, so their arena bytes cannot be compared
    # without false-firing on the first check.
    stale_detect: bool = False

    # SR_NAN_TRAP NaN/Inf origin diagnostic (issue #69). When True, every FPU and
    # VFPU result write in the generated C is followed by an SR_NAN_TRAP_* check
    # that names the first instructions whose result went non-finite from all-finite
    # operands (see the SR_NAN_TRAP block in src/rt/recomp.h). Set by --nan-trap;
    # default False emits no check statement at all, so the generated C -- and
    # therefore the object built from it -- is byte-identical to a pre-trap build.
    # The C half of the option (-DSR_NAN_TRAP) makes those checks live; without it
    # they expand to ((void)0) and neither half changes behaviour on its own.
    nan_trap: bool = False

    # Null-page guard (#363). True when the primary image starts inside the range the PSP
    # leaves unmapped, so a null base plus a field offset would reach its first bytes
    # instead of faulting. The generated header then defines SR_NULL_PAGE_GUARD, and those
    # accesses stop by name (src/rt/recomp.h): every scalar access form, and every bulk span
    # a body hands to memset/memmove or the native stubs, which forms its host pointer
    # through SR_HOST(SR_DATA_SPAN(a, n)). main() sets it from the image; any other image's
    # generated C is byte-identical.
    null_page_guard: bool = False

    # Local guest-register promotion (#284). When True, runs of simple instructions
    # keep the guest GPRs they touch in C locals (`_gpr<n>`) and write them back to
    # s->r[] before every label, control transfer, non-promoted instruction and the
    # end of the body, so no runtime helper, dispatcher or other body ever sees a
    # stale register file. Set by --promote-registers; default False leaves the
    # generated C byte-identical. RegisterPromotion below owns the rules.
    promote_registers: bool = False

    # Resume points for direct save states (#2172; "Resume at a PC" in docs/ARCHITECTURE.md).
    # When True, a callable body that keeps the ordinary frame contract can be entered again at
    # the yield it parked in or at the return of a direct call it made: its entry tests
    # sr_resume_request, its direct call sites record the body and its entry $sp on the call's
    # return boundary, and its yields record where it continues (state_resume_pass). Set by
    # --state-resume; default False leaves the generated C byte-identical.
    state_resume: bool = False

    # --static-verify: compile-time-predicted register assertions (see the SR_SV_CHECK block).
    static_verify: bool = False


#: First address the PSP maps, the scratchpad; SR_PSP_UNMAPPED_END in src/rt/recomp.h.
PSP_UNMAPPED_END = 0x00010000


@contextlib.contextmanager
def options_scope(**changes):
    """Create an isolated option object for in-process tests and helper callers."""
    options = CodegenOptions()
    for field, value in changes.items():
        if not hasattr(options, field):
            raise AttributeError(f"unknown codegen option {field!r}")
        setattr(options, field, value)
    yield options


def _options_for_call(options=None, *, lle_cpu=None, lle_import_seam=None):
    """Return an explicit option object, applying only legacy keyword overrides."""
    if options is None:
        options = CodegenOptions()
    if not isinstance(options, CodegenOptions):
        raise TypeError("options must be a CodegenOptions instance")
    changes = {}
    if lle_cpu is not None:
        changes["lle_cpu"] = lle_cpu
    if lle_import_seam is not None:
        changes["lle_import_seam"] = lle_import_seam
    return dataclasses.replace(options, **changes) if changes else options


# The collector of one promoted line while it is translated (R and wr read it).
_PROMO_LINE = None
# Totals over one codegen run, printed as CODEGEN_PROMOTION when promotion is on.
PROMOTION_STATS = {"functions": 0, "promoted": 0, "spans": 0, "loads": 0, "writebacks": 0,
                   "rejected": 0}

# Active AOT enhancement package sites (addr -> resolved site dict with its "rewrite").
# Empty (the default) keeps authentic emission byte-identical.
ENHANCEMENT_SITES: dict[int, dict] = {}
ENHANCEMENT_PKG_META: dict | None = None
# The --code-hook-package applied beside the enhancement package (contract section 9.9): its id,
# version, digest and site count for the generated header, or None. Its sites are in
# ENHANCEMENT_SITES with the enhancement package's.
ENHANCEMENT_HOOK_META: dict | None = None
# Verified ace_parts sites (contract section 9.8; addr -> resolved site dict with its "rewrite").
# Each runs only on its own SR_ACE key at run time, never on SR_EXPERIMENTAL_60HZ.
ENHANCEMENT_ACE_SITES: dict[int, dict] = {}
# The sites whose rewrite has been emitted. A package is refused unless every
# verified site is in it when the translation is written.
ENHANCEMENT_APPLIED: set[int] = set()
# The verified address of the package's update_boundary (where one logic update
# begins), or None. Gated sites count logic updates there.
ENHANCEMENT_UPDATE_BOUNDARY: int | None = None
# The stock interval k of a version 2 package this run planned at its own rate (contract section
# 9.11): its gates run one update in k, counted by nk_enhancement_phase. None for a version 1
# package, and for a version 2 one resolved through its version 1 form, whose output is version 1's.
ENHANCEMENT_STOCK_INTERVAL: int | None = None
# Verified executable data sites: (C guest address, stock bytes, rescaled bytes, id).
ENHANCEMENT_DATA_PATCHES: list[tuple[str, bytes, bytes, str]] = []
# Verified disc data files: (disc path, stock sha256, rewritten bytes, id).
ENHANCEMENT_DATA_FILES: list[tuple[str, str, bytes, str]] = []
# Sparse file patches (contract section 9.6.1): (package id, data_files entry, [(offset, bytes), ...]).
ENHANCEMENT_FILE_PATCHES: list[tuple[str, dict, list[tuple[int, bytes]]]] = []
# Sites that keep run-time state (stock_values, requires), numbered by the index their
# rewrites carry: {"id", "pc", "float", "pairs", "requires"}.
ENHANCEMENT_STORE_SITES: list[dict] = []
# The distinct 60 Hz steps of the package's gate_30hz_phase sites: each has one table of the times
# a state can read (enhancement_package.phase_runs), and a site's rewrite carries its index.
ENHANCEMENT_PHASE_STEPS: list[float] = []
# The launch_from_rest_60hz sites, {"id", "pc"}, numbered by the index their rewrites carry.
ENHANCEMENT_LAUNCH_SITES: list[dict] = []
# The executable's stock-digest key (enhancement_package.published_digest_key) when a store
# site declares stock_value_digests: the run-time check digests each stored value with it.
# It is derived from the user's own executable and lives only in their generated build.
ENHANCEMENT_STORE_KEY: bytes | None = None
# The package's Ace soft-shadow textures (ace_parts.soft_shadows, contract sections 9.8 and 10.23):
# (texture_digest, edge_texels, id) in declared order, and the executable's stock-digest key the
# runtime hashes each candidate texture under (the same key as ENHANCEMENT_STORE_KEY). Empty, and
# None, without the part, which keeps the output byte-identical.
ENHANCEMENT_SOFT_SHADOWS: list[tuple[str, int, str]] = []
ENHANCEMENT_SOFT_SHADOW_KEY: bytes | None = None
# Callable entries whose body loads $sp or writes it from registers (guest_owns_entry_sp): no
# exit restores their entry $sp, so the stack census leaves them unwrapped, as it leaves resume
# bodies.
GUEST_SP_ENTRIES: set[int] = set()
# The $sp loads and register writes of $sp of the body emit_function is emitting that carry
# their run-time verdict (_sp_load_check, #1935, #3576); delay_slot_lines reads it, so its many
# call sites stay as they are.
_BODY_SP_CHECKS: set[int] = set()
# That body's _SpNotes while one of its $sp writes needs more than the verdict (#5961), or None.
_BODY_SP_NOTES: "_SpNotes | None" = None


def _enhancement_rewrite(addr: int) -> dict | None:
    """The planned rewrite for a verified main-executable site, or None.

    Callers emit the rewrite they are given, so the site is recorded as applied.
    """
    if not ENHANCEMENT_SITES or ADDRESS_SPACE.runtime_module:
        return None
    site = ENHANCEMENT_SITES.get(addr)
    if site is None:
        return None
    rewrite = site["rewrite"]
    if not isinstance(rewrite, dict):
        raise enhancement_package.EnhancementPackageError(
            f"enhancement site at 0x{addr:08x} has a non-object rewrite"
        )
    ENHANCEMENT_APPLIED.add(addr)
    return rewrite


def _enhancement_ace_rewrite(addr: int) -> dict | None:
    """The planned rewrite of a verified ace_parts site of the main executable, or None.

    Callers emit the rewrite they are given, so the site is recorded as applied.
    """
    if not ENHANCEMENT_ACE_SITES or ADDRESS_SPACE.runtime_module:
        return None
    site = ENHANCEMENT_ACE_SITES.get(addr)
    if site is None:
        return None
    rewrite: dict = site["rewrite"]
    ENHANCEMENT_APPLIED.add(addr)
    return rewrite


def _refuse_argument_site_on_a_loop(entry: int) -> None:
    """An argument_x2 site doubles once per call: a branch back to its entry would double again."""
    if not ENHANCEMENT_SITES or ADDRESS_SPACE.runtime_module:
        return
    site = ENHANCEMENT_SITES.get(entry)
    if site is not None and site["rewrite"]["kind"] == "scale_int_args":
        raise enhancement_package.EnhancementPackageError(
            f"site {site['id']}: argument_x2 doubles once per call, and this function "
            "branches back to its entry (fail-closed refusal)"
        )


def _enhancement_boundary(addr: int) -> bool:
    """Whether ``addr`` is the package's update boundary; the caller emits its count."""
    if ENHANCEMENT_UPDATE_BOUNDARY is None or ADDRESS_SPACE.runtime_module:
        return False
    if addr != ENHANCEMENT_UPDATE_BOUNDARY:
        return False
    ENHANCEMENT_APPLIED.add(addr)
    return True


def _float_holds(factor: float) -> bool:
    return bool(struct.unpack("<f", struct.pack("<f", factor))[0] == factor)


def _scaled_float(cell: str, factor: float) -> str:
    """``cell`` times a scale factor, as a float expression. A factor a float holds exactly (the
    constant scales, 2 and 0.5) is a single-precision multiply. Any other (kappa) is multiplied
    in double and rounded once, which is what a store site's stock-value table and its run-time
    check compute (enhancement_package._store_value_pairs, nk_enh_scale); for a factor a float
    holds, the two forms give the same bits."""
    factor = float(factor)
    if _float_holds(factor):
        return f"{cell} * {factor!r}f"
    return f"(float)((double){cell} * {factor!r})"


def _scale_stmt(cell: str, factor: float) -> str:
    """Scale ``cell`` in place by a scale factor (see _scaled_float)."""
    factor = float(factor)
    if _float_holds(factor):
        return f"{cell} *= {factor!r}f;"
    return f"{cell} = {_scaled_float(cell, factor)};"


def _scaled_store_line(rw: dict, stock_line: str) -> str:
    """A swc1 or sw site that stores its register scaled: the store reads a scaled copy, and
    the register is never written, so an access fault that leaves the statement early
    (--lle-cpu) cannot leave it scaled. With stock_values the copy comes from the site's
    table, and a value outside it stops the run (nk_enh_store)."""
    r = rw["reg"]
    stored = f"s->r[{r}]" if rw["kind"] == "scale_int_store" else f"s->fi[{r}]"
    stock = stock_line.strip()
    if stock.count(stored) != 1:
        raise ValueError(f"{rw['kind']}: expected one read of {stored} in {stock!r}")
    if "stock_values" in rw or "stock_value_digests" in rw:
        return (f"{{ uint32_t _nk_bits = nk_enh_store({rw['site_index']}u, {stored}); "
                f"{stock.replace(stored, '_nk_bits')} }}")
    scaled = _scaled_float(f"s->f[{r}]", rw["factor"])
    return (f"{{ float _nk_f = {scaled}; uint32_t _nk_bits; "
            f"memcpy(&_nk_bits, &_nk_f, sizeof _nk_bits); "
            f"{stock.replace(stored, '_nk_bits')} }}")


def _mapped_factor_stmt(mapping: str, cell: str, site_id: str, addr: int, root: int = 2) -> str:
    """Map a per-update factor just loaded into ``cell`` to its ``root``-th root's form. It is known
    only at run time: inside (0, 1) it is mapped; outside it keeps its stock value, reported once
    per site. Decay uses k / (1 + sqrt(1 - k)), equal to 1 - sqrt(1 - k) without its cancellation
    for small k, in double and rounded once, as the lui path does; sqrtf is already exact. A root
    of 4 or 8 repeats the square root in double, which every host rounds alike; any other root
    goes through the C library, whose last bit may differ between hosts (contract section 9.11)."""
    if root == 2:
        expr = {"decay": f"(float)((double){cell} / (1.0 + sqrt(1.0 - (double){cell})))",
                "retention": f"sqrtf({cell})"}[mapping]
    elif root in (4, 8):
        expr = f"(double){cell}"
        for _ in range(root.bit_length() - 1):
            expr = f"nk_enh_decay2({expr})" if mapping == "decay" else f"sqrt({expr})"
        expr = f"(float){expr}"
    else:
        expr = {"decay": f"(float)-expm1(log1p(-(double){cell}) / {root}.0)",
                "retention": f"(float)pow((double){cell}, 1.0 / {root}.0)"}[mapping]
    return (f"if ({cell} > 0.0f && {cell} < 1.0f) {{ {cell} = {expr}; }} "
            f"else {{ static int nk_kept; "
            f'nk_enhancement_factor_kept(&nk_kept, "{site_id}", 0x{addr:08x}u, {cell}); }}')


def _gate_expr(rw: dict) -> str:
    """Whether a gated site runs in this update: a version 1 gate on every other update, a version 2
    gate on the one update in k its phase names (contract section 9.11)."""
    if "period" not in rw:
        return "nk_enhancement_gate_30hz()"
    return f"nk_enhancement_phase == {rw['phase']}u"


def _guest_word_read(var: str, address: str, addr: int, lle_cpu: bool) -> str:
    """Declare ``uint32_t var``, the guest word at ``address``, read as a guest load at the site
    reads it: through MEM_R32, after the LLE CPU's access check when that is on."""
    if lle_cpu:
        return (f"uint32_t {var}_ea = {address}; "
                f"if (sr_cpu_guard_access(s, {var}_ea, 4u, 0, {G(addr)}, 0u, 0u)) return; "
                f"uint32_t {var} = MEM_R32({var}_ea);")
    return f"uint32_t {var} = MEM_R32({address});"


def _phase_odd_stmt(rw: dict, site_id: str, addr: int, lle_cpu: bool) -> str:
    """Declare ``int _nk_odd`` for a gate_30hz_phase site: 1 when the state's own time, the float
    at the declared offset from the declared register, is its time after an odd number of
    updates. A time the state does not reach reads as even and is reported once per site."""
    read = _guest_word_read("_nk_time", f"s->r[{rw['reg']}] + {rw['offset']}u", addr, lle_cpu)
    return (f"static int nk_kept; {read} "
            f'int _nk_odd = nk_enhancement_phase_odd(&nk_kept, "{site_id}", 0x{addr:08x}u, _nk_time, '
            f"{rw['phase_table']}u);")


def _press_open_lines(rw: dict, addr: int, lle_cpu: bool, skipped: str) -> list[str]:
    """Declare ``int _nk_press`` for a gated call with runs_on_press (contract section 9.2): 1 when
    the gate would skip the call (``skipped``) in an update that handed the title a new button
    press, or, with press_flag_offset, while the title's own flag byte at that offset from the
    call's $a0 is set. The byte is read as a guest load at the site, only when it decides."""
    lines = [f"    int _nk_press = {skipped} && sr_enhancement_pad_press();"]
    if "press_flag" in rw:
        address = f"s->r[4] + {rw['press_flag']}u"
        guard = ""
        if lle_cpu:
            guard = f"if (sr_cpu_guard_access(s, {address}, 1u, 0, {G(addr)}, 0u, 0u)) return; "
        lines.append(f"    if ({skipped} && !_nk_press) {{ {guard}_nk_press = MEM_R8({address}) != 0u; }}")
    return lines


def _launch_from_rest_lines(rw: dict, addr: int, lle_cpu: bool, ready: str) -> tuple[list[str], list[str]]:
    """The statements before and after a launch_from_rest_60hz call (contract section 9.2).

    Before: $a0 as the site passes it, and the float of the other axis as the call finds it.
    After: on the gravity axis the float becomes kappa*v + q*g, the image of a velocity set from
    rest. On the other axis only what the call changed is scaled, kappa*(v - before) + before,
    so a velocity the body already carried is never scaled, and a float the call left alone is
    not written. Each is computed in double as one fused multiply-add and rounded to float once,
    and read and written as a guest load and store at the site. The runtime counts the calls
    made and the maps applied, and names the site at the end of the run when they differ."""
    index = rw["launch_index"]
    kappa = float(rw["kappa"])
    other = 1 - rw["axis"]

    def address(i: int) -> str:
        return f"_nk_a0 + {rw['offset'] + 4 * i}u"

    before = [
        f"    {{ uint32_t _nk_a0 = s->r[4]; uint32_t _nk_before = 0u; int _nk_map = nk_enhancement_on(){ready};",
        f"      if (_nk_map) {{ {_guest_word_read('_nk_b', address(other), addr, lle_cpu)} _nk_before = _nk_b; "
        f"nk_enhancement_launch_begin({index}u); }}",
    ]
    after = ["      if (_nk_map) {"]
    for i in (0, 1):
        var = f"_nk_v{i}"
        store = f"MEM_W32_PC({address(i)}, {var}, {G(addr)});"
        if lle_cpu:
            store = (f"if (sr_cpu_guard_access(s, {var}_ea, 4u, 1, {G(addr)}, 0u, 0u)) return; "
                     f"MEM_W32_PC({var}_ea, {var}, {G(addr)});")
        read = _guest_word_read(var, address(i), addr, lle_cpu)
        if i == rw["axis"]:
            after.append(f"        {{ {read} float _nk_f; memcpy(&_nk_f, &{var}, sizeof _nk_f); "
                         f"_nk_f = (float)(fma((double)_nk_f, {kappa!r}, {float(rw['gravity_offset'])!r})); "
                         f"memcpy(&{var}, &_nk_f, sizeof {var}); {store} }}")
        else:
            after.append(f"        {{ {read} if ({var} != _nk_before) {{ float _nk_f, _nk_g; "
                         f"memcpy(&_nk_f, &{var}, sizeof _nk_f); memcpy(&_nk_g, &_nk_before, sizeof _nk_g); "
                         f"_nk_f = (float)(fma((double)_nk_f - (double)_nk_g, {kappa!r}, (double)_nk_g)); "
                         f"memcpy(&{var}, &_nk_f, sizeof {var}); {store} }} }}")
    after += [f"        nk_enhancement_launch_done({index}u);", "      }", "    }"]
    return before, after


def _float_cell(rw: dict) -> str:
    """The FPR or VFPU register a one-register float rewrite changes."""
    return f"s->f[{rw['reg']}]" if "reg" in rw else f"s->v[{vreg_indices(rw['vreg'], 1)[0]}]"


def _enhanced_line(rw: dict, stock_line: str, word_line: str | None, site_id: str, addr: int,
                   lle_cpu: bool = False, split_lines: tuple[str, ...] = ()) -> str:
    """Both forms of one rewritten site: the stock statement runs unless the
    experimental toggle is on at run time (nk_enhancement_on()). ``split_lines`` are the emitted
    lines of a ``split`` rewrite's words, one per update of a block."""
    kind = rw["kind"]
    if kind == "word":
        if word_line is None:
            raise ValueError("a word rewrite needs its emitted word line")
        enh = word_line
    elif kind == "word_even":
        # The doubled bound, then the counter's parity: an odd count reads as false.
        if word_line is None:
            raise ValueError("a word_even rewrite needs its emitted word line")
        # Under slti a negative count is below the bound in stock and stays true here;
        # under sltiu it is a large unsigned value, false in both forms.
        odd = "(_nk_count & 1u)"
        if (rw["word"] >> 26) == 0x0A:
            odd = "(_nk_count & 1u) && (int32_t)_nk_count >= 0"
        enh = (f"{{ uint32_t _nk_count = s->r[{rw['reg']}]; {word_line.strip()} "
               f"if ({odd}) {{ s->r[{rw['rt']}] = 0u; }} }}")
    elif kind == "gate":
        enh = f"if ({_gate_expr(rw)}) {{ {stock_line.strip()} }}"
    elif kind == "split":
        # Version 2: the updates of a block add their own share of the stock step.
        arms = [f"if (nk_enhancement_phase == {phase}u) {{ {line.strip()} }}"
                for phase, line in enumerate(split_lines[:-1])]
        enh = " else ".join([*arms, f"{{ {split_lines[-1].strip()} }}"])
    elif kind == "set_gpr":
        enh = f"{stock_line.strip()} s->r[{rw['reg']}] = 0x{rw['value']:08x}u;"
    elif kind == "scale_int_reg" and "factor" in rw:
        cell = f"s->r[{rw['reg']}]"
        enh = f"{stock_line.strip()} {cell} = {cell} * {rw['factor']}u + {rw['add']}u;"
    elif kind == "scale_int_reg":
        enh = f"{stock_line.strip()} s->r[{rw['reg']}] <<= 1;"
    elif kind in ("scale_f_reg", "scale_v_reg") and "add" in rw:
        cell = _float_cell(rw)
        enh = f"{stock_line.strip()} {cell} = (float)((double){cell} * {rw['factor']}.0 + {rw['add']}.0);"
    elif kind in ("div_f_reg", "div_v_reg"):
        enh = f"{stock_line.strip()} {_float_cell(rw)} /= {rw['divisor']}.0f;"
    elif kind == "div_f_addend":
        r = rw["reg"]
        enh = (f"{{ float _nk_keep = s->f[{r}]; s->f[{r}] /= {rw['divisor']}.0f; "
               f"{stock_line.strip()} s->f[{r}] = _nk_keep; }}")
    elif kind == "scale_int_args":
        enh = " ".join([stock_line.strip()] + [f"s->r[{r}] <<= 1;" for r in rw["regs"]])
    elif kind == "scale_f_reg":
        cell = f"s->f[{rw['reg']}]"
        enh = f"{stock_line.strip()} {_scale_stmt(cell, rw['factor'])}"
    elif kind == "map_f_reg":
        cell = f"s->f[{rw['reg']}]"
        enh = f"{stock_line.strip()} {_mapped_factor_stmt(rw['map'], cell, site_id, addr, rw.get('root', 2))}"
    elif kind == "scale_v_reg":
        v = vreg_indices(rw["vreg"], 1)[0]
        cell = f"s->v[{v}]"
        enh = f"{stock_line.strip()} {_scale_stmt(cell, rw['factor'])}"
    elif kind == "map_v_reg":
        v = vreg_indices(rw["vreg"], 1)[0]
        enh = f"{stock_line.strip()} {_mapped_factor_stmt(rw['map'], f's->v[{v}]', site_id, addr, rw.get('root', 2))}"
    elif kind == "scale_vq_reg":
        scaled = " ".join(_scale_stmt(f"s->v[{v}]", rw["factor"]) for v in vreg_indices(rw["vreg"], 4))
        enh = f"{stock_line.strip()} {scaled}"
    elif kind in ("gate_phase_zero_f", "gate_phase_zero_v"):
        # The load runs; half a stock step after a stock instant the loaded value reads as +0.0.
        cell = (f"s->fi[{rw['value_reg']}]" if kind == "gate_phase_zero_f"
                else f"s->vi[{vreg_indices(rw['value_vreg'], 1)[0]}]")
        enh = (f"{stock_line.strip()} {{ {_phase_odd_stmt(rw, site_id, addr, lle_cpu)} "
               f"if (_nk_odd) {{ {cell} = 0u; }} }}")
    elif kind == "gate_phase_cond":
        # The compare runs; half a stock step after a stock instant its flag reads as declared.
        enh = (f"{stock_line.strip()} {{ {_phase_odd_stmt(rw, site_id, addr, lle_cpu)} "
               f"if (_nk_odd) {{ s->fpcond = {int(rw['condition'])}u; "
               f"s->fcr31 = (s->fcr31 & ~0x00800000u) | (s->fpcond << 23); }} }}")
    elif kind in ("scale_f_store", "scale_int_store"):
        enh = _scaled_store_line(rw, stock_line)
    elif kind == "scale_f_addend":
        r = rw["reg"]
        enh = (f"{{ float _nk_keep = s->f[{r}]; s->f[{r}] *= {rw['factor']!r}f; "
               f"{stock_line.strip()} s->f[{r}] = _nk_keep; }}")
    else:
        raise ValueError(f"unknown enhancement rewrite kind {kind!r}")
    if "requires" in rw:
        # The rewrite waits until every required site has applied in this run.
        enh = (f"if (nk_enh_ready({rw['site_index']}u)) {{ {enh.strip()} }} "
               f"else {{ {stock_line.strip()} }}")
    return (f"    if (nk_enhancement_on()) {{ {enh.strip()} }}\n"
            f"    else {{ {stock_line.strip()} }}")


def code_word_read(width, address, options=None):
    """C read of a word of translated code. The body is reading its own instruction, which
    is not a guest data access, so it does not pass through the null-page guard."""
    options = _options_for_call(options)
    return f"sr_r{width}({address})" if options.null_page_guard else f"MEM_R{width}({address})"


class RelocatedWord(int):
    """An instruction word whose 16-bit immediate the module loader relocates.

    Integer arithmetic on it is arithmetic on the link-time word, so decoding
    (opcode, registers, control flow) is unchanged. ``simm``/``zimm`` read the
    immediate through ``imm_expr``, a C expression that reads the 16-bit field
    the runtime loader wrote into the loaded image, and ``s16`` refuses: a
    relocated immediate is not a translation-time constant.
    """

    imm_expr: str

    def __new__(cls, value, imm_expr):
        word = int.__new__(cls, value)
        word.imm_expr = imm_expr
        return word


class AddressSpace:
    """How generated C names the guest addresses of the image being translated.

    The primary image and modules at a manifest-declared base are translated at
    their absolute addresses: an address is a literal and a function is
    ``f_<addr>``. A runtime-placed module (``--extra-elf=<module>@runtime``) is
    translated in link space: every guest address of its own image is
    ``(<base symbol> + <link address>)``; an instruction whose immediate the
    loader relocates (a ``tools/prx_reloc_model.py`` lo16/hi16 site) reads that
    immediate from the loaded image, so it agrees with the runtime loader by
    construction; and functions are named ``m<index>_<link address>`` so
    modules that share link addresses coexist.
    """

    def __init__(self, base_symbol=None, prefix=None, relocations=None, patched=None, run_off=()):
        self.base_symbol = base_symbol
        self.prefix = prefix
        self.relocations = relocations
        # Variable-import reference sites, {address: kind}: words the runtime linker
        # patches with an exported variable's address (variable_import_sites).
        self.patched = dict(patched or {})
        # The ends of the image's code that something runs off (analyze's report["run_off"]).
        self.run_off = run_off

    @property
    def runtime_module(self):
        return self.base_symbol is not None

    def pc(self, addr):
        if self.base_symbol is None:
            return f"0x{addr:08x}u"
        return f"({self.base_symbol} + 0x{addr:08x}u)"

    def symbol(self, addr, resume_owners=None):
        if self.prefix is None:
            return entry_symbol(addr, resume_owners)
        return f"{self.prefix}_{addr:08x}"

    def _site(self, addr):
        if self.relocations is None:
            return None
        for neighbour in range(addr - 3, addr + 4):
            site = self.relocations.site(neighbour)
            if site is not None:
                if neighbour != addr:
                    raise Unsupported(f"relocation straddles the instruction at 0x{addr:08x}")
                return site
        return None

    def instruction_word(self, addr, w, options=None):
        """The word to emit for the instruction at ``addr``.

        A runtime module's relocated immediates and any image's variable-import
        reference sites change: they become a ``RelocatedWord`` that reads the
        field the loader patches from the image. A relocation or reference the
        translation cannot express fails closed for the owning function.
        """
        options = _options_for_call(options)
        if w is None:
            return w
        kind = self.patched.get(addr)
        if kind is not None:
            if kind not in ("lo16", "hi16"):
                raise Unsupported(f"variable-import {kind} reference on an executed word at 0x{addr:08x}")
            if (w >> 26) not in _RELOCATABLE_IMMEDIATE_OPS:
                raise Unsupported(
                    f"variable-import {kind} reference on opcode 0x{w >> 26:02x} at 0x{addr:08x}")
            return RelocatedWord(w, code_word_read(16, self.pc(addr), options))
        if not self.runtime_module:
            return w
        site = self._site(addr)
        if site is None:
            return w
        op = w >> 26
        if site.kind in ("lo16", "hi16"):
            if op not in _RELOCATABLE_IMMEDIATE_OPS:
                raise Unsupported(
                    f"{site.kind} relocation on opcode 0x{op:02x} at 0x{addr:08x}")
            # Little-endian: the immediate is the halfword at the word's address.
            return RelocatedWord(w, code_word_read(16, self.pc(addr), options))
        if site.kind == "jump26":
            if op not in (2, 3):
                raise Unsupported(f"jump relocation on opcode 0x{op:02x} at 0x{addr:08x}")
            if jump_target(addr, w) != site.constant & 0x0FFFFFFF:
                raise Unsupported(f"jump relocation model disagrees with the image at 0x{addr:08x}")
            return w
        raise Unsupported(f"{site.kind} relocation on an executed word at 0x{addr:08x}")

    def unrelocated_jump(self, addr):
        """True for a relocatable runtime module's j/jal that carries no relocation.

        The loader leaves such a word as linked, and it names an address outside the module:
        a module linked against its executable calls into it by the executable's link-space
        address, so the real target is whatever the word holds when it runs, which the build
        cannot know. The transfer decodes its target from the word in guest memory when it
        executes, as the CPU does (emit_decoded_jump_target); a word nothing patched reaches
        its link-space address and stops there by name.
        """
        return (self.runtime_module and self.relocations is not None
                and self.relocations.relocatable and self._site(addr) is None)

    def check_jump(self, addr, w):
        """The LLVM lowering (tools/lowering_plan.py) has no decoded-jump form, so an
        unrelocated j/jal still fails closed for its owning function there."""
        if self.unrelocated_jump(addr):
            raise Unsupported(f"unrelocated absolute jump in a relocatable module at 0x{addr:08x}")


# Opcodes whose 16-bit immediate field a lo16/hi16 relocation may legitimately
# carry and that effect() reads through simm()/zimm(): addi..lui, the integer
# loads and stores, cache, and lwc1/swc1.
_RELOCATABLE_IMMEDIATE_OPS = frozenset(
    list(range(0x08, 0x10)) + [0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26,
                               0x28, 0x29, 0x2A, 0x2B, 0x2E, 0x2F, 0x30, 0x31,
                               0x38, 0x39]
)

ADDRESS_SPACE = AddressSpace()


def G(addr):
    """C expression for a guest address of the image being translated."""
    return ADDRESS_SPACE.pc(addr)


def enable_lle_import_seam(options):
    """Turn on the import seam and the PR 2 flow machinery it relies on.

    A seam stub that fails closed returns with flow metadata set; only
    --lle-cpu output makes the native caller check flow_kind after a direct
    call and enables the runtime LLE lane. Without it an LLE miss would be
    ignored by the caller, so the seam implies --lle-cpu.
    """
    options.lle_import_seam = True
    options.lle_cpu = True


def is_eret(w):
    """True only for the exact ERET encoding (spec 3.4)."""
    return w == 0x42000018


def import_stub_text(addr, lib, nid, lle_import_seam=None, *, options=None):
    """Generated body for one import stub (spec section 4, PR 3).

    Both forms trace the stub's two guest words (the `jr ra` at `addr` and the
    `syscall` at `addr + 4`, credited to Lord of Apocalypse Recompiled) so
    `TRACE=1` attributes the syscall to the stub's own PC rather than the
    caller's delay slot; `sr_begin` and `sr_end` compile out without `TRACE`.
    With the seam enabled the stub calls sr_import_call(s, nid, stub_pc)
    and unwinds when the seam leaves flow metadata set -- the same
    flow-propagation shape PR 2 emits for COP0/eret -- so an LLE miss
    never falls through as if the import had succeeded.
    """
    options = _options_for_call(options, lle_import_seam=lle_import_seam)
    lle_import_seam = options.lle_import_seam
    symbol = ADDRESS_SPACE.symbol(addr)
    stub_pc = G(addr)
    slot_pc = G(addr + 4)
    stub_word = code_word_read(32, stub_pc, options)
    slot_word = code_word_read(32, slot_pc, options)
    trace_head = (
        f"    sr_begin(s, {stub_pc}, {stub_word}); sr_end(s, 0u, 0);\n"
        f"    sr_begin(s, {slot_pc}, {slot_word});\n"
    )
    if lle_import_seam:
        return (f"void {symbol}(CpuState *s) {{  /* import: {lib} nid 0x{nid:08x} */\n"
                f"{trace_head}"
                f"    sr_import_call(s, 0x{nid:08x}u, {stub_pc});\n"
                f"    if (s->flow_kind != 0u) {{ sr_end(s, 0u, 0); return; }}\n"
                f"    sr_end(s, 0u, 0);\n}}")
    return (f"void {symbol}(CpuState *s) {{  /* import: {lib} nid 0x{nid:08x} */\n"
            f"{trace_head}"
            f"    sr_syscall(s, 0x{nid:08x}u);\n"
            f"    sr_end(s, 0u, 0);\n}}")


@dataclass(frozen=True)
class EntryInfo:
    """Independent roles and provenance for one emitted guest entry."""

    addr: int
    callable: bool
    resumable: bool
    owner: int | None
    provenance: frozenset[str]


class _OmitAot:
    """Build-time AOT-omission set (--omit-aot=ADDR[,ADDR...]).

    An omitted address stays in the guest image and in analyzer discovery, but is
    removed from the emission/registration catalog, so generated callers reach it
    through the ordinary production dispatcher instead of a direct C call. A linked
    call carries its resume PC with ``dispatch_call``; a tail transfer records a
    pending transfer with no native resume boundary, which the invoker drains through
    the dispatcher. This is the seam an interpreter
    fallback plugs into; with no interpreter it fails closed at the dispatch miss.
    """

    def __init__(self) -> None:
        self.addrs: set[int] = set()

    def apply(self, catalog: dict, entry_addr: int) -> int:
        removed = 0
        for addr in sorted(self.addrs):
            if addr == entry_addr:
                raise ValueError(
                    f"--omit-aot refuses to omit the ELF entry 0x{addr:08x}"
                )
            if addr not in catalog:
                raise ValueError(
                    f"--omit-aot address 0x{addr:08x} was not discovered as an "
                    "entry; refusing to omit an unknown address"
                )
            del catalog[addr]
            removed += 1
        return removed


# HST compatibility inventory.  These are structural entry classifications, not
# replacement behavior: every address is translated from the guest ELF.  Keep the
# profile explicit so unrelated zero-based MIPS ELFs do not inherit title addresses.
#
# The profile holds only resume entries and adds no callable seed (no
# "address-taken-tiny-leaf" entry, #363): the analyzer finds a leaf entered only
# through a pointer on its own (analyze._is_address_taken_entry and the data-pointer
# census), so a callable entry comes from the image under every profile and no profile
# adds one.
HST_RESUME_OWNERS = {
    0x000310B0: 0x00030FDC,
    0x00021C78: 0x00021AC0,
    0x000B26A0: 0x000B237C,
}


def build_entry_catalog(analyzed, ranges, profile=None, elf=None):
    """Separate source-callable boundaries from externally dispatchable resumes.

    When ``elf`` is supplied, every declared resume/owner pair is additionally
    re-derived from the image by :mod:`entry_frame_balance` instead of being
    trusted as a constant.  That turns the three HST seed classifications from a
    recorded manual audit into an assertion which runs on every regeneration, so
    a wrong or stale declaration stops the build rather than silently emitting a
    resume body whose owner does not match.
    """
    spans = span_index(ranges)
    catalog = {
        addr: EntryInfo(addr, True, False, None, frozenset({"analyzer"}))
        for addr in analyzed if in_ranges(addr, spans)
    }
    if profile not in (None, "none", "hst"):
        raise ValueError(f"unknown codegen profile: {profile}")

    # Narrow the analyzer's role-mixed population only where two independent
    # facts agree: the target has the continuation stack signature and one
    # balanced analyzer callable reaches every direct-j source at the same live
    # depth.  The audit deliberately leaves loop/back-edge and ownerless cases
    # as ordinary analyzer entries.  It is image-driven; no title address is
    # embedded in this rule.
    if elf is not None:
        for candidate in entry_frame_balance.audit_direct_j_candidates(
            elf, catalog, ranges
        ):
            if candidate.classification != entry_frame_balance.CONTINUATION:
                continue
            old = catalog.get(candidate.addr)
            if old is None:
                continue
            provenance = set(old.provenance)
            provenance.update({"direct-j", "frame-balance-verified"})
            catalog[candidate.addr] = EntryInfo(
                candidate.addr,
                False,
                True,
                candidate.owners[0],
                frozenset(provenance),
            )

        # The conditional-branch slice.  Its proof model is separate from the
        # direct-`j` one -- a branch has a fall-through predecessor, its family
        # contains calls, and a backward edge is the ordinary loop idiom -- so it
        # is audited independently rather than by relaxing the rule above.  The
        # two slices overlap on addresses reached both ways; that overlap is used
        # as a cross-check, not merged: an address already carrying a resume
        # contract must be re-derived with the *same* owner, and a disagreement
        # stops the build instead of letting the later slice quietly win.
        for candidate in entry_frame_balance.audit_direct_branch_candidates(
            elf, catalog, ranges
        ):
            if candidate.classification != entry_frame_balance.CONTINUATION:
                continue
            old = catalog.get(candidate.addr)
            if old is None:
                continue
            owner = candidate.owners[0]
            if old.resumable:
                if old.owner != owner:
                    raise RuntimeError(
                        f"CONFLICTING RESUME OWNER: 0x{candidate.addr:08x} was "
                        f"derived as a continuation of 0x{old.owner:08x} and of "
                        f"0x{owner:08x}"
                    )
            provenance = set(old.provenance)
            provenance.update({"direct-branch", "frame-balance-verified"})
            catalog[candidate.addr] = EntryInfo(
                candidate.addr,
                False,
                True,
                owner,
                frozenset(provenance),
            )

    if profile is None or profile == "none":
        return catalog

    for addr, owner in HST_RESUME_OWNERS.items():
        if not in_ranges(addr, ranges):
            continue
        if addr in catalog and catalog[addr].callable:
            raise RuntimeError(
                f"DUAL-ROLE ENTRY DETECTED: 0x{addr:08x} is both callable and resumable"
            )
        if owner not in catalog or not catalog[owner].callable:
            raise RuntimeError(
                f"resume entry 0x{addr:08x} has missing callable owner 0x{owner:08x}"
            )
        provenance = {"hst-profile", "manual-seed"}
        if elf is not None:
            problems = entry_frame_balance.verify_resume_entry(
                elf, ranges, addr, owner
            )
            if problems:
                raise RuntimeError(
                    "RESUME ROLE NOT CONFIRMED BY IMAGE: " + "; ".join(problems)
                )
            callables = {a for a, info in catalog.items() if info.callable}
            # Assert the extent claim itself: the owner's recovered extent
            # reaches the resume PC.
            if not entry_frame_balance.owner_covers(
                elf, owner, addr, ranges, callables
            ):
                raise RuntimeError(
                    f"OWNER DOES NOT COVER RESUME: declared owner "
                    f"0x{owner:08x} does not reach 0x{addr:08x}"
                )
            # A shared tail reachable from owners with incompatible frame states
            # cannot be given one host contract.
            owners = entry_frame_balance.find_frame_owners(
                elf, addr, ranges, callables
            )
            if len(set(owners.values())) > 1:
                raise RuntimeError(
                    f"INCOMPATIBLE MULTIPLE OWNERS: resume 0x{addr:08x} is "
                    "reached by balanced callables at differing stack depths "
                    + ", ".join(
                        f"0x{c:08x}(depth 0x{d:x})"
                        for c, d in sorted(owners.items())
                    )
                    + f"; declared owner 0x{owner:08x}"
                )
            provenance.add("frame-balance-verified")
        catalog[addr] = EntryInfo(addr, False, True, owner, frozenset(provenance))
    return catalog


def entry_symbol(addr, resume_owners=None):
    return f"r_{addr:08x}" if resume_owners and addr in resume_owners else f"f_{addr:08x}"


# --symbol-map=PATH names the generated functions from a guest symbol table, the way
# a decompilation's symbol file names a static recompilation's functions. The file
# holds names and addresses only, one GNU ld symbol assignment per line, the form
# splat's symbol_addrs.txt and matching decompilations use:
#
#     name = 0xADDR;  // type:func size:0xNN
#
# Blank lines and lines that start with # or // are comments, and any line may end
# in one. A comment's type: attribute other than func drops the line (data labels);
# size: gives the function's byte length, which lets crash reports name an address
# inside it. Addresses are the generated f_<addr> addresses: the primary image and
# fixed-base extra ELFs at their load addresses (runtime-placed modules keep their
# m<n>_ names). Without the option nothing below runs and the output is unchanged.
_SYMBOL_MAP_LINE = re.compile(
    r"\s*([A-Za-z_][A-Za-z0-9_]*)\s*=\s*(0[xX][0-9A-Fa-f]+)\s*;\s*(?:(?://|#)(.*))?")
_SYMBOL_MAP_ATTRIBUTE = re.compile(r"\b(type|size):(\S+)")
# Every generated reference to a primary-image entry is one of these tokens
# (entry_symbol); a longer word such as f_<addr>_real is generator-owned.
_GENERATED_ENTRY_TOKEN = re.compile(r"\b[fr]_[0-9a-f]{8}\b")
_GENERATOR_SUFFIXED_ENTRY = re.compile(r"\b[fr]_[0-9a-f]{8}_\w+")


class SymbolMapError(ValueError):
    pass


def load_symbol_map(path):
    """Read a guest symbol map into {address: (name, size)}; size 0 is unknown.

    A malformed line, an address that does not fit 32 bits, or two different
    names (or sizes) for one address is an error naming the file and line.
    """
    with open(path, encoding="utf-8") as source:
        return _parse_symbol_map(path, source)


class _SymbolMapDigestReader(RawIOBase):
    """Hash the source bytes before the text reader decodes and normalizes them."""

    def __init__(self, source):
        super().__init__()
        self.source = source
        self.digest = hashlib.sha256()

    def readable(self):
        return True

    def readinto(self, buffer):
        count = self.source.readinto(buffer)
        if count:
            self.digest.update(memoryview(buffer)[:count])
        return count


def _load_symbol_map_with_digest(path):
    """Parse and hash an explicit guest symbol map in one streaming read."""
    with open(path, "rb", buffering=0) as raw:
        reader = _SymbolMapDigestReader(raw)
        with TextIOWrapper(BufferedReader(reader), encoding="utf-8") as source:
            symbols = _parse_symbol_map(path, source)
        return symbols, reader.digest.hexdigest()


def _parse_symbol_map(path, source):
    symbols = {}
    for line_no, line in enumerate(source, 1):
        text = line.strip()
        if not text or text.startswith(("#", "//")):
            continue
        where = f"{path}:{line_no}"
        match = _SYMBOL_MAP_LINE.fullmatch(text)
        if match is None:
            raise SymbolMapError(f"{where}: expected `name = 0xADDR;`, got {text!r}")
        name, addr_text, comment = match.groups()
        attributes = dict(_SYMBOL_MAP_ATTRIBUTE.findall(comment or ""))
        if attributes.get("type", "func") != "func":
            continue
        addr = int(addr_text, 16)
        if addr > 0xFFFFFFFF:
            raise SymbolMapError(f"{where}: address {addr_text} does not fit 32 bits")
        size = 0
        if "size" in attributes:
            try:
                size = int(attributes["size"], 0)
            except ValueError:
                raise SymbolMapError(
                    f"{where}: size {attributes['size']!r} is not a number") from None
            if not 0 < size <= 0x100000000 - addr:
                raise SymbolMapError(
                    f"{where}: size {attributes['size']} does not fit the address space")
        previous = symbols.get(addr)
        if previous is not None and previous != (name, size):
            raise SymbolMapError(
                f"{where}: 0x{addr:08x} is already {previous[0]} "
                f"(size 0x{previous[1]:x}), not {name} (size 0x{size:x})")
        symbols[addr] = (name, size)
    return symbols

def site_names_from_symbol_map(symbols):
    """Turn a load_symbol_map result into {name: address} for enhancement-package sites.

    A name the map gives to more than one address is left out, so a site that uses it
    stays unresolved instead of silently taking one of them.
    """
    names = {}
    ambiguous = set()
    for addr, (name, _size) in symbols.items():
        if name in names and names[name] != addr:
            ambiguous.add(name)
        names[name] = addr
    for name in ambiguous:
        del names[name]
    return names


_C_IDENTIFIER = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")


def import_stub_names(import_nids):
    """--name-imports: {stub address: (name, 0)} for the stubs whose NID the corpus names.

    The names come from tools/nid_corpus.json through gen_nidnames.nid_names, the
    mapping src/rt/nid_names.h is generated from. A NID the corpus does not name, or
    a name that is not a C identifier, leaves its stub as f_<address>.
    """
    import json
    import gen_nidnames
    corpus = json.loads(gen_nidnames.CORPUS.read_text(encoding="utf-8"))
    names = gen_nidnames.nid_names(corpus)
    return {addr: (names[nid], 0) for addr, nid in import_nids.items()
            if nid in names and _C_IDENTIFIER.fullmatch(names[nid])}


def symbol_map_renames(symbols, emitted, resume_owners):
    """Generated-token renames for the entries a symbol map names.

    A callable entry the map names becomes f_<addr>_<name>; the address stays
    in the symbol, so two static functions that share a name stay distinct. A
    resume body takes the name of the callable that owns it: r_<addr>_<owner>.
    Any other entry inside a function whose size the map gives, past its start,
    is named after it with an `in_`: f_<addr>_in_<name> (r_<addr>_in_<name> for
    a resume body whose owner has no name).
    """
    sized = sorted((addr, size, name) for addr, (name, size) in symbols.items() if size)
    starts = [addr for addr, _size, _name in sized]

    def containing(addr):
        i = bisect.bisect_right(starts, addr) - 1
        if i >= 0 and addr - sized[i][0] < sized[i][1]:
            return sized[i][2]
        return None

    renames = {}
    for addr in sorted(set(emitted)):
        if addr in resume_owners:
            owner = symbols.get(resume_owners[addr])
            if owner is not None:
                renames[f"r_{addr:08x}"] = f"r_{addr:08x}_{owner[0]}"
            elif (inside := containing(addr)) is not None:
                renames[f"r_{addr:08x}"] = f"r_{addr:08x}_in_{inside}"
        elif addr in symbols:
            renames[f"f_{addr:08x}"] = f"f_{addr:08x}_{symbols[addr][0]}"
        elif (inside := containing(addr)) is not None:
            renames[f"f_{addr:08x}"] = f"f_{addr:08x}_in_{inside}"
    return renames


def symbol_map_collisions(renames, texts):
    """Renamed symbols that a generator-owned word (f_<addr>_real) already spells."""
    named = set(renames.values())
    return sorted({word for text in texts
                   for word in _GENERATOR_SUFFIXED_ENTRY.findall(text)} & named)


def rename_generated_entries(text, renames):
    """Apply symbol_map_renames to one generated file's text."""
    if not renames:
        return text
    return _GENERATED_ENTRY_TOKEN.sub(
        lambda match: renames.get(match.group(0), match.group(0)), text)


def build_emitted_ownership_map(cfg_report, catalog, emitted):
    """Project the existing CFG onto codegen's entry catalog without steering it."""
    emitted_addresses = set(emitted)
    ownership_rows = {
        row["address"]: row
        for row in cfg_report.get("ownership_map", ())
        if isinstance(row, dict) and type(row.get("address")) is int
    }
    coverage = cfg_report.get("byte_classification", ())
    if not isinstance(coverage, list):
        coverage = []
    regions = []
    for span in coverage:
        if not isinstance(span, dict):
            continue
        start, end = span.get("start"), span.get("end")
        if type(start) is not int or type(end) is not int or end <= start:
            continue
        ownership = ownership_rows.get(start, {})
        info = catalog.get(start)
        owners = ownership.get("owners", ())
        if ownership.get("classification") == "owner-conflict":
            classification = "ambiguous"
            region_owners = list(owners) if isinstance(owners, list) else []
        elif info is not None and info.resumable and type(info.owner) is int:
            classification = "resume"
            region_owners = [info.owner]
        elif info is not None and info.callable:
            classification = "callable"
            region_owners = [start]
        elif isinstance(owners, list) and owners:
            classification = "interior"
            region_owners = list(owners)
        elif span.get("classification") == "padding":
            classification = "padding"
            region_owners = []
        elif span.get("classification") in ("unreadable-executable", "partial-executable"):
            classification = "invalid-unowned"
            region_owners = []
        else:
            classification = "unowned"
            region_owners = []

        is_emitted = start in emitted_addresses
        row = {
            "start": start,
            "end": end,
            "classification": classification,
            "owners": region_owners,
            "emitted": is_emitted,
            "analysis_classification": span.get("classification"),
        }
        if is_emitted and info is not None and (info.callable or info.resumable):
            row["symbol"] = entry_symbol(
                start,
                {start: info.owner} if info.resumable else None,
            )
        else:
            row["symbol"] = None
        regions.append(row)
    return {
        "schema_version": EMITTED_OWNERSHIP_SCHEMA_VERSION,
        "source_cfg_schema_version": cfg_report.get("schema_version"),
        "regions": regions,
    }


def _c_bytes(data: bytes) -> str:
    """A C initializer for a byte array (at least one element)."""
    return ", ".join(f"0x{b:02x}" for b in data) or "0"


def _enhancement_data_lines() -> list[str]:
    """The start-up half of an enhancement build, run once while the toggle is on:
    the logic-update counter handed to the runtime's speed check, executable data
    sites verified against the loaded bytes before they are rewritten, and disc
    data files handed to the runtime with the digest of the stock file they
    replace. Any mismatch stops the run."""
    out = []
    for i, (_addr, stock, data, _sid) in enumerate(ENHANCEMENT_DATA_PATCHES):
        out.append(f"static const uint8_t nk_enh_data_stock_{i}[] = {{{_c_bytes(stock)}}};")
        out.append(f"static const uint8_t nk_enh_data_new_{i}[] = {{{_c_bytes(data)}}};")
    for i, (_path, sha, data, _fid) in enumerate(ENHANCEMENT_DATA_FILES):
        out.append(f"static const uint8_t nk_enh_file_sha_{i}[32] = {{{_c_bytes(bytes.fromhex(sha))}}};")
        out.append(f"static const uint8_t nk_enh_file_data_{i}[] = {{{_c_bytes(data)}}};")
    out.append("static void nk_enhancement_apply_data(void) {")
    # The runtime reports logic that cannot keep 60 updates/s (section 9.5).
    out.append("    sr_enhancement_register_updates(&nk_enhancement_updates);")
    for i, (addr, stock, _data, sid) in enumerate(ENHANCEMENT_DATA_PATCHES):
        n = len(stock)
        out += [
            f"    if (!sr_guest_span_writable({addr}, {n}u) ||",
            f"        memcmp(sr_host_address({addr}), nk_enh_data_stock_{i}, {n}u) != 0) {{",
            f'        fprintf(stderr, "ENHANCEMENT_DATA_MISMATCH: data site {sid} at 0x%08x does not hold '
            f'its stock bytes; the run stops here\\n", (unsigned)({addr}));',
            "        exit(1);",
            "    }",
            f"    memcpy(sr_host_address({addr}), nk_enh_data_new_{i}, {n}u);",
        ]
    for i, (path, _sha, data, fid) in enumerate(ENHANCEMENT_DATA_FILES):
        out += [
            f'    if (!sr_enhancement_file_register("{path}", nk_enh_file_sha_{i}, '
            f"nk_enh_file_data_{i}, {len(data)}u)) {{",
            f'        fprintf(stderr, "ENHANCEMENT_DATA_MISMATCH: data file {fid} was refused; '
            'the run stops here\\n");',
            "        exit(1);",
            "    }",
        ]
    out += ["}", ""]
    return out


def _enhancement_file_patch_lines() -> list[str]:
    """The tables of the package's sparse file patches (contract section 9.6.1). They hold the
    package's own bytes only; the disc file is read and checked at run time."""
    out: list[str] = []
    for i, (package_id, entry, ranges) in enumerate(ENHANCEMENT_FILE_PATCHES):
        payload = b"".join(data for _offset, data in ranges)
        # A string literal, which a C compiler reads far faster than a list of millions of numbers.
        out.append(f"static const uint8_t nk_file_patch_bytes_{i}[] =")
        out += ['    "' + "".join(f"\\{b:03o}" for b in payload[k:k + 32]) + '"'
                for k in range(0, len(payload), 32)]
        out[-1] += ";"
        out.append(f"static const SrFilePatchRange nk_file_patch_ranges_{i}[] = {{")
        at = 0
        for offset, data in ranges:
            out.append(f"    {{{offset}u, {len(data)}u, nk_file_patch_bytes_{i} + {at}u}},")
            at += len(data)
        out += [
            "};",
            f"static const SrFilePatch nk_file_patch_{i} = {{",
            f"    {c_string(package_id)}, {c_string(entry['id'])}, {c_string(entry['path'])}, {entry['stock_size']}u,",
            f"    {{{_c_bytes(bytes.fromhex(entry['sha256']))}}},",
            f"    {{{_c_bytes(bytes.fromhex(entry['patched_sha256']))}}},",
            f"    nk_file_patch_ranges_{i}, {len(ranges)}u",
            "};",
        ]
    return out


def _enhancement_file_patch_calls() -> list[str]:
    """sr_register_all's half: each table is registered whatever the launch line says, and the
    driver applies them only for files=patch (sr_file_patches_start). A refusal is already named."""
    return [f"    if (!sr_file_patch_register(&nk_file_patch_{i})) exit(1);"
            for i in range(len(ENHANCEMENT_FILE_PATCHES))]


def _load_file_patches(pkg, data_root) -> None:
    """Verify a file-patch package's entries against the title's own files and keep them."""
    if data_root is None:
        raise enhancement_package.EnhancementPackageError(
            "data_files need --enhancement-data-root, the title's extracted files (fail-closed refusal)")
    for entry in pkg["data_files"]:
        for path, _sha, _data, other in ENHANCEMENT_DATA_FILES:
            if ("/" + entry["path"].lower()).endswith("/" + path.lower()):
                raise enhancement_package.EnhancementPackageError(
                    f"data_files({entry['id']}): {entry['path']} is also rewritten whole by {other} of the "
                    "enhancement package (fail-closed refusal)")
        ENHANCEMENT_FILE_PATCHES.append(
            (pkg["id"], entry, enhancement_package.verify_file_patch(entry, data_root)))


def _enhancement_soft_shadow_lines() -> list[str]:
    """The tables of the package's soft-shadow declaration (contract sections 9.8 and 10.23), which
    sr_register_all hands to the runtime once, before the guest runs. Nothing without the part."""
    if not ENHANCEMENT_SOFT_SHADOWS:
        return []
    if ENHANCEMENT_SOFT_SHADOW_KEY is None:
        raise ValueError("soft_shadows textures need the executable's digest key")
    return [
        "/* Ace soft shadows (ace_parts.soft_shadows): the executable's stock-digest key, each declared",
        " * texture's keyed digest (nk_tex_soft_shadow_digest) and its edge width in source texels. */",
        f"static const uint8_t nk_ace_shadow_key[32] = {{{_c_bytes(ENHANCEMENT_SOFT_SHADOW_KEY)}}};",
        "static const uint8_t nk_ace_shadow_digest[][32] = {",
        *(f"    {{{_c_bytes(bytes.fromhex(digest))}}},  /* {tid} */"
          for digest, _edge, tid in ENHANCEMENT_SOFT_SHADOWS),
        "};",
        "static const uint8_t nk_ace_shadow_edge[] = {"
        + ", ".join(f"{edge}u" for _digest, edge, _tid in ENHANCEMENT_SOFT_SHADOWS) + "};",
        "/* src/rt/ace.h */",
        "int nk_ace_soft_shadows_declare(const uint8_t key[32], const uint8_t (*digests)[32], uint32_t count,",
        "                                const uint8_t *edge_texels);",
        "",
    ]


def _enhancement_soft_shadow_call() -> list[str]:
    """The one declaration call sr_register_all makes; nothing without the part. Never gated by
    SR_EXPERIMENTAL_60HZ: the part has its own SR_ACE key, read by the runtime."""
    if not ENHANCEMENT_SOFT_SHADOWS:
        return []
    return [f"    (void)nk_ace_soft_shadows_declare(nk_ace_shadow_key, nk_ace_shadow_digest, "
            f"{len(ENHANCEMENT_SOFT_SHADOWS)}u, nk_ace_shadow_edge);"]


def _enhancement_store_lines() -> list[str]:
    """The run-time half of store sites and ``requires``: one table row per site that keeps
    state, the stock-value check of a store, and the gate of a dependent site."""
    if not ENHANCEMENT_STORE_SITES:
        return []
    index = {row["id"]: i for i, row in enumerate(ENHANCEMENT_STORE_SITES)}
    out = [
        "/* Enhancement store sites. */",
        "typedef struct {",
        "    const char *id; uint32_t pc; int is_float;",
        "    unsigned nstock; const uint32_t *stock; const uint32_t *scaled;",
        "    unsigned nreq; const unsigned *req;",
        "    uint32_t applied; int gated;",
        "    unsigned ndigest; const unsigned char (*digest)[32]; double factor;",
        "    int has_last; uint32_t last_bits, last_scaled;",
        "} NkEnhSite;",
    ]
    keyed = any(row["digests"] for row in ENHANCEMENT_STORE_SITES)
    if keyed:
        if ENHANCEMENT_STORE_KEY is None:
            raise ValueError("stock_value_digests need the executable's digest key")
        out.append("static const unsigned char nk_enh_key[32] = {"
                   + _c_bytes(ENHANCEMENT_STORE_KEY) + "};")
    rows = []
    for i, row in enumerate(ENHANCEMENT_STORE_SITES):
        stock, scaled, req, digest = "0", "0", "0", "0"
        if row["digests"]:
            digest = f"nk_enh_digest_{i}"
            out.append(f"static const unsigned char {digest}[][32] = {{"
                       + ", ".join("{" + _c_bytes(bytes.fromhex(d)) + "}"
                                   for d in row["digests"]) + "};")
        if row["pairs"]:
            stock, scaled = f"nk_enh_stock_{i}", f"nk_enh_scaled_{i}"
            out.append(f"static const uint32_t {stock}[] = "
                       f"{{{', '.join(f'0x{a:08x}u' for a, _b in row['pairs'])}}};")
            out.append(f"static const uint32_t {scaled}[] = "
                       f"{{{', '.join(f'0x{b:08x}u' for _a, b in row['pairs'])}}};")
        if row["requires"]:
            req = f"nk_enh_req_{i}"
            out.append(f"static const unsigned {req}[] = "
                       f"{{{', '.join(f'{index[name]}u' for name in row['requires'])}}};")
        rows.append(f'    {{"{row["id"]}", 0x{row["pc"]:08x}u, {int(row["float"])}, {len(row["pairs"])}u, '
                    f'{stock}, {scaled}, {len(row["requires"])}u, {req}, 0u, 0, '
                    f'{len(row["digests"])}u, {digest}, {row["factor"]!r}, 0, 0u, 0u}},')
    out += ["static NkEnhSite nk_enh_sites[] = {", *rows, "};"]
    if keyed:
        out += [
            "/* A published package keeps only keyed digests of the values a store site may store",
            " * (docs/ENHANCEMENT_CONTRACT.md section 5.1): HMAC-SHA-256 under the executable's key over",
            " * the tag \"stock value\" and a NUL, the site id and a NUL, and the stored 32 bits, little-endian. */",
            "void sr_vfpu_sha256(const uint8_t *data, size_t size, uint8_t digest[32]);",
            "static int nk_enh_digest_match(const NkEnhSite *e, uint32_t bits) {",
            "    unsigned char inner[64 + 96], outer[64 + 32], mac[32];",
            "    size_t n = 12u, id = strlen(e->id), i;",
            "    unsigned k;",
            "    if (id > 64u) return 0;",
            "    for (i = 0; i < 64u; i++) {",
            "        unsigned char b = i < 32u ? nk_enh_key[i] : 0u;",
            "        inner[i] = (unsigned char)(b ^ 0x36u); outer[i] = (unsigned char)(b ^ 0x5cu);",
            "    }",
            "    memcpy(inner + 64, \"stock value\", 11); inner[64 + 11] = 0;",
            "    memcpy(inner + 64 + n, e->id, id); n += id; inner[64 + n++] = 0;",
            "    for (i = 0; i < 4u; i++) inner[64 + n++] = (unsigned char)(bits >> (8u * i));",
            "    sr_vfpu_sha256(inner, 64u + n, outer + 64);",
            "    sr_vfpu_sha256(outer, sizeof outer, mac);",
            "    for (k = 0; k < e->ndigest; k++) if (memcmp(mac, e->digest[k], 32) == 0) return 1;",
            "    return 0;",
            "}",
            "/* The stored value scaled as the package builder scales a declared stock value: an f32",
            " * times the site's factor, rounded once; an s32 doubled. 0 when the result leaves the range. */",
            "static int nk_enh_scale(const NkEnhSite *e, uint32_t bits, uint32_t *out) {",
            "    if (e->is_float) {",
            "        float f, g;",
            "        memcpy(&f, &bits, sizeof f);",
            "        g = (float)((double)f * e->factor);",
            "        if (!isfinite(f) || !isfinite(g)) return 0;",
            "        memcpy(out, &g, sizeof g);",
            "        return 1;",
            "    }",
            "    {",
            "        int64_t v = (int64_t)(int32_t)bits * 2;",
            "        if (v < -2147483648LL || v > 2147483647LL) return 0;",
            "        *out = (uint32_t)(int32_t)v;",
            "        return 1;",
            "    }",
            "}",
        ]
    out += [
        "static int nk_enh_stopped;",
        "static void nk_enh_text(const NkEnhSite *e, uint32_t bits, char *out, size_t n) {",
        "    if (e->is_float) { float f; memcpy(&f, &bits, sizeof f); snprintf(out, n, \"%.9g\", (double)f); }",
        "    else snprintf(out, n, \"%d\", (int)(int32_t)bits);",
        "}",
        "uint32_t nk_enh_store(unsigned site, uint32_t bits) {",
        "    NkEnhSite *e = &nk_enh_sites[site];",
        "    char a[40], b[40];",
        "    unsigned k = 0;",
        "    uint32_t scaled = 0;",
        "    int stock = 0;",
        *([
            "    if (e->ndigest > 0u) {",
            "        if (e->has_last && e->last_bits == bits) { stock = 1; scaled = e->last_scaled; }",
            "        else if (nk_enh_digest_match(e, bits) && nk_enh_scale(e, bits, &scaled)) {",
            "            stock = 1; e->has_last = 1; e->last_bits = bits; e->last_scaled = scaled;",
            "        }",
            "    } else",
        ] if keyed else []),
        "    {",
        "        for (k = 0; k < e->nstock; k++) if (e->stock[k] == bits) break;",
        "        if (k < e->nstock) { stock = 1; scaled = e->scaled[k]; }",
        "    }",
        "    if (!stock) {",
        "        nk_enh_text(e, bits, a, sizeof a);",
        '        fprintf(stderr, "ENHANCEMENT_DATA_MISMATCH: site %s at 0x%08x stores %s (0x%08x), '
        "not one of the package's stock values; the run stops here\\n\", "
        "e->id, (unsigned)e->pc, a, (unsigned)bits);",
        "        nk_enh_stopped = 1;",
        "        exit(1);",
        "    }",
        "    if (e->applied < 16u) {",
        "        nk_enh_text(e, bits, a, sizeof a);",
        "        nk_enh_text(e, scaled, b, sizeof b);",
        '        fprintf(stderr, "ENHANCEMENT_DATA_APPLIED: site %s at 0x%08x: %s -> %s\\n", '
        "e->id, (unsigned)e->pc, a, b);",
        "    } else if (e->applied == 16u) {",
        '        fprintf(stderr, "ENHANCEMENT_DATA_APPLIED: site %s: later applications are not logged\\n", e->id);',
        "    }",
        "    if (e->applied != 0xffffffffu) e->applied++;",
        "    return scaled;",
        "}",
        "int nk_enh_ready(unsigned site) {",
        "    NkEnhSite *e = &nk_enh_sites[site];",
        "    unsigned k;",
        "    for (k = 0; k < e->nreq; k++) {",
        "        const NkEnhSite *r = &nk_enh_sites[e->req[k]];",
        "        if (r->applied == 0u) {",
        "            if (!e->gated) {",
        "                e->gated = 1;",
        '                fprintf(stderr, "ENHANCEMENT_SITE_GATED: site %s at 0x%08x runs stock: %s has not applied\\n", '
        "e->id, (unsigned)e->pc, r->id);",
        "            }",
        "            return 0;",
        "        }",
        "    }",
        "    return 1;",
        "}",
        "static void nk_enh_report_unreached(void) {",
        "    static int reported;",
        "    unsigned i;",
        "    if (nk_enh_stopped || reported) return;",
        "    reported = 1;",
        "    for (i = 0; i < sizeof nk_enh_sites / sizeof nk_enh_sites[0]; i++) {",
        "        const NkEnhSite *e = &nk_enh_sites[i];",
        "        if ((e->nstock > 0u || e->ndigest > 0u) && e->applied == 0u)",
        '            fprintf(stderr, "ENHANCEMENT_DATA_SITE_NOT_REACHED: site %s at 0x%08x stored no value '
        'in this run; whatever it should have rescaled stayed stock\\n", e->id, (unsigned)e->pc);',
        "    }",
        "}",
        "/* With the toggle on, a store site that never runs is reported when the process ends:",
        " * at an ordinary exit (atexit) and on the runtime's _Exit paths (sr_at_process_end). */",
        "void sr_at_process_end(void (*report)(void));",
        "void nk_enh_sites_start(void) {",
        "    static int registered;",
        "    if (nk_enhancement_on() && !registered) {",
        "        registered = 1;",
        "        (void)atexit(nk_enh_report_unreached);",
        "        sr_at_process_end(nk_enh_report_unreached);",
        "    }",
        "}",
        "/* End of enhancement store sites. */",
        "",
    ]
    return out


def _number_enhancement_store_sites() -> None:
    """Number the resolved sites that keep run-time state; their rewrites carry the index."""
    ENHANCEMENT_STORE_SITES.clear()
    index: dict[str, int] = {}
    for addr, site in sorted(ENHANCEMENT_SITES.items()):
        rw = site["rewrite"]
        if "stock_values" not in rw and "stock_value_digests" not in rw and "requires" not in rw:
            continue
        if site["id"] not in index:
            index[site["id"]] = len(ENHANCEMENT_STORE_SITES)
            ENHANCEMENT_STORE_SITES.append({
                "id": site["id"], "pc": addr, "float": rw["kind"] == "scale_f_store",
                "pairs": [tuple(pair) for pair in rw.get("stock_values", ())],
                "requires": list(rw.get("requires", ())),
                "digests": list(rw.get("stock_value_digests", ())),
                "factor": float(rw.get("factor", 2.0)),
            })
            for note in enhancement_package.store_value_overlaps(site["id"], rw):
                sys.stderr.write(f"warning: enhancement {note}\n")
        rw["site_index"] = index[site["id"]]
    ENHANCEMENT_PHASE_STEPS.clear()
    ENHANCEMENT_LAUNCH_SITES.clear()
    for addr, site in sorted(ENHANCEMENT_SITES.items()):
        rw = site["rewrite"]
        if "half_step" in rw:
            step = float(rw["half_step"])
            if step not in ENHANCEMENT_PHASE_STEPS:
                ENHANCEMENT_PHASE_STEPS.append(step)
            rw["phase_table"] = ENHANCEMENT_PHASE_STEPS.index(step)
        if rw["kind"] == "launch_from_rest":
            rw["launch_index"] = len(ENHANCEMENT_LAUNCH_SITES)
            ENHANCEMENT_LAUNCH_SITES.append({"id": site["id"], "pc": addr})


def _enhancement_phase_lines() -> list[str]:
    """The run-time half of gate_30hz_phase: one table per 60 Hz step of the times a state can
    read, and the lookup. Emitted only for a package that has such a site."""
    if not ENHANCEMENT_PHASE_STEPS:
        return []
    out = [
        "/* Enhancement phase tables (docs/ENHANCEMENT_CONTRACT.md section 9.2): every time a state can",
        " * read, as its own float32 sum of the 60 Hz step from zero. After n0 + k updates the time is",
        " * exactly a0 + k*delta, for 0 <= k <= count, and a1 is the last of them. */",
        "typedef struct { uint32_t n0, count; double a0, a1, delta; } NkEnhPhaseRun;",
    ]
    tables = []
    for i, step in enumerate(ENHANCEMENT_PHASE_STEPS):
        runs = enhancement_package.phase_runs(step)
        rows = ", ".join(f"{{{n0}u, {count}u, {a0!r}, {a1!r}, {delta!r}}}" for n0, count, a0, a1, delta in runs)
        out.append(f"static const NkEnhPhaseRun nk_enh_phase_runs_{i}[] = {{{rows}}};")
        tables.append(f"    {{nk_enh_phase_runs_{i}, {len(runs)}u, {step!r}}},")
    out += [
        "static const struct { const NkEnhPhaseRun *runs; unsigned count; double step; } nk_enh_phase_tables[] = {",
        *tables,
        "};",
        "/* 1 when the time is the state's time after an odd number of updates, 0 after an even number.",
        " * The match is exact, so the rounding of the state's own sum cannot move a phase. A time the",
        " * state does not reach by adding the step from zero reads as 0, so the site runs its stock",
        " * instruction, and is reported once per site. */",
        "int nk_enhancement_phase_odd(int *reported, const char *site, uint32_t pc, uint32_t time_bits,",
        "                             unsigned table) {",
        "    const NkEnhPhaseRun *runs = nk_enh_phase_tables[table].runs;",
        "    unsigned i;",
        "    float t;",
        "    double x;",
        "    memcpy(&t, &time_bits, sizeof t);",
        "    x = (double)t;",
        "    for (i = 0; i < nk_enh_phase_tables[table].count; i++) {",
        "        if (x >= runs[i].a0 && x <= runs[i].a1) {",
        "            double k = (x - runs[i].a0) / runs[i].delta;",
        "            if (k == floor(k)) return (int)((runs[i].n0 + (uint32_t)k) & 1u);",
        "            break;",
        "        }",
        "    }",
        "    if (!*reported) {",
        "        *reported = 1;",
        '        fprintf(stderr, "ENHANCEMENT_PHASE_KEPT: site %s at 0x%08x read the time %.9g, which its state "',
        '                "does not reach by adding %.9g from zero; it runs its stock instruction\\n", site,',
        "                (unsigned)pc, (double)t, nk_enh_phase_tables[table].step);",
        "    }",
        "    return 0;",
        "}",
        "/* End of enhancement phase tables. */",
        "",
    ]
    return out


def _enhancement_launch_lines() -> list[str]:
    """The run-time half of launch_from_rest_60hz: the calls made and the maps applied, per site,
    and the report of a site whose call was not followed by its map."""
    if not ENHANCEMENT_LAUNCH_SITES:
        return []
    rows = [f'    {{"{row["id"]}", 0x{row["pc"]:08x}u, 0u, 0u}},' for row in ENHANCEMENT_LAUNCH_SITES]
    return [
        "/* Enhancement launch sites (docs/ENHANCEMENT_CONTRACT.md section 9.2). */",
        "static struct { const char *id; uint32_t pc; uint32_t made, mapped; } nk_enh_launch_sites[] = {",
        *rows,
        "};",
        "/* A launch map follows its call in the same statement. When the call does not come back to it",
        " * (the callee blocked or left by another route), or a guest access of the map faulted, the",
        " * velocity keeps what the call left: say so at the end of the run, at an ordinary exit",
        " * (atexit) and on the runtime's _Exit paths (sr_at_process_end). */",
        "void sr_at_process_end(void (*report)(void));",
        "static void nk_enh_launch_report(void) {",
        "    static int reported;",
        "    size_t i;",
        "    if (reported) return;",
        "    reported = 1;",
        "    for (i = 0; i < sizeof nk_enh_launch_sites / sizeof nk_enh_launch_sites[0]; i++) {",
        "        if (nk_enh_launch_sites[i].made != nk_enh_launch_sites[i].mapped) {",
        '            fprintf(stderr, "ENHANCEMENT_LAUNCH_NOT_MAPPED: site %s at 0x%08x: %u of %u call(s) were not "',
        '                    "followed by the launch map; the velocity they left kept its stock value\\n",',
        "                    nk_enh_launch_sites[i].id, (unsigned)nk_enh_launch_sites[i].pc,",
        "                    (unsigned)(nk_enh_launch_sites[i].made - nk_enh_launch_sites[i].mapped),",
        "                    (unsigned)nk_enh_launch_sites[i].made);",
        "        }",
        "    }",
        "}",
        "void nk_enhancement_launch_begin(unsigned site) {",
        "    static int registered;",
        "    if (!registered) {",
        "        registered = 1;",
        "        (void)atexit(nk_enh_launch_report);",
        "        sr_at_process_end(nk_enh_launch_report);",
        "    }",
        "    nk_enh_launch_sites[site].made++;",
        "}",
        "void nk_enhancement_launch_done(unsigned site) { nk_enh_launch_sites[site].mapped++; }",
        "/* End of enhancement launch sites. */",
        "",
    ]


def write_funcs_header(path, emitted, resume_owners=None, runtime_modules=(), renames=None,
                       enhancement=False, options=None):
    """Write the shared generated declarations with the runtime ABI contract."""
    options = _options_for_call(options)
    if resume_owners is None:
        resume_owners = {}
    renames = renames or {}
    with open(path, "w", encoding="ascii", newline="\n") as f:
        f.write("#ifndef RECOMP_FUNCS_H\n#define RECOMP_FUNCS_H\n")
        if options.null_page_guard:
            f.write("#define SR_NULL_PAGE_GUARD 1\n")
        f.write('#include "recomp.h"\n\n')
        f.write("#ifndef SR_CPUSTATE_ABI_VERSION\n")
        f.write('#error "generated functions require SR_CPUSTATE_ABI_VERSION"\n')
        f.write(f"#elif SR_CPUSTATE_ABI_VERSION != {CPU_STATE_ABI_VERSION}u\n")
        f.write(
            f'#error "generated functions require CpuState ABI version {CPU_STATE_ABI_VERSION}u"\n'
        )
        f.write("#endif\n\n")
        for a in emitted:
            symbol = entry_symbol(a, resume_owners)
            f.write(f"void {renames.get(symbol, symbol)}(CpuState *s);\n")
        for module in runtime_modules:
            name = (module.name if module.name.isascii()
                    else _ascii_module_comment(module.name))
            f.write(f"\n/* runtime-placed module {name} */\n")
            f.write(f"extern uint32_t {module.base_symbol};\n")
            for a, _nwords in module.functions:
                f.write(f"void {module.prefix}_{a:08x}(CpuState *s);\n")
        if enhancement:
            # Enhancement-package builds only: rewritten sites run their stock form
            # unless SR_EXPERIMENTAL_60HZ=1 opts in at launch, and gated sites run on
            # even logic updates, counted at the package's update_boundary, so they
            # keep alternating when an update takes more than one vblank.
            f.write("\nint nk_enhancement_on(void);\n")
            f.write("extern uint32_t nk_enhancement_updates;\n")
            f.write("static inline int nk_enhancement_gate_30hz(void) "
                    "{ return (nk_enhancement_updates & 1u) == 0u; }\n")
            if ENHANCEMENT_STOCK_INTERVAL is not None:
                # A version 2 package: the update's place in its block of k, 0 to k - 1.
                f.write("extern uint32_t nk_enhancement_phase;\n")
                f.write("static inline double nk_enh_decay2(double k) { return k / (1.0 + sqrt(1.0 - k)); }\n")
            f.write("void nk_enhancement_factor_kept(int *reported, const char *site, uint32_t pc, "
                    "float value);\n")
            if ENHANCEMENT_PHASE_STEPS:
                f.write("int nk_enhancement_phase_odd(int *reported, const char *site, uint32_t pc, "
                        "uint32_t time_bits, unsigned table);\n")
            if ENHANCEMENT_LAUNCH_SITES:
                f.write("void nk_enhancement_launch_begin(unsigned site);\n")
                f.write("void nk_enhancement_launch_done(unsigned site);\n")
            if ENHANCEMENT_STORE_SITES:
                f.write("uint32_t nk_enh_store(unsigned site, uint32_t bits);\n")
                f.write("int nk_enh_ready(unsigned site);\n")
        f.write("#endif\n")


#: GPRs a call leaves alone: a value known before it is known after it.
_CALL_SAVED_GPRS = frozenset({16, 17, 18, 19, 20, 21, 22, 23, 29, 30})
#: VFPU encodings `_gpr_writes` does not classify. None of them writes a GPR.
_VFPU_OPCODES = frozenset({0x18, 0x19, 0x1B, 0x34, 0x36, 0x37, 0x3C, 0x3F})
#: Stores to guest memory: a known address loses whatever value was known there.
_STORE_OPCODES = frozenset({0x28, 0x29, 0x2A, 0x2B, 0x2E, 0x39, 0x3A, 0x3D, 0x3E})


#: A pseudo-register the walk keeps while no path to a word has loaded $sp from anything but
#: the frame's own slot. The meet keeps it only where every path does.
_OWN_SP = -1
#: A pseudo-register the walk keeps while, on every path to a word, $sp holds no sum or
#: difference of registers the walk does not know (`addu sp, sp, v1`, #3576). A later write
#: of a known value or `move sp, reg` gives it back, as an alloca's epilogue does.
_HELD_SP = -2
#: Where the walk keeps a GPR's known value, as opposed to its offset from the entry $sp: the
#: value of GPR ``r`` is at ``_KNOWN + r``, set by `addiu`/`addi`, `lui`, `ori` and moves. A
#: call forgets every one; the meet keeps one only where every path agrees on it (#3858).
_KNOWN = 0x100
#: _LOADED + r: a pseudo-register the walk keeps while, on every path to a word, GPR r holds a
#: word loaded from memory that is no offset known here, or a copy of one. Writing it to $sp
#: (`move sp, a1`, `addiu sp, a1, imm`) is a load of $sp in two steps, as a context switch that
#: reads the other stack's pointer from a global makes it.
_LOADED = 64
#: _UNLOADED + r: a pseudo-register the walk keeps, for the registers a move into $sp can read
#: (_sp_move_sources), while on no path to a word GPR r holds such a loaded word. With neither
#: this nor _LOADED + r, some ways to the word loaded one and others did not, or r holds a copy
#: of $sp that may be another stack's (#5961). Only the walk's third pass (_sp_notes) keeps it.
_UNLOADED = 128
#: Pseudo-registers _sp_notes keeps while no path to a word has run a write that may leave the
#: frame (_STAYED: the walk's foreign words), nor, for _HOME, a move of a register it did not load
#: that may take $sp above the entry $sp.
_STAYED, _HOME = -3, -4


def _moves_into_sp(w):
    """True when ``w`` copies a register other than $sp into $sp, with or without an offset
    (_copy_source). These are the writes that move a loaded word to $sp."""
    return (w is not None and (rd(w) if w >> 26 == 0 else rt(w)) == 29
            and _copy_source(w) not in (0, 29))


def _copy_source(w):
    """The register ``w`` copies into the one it writes, or 0 when it copies none: the source of
    an `addiu` or `addi`, which may add an offset, of an `ori` or `xori` with 0, of a sum,
    difference, `or` or `xor` with $zero, of an `and` or `or` of a register with itself, or of a
    shift by 0. sr_copy_source in src/rt/recomp.h is the same list for the interpreter."""
    op, fn = w >> 26, w & 0x3F
    if op in (0x08, 0x09) or op in (0x0D, 0x0E) and not w & 0xFFFF:
        return rs(w)
    if op != 0:
        return 0
    if fn in (0x20, 0x21, 0x25, 0x26) and 0 in (rs(w), rt(w)):
        return rs(w) or rt(w)
    if fn in (0x22, 0x23) and rt(w) == 0 or fn in (0x24, 0x25) and rs(w) == rt(w):
        return rs(w)
    return rt(w) if fn in (0x00, 0x02, 0x03) and not w & 0x03E007C0 else 0


def _sp_move_sources(elf, insns):
    """The registers whose loaded word can reach $sp through copies: the source of each move
    into $sp in the body, and of each copy into one of those. Empty when the body loads no word
    into any of them and has no way to another stack whose $sp it could copy, so no two ways can
    differ (#5961)."""
    words = [w for w in (read32(elf, addr) for addr in insns) if w is not None]
    sources = {_copy_source(w) for w in words if _moves_into_sp(w)}
    copies = [((rd(w) if w >> 26 == 0 else rt(w)), _copy_source(w)) for w in words
              if sources and _copy_source(w) not in (0, 29)]
    while found := {source for target, source in copies if target in sources} - sources:
        sources |= found
    return frozenset(sources if any(w >> 26 == 0x23 and rt(w) in sources | {29}
                                    or _writes_sp_from_registers(w) for w in words) else ())


def _writes_sp_from_registers(w, regs=None):
    """True when ``w`` is add, addu, sub or subu into $sp from two registers, neither $zero,
    other than an alloca's ``subu sp, sp, reg`` (or ``sub``).

    An alloca or a VLA only lowers $sp inside the body's frame, and its epilogue frees it
    (`move sp, fp`, or a reload of the saved $sp), so it is an ordinary frame adjustment: it
    keeps the restore, and a census build still wraps the body (review of #3589 at 6cbb327).

    ``regs`` is what the frame walk knows of the GPRs' values before ``w`` once every path has
    met (_frame_step's ``before``). A ``subu sp, sp, reg`` whose register holds the same
    negative value on every path (_raises_sp_by_a_known_register) is no alloca: it
    moves $sp up, as eh_return's ``addu sp, sp, v1`` does, so it is such a write (#3858).
    """
    if (w is not None and w >> 26 == 0 and w & 0x3F in (0x20, 0x21, 0x22, 0x23)
            and rd(w) == 29 and 0 not in (rs(w), rt(w))
            and not (rs(w) == 29 and w & 0x3F in (0x22, 0x23))):
        return True
    return _raises_sp_by_a_known_register(w, regs)


def _subtracts_from_sp(w):
    """True when ``w`` is ``subu sp, sp, reg`` (or ``sub``), reg neither $zero nor $sp."""
    return (w is not None and w >> 26 == 0 and w & 0x3F in (0x22, 0x23)
            and rd(w) == 29 and rs(w) == 29 and rt(w) not in (0, 29))


def _gives_a_known_value(w):
    """True when ``w`` gives a GPR a value the frame walk knows from ``w`` alone (_KNOWN):
    `lui`, or `addiu`/`addi`/`ori` or a move from $zero. Every known value starts at one."""
    if w is None:
        return False
    op = w >> 26
    if op == 0:
        return w & 0x3F in (0x21, 0x25) and rs(w) == rt(w) == 0 and rd(w) != 0
    return rt(w) != 0 and (op == 0x0F or (op in (0x08, 0x09, 0x0D) and rs(w) == 0))


def _may_raise_sp_by_a_known_register(elf, insns):
    """True when the body at ``insns`` has a ``subu sp, sp, reg`` and a word that starts a
    known value (_gives_a_known_value), so the frame walk may find the subu raising $sp
    (_raises_sp_by_a_known_register). A body without both is an alloca's, and its walk would
    find no exit of the guest's."""
    words = [read32(elf, addr) for addr in insns]
    return any(map(_subtracts_from_sp, words)) and any(map(_gives_a_known_value, words))


def _raises_sp_by_a_known_register(w, regs):
    """True when ``w`` is ``subu sp, sp, reg`` (or ``sub``) and ``regs``, the frame walk's
    state before it, knows reg's value and that it is negative: the word moves $sp up by the
    value's magnitude (#3858). A register the walk does not know keeps the alloca's reading,
    so a body whose sizes are computed, as an alloca's are, is emitted as before.
    """
    return (regs is not None and _subtracts_from_sp(w)
            and regs.get(_KNOWN + rt(w), 0) & 0x80000000 != 0)


def _adjusts_sp_by_register(w):
    """True when ``w`` is ``addu sp, sp, reg`` or ``add`` (either operand order): a register
    write of $sp that moves it by a register's value rather than setting it.

    It is checked as it runs, but on its own terms (_sp_load_check): a move down is an alloca
    by a negative size, and a move up that stays below the entry $sp frees one, so both stay in
    the frame and keep the restore (third review of #3589). Only a move to or above the entry
    $sp, as eh_return's ``addu sp, sp, v1`` makes into an outer frame, leaves it (#3576).
    """
    return (_writes_sp_from_registers(w) and w & 0x3F in (0x20, 0x21)
            and 29 in (rs(w), rt(w)))


def _walk_writes(w):
    """The GPRs ``w`` writes, as the frame walk counts them."""
    written = _gpr_writes(w)
    if written is None:
        # A transfer in a delay slot. effect() refuses it later.
        return frozenset(range(32))
    if written == "unknown":
        op = w >> 26
        return (frozenset({rt(w)}) if op == 0x12 else
                frozenset() if op in _VFPU_OPCODES else frozenset(range(32)))
    return written


def _frame_step(w, regs, slots, before=None):
    """One non-control word's effect on the values known as offsets from the entry $sp, and on
    the known values of GPRs (_KNOWN).

    ``before`` is what the walk knows of the GPRs' values before ``w`` on every path
    (_sp_exit_walk's first pass), the only reading by which a ``subu sp, sp, reg`` raises $sp
    (_raises_sp_by_a_known_register). ``regs``'s own _KNOWN entries may not have met every
    path yet, so they decide no write of $sp (#3858, review of #3873)."""
    raises_sp = _writes_sp_from_registers(w, before)
    regs, slots = dict(regs), dict(slots)
    op, fn = w >> 26, w & 0x3F
    displacement = s16(w & 0xFFFC) if op in (0x3A, 0x3D, 0x3E) else s16(w)
    offset = (regs[rs(w)] + displacement) & 0xFFFFFFFF if rs(w) in regs else None
    target, value, from_reg = None, None, None
    if op in (0x08, 0x09):
        target, value, from_reg = rt(w), offset, rs(w)
    elif op == 0x23:
        target, value = rt(w), slots.get(offset)
        # The frame's own slot: read through the $fp this body bound, where it saved $sp.
        if rt(w) == 29 and (rs(w) != 30 or offset not in slots):
            regs.pop(_OWN_SP, None)
    elif op == 0 and fn in (0x21, 0x25) and 0 in (rs(w), rt(w)):
        from_reg = rs(w) or rt(w)
        target, value = rd(w), regs.get(from_reg)
    elif _copy_source(w):
        # Any other copy hands a loaded word on, but the walk keeps no offset through it.
        target, from_reg = rd(w) if op == 0 else rt(w), _copy_source(w)
    known = None
    source = 0 if rs(w) == 0 else regs.get(_KNOWN + rs(w))
    if op in (0x08, 0x09) and source is not None:
        known = (source + s16(w)) & 0xFFFFFFFF
    elif op == 0x0F:
        known = (w & 0xFFFF) << 16
    elif op == 0x0D and source is not None:
        known = source | (w & 0xFFFF)
    elif op == 0 and fn in (0x21, 0x25) and 0 in (rs(w), rt(w)):
        known = 0 if rs(w) == rt(w) == 0 else regs.get(_KNOWN + (rs(w) or rt(w)))
    # A word this body loaded and knows nothing of, or a copy of one, moved into $sp: a switch.
    loaded = value is None and target and (
        op == 0x23 or (from_reg is not None and _LOADED + from_reg in regs))
    if loaded and target == 29 and op != 0x23:
        regs.pop(_OWN_SP, None)
    if op in _STORE_OPCODES and offset is not None:
        width = 16 if op in (0x3D, 0x3E) else 4
        # The entry $sp's alignment is unknown: svl.q may write twelve bytes below its
        # address, while svr.q and sv.q write forward. Offsets and slots wrap at 32 bits.
        first = (offset - 12) & 0xFFFFFFFF if op == 0x3D and not (w & 2) else offset
        for slot in [slot for slot in slots
                     if (slot - first) & 0xFFFFFFFF < width or (first - slot) & 0xFFFFFFFF < 4]:
            del slots[slot]
        if op == 0x2B and rt(w) in regs:
            slots[offset] = regs[rt(w)]
    written = _walk_writes(w)
    for reg in written:
        regs.pop(reg, None)
        regs.pop(_KNOWN + reg, None)
        regs.pop(_LOADED + reg, None)
    if target and value is not None:
        regs[target] = value
    known_target = rd(w) if op == 0 else rt(w)
    if known is not None and known_target:
        regs[_KNOWN + known_target] = known
    if loaded and target != 29:
        regs[_LOADED + target] = 0
    if 29 in written:
        if raises_sp:
            regs.pop(_HELD_SP, None)
        elif 29 in regs or (op == 0 and fn in (0x21, 0x25) and 0 in (rs(w), rt(w))):
            regs[_HELD_SP] = 0
    return regs, slots


def guest_sp_exits(elf, start, insns, labels, ranges, edges=None):
    """The exits of a body that leave $sp as the guest set it (#1892, #1935)."""
    return _sp_exit_walk(elf, start, insns, labels, ranges=ranges, edges=edges)[0]


def _loads_foreign_sp(w, regs, slots):
    """True when ``w`` loads $sp from anything but the frame's own slot, or moves a word this
    body loaded into $sp (_frame_step's test)."""
    return (w is not None and (w >> 26 == 0x23 and rt(w) == 29 or _moves_into_sp(w))
            and _OWN_SP not in _frame_step(w, {**regs, _OWN_SP: 0}, slots)[0])


@dataclass
class _SpNotes:
    """What a body's emission needs beyond the sets of _sp_exit_walk, for the two shapes that
    only the run decides (#5961). ``again`` and ``mixed`` are empty for every other body.

    ``again`` holds the writes that set $sp (_sets_sp) that a path reaches after one that may
    have left the frame, and from which the body may still hand on: such a word may bring it
    back into the frame, and a TAIL transfer's record says whether it did. A return leaves $sp
    to the guest either way, so an epilogue's `move sp, fp` is not one. ``later`` says that some
    path may set $sp again after such a write, wherever it leads and with a computed jump taken
    to reach every label: the stack census keeps the run-time verdict for such a body. ``above``
    holds the moves into $sp of a register the body did not load that may take $sp above the
    entry $sp, from where a later one may come back too. ``mixed`` holds the moves into $sp of a
    register that holds a loaded word on some ways to it and not on others.
    ``sources`` are the registers such a word can come from, and ``loads`` the words that load
    one of them. ``copies`` are the copies of $sp into one of them that a path reaches after it
    may have left the frame: on another stack such a copy counts as a loaded word, since moving
    it into $sp from the frame leaves the frame again. ``links`` maps a transfer that links in one to it, and ``calls`` are the calls.
    ``foreign`` is _sp_exit_walk's third set. The walk's own pass puts in ``mixed`` every move
    that may belong there, and _sp_notes those that do.
    """
    again: set = dataclass_field(default_factory=set)
    later: bool = False
    above: set = dataclass_field(default_factory=set)
    mixed: set = dataclass_field(default_factory=set)
    loads: set = dataclass_field(default_factory=set)
    copies: set = dataclass_field(default_factory=set)
    links: dict = dataclass_field(default_factory=dict)
    calls: set = dataclass_field(default_factory=set)
    sources: frozenset = frozenset()
    foreign: frozenset = frozenset()

    def words(self, elf, insns):
        """The words whose emission carries a check or a mark of this body (_sp_checked_line)."""
        marked = (addr for addr in insns if (w := read32(elf, addr)) is not None
                  and not self.sources.isdisjoint(_walk_writes(w))) if self.mixed else ()
        return frozenset({*self.foreign, *self.again, *(self.above if self.again else ()), *marked})


def _j_leaves_body(addr, target, known, resume_owners, labels):
    """True when the `j` at ``addr`` leaves its body as a TAIL transfer (_emit_j): to an entry, or
    to an address that is no label of the body. An entry's code can be in the body all the same,
    when a branch of the body goes there."""
    return target != addr and (target not in labels
                               or (target in known and target not in resume_owners))


@dataclass(frozen=True)
class _BodyEdges:
    """The edges by which a body leaves for an address that it also holds (#5991).

    A branch into another entry carries the body into that entry's code, so both ways of an
    `if` that join there are in the body. A `j` to the entry, or a word or a call that runs on
    into it (``continuations``, function_flow), still leaves by a TAIL transfer, so the frame
    walk takes each as an exit and not as a way on inside the body. ``labels`` are the labels
    the emitter writes."""
    labels: object
    continuations: dict
    known: object
    resume_owners: dict

    def jumps_out(self, addr, target):
        return (_j_leaves_body(addr, target, self.known, self.resume_owners, self.labels)
                or ADDRESS_SPACE.unrelocated_jump(addr))


def _continuation_exit(target, insns):
    """The exit of a body that runs on into the entry ``target``, as the frame walk names it:
    ``target``, or ~``target`` when the body holds that word too, whose own exit has the address."""
    return ~target if target in insns else target


def _leaves_for_held_code(elf, insns, exits):
    """True when one of a body's ``exits`` leads to an address the body holds (_BodyEdges)."""
    return any(addr < 0 or addr in insns and (w := read32(elf, addr)) is not None
               and w >> 26 == 2 and jump_target(addr, w) in insns for addr in exits)


def _sp_exit_walk(elf, start, insns, labels, work=None, *, ranges, edges=None):
    """(the exits of a body that leave $sp as the guest set it, all of its exits, the
    addresses of the $sp loads and register writes of $sp that made them the guest's).

    A callable body owes its caller the entry $sp, and its exits restore it (F3E). A load of
    $sp from memory is a longjmp or a context switch: it moves into the frame whose $sp it
    loaded, and restoring the entry $sp after it would undo it. So every exit a path through
    such a load reaches leaves $sp to the guest, as a resume body's exits do. The body's
    other exits keep the contract. A frame adjustment (`addiu sp, sp, imm`) or `move sp, fp`
    keeps it too. A load in two steps is such a load as well: a word this body loaded, which
    the walk does not know as an offset, moved into $sp (`lw a1, 0x6148(a0); move sp, a1`),
    the way a stack-swapping coroutine switch reads the other stack's pointer from a global.
    A `move sp, fp` whose $fp this body did not load keeps the contract as before, and a body
    with no `lw sp` whose moves into $sp load nothing gets the answer it had before: none.

    A sum or difference of two registers written to $sp (_writes_sp_from_registers) leaves $sp
    to the guest at the exits it reaches, as such a load does: the `addu sp, sp, v1` in the
    delay slot of GCC's eh_return epilogue moves $sp by the unwinder's adjustment (#3576), and
    so does a ``subu sp, sp, reg`` whose register the walk knows to be negative (#3858). A
    later write of a value known here, or `move sp, reg`, gives the contract back, as the
    `move sp, fp` after an alloca's `subu sp, sp, v0` does. Like a load, such a write is
    checked when it runs (_sp_load_check), and its address is in the third set too: one that
    leaves the frame upwards, as eh_return's does into an outer frame, makes the body's tail
    transfers owe no restore and release the restores recorded before them, and its returns
    say so to the drain. One that stays between where $sp was and the entry $sp frees the
    body's own space and keeps the restore.

    So does freeing an alloca: the body binds $fp from $sp, saves $sp in its frame and
    reloads it through $fp. It must record the entry $sp at its tail transfers, because the
    pieces of the function that follow are entries entered at a lowered $sp, and the first
    restore of a chain is the one that survives. On every path to the load, this body must
    have bound $fp itself and saved the value in that slot, so a piece that uses a frame
    someone else set up, or a switch that rebinds $fp, leaves $sp to the guest.

    The walk follows every path from the entry and keeps what is known as an offset from the
    entry $sp: registers, including copies of $sp, and memory in the frame. A call keeps the
    call-saved registers and the frame; a store through a register not known here is taken
    to miss the frame. A linking branch that is no call (is_linked_call, over ``ranges``, the
    spans function_flow walked) is a branch that writes $ra before its slot: it keeps every
    other register, and one that is a jump (ends_straight_line, #3585) has no not-taken
    path. An exit is the address of a transfer that leaves the body, or the address outside
    the body it falls into. ``edges`` (_BodyEdges) names the transfers that leave for an address
    the body holds too; without it, each goes on inside the body. Whether such a load or write
    really left the frame is known only when it runs: emit_function checks each one there
    (_sp_load_check).

    A computed jump may land on any label, so its state goes to every label. A fan-out that
    cannot change a label is skipped (`hub`, below), which keeps the walk linear in the body
    instead of (computed jumps) x (labels) and leaves every state, push and result as they
    were. `work`, when given, receives the counts: "reach" calls, "fanouts" run in full and
    "skipped".

    Whether a ``subu sp, sp, reg`` raises $sp depends on what the walk knows on every path,
    and a word's first visit may come before the meet has seen them all. So a body that may
    have one (_may_raise_sp_by_a_known_register) is walked twice: the first pass only finds
    the GPR values known before each word, and the second decides every write of $sp from
    those, so the answer does not depend on the order paths are walked in (review of #3873).
    The known values depend on nothing the second pass decides. `work` counts the second.

    A move into $sp of a register that only some ways to it loaded is such a load too, checked
    when it runs with what the way taken left in the register (_sp_notes).
    """
    explicit_sp_write = any(
        ((w := read32(elf, addr)) or 0) >> 26 == 0x23 and rt(w) == 29
        or _writes_sp_from_registers(w)
        for addr in insns
    )
    if not (explicit_sp_write
            or any(_moves_into_sp(read32(elf, addr)) for addr in insns)
            or _may_raise_sp_by_a_known_register(elf, insns)):
        return frozenset(), frozenset(), frozenset()
    may_raise = _may_raise_sp_by_a_known_register(elf, insns)
    known = _sp_known_values(elf, start, insns, labels, ranges, edges) if may_raise else ({}, {})
    maybe = _SpNotes()
    guest, exits, foreign = _sp_walk_pass(elf, start, insns, labels, ranges, known, work, maybe,
                                          edges=edges)[:3]
    if maybe.mixed and (mixed := _sp_notes(elf, start, insns, labels, ranges, known,
                                           edges=edges).mixed):
        guest, exits, foreign = _sp_walk_pass(elf, start, insns, labels, ranges, known, None,
                                              mixed=mixed, edges=edges)[:3]
    # A body whose only $sp writes are moves that load nothing gets the answer it had before
    # #3700: none. A body that may raise $sp by a subu keeps the walk's answer (#3858).
    if not (explicit_sp_write or may_raise or foreign):
        return frozenset(), frozenset(), frozenset()
    return guest, exits, foreign


def _sp_known_values(elf, start, insns, labels, ranges, edges=None):
    """The GPR values known before each word and each delay slot of a body that may raise $sp by
    one of them (_may_raise_sp_by_a_known_register): the first pass of _sp_exit_walk."""
    words, slots = _sp_walk_pass(elf, start, insns, labels, ranges, None, None, edges=edges)[3]
    # A word that is both a delay slot and reached on its own (a branch into a slot) is
    # one address, checked or not as a whole: it keeps only what both ways agree on.
    for addr, before in slots.items():
        if addr + 4 in words:
            met = {k: v for k, v in before.items() if words[addr + 4].get(k) == v}
            slots[addr] = words[addr + 4] = met
    return words, slots


def _sp_notes(elf, start, insns, labels, ranges, known=None, foreign=frozenset(), edges=None):
    """The _SpNotes of a body, by a pass of its own (#5961). ``foreign`` is what _sp_exit_walk
    answered for it.

    The walk lets a computed jump land on every label. That is safe for its answer, but here it
    would join the state of an epilogue's `jr t9`, a tail call with the frame gone, or of a
    context switch's `jr a1`, with that of the code in the frame, and give an ordinary body
    checks it does not need. The emitter makes every computed jump a TAIL transfer (_emit_jr),
    so here it only leaves the body.
    """
    if known is None:
        known = (_sp_known_values(elf, start, insns, labels, ranges, edges)
                 if _may_raise_sp_by_a_known_register(elf, insns) else ({}, {}))
    notes = _SpNotes(sources=_sp_move_sources(elf, insns), foreign=foreign)
    _sp_walk_pass(elf, start, insns, labels, ranges, known, None, notes, exact=True, edges=edges)
    return notes


def _words_leading_to(words: set[int], follows: dict[int, set[int]]) -> set[int]:
    """`words` and every word from which a path leads to one of them, `follows` being the words each
    word follows. A round looks only at the words that the round before added, so a word is looked up
    once (#3462)."""
    found, added = set(words), set(words)
    while added:
        added = {word for at in added for word in follows.get(at, ())} - found
        found |= added
    return found


def _sp_walk_pass(elf, start, insns, labels, ranges, known, work, notes=None,
                  mixed=frozenset(), *, exact=False, edges=None):
    """One pass of _sp_exit_walk: its three sets, and the GPR values known before each word
    and before each delay slot (by its transfer's address) once every path has met.

    ``known`` is those values from a first pass, by which a ``subu sp, sp, reg`` may raise
    $sp; None makes this the first pass, in which none does. ``notes`` receives what _SpNotes
    names, ``exact`` makes this _sp_notes's pass, and ``mixed`` are the moves it found to load
    $sp on some ways only. ``edges`` is _sp_exit_walk's."""
    notes = _SpNotes() if notes is None else notes
    states, pending, guest, exits, foreign = {}, [], set(), set(), set()
    # For notes.again: the word the walk is at, the words from which a path hands on by a TAIL
    # transfer, the words each word follows, and each write that may bring the body back with
    # the word the walk ran it at (the transfer's for a delay slot).
    here, hands_on, follows, again = start, set(), {}, {}
    jumps_away = False    # a computed jump after a write that may have left the frame
    counts = {"reach": 0, "fanouts": 0, "skipped": 0}
    found = ({}, {})

    def fixed(which, addr, regs):
        # which: 0 for a word, 1 for the delay slot of the transfer at addr.
        if known is None:
            found[which][addr] = {k: v for k, v in regs.items() if k >= _KNOWN}
            return None
        return known[which].get(addr, {})

    def undecided(regs, reg):
        return _LOADED + reg not in regs and _UNLOADED + reg not in regs

    def step(addr, w, regs, slots, before):
        # One word's effect (_frame_step), with what it adds to the notes and their keys.
        after, kept = _frame_step(w, regs, slots, before)
        moves, source = _moves_into_sp(w), _copy_source(w)
        left = (_STAYED if exact else _OWN_SP) not in regs
        if exact and _HOME not in regs and _sets_sp(w):
            again[addr] = here
        # A register at a known offset holds no loaded word, but it may hold another stack's $sp.
        if moves and undecided(regs, source) and (left or source not in regs):
            if not exact or source in notes.sources:
                notes.mixed.add(addr)
            if addr in (notes.mixed if exact else mixed):
                foreign.add(addr)
                after.pop(_OWN_SP, None)
        if not exact:
            return after, kept
        if addr in foreign:
            after.pop(_STAYED, None)
            after.pop(_HOME, None)
        elif moves and (after.get(29) is None or 0 < after[29] < 0x80000000):
            notes.above.add(addr)
            after.pop(_HOME, None)
        # The meet of two ways leaves a register with neither mark, and so does a copy of $sp
        # where only the run knows which stack it is on: a copy hands that on.
        copies_mixed = source in notes.sources and undecided(regs, source)
        if left and source == 29 and notes.sources & _walk_writes(w):
            notes.copies.add(addr)
            copies_mixed = True
        for reg in notes.sources & _walk_writes(w):
            after.pop(_UNLOADED + reg, None)
            if _LOADED + reg in after:
                if w >> 26 == 0x23:
                    notes.loads.add(addr)
            elif not copies_mixed:
                after[_UNLOADED + reg] = 0
        return after, kept

    def leave(addr, regs, *, returns=False):
        if not returns:
            hands_on.add(here)
        exits.add(addr)
        if _OWN_SP not in regs or _HELD_SP not in regs:
            guest.add(addr)

    def reach(addr, regs, slots, exit_at=None):
        counts["reach"] += 1
        if addr not in insns:
            leave(addr if exit_at is None else exit_at, regs,
                  returns=exit_at is None and (edges is None or edges.continuations.get(here) != addr))
            return
        if exact:
            follows.setdefault(addr, set()).add(here)
        old = states.get(addr)
        if old is not None:
            regs = {k: v for k, v in regs.items() if old[0].get(k) == v}
            slots = {k: v for k, v in slots.items() if old[1].get(k) == v}
            if (regs, slots) == old:
                return
        states[addr] = (regs, slots)
        pending.append(addr)

    def run_on(addr, step, regs, slots):
        # To the word after the one at ``addr``, and after its delay slot when ``step`` is 8,
        # or out of the body where another entry starts there (a continuation).
        after = addr + step
        if edges is not None and after in insns and edges.continuations.get(addr) == after:
            leave(_continuation_exit(after, insns), regs)
        else:
            reach(after, regs, slots)

    # The meet of every state sent to all labels so far. After a full fan-out of state A each
    # label holds a state at or below A, and states only shrink, so every label is at or
    # below hub. A state at or above hub would leave each of them as it is: reach() would
    # return without a push, and for a label outside the body the exit is recorded already,
    # guest-owned too when _OWN_SP or _HELD_SP (each always 0 while present) is missing, since
    # then it was missing from a state fanned out before.
    hub = None
    reach(start, {29: 0, _OWN_SP: 0, _HELD_SP: 0, **({_STAYED: 0, _HOME: 0} if exact else {}),
                  **{_UNLOADED + reg: 0 for reg in notes.sources}}, {})
    while pending:
        here = addr = pending.pop()
        regs, slots = states[addr]
        w = read32(elf, addr)
        if w is None or is_eret(w):
            continue
        if not is_control(w):
            before = fixed(0, addr, regs)
            if _loads_foreign_sp(w, regs, slots) or _writes_sp_from_registers(w, before):
                foreign.add(addr)
            run_on(addr, 4, *step(addr, w, regs, slots, before))
            continue
        op, fn = w >> 26, w & 0x3F
        pc_read = is_jal_pc_read(addr, w) and not ADDRESS_SPACE.unrelocated_jump(addr)
        linked_branch = is_link(w) and not is_linked_call(elf, addr, w, ranges)
        link_reg = 31 if op == 3 or is_link(w) else 0
        if op == 0 and fn == 0x09:
            link_reg = rd(w)
        if link_reg and _LOADED + link_reg in regs:
            # The link overwrites the loaded word before any read in the slot.
            regs = {reg: offset for reg, offset in regs.items() if reg != _LOADED + link_reg}
        if link_reg in notes.sources:
            regs = {**regs, _UNLOADED + link_reg: 0}
            notes.links[addr] = link_reg
        if (pc_read or linked_branch or (is_link(w) and is_likely(w))) and (31 in regs or _KNOWN + 31 in regs):
            # The link write precedes any read in the slot.
            regs = {reg: offset for reg, offset in regs.items() if reg not in (31, _KNOWN + 31)}
        slot = read32(elf, addr + 4)
        before = fixed(1, addr, regs)
        if _loads_foreign_sp(slot, regs, slots) or _writes_sp_from_registers(slot, before):
            foreign.add(addr + 4)
        after = step(addr + 4, slot, regs, slots, before) if slot is not None else (regs, slots)
        if op == 2 and edges is not None and edges.jumps_out(addr, jump_target(addr, w)):
            leave(addr, after[0])
        elif op == 2:
            reach(jump_target(addr, w), *after, exit_at=addr)
        elif (op == 0 and fn in (0x08, 0x09) and (fn == 0x08 or rd(w) == 0)):
            leave(addr, after[0], returns=fn == 0x08 and rs(w) == 31)
            jumps_away |= rs(w) != 31 and _STAYED not in after[0]
            if rs(w) != 31 and not exact:
                if (hub is not None
                        and all(after[0].get(k) == v for k, v in hub[0].items())
                        and all(after[1].get(k) == v for k, v in hub[1].items())):
                    counts["skipped"] += 1
                else:
                    counts["fanouts"] += 1
                    for label in labels:
                        reach(label, *after)
                    hub = after if hub is None else (
                        {k: v for k, v in hub[0].items() if after[0].get(k) == v},
                        {k: v for k, v in hub[1].items() if after[1].get(k) == v})
        elif pc_read:
            run_on(addr, 8, *after)
        elif op == 3 or (op == 0 and fn == 0x09) or (is_link(w) and not linked_branch):
            kept = {k: v for k, v in after[0].items()
                    if k in _CALL_SAVED_GPRS or k in (_OWN_SP, _HELD_SP, _STAYED, _HOME)
                    or k - _LOADED in _CALL_SAVED_GPRS}
            notes.calls.add(addr)
            for reg in notes.sources:
                # The callee may leave any other register changed: it holds no loaded word.
                if _LOADED + reg not in kept and (
                        reg not in _CALL_SAVED_GPRS or not undecided(after[0], reg)):
                    kept[_UNLOADED + reg] = 0
            run_on(addr, 8, kept, after[1])
            if is_link(w) and is_likely(w):
                run_on(addr, 8, regs, slots)  # annulled slot, no call
        else:
            reach(branch_target(addr, w), *after, exit_at=addr)
            # The `b` idiom still reaches the word after its slot here, as before #3585.
            if not (linked_branch and ends_straight_line(elf, addr, w, ranges)):
                run_on(addr, 8, *((regs, slots) if is_likely(w) else after))
    if again:
        leads_on = _words_leading_to(hands_on, follows)
        notes.again.update(addr for addr, word in again.items() if word in leads_on)
    if exact:
        notes.later = bool(again) or jumps_away and bool(labels) and any(
            _sets_sp(read32(elf, addr)) for addr in insns)
    if work is not None:
        work.update(counts)
    return frozenset(guest), frozenset(exits), frozenset(foreign), found


def _frame_walk_discarded(elf, insns, options, stack_census=False):
    """True when emit_function is certain to throw away the frame walk's answer for a body
    (#3462), so it need not run.

    Its word loop is certain to refuse the body when some word of it is a transfer other than
    `eret` whose delay slot holds a transfer (is_control) or cannot be read. The loop meets that
    word either as a transfer, and delay_slot_lines refuses its slot ("control in delay slot",
    "unreadable delay slot"), or as the slot of the transfer before it, and delay_slot_lines
    refuses the word itself. It is just as certain when some word is one normal_line always
    refuses (_word_never_translates): the loop emits every word of the body through it, in line
    or as a slot, and an enhancement rewrite is added only after the stock line.
    AddressSpace.instruction_word gives such a word back unchanged or refuses it, so the raw words
    decide. An earlier word may refuse first; that is the refusal either way, because what the loop refuses, and in what order, never depends on the walk's
    answer: guest_exits, resumable, stack_census and sp_kept only choose the text of an exit, and
    the $sp-load checks only wrap a line's text. Register promotion reads the checks too (it never
    promotes a checked word), and its try_line and flush count what they do in PROMOTION_STATS,
    which outlives a refusal (the CODEGEN_PROMOTION line), so a body it may promote keeps the walk.
    Nothing else of the answer outlives a refusal, with one exception: under the stack census
    GUEST_SP_ENTRIES records a refused entry of the primary image too, and the census partition
    counts it, so such a body keeps the walk.

    The walk itself can refuse in one place, the relocation of a pseudo-direct `jal .+8`
    (AddressSpace.unrelocated_jump), and it meets the words in its own order. A body with such a
    word whose relocation is refused keeps the walk, so a refusal there comes first as before.
    """
    space = ADDRESS_SPACE
    if options.promote_registers or (stack_census and not space.runtime_module):
        return False
    walk_may_refuse = space.relocations is not None and space.relocations.relocatable
    refused = False
    for addr in insns:
        w = read32(elf, addr)
        if w is None or is_eret(w):
            continue
        if not is_control(w):
            if not refused and _word_never_translates(w, options):
                if not walk_may_refuse:
                    return True
                refused = True
            continue
        if walk_may_refuse and is_jal_pc_read(addr, w):
            try:
                space.unrelocated_jump(addr)
            except Unsupported:
                return False
        if not refused:
            slot = read32(elf, addr + 4)
            refused = slot is None or is_control(slot)
            if refused and not walk_may_refuse:
                return True
    return refused


def guest_owns_entry_sp(elf, start, insns, labels, ranges, edges=None):
    """True when some exit of a body leaves $sp as the guest set it (guest_sp_exits)."""
    return bool(guest_sp_exits(elf, start, insns, labels, ranges, edges))


def _sp_words(elf, words, body):
    """The `jr $ra` words, frames made, frames freed and writes of $sp among ``words`` of ``body``,
    or None where one of them writes $sp in another way or cannot be read."""
    returns, made, freed, written = set(), [], [], set()
    for addr in words:
        w = read32(elf, addr)
        # A callee may return on another stack, even to a frameless caller.
        if (w is None or w >> 26 == 3 and (not is_jal_pc_read(addr, w) or ADDRESS_SPACE.unrelocated_jump(addr))
                or is_link(w) and s16(w) != 1
                or w >> 26 == 0 and w & 0x3F == 0x09 and rd(w) != 0):
            return None
        if is_control(w):
            if addr + 4 not in body:    # a body holds its delay slots
                return None
            if w == 0x03E00008:
                returns.add(addr)
        elif (w >> 16 & 31 == 29 or w >> 11 & 31 == 29) and 29 in _walk_writes(w):
            if w >> 26 not in (0x08, 0x09) or rs(w) != 29:
                return None
            written.add(addr)
            (made if s16(w) < 0 else freed).append((addr, abs(s16(w))))
    return returns, made, freed, written


def _returns_at_entry_sp(elf, start, insns, labels, repeats, edges):
    """True when one look at each word shows that every `jr $ra` leaves with the entry $sp: nothing
    writes $sp, or the code the entry runs straight through makes the only frame, and each free of it
    runs straight out of the body. ``repeats`` is whether a branch leads back to the entry. A piece
    that frees a frame another piece made (#6201) is not such a body. Words that entries share are
    looked at once for all of them."""
    if isinstance(insns, _RegionWords):
        region = insns.region
        if region.sp_words is None:
            region.sp_words = (_sp_words(elf, region.words, region.words),)
        parts = _sp_words(elf, insns.head, insns), region.sp_words[0]
    else:
        parts = (_sp_words(elf, insns, insns),)
    if None in parts:
        return False
    if not any(part[3] for part in parts):
        return True
    made = [frame for part in parts for frame in part[1]]
    if (len(made) != 1 or made[0][0] < start or repeats
            or any(size != made[0][1] for part in parts for _, size in part[2])):
        return False
    for addr in range(start, made[0][0], 4):
        if addr not in insns or addr + 4 in labels or is_control(read32(elf, addr)):
            return False

    def way_out(addr):
        # The transfer that the word at `addr` runs straight to, when it leaves the body.
        while not any(addr in part[0] for part in parts):
            w = read32(elf, addr)
            if is_control(w):
                away = (edges.jumps_out(addr, jump_target(addr, w)) or jump_target(addr, w) not in insns
                        if w >> 26 == 2 else w >> 26 == 0 and w & 0x3F == 0x08)
                return addr if away else None
            addr += 4
            if addr not in insns or addr in labels or any(addr in part[3] for part in parts):
                return None
        return addr

    ends = set()
    for addr in (addr for part in parts for addr, _ in part[2]):
        in_slot = addr - 4 in insns and is_control(read32(elf, addr - 4))
        if in_slot and addr in labels:
            return False    # a branch leads there too
        end = way_out(addr - 4 if in_slot else addr)
        if end is None or not in_slot and (end + 4 in labels or any(end + 4 in part[3] for part in parts)):
            return False
        ends.add(end)
    return all(part[0] <= ends for part in parts)


def emit_host_return(resumable, comment=None, stack_census=False, sp_kept=False, own_sp=False):
    """The single host-exit policy for callable and live-frame resume entries.

    ``sp_kept`` is a guest-owned exit of a body that checks its $sp loads and register writes
    of $sp (_sp_load_check):
    the drain that ran it learns whether one of them left the frame, and the release's bound
    (sr_tail_note_exit). ``own_sp`` is a return that may leave the guest another $sp than
    the entry $sp (not _returns_at_entry_sp): a call whose stack switch a jump cut keeps it (#6201).
    """
    if sp_kept:
        return "sr_tail_note_exit(_sp_kept, _sp_named); return;"
    if resumable:
        return "return;"
    if stack_census:
        # The census wrapper records the actual guest SP before restoring the
        # callable ABI boundary. The ordinary generated path remains unchanged.
        return f"return; /* {comment} */" if comment else "return;"
    if comment:
        return f"s->r[29] = _sp_entry; /* {comment} */\n    return;"
    note = "sr_note_stack_return(s); " if own_sp else ""
    return f"{note}s->r[29] = _sp_entry; return;"


def emit_tail_transfer(target_expr, fn_symbol, resumable, stack_census=False, comment=None,
                       sp_kept=False):
    """A guest TAIL transfer (#855): record it and leave; the invoker drains it.

    The transfer never nests a native call, so a guest loop of tail transfers runs in
    constant host stack. A callable body still owes its entry-SP restore; it travels with
    the transfer and the drain applies it once the chain completes, exactly where the
    nested native return used to apply it. A resume body owes none, and under the stack
    census the wrapper restores after its own drain. ``sp_kept`` is an exit of a body that
    loads $sp or writes it from registers: it owes the restore only while every such load or
    write it ran stayed in its frame
    (``_sp_kept``, _sp_load_check), and ``_sp_named`` is its entry $sp or else the release's
    bound. ``fn_symbol`` keeps a known target's
    direct call (no dispatcher entry); ``None`` keeps a computed or unknown target's
    dispatch, which also keeps that path's timeslice tick and guards.
    """
    fn = fn_symbol if fn_symbol else "NULL"
    suffix = f" /* {comment} */" if comment else ""
    if sp_kept:
        return f"sr_tail_record(s, {target_expr}, {fn}, _sp_named, _sp_kept); return;{suffix}"
    if resumable or stack_census:
        return f"sr_tail_record(s, {target_expr}, {fn}, 0u, 0u); return;{suffix}"
    return f"sr_tail_record(s, {target_expr}, {fn}, _sp_entry, 1u); return;{suffix}"


def _sp_mark(addr, w, notes):
    """The statement that keeps ``_sp_loaded`` true after ``w``, or "": bit r says GPR r holds a
    word the body loaded, a copy of one, or a copy of $sp that may be another stack's
    (sr_sp_may_be_away in src/rt/recomp.h), as the interpreter's SrLoadedWords does."""
    written = notes.sources & _walk_writes(w)
    if not notes.mixed or not written:
        return ""
    mask = sum(1 << reg for reg in written)
    if addr in notes.loads:
        return f"_sp_loaded |= 0x{mask:x}u;"
    clear = f"_sp_loaded &= ~0x{mask:x}u;"
    if notes.again and addr in notes.copies:
        return (f"{clear} if (_sp_kept == SR_TAIL_RELEASES && sr_sp_may_be_away(_sp_entry, {R(29)}, "
                f"_sp_named)) _sp_loaded |= 0x{mask:x}u;")
    source = _copy_source(w)
    if source not in notes.sources:
        return clear
    return f"{{ uint32_t _held = _sp_loaded >> {source} & 1u; {clear} _sp_loaded |= _held * 0x{mask:x}u; }}"


def _sp_checked_line(addr, w, line, indent="    "):
    """``line``, the emission of a word in _BODY_SP_CHECKS, with the verdict it needs
    (_sp_load_check) and, for the shapes of _SpNotes, the return into the frame and the mark
    (#5961)."""
    notes = _BODY_SP_NOTES
    adjust, moved = _adjusts_sp_by_register(w), _moved_word(w)
    if notes is None:
        return _sp_load_check(line, indent, adjust=adjust, moved=moved)
    loads, source = addr in notes.foreign, _copy_source(w) if addr in notes.mixed else None
    if notes.again and _sets_sp(w):
        line = _sp_set_check(line, w, indent, loads=loads, source=source)
    elif loads:
        line = _sp_load_check(line, indent, adjust=adjust, returns=bool(notes.again), source=source,
                              moved=moved)
    mark = _sp_mark(addr, w, notes)
    return f"{line}\n{indent}{mark}" if mark else line


def _sp_line(addr, w, line, checks, indent="    "):
    if addr in checks:
        line = _sp_checked_line(addr, w, line, indent)
    if _replaces_sp(w):
        return (f"{indent}{{ uint32_t _before = s->r[29];\n{line}\n"
                f"{indent}  sr_note_stack_set(s, _before); }}")
    return line


def _sets_sp(w):
    """True when ``w`` sets $sp from memory or from other registers, rather than moving it by an
    amount: `lw sp`, a move into it, or a sum or difference of two other registers. Such a write
    can bring a body back to a stack it left."""
    return w is not None and (w >> 26 == 0x23 and rt(w) == 29 or _moves_into_sp(w)
                              or _writes_sp_from_registers(w) and 29 not in (rs(w), rt(w)))


def _replaces_sp(w):
    """True when ``w`` gives $sp a new value: every instruction whose destination is $sp, except
    the adjustments of a frame by name: `addiu`, `addi`, `addu`, `add` and `and` with $sp, `subu` and
    `sub` from $sp, a shift of $sp by a constant, and an `ins` that clears up to 16 of its lowest bits.

    The destination is the field that the instruction writes (entry_frame_balance.sp_effect), so a
    load's address register plays no part. The frame walk follows only some of these (_sets_sp), and
    the note of a stack switch (_sp_line) goes by all of them. sr_replaces_sp in src/rt/recomp.h is
    the same rule for the interpreter."""
    if w is None or not entry_frame_balance.sp_effect(w)[1]:
        return False
    op, fn = w >> 26, w & 0x3F
    if op == 0x08:   # sp_effect knows `addiu sp, sp` itself
        return rs(w) != 29
    if op == 0x1F and fn == 0x04:
        return rs(w) != 0 or w & 0x87C0 != 0   # the last bit is 16 or higher, or the first is not 0
    if op != 0:
        return True
    if fn in (0x00, 0x02, 0x03):
        return rt(w) != 29 or rs(w) != 0   # with rs 1, srl is a rotation
    if fn in (0x20, 0x21, 0x24):
        return 29 not in (rs(w), rt(w))
    return fn not in (0x22, 0x23) or rs(w) != 29


def _moved_word(w):
    """The register whose value ``w`` moves into $sp with an offset (`addiu sp, reg, imm`), or $sp
    itself: a load or a plain move leaves the word it set $sp from there, and a sum of two other
    registers has the verdict of a load."""
    return _copy_source(w) if w >> 26 in (0x08, 0x09) and s16(w) else 29


def _leaves_frame(moved, source=None):
    """The run-time test whether a load of $sp leaves the frame it runs in: it lands below where
    $sp was, or at or above the entry $sp. ``moved`` is its _moved_word: `addiu sp, reg, -n` from
    a register that points into the frame, or above it, moves down on the body's own stack
    (#5992). ``source`` is _sp_load_check's."""
    below = ("s->r[29] < _sp_load" if moved == 29 else
             f"(s->r[29] < _sp_load && {R(moved)} < _sp_load && {R(moved)} < _sp_entry)")
    leaves = f"{below} || s->r[29] >= _sp_entry"
    return leaves if source is None else f"(_sp_loaded >> {source} & 1u) && ({leaves})"


def _sp_set_check(line, w, indent="    ", *, loads, source=None):
    """``line``, the emission of ``w``, which sets $sp (_sets_sp) in a body that may come back to
    a frame it left (_SpNotes.again), and what it makes of the frame (#5961, #5992).

    ``_sp_left`` is where $sp was when the body left its frame, and 0 in it. Away from it
    sr_sp_set_away in src/rt/recomp.h decides, which the interpreter calls too. In it a load has
    _sp_load_check's verdict. A move of a register the body did not load is an ordinary
    adjustment and releases nothing, but above the entry $sp the body is away until it comes
    back. ``loads`` says whether ``w`` is a load or a register write that counts as one, and
    ``source`` is as in _sp_load_check."""
    moved = _moved_word(w)
    start = (f"sr_sp_sum_from({R(29)}, {R(rs(w))}, {R(rt(w))})" if _writes_sp_from_registers(w)
             else R(moved))
    loaded = "0" if not loads else "1" if source is None else f"_sp_loaded >> {source} & 1u"
    released = (f"if ({_leaves_frame(moved, source)}) {{ _sp_left = _sp_load;\n"
                f"{indent}      _sp_kept = SR_TAIL_RELEASES;\n"
                f"{indent}      _sp_named = sr_tail_release_bound(_sp_named, _sp_load, {R(29)}); }}")
    above = "if (s->r[29] > _sp_entry) _sp_left = _sp_load;"
    stays = (above if not loads else released if source is None else f"{released} else {above}")
    return (f"{indent}{{ uint32_t _sp_load = s->r[29];\n{line}\n"
            f"{indent}  if (!sr_sp_set_away(_sp_entry, _sp_load, {start}, s->r[29], {loaded}, "
            f"&_sp_left, &_sp_kept, &_sp_named)) {{\n{indent}    {stays} }} }}")


def _sp_load_check(line, indent="    ", *, adjust=False, returns=False, source=None, moved=29):
    """``line``, a $sp load the frame walk does not own, and the run-time verdict on it (#1935).

    A write of $sp from registers (_writes_sp_from_registers, #3576) gets the same verdict, so
    the C names keep "load". An alloca's ``subu sp, sp, reg`` is no such write and is not
    checked; one whose register the walk knows to be negative is (#3858), and since it can
    only move $sp up, this verdict and the one ``adjust`` gives agree on it. ``adjust`` is a
    write that moves $sp by a register (_adjusts_sp_by_register): it leaves the frame only
    when it lands at or above the body's entry $sp, as eh_return's ``addu sp, sp, v1`` does,
    and its release's bound is where it landed. A move down, an alloca by a negative size, or
    up but below the entry $sp, an alloca free, stays.

    As the interpreter decides it (sp_load_leaves_frame): a load that leaves $sp between
    where it was and the body's entry $sp frees only the body's own space, an alloca free.
    Any other one moves to another frame, a longjmp or a context switch: the body's tail
    transfers then owe no restore and release the restores recorded before them in the
    chain, and its returns say so to the drain (sr_tail_note_exit). ``_sp_named`` becomes the
    release's bound (sr_tail_release_bound): a load above the entry $sp leaves only the frames
    whose restore is at or below it, so a piece's load into a frame that an earlier body of
    the chain handed on keeps that body's restore.

    ``returns`` is a move by a register in a body that may come back to a frame it left: it
    notes where the body left (``_sp_left``, _sp_set_check). ``source`` is the register of a
    move that is a load only on some ways to it: the verdict holds only when that register holds
    a loaded word (_sp_mark). ``moved`` is the write's _moved_word (_leaves_frame).
    """
    if returns or source is not None or moved != 29:
        leaves = "s->r[29] >= _sp_entry" if adjust else _leaves_frame(moved, source)
        left = f"\n{indent}    if (_sp_left == 0u) _sp_left = _sp_load;" if returns else ""
        before = "s->r[29]" if adjust else "_sp_load"
        return (f"{indent}{{ uint32_t _sp_load = s->r[29]; (void)_sp_load;\n{line}\n"
                f"{indent}  if ({leaves}) {{{left}\n{indent}    _sp_kept = SR_TAIL_RELEASES;\n"
                f"{indent}    _sp_named = sr_tail_release_bound(_sp_named, {before}, s->r[29]); }} }}")
    if adjust:
        return (f"{indent}{{ {line}\n"
                f"{indent}  if (s->r[29] >= _sp_entry) {{ _sp_kept = SR_TAIL_RELEASES;\n"
                f"{indent}    _sp_named = sr_tail_release_bound(_sp_named, s->r[29], s->r[29]); }} }}")
    return (f"{indent}{{ uint32_t _sp_load = s->r[29];\n{line}\n"
            f"{indent}  if (s->r[29] < _sp_load || s->r[29] >= _sp_entry) {{ _sp_kept = SR_TAIL_RELEASES;\n"
            f"{indent}    _sp_named = sr_tail_release_bound(_sp_named, _sp_load, s->r[29]); }} }}")


def emit_latched_target(reg):
    """The target a jr/jalr latches from GPR ``reg`` at the transfer (PR #126), bits 1:0 clear.

    The PSP ignores the low two bits of a register jump target: a jr or jalr to an aligned
    address + 1, + 2 or + 3 runs the aligned word, links next+0, and the PC it then runs at
    carries no low bits (pspautotests e37443a6 tests/cpu/jump/unaligned.expected, recorded on
    a PSP: `ran=003`, `link=next+0`, `bal ra=next+0`). The null code pointer check, the
    dispatch and the return capture all see the aligned value, as in the interpreter
    (classify_control in src/rt/guest_interp.c). The register itself keeps its bits.
    """
    return f"({R(reg)} & ~3u)"


def emit_code_pointer_check(target_expr, transfer_pc):
    """A computed jr/jalr refuses a null code pointer before its link write and slot (#1375).

    Static transfers to offset 0 of a zero-based image never pass through here, and
    ``refuse_zero_based_offset0_pointers`` keeps a code pointer to that offset from existing.
    """
    return f"SR_CODE_POINTER(s, {target_expr}, {G(transfer_pc)});"


#: The statement that ends every direct CALL of a native body (`emit_body_call`). Inside a
#: generated body nothing else drains, so a body whose text contains it makes a direct call.
BODY_CALL_DRAIN = "SR_TAIL_DRAIN(s);"


def emit_body_call(symbol):
    """A direct CALL of a native body completes the callee's tail chain before going on."""
    return f"{symbol}(s); {BODY_CALL_DRAIN}"


def emit_decoded_jump_target(addr, options=None):
    """C expression for the target of the j/jal at ``addr``, decoded from the word in guest
    memory when the transfer runs: the delay slot's 256 MiB segment and the word's 26-bit
    index (AddressSpace.unrelocated_jump)."""
    options = _options_for_call(options)
    return (f"((({G(addr)} + 4u) & 0xF0000000u) | "
            f"(({code_word_read(32, G(addr), options)} & 0x03FFFFFFu) << 2))")


def emit_checked_body_call(symbol, call_pc):
    """Wrap a direct guest CALL with its explicit return-boundary check."""
    resume_pc = (call_pc + 8) & 0xFFFFFFFF
    return (
        f"if (sr_aot_return_boundary_begin(s, {G(resume_pc)}, {G(call_pc)}, 1u)) return; "
        f"{emit_body_call(symbol)} "
        "if (sr_aot_return_boundary_end(s)) return;"
    )


def emit_checked_dispatch_call(target_expr, resume_expr):
    """A guest CALL with no direct body, inside its own return boundary (#1935).

    dispatch_call_checked returns 1 when the call returned elsewhere and the frames
    between were abandoned, as emit_checked_body_call's end check does.
    """
    return f"if (dispatch_call_checked(s, {target_expr}, {resume_expr})) return;"


def emit_host_stack_check(entry_expr):
    """The entry statement of a body that makes a direct CALL (#855): bound its host stack."""
    return f"    SR_HOST_STACK_CHECK({entry_expr});"


def emit_host_fallthrough(resumable, stack_census=False, sp_kept=False):
    """Natural C fallthrough follows the same entry contract without a fake guest return."""
    if sp_kept:
        return "sr_tail_note_exit(_sp_kept, _sp_named); /* guest fall-through: guest owns SP */"
    if resumable:
        return "/* resume fall-through: guest owns SP */"
    if stack_census:
        # Let the outer census wrapper observe the actual guest SP before it
        # restores the callable host ABI boundary.
        return "/* census wrapper records fall-through SP */"
    return "s->r[29] = _sp_entry; /* o32 ABI: sp is callee-saved; balance on fall-through end (F3E) */"


def stack_census_partition(emitted, resume_owners):
    """The census's (wrapped, unwrapped) callable entries, each sorted.

    Resume bodies share their owner's census and are in neither list. A body that loads
    $sp (GUEST_SP_ENTRIES) is never wrapped, so no census enter can observe it: it is
    counted apart from the expected entries, and the runtime keeps the census PARTIAL.
    """
    callable_entries = sorted({a for a in emitted if a not in resume_owners})
    wrapped = [a for a in callable_entries if a not in GUEST_SP_ENTRIES]
    unwrapped = [a for a in callable_entries if a in GUEST_SP_ENTRIES]
    return wrapped, unwrapped


def wrap_stack_census_functions(func_texts, emitted, resume_owners):
    """Wrap each callable generated entry with opt-in dynamic SP observation."""
    c_matches_by_symbol = {}
    llvm_indexes_by_address = {}
    body_pattern = re.compile(r"(?m)^void (f_[0-9a-f]{8})\(CpuState \*s\) \{")
    for index, text in enumerate(func_texts):
        if isinstance(text, codegen_llvm.LLVMBody):
            llvm_indexes_by_address.setdefault(text.address, []).append(index)
            continue
        matches_in_text = {}
        for match in body_pattern.finditer(text):
            matches_in_text.setdefault(match.group(1), match)
        for symbol, match in matches_in_text.items():
            c_matches_by_symbol.setdefault(symbol, []).append((index, match))

    for addr in stack_census_partition(emitted, resume_owners)[0]:
        symbol = f"f_{addr:08x}"
        body = f"_sr_stack_census_body_{addr:08x}"
        llvm = llvm_indexes_by_address.get(addr, [])
        if llvm:
            # The LLVM backend defines the wrapped body itself (codegen_llvm.census_body_symbol).
            # Its chunk weight grows as the C body's would: the renamed head and the wrapper.
            index = llvm[0]
            wrapper = stack_census_wrapper(symbol, body, addr)
            lowered = func_texts[index].with_text(
                f"void {body}(CpuState *s);  /* body in LLVM IR (#330) */" + wrapper)
            lowered.chunk_bytes += (len(f"static void {body}(CpuState *s) {{")
                                    - len(f"void {symbol}(CpuState *s) {{") + len(wrapper))
            func_texts[index] = lowered
            continue
        matches = c_matches_by_symbol.get(symbol, [])
        if len(matches) != 1:
            raise ValueError(
                f"stack census expected one emitted callable body for "
                f"0x{addr:08x}, found {len(matches)}"
            )
        index, match = matches[0]
        replacement = f"static void {body}(CpuState *s) {{"
        func_texts[index] = (
            func_texts[index][:match.start()]
            + replacement
            + func_texts[index][match.end():]
        )
        func_texts[index] += stack_census_wrapper(symbol, body, addr)
    return func_texts


def stack_census_wrapper(symbol, body, addr):
    """The census wrapper that observes one callable body's SP across its tail chain."""
    return (
        f"\n\nvoid {symbol}(CpuState *s) {{\n"
        f"    uint32_t _sr_census_entry_sp = s->r[29];\n"
        f"    sr_stack_census_enter(0x{addr:08x}u);\n"
        f"    {body}(s);\n"
        "    SR_TAIL_DRAIN(s);\n"
        f"    sr_stack_census_exit(0x{addr:08x}u, _sr_census_entry_sp, "
        "s->r[29], s->flow_kind);\n"
        "    sr_note_stack_return(s);\n"
        "    if (s->flow_kind == 0u) s->r[29] = _sr_census_entry_sp;\n"
        "}"
    )


def R(i):
    """Read GPR i (r0 is constant 0); the promoted local while a promoted line is built."""
    if i == 0:
        return "0u"
    if _PROMO_LINE is not None:
        _PROMO_LINE.reads.add(i)
        return f"_gpr{i}"
    return f"s->r[{i}]"
F = lambda i: f"s->f[{i}]"
FI = lambda i: f"s->fi[{i}]"

def rs(w): return (w >> 21) & 0x1F
def rt(w): return (w >> 16) & 0x1F
def rd(w): return (w >> 11) & 0x1F
def sa(w): return (w >> 6) & 0x1F
def funct(w): return w & 0x3F
def simm(w):
    if isinstance(w, RelocatedWord):
        return f"((uint32_t)(int32_t)(int16_t)(uint16_t){w.imm_expr})"
    return f"0x{((w & 0xFFFF) - 0x10000 if w & 0x8000 else w & 0xFFFF) & 0xFFFFFFFF:08x}u"
def zimm(w):
    if isinstance(w, RelocatedWord):
        return f"((uint32_t)(uint16_t){w.imm_expr})"
    return f"0x{w & 0xFFFF:x}u"
def s16(w):
    if isinstance(w, RelocatedWord):
        raise Unsupported("a relocated immediate is not a translation-time constant")
    return (w & 0xFFFF) - 0x10000 if w & 0x8000 else w & 0xFFFF

def wr(i, expr):
    # Assignment to GPR i; writes to r0 are dropped (ARCHITECTURE section 4).
    if i == 0:
        return "(void)0;"
    if _PROMO_LINE is not None:
        # A trace build mirrors the write at once, so the per-instruction trace
        # still sees the architectural register file (SR_PROMO_SYNC in recomp.h).
        _PROMO_LINE.writes.add(i)
        return f"_gpr{i} = {expr}; SR_PROMO_SYNC(s, {i}u, _gpr{i});"
    return f"s->r[{i}] = {expr};"


def wr_load(i, expr):
    # A discarded destination still performs the read, including its memory hooks.
    return f"(void)({expr});" if i == 0 else wr(i, expr)


def _nanf(pc, op, fd, out, ins, options=None):
    """SR_NAN_TRAP check for one scalar FPU result. Empty unless --nan-trap.

    `ins` are the C expressions holding the operands the instruction consumed;
    the codegen samples them into locals before the store, so a destination that
    aliases a source still reports what was actually read.
    """
    options = _options_for_call(options)
    if not options.nan_trap:
        return ""
    return (f' SR_NAN_TRAP_F({G(pc)},"{op}",{fd}u,{out},'
            f'{",".join(ins)});')


def _nanv(pc, op, vd, out, nout, a, na, b=None, nb=0, options=None):
    """SR_NAN_TRAP check for one VFPU lane result. Empty unless --nan-trap.

    `a`/`na` and `b`/`nb` are the source lane arrays; omitting `b` reports a
    one-source-vector form.
    """
    options = _options_for_call(options)
    if not options.nan_trap:
        return ""
    if b is None:
        # One source vector: the 7-argument form. SR_NAN_TRAP_V2 takes 9, and
        # emitting it with 7 failed to compile every one-source form (vrcp, the
        # transcendentals, vmov/vabs/vneg, ...) in a real title build.
        return (f' SR_NAN_TRAP_V({G(pc)},"{op}",{vd}u,{out},{nout},'
                f'{a},{na});')
    return (f' SR_NAN_TRAP_V2({G(pc)},"{op}",{vd}u,{out},{nout},'
            f'{a},{na},{b},{nb});')


def _nan_matrix(pc, op, vd, out_exprs, in_exprs, in_exprs2=(), options=None, compute=""):
    """SR_NAN_TRAP check for a form whose operands are scattered v[] elements.

    The matrix forms (vmmul, vtfm) read and write raw physical registers instead
    of a lane array, so the results and the operands are gathered into arrays
    first. `in_exprs2`, when given, is a SECOND operand group (vtfm's vector
    lanes) with its own array and its own macro argument, so the report lists
    every consumed lane instead of the matrix alone. Only emitted under
    --nan-trap. For overlaps run compute after gathering the inputs.
    """
    options = _options_for_call(options)
    if not options.nan_trap:
        return compute
    outs = " ".join(f"_ntout[{i}]={expr};" for i, expr in enumerate(out_exprs))
    ins = " ".join(f"_ntin[{i}]={expr};" for i, expr in enumerate(in_exprs))
    if not in_exprs2:
        return (f"{{ float _ntin[{len(in_exprs)}], _ntout[{len(out_exprs)}]; {ins} {compute}{outs} "
                + _nanm(pc, op, vd, "_ntout", "_ntin", len(out_exprs), len(in_exprs),
                        options=options)
                + "}")
    ins2 = " ".join(f"_ntin2[{i}]={expr};" for i, expr in enumerate(in_exprs2))
    return (f"{{ float _ntin[{len(in_exprs)}], _ntout[{len(out_exprs)}],"
            f" _ntin2[{len(in_exprs2)}]; {ins} {ins2} {compute}{outs} "
            + _nanm(pc, op, vd, "_ntout", "_ntin", len(out_exprs), len(in_exprs),
                    "_ntin2", len(in_exprs2), options=options)
            + "}")


#: Report names for the VFPU lane forms that share one emitter, so a maintainer
#: reading NAN_TRAP output sees which instruction produced the value.
_TRANS_NAME = {16: "vrcp.s", 17: "vrsqrt.s", 18: "vsin.s", 19: "vcos.s",
               20: "vexp2.s", 21: "vlog2.s", 22: "vsqrt.s", 23: "vasin.s",
               24: "vrcp.s", 25: "vrsqrt.s", 26: "vsin.s", 27: "vcos.s",
               28: "vexp2.s", 29: "vlog2.s", 30: "vsqrt.s", 31: "vasin.s"}
_BINOP_NAME = {(0x18, 0): "vadd.s", (0x18, 1): "vsub.s", (0x18, 7): "vdiv.s",
               (0x19, 0): "vmul.s"}


def _nanm(pc, op, vd, outs, ins, nout, nin, ins2=None, nin2=0, options=None):
    """SR_NAN_TRAP check for a form whose operands are scattered v[] elements.

    The matrix forms (vmmul, vtfm) read and write raw physical registers instead
    of a lane array, so the operands are gathered into arrays first; a second
    operand group (vtfm's vector) is passed as its own pair. Only emitted under
    --nan-trap.
    """
    options = _options_for_call(options)
    if not options.nan_trap:
        return ""
    if ins2 is None:
        return f' SR_NAN_TRAP_V({G(pc)},"{op}",{vd}u,{outs},{nout},{ins},{nin});'
    return (f' SR_NAN_TRAP_V2({G(pc)},"{op}",{vd}u,{outs},{nout},'
            f'{ins},{nin},{ins2},{nin2});')

def vreg_indices(reg, size):
    # Physical v[] indices for a VFPU vector register. size is lanes (1=single..4=quad).
    #
    # Origin: written from PPSSPP's voffset-integrated addressing
    # (MIPSVFPUUtils.cpp). That lineage is real and is retained.
    #
    # Authority: the correctness of this decode rests on PSP measurement (HQ-1),
    # not on agreement with an emulator. It was measured on a PSP-3001 (6.61-ARK,
    # 2/2 reproducible runs) and matched for all 128 scalar encodings and for
    # 14 selected wide encodings, including the two that discriminate between
    # candidate rules: triple width selects its row from bit 6 alone, and
    # transpose wraps as (row + lane) & 3 rather than saturating. See
    # tests/fixtures/vfpu_addressing/hardware_vfpu_addr_001.json.
    #
    # Boundary: 14 of 512 wide encodings were observed. The rest are covered
    # only by the derived cross-implementation tests in
    # tools/test_vfpu_addressing.py, which are not hardware evidence.
    # vreg_names(), mreg_index() and the packed-size choice below are NOT
    # covered by that measurement and still cite PPSSPP alone.
    mtx = (reg >> 2) & 7
    col = reg & 3
    transpose = (reg >> 5) & 1
    if size == 1:
        transpose = 0; row = (reg >> 5) & 3; length = 1
    elif size == 2:
        row = (reg >> 5) & 2; length = 2
    elif size == 3:
        row = (reg >> 6) & 1; length = 3
    else:
        row = (reg >> 5) & 2; length = 4
    out = []
    for i in range(length):
        if transpose:
            out.append(mtx * 16 + ((row + i) & 3) * 4 + col)
        else:
            out.append(mtx * 16 + col * 4 + ((row + i) & 3))
    return out

def vreg_names(reg, size):
    """VFPU scalar register names returned by PPSSPP GetVectorRegs().

    These are intentionally distinct from this runtime's packed v[] indices.  VROT's
    overlap quirk compares the encoded scalar source name against these names.
    """
    mtx=(reg>>2)&7; col=reg&3; transpose=(reg>>5)&1
    if size==1: transpose=0; row=(reg>>5)&3; length=1
    elif size==2: row=(reg>>5)&2; length=2
    elif size==3: row=(reg>>6)&1; length=3
    else: row=(reg>>5)&2; length=4
    out=[]
    for i in range(length):
        if transpose: out.append(mtx*4+((row+i)&3)+col*32)
        else: out.append(mtx*4+col+((row+i)&3)*32)
    return out

def vec_size(w):  # number of lanes from the VFPU size bits
    return (((w >> 7) & 1) | ((w >> 14) & 2)) + 1

def mreg_index(reg, side, j, i):
    # Physical v[] index of a matrix element (column j, row i), matching PPSSPP ReadMatrix.
    mtx = (reg >> 2) & 7
    col = reg & 3
    transpose = (reg >> 5) & 1
    if side == 1:
        transpose = 0; row = (reg >> 5) & 3
    elif side == 3:
        row = (reg >> 6) & 1
    else:
        row = (reg >> 5) & 2
    if transpose:
        return mtx * 16 + ((row + i) & 3) * 4 + ((col + j) & 3)
    return mtx * 16 + ((col + j) & 3) * 4 + ((row + i) & 3)

class Unsupported(Exception):
    pass

# Effect of a non-control instruction -> (c_statement, store_addr_expr_or_None, store_size).
# Loads and stores whose effective address must satisfy the hardware's data
# access rules under --lle-cpu, as {opcode: (width, is_store)}.
#
# lwl/lwr/swl/swr (0x22/0x26/0x2a/0x2e) are deliberately ABSENT. Those forms
# exist precisely to read and write across an alignment boundary, so a
# misaligned effective address is their normal operating condition and never an
# address error. The VFPU load/store group is likewise absent here because it
# is emitted from vfpu_effect(), not from _lle_access_stmt(): lv.s/sv.s use
# width 4 and lv.q/sv.q use width 16 through the same sr_cpu_guard_access()
# call there (runs PSP-A3-08 through PSP-A3-11), while lvl/lvr/svl/svr bypass
# with width 0 exactly like the unaligned word forms above.
LLE_ACCESS = {
    0x20: (1, 0), 0x21: (2, 0), 0x23: (4, 0), 0x24: (1, 0), 0x25: (2, 0), 0x31: (4, 0),
    0x28: (1, 1), 0x29: (2, 1), 0x2B: (4, 1), 0x39: (4, 1),
}


def _lle_access_stmt(addr, w, op, delay_branch_pc):
    """Guarded emission for one load or store (spec 3.3).

    The effective address is computed once into `_ea`, checked, and only then
    used. On an address error sr_cpu_guard_access() has already entered the
    exception vector, so the body leaves the native function without performing
    the access -- the destination register and guest memory stay untouched,
    which is what run PSP-A3-01 measured.
    """
    width, is_store = LLE_ACCESS[op]
    in_delay = 1 if delay_branch_pc is not None else 0
    branch = G(delay_branch_pc) if delay_branch_pc is not None else "0u"
    bodies = {
        0x20: wr_load(rt(w), "((uint32_t)(int32_t)(int8_t)MEM_R8(_ea))"),
        0x21: wr_load(rt(w), "((uint32_t)(int32_t)(int16_t)MEM_R16(_ea))"),
        0x23: wr_load(rt(w), "MEM_R32(_ea)"),
        0x24: wr_load(rt(w), "MEM_R8(_ea)"),
        0x25: wr_load(rt(w), "MEM_R16(_ea)"),
        0x31: f"s->fi[{rt(w)}] = MEM_R32(_ea);",
        0x28: f"MEM_W8_PC(_ea, {R(rt(w))}, {G(addr)});",
        0x29: f"MEM_W16_PC(_ea, {R(rt(w))}, {G(addr)});",
        0x2B: f"MEM_W32_PC(_ea, {R(rt(w))}, {G(addr)});",
        0x39: f"MEM_W32_PC(_ea, s->fi[{rt(w)}], {G(addr)});",
    }
    stmt = (f"{{ uint32_t _ea = {R(rs(w))} + {simm(w)}; "
            f"if (sr_cpu_guard_access(s, _ea, {width}u, {is_store}, "
            f"{G(addr)}, {branch}, {in_delay}u)) {{ sr_end(s, 0u, 0); return; }} "
            f"{bodies[op]} }}")
    saddr = f"({R(rs(w))} + {simm(w)})" if is_store else None
    return stmt, saddr, (width if is_store else 0)


# Sentinel store-address result from effect(): the statement closes its own
# instruction trace (it calls sr_end itself), so normal_line() must not append a
# second sr_end. Only `sc` uses it: whether it stores is known only at run time,
# and its result write may overwrite the base register the address came from.
SELF_TRACED = "<self-traced>"


def _ll_sc_stmt(addr, w, op, lle_cpu, delay_branch_pc):
    """`ll` (0x30) and `sc` (0x38): MIPS32 load-linked / store-conditional.

    Public MIPS32 contract (Architecture for Programmers Vol. II, LL and SC):
      ll  rt, off(base)   rt = word at base+off; LLbit = 1
      sc  rt, off(base)   if LLbit: word at base+off = rt; rt = LLbit (0 or 1)
    `sc` leaves LLbit as it found it (the Release 2 operation). The runtime
    clears LLbit only at the events listed in docs/ARCHITECTURE.md
    ("LL/SC link state"); nothing here clears it.

    Every field form decodes: `rs`, `rt` and the 16-bit offset are all operands
    and the encodings have no reserved bits. rt = $zero still links (`ll`) and
    still stores (`sc`); only the register write is dropped, exactly like the
    other loads. The word access is aligned like `lw`/`sw`: under --lle-cpu the
    same width-4 sr_cpu_guard_access() check runs first, before the link is
    consulted, so an address error leaves rt, memory and LLbit untouched. That
    check order follows the MIPS32 operation sections; PSP alignment for ll/sc
    specifically is architectural, not separately measured.
    """
    base = f"{R(rs(w))} + {simm(w)}"
    is_store = 1 if op == 0x38 else 0
    if lle_cpu:
        in_delay = 1 if delay_branch_pc is not None else 0
        branch = G(delay_branch_pc) if delay_branch_pc is not None else "0u"
        guard = (f"if (sr_cpu_guard_access(s, _ea, 4u, {is_store}, {G(addr)}, {branch}, "
                 f"{in_delay}u)) {{ sr_end(s, 0u, 0); return; }} ")
    else:
        guard = ""
    if op == 0x30:  # ll
        load = "(void)_ea;" if rt(w) == 0 else wr(rt(w), "MEM_R32(_ea)")
        return (f"{{ uint32_t _ea = {base}; {guard}{load} "
                f"s->llbit = 1u; }}"), None, 0
    # sc: the store and the trace's memory token happen only while linked; the
    # address is latched before rt (which may also be the base) is overwritten.
    return (f"{{ uint32_t _ea = {base}; {guard}uint32_t _sc = s->llbit != 0u ? 1u : 0u; "
            f"if (_sc) {{ MEM_W32_PC(_ea, {R(rt(w))}, {G(addr)}); }} {wr(rt(w), '_sc')} "
            f"sr_end(s, _ea, _sc ? 4 : 0); }}"), SELF_TRACED, 0


def _effect_cop0(addr, w, options, delay_branch_pc):
    if is_eret(w):
        return f"(void)sr_cpu_eret(s, {G(addr)}); sr_end(s, 0u, 0); return;", None, 0
    cop_rs, cop_rt, cop_rd, sel = (w >> 21) & 0x1F, (w >> 16) & 0x1F, (w >> 11) & 0x1F, w & 7
    handler = _COP0_MOVE_FORMS.get(cop_rs)
    if handler is None:
        raise Unsupported(f"COP0 rs 0x{cop_rs:02x} at 0x{addr:08x}")
    if (w & 0x000007F8) != 0:
        raise Unsupported(f"COP0 reserved bits set at 0x{addr:08x}")
    return handler(addr, cop_rt, cop_rd, sel)


def _effect_cop0_mfc0(addr, cop_rt, cop_rd, sel):
    return (f"s->in_delay_slot = 0u; if (sr_cp0_mfc0(s, {cop_rt}u, {cop_rd}u, {sel}u, {G(addr)}) < 0) "
            f"{{ sr_end(s, 0u, 0); return; }}"), None, 0


def _effect_cop0_mtc0(addr, cop_rt, cop_rd, sel):
    return (f"s->in_delay_slot = 0u; if (sr_cp0_mtc0(s, {cop_rt}u, {cop_rd}u, {sel}u, {G(addr)}) < 0) "
            f"{{ sr_end(s, 0u, 0); return; }}"), None, 0


_COP0_MOVE_FORMS = {0x00: _effect_cop0_mfc0, 0x04: _effect_cop0_mtc0}


def _effect_srl_rotr(addr, w, options, delay_branch_pc):
    rs_field = rs(w)
    b, d, sh = rt(w), rd(w), sa(w)
    if rs_field == 1:
        if sh == 0:
            return wr(d, R(b)), None, 0
        return wr(d, f"(({R(b)} >> {sh}) | ({R(b)} << {32 - sh}))"), None, 0
    if rs_field != 0:
        raise Unsupported(f"SRL reserved rs field {rs_field} at 0x{addr:08x}")
    return wr(d, f"({R(b)} >> {sh})"), None, 0


def _effect_srlv_rotrv(addr, w, options, delay_branch_pc):
    a, b, d, sh = rs(w), rt(w), rd(w), sa(w)
    if sh == 1:
        return wr(d, f"(({R(b)} >> ({R(a)} & 31)) | ({R(b)} << ((32u - ({R(a)} & 31)) & 31)))"), None, 0
    if sh != 0:
        raise Unsupported(f"SRLV reserved sa field {sh} at 0x{addr:08x}")
    return wr(d, f"({R(b)} >> ({R(a)} & 31))"), None, 0


def _effect_syscall(addr, w, options, delay_branch_pc):
    code = (w >> 6) & 0xFFFFF
    if options.lle_cpu:
        return (f"if (sr_cpu_raise_exception(s, 8u, {G(addr)}, {G(addr)}, 0u, 0u, 0u) < 0) "
                f"{{ sr_end(s, 0u, 0); return; }} sr_end(s, 0u, 0); return;"), None, 0
    return f"sr_raw_syscall(s, {code}u, {G(addr)}); return;", None, 0


def _effect_break(addr, w, options, delay_branch_pc):
    code = (w >> 6) & 0xFFFFF
    if options.lle_cpu:
        return (f"if (sr_cpu_raise_exception(s, 9u, {G(addr)}, {G(addr)}, 0u, 0u, 0u) < 0) "
                f"{{ sr_end(s, 0u, 0); return; }} sr_end(s, 0u, 0); return;"), None, 0
    return f"sr_break(s, {code}u, {G(addr)});", None, 0


def _effect_sync(addr, w, options, delay_branch_pc):
    if (w & 0x03FFFFC0) != 0:
        raise Unsupported(f"SYNC with reserved or nonzero-stype bits at 0x{addr:08x}")
    return "(void)0;", None, 0


def _effect_div(addr, w, options, delay_branch_pc):
    # INT_MIN / -1 and a zero divisor are tested before C's / and %, which are undefined for
    # both. The PSP leaves LO 0x80000000 and HI 0 for the overflow (pspautotests
    # tests/cpu/cpu_alu/cpu_div.expected at 257cfb5ad7, recorded on a PSP; #3031).
    a, b = rs(w), rt(w)
    return ("{ int32_t _a=(int32_t)%s, _b=(int32_t)%s; if (_a==(int32_t)0x80000000 && _b==-1){s->lo=0x80000000u;s->hi=0u;} "
            "else if (_b!=0){s->lo=(uint32_t)(_a/_b);s->hi=(uint32_t)(_a%%_b);} else {s->lo=_a<0?1u:0xFFFFFFFFu;s->hi=(uint32_t)_a;} }") % (R(a), R(b)), None, 0


def _effect_divu(addr, w, options, delay_branch_pc):
    a, b = rs(w), rt(w)
    return ("{ uint32_t _a=%s,_b=%s; if(_b!=0){s->lo=_a/_b;s->hi=_a%%_b;} else {s->lo=_a<=0xFFFFu?0xFFFFu:0xFFFFFFFFu;s->hi=_a;} }") % (R(a), R(b)), None, 0


def _effect_special(addr, w, options, delay_branch_pc):
    fn = funct(w)
    handler = _SPECIAL_FORMS.get(fn)
    if handler is None:
        raise Unsupported(f"SPECIAL funct 0x{fn:02x} at 0x{addr:08x}")
    return handler(addr, w, options, delay_branch_pc)


# SPECIAL funct field -> one emitter for that instruction form.
_SPECIAL_FORMS = {
    0x00: lambda addr, w, options, branch: (wr(rd(w), f"({R(rt(w))} << {sa(w)})"), None, 0),  # sll
    0x02: _effect_srl_rotr,  # srl / rotr
    0x03: lambda addr, w, options, branch: (wr(rd(w), f"((uint32_t)((int32_t){R(rt(w))} >> {sa(w)}))"), None, 0),  # sra
    0x04: lambda addr, w, options, branch: (wr(rd(w), f"({R(rt(w))} << ({R(rs(w))} & 31))"), None, 0),  # sllv
    0x06: _effect_srlv_rotrv,  # srlv / rotrv
    0x07: lambda addr, w, options, branch: (wr(rd(w), f"((uint32_t)((int32_t){R(rt(w))} >> ({R(rs(w))} & 31)))"), None, 0),  # srav
    0x0A: lambda addr, w, options, branch: (f"if ({R(rt(w))} == 0) {wr(rd(w), R(rs(w)))}", None, 0),  # movz
    0x0B: lambda addr, w, options, branch: (f"if ({R(rt(w))} != 0) {wr(rd(w), R(rs(w)))}", None, 0),  # movn
    0x0C: _effect_syscall,
    0x0D: _effect_break,
    0x0F: _effect_sync,
    0x10: lambda addr, w, options, branch: (wr(rd(w), "s->hi"), None, 0),  # mfhi
    0x11: lambda addr, w, options, branch: (f"s->hi = {R(rs(w))};", None, 0),  # mthi
    0x12: lambda addr, w, options, branch: (wr(rd(w), "s->lo"), None, 0),  # mflo
    0x13: lambda addr, w, options, branch: (f"s->lo = {R(rs(w))};", None, 0),  # mtlo
    0x16: lambda addr, w, options, branch: (wr(rd(w), f"({R(rs(w))} == 0 ? 32u : (uint32_t)__builtin_clz({R(rs(w))}))"), None, 0),  # clz
    0x17: lambda addr, w, options, branch: (wr(rd(w), f"({R(rs(w))} == 0xFFFFFFFFu ? 32u : (uint32_t)__builtin_clz(~{R(rs(w))}))"), None, 0),  # clo
    0x18: lambda addr, w, options, branch: (f"{{ int64_t _p = (int64_t)(int32_t){R(rs(w))} * (int64_t)(int32_t){R(rt(w))}; s->lo = (uint32_t)_p; s->hi = (uint32_t)(_p >> 32); }}", None, 0),  # mult
    0x19: lambda addr, w, options, branch: (f"{{ uint64_t _p = (uint64_t){R(rs(w))} * (uint64_t){R(rt(w))}; s->lo = (uint32_t)_p; s->hi = (uint32_t)(_p >> 32); }}", None, 0),  # multu
    0x1A: _effect_div,
    0x1B: _effect_divu,
    # Allegrex multiply-accumulate: these are in the normal SPECIAL table (opcode 0),
    # NOT in generic MIPS32 SPECIAL2 (opcode 0x1C). Verified against PPSSPP MIPSTables.cpp
    # and the private HST ELF (0x0062001C at 0x00026BAC etc.).
    0x1C: lambda addr, w, options, branch: (f"{{ uint64_t _acc=((uint64_t)s->hi<<32)|s->lo; uint64_t _prod=(uint64_t)((int64_t)(int32_t){R(rs(w))}*(int64_t)(int32_t){R(rt(w))}); _acc+=_prod; s->lo=(uint32_t)_acc; s->hi=(uint32_t)(_acc>>32);}}", None, 0),  # madd
    0x1D: lambda addr, w, options, branch: (f"{{ uint64_t _acc=((uint64_t)s->hi<<32)|s->lo; _acc+=(uint64_t){R(rs(w))}*(uint64_t){R(rt(w))}; s->lo=(uint32_t)_acc; s->hi=(uint32_t)(_acc>>32);}}", None, 0),  # maddu
    0x20: lambda addr, w, options, branch: (wr(rd(w), f"({R(rs(w))} + {R(rt(w))})"), None, 0),  # add/addu
    0x21: lambda addr, w, options, branch: (wr(rd(w), f"({R(rs(w))} + {R(rt(w))})"), None, 0),
    0x22: lambda addr, w, options, branch: (wr(rd(w), f"({R(rs(w))} - {R(rt(w))})"), None, 0),  # sub/subu
    0x23: lambda addr, w, options, branch: (wr(rd(w), f"({R(rs(w))} - {R(rt(w))})"), None, 0),
    0x24: lambda addr, w, options, branch: (wr(rd(w), f"({R(rs(w))} & {R(rt(w))})"), None, 0),  # and
    0x25: lambda addr, w, options, branch: (wr(rd(w), f"({R(rs(w))} | {R(rt(w))})"), None, 0),  # or
    0x26: lambda addr, w, options, branch: (wr(rd(w), f"({R(rs(w))} ^ {R(rt(w))})"), None, 0),  # xor
    0x27: lambda addr, w, options, branch: (wr(rd(w), f"(~({R(rs(w))} | {R(rt(w))}))"), None, 0),  # nor
    0x2A: lambda addr, w, options, branch: (wr(rd(w), f"((int32_t){R(rs(w))} < (int32_t){R(rt(w))} ? 1u : 0u)"), None, 0),  # slt
    0x2B: lambda addr, w, options, branch: (wr(rd(w), f"({R(rs(w))} < {R(rt(w))} ? 1u : 0u)"), None, 0),  # sltu
    0x2C: lambda addr, w, options, branch: (wr(rd(w), f"({{int32_t _x=(int32_t){R(rs(w))},_y=(int32_t){R(rt(w))}; (uint32_t)(_x>_y?_x:_y);}})"), None, 0),  # max
    0x2D: lambda addr, w, options, branch: (wr(rd(w), f"({{int32_t _x=(int32_t){R(rs(w))},_y=(int32_t){R(rt(w))}; (uint32_t)(_x<_y?_x:_y);}})"), None, 0),  # min
    0x2E: lambda addr, w, options, branch: (f"{{ uint64_t _acc=((uint64_t)s->hi<<32)|s->lo; uint64_t _prod=(uint64_t)((int64_t)(int32_t){R(rs(w))}*(int64_t)(int32_t){R(rt(w))}); _acc-=_prod; s->lo=(uint32_t)_acc; s->hi=(uint32_t)(_acc>>32);}}", None, 0),  # msub
    0x2F: lambda addr, w, options, branch: (f"{{ uint64_t _acc=((uint64_t)s->hi<<32)|s->lo; _acc-=(uint64_t){R(rs(w))}*(uint64_t){R(rt(w))}; s->lo=(uint32_t)_acc; s->hi=(uint32_t)(_acc>>32);}}", None, 0),  # msubu
}


def _effect_special3_ext(addr, w, options, delay_branch_pc):
    pos, size = sa(w), ((w >> 11) & 0x1F) + 1
    mask = 0xFFFFFFFF if size >= 32 else ((1 << size) - 1)
    return wr(rt(w), f"(({R(rs(w))} >> {pos}) & 0x{mask:x}u)"), None, 0


def _effect_special3_ins(addr, w, options, delay_branch_pc):
    pos, msb = sa(w), (w >> 11) & 0x1F
    size = msb - pos + 1
    if size <= 0:
        # msb < lsb is UNPREDICTABLE (MIPS32 Release 2). Such a word is usually data the
        # analyzer reached as code; the function becomes a fail-closed stub.
        raise Unsupported(f"INS with msb {msb} below lsb {pos} at 0x{addr:08x}")
    mask = ((0xFFFFFFFF if size >= 32 else ((1 << size) - 1)) << pos) & 0xFFFFFFFF
    return wr(rt(w), f"(({R(rt(w))} & ~0x{mask:x}u) | (({R(rs(w))} << {pos}) & 0x{mask:x}u))"), None, 0


_SPECIAL3_SHUFFLE_FORMS = {
    0x02: lambda w: wr(rd(w), f"((({R(rt(w))} & 0x00FF00FFu) << 8) | (({R(rt(w))} >> 8) & 0x00FF00FFu))"),  # wsbh
    0x03: lambda w: wr(rd(w), f"((({R(rt(w))} & 0x000000FFu) << 24) | (({R(rt(w))} & 0x0000FF00u) << 8) | (({R(rt(w))} & 0x00FF0000u) >> 8) | (({R(rt(w))} & 0xFF000000u) >> 24))"),  # wsbw
    0x10: lambda w: wr(rd(w), f"((uint32_t)(int32_t)(int8_t){R(rt(w))})"),  # seb
    0x14: lambda w: wr(rd(w), f"sr_bitrev({R(rt(w))})"),  # bitrev
    0x18: lambda w: wr(rd(w), f"((uint32_t)(int32_t)(int16_t){R(rt(w))})"),  # seh
}


def _effect_special3_shuffle(addr, w, options, delay_branch_pc):
    handler = _SPECIAL3_SHUFFLE_FORMS.get(sa(w))
    if handler is None:
        raise Unsupported(f"SPECIAL3 funct 0x{funct(w):02x} at 0x{addr:08x}")
    return handler(w), None, 0


def _effect_special3(addr, w, options, delay_branch_pc):
    fn = funct(w)
    handler = _SPECIAL3_FORMS.get(fn)
    if handler is None:
        raise Unsupported(f"SPECIAL3 funct 0x{fn:02x} at 0x{addr:08x}")
    return handler(addr, w, options, delay_branch_pc)


_SPECIAL3_FORMS = {0x00: _effect_special3_ext, 0x04: _effect_special3_ins,
                   0x20: _effect_special3_shuffle}


def _effect_addi(addr, w, options, delay_branch_pc):
    return wr(rt(w), f"({R(rs(w))} + {simm(w)})"), None, 0


def _effect_slti(addr, w, options, delay_branch_pc):
    return wr(rt(w), f"((int32_t){R(rs(w))} < (int32_t){simm(w)} ? 1u : 0u)"), None, 0


def _effect_sltiu(addr, w, options, delay_branch_pc):
    return wr(rt(w), f"({R(rs(w))} < {simm(w)} ? 1u : 0u)"), None, 0


def _effect_andi(addr, w, options, delay_branch_pc):
    return wr(rt(w), f"({R(rs(w))} & {zimm(w)})"), None, 0


def _effect_ori(addr, w, options, delay_branch_pc):
    return wr(rt(w), f"({R(rs(w))} | {zimm(w)})"), None, 0


def _effect_xori(addr, w, options, delay_branch_pc):
    return wr(rt(w), f"({R(rs(w))} ^ {zimm(w)})"), None, 0


def _effect_lui(addr, w, options, delay_branch_pc):
    return wr(rt(w), f"({zimm(w)} << 16)"), None, 0


def _effect_load(addr, w, options, delay_branch_pc):
    op, base, target = w >> 26, rs(w), rt(w)
    address = f"{R(base)} + {simm(w)}"
    access = _LOAD_EFFECT_FORMS[op]
    return wr_load(target, access.format(address=address)), None, 0


_LOAD_EFFECT_FORMS = {
    0x20: "((uint32_t)(int32_t)(int8_t)MEM_R8({address}))",  # lb
    0x21: "((uint32_t)(int32_t)(int16_t)MEM_R16({address}))",  # lh
    0x23: "MEM_R32({address})",  # lw
    0x24: "MEM_R8({address})",  # lbu
    0x25: "MEM_R16({address})",  # lhu
}


def _effect_store(addr, w, options, delay_branch_pc):
    op, base, target = w >> 26, rs(w), rt(w)
    address = f"{R(base)} + {simm(w)}"
    width = _STORE_WIDTHS[op]
    if width == 1:
        return f"MEM_W8_PC({address}, {R(target)}, {G(addr)});", f"({address})", width
    if width == 2:
        return f"MEM_W16_PC({address}, {R(target)}, {G(addr)});", f"({address})", width
    return f"MEM_W32_PC({address}, {R(target)}, {G(addr)});", f"({address})", width


_STORE_WIDTHS = {0x28: 1, 0x29: 2, 0x2B: 4}


def _effect_unaligned_word(addr, w, options, delay_branch_pc):
    op, base, target = w >> 26, rs(w), rt(w)
    address = f"{R(base)} + {simm(w)}"
    if op == 0x22:
        return wr(target, f"sr_lwl({R(target)}, {address})"), None, 0
    if op == 0x26:
        return wr(target, f"sr_lwr({R(target)}, {address})"), None, 0
    if op == 0x2A:
        return f"sr_swl_pc({address}, {R(target)}, {G(addr)});", f"(({address}) & ~3u)", 4
    return f"sr_swr_pc({address}, {R(target)}, {G(addr)});", f"(({address}) & ~3u)", 4


def _effect_ll_sc(addr, w, options, delay_branch_pc):
    return _ll_sc_stmt(addr, w, w >> 26, options.lle_cpu, delay_branch_pc)


def _effect_lwc1(addr, w, options, delay_branch_pc):
    return f"s->fi[{rt(w)}] = MEM_R32({R(rs(w))} + {simm(w)});", None, 0


def _effect_swc1(addr, w, options, delay_branch_pc):
    address = f"{R(rs(w))} + {simm(w)}"
    return f"MEM_W32_PC({address}, s->fi[{rt(w)}], {G(addr)});", f"({address})", 4


def _effect_fpu(addr, w, options, delay_branch_pc):
    return fpu_effect(addr, w, options=options)


def _effect_cache(addr, w, options, delay_branch_pc):
    address = f"(uint32_t)({R(rs(w))} + {simm(w)})"
    stmts = [f"sr_stale_note_cache_op({address});"] if options.stale_detect else []
    # A data-cache write-back or invalidate tells the renderer, as the kernel call built from it
    # does (lowering_plan.DCACHE_GPU_NOTICES, #3754); every other function emits what it did.
    notice = DCACHE_GPU_NOTICES.get(rt(w))
    if notice == "line":
        stmts.append(f"sr_dcache_line_notify_gpu({address});")
    elif notice == "all":
        stmts.append("sr_dcache_all_notify_gpu();")
    return " ".join(stmts) or "(void)0;", None, 0


VFPU_BARRIERS = (0xFFFF0000, 0xFFFF0320, 0xFFFF040D)


def _effect_vflush(addr, w, options, delay_branch_pc):
    if w not in VFPU_BARRIERS:
        raise Unsupported(f"VFPU control at 0x{addr:08x}")
    return "/* vnop, vsync or vflush */", None, 0


def _effect_vfpu(addr, w, options, delay_branch_pc):
    # Resolve at call time: form_sweep and the VFPU coverage census wrap this public seam.
    return vfpu_effect(addr, w, delay_branch_pc=delay_branch_pc, options=options)


_EFFECT_OPCODE_FORMS = {
    0x00: _effect_special,
    0x08: _effect_addi, 0x09: _effect_addi,
    0x0A: _effect_slti, 0x0B: _effect_sltiu, 0x0C: _effect_andi,
    0x0D: _effect_ori, 0x0E: _effect_xori, 0x0F: _effect_lui,
    0x10: _effect_cop0, 0x11: _effect_fpu, 0x1F: _effect_special3,
    0x20: _effect_load, 0x21: _effect_load, 0x23: _effect_load,
    0x24: _effect_load, 0x25: _effect_load,
    0x28: _effect_store, 0x29: _effect_store, 0x2B: _effect_store,
    0x22: _effect_unaligned_word, 0x26: _effect_unaligned_word,
    0x2A: _effect_unaligned_word, 0x2E: _effect_unaligned_word,
    0x30: _effect_ll_sc, 0x38: _effect_ll_sc,
    0x31: _effect_lwc1, 0x39: _effect_swc1, 0x2F: _effect_cache,
    0x3F: _effect_vflush,
    0x35: _effect_vfpu, 0x36: _effect_vfpu, 0x3D: _effect_vfpu, 0x3E: _effect_vfpu,
    0x32: _effect_vfpu, 0x3A: _effect_vfpu, 0x12: _effect_vfpu,
    0x18: _effect_vfpu, 0x19: _effect_vfpu, 0x1B: _effect_vfpu,
    0x37: _effect_vfpu, 0x34: _effect_vfpu, 0x3C: _effect_vfpu,
}


def effect(addr, w, lle_cpu=None, delay_branch_pc=None, *, options=None):
    """Emit one non-control instruction through the opcode-form dispatch tables."""
    options = _options_for_call(options, lle_cpu=lle_cpu)
    op = w >> 26
    if options.lle_cpu and op in LLE_ACCESS:
        return _lle_access_stmt(addr, w, op, delay_branch_pc)
    handler = _EFFECT_OPCODE_FORMS.get(op)
    if handler is None:
        if options.lle_cpu and (w & 0xFFE007FD) == 0x70000024:
            # The interrupt-enable word, one state with Status.IE. The default lane keeps the
            # plain text below, so its output for a body that reached data does not change.
            name = "mtic" if w & 2 else "mfic"
            raise Unsupported(f"{name} (interrupt-enable word; measured by PSP-CPU-EDGES-001, "
                              f"not modelled) at 0x{addr:08x}")
        raise Unsupported(f"opcode 0x{op:02x} at 0x{addr:08x}")
    return handler(addr, w, options, delay_branch_pc)

def _arr(idx):
    return "(const uint8_t[]){" + ",".join(str(x) for x in idx) + "}"

_EAT = " s->vfpuCtrl[0]=0xe4u; s->vfpuCtrl[1]=0xe4u; s->vfpuCtrl[2]=0u;"

def _vfpu_interp_stmt(addr, w):
    return (f"s->pc={G(addr)}; if (sr_vfpu_interp(s,0x{w:08x}u) == SR_VFPU_OTHER) {{ "
            f"fprintf(stderr, \"VFPU_UNSUPPORTED: pc=0x{addr:08x} word=0x{w:08x} issue=326\\n\"); "
            f"sr_unimplemented({G(addr)}, \"VFPU unsupported encoding; issue #326\"); "
            "sr_end(s, 0u, 0); return; }")


def _vfpu_mem_interp_stmt(addr, w):
    """The interpreter fallback for a VFPU load or store (lvl/lvr/svl/svr, lv.q, sv.q).

    The interpreter refuses a span that is not wholly guest-readable or writable with
    SR_VFPU_ACCESS_REFUSED (nothing accessed, no prefix consumed); that stops the run as
    the out-of-range access it is, not as a missing encoding on issue #326."""
    return (f"s->pc={G(addr)}; {{ int _vr = sr_vfpu_interp(s,0x{w:08x}u); "
            "if (_vr == SR_VFPU_ACCESS_REFUSED) { "
            f"fprintf(stderr, \"VFPU_ACCESS_OUT_OF_RANGE: pc=0x{addr:08x} word=0x{w:08x}\\n\"); "
            f"sr_unimplemented({G(addr)}, \"VFPU load or store outside guest memory\"); "
            "sr_end(s, 0u, 0); return; } "
            "if (_vr == SR_VFPU_OTHER) { "
            f"fprintf(stderr, \"VFPU_UNSUPPORTED: pc=0x{addr:08x} word=0x{w:08x} issue=326\\n\"); "
            f"sr_unimplemented({G(addr)}, \"VFPU unsupported encoding; issue #326\"); "
            "sr_end(s, 0u, 0); return; } }")


def _f32(x):
    return struct.unpack("<f", struct.pack("<f", x))[0]

def _vfpu_cst():
    import math
    PI, E = math.pi, math.e
    c = [0.0] * 32
    c[1] = _f32(3.4028234663852886e38)               # FLT_MAX
    c[2] = _f32(math.sqrt(2.0))                      # sqrtf(2.0f)
    c[3] = _f32(math.sqrt(0.5))                      # sqrtf(0.5f)
    c[4] = _f32(2.0 / _f32(math.sqrt(_f32(PI))))     # 2.0f / sqrtf((float)PI)
    c[5] = _f32(2.0 / _f32(PI))
    c[6] = _f32(1.0 / _f32(PI))
    c[7] = _f32(_f32(PI) / 4)
    c[8] = _f32(_f32(PI) / 2)
    c[9] = _f32(PI)
    c[10] = _f32(E)
    c[11] = _f32(1.44269504088896340736)             # LOG2E
    c[12] = _f32(0.43429448190325182765)             # LOG10E
    c[13] = _f32(0.69314718055994530942)             # LN2
    c[14] = _f32(2.30258509299404568402)             # LN10
    c[15] = _f32(2 * _f32(PI))
    c[16] = _f32(_f32(PI) / 6)
    c[17] = _f32(math.log10(2.0))                    # log10f(2.0f)
    c[18] = _f32(_f32(math.log(10.0)) / _f32(math.log(2.0)))  # logf(10)/logf(2)
    c[19] = _f32(_f32(math.sqrt(3.0)) / 2.0)         # sqrtf(3.0f) / 2.0f
    return c

_VFPU_CST = _vfpu_cst()

def _flit(v):
    s = f"{v:.9g}"
    if "e" not in s and "." not in s:
        s += ".0"
    return s + "f"

# VFPU7 forms (op 0x34, jump field 1) whose semantics follow the 2026-10-29 PSP-3000
# measurement PSP-VFPU-FORMS2-001 (issue #326) and live only in sr_vfpu_interp:
# selector -> (name, vector sizes it accepts). vrndi.s, vrndf1.s and vrndf2.s stay
# inline (_vrndi_single_stmt, _vfpu_forms_effect). The AOT routes exactly these sizes
# to the interpreter, which also refuses the prefixes the probe did not measure; any
# other size raises Unsupported, matching the interpreter's SR_VFPU_OTHER for it.
_VFPU7_INTERP_ROUTED = {
    0x00: ("vrnds", (1,)),
    0x01: ("vrndi", (2, 3, 4)),
    0x02: ("vrndf1", (2, 3, 4)),
    0x03: ("vrndf2", (2, 3, 4)),
    0x12: ("vf2h", (2, 4)),
    0x19: ("vc2i", (1, 4)),
}


def _byte_unpack_source_ok(w):
    """vc2i and vuc2i read one source word at the size bits a PSP was recorded executing.

    pspautotests e37443a6 tests/cpu/vfpu/convert.expected (recorded on a PSP) runs both as
    the words 0xd0398081 and 0xd0388081, whose .q size bits name C010 and S000: the PSP widens
    S000 as the .s forms do. A .q source field with the transpose or row-offset bit (bits 5-6)
    names another word as a quad than as a single, so it, and the .p and .t size bits, stay
    unsupported, as sr_vfpu_interp refuses them.
    """
    n = vec_size(w)
    return n == 1 or (n == 4 and not (w >> 8) & 0x60)


def _vrndi_single_stmt(addr, w):
    """vrndi.s: one draw of the VFPU random unit (issue #326).

    The step is sr_vfpu_rnd_step (src/rt/recomp.h), the rule a PSP-3000 measured for
    vrndi.s under identity S/T/D prefixes (PSP-HLE-ISSUES-001). A pending prefix
    takes the interpreter route (PSP-VFPU-PREFIX-002).
    """
    d0 = vreg_indices(w & 0x7F, 1)[0]
    return _vfpu_forms_stmt(
        addr, w, "vrndi.s", f"s->vi[{d0}]=sr_vfpu_rnd_step(&s->vfpuCtrl[8]);")

_VFPU_PREFIX_PENDING = "s->vfpuCtrl[0]!=0xe4u || s->vfpuCtrl[1]!=0xe4u || s->vfpuCtrl[2]!=0u"


def _vfpu_zero_outside(n, t="s->vfpuCtrl[1]"):
    """The lanes of _d with an operand from outside the width: +0 (PSP-VFPU-PREFIX-003). No lane
    of a quad is outside."""
    return f"sr_vfpu_zero_outside(_d,{n},s->vfpuCtrl[0],{t}); " if n < 4 else ""


def _vfpu_prefix_stop(addr, w, what, cond=_VFPU_PREFIX_PENDING):
    """Stop by name, with no state change, when `cond` finds a prefix no PSP record covers.

    sr_vfpu_interp refuses the same prefixes on the same form."""
    return (f"if ({cond}) {{ s->pc={G(addr)}; "
            f"fprintf(stderr, \"VFPU_UNSUPPORTED: pc=0x{addr:08x} word=0x{w:08x} issue=326\\n\"); "
            f"sr_unimplemented({G(addr)}, \"VFPU {what} under a prefix is unmeasured; issue #326\"); "
            "sr_end(s, 0u, 0); return; } ")


def _vfpu_prefix_route(addr, w, body, cond=_VFPU_PREFIX_PENDING):
    """`body`, or sr_vfpu_prefixed (src/rt/recomp.h) when `cond` finds a pending prefix: the
    measured rules (PSP-VFPU-PREFIX-002, issue #326) are the single-step interpreter's, and what
    it refuses stops the run by name."""
    return (f"{{ if ({cond}) {{ s->pc={G(addr)}; if (sr_vfpu_prefixed(s,0x{w:08x}u) == SR_VFPU_OTHER) {{ "
            f"fprintf(stderr, \"VFPU_UNSUPPORTED: pc=0x{addr:08x} word=0x{w:08x} issue=326\\n\"); "
            f"sr_unimplemented({G(addr)}, \"VFPU form under a prefix is unmeasured; issue #326\"); "
            f"sr_end(s, 0u, 0); return; }} }} else {{ {body} }} }}")


def _vfpu_forms_stmt(addr, w, what, body, cond=_VFPU_PREFIX_PENDING):
    """A form whose helper models some prefixes only (issue #326): `cond` finds the others.

    vh2f.s/.p, vuc2i.s, vsocp.s/.p, vwbn.s and vrndf1.s/vrndf2.s were measured on a
    PSP-3000 (2026-10-28, PSP-VFPU-FORMS-001), and vdet, vsbn.s and vuc2i with .q size bits
    come from pspautotests e37443a6 words recorded on a PSP; the rules are the recomp.h
    helpers sr_vfpu_interp also calls. By default every pending prefix goes to the
    interpreter; a form that takes some consumes them in its body. None of these forms writes
    VFPU_CC.
    """
    return _vfpu_prefix_route(addr, w, body, cond)


def _vfpu_forms_effect(addr, w, jump, sel, n):
    """The PSP-VFPU-FORMS-001 forms at their measured widths, or None."""
    key = (jump, sel, n)
    handler = _VFPU_SPECIAL_FORM_TABLE.get(key)
    if handler is None and jump >= 24 and n == 1:
        handler = _VFPU_SPECIAL_FORM_TABLE.get((jump, None, n))
    return None if handler is None else handler(addr, w)


def _vfpu_form_vwbn(addr, w):
    d0 = vreg_indices(w & 0x7F, 1)[0]
    s0 = vreg_indices((w >> 8) & 0x7F, 1)[0]
    # A negate of lane 0 flips the source's sign bit first (PSP-VFPU-FORMS-001).
    return _vfpu_forms_stmt(addr, w, "vwbn.s",
                            f"s->vi[{d0}]=sr_vfpu_wbn(s->vi[{s0}]^(((s->vfpuCtrl[0]>>16)&1u)<<31),"
                            f"{(w >> 16) & 0xFF}u);{_EAT}",
                            "(s->vfpuCtrl[0]&0x1103u) || s->vfpuCtrl[1]!=0xe4u || s->vfpuCtrl[2]!=0u")


def _vfpu_form_vrndf(addr, w):
    sel = (w >> 16) & 0x1F
    d0 = vreg_indices(w & 0x7F, 1)[0]
    return _vfpu_forms_stmt(addr, w, f"vrndf{sel - 1}.s",
                            f"s->vi[{d0}]=sr_vfpu_rndf_step(&s->vfpuCtrl[8],{sel - 2});")


def _vfpu_form_vh2f(addr, w):
    n = vec_size(w)
    vd, vs = w & 0x7F, (w >> 8) & 0x7F
    si, di = vreg_indices(vs, n), vreg_indices(vd, 2 * n)
    calc = " ".join(f"_d[{2 * i}]=sr_vfpu_h2f(_x[{i}]&0xFFFFu); "
                    f"_d[{2 * i + 1}]=sr_vfpu_h2f(_x[{i}]>>16);" for i in range(n))
    return "{ " + _vfpu_raw_unpack(si, di, calc) + " }"


def _vfpu_raw_unpack(si, di, calc):
    """Words _x[] read under the S prefix, `calc` to _d[], written under the D prefix.

    vh2f, vuc2i.s and vus2i: S acts on the raw source words, T changes nothing and D
    saturates each result word as a float (pspautotests 49ed32cd tests/cpu/vfpu
    prefix_unpack.expected and prefix_consume.expected, recorded on a PSP)."""
    return (f"float _s[4],_o[4]; uint32_t _x[4],_d[4]; "
            f"sr_vread(_s,s,{_arr(si)},{len(si)},s->vfpuCtrl[0]); memcpy(_x,_s,{4 * len(si)}); {calc} "
            f"memcpy(_o,_d,{4 * len(di)}); sr_vwrite(s,{_arr(di)},_o,{len(di)},s->vfpuCtrl[2]);{_EAT}")


VUS2I_T_C000_C200 = 0xD03A8008


def _vfpu_form_vus2i(addr, w):
    size = vec_size(w)
    # PSP-VFPU-RESERVED-001 observed only this triple word. It reads two
    # source lanes like .p, with the identity-prefix restriction below.
    if size == 3 and w != VUS2I_T_C000_C200:
        return None
    n = min(size, 2)
    vd, vs = w & 0x7F, (w >> 8) & 0x7F
    si, di = vreg_indices(vs, n), vreg_indices(vd, 2 * n)
    calc = " ".join(f"_d[{2 * i}]=sr_vfpu_us2i(_x[{i}]); "
                    f"_d[{2 * i + 1}]=sr_vfpu_us2i(_x[{i}]>>16);" for i in range(n))
    return _vfpu_forms_stmt(addr, w, f"vus2i.{'spt'[size - 1]}", _vfpu_raw_unpack(si, di, calc),
                            _VFPU_PREFIX_PENDING if size == 3
                            else f"sr_vfpu_unpack_unrecorded(s->vfpuCtrl[0],{n})")


def _vfpu_form_vuc2i(addr, w):
    if not _byte_unpack_source_ok(w):
        return None
    vd, vs = w & 0x7F, (w >> 8) & 0x7F
    si, di = vreg_indices(vs, 1), vreg_indices(vd, 4)
    single = vec_size(w) == 1
    calc = " ".join(f"_d[{i}]=sr_vfpu_uc2i(_x[0]>>{8 * i});" for i in range(4))
    return _vfpu_forms_stmt(addr, w, f"vuc2i.{'qs'[single]}", _vfpu_raw_unpack(si, di, calc),
                            "sr_vfpu_unpack_unrecorded(s->vfpuCtrl[0],1)" if single else _VFPU_PREFIX_PENDING)


def _vfpu_form_vsocp(addr, w):
    n = vec_size(w)
    vd, vs = w & 0x7F, (w >> 8) & 0x7F
    si, di = vreg_indices(vs, n), vreg_indices(vd, 2 * n)
    reads = " ".join(f"_x[{i}]=s->vi[{si[i]}];" for i in range(n))
    calc = " ".join(f"sr_vfpu_socp(_x[{i}],&_d[{2 * i}]);" for i in range(n))
    writes = " ".join(f"s->vi[{di[i]}]=_d[{i}];" for i in range(2 * n))
    return _vfpu_forms_stmt(addr, w, f"vsocp.{'sp'[n - 1]}",
                            f"uint32_t _x[2],_d[4]; {reads} {calc} {writes}{_EAT}",
                            # A negate and a swizzle in S change nothing (PSP-VFPU-FORMS-001).
                            "(s->vfpuCtrl[0]&0xff00u) || s->vfpuCtrl[1]!=0xe4u || s->vfpuCtrl[2]!=0u")


_VFPU_SPECIAL_FORM_TABLE: dict[tuple[int, int | None, int], Any] = {
    **{(jump, None, 1): _vfpu_form_vwbn for jump in range(24, 32)},
    (1, 2, 1): _vfpu_form_vrndf, (1, 3, 1): _vfpu_form_vrndf,
    (1, 19, 1): _vfpu_form_vh2f, (1, 19, 2): _vfpu_form_vh2f,
    (1, 24, 1): _vfpu_form_vuc2i, (1, 24, 4): _vfpu_form_vuc2i,
    (1, 26, 1): _vfpu_form_vus2i, (1, 26, 2): _vfpu_form_vus2i, (1, 26, 3): _vfpu_form_vus2i,
    (2, 5, 1): _vfpu_form_vsocp, (2, 5, 2): _vfpu_form_vsocp,
}


# VFPU9 forms whose semantics follow the 2026-10-24 PSP-3000 measurement (issue
# #326) and live only in sr_vfpu_interp: op9 -> (name, vector sizes it accepts).
# The AOT routes exactly these sizes to the interpreter; any other size raises
# Unsupported, matching the interpreter's SR_VFPU_OTHER for it.
_VFPU9_INTERP_ROUTED = {
    0x02: ("vbfy1", (2, 4)),
    0x03: ("vbfy2", (4,)),
    0x00: ("vsrt1", (4,)),
    0x01: ("vsrt2", (4,)),
    0x08: ("vsrt3", (4,)),
    0x09: ("vsrt4", (4,)),
    0x06: ("vfad", (2, 3, 4)),
    0x07: ("vavg", (2, 3, 4)),
    0x0A: ("vsgn", (1, 2, 3, 4)),
    0x19: ("vt4444", (4,)),
    # pspautotests e37443a6 colors.expected and overlap.expected (recorded on a PSP), identity
    # prefixes only.
    0x1A: ("vt5551", (4,)),
    0x1B: ("vt5650", (4,)),
}


# vqmul.q and vcrsp.t lanes as (sign, S lane, T lane) terms, in source order. Each lane is one
# sr_vfpu_sop() call (src/rt/recomp.h) over its terms, a subtracted term negating its S operand,
# the same call sr_vfpu_interp makes, so both lanes return the measured sum of products
# (PSP-3000 dot/matrix read, issue #326).
_VQMUL_TERMS = (
    ((1, 0, 3), (1, 1, 2), (-1, 2, 1), (1, 3, 0)),
    ((-1, 0, 2), (1, 1, 3), (1, 2, 0), (1, 3, 1)),
    ((1, 0, 1), (-1, 1, 0), (1, 2, 3), (1, 3, 2)),
    ((-1, 0, 0), (-1, 1, 1), (-1, 2, 2), (1, 3, 3)),
)
_VCRSP_TERMS = (
    ((1, 1, 2), (-1, 2, 1)),
    ((1, 2, 0), (-1, 0, 2)),
    ((1, 0, 1), (-1, 1, 0)),
)


def _vf_chain(terms, si=None, ti=None):
    """One signed sum of products over _s and _t, or over the registers si and ti as they are."""
    s_lanes = [f"s->v[{i}]" for i in si] if si else [f"_s[{i}]" for i in range(4)]
    t_lanes = [f"s->v[{i}]" for i in ti] if ti else [f"_t[{i}]" for i in range(4)]
    sa = ",".join(f"{'-' if sign < 0 else ''}{s_lanes[i]}" for sign, i, _ in terms)
    sb = ",".join(t_lanes[j] for _, _, j in terms)
    return f"sr_vfpu_sop((const float[]){{{sa}}},(const float[]){{{sb}}},{len(terms)})"


def _vf_cross_lanes(table, di, si, ti):
    """The lanes of vcrsp.t or vqmul.q in _d. The PSP writes them from the last to the first, and each
    reads S and T from the registers as they are by then, so a destination on an operand is read back
    (pspautotests 49ed32cd overlap_vcrsp.expected; PSP-VFPU-PREFIX-003). _s and _t keep the operands
    as first read: the NaN trap reports them, as sr_vfpu_interp does."""
    order = range(len(table) - 1, -1, -1)
    if set(di) & (set(si) | set(ti)):
        return "".join(f"_d[{lane}]={_vf_chain(table[lane], si, ti)}; s->v[{di[lane]}]=_d[{lane}]; "
                       for lane in order)
    return "".join(f"_d[{lane}]={_vf_chain(table[lane])}; " for lane in order)


# VFPU memory forms under --lle-cpu use the same sr_cpu_guard_access() call
# as _lle_access_stmt() (spec 3.3, runs PSP-A3-08..15): lv.s/sv.s width 4,
# lv.q/sv.q width 16, lvl/lvr/svl/svr width 0 (never guarded, like
# lwl/lwr/swl/swr). PSP-A3-12 (sv.s+2 AdES), PSP-A3-13 (sv.q+8 AdES),
# PSP-A3-14 (lv.q+4 in a delay slot: BD 1, EPC = branch) and PSP-A3-15
# (lvl.q at odd completes) confirm this guard; no VFPU alignment cell
# remains synthetic.
# lvl.q/lvr.q/svl.q/svr.q: their left/right merge behavior lives in the
# single-step interpreter so codegen cannot accidentally treat them as aligned lv.q.
# MEASURED (PSP-A3-11): they bypass alignment guarding with width 0, exactly
# like lwl/lwr/swl/swr, so lle_cpu leaves this emission unchanged.
# lv.q / sv.q. Aligned accesses stay native; a dynamic alignment violation is
# delegated to the same authoritative decoder as the explicit left/right forms.
# MEASURED (PSP-A3-09/10): quads need 16-byte alignment with the load/store
# code, so under --lle-cpu the same sr_cpu_guard_access() call as scalars
# runs first (width 16); default emission below is unchanged.
# lv.s / sv.s. MEASURED (PSP-A3-08): singles need 4-byte alignment (AdEL),
# so under --lle-cpu the same sr_cpu_guard_access() call as scalars runs
# first (width 4); default emission below is unchanged.
# COP2 mfc2/mtc2
# VFPU0 / VFPU1

def vfpu_effect(addr, w, lle_cpu=None, delay_branch_pc=None, *, options=None):
    """Dispatch one VFPU encoding through its opcode and form fields."""
    options = _options_for_call(options, lle_cpu=lle_cpu)
    op, sub = w >> 26, (w >> 23) & 7
    if op == 0x3C:
        selector = (sub, (w >> 21) & 0x1F if sub == 7 else None)
    elif op in (0x18, 0x19):
        selector = sub
    else:
        selector = None
    handler = _VFPU_OPCODE_FORM_TABLE.get((op, selector))
    if handler is None:
        raise Unsupported(f"VFPU opcode 0x{op:02x} sub 0x{sub:x} at 0x{addr:08x}")
    if op in (0x32, 0x36, 0x3a, 0x3e) and rs(w) == 0:
        # A signed offset from $zero cannot reach PSP RAM. Check LLE faults first.
        guard = ""
        if options.lle_cpu:
            width = 16 if op in (0x36, 0x3e) else 4
            branch = G(delay_branch_pc) if delay_branch_pc is not None else "0u"
            guard = (f"if (sr_cpu_guard_access(s, {simm(w & ~3)}, {width}u, {int(op >= 0x3a)}, "
                     f"{G(addr)}, {branch}, {int(delay_branch_pc is not None)}u)) "
                     "{ sr_end(s, 0u, 0); return; } ")
        return guard + _vfpu_mem_interp_stmt(addr, w), None, 0
    return handler(addr, w, options, delay_branch_pc)

def _vfpu_control_immediate(addr, w, options, delay_branch_pc):
    regnum = (w >> 24) & 3
    return _VFPU37_REG_FORMS[regnum](addr, w, options, delay_branch_pc)


def _vfpu37_control_register(addr, w, options, delay_branch_pc):
    regnum = (w >> 24) & 3
    data = w & 0xFFFFF
    data &= _VFPU37_CONTROL_MASKS[regnum]
    return f"s->vfpuCtrl[{regnum}] = 0x{data:x}u;", None, 0


def _vfpu37_immediate_register(addr, w, options, delay_branch_pc):
    vt = (w >> 16) & 0x7F
    imm = w & 0xFFFF
    if (w >> 23) & 1:
        # vfim.s maps the half as vh2f does (sr_vfpu_h2f; pspautotests e37443a6
        # tests/cpu/vfpu/vfim.expected and the PSP-VFPU-PREFIX-001 cells).
        bits = f"sr_vfpu_h2f(0x{imm:04x}u)"
    else:
        iv = imm - 0x10000 if imm & 0x8000 else imm
        bits = f"0x{struct.unpack('<I', struct.pack('<f', float(iv)))[0]:08x}u"
    i0 = vreg_indices(vt, 1)[0]
    body = (f"uint32_t _bits={bits}; float _d[1]; memcpy(_d,&_bits,4); "
            f"sr_vwrite(s,{_arr([i0])},_d,1,s->vfpuCtrl[2]);{_EAT}")
    return "{ " + body + " }", None, 0


_VFPU37_REG_FORMS = {0: _vfpu37_control_register, 1: _vfpu37_control_register,
                     2: _vfpu37_control_register, 3: _vfpu37_immediate_register}
_VFPU37_CONTROL_MASKS = {0: 0xFFFFF, 1: 0xFFFFF, 2: 0xFFF}
def _vfpu4_effect(addr, w, options, delay_branch_pc):
    vd, vs = w & 0x7F, (w >> 8) & 0x7F
    n = vec_size(w)
    # Preserve the decoder's fail-closed register-field validation before dispatch.
    _ = vreg_indices(vd, n), vreg_indices(vs, n)
    jump = (w >> 21) & 0x1F
    rt_selector = (w >> 16) & 0x1F
    prefix_form = _VFPU4_PREFIX_FORMS.get((jump, rt_selector, vec_size(w)))
    if prefix_form is not None:
        return prefix_form(addr, w, options, delay_branch_pc)
    forms = _vfpu_forms_effect(addr, w, jump, rt_selector, vec_size(w))
    if forms is not None:
        return forms, None, 0
    routed = _VFPU7_INTERP_ROUTED.get(rt_selector) if jump == 0x01 else None
    if (routed is not None and vec_size(w) in routed[1]
            and (rt_selector != 0x19 or _byte_unpack_source_ok(w))):
        return _vfpu_interp_stmt(addr, w), None, 0
    handler = _VFPU4_JUMP_FORMS.get(jump)
    if handler is None:
        raise Unsupported(f"VFPU4 jump 0x{jump:02x} at 0x{addr:08x}")
    return handler(addr, w, options, delay_branch_pc)


def _vfpu4_vrndi_single(addr, w, options, delay_branch_pc):
    return _vrndi_single_stmt(addr, w), None, 0


_VFPU4_PREFIX_FORMS = {(0x01, 0x01, 1): _vfpu4_vrndi_single}

# vcmov
def _vfpu4_vcmov(addr, w, options, delay_branch_pc):
    vd, vs = w & 0x7F, (w >> 8) & 0x7F
    n = vec_size(w)
    di, si = vreg_indices(vd, n), vreg_indices(vs, n)
    tf = (w >> 19) & 1
    imm3 = (w >> 16) & 7
    rd_st = (f"float _s[4],_d[4]; sr_vread(_s,s,{_arr(si)},{n},s->vfpuCtrl[0]); "
             f"sr_vread(_d,s,{_arr(di)},{n},s->vfpuCtrl[1]); ")
    handler = _VFPU4_VCMOV_IMM_FORMS.get(imm3)
    if handler is None:
        raise Unsupported(f"vcmov imm3 {imm3} at 0x{addr:08x}")
    move = handler(n, imm3, tf)
    body = (rd_st + move + _vfpu_zero_outside(n)
            + _nanv(addr, "vcmov.s", vd, "_d", n, "_s", n, "_d", n,
                    options=options)
            + f"sr_vwrite(s,{_arr(di)},_d,{n},s->vfpuCtrl[2]);{_EAT}")
    return "{ " + body + " }", None, 0


def _vfpu4_vcmov_control_bit(n, imm3, tf):
    return (f"if (((s->vfpuCtrl[3] >> {imm3}) & 1u) == {1 - tf}u) "
            f"{{ for(int _i=0;_i<{n};_i++) _d[_i]=_s[_i]; }} ")


def _vfpu4_vcmov_lane_bits(n, imm3, tf):
    return (f"for(int _i=0;_i<{n};_i++) "
            f"if (((s->vfpuCtrl[3] >> _i) & 1u) == {1 - tf}u) _d[_i]=_s[_i]; ")


def _vfpu4_vcmov_clear_bit(n, imm3, tf):
    # Condition 7 is always clear, whatever VFPU_CC holds: vcmovt never moves and vcmovf always
    # does (PSP-VFPU-UNMODELED-001; pspautotests 49ed32cd tests/cpu/vfpu/undefined.expected).
    return f"for(int _i=0;_i<{n};_i++) _d[_i]=_s[_i]; " if tf else ""


_VFPU4_VCMOV_IMM_FORMS = {
    0: _vfpu4_vcmov_control_bit, 1: _vfpu4_vcmov_control_bit,
    2: _vfpu4_vcmov_control_bit, 3: _vfpu4_vcmov_control_bit,
    4: _vfpu4_vcmov_control_bit, 5: _vfpu4_vcmov_control_bit,
    6: _vfpu4_vcmov_lane_bits, 7: _vfpu4_vcmov_clear_bit,
}

# vocp
def _vfpu4_vocp(addr, w, options, delay_branch_pc):
    n = vec_size(w)
    vd, vs = w & 0x7F, (w >> 8) & 0x7F
    _ = vreg_indices(vd, n), vreg_indices(vs, n)
    op9 = (w >> 16) & 0x1F
    handler = _VFPU4_VOCP_OP9_FORMS.get(op9)
    if handler is not None:
        return handler(addr, w, options, delay_branch_pc)
    routed = _VFPU9_INTERP_ROUTED.get(op9)
    if routed is not None and n in routed[1]:
        # Measured rules (forced vbfy prefixes, canonical NaN, denormal
        # flush, sign-bit vsgn, vt4444/vt5551/vt5650 packing) have one owner.
        return _vfpu_interp_stmt(addr, w), None, 0
    raise Unsupported(f"VFPU9 op 0x{op9:02x} at 0x{addr:08x}")


def _vfpu4_vocp_direct(addr, w, options, delay_branch_pc):
    vd, vs = w & 0x7F, (w >> 8) & 0x7F
    n = vec_size(w)
    si, di = vreg_indices(vs, n), vreg_indices(vd, n)
    body = (f"float _s[4],_t[4],_d[4]; "
            f"sr_vread(_s,s,{_arr(si)},{n},s->vfpuCtrl[0]|0xF0000u); "
            f"sr_vread(_t,s,{_arr(si)},{n},(s->vfpuCtrl[1]&~0xFFu)|0x55u|0xF000u); "
            f"for(int _i=0;_i<{n};_i++) _d[_i]=isnan(_s[_i])?sr_vfpu_from_bits(0x7f800001u):_t[_i]+_s[_i]; "
            f"sr_vfpu_zero_outside(_d,{n},s->vfpuCtrl[0],0xe4u); "
            + _nanv(addr, "vocp.s", vd, "_d", n, "_s", n, "_t", n,
                    options=options)
            + f"sr_vwrite(s,{_arr(di)},_d,{n},s->vfpuCtrl[2]);{_EAT}")
    return "{ " + body + " }", None, 0


_VFPU4_VOCP_OP9_FORMS = {4: _vfpu4_vocp_direct}

# vcst
def _vfpu4_vcst(addr, w, options, delay_branch_pc):
    vd = w & 0x7F
    n = vec_size(w)
    di = vreg_indices(vd, n)
    _ = vreg_indices((w >> 8) & 0x7F, n)
    val = _flit(_VFPU_CST[(w >> 16) & 0x1F])
    body = (f"float _d[4]; for(int _i=0;_i<{n};_i++) _d[_i]={val}; "
            f"sr_vwrite(s,{_arr(di)},_d,{n},s->vfpuCtrl[2]);{_EAT}")
    return "{ " + body + " }", None, 0

def _vfpu4_integer_conversion(addr, w, options, delay_branch_pc):
    idx7 = (w >> 16) & 0x1F
    if idx7 in (22, 23) and vec_size(w) == 1:  # vsbz.s, vlgb.s (PSP-VFPU-PREFIX-004)
        dst = vreg_indices(w & 127, 1)[0]
        src = vreg_indices((w >> 8) & 127, 1)[0]
        return f"{{ sr_vfpu_exponent(s,{dst},{src},{idx7 - 22});{_EAT} }}", None, 0
    handler = _VFPU4_INTEGER_CONVERSION_FORMS.get(idx7)
    if handler is None:
        raise Unsupported(f"VFPU7 op 0x{idx7:02x} at 0x{addr:08x}")
    return handler(addr, w, options, delay_branch_pc)


def _vfpu4_vs2i(addr, w, options, delay_branch_pc):
    vd, vs = w & 0x7F, (w >> 8) & 0x7F
    n = vec_size(w)
    si = vreg_indices(vs, n)
    oz_n = 2
    sz_n = n
    if sz_n in (4, 3):
        sz_n = 2
        oz_n = 4
    elif sz_n == 2:
        oz_n = 4
    num_src = sz_n
    lines = [
        _vfpu_prefix_stop(addr, w, "vs2i", f"sr_vfpu_unpack_unrecorded(s->vfpuCtrl[0],{num_src})"),
        f"uint32_t _s[4], _d[4] = {{0}};",
        f"sr_vread((float*)_s, s, {_arr(si[:num_src])}, {num_src}, s->vfpuCtrl[0]);",
    ]
    for i in range(num_src):
        lines.append(f"_d[{i * 2}] = (_s[{i}] & 0xFFFFu) << 16;")
        lines.append(f"_d[{i * 2 + 1}] = _s[{i}] & 0xFFFF0000u;")
    # Output is double-width (oz_n lanes): index the destination at oz_n, not a slice of
    # the source-sized list, which under-filled the compound literal for vs2i.s/.p.
    lines.append(f"sr_vwrite(s, {_arr(vreg_indices(vd, oz_n))}, (float*)_d, {oz_n}, s->vfpuCtrl[2]);{_EAT}")
    return "{ " + " ".join(lines) + " }", None, 0


def _vfpu4_vi2uc(addr, w, options, delay_branch_pc):
    vd, vs = w & 0x7F, (w >> 8) & 0x7F
    lines = ["int32_t _s[4]; uint32_t _d[2] = {0};",
             f"sr_vread((float*)_s, s, {_arr(vreg_indices(vs, 4))}, 4, s->vfpuCtrl[0]);"]
    for i in range(4):
        lines.append(f"{{ int32_t _v = _s[{i}]; if (_v < 0) _v = 0; _v >>= 23; _d[0] |= ((uint32_t)_v & 0xFFu) << {i * 8}; }}")
    lines.append(f"sr_vwrite(s, {_arr(vreg_indices(vd, 1))}, (float*)_d, 1, s->vfpuCtrl[2]);{_EAT}")
    return "{ " + " ".join(lines) + " }", None, 0


def _vfpu4_vi2c(addr, w, options, delay_branch_pc):
    vd, vs = w & 0x7F, (w >> 8) & 0x7F
    lines = ["int32_t _s[4]; uint32_t _d[2] = {0};",
             f"sr_vread((float*)_s, s, {_arr(vreg_indices(vs, 4))}, 4, s->vfpuCtrl[0]);"]
    for i in range(4):
        lines.append(f"{{ uint32_t _v = _s[{i}]; _d[0] |= ((_v >> 24) & 0xFFu) << {i * 8}; }}")
    lines.append(f"sr_vwrite(s, {_arr(vreg_indices(vd, 1))}, (float*)_d, 1, s->vfpuCtrl[2]);{_EAT}")
    return "{ " + " ".join(lines) + " }", None, 0


def _vfpu_pair_pack_stop(addr, w, n):
    """vi2us and vi2s of a pair refuse a swizzle that leaves it: it replays an earlier word of the
    prefix unit, as on the unpacks (PSP-VFPU-PREFIX-002, vi2us.p and vi2s.p)."""
    return "" if n > 2 else _vfpu_prefix_stop(
        addr, w, "vi2us/vi2s", "sr_vfpu_unpack_unrecorded(s->vfpuCtrl[0],2)")


def _vfpu4_vi2us(addr, w, options, delay_branch_pc):
    vd, vs = w & 0x7F, (w >> 8) & 0x7F
    n = vec_size(w)
    lines = [_vfpu_pair_pack_stop(addr, w, n),
             "int32_t _s[4]; uint32_t _d[2] = {0};",
             f"sr_vread((float*)_s, s, {_arr(vreg_indices(vs, 4))}, 4, s->vfpuCtrl[0]);",
             f"int _elems = ({n} + 1) / 2;",
             "for (int _i = 0; _i < _elems; _i++) {",
             "    int32_t _low = _s[_i * 2];",
             "    int32_t _high = _s[_i * 2 + 1];",
             "    if (_low < 0) _low = 0;",
             "    if (_high < 0) _high = 0;",
             "    _low >>= 15; _high >>= 15;",
             "    _d[_i] = ((uint32_t)_low & 0xFFFFu) | (((uint32_t)_high & 0xFFFFu) << 16);",
             "}"]
    oz_n = 2 if n in (4, 3) else 1
    lines.append(f"sr_vwrite(s, {_arr(vreg_indices(vd, oz_n))}, (float*)_d, {oz_n}, s->vfpuCtrl[2]);{_EAT}")
    return "{ " + " ".join(lines) + " }", None, 0


def _vfpu4_vi2s(addr, w, options, delay_branch_pc):
    vd, vs = w & 0x7F, (w >> 8) & 0x7F
    n = vec_size(w)
    lines = [_vfpu_pair_pack_stop(addr, w, n),
             "int32_t _s[4]; uint32_t _d[2] = {0};",
             f"sr_vread((float*)_s, s, {_arr(vreg_indices(vs, 4))}, 4, s->vfpuCtrl[0]);",
             f"int _elems = ({n} + 1) / 2;",
             "for (int _i = 0; _i < _elems; _i++) {",
             "    uint32_t _low = _s[_i * 2];",
             "    uint32_t _high = _s[_i * 2 + 1];",
             "    _low >>= 16; _high >>= 16;",
             "    _d[_i] = (_low & 0xFFFFu) | (_high << 16);",
             "}"]
    oz_n = 2 if n in (4, 3) else 1
    lines.append(f"sr_vwrite(s, {_arr(vreg_indices(vd, oz_n))}, (float*)_d, {oz_n}, s->vfpuCtrl[2]);{_EAT}")
    return "{ " + " ".join(lines) + " }", None, 0


_VFPU4_INTEGER_CONVERSION_FORMS = {
    27: _vfpu4_vs2i, 28: _vfpu4_vi2uc, 29: _vfpu4_vi2c,
    30: _vfpu4_vi2us, 31: _vfpu4_vi2s,
}

# vf2i
def _vfpu4_vf2i(addr, w, options, delay_branch_pc):
    jump = (w >> 21) & 0x1F
    vd, vs = w & 0x7F, (w >> 8) & 0x7F
    n = vec_size(w)
    di, si = vreg_indices(vd, n), vreg_indices(vs, n)
    imm = (w >> 16) & 0x1F
    lines = [
        f"float _s[4]; uint32_t _d[4]; const uint8_t _di[{n}]={{{','.join(str(x) for x in di)}}};",
        f"sr_vread(_s, s, {_arr(si)}, {n}, s->vfpuCtrl[0]);",
        f"for (int _i = 0; _i < {n}; _i++)",
        f"    _d[_i] = sr_vfpu_to_word(_s[_i], {jump - 16}u, {imm}u);"
    ]
    lines.append(
        f"for (int _i = 0; _i < {n}; _i++) if (!((s->vfpuCtrl[2] >> (8 + _i)) & 1u)) s->vi[_di[_i]] = _d[_i];{_EAT}"
    )
    return "{ " + " ".join(lines) + " }", None, 0

# vi2f
def _vfpu4_vi2f(addr, w, options, delay_branch_pc):
    vd, vs = w & 0x7F, (w >> 8) & 0x7F
    n = vec_size(w)
    di, si = vreg_indices(vd, n), vreg_indices(vs, n)
    imm = (w >> 16) & 0x1F
    mult = 1.0 / float(1 << imm)
    mult_str = f"{mult:.9g}"
    if "." not in mult_str and "e" not in mult_str:
        mult_str += ".0f"
    else:
        mult_str += "f"
    lines = [
        f"int32_t _s[4]; float _d[4];",
        f"sr_vread((float*)_s, s, {_arr(si)}, {n}, s->vfpuCtrl[0]);",
        f"for (int _i = 0; _i < {n}; _i++) _d[_i] = (float)_s[_i] * {mult_str};",
        f"sr_vwrite(s, {_arr(di)}, _d, {n}, s->vfpuCtrl[2]);{_EAT}"
    ]
    return "{ " + " ".join(lines) + " }", None, 0

def _vfpu4_vv2op(addr, w, options, delay_branch_pc):
    optype = (w >> 16) & 0x1F
    handler = _VFPU4_VV2OP_FORMS.get(optype)
    if handler is None:
        raise Unsupported(f"VV2Op optype {optype} at 0x{addr:08x}")
    return handler(addr, w, options, delay_branch_pc)


def _vfpu4_vv2op_basic(addr, w, options, delay_branch_pc):
    vd, vs = w & 0x7F, (w >> 8) & 0x7F
    n = vec_size(w)
    di, si = vreg_indices(vd, n), vreg_indices(vs, n)
    optype = (w >> 16) & 0x1F
    per = {0: "_s[_i]", 1: "_s[_i]", 2: "_s[_i]",
           4: "(_s[_i]<=0.0f?0.0f:(_s[_i]>1.0f?1.0f:_s[_i]))",
           5: "(_s[_i]<-1.0f?-1.0f:(_s[_i]>1.0f?1.0f:_s[_i]))"}[optype]
    # vabs and vneg set a prefix bit of their own, and vsat1's own [-1:1] replaces the D
    # prefix's saturation (pspautotests 49ed32cd tests/cpu/vfpu/prefix_consume.expected).
    sprefix = {1: "sr_vfpu_abs_prefix(s->vfpuCtrl[0])",
               2: "sr_vfpu_neg_prefix(s->vfpuCtrl[0])"}.get(optype, "s->vfpuCtrl[0]")
    dprefix = "s->vfpuCtrl[2]&0xf00u" if optype == 5 else "s->vfpuCtrl[2]"
    body = (f"float _s[4],_d[4]; sr_vread(_s,s,{_arr(si)},{n},{sprefix}); "
            f"for(int _i=0;_i<{n};_i++) _d[_i]={per}; "
            + _vfpu_zero_outside(n, "0xe4u")
            + _nanv(addr, "vv2op.s", vd, "_d", n, "_s", n, options=options)
            + f"sr_vwrite(s,{_arr(di)},_d,{n},{dprefix});{_EAT}")
    return "{ " + body + " }", None, 0


def _ordered_lanes(addr, name, vd, di, si, expr, sp, options, ti=None):
    # PSP-VFPU-PREFIX-004 records this order for vrcp.q and vdiv.q. Their other widths and the other
    # last-lane functions follow by extension.
    n = len(di)
    tp = "s->vfpuCtrl[1]" if ti else "0xe4u"
    body = (f"float _s[4],_d[4]; " + ("float _t[4]; " if ti else "")
            + f"for(int _i={n-1};_i>=0;_i--){{ int _last=_i=={n-1}; "
            f"sr_vread(_s+_i,s,{_arr(si)}+_i,1,_last?{sp}:0xe4u); ")
    if ti:
        body += f"sr_vread(_t+_i,s,{_arr(ti)}+_i,1,_last?{tp}:0xe4u); "
    body += (f"_d[_i]={expr}; if(_last) sr_vfpu_last_lane_zero(_d,{n},{sp},{tp}); "
             f"sr_vwrite(s,{_arr(di)}+_i,_d+_i,1,_last?s->vfpuCtrl[2]:0u); }} "
             + _nanv(addr, name, vd, "_d", n, "_s", n, "_t" if ti else None, n, options=options))
    return "{ " + body + _EAT + " }", None, 0


def _vfpu4_vv2op_transcendental(addr, w, options, delay_branch_pc):
    # Optype 28 is vrexp2, which a PSP-3000 measured as exp2(-x) (PSP-VFPU-TRANSCENDENTAL-001,
    # 2026-10-15), not a negated exp2. The other negated entries (25, 27, 29, 30, 31) are
    # encodings no probe has covered; they keep the negation of the positive operation.
    trans = {16: "sr_vfpu_rcp(_s[_i])", 17: "sr_vfpu_rsqrt(_s[_i])",
             18: "sr_vfpu_sin(_s[_i])", 19: "sr_vfpu_cos(_s[_i])",
             20: "sr_vfpu_exp2(_s[_i])", 21: "sr_vfpu_log2(_s[_i])",
             22: "sr_vfpu_sqrt(_s[_i])", 23: "sr_vfpu_asin(_s[_i])",
             24: "-sr_vfpu_rcp(_s[_i])", 25: "-sr_vfpu_rsqrt(_s[_i])",
             26: "-sr_vfpu_sin(_s[_i])", 27: "-sr_vfpu_cos(_s[_i])",
             28: "sr_vfpu_exp2(-_s[_i])", 29: "-sr_vfpu_log2(_s[_i])",
             30: "-sr_vfpu_sqrt(_s[_i])", 31: "-sr_vfpu_asin(_s[_i])"}
    vd, vs = w & 0x7F, (w >> 8) & 0x7F
    n = vec_size(w)
    di, si = vreg_indices(vd, n), vreg_indices(vs, n)
    optype = (w >> 16) & 0x1F
    # The prefixes reach the last lane only (sr_vfpu_last_lane_read, src/rt/recomp.h). vnrcp,
    # vnsin, vrexp2 and vnasin set the S negate bit themselves, so the user's changes nothing.
    # The prefix rule is INFERRED for vnsin and vnasin.
    sprefix = "s->vfpuCtrl[0]&~0x10000u" if optype in (24, 26, 28, 31) else "s->vfpuCtrl[0]"
    if any(di[i] in si[:i] for i in range(1, n)):
        return _ordered_lanes(addr, _TRANS_NAME[optype], vd, di, si, trans[optype], sprefix, options)
    body = (f"float _s[4],_d[4]; sr_vfpu_last_lane_read(_s,s,{_arr(si)},{n},{sprefix}); "
            f"for(int _i=0;_i<{n};_i++) _d[_i]={trans[optype]}; "
            f"sr_vfpu_last_lane_zero(_d,{n},s->vfpuCtrl[0],0xe4u); "
            + _nanv(addr, _TRANS_NAME[optype], vd, "_d", n, "_s", n,
                    options=options)
            + f"sr_vfpu_last_lane_write(s,{_arr(di)},_d,{n},s->vfpuCtrl[2]);{_EAT}")
    return "{ " + body + " }", None, 0


def _vfpu4_vv2op_constant(addr, w, options, delay_branch_pc):
    vd = w & 0x7F
    n = vec_size(w)
    di = vreg_indices(vd, n)
    optype = (w >> 16) & 0x1F
    body = (f"float _d[4]; sr_vfpu_const_read(_d,s,{n},{'0x0u' if optype == 6 else '0x55u'},s->vfpuCtrl[0]); "
            f"sr_vwrite(s,{_arr(di)},_d,{n},s->vfpuCtrl[2]);{_EAT}")
    return "{ " + body + " }", None, 0


def _vfpu4_vv2op_identity(addr, w, options, delay_branch_pc):
    vd = w & 0x7F
    n = vec_size(w)
    di = vreg_indices(vd, n)
    one = 1 << 2 * (vd & (3 if n >= 3 else 1))
    body = (f"float _d[4]; sr_vfpu_const_read(_d,s,{n},0x{one:x}u,s->vfpuCtrl[0]); "
            f"sr_vwrite(s,{_arr(di)},_d,{n},s->vfpuCtrl[2]);{_EAT}")
    return "{ " + body + " }", None, 0


_VFPU4_VV2OP_FORMS = {
    0: _vfpu4_vv2op_basic, 1: _vfpu4_vv2op_basic, 2: _vfpu4_vv2op_basic,
    4: _vfpu4_vv2op_basic, 5: _vfpu4_vv2op_basic,
    16: _vfpu4_vv2op_transcendental, 17: _vfpu4_vv2op_transcendental,
    18: _vfpu4_vv2op_transcendental, 19: _vfpu4_vv2op_transcendental,
    20: _vfpu4_vv2op_transcendental, 21: _vfpu4_vv2op_transcendental,
    22: _vfpu4_vv2op_transcendental, 23: _vfpu4_vv2op_transcendental,
    24: _vfpu4_vv2op_transcendental, 25: _vfpu4_vv2op_transcendental,
    26: _vfpu4_vv2op_transcendental, 27: _vfpu4_vv2op_transcendental,
    28: _vfpu4_vv2op_transcendental, 29: _vfpu4_vv2op_transcendental,
    30: _vfpu4_vv2op_transcendental, 31: _vfpu4_vv2op_transcendental,
    6: _vfpu4_vv2op_constant, 7: _vfpu4_vv2op_constant,
    3: _vfpu4_vv2op_identity,
}

_VFPU4_JUMP_FORMS = {
    0x15: _vfpu4_vcmov,
    0x02: _vfpu4_vocp,
    0x03: _vfpu4_vcst,
    0x01: _vfpu4_integer_conversion,
    0x10: _vfpu4_vf2i,
    0x11: _vfpu4_vf2i,
    0x12: _vfpu4_vf2i,
    0x13: _vfpu4_vf2i,
    0x14: _vfpu4_vi2f,
    0x00: _vfpu4_vv2op,
}

def _vfpu_left_right_effect(addr, w, options, delay_branch_pc):
    op = w >> 26
    vd, vs = w & 0x7F, (w >> 8) & 0x7F
    n = vec_size(w)
    _ = vreg_indices(vd, n), vreg_indices(vs, n)
    base = f"({R(rs(w))} + {simm(w & 0xFFFFFFFC)})"
    # Guest code pages are not guaranteed to remain mapped in the runtime image.
    # Pass the instruction captured from the ELF directly instead of asking dispatch
    # to reread it from MEM[pc] (which can be zero after loader/data overlays).
    run = _vfpu_mem_interp_stmt(addr, w)
    return run, (base if op == 0x3d else None), (16 if op == 0x3d else 0)
def _vfpu_quad_memory_effect(addr, w, options, delay_branch_pc):
    op = w >> 26
    handler = _VFPU_QUAD_MEMORY_FORMS.get(op)
    if handler is None:
        raise Unsupported(f"VFPU opcode 0x{op:02x} sub 0x{(w >> 23) & 7:x} at 0x{addr:08x}")
    return handler(addr, w, options, delay_branch_pc)


def _vfpu_lvq(addr, w, options, delay_branch_pc):
    lle_cpu = options.lle_cpu
    vt = ((w >> 16) & 0x1F) | ((w & 1) << 5)
    idx = vreg_indices(vt, 4)
    base = f"({R(rs(w))} + {simm(w & 0xFFFFFFFC)})"
    if lle_cpu:
        in_delay = 1 if delay_branch_pc is not None else 0
        branch = G(delay_branch_pc) if delay_branch_pc is not None else "0u"
        parts = " ".join(f"s->vi[{idx[i]}] = MEM_R32(_a + {i*4});" for i in range(4))
        return (f"{{ uint32_t _a = {base}; if (sr_cpu_guard_access(s, _a, 16u, 0, "
                f"{G(addr)}, {branch}, {in_delay}u)) {{ sr_end(s, 0u, 0); return; }} "
                f"if((_a&15u)==0 && sr_guest_span_readable(_a,16u)){{ {parts} }}else{{"
                f"{_vfpu_mem_interp_stmt(addr, w)} }} }}"), None, 0
    # The whole 16-byte span must be readable before any destination lane commits.
    parts = " ".join(f"s->vi[{idx[i]}] = MEM_R32(_a + {i*4});" for i in range(4))
    return (f"{{ uint32_t _a = {base}; if((_a&15u)==0 && sr_guest_span_readable(_a,16u)){{ {parts} }}else{{"
            f"{_vfpu_mem_interp_stmt(addr, w)} }} }}"), None, 0


def _vfpu_svq(addr, w, options, delay_branch_pc):
    lle_cpu = options.lle_cpu
    vt = ((w >> 16) & 0x1F) | ((w & 1) << 5)
    idx = vreg_indices(vt, 4)
    base = f"({R(rs(w))} + {simm(w & 0xFFFFFFFC)})"
    if lle_cpu:
        in_delay = 1 if delay_branch_pc is not None else 0
        branch = G(delay_branch_pc) if delay_branch_pc is not None else "0u"
        parts = " ".join(f"MEM_W32_PC(_a + {i*4}, s->vi[{idx[i]}], {G(addr)});" for i in range(4))
        return (f"{{ uint32_t _a = {base}; if (sr_cpu_guard_access(s, _a, 16u, 1, "
                f"{G(addr)}, {branch}, {in_delay}u)) {{ sr_end(s, 0u, 0); return; }} "
                f"if((_a&15u)==0 && sr_guest_span_writable(_a,16u)){{ {parts} }}else{{"
                f"{_vfpu_mem_interp_stmt(addr, w)} }} }}"), base, 16
    parts = " ".join(f"MEM_W32_PC(_a + {i*4}, s->vi[{idx[i]}], {G(addr)});" for i in range(4))
    return (f"{{ uint32_t _a = {base}; if((_a&15u)==0 && sr_guest_span_writable(_a,16u)){{ {parts} }}else{{"
            f"{_vfpu_mem_interp_stmt(addr, w)} }} }}"), base, 16  # sv.q


_VFPU_QUAD_MEMORY_FORMS = {0x36: _vfpu_lvq, 0x3E: _vfpu_svq}


def _vfpu_single_memory_effect(addr, w, options, delay_branch_pc):
    op = w >> 26
    handler = _VFPU_SINGLE_MEMORY_FORMS.get(op)
    if handler is None:
        raise Unsupported(f"VFPU opcode 0x{op:02x} sub 0x{(w >> 23) & 7:x} at 0x{addr:08x}")
    return handler(addr, w, options, delay_branch_pc)


def _vfpu_lvs(addr, w, options, delay_branch_pc):
    lle_cpu = options.lle_cpu
    vt = ((w >> 16) & 0x1F) | ((w & 3) << 5)
    i0 = vreg_indices(vt, 1)[0]
    off = (w & 0xFFFC)
    off = off - 0x10000 if off & 0x8000 else off
    addr_e = f"({R(rs(w))} + {off})"
    if lle_cpu:
        in_delay = 1 if delay_branch_pc is not None else 0
        branch = G(delay_branch_pc) if delay_branch_pc is not None else "0u"
        return (f"{{ uint32_t _ea = {R(rs(w))} + {off}; "
                f"if (sr_cpu_guard_access(s, _ea, 4u, 0, {G(addr)}, {branch}, {in_delay}u)) "
                f"{{ sr_end(s, 0u, 0); return; }} s->vi[{i0}] = MEM_R32(_ea); }}"), None, 0
    return f"s->vi[{i0}] = MEM_R32({addr_e});", None, 0


def _vfpu_svs(addr, w, options, delay_branch_pc):
    lle_cpu = options.lle_cpu
    vt = ((w >> 16) & 0x1F) | ((w & 3) << 5)
    i0 = vreg_indices(vt, 1)[0]
    off = (w & 0xFFFC)
    off = off - 0x10000 if off & 0x8000 else off
    addr_e = f"({R(rs(w))} + {off})"
    if lle_cpu:
        in_delay = 1 if delay_branch_pc is not None else 0
        branch = G(delay_branch_pc) if delay_branch_pc is not None else "0u"
        return (f"{{ uint32_t _ea = {R(rs(w))} + {off}; "
                f"if (sr_cpu_guard_access(s, _ea, 4u, 1, {G(addr)}, {branch}, {in_delay}u)) "
                f"{{ sr_end(s, 0u, 0); return; }} MEM_W32_PC(_ea, s->vi[{i0}], {G(addr)}); }}"), addr_e, 4
    return f"MEM_W32_PC({addr_e}, s->vi[{i0}], {G(addr)});", addr_e, 4


_VFPU_SINGLE_MEMORY_FORMS = {0x32: _vfpu_lvs, 0x3A: _vfpu_svs}
def _vfpu_cop2_effect(addr, w, options, delay_branch_pc):
    sub = (w >> 21) & 0x1F
    imm = w & 0xFF
    # mfv/mfvc into $zero has no architectural effect (MIPS discards r0 writes), whatever
    # register is read; `mfvc $zero, 255` (0x486000ff) is a compiler VFPU-sync idiom. The
    # interpreter completes it the same way, so both lanes agree (#326).
    if sub == 3 and rt(w) == 0:
        return "/* mfv/mfvc $zero: no architectural effect */", None, 0
    if sub not in (3, 7) or imm >= 144:
        raise Unsupported(f"cop2 sub {sub} or register {imm} at 0x{addr:08x}")
    if imm < 128:
        vidx = vreg_indices(imm, 1)[0]
        src, dst = f"s->vi[{vidx}]", f"s->vi[{vidx}]"
    else:
        src = dst = f"s->vfpuCtrl[{imm - 128}]"
    handler = _VFPU_COP2_MOVE_FORMS.get(sub)
    if handler is None:
        raise Unsupported(f"cop2 sub {sub} or register {imm} at 0x{addr:08x}")
    if sub == 7 and imm >= 128 and imm - 128 in _VFPU_MTVC_KEPT:
        keep, fixed = _VFPU_MTVC_KEPT[imm - 128]
        value = f"{R(rt(w))} & 0x{keep:x}u"
        return (f"{dst} = ({value}) | 0x{fixed:08x}u;" if fixed else f"{dst} = {value};"), None, 0
    return handler(w, src, dst)


# What mtvc stores in a VFPU control register: (bits kept from the written word, bits that
# always read set). VFPU_CC keeps bits 0..5 (PSP-VFPU-CCCMOV-001, PSP-3000, 2026-11-08, issue
# #326, probe case vfpu-cc-cmov: mtvc then mfvc read back written & 0x3f in every cell). The
# S/T/D prefixes keep bits 0..19, 0..19 and 0..11 (pspautotests e37443a6
# tests/cpu/vfpu/prefix_ctrl.expected, recorded on a PSP: 0xffffffff reads back 000fffff,
# 000fffff, 00000fff; 0xfff00000, 0xfff00000, 0xffffff00 read 0, 0, 00000f00). RCX0-7 keep
# bits 0..19 and read 0x3f8 above them (pspautotests e37443a6 tests/cpu/vfpu/vrnd.expected,
# recorded on a PSP: 00000001 reads 3f800001, ffffffff reads 3f8fffff, 12345678 reads
# 3f845678). Controls 4-7 have no recorded write and store the word as written.
_VFPU_MTVC_KEPT = {0: (0xFFFFF, 0), 1: (0xFFFFF, 0), 2: (0xFFF, 0), 3: (0x3F, 0),
                   **{ctrl: (0xFFFFF, 0x3F800000) for ctrl in range(8, 16)}}


def _vfpu_cop2_mfv(w, src, dst):
    return wr(rt(w), src), None, 0


def _vfpu_cop2_mtv(w, src, dst):
    return f"{dst} = {R(rt(w))};", None, 0


_VFPU_COP2_MOVE_FORMS = {3: _vfpu_cop2_mfv, 7: _vfpu_cop2_mtv}

def _vfpu3_effect(addr, w, options, delay_branch_pc):
    sub = (w >> 23) & 7
    handler = _VFPU3_FORM_TABLE.get(sub)
    if handler is None:
        raise Unsupported(f"VFPU3 sub {sub} at 0x{addr:08x}")
    return handler(addr, w, options, delay_branch_pc)

def _vfpu3_vcmp(addr, w, options, delay_branch_pc):
    vd = w & 0x7F
    vs, vt = (w >> 8) & 0x7F, (w >> 16) & 0x7F
    n = vec_size(w)
    _ = vreg_indices(vd, n)
    si = vreg_indices(vs, n)
    ti = vreg_indices(vt, n)
    cond = w & 0xF
    # Each lane result must be 0 or 1 before it is shifted into CC: glibc's isinf() returns -1
    # for -inf, which set every bit above the lane (pspautotests e37443a6
    # tests/cpu/vfpu/specials.expected, recorded on a PSP, reads EI 0x1c for (NaN, -NaN, inf, -inf)).
    _C = {0: "0", 1: "_x==_y", 2: "_x<_y", 3: "_x<=_y", 4: "1", 5: "_x!=_y",
          6: "_x>=_y", 7: "_x>_y", 8: "_x==0.0f", 9: "(isnan(_x)!=0)", 10: "(isinf(_x)!=0)",
          11: "(isnan(_x)||isinf(_x))", 12: "_x!=0.0f", 13: "!isnan(_x)",
          14: "!isinf(_x)", 15: "!(isnan(_x)||isinf(_x))"}[cond]
    body = (f"float _a[4],_b[4]; sr_vread(_a,s,{_arr(si)},{n},s->vfpuCtrl[0]); "
            f"sr_vread(_b,s,{_arr(ti)},{n},s->vfpuCtrl[1]); "
            f"int _cc=0,_or=0,_and=1,_aff=(1<<4)|(1<<5); "
            f"for(int _i=0;_i<{n};_i++){{ float _x=sr_vfpu_ftz(_a[_i]),_y=sr_vfpu_ftz(_b[_i]); (void)_x; (void)_y; int _c=({_C}); "
            f"_cc|=(_c<<_i);_or|=_c;_and&=_c;_aff|=1<<_i; }} "
            f"s->vfpuCtrl[3]=(s->vfpuCtrl[3]&~_aff)|((_cc|(_or<<4)|(_and<<5))&_aff);{_EAT}")
    if n < 4:
        # PSP-VFPU-PREFIX-004. Keep the fixed-width loop for identity prefixes.
        body = (f"if(s->vfpuCtrl[0]==0xe4u && s->vfpuCtrl[1]==0xe4u){{ {body} }}else{{ "
                f"float _a[4],_b[4]; unsigned _lanes=15u&~(sr_vfpu_read4(_a,s,{_arr(si)},{n},s->vfpuCtrl[0])|"
                f"sr_vfpu_read4(_b,s,{_arr(ti)},{n},s->vfpuCtrl[1])); unsigned _cc=0; "
                f"for(int _i=0;_i<4;_i++) if(_lanes&(1u<<_i)){{ "
                f"float _x=sr_vfpu_ftz(_a[_i]),_y=sr_vfpu_ftz(_b[_i]); (void)_x; (void)_y; "
                f"if({_C}) _cc|=1u<<_i; }} "
                f"if(_lanes) s->vfpuCtrl[3]=(s->vfpuCtrl[3]&~(_lanes|48u))|_cc|"
                f"(_cc?16u:0u)|(_cc==_lanes?32u:0u);{_EAT} }}")
    return "{ " + body + " }", None, 0
def _vfpu3_minmax(addr, w, options, delay_branch_pc):
    vd, vs, vt = w & 0x7F, (w >> 8) & 0x7F, (w >> 16) & 0x7F
    n = vec_size(w)
    sub = (w >> 23) & 7
    di, si = vreg_indices(vd, n), vreg_indices(vs, n)
    ti = vreg_indices(vt, n)
    ismin = "1" if sub == 2 else "0"
    body = (f"float _a[4],_b[4],_d[4]; sr_vread(_a,s,{_arr(si)},{n},s->vfpuCtrl[0]); "
            f"sr_vread(_b,s,{_arr(ti)},{n},s->vfpuCtrl[1]); "
            f"for(int _i=0;_i<{n};_i++){{ int _an=isnan(_a[_i])||isinf(_a[_i]),_bn=isnan(_b[_i])||isinf(_b[_i]); "
            f"if(_an||_bn){{ int32_t _ai,_bi,_r; memcpy(&_ai,&_a[_i],4); memcpy(&_bi,&_b[_i],4); "
            f"if({ismin}) _r=(_ai<0&&_bi<0)?(_bi<_ai?_ai:_bi):(_ai<_bi?_ai:_bi); "
            f"else _r=(_ai<0&&_bi<0)?(_ai<_bi?_ai:_bi):(_bi<_ai?_ai:_bi); memcpy(&_d[_i],&_r,4); }} "
            f"else {{ float _fa=sr_vfpu_daz(_a[_i]),_fb=sr_vfpu_daz(_b[_i]); "
            f"_d[_i]={ismin}?(_fa<_fb?_a[_i]:_b[_i]):(_fb<_fa?_a[_i]:_b[_i]); }} }} "
            + _vfpu_zero_outside(n)
            + _nanv(addr, "vmin.s" if ismin == "1" else "vmax.s", vd, "_d", n,
                    "_a", n, "_b", n, options=options)
            + f"sr_vwrite(s,{_arr(di)},_d,{n},s->vfpuCtrl[2]);{_EAT}")
    return "{ " + body + " }", None, 0
def _vfpu3_sign_compare(addr, w, options, delay_branch_pc):
    vd, vs, vt = w & 0x7F, (w >> 8) & 0x7F, (w >> 16) & 0x7F
    n = vec_size(w)
    sub = (w >> 23) & 7
    di, si = vreg_indices(vd, n), vreg_indices(vs, n)
    ti = vreg_indices(vt, n)
    # PSP VFPU3 (major 0x1B) by bits 25..23: 0 vcmp, 2 vmin, 3 vmax, 5 vscmp, 6 vsge, 7 vslt.
    # These slots were decoded as vcmovt/vcmovf before 2026-10-10; the conditional moves
    # are the VFPU4 vcmov (jump 0x15) handled above. The flagship's quaternion slerp uses
    # vsge to build its sign term (2 * (dot >= 0) - 1), and the wrong decode multiplied its
    # dot product by stale scratch lanes, which is the one-frame skinned-model corruption
    # of issue #69. vsge and vslt treat a NaN operand as unordered and write 0.0, and a
    # denormal one as a zero (PSP-VFPU-PREFIX-002). vscmp
    # compares raw words: a PSP-3000 orders each lane by sign and magnitude of the bit
    # patterns after flushing a denormal to a zero of its sign, so +0 equals -0, NaN vs
    # 1.5 writes +1.0, 1.5 vs NaN writes -1.0, -NaN vs 1.5 writes -1.0, NaNs order
    # above infinity and by payload, and 0x00000001 vs 0 writes 0.0, at every width
    # (PSP-VFPU-CMP-001, measured 2026-10-15; PSP-HLE-ISSUES-001, captured 2026-10-24,
    # not acceptance-eligible). src/rt/vfpu_interp.c (vscmp_lane) is the twin.
    name = {5: "vscmp.s", 6: "vsge.s", 7: "vslt.s"}[sub]
    mag_a = "(int64_t)(_ab&0x7fffffffu)"
    mag_b = "(int64_t)(_bb&0x7fffffffu)"
    expr = {5: ("{ uint32_t _ab,_bb; memcpy(&_ab,&_a[_i],4); memcpy(&_bb,&_b[_i],4); "
                "if((_ab&0x7f800000u)==0u) _ab&=0x80000000u; "
                "if((_bb&0x7f800000u)==0u) _bb&=0x80000000u; "
                f"int64_t _ka=(_ab>>31)?-{mag_a}:{mag_a},_kb=(_bb>>31)?-{mag_b}:{mag_b}; "
                "_d[_i]=(_ka<_kb)?-1.0f:((_ka>_kb)?1.0f:0.0f); }"),
            6: "_d[_i]=(sr_vfpu_daz(_a[_i])>=sr_vfpu_daz(_b[_i]))?1.0f:0.0f;",
            7: "_d[_i]=(sr_vfpu_daz(_a[_i])<sr_vfpu_daz(_b[_i]))?1.0f:0.0f;"}[sub]
    body = (f"float _a[4],_b[4],_d[4]; sr_vread(_a,s,{_arr(si)},{n},s->vfpuCtrl[0]); "
            f"sr_vread(_b,s,{_arr(ti)},{n},s->vfpuCtrl[1]); "
            f"for(int _i=0;_i<{n};_i++) {expr} "
            + _vfpu_zero_outside(n)
            + _nanv(addr, name, vd, "_d", n, "_a", n, "_b", n, options=options)
            + f"sr_vwrite(s,{_arr(di)},_d,{n},s->vfpuCtrl[2]);{_EAT}")
    return "{ " + body + " }", None, 0
_VFPU3_FORM_TABLE = {
    0: _vfpu3_vcmp,
    2: _vfpu3_minmax,
    3: _vfpu3_minmax,
    5: _vfpu3_sign_compare,
    6: _vfpu3_sign_compare,
    7: _vfpu3_sign_compare,
}

def _vfpu_matrix_control_effect(addr, w, options, delay_branch_pc):
    which = (w >> 16) & 0xF
    handler = _VFPU_MATRIX_CONTROL_FORMS.get(which)
    if handler is None:
        raise Unsupported(f"VFPUMatrix1 which {which} at 0x{addr:08x}")
    return handler(addr, w, options, delay_branch_pc)


# Only the constant matrices can ignore T at every width.
_VFPU_MATRIX_PREFIX = "s->vfpuCtrl[0]!=0xe4u || s->vfpuCtrl[2]!=0u"


def _vfpu_matrix_identity(addr, w, options, delay_branch_pc):
    vd = w & 0x7F
    side = vec_size(w)
    writes = []
    for j in range(side):
        for i in range(side):
            val = "1.0f" if i == j else "0.0f"
            writes.append(f"s->v[{mreg_index(vd, side, j, i)}]={val};")
    return _vfpu_prefix_route(addr, w, " ".join(writes) + _EAT, _VFPU_MATRIX_PREFIX), None, 0


def _vfpu_matrix_zero(addr, w, options, delay_branch_pc):
    vd, side = w & 0x7F, vec_size(w)
    writes = [f"s->v[{mreg_index(vd, side, j, i)}]=0.0f;"
              for j in range(side) for i in range(side)]
    return _vfpu_prefix_route(addr, w, " ".join(writes) + _EAT, _VFPU_MATRIX_PREFIX), None, 0


def _vfpu_matrix_one(addr, w, options, delay_branch_pc):
    vd, side = w & 0x7F, vec_size(w)
    writes = [f"s->v[{mreg_index(vd, side, j, i)}]=1.0f;"
              for j in range(side) for i in range(side)]
    return _vfpu_prefix_route(addr, w, " ".join(writes) + _EAT, _VFPU_MATRIX_PREFIX), None, 0


def _matrix_lanes(reg, side):
    return {mreg_index(reg, side, j, i) for j in range(side) for i in range(side)}


def _ordered_columns(addr, w, scalar, options):
    # Snapshot a column at a time. The next column can see the new scalar or a transposed write.
    vd, vs, n = w & 127, (w >> 8) & 127, vec_size(w)
    lines = []
    for j in reversed(range(n)):
        src = [mreg_index(vs, n, j, i) for i in range(n)]
        dst = [mreg_index(vd, n, j, i) for i in range(n)]
        lines.append(f"{{ float _s[4]; sr_vread(_s,s,{_arr(src)},{n},0xe4u);")
        if scalar is not None:
            lines.append(f"float _sc = s->v[{scalar}]; float _d[4];")
            for i in range(n):
                lines.append(f"_d[{i}] = sr_vfpu_mul(_s[{i}], _sc);")
            if _options_for_call(options).nan_trap:
                lines.append(_nanv(addr, "vmscl", vd, "_d", n, "_s", n, "&_sc", 1, options=options))
        result = "_s" if scalar is None else "_d"
        lines.append(f"sr_vwrite(s,{_arr(dst)},{result},{n},0u); }}")
    return _vfpu_prefix_route(addr, w, " ".join(lines) + _EAT), None, 0


def _vfpu_matrix_move(addr, w, options, delay_branch_pc):
    vd, vs, side = w & 0x7F, (w >> 8) & 0x7F, vec_size(w)
    if _matrix_lanes(vd, side) & _matrix_lanes(vs, side):
        return _ordered_columns(addr, w, None, options)
    writes = []
    for row in range(side - 1):
        for col in range(side):
            writes.append(f"s->v[{mreg_index(vd, side, col, row)}] = s->v[{mreg_index(vs, side, col, row)}];")
    last_row_vs = [mreg_index(vs, side, col, side - 1) for col in range(side)]
    last_row_vd = [mreg_index(vd, side, col, side - 1) for col in range(side)]
    writes.append(f"float _s[4]; sr_vread(_s, s, {_arr(last_row_vs)}, {side}, 0xe4u);")
    writes.append(f"sr_vwrite(s, {_arr(last_row_vd)}, _s, {side}, 0u);")
    return _vfpu_prefix_route(addr, w, " ".join(writes) + _EAT), None, 0


def _vfpu_matrix_scale(addr, w, options, delay_branch_pc):
    return _vmscl_effect(addr, w, vreg_indices((w >> 16) & 7, 1)[0], options)


def _vmscl_effect(addr, w, scalar_vidx, options):
    """vmscl (op 0x3c sub 4 and its VFPUMatrix1 alias), as sr_vfpu_interp's vfpu_columns, which
    runs it when a prefix is pending."""
    vd, vs, side = w & 0x7F, (w >> 8) & 0x7F, vec_size(w)
    if _matrix_lanes(vd, side) & (_matrix_lanes(vs, side) | {scalar_vidx}):
        return _ordered_columns(addr, w, scalar_vidx, options)
    writes = [f"float _sc = s->v[{scalar_vidx}];"]
    for row in range(side - 1):
        for col in range(side):
            writes.append(f"s->v[{mreg_index(vd, side, col, row)}] = sr_vfpu_mul(s->v[{mreg_index(vs, side, col, row)}], _sc);")
    last_row_vs = [mreg_index(vs, side, col, side - 1) for col in range(side)]
    last_row_vd = [mreg_index(vd, side, col, side - 1) for col in range(side)]
    writes.append(f"float _s[4], _t[4]; sr_vread(_s, s, {_arr(last_row_vs)}, {side}, 0xe4u);")
    writes.append(f"sr_vread(_t, s, {_arr([scalar_vidx] * 4)}, {side}, 0xe4u);")
    writes.append(f"float _d[4]; for (int _i = 0; _i < {side}; _i++) _d[_i] = sr_vfpu_mul(_s[_i], _t[_i]);")
    writes.append(_nanv(addr, "vmscl", vd, "_d", side, "_s", side, "_t", side,
                        options=options))
    writes.append(f"sr_vwrite(s, {_arr(last_row_vd)}, _d, {side}, 0u);")
    return _vfpu_prefix_route(addr, w, " ".join(writes)), None, 0


_VFPU_MATRIX_CONTROL_FORMS = {
    3: _vfpu_matrix_identity, 6: _vfpu_matrix_zero, 7: _vfpu_matrix_one,
    0: _vfpu_matrix_move, 1: _vfpu_matrix_scale, 2: _vfpu_matrix_scale,
    4: _vfpu_matrix_scale, 5: _vfpu_matrix_scale,
}
def _vfpu_cross_product_effect(addr, w, options, delay_branch_pc):
    n = vec_size(w)
    handler = _VFPU_CROSS_SIZE_FORMS.get(n)
    if handler is None:
        raise Unsupported(f"vcrsp/vqmul size {n} at 0x{addr:08x}")
    return handler(addr, w, options, delay_branch_pc)


def _vfpu_vqmul_quaternion(addr, w, options, delay_branch_pc):
    vd, vs, vt = w & 0x7F, (w >> 8) & 0x7F, (w >> 16) & 0x7F
    si, ti, di = vreg_indices(vs, 4), vreg_indices(vt, 4), vreg_indices(vd, 4)
    body = (f"float _s[4],_t[4],_d[4]; sr_vread(_s,s,{_arr(si)},4,0xe4u); "
            f"sr_vread(_t,s,{_arr(ti)},4,0xe4u); "
            + _vf_cross_lanes(_VQMUL_TERMS, di, si, ti)
            + _nanv(addr, "vqmul.q", vd, "_d", 4, "_s", 4, "_t", 4, options=options)
            + f"sr_vwrite(s,{_arr(di)},_d,4,0u);")
    return _vfpu_prefix_route(addr, w, body), None, 0


def _vfpu_vcrsp_triple(addr, w, options, delay_branch_pc):
    vd, vs, vt = w & 0x7F, (w >> 8) & 0x7F, (w >> 16) & 0x7F
    si, ti, di = vreg_indices(vs, 3), vreg_indices(vt, 3), vreg_indices(vd, 3)
    body = (f"float _s[4],_t[4],_d[4]; sr_vread(_s,s,{_arr(si)},3,0xe4u); "
            f"sr_vread(_t,s,{_arr(ti)},3,0xe4u); "
            + _vf_cross_lanes(_VCRSP_TERMS, di, si, ti)
            + _nanv(addr, "vcrsp.t", vd, "_d", 3, "_s", 3, "_t", 3, options=options)
            + f"sr_vwrite(s,{_arr(di)},_d,3,0u);")
    return _vfpu_prefix_route(addr, w, body), None, 0


_VFPU_CROSS_SIZE_FORMS = {4: _vfpu_vqmul_quaternion, 3: _vfpu_vcrsp_triple}
def _vfpu_rotation_effect(addr, w, options, delay_branch_pc):
    vd, vs = w & 0x7F, (w >> 8) & 0x7F
    n = vec_size(w)
    _ = vreg_indices(vd, n), vreg_indices(vs, n)
    di = vreg_indices(vd, n)
    ang = vreg_indices(vs, 1)[0]
    imm = (w >> 16) & 0x1F
    neg = "-" if (imm & 0x10) else ""
    sine_lane, cos_lane = (imm >> 2) & 3, imm & 3
    lines = [f"float _a=s->v[{ang}]; float _si={neg}sr_vfpu_sin(_a),_co=sr_vfpu_cos(_a); float _d[4]={{0,0,0,0}};"]
    if sine_lane == cos_lane:
        for i in range(n):
            lines.append(f"_d[{i}]=_si;")
    else:
        lines.append(f"_d[{sine_lane}]=_si;")
    # With the angle in a destination register, the PSP writes the sine and zero lanes first and
    # takes the cosine of what that register then holds (pspautotests 49ed32cd
    # tests/cpu/vfpu/vrot.expected, all 32 immediates at .p/.t/.q). INFERRED for .s.
    if ((vd >> 2) & 7) == ((vs >> 2) & 7):
        dnames=vreg_names(vd,n)
        if vs in dnames:
            lines.append(f"_co=sr_vfpu_cos(_d[{dnames.index(vs)}]);")
    lines.append(f"_d[{cos_lane}]=_co;")
    # The cosine lane drops its D-prefix saturation (bits 2*lane..2*lane+1) and write-mask
    # (bit 8+lane) fields, as sr_vfpu_interp does (PPSSPP Int_Vrot at
    # 154d52379a3f205002aca1f729e6761b7e06dde7: PPSSPP-derived, not PSP-measured).
    dmask=(3<<(2*cos_lane))|(1<<(8+cos_lane))
    lines.append(_nanv(addr, "vrot", vd, "_d", n, "(&_a)", 1, options=options)
                 + f"sr_vwrite(s,{_arr(di)},_d,{n},s->vfpuCtrl[2]&~0x{dmask:x}u);{_EAT}")
    return _vfpu_prefix_route(addr, w, " ".join(lines), "s->vfpuCtrl[0]!=0xe4u"), None, 0
def _vfpu_binary_arithmetic(addr, w, options, delay_branch_pc):
    op = w >> 26
    vd, vs, vt = w & 0x7F, (w >> 8) & 0x7F, (w >> 16) & 0x7F
    n = vec_size(w)
    sub = (w >> 23) & 7
    di, si = vreg_indices(vd, n), vreg_indices(vs, n)
    ti = vreg_indices(vt, n)
    # Call literals, so tools/recomp_helper_inventory.py sees every helper the emitter writes.
    call = {(0x18, 0): "sr_vfpu_add(", (0x18, 1): "sr_vfpu_sub(", (0x18, 7): "sr_vfpu_div(",
            (0x19, 0): "sr_vfpu_mul("}[(op, sub)]
    read = "sr_vread("
    write = f"sr_vwrite(s,{_arr(di)},_d,{n},s->vfpuCtrl[2]);"
    # A swizzle past the width makes the lane +0, ahead of the NaN trap: it reports what is written.
    zero = f"sr_vfpu_zero_outside(_d,{n},s->vfpuCtrl[0],s->vfpuCtrl[1]); " if n < 4 else ""
    if sub == 7:  # vdiv: the prefixes reach the last lane only
        if any(di[i] in si[:i] or di[i] in ti[:i] for i in range(1, n)):
            return _ordered_lanes(addr, "vdiv.s", vd, di, si, "sr_vfpu_div(_s[_i],_t[_i])",
                                  "s->vfpuCtrl[0]", options, ti)
        read = "sr_vfpu_last_lane_read("
        zero = f"sr_vfpu_last_lane_zero(_d,{n},s->vfpuCtrl[0],s->vfpuCtrl[1]); "
        write = f"sr_vfpu_last_lane_write(s,{_arr(di)},_d,{n},s->vfpuCtrl[2]);"
    body = (f"float _s[4],_t[4],_d[4]; "
            f"{read}_s,s,{_arr(si)},{n},s->vfpuCtrl[0]); "
            f"{read}_t,s,{_arr(ti)},{n},s->vfpuCtrl[1]); "
            f"for(int _i=0;_i<{n};_i++) _d[_i]={call}_s[_i],_t[_i]); {zero}"
            + _nanv(addr, _BINOP_NAME[(op, sub)], vd, "_d", n, "_s", n, "_t", n,
                    options=options)
            + f"{write}{_EAT}")
    return "{ " + body + " }", None, 0
def _vfpu_dot_effect(addr, w, options, delay_branch_pc):
    vd, vs, vt = w & 0x7F, (w >> 8) & 0x7F, (w >> 16) & 0x7F
    n = vec_size(w)
    _ = vreg_indices(vd, n)
    si = vreg_indices(vs, n)
    ti = vreg_indices(vt, n)
    dst = vreg_indices(vd, 1)[0]
    body = (f"float _s[4],_t[4]; float _dd[1]={{sr_vfpu_dot4(_s,_t,s,{_arr(si)},s->vfpuCtrl[0],"
            f"{_arr(ti)},s->vfpuCtrl[1],{n})}};"
            + _nanv(addr, "vdot.s", vd, "_dd", 1, "_s", n, "_t", n, options=options)
            + f" sr_vwrite(s,{_arr([dst])},_dd,1,s->vfpuCtrl[2]);{_EAT}")
    return "{ " + body + " }", None, 0
def _vfpu_det_effect(addr, w, options, delay_branch_pc):
    """vdet.p/.t/.q under identity prefixes: sr_vfpu_det (src/rt/recomp.h), as sr_vfpu_interp.

    pspautotests e37443a6 records vdet.s once (+0), too little to fix a rule, so it stays
    unsupported."""
    n = vec_size(w)
    if n == 1:
        raise Unsupported(f"vdet size {n} at 0x{addr:08x}")
    vd, vs, vt = w & 0x7F, (w >> 8) & 0x7F, (w >> 16) & 0x7F
    si, ti = vreg_indices(vs, n), vreg_indices(vt, n)
    dst = vreg_indices(vd, 1)[0]
    reads = ",".join(f"s->v[{i}]" for i in si), ",".join(f"s->v[{i}]" for i in ti)
    body = (f"float _s[4]={{{reads[0]}}},_t[4]={{{reads[1]}}}; "
            f"float _dd[1]={{sr_vfpu_det(_s,_t,{n})}};"
            + _nanv(addr, "vdet", vd, "_dd", 1, "_s", n, "_t", n, options=options)
            + f" s->v[{dst}]=_dd[0];")
    return _vfpu_forms_stmt(addr, w, f"vdet.{'sptq'[n - 1]}", body), None, 0


def _vfpu_sbn_effect(addr, w, options, delay_branch_pc):
    """vsbn.s under identity prefixes: sr_vfpu_sbn (src/rt/recomp.h), as sr_vfpu_interp."""
    n = vec_size(w)
    if n != 1:
        raise Unsupported(f"vsbn size {n} at 0x{addr:08x}")
    d0 = vreg_indices(w & 0x7F, 1)[0]
    s0 = vreg_indices((w >> 8) & 0x7F, 1)[0]
    t0 = vreg_indices((w >> 16) & 0x7F, 1)[0]
    return _vfpu_forms_stmt(addr, w, "vsbn.s",
                            f"s->vi[{d0}]=sr_vfpu_sbn(s->vi[{s0}],s->vi[{t0}]);"), None, 0


def _vfpu_horizontal_dot_effect(addr, w, options, delay_branch_pc):
    vd, vs, vt = w & 0x7F, (w >> 8) & 0x7F, (w >> 16) & 0x7F
    n = vec_size(w)
    _ = vreg_indices(vd, n)
    si = vreg_indices(vs, n)
    ti = vreg_indices(vt, n)
    dst = vreg_indices(vd, 1)[0]
    # The last lane of S is the constant 1 under the user's abs and negate
    # (PSP-VFPU-PREFIX-002, .q. INFERRED for .s, .p and .t).
    body = (f"float _s[4],_t[4]; float _dd[1]={{sr_vfpu_dot4(_s,_t,s,{_arr(si)},"
            f"sr_vfpu_one_lane(s->vfpuCtrl[0],{n - 1}),{_arr(ti)},s->vfpuCtrl[1],{n})}};"
            + _nanv(addr, "vhdp.s", vd, "_dd", 1, "_s", n, "_t", n, options=options)
            + f" sr_vwrite(s,{_arr([dst])},_dd,1,s->vfpuCtrl[2]);{_EAT}")
    return "{ " + body + " }", None, 0
def _vfpu_cross_effect(addr, w, options, delay_branch_pc):
    vd, vs, vt = w & 0x7F, (w >> 8) & 0x7F, (w >> 16) & 0x7F
    n = vec_size(w)
    _ = vreg_indices(vd, n)
    si = vreg_indices(vs, n)
    if n != 3:
        raise Unsupported(f"vcrs size {n} at 0x{addr:08x}")
    ti = vreg_indices(vt, n)
    di = vreg_indices(vd, n)
    muls = " ".join(f"_d[{i}]=sr_vfpu_mul(_s[{i}],_t[{i}]);" for i in range(n))
    body = (f"float _s[4],_t[4],_d[4]; "
            f"sr_vread(_s,s,{_arr(si)},{n},sr_vfpu_swizzled_prefix(s->vfpuCtrl[0],SR_VFPU_VCRS_S)); "
            f"sr_vread(_t,s,{_arr(ti)},{n},sr_vfpu_swizzled_prefix(s->vfpuCtrl[1],SR_VFPU_VCRS_T)); {muls} "
            + _nanv(addr, "vcrs.t", vd, "_d", n, "_s", n, "_t", n, options=options)
            + f"sr_vwrite(s,{_arr(di)},_d,{n},s->vfpuCtrl[2]);{_EAT}")
    return "{ " + body + " }", None, 0
def _matrix_product(addr, w, name, vd, lines, dst, results, order, inputs, options, vector=()):
    # `order` is empty when no operand lies under the destination. Otherwise every lane is written
    # before the next one in it is computed.
    writes = [f"s->v[{d}]={r};" for d, r in zip(dst, results, strict=True)]
    if order:
        compute = " ".join(f"{lines[i]} {writes[i]}" for i in order)
        body = _nan_matrix(addr, name, vd, results, inputs, vector, options, compute)
    else:
        trap = _nan_matrix(addr, name, vd, results, inputs, vector, options)
        body = " ".join(lines) + " " + trap + " " + " ".join(writes)
    return _vfpu_prefix_route(addr, w, body + _EAT), None, 0


def _vfpu_matrix_multiply_effect(addr, w, options, delay_branch_pc):
    vd, vs, vt = w & 0x7F, (w >> 8) & 0x7F, (w >> 16) & 0x7F
    n = vec_size(w)
    _ = vreg_indices(vd, n), vreg_indices(vs, n)
    side = vec_size(w)
    lines = []
    for a in range(side):
        for b in range(side):
            # Accumulate into a local float one term at a time, in the same
            # term order as sr_vfpu_interp's vmmul loop, through sr_vfpu_sop,
            # which fixes the NaN word: x86-64 SSE keeps the *first* NaN source on NaN+NaN and
            # an optimiser may swap the operands of a plain + or *, so the two
            # paths could keep different NaN payloads for exotic inputs (issue
            # #40 at -O0, issue #326 at -O1/-O2). Finite results are unchanged.
            va = ",".join(f"s->v[{mreg_index(vs, side, b, c)}]" for c in range(side))
            vb = ",".join(f"s->v[{mreg_index(vt, side, a, c)}]" for c in range(side))
            lines.append(f"float _m{a}_{b}=sr_vfpu_sop((const float[]){{{va}}},(const float[]){{{vb}}},{side});")
    dst = [mreg_index(vd, side, a, b) for a in range(side) for b in range(side)]
    # The last lane of every column first, the last column before the others (the overlap cells of issue #40).
    overlap = set(dst) & (_matrix_lanes(vs, side) | _matrix_lanes(vt, side))
    order = [a * side + b for b in reversed(range(side)) for a in reversed(range(side))] if overlap else []
    return _matrix_product(addr, w, "vmmul", vd, lines, dst,
        [f"_m{a}_{b}" for a in range(side) for b in range(side)], order,
        [f"s->v[{mreg_index(vs, side, b, a)}]" for a in range(side) for b in range(side)]
        + [f"s->v[{mreg_index(vt, side, a, b)}]" for a in range(side) for b in range(side)], options)


def _vfpu_matrix_transform_effect(addr, w, options, delay_branch_pc):
    vd, vs, vt = w & 0x7F, (w >> 8) & 0x7F, (w >> 16) & 0x7F
    n = vec_size(w)
    sub = (w >> 23) & 7
    _ = vreg_indices(vd, n), vreg_indices(vs, n)
    ins = sub
    side = ins + 1
    tn = min(n, ins + 1)
    ti = vreg_indices(vt, side)
    di = vreg_indices(vd, side)
    lines = []
    for i in range(side):
        # Same accumulate-into-local shape as sr_vfpu_interp's vtfm (see the
        # vmmul comment above for the NaN payload rationale, issue #40).
        va = [f"s->v[{mreg_index(vs, side, i, k)}]" for k in range(tn)]
        vb = [f"s->v[{ti[k]}]" for k in range(tn)]
        if ins >= n:  # vhtfm: the homogeneous term is the matrix element times 1.0
            va.append(f"s->v[{mreg_index(vs, side, i, ins)}]")
            vb.append("1.0f")
        lines.append(f"float _v{i}=sr_vfpu_sop((const float[]){{{','.join(va)}}},"
                     f"(const float[]){{{','.join(vb)}}},{len(va)});")
    # Last lane first (issue #40: vtfm2.p, vtfm3.t and vtfm4.q). vhtfm follows by extension.
    columns = set(range(tn)) | {ins}
    overlap = set(di) & ({mreg_index(vs, side, i, k) for i in range(side) for k in columns} | set(ti[:tn]))
    order = list(reversed(range(side))) if overlap else []
    return _matrix_product(addr, w, "vtfm", vd, lines, di, [f"_v{i}" for i in range(side)], order,
        [f"s->v[{mreg_index(vs, side, i, k)}]" for i in range(side) for k in range(side)], options,
        [f"s->v[{ti[k]}]" for k in range(tn)])


def _vfpu_scale_effect(addr, w, options, delay_branch_pc):
    vd, vs, vt = w & 0x7F, (w >> 8) & 0x7F, (w >> 16) & 0x7F
    n = vec_size(w)
    di, si = vreg_indices(vd, n), vreg_indices(vs, n)
    scalar = vreg_indices(vt, 1)[0]
    zero = f"sr_vfpu_zero_outside(_d,{n},s->vfpuCtrl[0],0xe4u); " if n < 4 else ""
    body = (f"float _s[4],_t[4],_d[4]; sr_vread(_s,s,{_arr(si)},{n},s->vfpuCtrl[0]); "
            f"sr_vfpu_scalar_read(_t,s,{scalar},{n},s->vfpuCtrl[1]); "
            f"for(int _i=0;_i<{n};_i++) _d[_i]=sr_vfpu_mul(_s[_i],_t[_i]); {zero}"
            + _nanv(addr, "vscl.s", vd, "_d", n, "_s", n, "_t", n, options=options)
            + f"sr_vwrite(s,{_arr(di)},_d,{n},s->vfpuCtrl[2]);{_EAT}")
    return "{ " + body + " }", None, 0
def _vfpu_matrix_scale_effect(addr, w, options, delay_branch_pc):
    n = vec_size(w)
    _ = vreg_indices(w & 0x7F, n), vreg_indices((w >> 8) & 0x7F, n)
    return _vmscl_effect(addr, w, vreg_indices((w >> 16) & 0x7F, 1)[0], options)
_VFPU_OPCODE_FORM_TABLE = {
    (0x37, None): _vfpu_control_immediate,
    (0x34, None): _vfpu4_effect,
    (0x35, None): _vfpu_left_right_effect,
    (0x3d, None): _vfpu_left_right_effect,
    (0x36, None): _vfpu_quad_memory_effect,
    (0x3e, None): _vfpu_quad_memory_effect,
    (0x32, None): _vfpu_single_memory_effect,
    (0x3a, None): _vfpu_single_memory_effect,
    (0x12, None): _vfpu_cop2_effect,
    (0x1b, None): _vfpu3_effect,
    (0x3c, (7, 28)): _vfpu_matrix_control_effect,
    (0x3c, (5, None)): _vfpu_cross_product_effect,
    (0x3c, (7, 29)): _vfpu_rotation_effect,
    (0x18, 0): _vfpu_binary_arithmetic,
    (0x18, 1): _vfpu_binary_arithmetic,
    (0x18, 2): _vfpu_sbn_effect,
    (0x18, 7): _vfpu_binary_arithmetic,
    (0x19, 0): _vfpu_binary_arithmetic,
    (0x19, 1): _vfpu_dot_effect,
    (0x19, 4): _vfpu_horizontal_dot_effect,
    (0x19, 5): _vfpu_cross_effect,
    (0x19, 6): _vfpu_det_effect,
    (0x3c, (0, None)): _vfpu_matrix_multiply_effect,
    (0x3c, (1, None)): _vfpu_matrix_transform_effect,
    (0x3c, (2, None)): _vfpu_matrix_transform_effect,
    (0x3c, (3, None)): _vfpu_matrix_transform_effect,
    (0x19, 2): _vfpu_scale_effect,
    (0x3c, (4, None)): _vfpu_matrix_scale_effect,
}


def _fpu_unary(addr, op, fdv, expr, src, options=None):
    """One scalar FPU result computed from a single source operand.

    Without --nan-trap this is the bare assignment the emitter has always
    produced. With it the operand is sampled into a local first, so the report
    names what the instruction read even when fd == fs.
    """
    options = _options_for_call(options)
    if not options.nan_trap:
        return f"{F(fdv)} = {expr};"
    return (f"{{ float _a = {src}; {F(fdv)} = {expr};"
            + _nanf(addr, op, fdv, F(fdv), ["_a"], options=options) + " }")


def fpu_effect(addr, w, options=None):
    options = _options_for_call(options)
    fmt = rs(w); ft = rt(w); fs = rd(w); fdv = sa(w)
    if fmt == 0x00: return wr(rt(w), f"s->fi[{fs}]"), None, 0          # mfc1
    if fmt == 0x02: return wr(rt(w), f"({fs} == 31 ? s->fcr31 : ({fs} == 0 ? 0x00003351u : 0u))"), None, 0  # cfc1
    if fmt == 0x04: return f"s->fi[{fs}] = {R(rt(w))};", None, 0       # mtc1
    # ctc1 stores the guest FCSR except bits 18..22 and 25..31. The PSP FPU has FCC0
    # only: a ctc1 of 0xFE800000 reads back 0x00800000 (PSP-FPU-CC-001, measured on
    # a PSP-3000). A ctc1 of 0x00400000, 0x00200000 or 0x001C0000 reads back 0
    # (pspautotests e37443a6 tests/cpu/fpu/fcr.expected, recorded on a PSP).
    # src/rt/fp_convert.h names the word SR_FCR31_CTC1_UNWRITABLE. FCC0 is the
    # architectural compare condition, so the cached fpcond mirror resyncs from
    # the written bits.
    if fmt == 0x06: return (f"if ({fs} == 31) {{ s->fcr31 = {R(rt(w))} & ~0xfe7c0000u; "
                            f"s->fpcond = (s->fcr31 >> 23) & 1u; }}"), None, 0
    if fmt == 0x10:
        fn = funct(w)
        # Scalar arithmetic always routes through the scoped-environment
        # PSP-semantic helpers: the native fast path was removed for
        # correctness after hostile-host fixtures showed ambient host RC/FTZ/
        # DAZ reaching guest results (see fp_convert.h, FAST PATH
        # DISPOSITION).
        #
        # mul.s classifies the inf*0 case from RAW IEEE-754 BITS read out of
        # the register-file storage -- exponent/all-ones vs exact-zero words.
        # A floating precheck (isinf()/x == 0.0f) would itself be a guest-
        # sensitive FP comparison executing OUTSIDE the scoped window: under
        # hostile ambient DAZ=1 a real subnormal operand compares equal to
        # zero and inf*subnormal would wrongly take the canonical-qNaN path.
        # Integer bit tests are environment-blind. Exact ±inf * exact ±0
        # still canonicalizes to 0x7fc00000.
        if fn == 0x00:
            stmt = f"{{ float _a={F(fs)},_b={F(ft)}; {F(fdv)} = sr_fpu_add_s(_a,_b,s->fcr31);"
            return stmt + _nanf(addr, "add.s", fdv, F(fdv), ["_a", "_b"], options=options) + " }", None, 0
        if fn == 0x01:
            stmt = f"{{ float _a={F(fs)},_b={F(ft)}; {F(fdv)} = sr_fpu_sub_s(_a,_b,s->fcr31);"
            return stmt + _nanf(addr, "sub.s", fdv, F(fdv), ["_a", "_b"], options=options) + " }", None, 0
        if fn == 0x02:
            return (f"{{ const uint32_t _ab=s->fi[{fs}],_bb=s->fi[{ft}]; "
                    f"float _a={F(fs)},_b={F(ft)}; "
                    f"if((((_ab & 0x7fffffffu) == 0x7f800000u && (_bb & 0x7fffffffu) == 0u)) || "
                    f"(((_bb & 0x7fffffffu) == 0x7f800000u && (_ab & 0x7fffffffu) == 0u))) "
                    f"s->fi[{fdv}]=0x7fc00000u; "
                    f"else {F(fdv)}=sr_fpu_mul_s(_a,_b,s->fcr31);"
                    + _nanf(addr, "mul.s", fdv, F(fdv), ["_a", "_b"], options=options)
                    + " }"), None, 0
        if fn == 0x03:
            stmt = f"{{ float _a={F(fs)},_b={F(ft)}; {F(fdv)} = sr_fpu_div_s(_a,_b,s->fcr31);"
            return stmt + _nanf(addr, "div.s", fdv, F(fdv), ["_a", "_b"], options=options) + " }", None, 0
        if fn == 0x04: return _fpu_unary(addr, "sqrt.s", fdv, f"sr_fpu_sqrt_s({F(fs)},s->fcr31)", F(fs), options), None, 0
        if fn == 0x05: return _fpu_unary(addr, "abs.s", fdv, f"fabsf({F(fs)})", F(fs), options), None, 0
        if fn == 0x06: return _fpu_unary(addr, "mov.s", fdv, F(fs), F(fs), options), None, 0
        if fn == 0x07: return _fpu_unary(addr, "neg.s", fdv, f"-{F(fs)}", F(fs), options), None, 0
        if fn in (0x0C, 0x0D, 0x0E, 0x0F, 0x24):
            return f"s->fi[{fdv}] = sr_fpu_to_word({F(fs)}, 0x{fn:02x}u, s->fcr31);", None, 0
        if fn >= 0x30:
            cond = fn & 0xF
            # FCC0 stays architectural in FCR31; fpcond remains as the cached
            # read for bc1t/bc1f and is written together with bit 23 so the two
            # can never disagree after a compare or a guest ctc1. The helper
            # orders raw words so ambient DAZ cannot alter a denormal compare.
            return (f"{{ int _p=(int)sr_fpu_condition_s(0x{cond:02x}u, s->fi[{fs}], s->fi[{ft}]); "
                    f"s->fpcond = (uint32_t)_p; "
                    f"s->fcr31 = (s->fcr31 & ~0x00800000u) | (s->fpcond << 23); }}"), None, 0
    if fmt == 0x14 and funct(w) == 0x20: return f"{F(fdv)} = sr_fpu_cvt_s_w(sr_u32_as_s32(s->fi[{fs}]), s->fcr31);", None, 0  # cvt.s.w
    raise Unsupported(f"COP1 fmt 0x{fmt:02x} funct 0x{funct(w):02x} at 0x{addr:08x}")

def cond_expr(w):
    op = w >> 26
    if op == 4: return f"({R(rs(w))} == {R(rt(w))})"          # beq
    if op == 5: return f"({R(rs(w))} != {R(rt(w))})"          # bne
    if op == 6 and rt(w) == 0: return f"((int32_t){R(rs(w))} <= 0)"   # blez
    if op == 7 and rt(w) == 0: return f"((int32_t){R(rs(w))} > 0)"    # bgtz
    if op == 20: return f"({R(rs(w))} == {R(rt(w))})"         # beql
    if op == 21: return f"({R(rs(w))} != {R(rt(w))})"         # bnel
    if op == 22 and rt(w) == 0: return f"((int32_t){R(rs(w))} <= 0)"  # blezl
    if op == 23 and rt(w) == 0: return f"((int32_t){R(rs(w))} > 0)"   # bgtzl
    if op == 1:
        sub = rt(w)
        if sub in (0, 2, 0x10, 0x12): return f"((int32_t){R(rs(w))} < 0)"   # bltz/bltzl/bltzal
        if sub in (1, 3, 0x11, 0x13): return f"((int32_t){R(rs(w))} >= 0)"  # bgez/bgezl/bgezal
    if op == 0x11 and rs(w) == 8:
        tf = (w >> 16) & 1
        return f"(s->fpcond {'!=' if tf else '=='} 0)"        # bc1t/bc1f
    if op == 0x12 and rs(w) == 8:
        tf = (w >> 16) & 1
        cc = (w >> 18) & 7
        return f"(((s->vfpuCtrl[3] >> {cc}) & 1u) {'!=' if tf else '=='} 0u)"  # bc2t/bc2f
    raise Unsupported(f"branch op 0x{op:02x}")

def is_likely(w):
    op = w >> 26
    return op in (20, 21, 22, 23) or (op == 1 and rt(w) in (2, 3, 0x12, 0x13)) or (op == 0x11 and rs(w) == 8 and ((w >> 17) & 1)) or (op == 0x12 and rs(w) == 8 and ((w >> 17) & 1))

def is_link(w):  # branch that also writes $ra
    return (w >> 26) == 1 and rt(w) in REGIMM_LINK_RT

def is_linked_call(elf, addr, w, ranges):
    """#968: is the linking branch ``w`` at ``addr`` a CALL of its target?

    One answer for ``function_flow`` and ``emit_function`` (and, through the same
    predicate, for the analyzer and the frame walk): see
    ``entry_frame_balance.linked_branch_is_call``.  ``bal .+8`` and a
    frame-releasing continuation target are not calls.
    """
    return (w >> 26) == 1 and entry_frame_balance.linked_branch_is_call(elf, addr, w, ranges)

def branch_target(addr, w):
    return (addr + 4 + (s16(w) << 2)) & 0xFFFFFFFF

def jump_target(addr, w):
    """Pseudo-direct j/jal target: the region bits of the delay-slot PC (PC+4), as
    analyze.jump_target and emit_decoded_jump_target use."""
    return (((addr + 4) & 0xF0000000) | ((w & 0x3FFFFFF) << 2)) & 0xFFFFFFFF

def read32(elf, addr):
    b = elf.read_at_vaddr(addr, 4)
    return int.from_bytes(b, 'little') if b and len(b) >= 4 else None


def stale_fnv1a(words):
    """FNV-1a over 32-bit words, little-endian byte order.

    Mirrors src/rt/stale_code.h::sr_stale_fnv1a; both sides pin the shared
    vectors (empty -> 0x811c9dc5, [0x00000000] -> 0x4b95f515,
    [0x00000061] -> 0xf5e1d3e4). Used only behind --stale-detect. """
    h = 0x811C9DC5
    for w in words:
        for shift in (0, 8, 16, 24):
            h ^= (w >> shift) & 0xFF
            h = (h * 0x01000193) & 0xFFFFFFFF
    return h


def stale_block_for_function(elf, addr, ranges, known, resume_owners=None,
                             dispatch_boundaries=None, options=None, flow=None):
    """Compact translation-time record for one emitted function.

    Returns (entry_word, nwords, digest) over the contiguous translated run
    starting at the entry, or None when the entry word is unreadable. Only
    the head run is covered: a non-contiguous tail stays outside TD-27 scope
    rather than hashing bytes the build did not translate into this body.
    Every hashed word is a translated PC, so a firing check always names
    bytes the build actually translated. Used only behind --stale-detect. """
    options = _options_for_call(options)
    entry = read32(elf, addr)
    if entry is None:
        return None
    if flow is None:
        flow = function_flow(
            elf, addr, ranges, known,
            resume_owners=resume_owners or {},
            dispatch_boundaries=dispatch_boundaries or set(), options=options)
    insns, _, _ = flow
    words = head_run_words(elf, addr, insns)
    if not words:
        return None
    return (entry, len(words), stale_fnv1a(words))


def head_run_words(elf, addr, insns):
    """The words of the contiguous translated run of ``insns`` from ``addr``."""
    words = []
    pc = addr
    while pc in insns:
        w = read32(elf, pc)
        if w is None:
            break
        words.append(w)
        if pc > 0xFFFFFFFF - 4:
            break
        pc = (pc + 4) & 0xFFFFFFFF
    return words

def is_control(w):
    op = w >> 26
    fn = w & 0x3F
    if is_eret(w):
        return True
    return op in (2, 3) or (op == 0 and fn in (0x08, 0x09)) or is_cond_branch(w)

def ends_straight_line(elf, pc, w, ranges):
    """Whether control never continues past the delay slot of the transfer at ``pc``.

    True for `j`, `jr`, `jalr $zero`, a statically taken non-linking branch (the analyzer's
    BRANCH_UNCOND) and a `bal` that is a jump, not a call (#3585;
    entry_frame_balance.linked_branch_is_jump), unless a guest patch or an enhancement
    rewrite replaces that branch: the replacement may fall through, so its not-taken path
    stays in the body.
    """
    op, fn = w >> 26, w & 0x3F
    if op == 2 or (op == 0 and (fn == 0x08 or (fn == 0x09 and rd(w) == 0))):
        return True
    if not is_cond_branch(w) or (
            branch_kind(w) != BRANCH_UNCOND
            and not entry_frame_balance.linked_branch_is_jump(elf, pc, w, ranges)):
        return False
    return pc not in GUEST_PATCHES and (pc not in ENHANCEMENT_SITES
                                        or ADDRESS_SPACE.runtime_module)


def continues_to_next_word(w):
    """Whether the body walk goes on from ``w`` to the next word: anything but a control
    transfer, a syscall (an HLE boundary) or eret."""
    return not is_control(w) and not ((w >> 26) == 0 and (w & 0x3F) == 0x0C)


class _WalkBudgetExceeded(Exception):
    """The unsplit walk of one entry passed its configured instruction budget."""


class _Regions:
    """Share the work left after the first straight run of each entry (#3462).

    One instance per image and set of emission options. Keep the largest
    remaining walk for each mode, so overlapping regions cannot fill memory.
    """

    def __init__(self, resume_owners=None):
        self.owners = set(resume_owners.values()) if resume_owners else set()
        self.saved = {}

    def join(self, elf, start, ranges, known, owners, boundaries, split, budget, stack, head, edges):
        # The pending targets, in order, determine the rest of the walk.
        # Treat every entry as external. If the walk met this entry or any
        # word already seen, only the ordinary walk can decide the join.
        region = self.saved.get(split)
        if region is None or region.stack != stack:
            region = _Region(stack)
            try:
                region.flow = _walk_body(elf, None, ranges, known, owners, boundaries,
                                         split, budget, region=region)
            except _WalkBudgetExceeded:
                pass  # The last budget check below covers this case too.
            except Unsupported:
                # A path through the head might never reach that relocation.
                return None
            if split not in self.saved or len(region.words) >= len(self.saved[split].words):
                self.saved[split] = region
        if start in region.boundaries or not head.isdisjoint(region.words):
            return None
        # A final delay slot enters the set without a budget check.
        if budget is not None and len(head) + region.checked > budget:
            raise _WalkBudgetExceeded
        # Neither a labelled slot nor a frame edge may straddle the join. Nor may the head's own
        # section end, which is an edge already: its next word would belong to this body.
        if start - 4 in region.words or start - 8 in region.words or max(head) + 4 in region.words:
            return None
        _, labels, continuations = region.flow
        return _RegionWords(head, region), labels, continuations | edges if edges else continuations


class _Region:
    def __init__(self, stack):
        self.stack = stack.copy()
        self.words = set()
        self.boundaries = set()
        self.checked = 0
        self.frame = None
        self.refusal = None
        self.code = None
        self.calls_body = None
        self.delayed = None
        self.skips = None
        self.sp_words = None
        self.slots_checked = False
        self.counted = []


class _RegionWords:
    """Two disjoint sets. Count the common words just once in each image total."""

    def __init__(self, head, region):
        self.head = head
        self.region = region

    def frame_key(self, elf, continuations):
        # Same words in the same order, except for branches to the same
        # pending targets, and the same way out at the head's end: into
        # another entry or not. No edge of the frame walk may re-enter the head.
        if not self.head.isdisjoint(self.region.boundaries):
            return None
        key = [self.head.isdisjoint(continuations)]
        for pc in sorted(self.head):
            w = read32(elf, pc)
            if w is None:
                return None
            if is_cond_branch(w):
                target = branch_target(pc, w)
                if is_link(w) or target not in self.region.words:
                    return None
                key.append((w >> 16, target))
            elif w >> 26 == 3:
                return None  # A jal can read its own PC.
            elif w >> 26 == 2:
                target = jump_target(pc, w)
                if target not in self.region.words:
                    return None
                key.append((w, target))
            else:
                key.append(w)
        return tuple(key)

    def emit_order(self, out, key, own_sp):
        """Emit the head in address order. Reuse the lines on either side
        only when the frame, the position among the labels and ``own_sp`` agree."""
        region = self.region
        head = sorted(self.head)
        at = bisect.bisect_left(region.ordered, head[0])
        if key is None or region.frame is None or key != region.frame[0]:
            yield from region.ordered[:at]
            yield from head
            yield from region.ordered[at:]
        elif region.code is not None and region.code[:3] == (key, at, own_sp):
            out.extend(region.code[3])
            yield from head
            out.extend(region.code[4])
        else:
            begin = len(out)
            yield from region.ordered[:at]
            before = out[begin:]
            yield from head
            begin = len(out)
            yield from region.ordered[at:]
            region.code = key, at, own_sp, before, out[begin:]

    def __contains__(self, pc):
        return pc in self.head or pc in self.region.words

    def __iter__(self):
        yield from self.head
        yield from self.region.words

    def __len__(self):
        return len(self.head) + len(self.region.words)


def _count_words(total, words):
    if isinstance(words, _RegionWords):
        if not any(total is seen for seen in words.region.counted):
            total.update(words.region.words)
            words.region.counted.append(total)
        words = words.head
    total.update(words)


def function_flow(elf, start, ranges, known, resume_owners=None,
                  dispatch_boundaries=None, options=None, regions=None):
    """Ownership of the body for the entry ``start``: (insns, labels, continuations).

    Every caller gets the same answer for the same entry and CodegenOptions object. The body
    is split at other entries when its region-split threshold says so (see its field comment).
    """
    options = _options_for_call(options)
    # One membership test per walked instruction: index the spans once (same answers as
    # in_ranges over the list), as analyze.trace_function does; both walks below share it.
    ranges = span_index(ranges)
    threshold = options.region_split_threshold
    # A resume owner changes the boundaries. Verification, promotion and
    # rewrites carry entry-specific state or count work even on refusal. An unaligned entry's
    # words lie between the shared ones, so its body cannot be put together from them in address order.
    if regions is not None and (start & 3 or start not in known or start in regions.owners
                                or options.static_verify or options.promote_registers
                                or ENHANCEMENT_SITES or ENHANCEMENT_ACE_SITES):
        regions = None
    if threshold is not None and threshold > 0:
        try:
            return _walk_body(elf, start, ranges, known, resume_owners,
                              dispatch_boundaries, split=False, budget=threshold, regions=regions)
        except _WalkBudgetExceeded:
            pass
    return _walk_body(elf, start, ranges, known, resume_owners, dispatch_boundaries,
                      split=threshold is not None, budget=None, regions=regions)


def _walk_body(elf, start, ranges, known, resume_owners, dispatch_boundaries,
               split, budget, regions=None, region=None):
    insns = set() if region is None else region.words
    labels, seen = set(), set()
    resume_owners = resume_owners or {}
    dispatch_boundaries = dispatch_boundaries or set()
    # A translated entry may linearly run into another address-taken entry.  This is
    # common for switch cases (and extremely common in the hand-written libc code),
    # but it also marks real adjacent-function boundaries such as f_0000d518 ->
    # f_0000d530.  Keep the bodies disjoint and represent the fall-through explicitly
    # instead of either swallowing the next function or truncating execution there.
    #
    # Keyed by the call/non-control instruction that owns the fall-through edge;
    # there can be several such exits in one control-flow graph.  Conditional branch
    # successors (both taken and not taken) remain native labels in this body.  Splitting
    # branch-connected regions creates continuation cycles and would recursively consume
    # the host stack for perfectly ordinary guest loops; straight-line/call boundaries in
    # this image form an acyclic graph (maximum observed depth 34).
    #
    # With ``split`` the body stops at other entries on conditional edges too: a taken
    # target that is another entry stays outside the body (the emitter records a TAIL
    # transfer to it), and a not-taken successor that is one is a continuation. TAIL
    # transfers (#855) run a guest loop through such edges in constant host stack.
    #
    # The `b` idiom (beq $zero, $zero) is always taken: like `j` it has no not-taken
    # successor, as the analyzer's CFG says (analyze.branch_kind). The words after its
    # delay slot join the body only when another edge reaches them; walking on into them
    # copied the next function's code, never run from this entry, into every body (#1730).
    # A `bal` that is a jump, not a call, is always taken too: the words after its slot are
    # the data its target reads through $ra, translated as code before #3585.
    #
    # A straight line may also run off the end of the code the build owns, past a plain word,
    # a call or a branch not taken. Whatever follows (code that no section names, data, the end
    # of the segment), the body leaves for the next word as a `j` there would: a TAIL that runs
    # it or stops by name, never a return to the caller or the body's next block.
    #
    # The padding that ends a section can be an entry of its own: the word after the last return,
    # or one that a pointer names. A pointer counts even without a direct transfer (#6200).
    # Padding found only because it follows a return needs no exit.
    # The words that entries share (region) are never such a body: a transfer leads there.
    idle = (region is None and ends_in_padding(elf, start, ranges)
            and ranges.end_of(start) not in ADDRESS_SPACE.run_off)
    continuations = {}
    # Delay slots of transfers that never fall through (j, jr, jalr $zero, `b`). A
    # branch may also land on such a slot: on that path the slot is an ordinary
    # instruction and execution continues after it, so a slot reached as a label after
    # its transfer was walked resumes the walk at slot+4 (a slot reached first as a
    # label is walked straight through anyway).
    terminator_slots = set()

    def is_entry_boundary(next_pc):
        if next_pc == start:
            return False
        if next_pc in known:
            if region is not None:
                region.boundaries.add(next_pc)
            return True
        if next_pc in dispatch_boundaries:
            return True
        owner = resume_owners.get(next_pc)
        # A resume label belongs natively to its owner and to its own alternate
        # host entry.  It remains an external entry boundary for every other body.
        return owner is not None and start not in (owner, next_pc)

    def is_jump_boundary(target_pc):
        # Preserve the existing callable/self-jump contract.  Only a resume label
        # owned by this body (or the resume body itself) is a native jump target.
        if target_pc in known:
            return True
        if target_pc in dispatch_boundaries:
            return True
        owner = resume_owners.get(target_pc)
        return owner is not None and start not in (owner, target_pc)

    def leave_body(owner, next_pc):
        if next_pc == owner + 4 and is_control(read32(elf, owner) or 0):
            return  # a labelled slot that holds a transfer: the emitter refuses the body
        previous = continuations.setdefault(owner, next_pc)
        if previous != next_pc:
            raise AssertionError(
                f"conflicting continuation at 0x{owner:08x}: "
                f"0x{previous:08x} vs 0x{next_pc:08x}"
            )

    def stop_at_continuation(owner, next_pc):
        if is_entry_boundary(next_pc):
            leave_body(owner, next_pc)
            return True
        return False

    section_ends = []  # (branch, next word) where an unsplit body's branch ends the named code
    stack = [start] if region is None else region.stack.copy()
    if region is not None:
        # Preserve insertion order: computed jumps visit labels in set order.
        for target in stack:
            labels.add(target)
    while stack:
        if regions is not None and insns:
            if labels.isdisjoint(insns):
                joined = regions.join(elf, start, ranges, known, resume_owners, dispatch_boundaries,
                                      split, budget, stack, insns, continuations | dict(section_ends))
                if joined is not None:
                    return joined
            regions = None
        pc = stack.pop()
        if pc in terminator_slots:
            # Walk the slot again as an ordinary word, by the rules any word follows (a
            # syscall there still ends the line), so the body is the same in either order.
            terminator_slots.discard(pc)
            seen.discard(pc)
        elif pc in seen and continuations.get(pc - 4) == pc + 4:
            # A label on the delay slot of a transfer whose fall-through stopped at another
            # entry (jal, a linked call, a split conditional branch) or ran off the build's code.
            # The transfer marked the slot seen without walking it, so the labelled copy takes
            # the same continuation edge: after the slot, control goes on there, not into
            # whatever block the address order puts next.
            leave_body(pc, pc + 4)
            continue
        owner = None  # the last word walked, whose straight line the loop below follows
        while in_ranges(pc, ranges) and pc not in seen:
            owner = pc
            seen.add(pc)
            insns.add(pc)
            if budget is not None:
                if region is not None:
                    region.checked = len(insns)
                if len(insns) > budget:
                    raise _WalkBudgetExceeded
            w = read32(elf, pc)
            if w is None:
                break
            op, fn = w >> 26, w & 0x3F
            if op == 3 or (op == 0 and fn == 0x09 and rd(w) != 0):  # jal / linked jalr
                insns.add(pc + 4)
                seen.add(pc + 4)
                next_pc = pc + 8
                if stop_at_continuation(pc, next_pc):
                    break
                pc = next_pc
                continue
            if op == 0 and fn == 0x09:  # jalr $zero, rs: computed tail transfer
                insns.add(pc + 4)
                seen.add(pc + 4)
                terminator_slots.add(pc + 4)
                break
            if op == 2:  # j
                t = jump_target(pc, w)
                if region is not None:
                    region.boundaries.add(t)
                insns.add(pc + 4)
                seen.add(pc + 4)
                terminator_slots.add(pc + 4)
                if ADDRESS_SPACE.unrelocated_jump(pc):  # its target is outside this module
                    break
                if t == pc:  # a self-loop is an in-function edge, never a native call to this function
                    labels.add(t)
                elif not is_jump_boundary(t) and in_ranges(t, ranges):  # intra goto
                    labels.add(t)
                    stack.append(t)
                break
            if op == 0 and fn == 0x08:  # jr: return / computed / tail
                insns.add(pc + 4)
                seen.add(pc + 4)
                terminator_slots.add(pc + 4)
                break
            if op == 0 and fn == 0x0C:  # syscall: HLE boundary
                break
            if is_eret(w):  # eret: LLE transfer, no delay slot, no fall-through
                break
            if is_linked_call(elf, pc, w, ranges):
                # bal/bgezal/bltzal to a callable is a CALL shaped exactly like `jal`
                # (#968): its target is an entry, never a label of this body, and both
                # paths continue at the link. `bal .+8` and a frame-releasing
                # continuation target are jumps with a link and stay branches; an
                # always-taken one of the latter (`bal` over inline data) has no
                # not-taken successor, like the `b` idiom (ends_straight_line, #3585).
                insns.add(pc + 4)
                seen.add(pc + 4)
                next_pc = pc + 8
                if stop_at_continuation(pc, next_pc):
                    break
                pc = next_pc
                continue
            if is_cond_branch(w):
                t = branch_target(pc, w)
                if region is not None:
                    region.boundaries.add(t)
                # A conditional target is a native label only when it remains
                # inside this translated body.  Cross-module/foreign entry
                # targets must dispatch just like an indirect branch; adding
                # them to ``labels`` without visiting them leaves an undefined
                # C goto in the generated translation unit.  A split body also
                # leaves another entry's code to that entry (a branch back to its
                # own start stays a loop edge).
                if in_ranges(t, ranges) and not (split and t != start and is_jump_boundary(t)):
                    labels.add(t)
                    stack.append(t)
                insns.add(pc + 4)
                seen.add(pc + 4)
                if ends_straight_line(elf, pc, w, ranges):
                    terminator_slots.add(pc + 4)
                    break
                # Both successors of any other conditional branch belong to one native
                # control-flow region.  In particular, do not turn a loop's not-taken
                # edge into a host call.
                pc += 8
                if split and stop_at_continuation(pc - 8, pc):
                    break
                if not split and is_entry_boundary(pc) and leaves_named_code(elf, pc - 8, pc):
                    section_ends.append((pc - 8, pc))
                    break
                continue
            next_pc = pc + 4
            if stop_at_continuation(pc, next_pc):
                break
            pc = next_pc
        else:  # no transfer ended the line
            if owner is not None and not idle and not in_ranges(pc, ranges):
                leave_body(owner, pc)
    for owner, next_pc in section_ends:
        # The entry after the section keeps its words to itself: they may be no code, where the
        # line never gets there, and would make this body untranslatable. A body that also
        # branches there owns them, as any branch target.
        if next_pc not in insns:
            leave_body(owner, next_pc)
            if owner + 4 in labels:  # the slot is a word of its own too, and goes on there
                leave_body(owner + 4, next_pc)
    return insns, labels, continuations

# ---- Unverified VFPU forms in a title's translation (#1877) ------------------------------
# tools/verification_ledger.py generates src/rt/hle_evidence.h, which holds the (mask, match)
# word patterns of the VFPU forms with no recorded evidence. The build lists, per pattern, the
# lowest-addressed word it translated; the generated start-up code passes the list to
# sr_vfpu_report_unverified_uses, so the run log names the forms once and no check runs on the
# hot path. Nothing here changes the translation of any instruction.
EVIDENCE_HEADER = os.path.join(os.path.dirname(_TOOLS_DIRECTORY), "src", "rt", "hle_evidence.h")
_VFPU_FORM_ROW_RE = re.compile(r'\{\s*0x([0-9a-fA-F]{8})u,\s*0x([0-9a-fA-F]{8})u,\s*"([^"]*)"\s*\}')
_UNVERIFIED_VFPU_USES: dict[int, tuple[int, int]] = {}
_UNVERIFIED_VFPU_COLLECTING = [False]
# Opcodes that can hold an unverified form; the pattern scan runs only for these.
_UNVERIFIED_VFPU_OPCODES = frozenset((0x32, 0x34, 0x36, 0x3a, 0x3e, 0x3f))


def unverified_vfpu_patterns(header_path=None):
    """The ``(mask, match, forms)`` rows of ``sr_vfpu_unverified_forms`` in the generated header."""
    with open(header_path or EVIDENCE_HEADER, encoding="utf-8") as handle:
        text = handle.read()
    start = text.find("sr_vfpu_unverified_forms[")
    end = text.find("};", start)
    if start < 0 or end < 0:
        raise ValueError(f"{header_path or EVIDENCE_HEADER}: no sr_vfpu_unverified_forms table")
    return [(int(m.group(1), 16), int(m.group(2), 16), m.group(3))
            for m in _VFPU_FORM_ROW_RE.finditer(text, start, end) if m.group(1) != "00000000"]


def reset_unverified_vfpu_uses():
    """Start collecting for one translation. Outside one (the VFPU census classifies words
    through normal_line while it generates the table this reads) nothing is collected."""
    _UNVERIFIED_VFPU_USES.clear()
    _PATTERNS_CACHE.clear()
    _UNVERIFIED_VFPU_COLLECTING[0] = True


def stop_collecting_unverified_vfpu_uses():
    _UNVERIFIED_VFPU_COLLECTING[0] = False


def note_unverified_vfpu(addr, w, patterns=None):
    """Record ``w`` at ``addr`` when it is in an unverified VFPU pattern (the lowest address wins)."""
    if patterns is None:
        patterns = _unverified_patterns_cached()
    for index, (mask, match, _forms) in enumerate(patterns):
        if w & mask == match:
            if index not in _UNVERIFIED_VFPU_USES or addr < _UNVERIFIED_VFPU_USES[index][0]:
                _UNVERIFIED_VFPU_USES[index] = (addr, w)
            return


_PATTERNS_CACHE: list[list[tuple[int, int, str]]] = []


def _unverified_patterns_cached():
    if not _PATTERNS_CACHE:
        _PATTERNS_CACHE.append(unverified_vfpu_patterns())
    return _PATTERNS_CACHE[0]


def unverified_vfpu_report_lines():
    """Generated start-up lines that hand the collected words to the runtime, or none."""
    uses = sorted(_UNVERIFIED_VFPU_USES.values())
    if not uses:
        return []
    items = ", ".join(f"{{ 0x{w:08x}u, 0x{a:08x}u }}" for a, w in uses)
    return [f"    sr_vfpu_report_unverified_uses((const SrVfpuUse[]){{ {items} }}, {len(uses)}u);"]


# Opcodes whose words the static emitter may not know but still translates: a call of the
# single-step VFPU interpreter (_plain_line).
_VFPU_FALLBACK_OPCODES = frozenset((0x12, 0x18, 0x19, 0x1b, 0x32, 0x34, 0x35, 0x36, 0x37,
                                    0x3a, 0x3c, 0x3d, 0x3e, 0x3f))


def _word_never_translates(w, options):
    """True for a word that is no transfer and that ``normal_line`` refuses wherever it stands: an
    opcode ``effect`` has no form for, or a reserved encoding. It judges the word by tables, not
    by emitting it, so False proves nothing."""
    op = w >> 26
    if op in _VFPU_FALLBACK_OPCODES or (options.lle_cpu and op in LLE_ACCESS):
        return False
    return op not in _EFFECT_OPCODE_FORMS or reserved_encoding(w) is not None


def _plain_line(addr, w, trace_w, lle_cpu=None, delay_branch_pc=None, options=None):
    options = _options_for_call(options, lle_cpu=lle_cpu)
    try:
        eff, saddr, ssize = effect(addr, w, delay_branch_pc=delay_branch_pc,
                                   options=options)
    except Unsupported:
        # Keep the owning function translatable when the static emitter does not know a
        # VFPU form. Invoke the single-step interpreter with the ELF opcode literal;
        # runtime guest code pages may be unmapped or overlaid and cannot be reread by PC.
        if (w >> 26) not in _VFPU_FALLBACK_OPCODES:
            raise
        eff = (_vfpu_mem_interp_stmt(addr, w) if (w >> 26) in (0x35, 0x36, 0x3d, 0x3e)
               else _vfpu_interp_stmt(addr, w))
        saddr, ssize = None, 0
    if _UNVERIFIED_VFPU_COLLECTING[0] and (w >> 26) in _UNVERIFIED_VFPU_OPCODES:
        note_unverified_vfpu(addr, w)
    if saddr is SELF_TRACED:
        return f"    sr_begin(s, {G(addr)}, 0x{trace_w:08x}u); {eff}"
    return f"    sr_begin(s, {G(addr)}, 0x{trace_w:08x}u); {eff} sr_end(s, {saddr if saddr else '0u'}, {ssize});"

def normal_line(addr, w, lle_cpu=None, delay_branch_pc=None, options=None):
    options = _options_for_call(options, lle_cpu=lle_cpu)
    line = _plain_line(addr, w, w, delay_branch_pc=delay_branch_pc,
                       options=options)
    if w is not None and _enhancement_boundary(addr):
        # One logic update begins here: count it before the stock statement runs. A package with
        # an Ace load part also tells the runtime, ungated, so the part's pacing guard sees every
        # update (contract 11.3.10); the call changes nothing unless the run's load=fast is on.
        if ENHANCEMENT_ACE_SITES:
            line = f"    nk_ace_load_update();\n{line}"
        # Late pad sampling's hook (pad=late, docs/ENHANCEMENT_CONTRACT.md section 11.3.9) runs inside
        # the same toggle; it returns at once unless the run's line asks for pad=late.
        phase = ("" if ENHANCEMENT_STOCK_INTERVAL is None else
                 f"nk_enhancement_phase = (nk_enhancement_phase + 1u) % {ENHANCEMENT_STOCK_INTERVAL}u; ")
        line = (f"    if (nk_enhancement_on()) {{ nk_enhancement_updates++; {phase}sr_enhancement_update_begin(); }}\n"
                f"{line}")
    rw = _enhancement_rewrite(addr) if w is not None else None
    if rw is None:
        return line
    word_line = None
    if rw["kind"] in ("word", "word_even"):
        # The trace hook keeps the stock word: guest memory still holds it.
        word_line = _plain_line(addr, rw["word"], w, delay_branch_pc=delay_branch_pc,
                                options=options)
    split_lines = tuple(_plain_line(addr, word, w, delay_branch_pc=delay_branch_pc, options=options)
                        for word in rw.get("words", ()))
    return _enhanced_line(rw, line, word_line, ENHANCEMENT_SITES[addr]["id"], addr,
                          lle_cpu=bool(options.lle_cpu), split_lines=split_lines)

class _PromotedLine:
    """GPRs one instruction reads and writes while it is translated with promotion."""

    def __init__(self):
        self.reads = set()
        self.writes = set()


# What a promoted line may contain besides its own locals. Anything else (another
# CpuState field, a runtime helper, a return or a jump) can observe or leave with
# the register file, so the instruction is emitted the legacy way after a write-back.
_PROMO_CALLS = frozenset({"sr_begin", "sr_end", "SR_PROMO_SYNC", "MEM_R8", "MEM_R16", "MEM_R32",
                          "MEM_W8_PC", "MEM_W16_PC", "MEM_W32_PC", "__builtin_clz", "sr_bitrev",
                          "if"})
_PROMO_CALL_RE = re.compile(r"\b([A-Za-z_]\w*)\s*\(")
_PROMO_STATE_RE = re.compile(r"s->(\w+)")
_PROMO_FORBIDDEN_RE = re.compile(r"\b(return|goto|break|continue|_Exit|fprintf|exit)\b")
# Writes that may not happen (movz/movn): the local must hold the old value first.
_CONDITIONAL_WRITE_FUNCTS = (0x0A, 0x0B)


def promoted_line_is_safe(text):
    """True when a translated line touches no guest state but promoted GPRs, HI and LO."""
    if _PROMO_FORBIDDEN_RE.search(text):
        return False
    if any(field not in ("hi", "lo") for field in _PROMO_STATE_RE.findall(text)):
        return False
    return all(name in _PROMO_CALLS for name in _PROMO_CALL_RE.findall(text))


class RegisterPromotion:
    """Per-body state of local guest-register promotion (--promote-registers, #284).

    A span is a run of promotable instructions with no label inside it. In a span a
    GPR lives in `_gpr<n>`: it is loaded from s->r[] just before its first read, and
    a written one is marked dirty. `flush()` writes every dirty local back and
    forgets the cached ones; the emitter calls it before each label, each control
    transfer, each instruction emitted the legacy way and the end of the body, so
    the register file is architectural everywhere outside a span.
    """

    def __init__(self):
        self.cached = set()
        self.dirty = set()
        self.used = set()
        self.in_span = False

    def flush(self, indent="    "):
        lines = [f"{indent}s->r[{i}] = _gpr{i};" for i in sorted(self.dirty)]
        PROMOTION_STATS["writebacks"] += len(self.dirty)
        self.cached.clear()
        self.dirty.clear()
        self.in_span = False
        return lines

    def try_line(self, addr, w, lle_cpu=None, options=None):
        """The promoted lines for one instruction, or None to emit it the legacy way."""
        options = _options_for_call(options, lle_cpu=lle_cpu)
        global _PROMO_LINE
        collector = _PromotedLine()
        _PROMO_LINE = collector
        try:
            text = _plain_line(addr, w, w, options=options)
        except Unsupported:
            text = None
        finally:
            _PROMO_LINE = None
        if text is None or not promoted_line_is_safe(text):
            PROMOTION_STATS["rejected"] += 1
            return None
        need = set(collector.reads)
        if (w >> 26) == 0 and (w & 0x3F) in _CONDITIONAL_WRITE_FUNCTS:
            need |= collector.writes
        loads = sorted(need - self.cached)
        lines = [f"    _gpr{i} = s->r[{i}];" for i in loads]
        lines.append(text)
        self.cached |= need | collector.writes
        self.dirty |= collector.writes
        self.used |= need | collector.writes
        if not self.in_span:
            PROMOTION_STATS["spans"] += 1
            self.in_span = True
        PROMOTION_STATS["promoted"] += 1
        PROMOTION_STATS["loads"] += len(loads)
        return lines

    def declaration(self):
        if not self.used:
            return None
        return "    uint32_t " + ", ".join(f"_gpr{i}" for i in sorted(self.used)) + ";"


def promotion_summary():
    s = PROMOTION_STATS
    return (f"CODEGEN_PROMOTION functions={s['functions']} promoted={s['promoted']} "
            f"spans={s['spans']} loads={s['loads']} writebacks={s['writebacks']} "
            f"rejected={s['rejected']}")


def _cop0_fields(w):
    """Split a COP0 word into (rs, rt, rd, sel)."""
    return (w >> 21) & 0x1F, (w >> 16) & 0x1F, (w >> 11) & 0x1F, w & 0x7

def _is_cop0_move(w):
    """True for an MFC0/MTC0-shaped word with defined-zero reserved bits."""
    if (w >> 26) != 0x10:
        return False
    cop_rs, _, _, _ = _cop0_fields(w)
    return cop_rs in (0x00, 0x04) and (w & 0x000007F8) == 0

def _flow_return():
    """Leave the native body when a helper set flow metadata (spec 3.4)."""
    return "if (s->flow_kind != 0u) { return; }"

def delay_slot_lines(ds, dsw, branch_pc, lle_cpu=None,
                     resumable=False, indent="    ", options=None):
    """_delay_slot_word_lines, and between them what the transfer at ``branch_pc`` does to the
    marks of its body (_sp_mark): its link replaces a loaded word before the slot reads it, and a
    callee may change every register it need not preserve (#5961)."""
    lines = _delay_slot_word_lines(ds, dsw, branch_pc, lle_cpu, resumable, indent, options)
    notes = _BODY_SP_NOTES
    if notes is None or not notes.mixed:
        return lines
    if branch_pc in notes.links:
        lines.insert(0, f"{indent}_sp_loaded &= ~0x{1 << notes.links[branch_pc]:x}u;")
    if _is_cop0_move(dsw) and (mark := _sp_mark(ds, dsw, notes)):
        lines.append(f"{indent}{mark}")
    clobbered = sum(1 << reg for reg in notes.sources - _CALL_SAVED_GPRS)
    if branch_pc in notes.calls and clobbered:
        lines.append(f"{indent}_sp_loaded &= ~0x{clobbered:x}u;")
    return lines


def _delay_slot_word_lines(ds, dsw, branch_pc, lle_cpu=None,
                           resumable=False, indent="    ", options=None):
    """Emission for one branch delay slot (spec 3.4).

    Ordinary words emit exactly as before. A delay-slot SYSCALL/BREAK in LLE
    mode raises with the branch PC as the exception PC so EPC/BD stay exact;
    a delay-slot MFC0/MTC0 runs under an explicit delay context for the same
    reason. A control word in a delay slot is unpredictable on MIPS hardware
    and fails closed here, matching the interpreter. Returns a list of lines.
    """
    options = _options_for_call(options, lle_cpu=lle_cpu)
    lle_cpu = options.lle_cpu
    if dsw is None:
        raise Unsupported(f"unreadable delay slot at 0x{ds:08x}")
    if is_control(dsw):
        raise Unsupported(f"control in delay slot at 0x{ds:08x}")
    dop, dfn = dsw >> 26, dsw & 0x3F
    if dop == 0 and dfn in (0x0C, 0x0D):  # syscall / break in delay slot
        if not lle_cpu:
            return [normal_line(ds, dsw, options=options)]
        exception_code = 8 if dfn == 0x0C else 9
        return [
            f"{indent}sr_begin(s, {G(ds)}, 0x{dsw:08x}u);",
            f"{indent}if (sr_cpu_raise_exception(s, {exception_code}u, {G(ds)}, {G(branch_pc)}, 0u, 1u, 0u) < 0) "
            f"{{ sr_end(s, 0u, 0); return; }}",
            f"{indent}sr_end(s, 0u, 0);",
            f"{indent}{_flow_return()}",
        ]
    if _is_cop0_move(dsw):
        _, cop_rt, cop_rd, sel = _cop0_fields(dsw)
        helper = "sr_cp0_mfc0" if ((dsw >> 21) & 0x1F) == 0x00 else "sr_cp0_mtc0"
        lines = [
            f"{indent}sr_begin(s, {G(ds)}, 0x{dsw:08x}u);",
            f"{indent}{{ uint32_t _prev_npc = s->next_pc; uint32_t _prev_ids = s->in_delay_slot;",
            f"{indent}  s->in_delay_slot = 1u; s->next_pc = {G(branch_pc)};",
            f"{indent}  if ({helper}(s, {cop_rt}u, {cop_rd}u, {sel}u, {G(ds)}) < 0) "
            f"{{ s->in_delay_slot = _prev_ids; s->next_pc = _prev_npc; sr_end(s, 0u, 0); return; }}",
            f"{indent}  s->in_delay_slot = _prev_ids; s->next_pc = _prev_npc; }}",
            f"{indent}sr_end(s, 0u, 0);",
            f"{indent}{_flow_return()}",
        ]
        return [_sp_line(ds, dsw, "\n".join(lines), (), indent)] if _replaces_sp(dsw) else lines
    line = normal_line(ds, dsw, delay_branch_pc=branch_pc if lle_cpu else None,
                       options=options)
    # A $sp load the frame walk does not own carries its run-time verdict (#1935).
    return [_sp_line(ds, dsw, line, _BODY_SP_CHECKS, indent)]

# ---------------------------------------------------------------------------
# Offline static verification trace simulation (--static-verify).
#
# With no external oracle traces available, verification assertions are derived
# at compile time instead: each maximal straight-line run of instructions inside
# a basic block is abstractly interpreted over a Known/Unknown register lattice
# (all registers Unknown at every block head, r0 = 0). Any register holding a
# compile-time constant at the end of a run -- constant materialization
# (lui/addiu/ori chains) and pure ALU folds over already-known values -- becomes
# an sr_sv_check assertion attached to the run's final instruction. At runtime
# the recompiled code must reproduce exactly those values, so the assertions
# detect lifter/register-allocation regressions locally, per block, without any
# oracle input. The model is sound-by-construction: anything not modeled
# bit-exactly degrades to Unknown (never asserted), and any opcode with unclear
# side effects resets the whole lattice.
#
# Default builds are unchanged: nothing is emitted unless codegen runs with
# --static-verify (keeps the -O0 -w chunk-size budget intact).

SV_MAX_PER_FLUSH = 3     # checks attached to one flush point
SV_MAX_PER_FUNC = 16     # checks per function (bounds chunk growth)
SV_STATS = {"funcs": 0, "checks": 0}

# Functions carrying hand-injected code (condition overrides) execute semantics
# the simulator does not model; exclude them. The four stand-alone HST entries
# (the two retired loop fast paths, the function holding one of them, and the
# retired TOKENSCAN_DIAG probe's function) left on 2026-11-08 (#363): those
# bodies translate as written, so --static-verify checks them like any other.
# The exclusion is a consequence of injected code, so it is title-owned: under
# a profile that emits none of it there is nothing unmodelled to exclude, and
# suppressing the checks on a numeric-address collision alone would be an HST
# behavior leak (see sv_plan's hst_profile parameter).
_SV_SPECIAL: set[int] = set()

# GUEST_PATCHES -- reviewed, traceable per-guest instruction overrides.
# Each entry carries a rationale + issue id so every hand-patch is auditable.
# Patch kinds have different payload keys, so the audit reads their fields by kind.
# kind:
#   "cond"   : force the branch condition to `value` (always/never taken) and
#              optionally inject `stmt`.
#   "inject" : unconditionally inject `stmt` into the branch block.
_GUEST_PATCH_KEYS: set[int] = set()
# 0x0004cdc8 (forced host0 asset route) retired under #363 (2026-10-27): with the UMD block
# device readable in sectors, the title's own archive reader serves every asset.
GUEST_PATCHES: dict[int, dict[str, Any]] = {
}
# Static-verify exclusions: every patched addr.
_SV_SPECIAL |= _GUEST_PATCH_KEYS


def compat_fired_stmt(collection, address):
    """The generated call that records one temporary compatibility patch firing (#1274).

    The collection, address and name are the census id parts from
    tools/compat_overrides.py, so the runtime report prints exactly the id that
    `compat_overrides.py --debt-census` lists.  An entry of another category is not
    census debt and records nothing; an address missing from the manifest is an
    error rather than a patch that fires unreported.
    """
    for entry in getattr(compat_overrides, collection):
        if entry.get("address") != address:
            continue
        if entry.get("category") != "temporary_compatibility_patch":
            return ""
        return f' sr_compat_fired("{collection}", 0x{address:08x}u, "{entry["name"]}");'
    raise KeyError(f"{collection} has no manifest entry for 0x{address:08x}")

# Opcodes that write no GPR at all (FPU/VFPU compute + loads/stores to
# coprocessors, plain stores, cache/pref).
_SV_NOGPR_OPS = {0x18, 0x19, 0x1B, 0x28, 0x29, 0x2A, 0x2B, 0x2E, 0x2F,
                 0x31, 0x32, 0x33, 0x34, 0x37, 0x39, 0x3A, 0x3C,
                 0x35, 0x36, 0x3D, 0x3E}
# Opcodes whose only GPR effect is writing rt with a runtime-dependent value.
_SV_RT_UNKNOWN_OPS = {0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x30}

def _sv_s32(v):
    return v - 0x100000000 if v & 0x80000000 else v

def _sv_step(w, regs, written):
    """Advance the Known/Unknown lattice by one non-control instruction.

    Mirrors effect()'s emitted C bit-for-bit for every modeled opcode; any
    imprecision is one-directional (Known -> Unknown)."""
    op = w >> 26
    a, b, d, sh, fn = rs(w), rt(w), rd(w), sa(w), funct(w)

    def W(i, v):
        if i != 0:
            regs[i] = (v & 0xFFFFFFFF) if v is not None else None
            written.add(i)

    def bin2(i, x, y, f):
        W(i, f(x, y) if x is not None and y is not None else None)

    if op == 0:
        if fn in (0x0C, 0x0D):  # syscall / break: HLE may mutate anything
            for i in range(1, 32):
                regs[i] = None
            return
        if fn == 0x00: W(d, regs[b] << sh if regs[b] is not None else None); return           # sll
        if fn == 0x02:                                                                       # srl / rotr
            if a > 1 or regs[b] is None: W(d, None); return
            W(d, ((regs[b] >> sh) | (regs[b] << ((32 - sh) & 31))) & 0xFFFFFFFF if a == 1 else regs[b] >> sh); return
        if fn == 0x03: W(d, (_sv_s32(regs[b]) >> sh) if regs[b] is not None else None); return  # sra
        if fn == 0x04: bin2(d, regs[b], regs[a], lambda x, y: x << (y & 31)); return          # sllv
        if fn == 0x06:                                                                       # srlv / rotrv
            if sh > 1: W(d, None); return
            if sh == 1:
                bin2(d, regs[b], regs[a],
                     lambda x, y: ((x >> (y & 31)) | (x << ((32 - (y & 31)) & 31))) & 0xFFFFFFFF); return
            bin2(d, regs[b], regs[a], lambda x, y: x >> (y & 31)); return
        if fn == 0x07: bin2(d, regs[b], regs[a], lambda x, y: _sv_s32(x) >> (y & 31)); return # srav
        if fn == 0x0A:  # movz
            if regs[b] == 0: W(d, regs[a])
            elif regs[b] is None: W(d, None)
            return
        if fn == 0x0B:  # movn
            if regs[b] is not None and regs[b] != 0: W(d, regs[a])
            elif regs[b] is None: W(d, None)
            return
        if fn in (0x10, 0x12): W(d, None); return       # mfhi / mflo (hi/lo untracked)
        if fn in (0x11, 0x13, 0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D): return  # mthi/mtlo/mult/div family: no GPR dest
        if fn == 0x16: W(d, (32 if regs[a] == 0 else 32 - regs[a].bit_length()) if regs[a] is not None else None); return  # clz
        if fn == 0x17: W(d, (32 if regs[a] == 0xFFFFFFFF else 32 - ((~regs[a]) & 0xFFFFFFFF).bit_length()) if regs[a] is not None else None); return  # clo
        if fn in (0x20, 0x21): bin2(d, regs[a], regs[b], lambda x, y: x + y); return          # add/addu
        if fn in (0x22, 0x23): bin2(d, regs[a], regs[b], lambda x, y: x - y); return          # sub/subu
        if fn == 0x24: bin2(d, regs[a], regs[b], lambda x, y: x & y); return
        if fn == 0x25: bin2(d, regs[a], regs[b], lambda x, y: x | y); return
        if fn == 0x26: bin2(d, regs[a], regs[b], lambda x, y: x ^ y); return
        if fn == 0x27: bin2(d, regs[a], regs[b], lambda x, y: ~(x | y)); return
        if fn == 0x2A: bin2(d, regs[a], regs[b], lambda x, y: 1 if _sv_s32(x) < _sv_s32(y) else 0); return  # slt
        if fn == 0x2B: bin2(d, regs[a], regs[b], lambda x, y: 1 if x < y else 0); return      # sltu
        if fn == 0x2C: bin2(d, regs[a], regs[b], lambda x, y: max(_sv_s32(x), _sv_s32(y))); return  # max
        if fn == 0x2D: bin2(d, regs[a], regs[b], lambda x, y: min(_sv_s32(x), _sv_s32(y))); return  # min
        if fn == 0x0F: return                                                                 # sync (no GPR write)
        W(d, None)                                                                            # unmodeled SPECIAL may write rd
    elif op in (0x08, 0x09):   # addi/addiu
        W(b, regs[a] + s16(w) if regs[a] is not None else None); return
    elif op == 0x0A:           # slti
        W(b, (1 if _sv_s32(regs[a]) < s16(w) else 0) if regs[a] is not None else None); return
    elif op == 0x0B:           # sltiu (unsigned compare against sign-extended imm)
        W(b, (1 if regs[a] < (s16(w) & 0xFFFFFFFF) else 0) if regs[a] is not None else None); return
    elif op == 0x0C: W(b, regs[a] & (w & 0xFFFF) if regs[a] is not None else None); return    # andi
    elif op == 0x0D: W(b, regs[a] | (w & 0xFFFF) if regs[a] is not None else None); return    # ori
    elif op == 0x0E: W(b, regs[a] ^ (w & 0xFFFF) if regs[a] is not None else None); return    # xori
    elif op == 0x0F: W(b, (w & 0xFFFF) << 16); return                                         # lui
    elif op in _SV_RT_UNKNOWN_OPS: W(b, None); return   # loads (and ll): runtime-dependent
    elif op == 0x38: W(b, None); return   # sc: rt = 0/1 from the run-time link state
    elif op == 0x10:   # COP0 (spec 3.4): MFC0 destinations are unknown; MTC0,
        if ((w >> 21) & 0x1F) == 0x00: W(b, None)    # syscall/break/eret may
        else:                                        # mutate anything: flush.
            for i in range(1, 32):
                regs[i] = None
        return
    elif op in (0x11, 0x12):   # cop1/cop2 move group: mfc/cfc write rt, mtc/ctc none
        W(b, None); return     # (marking rt Unknown for mtc too is sound)
    elif op in (0x1C, 0x1F):   # Allegrex special2/special3 (ext/ins/seb/seh/wsbw)
        W(d, None); W(b, None); return
    elif op in _SV_NOGPR_OPS:
        return
    else:                      # anything unrecognized: nuke the lattice (sound)
        for i in range(1, 32):
            regs[i] = None

def sv_plan(elf, insns, labels, hst_profile=False, options=None, entry=None):
    """Pre-compute {flush_addr: [(reg, expected_value), ...]} for one function.

    Counts the points for the run's summary line; sv_points computes them without
    counting, for the LLVM lowering plan, which reads the same function again."""
    points = sv_points(elf, insns, labels, hst_profile=hst_profile, options=options, entry=entry)
    if points:
        SV_STATS["funcs"] += 1
        SV_STATS["checks"] += sum(len(checks) for checks in points.values())
    return points


def sv_points(elf, insns, labels, hst_profile=False, options=None, entry=None):
    """sv_plan's {flush_addr: [(reg, expected_value), ...]}, with no side effect.

    ``entry`` is the body's entry address when the caller knows it."""
    options = _options_for_call(options)
    if not (insns and options.static_verify):
        return {}
    if hst_profile and (insns & _SV_SPECIAL):
        return {}
    if ENHANCEMENT_SITES and (insns & set(ENHANCEMENT_SITES.keys())):
        return {}
    if ENHANCEMENT_ACE_SITES and (insns & set(ENHANCEMENT_ACE_SITES.keys())):
        return {}
    # An entry above the body's lowest address is entered past the words below it (emit_function
    # jumps to its label), so the first pass from it did not run them: a join, as a label is.
    labels = set(labels)
    if entry is not None and entry != min(insns):
        labels.add(entry)
    # A labelled delay slot's copy is skipped by its transfer's fall-through, which enters
    # the next word with the slot run inline, annulled or followed by a call: a join, as a
    # label is (the emitter's planned skip targets, the entry's own label among them).
    labels |= set(_dup_slot_skips(elf, insns, labels).values())
    points, total = {}, 0
    regs: list[int | None] = [None] * 32
    regs[0] = 0
    written, run_len, last_plain = set(), 0, None

    def reset():
        nonlocal written, run_len, last_plain
        for i in range(1, 32):
            regs[i] = None
        written, run_len, last_plain = set(), 0, None

    def flush():
        nonlocal total
        if last_plain is None or run_len < 2 or total >= SV_MAX_PER_FUNC:
            return
        chk = [(r, regs[r]) for r in sorted(written) if regs[r] is not None][:SV_MAX_PER_FLUSH]
        if chk:
            points[last_plain] = chk
            total += len(chk)

    prev, in_delay = None, False
    for addr in sorted(insns):
        if prev is not None and addr != prev + 4:
            flush(); reset(); in_delay = False
        prev = addr
        if addr in labels:
            flush(); reset(); in_delay = False
        if in_delay:
            # Delay slot: executes on both branch paths; the post-branch state is
            # a join across successors, so restart the lattice after it.
            in_delay = False
            reset()
            continue
        w = read32(elf, addr)
        if w is None:
            flush(); reset(); continue
        if is_control(w):
            flush(); reset()
            in_delay = True
            continue
        _sv_step(w, regs, written)
        run_len += 1
        last_plain = addr
    flush()
    return points

SR_SV_CHECK = """/* --static-verify support: compile-time-predicted register assertions. */
static void sr_sv_check(CpuState *s, uint32_t pc, int reg, uint32_t expect) {
    if (s->r[reg] != expect) {
        static int s_sv_reports = 0;
        if (s_sv_reports < 50) {
            s_sv_reports++;
            fprintf(stderr, "SV_MISMATCH pc=0x%08x r%d=0x%08x expected=0x%08x\\n",
                    pc, reg, s->r[reg], expect);
            fflush(stderr);
        }
    }
}"""

@dataclass(frozen=True)
class _BodyContext:
    """What the steps of one ``emit_function`` share once its flow is known; read only.

    ``labels`` already carries the planned skip targets and the entry label, ``dup_slot_skips``
    maps a control instruction to the word its inline delay slot lets control jump over, and
    ``resumable`` is the final answer, after a body that loads ``$sp`` has claimed every exit,
    and ``guest_exits`` are the exits of a body that claimed only some (#1935), its transfers by
    address; ``guest_continuations`` are the entries it runs on into through such an exit.
    ``sp_kept`` is a body whose guest-owned exits tell the drain whether a $sp load it ran
    left its frame (a TAIL by its record, a return by sr_tail_note_exit), and ``sp_checks``
    are those loads and its register writes of $sp (_sp_load_check). ``own_sp`` is a body that may
    return with another $sp than its entry $sp.
    """
    elf: object
    ranges: object
    known: object
    resume_owners: dict
    dispatch_boundaries: object
    labels: set
    continuations: dict
    dup_slot_skips: dict
    hst_profile: bool
    lle_cpu: bool
    resumable: bool
    stack_census: bool
    start: int
    guest_exits: frozenset
    guest_continuations: frozenset
    sp_kept: bool = False
    sp_checks: frozenset = frozenset()
    own_sp: bool = False
    delayed: dict = dataclass_field(default_factory=dict)
    cc_reads: dict = dataclass_field(default_factory=dict)
    after_vcmp: set = dataclass_field(default_factory=set)
    options: CodegenOptions | None = None


def _check_delay_slot_labels(elf, start, insns, labels, continuations, ranges):
    """Refuse a label on a delay slot whose owner leaves the slot without an owned successor."""
    for label in labels:
        # A label on the delay slot of a transfer that never falls through runs the slot
        # as an ordinary word; when that word goes on to the next one, the walk owns that
        # path (_walk_body terminator_slots). Without it the label's C would fall into
        # whatever block the address order puts next.
        owner_word = read32(elf, label - 4) if label - 4 in insns else None
        slot_word = read32(elf, label)
        if (owner_word is not None and ends_straight_line(elf, label - 4, owner_word, ranges)
                and slot_word is not None and continues_to_next_word(slot_word)
                and label + 4 not in insns and label not in continuations
                and in_ranges(label + 4, ranges)):
            raise AssertionError(
                f"0x{start:08x}: label 0x{label:08x} on the delay slot of 0x{label - 4:08x} "
                f"has no owned successor")


def _dup_slot_skips(elf, insns, labels):
    """Map each control instruction whose slot is also a label to the word after that slot."""
    # A delay slot that is itself a branch target is emitted twice: inline at its
    # owning control instruction (where it must execute as the slot) and again
    # under its own label (so branches can land on it).  On fall-through past the
    # owning instruction, control must NOT run the labelled duplicate: that would
    # execute the slot twice for non-likely branches and jal/jalr, and would run
    # an annulled slot for not-taken likely branches.  Plan a skip target at
    # slot+4 for every such site and jump over the duplicate explicitly.
    # (Observed in this image at f_00022d7c's tail byte-fill: the loop count in
    # the shared slot was decremented twice per entry, underfilling by one byte
    # or, for a tail count of exactly 1, wrapping to ~4GiB of writes.)
    dup_slot_skips = {}
    for _ds in labels:
        _a = _ds - 4
        if _a not in insns or _ds + 4 not in insns:
            continue
        _w = read32(elf, _a)
        if _w is None or not is_control(_w):
            continue
        _op, _fn = _w >> 26, _w & 0x3F
        if _op == 2 or (_op == 0 and _fn == 0x08) or is_eret(_w):
            continue  # j / jr / eret never fall through past their slot
        dup_slot_skips[_a] = _ds + 4
    return dup_slot_skips


# No title-address site rewrites a guest word any more (#363). The loop caps went first (the
# F3 and F4 audits); on 2026-11-08 the last three HST-profile sites followed.
# MEMSET_FASTPATH and ARRSHIFT_FASTPATH replaced two of the title's own loops (a zero fill and
# a reverse 8-byte element shift) with one native pass, a shortcut from the time those loops
# ran one interpreted instruction per dispatch; both now translate as written, like every
# other AOT loop. GUEST_ABORT ended the run with _Exit(9) at the title's abort() instead of
# letting its body call its handlers and spin; it now runs as written. A thread spinning
# there is diagnosed like any other stuck thread: the scheduler's spin watchdog dumps it when
# no other thread is runnable, and otherwise the display's no-new-frame watchdog names it. The
# run does not end on its own; SR_WATCHDOG_EXIT=<N> ends it after N vblanks with no new frame.


def _condition_delays(elf, insns):
    """Straight-line hazards in pspautotests fpu_branch_hazard and vbranch_hazard.
    Save a value only on the path that ran the writer. A jump to the reader
    sees the live register. The reader clears the saved value before any loop.
    """
    if isinstance(insns, _RegionWords):
        if insns.region.delayed is None:
            insns.region.delayed = _condition_delays(elf, insns.region.words)
        return insns.region.delayed | _condition_delays(elf, insns.head)
    delayed = {}
    for pc in insns:
        w = read32(elf, pc)
        if w is None:
            continue
        fpu = w & 0xffe00030 == 0x46000030
        vcmp = w & 0xff800000 == 0x6c000000
        mtvc = w & 0xffe0ffff == 0x48e00083
        if not (fpu or vcmp or mtvc):
            continue
        for gap in range(6 if mtvc else 1):
            reader = pc + 4 * (gap + 1)
            if reader not in insns:
                break
            word = read32(elf, reader)
            if word is None:
                break
            if ((fpu and word >> 21 == 0x228) or (mtvc and word >> 21 == 0x248)
                    or (vcmp and word & 0xffe0ffff == 0x48600083 and rt(word))):
                delayed[pc] = (reader, "s->fpcond" if fpu else "s->vfpuCtrl[3]", gap)
                break
            if is_control(word) or word & 0xff800000 == 0x6c000000 or word & 0xffe0ffff == 0x48e00083:
                break
    return delayed


def _emit_non_control_word(ctx, out, addr, w, sv_points):
    """One word that is not a control transfer, with its static checks and continuation edge."""
    continuations = ctx.continuations
    line = normal_line(addr, w, options=ctx.options)
    if addr + 4 in ctx.after_vcmp:
        out.append(f"    _cmp_{addr:08x} = 1;")
    if addr in ctx.delayed:
        reader, source, _ = ctx.delayed[addr]
        if addr in ctx.after_vcmp:
            # vcmp then mtvc: the branch sees the last write, unless a jump skipped vcmp.
            flag = f"_cmp_{addr - 4:08x}"
            out.append(f"    _old_{reader:08x} = {flag} ? -1 : (int){source}; {flag} = 0;")
        else:
            out.append(f"    _old_{reader:08x} = {source};")
    if addr in ctx.cc_reads:  # mfvc immediately after vcmp
        old = f"_old_{addr:08x}"
        line = line.replace("s->vfpuCtrl[3]", f"({old} < 0 ? s->vfpuCtrl[3] : (uint32_t){old})")
        line += f" {old} = -1;"
    out.append(_sp_line(addr, w, line, ctx.sp_checks))
    if _is_cop0_move(w):
        # MFC0/MTC0 can raise (privilege/reserved encoding): propagate
        # the resulting flow before any native continuation (spec 3.4).
        out.append(f"    {_flow_return()}")
    if addr in sv_points:
        for _sv_r, _sv_v in sv_points[addr]:
            out.append(f"    sr_sv_check(s, {G(addr)}, {_sv_r}, 0x{_sv_v:08x}u);")
    if addr in continuations:
        out.append(f"    goto _sr_cont_{continuations[addr]:08x};")


def _emit_eret(out, addr, w):
    """``eret`` has no delay slot; it leaves the native body (spec 3.4)."""
    out.append(f"    sr_begin(s, {G(addr)}, 0x{w:08x}u);")
    out.append(f"    (void)sr_cpu_eret(s, {G(addr)});")
    out.append(f"    sr_end(s, 0u, 0);")
    out.append(f"    return;")


def _emit_slot_exit(ctx, out, addr, ran="slot already ran inline"):
    """After a transfer whose delay slot ran inline: the continuation edge, else skip the slot's duplicate."""
    continuations, dup_slot_skips = ctx.continuations, ctx.dup_slot_skips
    if addr in continuations:
        out.append(f"    goto _sr_cont_{continuations[addr]:08x};")
    elif addr in dup_slot_skips:
        out.append(f"    goto L_{dup_slot_skips[addr]:08x}; /* {ran}; skip its labelled duplicate */")


def _emit_unrelocated_jal(ctx, out, addr, ds, dsw):
    """``jal`` the loader leaves as linked."""
    resumable = ctx.resumable
    resume = G((addr + 8) & 0xFFFFFFFF)
    out.append(f"    {{ uint32_t _t = {emit_decoded_jump_target(addr, ctx.options)};")
    out.append(f"      sr_begin(s, {G(addr)}, {code_word_read(32, G(addr), ctx.options)}); s->r[31] = {resume}; sr_end(s, 0u, 0);")
    out.extend(delay_slot_lines(ds, dsw, addr,
                                resumable=resumable, indent="      ", options=ctx.options))
    call = emit_checked_dispatch_call('_t', resume)
    # Placement can make a link-space external target equal the runtime link.
    out.append(f"      if (_t != {resume}) {{ {call} }} else sr_note_pc_read(s, {resume}); }}")
    _emit_slot_exit(ctx, out, addr)


def _emit_jal(ctx, out, addr, w, ds, dsw):
    """``jal`` to a known entry, or a dispatched call."""
    known, resume_owners = ctx.known, ctx.resume_owners
    lle_cpu, resumable = ctx.lle_cpu, ctx.resumable
    target = jump_target(addr, w)
    _jal_rw = _enhancement_rewrite(addr)
    _ace_rw = _enhancement_ace_rewrite(addr)
    out.append(f"    sr_begin(s, {G(addr)}, 0x{w:08x}u); s->r[31] = {G((addr + 8) & 0xFFFFFFFF)}; sr_end(s, 0u, 0);")
    out.extend(delay_slot_lines(ds, dsw, addr, resumable=resumable,
                                options=ctx.options))
    if is_jal_pc_read(addr, w):
        out.append(f"    sr_note_pc_read(s, {G(target)});")
        _emit_slot_exit(ctx, out, addr)
        return
    if target in known or target in resume_owners:
        _call_stmt = f"    {emit_checked_body_call(ADDRESS_SPACE.symbol(target, resume_owners), addr)}"
        if lle_cpu:
            _call_stmt += f"\n    {_flow_return()}"
    else:
        _call_stmt = "    " + emit_checked_dispatch_call(
            G(target), G((addr + 8) & 0xFFFFFFFF))
    if _ace_rw is not None:
        if _jal_rw is not None or _ace_rw["kind"] != "vblank_wait_skip":
            raise enhancement_package.EnhancementPackageError(
                f"ace_parts site at 0x{addr:08x} has no rewrite here (fail-closed refusal)")
        # vblank_wait_skip (contract section 9.8): the delay slot above ran as stock. The call to
        # sceDisplayWaitVblankStart runs unless the runtime skips it (nk_ace_load_skip_wait(), on
        # the run's Ace load part only, never nk_enhancement_on()); a skip sets $v0 itself. The
        # site's id (SITE_ID_RE: no quote or backslash) and address name it in the pacing guard's
        # line.
        _ace_id = ENHANCEMENT_ACE_SITES[addr]["id"]
        out.append(f'    if (!nk_ace_load_skip_wait(s, "{_ace_id}", {G(addr)})) {{')
        out.extend(_call_stmt.split("\n"))
        out.append("    }")
    elif _jal_rw is not None and _jal_rw["kind"] == "wait_test_first":
        # vblank_wait_test_first (contract section 9.2): the delay slot above ran as stock. With the
        # toggle on, the loop's own compare is tested before its wait: when the VBLANK counter it
        # reads has already reached the rewritten bound (a VBLANK came while the update ran), the
        # call to sceDisplayWaitVblankStart is skipped and the loop leaves at once, as it would after
        # the wait. At most one skip per logic update (the boundary's count); the runtime skips only
        # where waits are permitted, and then blocks 1 us so ready threads of any priority run.
        _site_id = ENHANCEMENT_SITES[addr]["id"]
        _count = "(int32_t)_nk_count >= (int32_t)" if _jal_rw["signed"] else "_nk_count >= "
        _counter = f"0x{_jal_rw['counter']:08x}u"
        out.append("    { int _nk_skip = 0;")
        out.append("      if (nk_enhancement_on()) { static uint32_t _nk_tf_update; static unsigned char _nk_tf_seen;")
        out.append(f"        {_guest_word_read('_nk_count', _counter, addr, bool(lle_cpu))}")
        out.append(f"        if ({_count}{_jal_rw['bound']}u && !(_nk_tf_seen && _nk_tf_update == nk_enhancement_updates)) {{")
        # The helper can dispatch another guest before returning. Reserve the current update
        # before that dispatch. A refusal returns without dispatching and leaves the stock call.
        out.append("          uint32_t _nk_tf_previous_update = _nk_tf_update;")
        out.append("          unsigned char _nk_tf_previous_seen = _nk_tf_seen;")
        out.append("          _nk_tf_update = nk_enhancement_updates; _nk_tf_seen = 1u;")
        out.append(f'          _nk_skip = sr_enhancement_wait_skip(s, "{_site_id}", {G(addr)});')
        out.append("          if (!_nk_skip) { _nk_tf_update = _nk_tf_previous_update; _nk_tf_seen = _nk_tf_previous_seen; }")
        out.append("        } }")
        out.append("      if (!_nk_skip) {")
        out.extend(_call_stmt.split("\n"))
        out.append("      } }")
    elif _jal_rw is not None and _jal_rw["kind"] == "clip_x_widen":
        # clip_x_widen (contract section 10.8): the stock call runs unchanged; when it returns,
        # the runtime scales the x row of the clip matrices at the offsets from the pointer the
        # call returned, by the Widescreen factor. It does nothing while Widescreen is off.
        out.extend(_call_stmt.split("\n"))
        _offsets = ", ".join(f"{o}u" for o in _jal_rw["offsets"])
        out.append(f"    {{ static const uint32_t _nk_clip_off[] = {{{_offsets}}};")
        out.append(f"      sr_enhancement_widen_clip_x(s->r[{_jal_rw['reg']}], _nk_clip_off, "
                   f"{len(_jal_rw['offsets'])}u); }}")
    elif _jal_rw is not None and _jal_rw["kind"] in ("gate_phase", "launch_from_rest"):
        # A site with ``requires`` runs stock until each required site has applied (section 9.6).
        _ready = f" && nk_enh_ready({_jal_rw['site_index']}u)" if "requires" in _jal_rw else ""
        _site_id = ENHANCEMENT_SITES[addr]["id"]
        if _jal_rw["kind"] == "gate_phase":
            # gate_30hz_phase (contract section 9.2): the delay slot above always runs; the call
            # is skipped when the state's own time is its time after an odd number of updates.
            out.append("    { int _nk_run = 1;")
            out.append(f"      if (nk_enhancement_on(){_ready}) {{ "
                       f"{_phase_odd_stmt(_jal_rw, _site_id, addr, bool(lle_cpu))} _nk_run = !_nk_odd; }}")
            out.append("      if (_nk_run) {")
            out.extend(_call_stmt.split("\n"))
            out.append("      } }")
        else:
            # launch_from_rest_60hz (contract section 9.2): the stock call runs unchanged; when
            # it returns, the velocity it left is mapped, with $a0 as it was after the delay slot.
            _before, _after = _launch_from_rest_lines(_jal_rw, addr, bool(lle_cpu), _ready)
            out.extend(_before)
            out.extend(_call_stmt.split("\n"))
            out.extend(_after)
    elif _jal_rw is not None:
        # A gate on a call (gate_30hz, gate_30hz_hold or gate_30hz_alt; no other rewrite
        # plans a call site): the delay slot above always runs; the call is gated while the
        # toggle is on. A gate_30hz_hold call returns its float argument unchanged
        # when skipped. A site with ``requires`` makes the call every update, as
        # stock, until each required site has applied (section 9.6).
        _held = ""
        if "hold_f" in _jal_rw:
            _held = f" else {{ s->fi[0] = s->fi[{_jal_rw['hold_f']}]; }}"
        _ready = ""
        if "requires" in _jal_rw:
            _ready = f" || !nk_enh_ready({_jal_rw['site_index']}u)"
        if "alternates" in _jal_rw:
            # gate_30hz_alt (contract sections 9.2 and 9.5): the site keeps its own phase on
            # the update count. It makes its alternates only in the update right after one in
            # which it made the stock call, and a second visit in one update repeats that
            # update's choice. On an alternate update each alternate is called in list order
            # with $a0 as it was after the delay slot and $ra = site + 8. With follows_gate the
            # stock call is made on the updates a gate_30hz runs on, so gates inside the gated
            # function run with it, and also when the site is reached again after a gap.
            _alternate = "_nk_alt_seen && _nk_alt_last + 1u == _nk_u"
            _alternate += (" && !nk_enhancement_gate_30hz()" if "follows_gate" in _jal_rw
                           else " && _nk_alt_stock")
            _resume = (addr + 8) & 0xFFFFFFFF
            _lines = [
                "    { static uint32_t _nk_alt_last; static unsigned char _nk_alt_seen, _nk_alt_stock;",
                "      uint32_t _nk_u = nk_enhancement_updates; int _nk_st;",
                "      if (_nk_alt_seen && _nk_alt_last == _nk_u) _nk_st = _nk_alt_stock;",
                f"      else _nk_st = !({_alternate});",
                f"      if (!nk_enhancement_on(){_ready}) _nk_st = 1;",
                "      _nk_alt_seen = 1u; _nk_alt_last = _nk_u; _nk_alt_stock = (unsigned char)_nk_st;",
            ]
            if "press" in _jal_rw:
                # The press run is an extra one: the phase recorded above is kept, so gates
                # further down that follow the same updates still run with this site.
                _lines += _press_open_lines(_jal_rw, addr, bool(lle_cpu), "!_nk_st")
                _lines.append("      if (_nk_press) _nk_st = 1;")
            _lines += [
                "      if (_nk_st) {",
                _call_stmt,
                "      } else { uint32_t _nk_a0 = s->r[4];",
            ]
            for _alt in _jal_rw["alternates"]:
                _lines.append(f"    s->r[4] = _nk_a0; s->r[31] = {G(_resume)};")
                if _alt in known or _alt in resume_owners:
                    _lines += [
                        "#ifdef SR_VERIFY",
                        "    sr_verify_suppress_direct = 1;",
                        "#endif",
                        f"    {{ int _nk_b = sr_aot_return_boundary_begin(s, {G(_resume)}, {G(addr)}, 1u);",
                        "#ifdef SR_VERIFY",
                        "      sr_verify_suppress_direct = 0;",
                        f"      if (!_nk_b) sr_verify_begin(s, {G(_alt)}, {G(addr)}, {G(_resume)});",
                        "#endif",
                        f"      if (_nk_b) return; {emit_body_call(ADDRESS_SPACE.symbol(_alt, resume_owners))} "
                        "if (sr_aot_return_boundary_end(s)) return; }",
                    ]
                else:
                    _lines.append("    " + emit_checked_dispatch_call(G(_alt), G(_resume)))
                if lle_cpu:
                    _lines.append(f"    {_flow_return()}")
            _lines.append("    } }")
            out.extend(_lines)
        elif "press" in _jal_rw:
            out.append(f"    {{ int _nk_run = !nk_enhancement_on(){_ready} || {_gate_expr(_jal_rw)};")
            out.extend(_press_open_lines(_jal_rw, addr, bool(lle_cpu), "!_nk_run"))
            out.append(f"    if (_nk_run || _nk_press) {{\n{_call_stmt}\n    }} }}")
        else:
            out.append(
                f"    if (!nk_enhancement_on(){_ready} || {_gate_expr(_jal_rw)}) {{\n"
                f"{_call_stmt}\n"
                f"    }}{_held}"
            )
    else:
        out.extend(_call_stmt.split("\n"))
    _emit_slot_exit(ctx, out, addr)


def _emit_jalr(ctx, out, addr, w, ds, dsw):
    """``jalr rd, rs``: the target is read at the transfer, before the slot."""
    resumable = ctx.resumable
    stack_census = ctx.stack_census
    guest_exits = ctx.guest_exits
    d, a = rd(w), rs(w)
    link = f"s->r[{d}] = {G((addr + 8) & 0xFFFFFFFF)}; " if d != 0 else ""
    # The transfer target is read AT the transfer, before its delay slot
    # runs. Reading it after the slot lets a slot that writes the target
    # register redirect the call -- proven divergent against the
    # production interpreter by the `jrslot` cosim cell.
    out.append(f"    {{ uint32_t _t = {emit_latched_target(a)};")
    out.append(f"      {emit_code_pointer_check('_t', addr)}")
    out.append(f"      sr_begin(s, {G(addr)}, 0x{w:08x}u); {link}sr_end(s, 0u, 0);")
    out.extend(delay_slot_lines(ds, dsw, addr, resumable=resumable,
                                indent="      ", options=ctx.options))
    if d != 0:
        out.append(
            f"      {emit_checked_dispatch_call('_t', G((addr + 8) & 0xFFFFFFFF))} }}"
        )
        _emit_slot_exit(ctx, out, addr)
    else:
        out.append(
            f"      {emit_tail_transfer('_t', None, resumable or addr in guest_exits, stack_census, sp_kept=ctx.sp_kept and addr in guest_exits)} }}"
        )


def _emit_jr(ctx, out, addr, w, ds, dsw):
    """``jr rs``: a return, a syscall bridge, or a computed tail call."""
    lle_cpu, resumable = ctx.lle_cpu, ctx.resumable
    stack_census = ctx.stack_census
    guest_exits = ctx.guest_exits
    ds_is_syscall = dsw is not None and (dsw >> 26) == 0 and (dsw & 0x3F) == 0x0C
    a = rs(w)
    if a == 31:
        # Capture the architectural target at transfer, before a delay
        # slot (or syscall bridge) can rewrite the live register.
        out.append(f"    {{ uint32_t _sr_return_target = {emit_latched_target(a)};")
        out.append(f"      SR_AOT_RETURN_CAPTURE(s, _sr_return_target);")
        if ds_is_syscall and dsw is not None and not lle_cpu:
            out.append(f"      sr_begin(s, {G(addr)}, 0x{w:08x}u); sr_end(s, 0u, 0);")
            # JR with syscall in delay slot. Route it through the raw
            # syscall mechanism after latching the guest return target.
            out.append(f"      sr_raw_syscall(s, 0x{(dsw >> 6) & 0xFFFFF:x}u, {G(ds)});")
        elif ds_is_syscall and dsw is not None:
            # LLE: the delay-slot syscall raises with BD set (spec 3.4).
            out.append(f"      sr_begin(s, {G(addr)}, 0x{w:08x}u); sr_end(s, 0u, 0);")
            out.extend(delay_slot_lines(ds, dsw, addr,
                                        resumable=resumable,
                                        indent="      ", options=ctx.options))
        else:
            out.append(f"      sr_begin(s, {G(addr)}, 0x{w:08x}u); sr_end(s, 0u, 0);")
            out.extend(delay_slot_lines(ds, dsw, addr,
                                        resumable=resumable,
                                        indent="      ", options=ctx.options))
        out.append(f"      {emit_host_return(resumable or addr in guest_exits, stack_census=stack_census, sp_kept=ctx.sp_kept and addr in guest_exits, own_sp=ctx.own_sp)} }}")
    elif ds_is_syscall and dsw is not None and not lle_cpu:
        # The syscall runs before the tail is recorded, and may change the target register.
        out.append(f"    {{ uint32_t _t = {emit_latched_target(a)};")
        out.append(f"      {emit_code_pointer_check('_t', addr)}")
        out.append(f"      sr_begin(s, {G(addr)}, 0x{w:08x}u); sr_end(s, 0u, 0);")
        out.append(f"      sr_raw_syscall(s, 0x{(dsw >> 6) & 0xFFFFF:x}u, {G(ds)});")
        out.append(f"      {emit_tail_transfer('_t', None, resumable or addr in guest_exits, stack_census, sp_kept=ctx.sp_kept and addr in guest_exits)} }}")
    elif ds_is_syscall and dsw is not None:
        # LLE: the delay-slot syscall raises with BD set (spec 3.4).
        out.append(f"    sr_begin(s, {G(addr)}, 0x{w:08x}u); sr_end(s, 0u, 0);")
        out.extend(delay_slot_lines(ds, dsw, addr, resumable=resumable,
                                    options=ctx.options))
    else:
        # Computed return/tail-call: same contract as jalr above -- the
        # target register is read at the transfer, not after the slot.
        out.append(f"    {{ uint32_t _t = {emit_latched_target(a)};")
        out.append(f"      {emit_code_pointer_check('_t', addr)}")
        out.append(f"      sr_begin(s, {G(addr)}, 0x{w:08x}u); sr_end(s, 0u, 0);")
        out.extend(delay_slot_lines(ds, dsw, addr, resumable=resumable,
                                    indent="      ", options=ctx.options))
        out.append(f"      {emit_tail_transfer('_t', None, resumable or addr in guest_exits, stack_census, sp_kept=ctx.sp_kept and addr in guest_exits)} }}")


def _emit_unrelocated_j(ctx, out, addr, w, ds, dsw):
    """``j`` the loader leaves as linked."""
    resumable = ctx.resumable
    stack_census = ctx.stack_census
    guest_exits = ctx.guest_exits
    out.append(f"    {{ uint32_t _t = {emit_decoded_jump_target(addr, ctx.options)};")
    out.append(f"      sr_begin(s, {G(addr)}, {code_word_read(32, G(addr), ctx.options)}); sr_end(s, 0u, 0);")
    out.extend(delay_slot_lines(ds, dsw, addr,
                                resumable=resumable, indent="      ", options=ctx.options))
    out.append(f"      {emit_tail_transfer('_t', None, resumable or addr in guest_exits, stack_census, sp_kept=ctx.sp_kept and addr in guest_exits)} }}")


def _emit_j(ctx, out, addr, w, ds, dsw):
    """``j``: a self-loop, a tail transfer or a jump inside the body."""
    known, resume_owners, labels = ctx.known, ctx.resume_owners, ctx.labels
    resumable = ctx.resumable
    stack_census = ctx.stack_census
    guest_exits = ctx.guest_exits
    target = jump_target(addr, w)
    out.append(f"    sr_begin(s, {G(addr)}, 0x{w:08x}u); sr_end(s, 0u, 0);")
    out.extend(delay_slot_lines(ds, dsw, addr, resumable=resumable,
                                options=ctx.options))
    if target == ctx.start:
        # A `j` to the entry is a tail edge, not a label, so the check on labels
        # in emit_function misses it; it enters the entry again and would double again.
        _refuse_argument_site_on_a_loop(ctx.start)
    if target == addr:
        # Self-loop (a spin wait): the native call below would recurse on the host
        # stack once per iteration. Keep it a backward goto with the preemption point.
        out.append(f"    SR_YIELD(s, {G(addr)}); goto L_{target:08x};")
    elif not _j_leaves_body(addr, target, known, resume_owners, labels):
        y = f"SR_YIELD(s, {G(addr)}); " if target <= addr else ""   # backward j: loop edge
        out.append(f"    {y}goto L_{target:08x};")
    elif target in known or target in resume_owners:
        out.append(f"    {emit_tail_transfer(G(target), ADDRESS_SPACE.symbol(target, resume_owners), resumable or addr in guest_exits, stack_census, sp_kept=ctx.sp_kept and addr in guest_exits)}")
    else:
        out.append(f"    {{ uint32_t _t = {G(target)}; {emit_tail_transfer('_t', None, resumable or addr in guest_exits, stack_census, sp_kept=ctx.sp_kept and addr in guest_exits)} }}")


def _emit_conditional_branch(ctx, out, addr, w, ds, dsw):
    """A conditional branch, a linked one (a call) included, with its delay slot."""
    elf, ranges, known = ctx.elf, ctx.ranges, ctx.known
    resume_owners, labels, hst_profile = ctx.resume_owners, ctx.labels, ctx.hst_profile
    lle_cpu, resumable, stack_census = ctx.lle_cpu, ctx.resumable, ctx.stack_census
    guest_exits = ctx.guest_exits
    target = branch_target(addr, w)
    y = f"SR_YIELD(s, {G(addr)}); " if target <= addr else ""
    link = f"s->r[31] = {G((addr + 8) & 0xFFFFFFFF)}; " if is_link(w) else ""
    if link and target == (addr + 8) & 0xFFFFFFFF:
        link += f"sr_note_pc_read(s, {G(target)}); "
    cond = cond_expr(w)
    inject_stmt = ""
    if addr in ctx.cc_reads:
        source, gap = ctx.cc_reads[addr]
        old = f"_old_{addr:08x}"
        if gap >= 3:
            out.append(f'    if ({old} >= 0) {{ sr_unimplemented({G(addr)}, "Unknown branch timing after mtvc"); return; }}')
        else:
            cond = cond.replace(source, f"({old} < 0 ? {source} : (uint32_t){old})")
        inject_stmt = f" {old} = -1;"
    if hst_profile and addr in GUEST_PATCHES:
        p = GUEST_PATCHES[addr]
        if p["kind"] == "cond":
            cond = p["value"]
            if p.get("stmt"):
                inject_stmt += p["stmt"]
        elif p["kind"] == "inject":
            inject_stmt += p["stmt"]
        inject_stmt += compat_fired_stmt("GUEST_PATCHES", addr)

    out.append(f"    {{ uint32_t _c = {cond};{inject_stmt}")
    out.append(f"      sr_begin(s, {G(addr)}, 0x{w:08x}u); {link}sr_end(s, 0u, 0);")
    _delay = delay_slot_lines(ds, dsw, addr, resumable=resumable,
                              options=ctx.options)
    _delay_inline = " ".join(line.strip() for line in _delay)
    if is_linked_call(elf, addr, w, ranges):
        # bltzal/bgezal (bal = bgezal $zero) to a callable is a CALL (#968), inside
        # or outside this body: the taken path calls the target exactly as `jal`
        # (known target) or `jalr rd` (dispatch with the resume PC) does, so the
        # callee's `jr $ra` returns here and both paths continue at addr + 8.
        # function_flow never labels the target for this site; another branch may
        # still label it, so this test comes before the label test. Both paths
        # write the link. Only a taken likely branch runs its slot.
        if target in known or target in resume_owners:
            call = emit_checked_body_call(
                ADDRESS_SPACE.symbol(target, resume_owners), addr
            )
            if lle_cpu:
                call += f" {_flow_return()}"
        else:
            call = emit_checked_dispatch_call(G(target), G((addr + 8) & 0xFFFFFFFF))
        if is_likely(w):
            call = f"{_delay_inline} {call}"
        else:
            out.extend("   " + line for line in _delay)
        out.append(f"      if (_c) {{ {call} }} }}")
        _emit_slot_exit(ctx, out, addr)
        return
    if target in labels:
        if is_likely(w):
            out.append(f"      if (_c) {{ {_delay_inline} {y}goto L_{target:08x}; }} }}")
        else:
            out.extend("   " + line for line in _delay)
            out.append(f"      if (_c) {{ {y}goto L_{target:08x}; }} }}")
    elif in_ranges(target, ranges) and (target in known or target in resume_owners):
        # A split body's edge into another entry (function_flow): the same TAIL
        # transfer as `j` to that entry, after the delay slot (annulled on the
        # not-taken path of a likely branch).
        tail = emit_tail_transfer(G(target), ADDRESS_SPACE.symbol(target, resume_owners),
                                  resumable or addr in guest_exits, stack_census,
                                  sp_kept=ctx.sp_kept and addr in guest_exits)
        if is_likely(w):
            out.append(f"      if (_c) {{ {_delay_inline} {tail} }} }}")
        else:
            out.extend("   " + line for line in _delay)
            out.append(f"      if (_c) {{ {tail} }} }}")
    else:
        if is_likely(w):
            out.append(f"      if (_c) {{ {_delay_inline} {{ s->pc = {G(target)}; {emit_tail_transfer('s->pc', None, resumable or addr in guest_exits, stack_census, sp_kept=ctx.sp_kept and addr in guest_exits)} }} }} }}")
        else:
            out.extend("   " + line for line in _delay)
            out.append(f"      if (_c) {{ {{ s->pc = {G(target)}; {emit_tail_transfer('s->pc', None, resumable or addr in guest_exits, stack_census, sp_kept=ctx.sp_kept and addr in guest_exits)} }} }} }}")
    _emit_slot_exit(ctx, out, addr, "slot already ran inline (or was annulled)")


def _emit_control_transfer(ctx, out, consumed, addr, w):
    """The C for the control transfer at ``addr`` and its delay slot (consumed unless it is a label)."""
    op, fn = w >> 26, w & 0x3F
    ds = addr + 4
    dsw = ADDRESS_SPACE.instruction_word(ds, read32(ctx.elf, ds), options=ctx.options)
    if ds not in ctx.labels:
        consumed.add(ds)
    if op == 3 and ADDRESS_SPACE.unrelocated_jump(addr):
        _emit_unrelocated_jal(ctx, out, addr, ds, dsw)
    elif op == 3:
        _emit_jal(ctx, out, addr, w, ds, dsw)
    elif op == 0 and fn == 0x09:
        _emit_jalr(ctx, out, addr, w, ds, dsw)
    elif op == 0 and fn == 0x08:
        _emit_jr(ctx, out, addr, w, ds, dsw)
    elif op == 2 and ADDRESS_SPACE.unrelocated_jump(addr):
        _emit_unrelocated_j(ctx, out, addr, w, ds, dsw)
    elif op == 2:
        _emit_j(ctx, out, addr, w, ds, dsw)
    else:
        _emit_conditional_branch(ctx, out, addr, w, ds, dsw)


def continuation_is_dispatched(target, known, resume_owners, dispatch_boundaries):
    """Whether a continuation of a body has no native body to go on in: an omitted or withdrawn
    address, or a word outside the build's spans that no entry owns (_walk_body)."""
    return bool(dispatch_boundaries and target in dispatch_boundaries) or (
        target not in known and target not in resume_owners)


def _emit_continuation_blocks(ctx, out):
    """The blocks that continue a body past a synthetic boundary, after the sorted words."""
    resume_owners, dispatch_boundaries, continuations = ctx.resume_owners, ctx.dispatch_boundaries, ctx.continuations
    resumable, stack_census = ctx.resumable, ctx.stack_census
    # Do not let an unrelated natural end path fall into the first continuation
    # block merely because the blocks live after the sorted instruction bodies.
    out.append("    goto _sr_fallthrough_return;")
    for target in sorted(set(continuations.values())):
        guest = target in ctx.guest_continuations
        out.append(f"  _sr_cont_{target:08x}: ;")
        if continuation_is_dispatched(target, ctx.known, resume_owners, dispatch_boundaries):
            # An omitted address remains a guest execution boundary even when a
            # separate discovery anchor reaches it by linear fall-through. There
            # is no native symbol to call, and this edge is a tail-shaped transfer:
            # dispatch the guest target and then leave the current native body.
            out.append(
                f"    {{ uint32_t _t = {G(target)}; "
                f"{emit_tail_transfer('_t', None, resumable or guest, stack_census, sp_kept=ctx.sp_kept and guest)} }}"
            )
        else:
            out.append(f"    {emit_tail_transfer(G(target), ADDRESS_SPACE.symbol(target, resume_owners), resumable or guest, stack_census, 'synthetic boundary: the owning entry frame is restored after the chain', sp_kept=ctx.sp_kept and guest)}")
    out.append("  _sr_fallthrough_return: ;")


def _body_labels(elf, start, insns, labels):
    # An entry above the body's lowest address is a label too (the body jumps to it below).
    # It joins the labels before the skips are planned: a transfer whose delay slot is that
    # entry must skip the labelled copy on fall-through like any other labelled slot (#3163).
    entry_label = bool(insns) and start != min(insns)
    if entry_label:
        labels = set(labels) | {start}
    dup_slot_skips = _dup_slot_skips(elf, insns, labels)
    if dup_slot_skips:
        labels = set(labels) | set(dup_slot_skips.values())
    return entry_label, labels, dup_slot_skips


def emitter_seed_check(elf, profile=None, omitted=(), stack_census=False, options=None):
    """A ``seed_check`` for ``analyze`` (miss seeds, #1848): what the primary image's emission loop
    in ``main`` does with an entry set. It maps each entry that loop would emit to None for a body
    or to why it would write an abort stub there, under the image's own address space, so
    ``analyze`` reports a seed from the emitter's result. An enhancement package does not enter
    into it: a rewrite replaces a word's text after the stock word is translated."""
    options = _options_for_call(options)
    impmap = primary_import_map(elf)
    is_stub = import_stub_test(elf, impmap)
    space = AddressSpace(patched=variable_import_sites(elf)[1])
    hand_written = set()
    if profile == "hst":
        hand_written = set(HST_CUSTOM_STUBS) | set(HST_SIMPLE_STUBS)

    def check(entries, ranges, only=None):
        global ADDRESS_SPACE
        catalog = build_entry_catalog(entries, ranges, profile=profile, elf=elf)
        for address in omitted:
            catalog.pop(address, None)
        known = {addr for addr, info in catalog.items() if info.callable}
        resume_owners = {addr: info.owner for addr, info in catalog.items() if info.resumable}
        emission = {}
        regions = _Regions(resume_owners)
        spans = span_index(ranges)
        stats = (SV_STATS, PROMOTION_STATS, STATE_RESUME_STATS)
        previous_stats = tuple(table.copy() for table in stats)
        previous_space = ADDRESS_SPACE
        ADDRESS_SPACE = space
        try:
            for address in sorted(catalog):
                if only is not None and address != only:
                    continue
                emission[address] = None
                if address in hand_written:
                    continue
                if is_stub(address):
                    if address not in impmap:
                        emission[address] = NO_NID_IMPORT_STUB
                    continue
                try:
                    emit_function(elf, address, spans, known, resume_owners=resume_owners, regions=regions,
                                  resumable=catalog[address].resumable, profile=profile,
                                  dispatch_boundaries=set(omitted), stack_census=stack_census,
                                  options=options)
                except Unsupported as exc:
                    emission[address] = str(exc).replace('"', "'")
        finally:
            ADDRESS_SPACE = previous_space
            for table, previous in zip(stats, previous_stats, strict=True):
                table.clear()
                table.update(previous)
        return emission
    return check


def emit_function(elf, start, ranges, known, resume_owners=None, resumable=False,
                  profile=None, dispatch_boundaries=None, lle_cpu=None,
                  stack_census=False, flow=None, options=None, regions=None):
    """The C body of the entry ``start``.

    ``flow`` is this entry's ``function_flow`` result over the same arguments when
    the caller already walked it (the walk is most of the cost); it is read, never
    changed.
    """
    global _BODY_SP_NOTES
    options = _options_for_call(options, lle_cpu=lle_cpu)
    hst_profile = profile == "hst"
    lle_cpu = options.lle_cpu
    resume_owners = resume_owners or {}
    ranges = span_index(ranges)
    if flow is None:
        flow = function_flow(
            elf, start, ranges, known, resume_owners=resume_owners,
            dispatch_boundaries=dispatch_boundaries, options=options, regions=regions)
    insns, labels, continuations = flow
    region = insns.region if isinstance(insns, _RegionWords) else None
    refusal = region.refusal if region is not None else None
    if refusal is not None:
        # An earlier word in this entry can still refuse first.
        insns = {pc for pc in insns.head if pc < refusal[0]}
    flow_labels = labels
    if region is not None:
        if region.skips is None:
            region.skips = _dup_slot_skips(elf, region.words, labels)
            region.labels = labels | set(region.skips.values())
            region.ordered = sorted(region.words)
        dup_slot_skips = region.skips
        entry_label = start > region.ordered[0]
        labels = region.labels
        if entry_label and refusal is None:
            labels = labels | {start}
    else:
        entry_label, labels, dup_slot_skips = _body_labels(elf, start, insns, labels)
    edges = _BodyEdges(labels, continuations, known, resume_owners)
    # An exit that a load of $sp, or a write of it from registers, reaches leaves $sp to the
    # guest, as a resume body's do. A body whose emission is certain to be refused gives the
    # same refusal without the walk.
    relocations = ADDRESS_SPACE.relocations
    cache_refusal = (region is not None and not stack_census and not refusal
                     and not (relocations and relocations.relocatable and relocations.sites))
    key = insns.frame_key(elf, continuations) if isinstance(insns, _RegionWords) else None
    if key is not None and region.frame is not None and region.frame[0] == key:
        _, guest_exits, exits, foreign_loads, notes = region.frame
    else:
        guest_exits, exits, foreign_loads = (
            (frozenset(), frozenset(), frozenset())
            if refusal or resumable or _frame_walk_discarded(elf, insns, options, stack_census)
            else _sp_exit_walk(elf, start, insns, flow_labels, ranges=ranges, edges=edges))
        notes = (_sp_notes(elf, start, insns, flow_labels, ranges, foreign=foreign_loads, edges=edges)
                 if guest_exits else _SpNotes())
        # Only the equality of exits with guest_exits matters. Keep all
        # address-specific checks and guest exits in the common part.
        if (key is not None and not notes.mixed and guest_exits <= region.words
                and foreign_loads | notes.words(elf, insns) <= region.words):
            region.frame = key, guest_exits, exits, foreign_loads, notes
    # Whether a $sp load, or a register write of $sp (#3576), left the frame is known only
    # when it runs (#1935): a body with guest-owned exits keeps its entry $sp and checks each.
    # A TAIL record owes the restore exactly when every one it ran was an alloca free, and
    # releases the restores recorded before it in the chain, up to the bound in _sp_named,
    # when one left the frame; a return says the same to the drain (sr_tail_note_exit). The
    # census records no restore at a TAIL, so it keeps the static verdict, except for a body
    # that moves $sp by a register (_adjusts_sp_by_register): only the run-time verdict tells
    # its alloca from eh_return's move, and the census leaves it unwrapped either way, so its
    # TAIL records carry the restore it still owes (third review of #3589). A checked subu
    # (_raises_sp_by_a_known_register) is such a move too: it may free part of an alloca and
    # stay in the frame, as the same move written `addu` does (#3858).
    sp_kept = bool(guest_exits) and (not stack_census or any(
        _adjusts_sp_by_register(read32(elf, a)) or _subtracts_from_sp(read32(elf, a))
        for a in foreign_loads))
    guest_sp_entry = bool(guest_exits) and not ADDRESS_SPACE.runtime_module
    if guest_exits:
        if guest_sp_entry and stack_census:
            GUEST_SP_ENTRIES.add(start)   # the partition counts an entry refused below too
        if guest_exits == exits:
            resumable = True
        else:
            # The census leaves such a body unwrapped, so its other exits keep their restore.
            stack_census = False
    # Only the run tells whether a body of _SpNotes came back, or loaded what it moved (#5961),
    # so the census keeps the run-time verdict there too, and where a guest-owned exit leads to
    # code the body holds (#5991).
    sp_kept = (sp_kept or notes.later or bool(notes.mixed)
               or _leaves_for_held_code(elf, insns, guest_exits))
    if start in flow_labels:
        _refuse_argument_site_on_a_loop(start)
    if region is None or not region.slots_checked:
        _check_delay_slot_labels(elf, start, insns, flow_labels, continuations, ranges)
        if region is not None:
            region.slots_checked = True
    # Static verification asserts translation-time constants; a runtime module's
    # relocated immediates and link values are not constants, so it carries none.
    # A variable-import site's immediate is the linker's too, so its body carries none either.
    sv_points = ({} if not options.static_verify or ADDRESS_SPACE.runtime_module
                 or not ADDRESS_SPACE.patched.keys().isdisjoint(insns)
                 else sv_plan(elf, insns, flow_labels, hst_profile=hst_profile, options=options, entry=start))
    guest_continuations = frozenset(target for target in continuations.values()
                                    if _continuation_exit(target, insns) in guest_exits)
    out = []
    out.append(f"void {ADDRESS_SPACE.symbol(start, resume_owners)}(CpuState *s) {{")
    out.append(f"    SR_YIELD(s, {G(start)});")   # preemption point (no-op unless scheduler active)
    # Callable entries own an o32 frame contract. Resume entries begin with an
    # already-live owner frame, so the guest instructions alone own SP changes.
    if not resumable or sp_kept:
        out.append("    uint32_t _sp_entry = s->r[29]; (void)_sp_entry;")
    if sp_kept:
        out.append("    uint32_t _sp_kept = 1u; (void)_sp_kept;")
        out.append("    uint32_t _sp_named = _sp_entry; (void)_sp_named;")
        if notes.again:
            out.append("    uint32_t _sp_left = 0u; (void)_sp_left;")
        if notes.mixed:
            out.append("    uint32_t _sp_loaded = 0u; (void)_sp_loaded;")
    if entry_label:
        out.append(f"    goto L_{start:08x};")
    ctx = _BodyContext(elf, ranges, known, resume_owners, dispatch_boundaries, labels, continuations,
                       dup_slot_skips, hst_profile, lle_cpu, resumable, stack_census, start, guest_exits,
                       guest_continuations, sp_kept,
                       notes.words(elf, insns) if sp_kept else frozenset(),
                       own_sp=not (resumable or stack_census or _returns_at_entry_sp(
                           elf, start, insns, labels, start in flow_labels, edges)), options=options)
    ctx.delayed.update(_condition_delays(elf, insns))
    for pc, (reader, source, gap) in sorted(ctx.delayed.items()):
        if ((read32(elf, pc) or 0) & 0xffe0ffff == 0x48e00083 and pc - 4 in insns
                and (read32(elf, pc - 4) or 0) & 0xff800000 == 0x6c000000):
            ctx.after_vcmp.add(pc)
            out.insert(1, f"    int _cmp_{pc - 4:08x} = 0;")
        ctx.cc_reads[reader] = (source, gap)
        out.insert(1, f"    int _old_{reader:08x} = -1;")
    _BODY_SP_CHECKS.clear()
    _BODY_SP_CHECKS.update(ctx.sp_checks)
    _BODY_SP_NOTES = notes if sp_kept and (notes.again or notes.mixed) else None
    # Cleared however the body ends: an Unsupported raised mid-body must not leave its
    # checks for delay_slot_lines' callers outside emit_function (form_sweep, tests).
    try:
        consumed = set()
        promo = RegisterPromotion() if options.promote_registers else None
        order = insns.emit_order(out, key, ctx.own_sp) if isinstance(insns, _RegionWords) else sorted(insns)
        for addr in order:
            if addr in consumed:
                continue
            if addr in labels:
                if promo is not None:
                    out.extend(promo.flush())
                out.append(f"  L_{addr:08x}: ;")
            w = ADDRESS_SPACE.instruction_word(addr, read32(elf, addr), options=options)
            if w is None:
                raise Unsupported(f"unreadable instruction word at 0x{addr:08x}")
            if promo is not None:
                promoted = None
                if (not is_control(w) and not _is_cop0_move(w) and addr not in sv_points
                        and addr not in continuations and addr not in ctx.sp_checks
                        and not _replaces_sp(w)
                        and _enhancement_rewrite(addr) is None):
                    promoted = promo.try_line(addr, w, options=options)
                if promoted is not None:
                    out.extend(promoted)
                    continue
                out.extend(promo.flush())

            if not is_control(w):
                _emit_non_control_word(ctx, out, addr, w, sv_points)
                continue
            if is_eret(w):
                _emit_eret(out, addr, w)
                continue
            _emit_control_transfer(ctx, out, consumed, addr, w)
        if refusal:
            raise Unsupported(refusal[1])
        if continuations:
            _emit_continuation_blocks(ctx, out)
        if promo is not None:
            out.extend(promo.flush())
            declaration = promo.declaration()
            if declaration is not None:
                out.insert(1, declaration)
            PROMOTION_STATS["functions"] += 1
        # A continuation is a TAIL, recorded in its block; only falling off the body returns.
        # Take them all away in one pass over the targets.
        falls_out = {addr for addr in guest_exits if addr >= 0 and addr not in insns}
        falls_off_as_guest = bool(falls_out and falls_out.difference(continuations.values()))
        out.append(f"    {emit_host_fallthrough(resumable or bool(falls_out), stack_census=stack_census, sp_kept=ctx.sp_kept and falls_off_as_guest)}")
        out.append("}")
        out.append("")
        # A head with a frame key has no jal or linked branch, so only
        # the shared words can make a direct call.
        if key is None:
            calls_body = any(BODY_CALL_DRAIN in line for line in out)
        else:
            if region.calls_body is None:
                region.calls_body = any(BODY_CALL_DRAIN in line for line in out)
            calls_body = region.calls_body
        if calls_body:
            # A direct CALL nests a native frame without entering the dispatcher, so the body
            # applies the dispatcher's host-stack bound itself, before anything else (the
            # dispatcher preflights before its own SR_YIELD). Every native recursion of
            # generated code passes through a direct CALL or the dispatcher, so leaves and
            # dispatch-only bodies stay unchecked. Keyed on the CALL's own drain, so every
            # call form that uses emit_body_call is covered. See SR_HOST_STACK_CHECK in recomp.h.
            out.insert(1, emit_host_stack_check(G(start)))
        if options.state_resume:
            # A resume point restores one frame local, the entry $sp of a callable body. A
            # body with another (a checked $sp load's verdict, promoted registers), with none
            # (a live-frame resume entry) or behind a census wrapper stays as it is.
            if resumable or sp_kept or stack_census or promo is not None:
                STATE_RESUME_STATS["plain_bodies"] += 1
            else:
                before = out
                out = state_resume_pass(out, start)
                if out is before:
                    STATE_RESUME_STATS["plain_bodies"] += 1
    except Unsupported as exc:
        # The word loop refuses independently of the frame answer (see
        # _frame_walk_discarded). A relocation or census can need it first.
        if cache_refusal and addr in region.words:
            region.refusal = addr, str(exc)
        raise
    finally:
        _BODY_SP_NOTES = None
        _BODY_SP_CHECKS.clear()
    if guest_sp_entry:
        GUEST_SP_ENTRIES.add(start)
    return out

#: An address and a body's name as AddressSpace writes them. A runtime-placed module's
#: addresses are its base variable plus a link address; the link address names the point.
_STATE_RESUME_ADDRESS = r"(?:0x[0-9a-f]{8}u|\(sr_[0-9a-z]+_base \+ 0x[0-9a-f]{8}u\))"
_STATE_RESUME_ENTRY = re.compile(rf"^    SR_YIELD\(s, ({_STATE_RESUME_ADDRESS})\);$")
_STATE_RESUME_YIELD = re.compile(
    rf"SR_YIELD\(s, ({_STATE_RESUME_ADDRESS})\); goto L_([0-9a-f]{{8}});")
_STATE_RESUME_CALL = re.compile(
    rf"if \(sr_aot_return_boundary_begin\(s, ({_STATE_RESUME_ADDRESS}), ({_STATE_RESUME_ADDRESS}), 1u\)\) "
    r"return; ((?:f|m[0-9]+|l[0-9a-f]{16})_([0-9a-f]{8}))\(s\); SR_TAIL_DRAIN\(s\); "
    r"if \(sr_aot_return_boundary_end\(s\)\) return;")
#: A call with no direct body: the dispatcher finds the callee (emit_checked_dispatch_call).
_STATE_RESUME_DISPATCH = re.compile(
    rf"if \(dispatch_call_checked\(s, (_t|{_STATE_RESUME_ADDRESS}), ({_STATE_RESUME_ADDRESS})\)\) return;")
#: What may follow a direct call in its line for the call to get a resume point: the close of
#: the blocks it sits in. A point's label is jumped to from the body's resume switch, past
#: every local those blocks declare, so nothing after the label may read one.
_STATE_RESUME_CALL_TAIL = re.compile(r"^[\s}]*$")
_STATE_RESUME_LABEL = re.compile(r"^\s*L_([0-9a-f]{8}): ;$")
#: The local that keeps a condition for the branch right after a compare (_condition_delays). No jump
#: or call lies between the write and the read, which clears it: at every point it has its first value.
_STATE_RESUME_KEPT = re.compile(r"    int (_(?:old|cmp)_[0-9a-f]{8} = (?:-1|0);)")
#: Comments and literals, whose braces and words are not code.
_STATE_RESUME_NOT_CODE = re.compile(
    r"/\*.*?\*/|\"(?:\\.|[^\"\\])*\"|'(?:\\.|[^'\\])*'", re.S)
_STATE_RESUME_TOKEN = re.compile(r"[A-Za-z_]\w*|[{};()]")
#: Words that open a block which runs again or elsewhere.
_STATE_RESUME_LOOPS = frozenset(("while", "for", "do", "switch"))
#: A statement that starts with one of these is not a declaration, whatever follows.
_STATE_RESUME_STATEMENTS = frozenset(
    ("goto", "return", "else", "case", "default", "break", "continue", "if", "sizeof")
) | _STATE_RESUME_LOOPS
#: A statement that starts with one of these is a declaration.
_STATE_RESUME_TYPES = frozenset(
    ("void", "const", "volatile", "register", "static", "extern", "auto", "struct", "union",
     "enum", "unsigned", "signed", "bool", "_Bool", "char", "short", "int", "long", "float",
     "double", "typedef"))
#: After a statement's first word: a second name, so the first was a type.
_STATE_RESUME_DECLARED = re.compile(r"[\s*]+([A-Za-z_]\w*)")
#: The names a function-scope statement may start with and be followed by its parentheses.
#: Text alone cannot tell a call from a macro that declares a local (`DECLARE(x);`), so a
#: statement shaped like a call is read as one only when its first word is a callable body
#: (``f_XXXXXXXX`` or a runtime-placed module's ``<prefix>_XXXXXXXX``, each with a generated
#: prototype) or one of these runtime names,
#: none of which declares anything at the statement's own scope (each is a function, an
#: expression, or a ``do { } while (0)`` block; src/rt/recomp.h). Any other name leaves the
#: body without resume points.
_STATE_RESUME_CALLS = frozenset(
    ("sr_begin", "sr_end", "sr_note_pc_read", "sr_tail_record", "sr_swl_pc", "sr_swr_pc", "MEM_W8_PC", "MEM_W16_PC",
     "MEM_W32_PC", "SR_YIELD", "SR_TAIL_DRAIN", "SR_HOST_STACK_CHECK"))
_STATE_RESUME_BODY_NAME = re.compile(r"(?:f|m[0-9]+|l[0-9a-f]{16})_[0-9a-f]{8}")
#: After a statement's first word: a label's colon, so a new statement starts.
_STATE_RESUME_COLON = re.compile(r"\s*:(?!:)")
#: After the parentheses that follow a statement's first word: a name or a bracket, so the
#: statement is a declaration this reader cannot name (`uint32_t (*p)[2]`, `typeof(e) x`,
#: an attribute, a macro that hides a type).
_STATE_RESUME_AFTER_CALL = re.compile(r"\s*(?:[A-Za-z_\[*]|\()")
STATE_RESUME_STATS = {"bodies": 0, "points": 0, "plain_bodies": 0}


class _StateResumeScan:
    """The block structure of a body's lines, as far as resume points need it.

    A label the resume switch jumps to is entered with one local restored, the entry ``$sp``.
    So the pass has to know, for every place it would put one, that no other C local is live
    there and that the code after it is straight-line. This reads the lines once and records:

    * ``depth[i]``: the open blocks after line ``i``, 1 being the function's own;
    * ``looped(i, column)``: whether a block open at that column was opened by ``while``,
      ``for``, ``do`` or ``switch`` (on this line or an earlier one);
    * ``locals``: the names declared at function scope.

    ``readable`` is False when a line cannot be read this way (a comment left open, a line
    comment, a preprocessor line, a function-scope statement that may be a declaration whose
    name it cannot give, a function-scope statement cut by the end of its line right after
    its first word, a function-scope call of a name outside ``_STATE_RESUME_CALLS`` and the
    callable bodies, which could be a macro that declares); the pass then leaves the whole
    body alone.
    """

    def __init__(self, out):
        self.readable = True
        self.depth = []
        self.locals = set()
        self._starts = []
        self._code = []
        stack = []          # one flag per open block: opened by a loop word
        # pending: a loop word whose block has not opened; start: the next word begins a
        # function-scope statement; parens: open parentheses; called: the first word's own
        # parenthesis depth, while its argument list is open.
        state = {"pending": False, "start": False, "parens": 0, "called": None}
        for line in out:
            code = _STATE_RESUME_NOT_CODE.sub(lambda m: " " * len(m.group(0)), line)
            if ("/*" in code or "*/" in code or "//" in code
                    or any(part.lstrip().startswith("#") for part in code.split("\n"))):
                self.readable = False
                return
            self._starts.append((list(stack), dict(state)))
            self._code.append(code)
            self._advance(code, len(code), stack, state, self.locals)
            self.depth.append(len(stack))

    def _advance(self, code, end, stack, state, declared):
        after = 0           # where the statement being read began, in this line
        for token in _STATE_RESUME_TOKEN.finditer(code, 0, end):
            word = token.group(0)
            if word == "(":
                state["parens"] += 1
                state["start"] = False
            elif word == ")":
                state["parens"] = max(0, state["parens"] - 1)
                if state["called"] == state["parens"]:
                    # The parentheses after a function-scope statement's first word have
                    # closed. A call or a macro ends there or goes on with an operator.
                    state["called"] = None
                    if _STATE_RESUME_AFTER_CALL.match(code, token.end()):
                        self.readable = False
            elif word == "{":
                # A brace inside parentheses is an expression's, not the loop's block.
                loop = state["pending"] and state["parens"] == 0
                stack.append(loop or (bool(stack) and stack[-1]))
                if loop:
                    state["pending"] = False
                state["start"] = len(stack) == 1 and state["parens"] == 0
                after = token.end()
            elif word == "}":
                if stack:
                    stack.pop()
                state["start"] = len(stack) == 1 and state["parens"] == 0
                after = token.end()
            elif word == ";":
                if state["parens"] == 0:
                    # A loop with no block of its own ends with its statement.
                    state["pending"] = False
                    state["start"] = len(stack) == 1
                    after = token.end()
            else:
                if word in _STATE_RESUME_LOOPS:
                    state["pending"] = True
                # The statement's first word, with nothing before it: `(void)x;` opens with
                # a parenthesis and declares nothing.
                first = (state["start"] and len(stack) == 1 and state["parens"] == 0
                         and not code[after:token.start()].strip())
                state["start"] = False
                if not first:
                    continue
                colon = _STATE_RESUME_COLON.match(code, token.end())
                if colon is not None:
                    # A label: the statement proper starts after it.
                    state["start"] = True
                    after = colon.end()
                elif word in _STATE_RESUME_TYPES:
                    self.readable = False
                elif word not in _STATE_RESUME_STATEMENTS:
                    second = _STATE_RESUME_DECLARED.match(code, token.end())
                    if second is not None:
                        declared.add(second.group(1))
                    elif not code[token.end():].strip(" \t\n*"):
                        self.readable = False   # the line ends before the statement says more
                    elif code[token.end():].lstrip().startswith("("):
                        if (word not in _STATE_RESUME_CALLS
                                and not _STATE_RESUME_BODY_NAME.fullmatch(word)):
                            self.readable = False   # a call or a macro that may declare
                        state["called"] = state["parens"]

    def looped(self, index, column):
        """Whether a block open at ``column`` of line ``index`` belongs to a loop or switch."""
        stack, state = list(self._starts[index][0]), dict(self._starts[index][1])
        self._advance(self._code[index], column, stack, state, set())
        return bool(stack) and stack[-1]


#: What only a body with resume points holds.
STATE_RESUME_MARK = "\n  _nk_resume: {\n"


def state_resume_pass(out, start):
    """Give the body in ``out`` (emit_function's lines) its resume points (--state-resume, #2172).

    Four statement shapes get one, and only as emit_function wrote them:

    * the entry yield: ``SR_STATE_ENTRY`` tests ``sr_resume_request`` before it, so a resumed
      entry counts no yield point, and the entry point continues right after it;
    * a loop edge's ``SR_YIELD(s, pc); goto L_target;``: the body parks naming ``target``, and
      the point is that label;
    * a direct call of a callable body: the call's return boundary records this body and its
      entry ``$sp``, and the point is a label between the callee and the call's own drain and
      end check, which run after a resumed callee exactly as after a called one;
    * a call through the dispatcher (``jalr``, or a target with no body here): the site names
      this body and its entry ``$sp``, the dispatcher the body it enters, and the point runs the
      rest of the dispatch (``dispatch_call_resumed``) before it goes on behind the call.

    A point's label is entered from the resume switch with only the entry ``$sp`` restored
    (_StateResumeScan) and the kept conditions (``_STATE_RESUME_KEPT``) at their first value. A
    body that declares any other function-scope local, or that the scan cannot read, is
    returned as it is. A loop edge whose target label is inside a block is
    left alone, and so is a call unless its line closes every block it sits in and none of
    them belongs to a loop or switch: an enhancement site that reads a local of its own after
    the call keeps its text.

    A statement of any other shape keeps its text and has no point, so a thread parked or
    suspended there is refused when it is described (sr_resume_describe); nothing is guessed.
    Returns the new lines, or ``out`` itself when the body gets no point at all.

    The body's first statement becomes ``SR_STATE_RESUME_TEST``, ahead of the host-stack check
    of a body that makes direct calls: a resume makes that check in the switch, and
    sr_resume_validate's question never reaches it.

    A runtime-placed module's points are named by link address: its addresses are not
    constants, so its switch takes the module's base off the program counter first.
    """
    body = G(start)
    at = "_nk_e.pc" if ADDRESS_SPACE.base_symbol is None else f"_nk_e.pc - {ADDRESS_SPACE.base_symbol}"
    entry_at = next((i for i, line in enumerate(out) if _STATE_RESUME_ENTRY.match(line)), None)
    if entry_at is None or _STATE_RESUME_ENTRY.match(out[entry_at]).group(1) != body:
        return out
    if not any(line.startswith("    uint32_t _sp_entry = s->r[29];") for line in out):
        return out
    kept = [_STATE_RESUME_KEPT.fullmatch(line) for line in out]
    scan = _StateResumeScan(["" if match else line for match, line in zip(kept, out, strict=True)])
    if not scan.readable or scan.locals != {"_sp_entry"} or scan.depth[entry_at] != 1:
        return out
    # Loop targets whose label is at function scope, before and after its own line.
    scope_labels = {
        match.group(1) for index, line in enumerate(out)
        if (match := _STATE_RESUME_LABEL.match(line))
        and scan.depth[index] == 1 and scan.depth[index - 1] == 1}
    cases = [f"      case SR_RESUME_KEY(SR_RESUME_POINT_ENTRY, 0x{start:08x}u): "
             f"SR_RESUME_AT(_nk_e, SR_RESUME_POINT_ENTRY, 0u); goto _nk_enter;"]
    yield_targets = set()
    call_points = set()

    def park(match):
        site, target = match.group(1), match.group(2)
        if target not in scope_labels:
            return match.group(0)
        if target not in yield_targets:
            yield_targets.add(target)
            cases.append(f"      case SR_RESUME_KEY(SR_RESUME_POINT_YIELD, 0x{target}u): "
                         f"SR_RESUME_AT(_nk_e, SR_RESUME_POINT_YIELD, 0u); goto L_{target};")
        return (f"SR_YIELD_PARK(s, {site}, {body}, {G(int(target, 16))}, SR_RESUME_POINT_YIELD, _sp_entry); "
                f"goto L_{target};")

    stack_check = emit_host_stack_check(body)
    checks_stack = stack_check in out[:entry_at]
    result = []
    for index, line in enumerate(out):
        if index == 1:
            result.append("    SR_STATE_RESUME_TEST();")
        if index == entry_at:
            result.append(f"    SR_STATE_ENTRY(s, {body}); _nk_enter: ;")
            continue
        # The call is looked for in the line as emit_function wrote it: the scan's columns
        # are that line's.
        calls = [*_STATE_RESUME_CALL.finditer(line), *_STATE_RESUME_DISPATCH.finditer(line)]
        call = calls[0] if len(calls) == 1 else None
        dispatched = call is not None and call.re is _STATE_RESUME_DISPATCH
        if (call is not None and call.group(2 if dispatched else 1) not in call_points
                and scan.depth[index] == 1
                and not scan.looped(index, call.start())
                and _STATE_RESUME_CALL_TAIL.match(line[call.end():])):
            if dispatched:
                target, resume_pc = call.groups()
                resume = resume_pc.rstrip("u)")[-8:]
                call_points.add(resume_pc)
                cases.append(f"      case SR_RESUME_KEY(SR_RESUME_POINT_CALL, 0x{resume}u): "
                             f"SR_RESUME_AT(_nk_e, SR_RESUME_POINT_CALL, SR_RESUME_ANY_CALLEE); "
                             f"if (dispatch_call_resumed(s, {resume_pc})) return; goto R_{resume};")
                result.append(_STATE_RESUME_YIELD.sub(park, line[:call.start()])
                              + f"if (dispatch_call_checked_at(s, {target}, {resume_pc}, {body}, _sp_entry)) "
                                f"return; R_{resume}: ;"
                              + line[call.end():])
                continue
            resume_pc, call_pc, callee_name, callee = call.groups()
            resume, callee = resume_pc.rstrip("u)")[-8:], G(int(callee, 16))
            call_points.add(resume_pc)
            cases.append(f"      case SR_RESUME_KEY(SR_RESUME_POINT_CALL, 0x{resume}u): "
                         f"SR_RESUME_AT(_nk_e, SR_RESUME_POINT_CALL, {callee}); sr_resume_inner(s); "
                         f"goto R_{resume};")
            line = (_STATE_RESUME_YIELD.sub(park, line[:call.start()])
                    + f"if (sr_aot_return_boundary_begin_at(s, {resume_pc}, {call_pc}, "
                      f"{callee}, {body}, _sp_entry)) return; "
                      f"{callee_name}(s); R_{resume}: SR_TAIL_DRAIN(s); "
                      f"if (sr_aot_return_boundary_end(s)) return;"
                    + line[call.end():])
        else:
            line = _STATE_RESUME_YIELD.sub(park, line)
        result.append(line)
    close = max(i for i, line in enumerate(result) if line == "}")
    result[close:close] = [
        "    return;",
        "  _nk_resume: {",
        f"    const SrResumeEntry _nk_e = sr_resume_take(s, {body});",
        *([f"    if (!_nk_e.probe) {{ {stack_check.strip()} }}"] if checks_stack else []),
        "    _sp_entry = _nk_e.sp;",
        *(f"    {match.group(1)}" for match in kept if match),
        f"    switch (SR_RESUME_KEY(_nk_e.kind, {at})) {{",
        *cases,
        f"      default: sr_resume_no_point(s, {body}, &_nk_e); return;",
        "    }",
        "  }",
    ]
    STATE_RESUME_STATS["bodies"] += 1
    STATE_RESUME_STATS["points"] += len(cases)
    return result


#: ``--extra-elf=<module>@runtime``: the module is placed by the runtime's guest
#: allocator when the game loads it, so it is translated position-independently.
RUNTIME_PLACEMENT = "runtime"


class ModuleText(str):
    """Generated text of a runtime module's function. Chunk files carry it like
    any other body, but it is reached through its module descriptor, never
    registered at a fixed address by ``sr_register_chunk_N``."""


@dataclass
class RuntimeModuleTranslation:
    index: int
    name: str
    file_size: int
    # The identity the loader checks. The FNV-1a digest only names shared units and symbols,
    # where modules that agree on it are told apart by module_hashes.
    file_sha256: str
    file_fnv1a64: int
    link_low: int = 0
    link_high: int = 0
    alignment: int = 1
    relocatable: bool = True
    unsupported_reason: str | None = None
    texts: list[ModuleText] = dataclass_field(default_factory=list)
    functions: list[tuple[int, int]] = dataclass_field(default_factory=list)  # (link address, nwords)
    # --state-resume: the link addresses of the functions with resume points, in order.
    resumable: list[int] = dataclass_field(default_factory=list)
    spans: list[tuple[int, int]] = dataclass_field(default_factory=list)      # (start, end) link space
    stubbed: list[tuple[int, str]] = dataclass_field(default_factory=list)    # (link address, reason)
    # A code overlay (analyze.code_overlay_layout) is bound when guest memory holds these
    # leading bytes of the file (its header and text), not when the game loads a module.
    overlay_check_len: int = 0
    # Non-empty: the check covers these (start, end) link ranges, in order, instead of
    # leading bytes; a fixed-address ELF overlay, whose check is its translated words.
    overlay_check_spans: tuple = ()
    is_capture: bool = False
    # A fixed-address ELF overlay: the addresses its code materializes with no evidence that
    # they are code, left outside the spans (analyze._seed_materialized_code).
    code_candidates: tuple = ()
    # analyze.static_coverage of the module's own link space (None when untranslatable).
    coverage: dict | None = None
    overlay_check_fnv1a64: int = 0
    # A shared module is named by its bytes, not its place in the build, and goes in its
    # own translation unit, so every game carrying the same module compiles the same file.
    shared: bool = False
    # imports.variable_imports of the module at base 0: its sites are link addresses.
    var_imports: tuple = ()
    # An image without relocation evidence: the seeds its analysis withdrew as non-code,
    # ((address, first reserved word, why), ...), and the (start, end) link ranges only they
    # reached, which are outside `spans` (analyze, "Non-code in an image without relocation
    # evidence"). Empty for every other image; the descriptor then carries no record.
    non_code: tuple = ()
    non_code_spans: tuple = ()

    @property
    def base_symbol(self):
        if self.shared:
            return f"sr_l{self.file_fnv1a64:016x}_base"
        return f"sr_m{self.index}_base"

    @property
    def prefix(self):
        if self.shared:
            return f"l{self.file_fnv1a64:016x}"
        return f"m{self.index}"


#: FNV-1a, 64-bit; mirrors src/rt/guest_interp.c sr_module_code_fnv1a64. It lives in the
#: leaf module code_capture so a capture can be named without importing codegen.
fnv1a64 = code_capture.fnv1a64


def c_string(text):
    """A C string literal for arbitrary text (escapes everything non-plain)."""
    out = []
    for ch in text:
        code = ord(ch)
        if ch in ('"', "\\") or code < 0x20 or code > 0x7E or ch == "?":
            out.append(f"\\{code & 0xFF:03o}" if code < 0x100 else "?")
        else:
            out.append(ch)
    return '"' + "".join(out) + '"'


def _ascii_module_comment(name):
    """A readable, ASCII-only label for a generated C comment."""
    return "".join(ch if ch.isascii() and (ch.isalnum() or ch in "._-") else "?"
                   for ch in name)


#: The PSP reference type of each variable-import reference kind (SrVarImportRef.kind).
VAR_REFERENCE_KIND = {"word32": 2, "hi16": 5, "lo16": 6}
NO_NID_IMPORT_STUB = "import stub without NID mapping"


def primary_import_map(elf, label=None):
    """An image's import stubs, {address: (library, NID)}. An image with no import table has none."""
    if elf.reloc is None and elf.sec(".rodata.sceModuleInfo") is None:
        return {}
    try:
        from imports import parse_imports
        return parse_imports(elf)
    except ImportTableError:
        raise
    except Exception as e:
        subject = f" for {label}" if label else ""
        sys.stderr.write(f"warning: import table parse failed{subject}: {e}\n")
        return {}


def import_stub_test(elf, impmap):
    """Whether an address in an image is an import stub. Stripped linked executables may
    reconstruct the loader-owned table as .lib.stub instead of having a named .sceStub.text
    section."""
    stub = elf.sec(".sceStub.text") or elf.sec(".lib.stub")

    def is_stub(a):
        if a in impmap:
            return True
        return stub is not None and stub["addr"] <= a < stub["addr"] + stub["size"]
    return is_stub


def module_stub_ranges(elf, impmap, ranges, name):
    """A guest module's code ranges with its import stubs in them, and the stubs that need an
    entry of their own: a stub is one by the module's import table, whatever its section is
    called (#6071, analyze.import_stub_placement). A stub that can get no body is named here.
    ``ranges`` comes back unchanged for a module whose stubs lie in its named code sections."""
    outside, spans, homeless = import_stub_placement(elf, impmap, ranges)
    name_homeless_stubs(name, impmap, homeless)
    if spans:
        ranges = merge_spans([span for span in ranges if span[0] < span[1]] + spans,
                             drop_empty=True)
    return ranges, outside


def name_homeless_stubs(name, impmap, homeless):
    """One line per import stub that gets no body, by its library and NID."""
    for a, reason in homeless:
        library, nid = impmap[a]
        sys.stderr.write(f"codegen: IMPORT_STUB_WITHOUT_BODY: {name}@0x{a:08x} {library} "
                         f"0x{nid:08x}: {reason}; a call to it stops the game by name\n")


def variable_import_sites(elf):
    """An image's variable imports (tools/imports.py) and the sites the runtime linker
    patches, {address: kind}. An image with no import table imports none."""
    if elf.reloc is None and elf.sec(".rodata.sceModuleInfo") is None:
        return (), {}
    from imports import variable_imports
    found = variable_imports(elf)
    sites = {}
    for imp in found:
        for kind, site in imp.references:
            if sites.setdefault(site, kind) != kind:
                raise ImportTableError(
                    "ANALYZER_IMPORT_TABLE_INVALID",
                    f"variable-import reference site 0x{site:08x} has two reference types")
    return found, sites


def c_library_name(encoded):
    """The C literal of a library name tools/imports.py encoded: its raw guest bytes, the
    form the runtime loader reads an exporter's name in, so the two compare equal."""
    from imports import decode_import_library_name
    return c_string(decode_import_library_name(encoded).decode("latin-1"))


def var_import_table_lines(name, imports):
    """The SrVarImport table ``name`` for ``imports``, with one reference array each."""
    lines = []
    entries = []
    for index, imp in enumerate(imports):
        if imp.references:
            refs = ", ".join(f"{{0x{site:08x}u, {VAR_REFERENCE_KIND[kind]}u}}"
                             for kind, site in imp.references)
            lines.append(f"static const SrVarImportRef {name}_refs_{index}[] = {{ {refs} }};")
            refs_symbol = f"{name}_refs_{index}"
        else:
            refs_symbol = "NULL"
        entries.append(f"    {{ {c_library_name(imp.library)}, 0x{imp.nid:08x}u, {refs_symbol}, "
                       f"{len(imp.references)}u }},")
    lines.append(f"static const SrVarImport {name}[] = {{")
    lines.extend(entries)
    lines.append("};")
    return lines


def word_runs(addresses):
    """The word addresses as merged (start, end) runs of contiguous words, in order."""
    runs = []
    for address in sorted(addresses):
        if runs and runs[-1][1] == address:
            runs[-1][1] = address + 4
        else:
            runs.append([address, address + 4])
    return [(lo, hi) for lo, hi in runs]


def _non_code_disjoint(image, owned, non_code_words):
    """True when no word code generation walked or entered (``owned``: every entry, and the
    body walk of every function it emitted, translated or not) lies in the words the analysis
    withdrew as non-code. Otherwise the two disagree about what is code, a translator bug:
    say so and refuse, since the withdrawn words leave the interpreter's spans and that code
    could not run there."""
    clash = set(owned) & set(non_code_words)
    if clash:
        sys.stderr.write(
            f"codegen: {image}: NON_CODE_TRANSLATED: {len(clash)} words code generation owns "
            f"lie in what the analysis withdrew as non-code (first 0x{min(clash):08x}); "
            "the analysis and the generator disagree about what is code\n")
    return not clash


def _reserved_class(why):
    """The class of analyze.reserved_encoding's reason, its field values left out."""
    return why.split(" 0x")[0] if why.startswith("reserved ") else "branch with a nonzero rt"


def _non_code_summary(image, non_code, non_code_words, spans):
    """The one line an image whose analysis withdrew seeds as non-code gets: how many, the
    words proven non-code (every path from each runs into a reserved word; they leave the
    executable spans), the spans left, and the withdrawals by the class of the lowest reserved
    word each body holds."""
    classes = Counter(_reserved_class(why) for _, why in non_code.values())
    evidence = ", ".join(f"{name} ({count})" for name, count in
                         sorted(classes.items(), key=lambda item: (-item[1], item[0])))
    sys.stderr.write(
        f"codegen: {image}: withdrew {len(non_code)} seeds as non-code, "
        f"{len(non_code_words)} words proven non-code, {len(spans)} executable spans left "
        f"(no relocation evidence; first reserved word: {evidence})\n")


def capture_instruction(pc, word, branch=None, options=None):
    """Check a recorded instruction with the emitter, including delay-slot restrictions."""
    try:
        if branch is not None:
            _delay_slot_word_lines(pc, word, branch, options=options)
        elif is_cond_branch(word):
            cond_expr(word)
        elif not is_control(word):
            normal_line(pc, word, options=options)
    except Unsupported:
        return False
    return True


def translate_runtime_module(index, module_path, profile=None, cfg_gate=False, shared=False,
                             entry_hints=None, data=None, name=None, entries=None,
                             options=None):
    """Translate one runtime-placed module in its own link space.

    Returns a ``RuntimeModuleTranslation``; a module the build cannot translate
    position-independently still gets a descriptor carrying the reason, so the
    runtime names that boundary if, and only if, the game loads the module.
    Analyzer boundaries keep their existing fail-closed exit status (an int).
    ``data`` and ``name`` stand for the file's bytes and name when it has none (a code
    capture); ``entries``, when not None, are the addresses runs called (analyze).
    """
    options = _options_for_call(options)
    global ADDRESS_SPACE
    import prx_reloc_model
    if data is None:
        with open(module_path, "rb") as source:
            data = source.read()
        name = os.path.basename(module_path)
    module_path = module_path or name
    module = RuntimeModuleTranslation(
        index=index, name=name, file_size=len(data),
        file_sha256=hashlib.sha256(data).hexdigest(), file_fnv1a64=fnv1a64(data),
        texts=[], functions=[], spans=[], stubbed=[], shared=shared,
    )
    sys.stderr.write(f"Processing runtime-placed module: {name}\n")
    overlay = is_code_overlay(data)
    fixed_overlay = is_fixed_overlay(data)
    if overlay:
        # The analysis reads a code overlay through its fixed-address ELF image; the
        # descriptor keeps the file's own identity and the bytes that identify it in memory.
        try:
            check_code_overlay(data)
        except ValueError as exc:
            module.unsupported_reason = f"code overlay cannot be translated: {exc}"
            return module
        if not fixed_overlay:
            layout = code_overlay_layout(data)
            module.overlay_check_len = layout.check_bytes
            module.overlay_check_fnv1a64 = fnv1a64(data[:layout.check_bytes])
        try:
            data = code_overlay_elf(data)
        except ValueError as exc:
            module.unsupported_reason = f"code overlay cannot be translated: {exc}"
            return module
    try:
        relocations = prx_reloc_model.model_relocations(data, name)
    except prx_reloc_model.RelocationModelError as exc:
        module.unsupported_reason = f"relocations cannot be translated: {exc}"
        return module
    module.link_low = relocations.load_low
    module.link_high = relocations.load_high
    module.alignment = relocations.alignment
    module.relocatable = relocations.relocatable
    e_type = struct.unpack_from("<H", data, 16)[0]
    if relocations.relocatable and e_type != 0xFFA0:
        module.unsupported_reason = (
            f"ELF type 0x{e_type:x} is not a PSP module (0xffa0) or a fixed-address image")
        return module
    try:
        elf = Elf(data, base=0 if relocations.relocatable else None)
    except ValueError as exc:
        module.unsupported_reason = f"module image cannot be laid out: {exc}"
        return module
    ranges = exec_ranges(elf)
    discovery = {}
    try:
        # A code overlay's entry points are held by the executable (entry_hints). In an image
        # without relocation evidence the analysis withdraws the seeds that run into data
        # (discovery["non_code"]); their addresses stay dispatch boundaries below.
        analyzed, _ = analyze(elf, cfg_gate=cfg_gate,
                              entry_hints=entry_hints if overlay else None,
                              mixed_code_data=fixed_overlay, report=discovery, entries=entries,
                              capture_check=lambda pc, w, branch: capture_instruction(pc, w, branch, options))
    except ImportTableError as exc:
        sys.stderr.write(f"codegen: {format_boundary(exc, module_path)}\n")
        return 1
    try:
        impmap = primary_import_map(elf, label=name)
    except ImportTableError as exc:
        sys.stderr.write(f"codegen: {format_boundary(exc, module_path)}\n")
        return 1
    ranges, table_stubs = module_stub_ranges(elf, impmap, ranges, name)
    spans = span_index(ranges)
    known = {a for a in analyzed if in_ranges(a, spans)}
    non_code = discovery.get("non_code", {})
    non_code_words = discovery.get("non_code_words", frozenset())
    # A withdrawn address stays a boundary (a transfer there dispatches), as the analysis
    # judged every body with it one.
    boundaries = set(non_code) or None
    if non_code:
        module.non_code = tuple((a, *non_code[a]) for a in sorted(non_code))
        module.non_code_spans = tuple(word_runs(non_code_words))
    if cfg_gate:
        report = canonical_cfg_report(elf, ranges=ranges, entries=sorted(known))
        findings = canonical_cfg_gate(report)
        if findings:
            for finding in findings:
                sys.stderr.write(
                    f"CFG_GATE runtime-module {finding['code']}: {finding['message']}\n")
            return 1
    known.update(table_stubs)
    try:
        module.var_imports, var_sites = variable_import_sites(elf)
    except ImportTableError as exc:
        sys.stderr.write(f"codegen: {format_boundary(exc, module_path)}\n")
        return 1
    is_stub = import_stub_test(elf, impmap)

    space = AddressSpace(base_symbol=module.base_symbol, prefix=module.prefix,
                         relocations=relocations, patched=var_sites, run_off=discovery.get("run_off", ()))
    regions = _Regions()
    translated_words = set()
    walked_words = set()  # the body walk of every function, translated or not
    previous_space = ADDRESS_SPACE
    ADDRESS_SPACE = space
    try:
        for a in sorted(known):
            nwords = 0
            if is_stub(a):
                lib_nid = impmap.get(a)
                if lib_nid is not None:
                    text = import_stub_text(a, *lib_nid, options=options)
                else:
                    text = (f"void {space.symbol(a)}(CpuState *s) {{  /* import stub without NID mapping */\n"
                            "    (void)s;\n"
                            f'    sr_unimplemented({G(a)}, "import stub without NID mapping");\n}}')
            else:
                try:
                    # One walk serves the body and its translated-word count.
                    flow = function_flow(elf, a, spans, known, dispatch_boundaries=boundaries,
                                         options=options, regions=regions)
                    _count_words(walked_words, flow[0])
                    text = "\n".join(emit_function(elf, a, spans, known, profile=profile,
                                                   dispatch_boundaries=boundaries,
                                                   flow=flow, options=options))
                    nwords = len(head_run_words(elf, a, flow[0]))
                    _count_words(translated_words, flow[0])
                except Unsupported as exc:
                    reason = str(exc).replace('"', "'")
                    text = (f"void {space.symbol(a)}(CpuState *s) {{  /* untranslatable: {reason} */\n"
                            "    (void)s;  /* a stub never reads the state; keeps -Werror builds clean */\n"
                            f'    sr_unimplemented({G(a)}, "{reason}");\n}}')
                    module.stubbed.append((a, reason))
                    sys.stderr.write(f"skip {name}@0x{a:08x}: {exc}\n")
            module.texts.append(ModuleText(text))
            module.functions.append((a, nwords))
            if STATE_RESUME_MARK in text:
                module.resumable.append(a)
    finally:
        ADDRESS_SPACE = previous_space
    if non_code_words and not _non_code_disjoint(name, walked_words | known, non_code_words):
        return 1
    module.spans = sorted(set((lo, hi) for lo, hi in ranges if hi > lo))
    if non_code_words:
        module.spans = spans_without(module.spans, non_code_words)
    if fixed_overlay:
        # Its file mixes code and data in one segment, so no leading run of bytes is code
        # only. The identity is every word a translation was emitted for, in address order,
        # so no translated body can run over words that differ from the file. Interpreter
        # authority is the analysed code alone (the traced words, the stubbed functions'
        # included, and the translated ones): a jump into the data is a named miss.
        module.overlay_check_spans = tuple(word_runs(translated_words))
        words = b"".join(elf.read_at_vaddr(lo, hi - lo) for lo, hi in module.overlay_check_spans)
        module.overlay_check_len = len(words)
        module.overlay_check_fnv1a64 = fnv1a64(words)
        code = {a for a in set(discovery.get("covered", ())) | translated_words | known
                if in_ranges(a, ranges) and a not in non_code_words}
        module.spans = word_runs(code)
        # An address its traced code materializes but never calls or jumps to may be data
        # (analyze._seed_materialized_code): it has no executable authority and is not part
        # of the identity, so a call to it is a named miss. Name each one here.
        module.code_candidates = tuple(sorted(
            a for a in discovery.get("code_candidates", ()) if not in_ranges(a, module.spans)))
        for a in module.code_candidates:
            sys.stderr.write(f"codegen: {name}@0x{a:08x}: materialized address with no "
                             "evidence it is code; outside the spans\n")
        if not words:
            module.unsupported_reason = "code overlay has no translated code to identify it"
    if non_code:
        _non_code_summary(name, non_code, non_code_words, module.spans)
    module_stubbed = {a for a, _ in module.stubbed}
    module.coverage = static_coverage(
        elf, ranges, known,
        translated={a for a, _ in module.functions} - module_stubbed,
        interpreted=module_stubbed)
    return module


def translate_code_capture(index, image, profile=None, cfg_gate=False, options=None):
    """Translate code a game installed at run time (#1933) from the captures of it.

    ``image`` is a ``code_capture.CaptureImage``: a window of guest memory and the addresses
    runs called in it. It translates as an ELF type 0xFFA8 overlay at the window's address,
    seeded from those addresses and proven entries in its slot. Its identity is the words its
    code holds and nothing else in the window.

    Its executable authority is exactly that identity: a bound translation lets the
    interpreter run only words the runtime checked are the captured ones. Words the analysis
    traced but did not translate (an untranslatable function, and whatever its trace ran
    into) are neither identity nor authority, and nor is a function that has no translated
    word. Its range is the extent of the identity, so a capture of other code nearby can be
    bound beside it, and a call to anything outside the identity stops as target-not-executable
    (outside the range, with a capture of its own). A target the translation does not give a
    body is named here."""
    options = _options_for_call(options)
    module = translate_runtime_module(index, None, profile=profile, cfg_gate=cfg_gate,
                                      data=code_capture.image_overlay_elf(image),
                                      name=image.name, entries=image.targets,
                                      entry_hints=image.calls, options=options)
    if isinstance(module, int):
        return module
    module.is_capture = True
    identity = [tuple(span) for span in module.overlay_check_spans]
    kept = [(fn, text) for fn, text in zip(module.functions, module.texts, strict=True)
            if in_ranges(fn[0], identity)]
    # A translated body may name a known function whose body stopped at an unsupported
    # instruction: a direct call `mN_<addr>(s)`, or a tail transfer that passes the symbol
    # as a value (`sr_tail_record(s, ..., mN_<addr>, ...)`). Keep that zero-word named stop
    # stub in the C unit, even though its guest words are outside the capture identity and
    # spans. The symbol is matched as a whole identifier, whatever follows it.
    stubbed = {address for address, _reason in module.stubbed}
    symbol = re.compile(rf"\b{re.escape(module.prefix)}_([0-9a-f]{{8}})\b")
    referenced_stubs = stubbed & {
        int(digits, 16) for _fn, text in kept for digits in symbol.findall(str(text))
    }
    kept.extend((fn, text) for fn, text in zip(module.functions, module.texts, strict=True)
                if fn[0] in referenced_stubs)
    kept.sort(key=lambda item: item[0][0])
    module.functions = [fn for fn, _ in kept]
    module.texts = [text for _, text in kept]
    module.spans = identity
    if module.unsupported_reason is None and identity:
        module.link_low, module.link_high = identity[0][0], identity[-1][1]
    bodies = {a for a, _ in module.functions}
    for target in sorted(image.targets - bodies):
        sys.stderr.write(f"codegen: {image.name}: captured target 0x{target:08x} has no "
                         "translation; a call to it stops as target-not-executable\n")
    return module


# The PSP kernel's module record for the main module (sceKernelQueryModuleInfo and the
# module-start thread). uOFW (MIT) is the contract: src/kd/loadcore/loadelf.c
# (sceKernelProbeExecutableObject, CheckElfSection, CheckElfSectionPRX, the PT_LOAD
# segment table), src/kd/loadcore/module.c (the SceModule fields copied from
# SceModuleInfo) and src/kd/modulemgr/modulemgr.c (_ProcessModuleExportEnt reads the
# first SCE_LIB_IS_SYSLIB export table, and module_start_thread_parameter there).
MODULE_RECORD_MAX_SEGMENTS = 4             # SCE_KERNEL_MAX_MODULE_SEGMENT
MODULE_RECORD_NAME_BYTES = 27              # SCE_MODULE_NAME_LEN
MODULE_START_THREAD_PARAMETER_NID = 0x0F7C276C
SCE_LIB_IS_SYSLIB = 0x8000
ELF_ET_SCE_PRX = 0xFFA0
ELF_SHT_PROGBITS = 1
ELF_SHT_NOBITS = 8
ELF_SHF_WRITE, ELF_SHF_ALLOC, ELF_SHF_EXECINSTR = 0x1, 0x2, 0x4


class MainModuleRecordError(ValueError):
    """The main module has a SceModuleInfo, but the kernel record cannot be derived."""


def main_module_record(elf):
    """The PSP kernel's record of the main module, or None when it has no SceModuleInfo.

    Every field is read from the ELF the way the loader reads it (see the constants
    above): the PT_LOAD segments (address and memory size, at most four), the entry,
    the SceModuleInfo attribute, version, name and gp, the text/data/bss sizes (section
    headers for a PRX that has them, program headers otherwise), and the syslib's
    module_start_thread_parameter when the module declares one. Addresses are in the
    image's final (relocated) address space. Raises MainModuleRecordError for a record
    the loader would refuse; nothing is guessed.
    """
    from elf_bounds import validate_elf32_envelope

    info_section = elf.sec(".rodata.sceModuleInfo")
    if info_section is None:
        return None
    raw = elf.read_at_vaddr(info_section["addr"], 52)
    if raw is None or len(raw) != 52:
        raise MainModuleRecordError("SceModuleInfo is not readable at its address")
    attribute = struct.unpack_from("<H", raw, 0)[0]
    version = (raw[2], raw[3])
    name = raw[4:4 + MODULE_RECORD_NAME_BYTES].split(b"\0", 1)[0]
    gp, ent_top, ent_end = struct.unpack_from("<3I", raw, 32)

    loads = [s for s in elf.segments if s["type"] == 1]
    if not loads:
        raise MainModuleRecordError("no PT_LOAD segment")
    if len(loads) > MODULE_RECORD_MAX_SEGMENTS:
        raise MainModuleRecordError(
            f"{len(loads)} PT_LOAD segments; the kernel holds {MODULE_RECORD_MAX_SEGMENTS}")

    envelope = validate_elf32_envelope(elf.data, "<main module>")
    e_type = struct.unpack_from("<H", elf.data, 16)[0]
    text_size = data_size = bss_size = 0
    if e_type == ELF_ET_SCE_PRX and envelope["shoff"] > 0:
        if not envelope["shdrs"]:
            raise MainModuleRecordError("PRX section table is empty")
        for sh in envelope["shdrs"]:
            if sh["typ"] == ELF_SHT_PROGBITS:
                if sh["flags"] in (ELF_SHF_EXECINSTR | ELF_SHF_ALLOC, ELF_SHF_ALLOC):
                    text_size += sh["size"]
                elif sh["flags"] == ELF_SHF_WRITE | ELF_SHF_ALLOC:
                    data_size += sh["size"]
            elif sh["typ"] == ELF_SHT_NOBITS and sh["flags"] == ELF_SHF_WRITE | ELF_SHF_ALLOC:
                bss_size += sh["size"]
    else:
        for seg in loads:
            if seg["flags"] & 1:
                text_size += seg["filesz"]
            else:
                data_size += seg["filesz"]
            if seg["filesz"] < seg["memsz"]:
                bss_size += seg["memsz"] - seg["filesz"]
    if max(text_size, data_size, bss_size) > 0xFFFFFFFF:
        raise MainModuleRecordError("text/data/bss size exceeds 32 bits")

    base = getattr(elf, "base", 0) or 0

    def rebase(value):
        # The same convention imports.py applies to the stub table of a relocated image.
        return value + base if value and base and value < base else value

    start_param = None
    ent, ent_end = rebase(ent_top), rebase(ent_end)
    while ent < ent_end:
        entry = elf.read_at_vaddr(ent, 16)
        if entry is None or len(entry) != 16:
            raise MainModuleRecordError(f"export entry at 0x{ent:08x} is not readable")
        lib_attr, words, nvars, nfuncs, table = struct.unpack_from("<xxxxxxHBBHI", entry)
        if words == 0:
            raise MainModuleRecordError(f"export entry at 0x{ent:08x} has length 0")
        if lib_attr & SCE_LIB_IS_SYSLIB:
            table = rebase(table)
            cells = elf.read_at_vaddr(table, 8 * (nfuncs + nvars))
            if cells is None or len(cells) != 8 * (nfuncs + nvars):
                raise MainModuleRecordError(f"syslib export table at 0x{table:08x} is not readable")
            words_ = struct.unpack(f"<{2 * (nfuncs + nvars)}I", cells)
            for i in range(nvars):
                if words_[nfuncs + i] != MODULE_START_THREAD_PARAMETER_NID:
                    continue
                where = rebase(words_[2 * nfuncs + nvars + i])
                body = elf.read_at_vaddr(where, 16)
                if body is None or len(body) != 16:
                    raise MainModuleRecordError(
                        f"module_start_thread_parameter at 0x{where:08x} is not readable")
                _count, priority, stack_size, thread_attr = struct.unpack("<4I", body)
                start_param = (priority, stack_size, thread_attr)
            break                               # the module manager reads the first syslib only
        ent += 4 * words

    return {
        "segments": [(s["vaddr"], s["memsz"]) for s in loads],
        "entry": elf.entry & 0xFFFFFFFF,
        "gp": gp,
        "text_addr": loads[0]["vaddr"],
        "text_size": text_size,
        "data_size": data_size,
        "bss_size": bss_size,
        "attribute": attribute,
        "version": version,
        "name": name,
        "start_thread": start_param,
    }


def main_module_record_lines(record):
    """The generated C definition of one main-module record (SrMainModuleRecord)."""
    segments = record["segments"] + [(0, 0)] * (MODULE_RECORD_MAX_SEGMENTS - len(record["segments"]))
    name = record["name"].ljust(MODULE_RECORD_NAME_BYTES, b"\0")
    start = record["start_thread"]
    return [
        "/* The kernel's record of this main module: PT_LOAD segments, entry, gp, text/data/bss "
        "sizes and the SceModuleInfo attribute, version and name; then the module_start thread "
        "parameter it declares, if any. */",
        "static const SrMainModuleRecord sr_main_module_record = {",
        f"    {len(record['segments'])}u,",
        "    {" + ", ".join(f"0x{a:08x}u" for a, _ in segments) + "},",
        "    {" + ", ".join(f"0x{s:08x}u" for _, s in segments) + "},",
        f"    0x{record['entry']:08x}u, 0x{record['gp']:08x}u, 0x{record['text_addr']:08x}u,",
        f"    0x{record['text_size']:08x}u, 0x{record['data_size']:08x}u, "
        f"0x{record['bss_size']:08x}u,",
        f"    0x{record['attribute']:04x}u, {{0x{record['version'][0]:02x}u, "
        f"0x{record['version'][1]:02x}u}},",
        "    {" + ", ".join(f"0x{b:02x}u" for b in name) + "},",
        (f"    1u, 0x{start[0]:08x}u, 0x{start[1]:08x}u, 0x{start[2]:08x}u"
         if start is not None else "    0u, 0u, 0u, 0u"),
        "};",
    ]


COVERAGE_TOTAL_FIELDS = (
    "executable_words", "owned_words", "unowned_words", "translated_words",
    "interpreter_words", "other_owned_words", "functions", "functions_translated",
    "functions_interpreter", "jump_table_candidates", "unresolved_indirect_edges",
)


def translate_captures(images, first_index=0, **kwargs):
    """A title build and Learn from play use the same translations and grouping."""
    pairs = []
    for image in images:
        module = translate_code_capture(first_index + len(pairs), image, **kwargs)
        if isinstance(module, int):
            return module
        if not image.slot or not module.spans:
            pairs.append((image, module))
            continue
        for i, (previous, old) in enumerate(pairs):
            if previous.slot != image.slot or not old.spans:
                continue
            spans = merge_spans(old.spans + module.spans, drop_empty=True)
            joined = code_capture.join_code(previous, image, spans)
            if joined is None:
                continue
            # A table can change. Keep the entries each snapshot proved, and
            # check that the join translates exactly their code.
            functions = set(old.functions + module.functions)
            joined.calls.update(a for a, length in functions if length)
            combined = translate_code_capture(old.index, joined, **kwargs)
            if isinstance(combined, int):
                return combined
            if combined.spans == spans and set(combined.functions) == functions:
                pairs[i] = joined, combined
                break
        else:
            pairs.append((image, module))
    # Only the runtime knows which images are resident. It checks coverage before replacing one.
    partial = []
    for image, module in pairs:
        for part in code_capture.partial_images(image, module.spans):
            alone = translate_code_capture(first_index + len(pairs) + len(partial), part, **kwargs)
            if isinstance(alone, int):
                return alone
            identity = alone.spans, alone.overlay_check_fnv1a64
            if alone.spans and all(identity != (m.spans, m.overlay_check_fnv1a64) for _, m in partial):
                partial.append((part, alone))
    return pairs + partial


def capture_outcomes(image, module):
    """Count each target once per image. A stop stub is not a translation."""
    bodies = {a for a, _ in module.functions} - {a for a, _ in module.stubbed}
    return {target: "applied" if target in bodies and not module.unsupported_reason
            else "no-translation" for target in image.targets}


def discovery_counts(outcomes):
    applied = outcomes.count("applied")
    known = outcomes.count("known")
    return {"applied": applied, "known": known, "ignored": len(outcomes) - applied - known}


def write_coverage_report(path, images, module_translations, miss_seed_outcome=None,
                          captures=None):
    """Write what this run translated, per image and in total (``<game>_recomp_coverage.json``).

    The numbers come from analyze.static_coverage over the same entries and executable
    spans code emission used; ``translated_share`` is translated words over owned words.
    A runtime module that could not be translated at all is listed with its reason.
    """
    import json
    rows = list(images)
    for module in module_translations:
        if module.coverage is not None:
            rows.append({"image": module.name, "runtime_module": True, **module.coverage})
        else:
            rows.append({"image": module.name, "runtime_module": True,
                         "unsupported_reason": module.unsupported_reason})
    total = {field: sum(row.get(field, 0) for row in rows) for field in COVERAGE_TOTAL_FIELDS}
    owned = total["owned_words"]
    total["translated_share"] = round(total["translated_words"] / owned, 6) if owned else None
    report = {"schema_version": 1, "total": total, "images": rows}
    if captures:
        total["code_captures"] = discovery_counts(captures)
    if miss_seed_outcome is not None:
        total["miss_seeds"] = discovery_counts(list(miss_seed_outcome.values()))
        # Present only for a build given --miss-seeds, so a default report is unchanged.
        report["miss_seeds"] = {f"0x{address:08x}": status
                                for address, status in sorted(miss_seed_outcome.items())}
    with open(path, "w", encoding="ascii", newline="\n") as output:
        output.write(json.dumps(report, indent=2, sort_keys=True) + "\n")
    print("CODEGEN_COVERAGE " + " ".join(
        f"{field}={total[field]}" for field in
        ("owned_words", "unowned_words", "translated_words", "interpreter_words",
         "functions", "functions_interpreter"))
          + f" translated_share={total['translated_share']}")


#: A shared module's translation units (tools/title_codegen_plan.py SHARED_LIBRARY_SOURCE_RE):
#: ``nk_lib_<fnv1a64>.c``, or ``nk_lib_<fnv1a64>_<n>.c`` when the module needs several.
SHARED_LIBRARY_SOURCE_RE = re.compile(r"nk_lib_[0-9a-f]{16}(?:_[0-9]+)?\.c")

# A shared module's bodies are cut into units as the game's own are, so no system library is
# one unbounded translation unit (#1730: one was 1.96 GB of C, and its cc1 passed 18 GB). The
# budget is the library's own, not the build's --target-chunk-bytes / --funcs-per-chunk: those
# differ between build routes, and every game carrying the module must write the same files
# (#1306).
LIBRARY_UNIT_TARGET_BYTES = 4_000_000
LIBRARY_UNIT_MAX_FUNCS = 2000


#: A generated C body larger than this compiles alone, in a unit of its own, at
#: BODY_FALLBACK_OPT rather than the build's RECOMP_OPT (#1730). A unit is otherwise bounded
#: by its byte budget; only a single body can exceed it. gcc's memory grows with that body at
#: every level (about 170 bytes per byte of C, linear up to the 4 MB budget), so the level
#: bounds its time, not its memory: the package build budgets that unit's memory from its
#: size (tools/title_codegen_plan.py compile_job_bytes). -O0 keeps such a body where every
#: package compiled it before. The Makefile reads the level per object from
#: <game>_recomp_opt.mk, and the package build copies its rows to the build report.
#: Constants, so the generated files never depend on the machine that wrote them.
BODY_FALLBACK_BYTES = 4_000_000
BODY_FALLBACK_OPT = "-O0"


def _body_weight(text):
    """Bytes of C a body costs its unit; an LLVM body weighs what its C body would."""
    return getattr(text, "chunk_bytes", len(text))


def partition_units(texts, target_bytes, max_funcs):
    """Cut bodies into translation units, keeping their order.

    A unit closes before the body that would take it past ``target_bytes`` of C or past
    ``max_funcs`` bodies; a body larger than the budget is a unit of its own, and so is a
    body over BODY_FALLBACK_BYTES whatever the budget. A ``target_bytes`` of 0 cuts by
    count only. An LLVM body weighs what its C body would (``chunk_bytes``), so units
    fall where the C backend cuts them.
    """
    units, cur, cur_bytes = [], [], 0
    for text in texts:
        weight = _body_weight(text)
        alone = weight > BODY_FALLBACK_BYTES
        if cur and (alone or (target_bytes > 0 and cur_bytes + weight > target_bytes)
                    or len(cur) >= max_funcs):
            units.append(cur)
            cur, cur_bytes = [], 0
        cur.append(text)
        cur_bytes += weight
        if alone:
            units.append(cur)
            cur, cur_bytes = [], 0
    if cur:
        units.append(cur)
    return units


#: The definition line of a generated body, as every emitter writes it: a guest function
#: (``f_``/``r_``, or a runtime module's ``m<k>_``/``l<hash>_``), or a stack-census body.
_UNIT_DEFINITION_RE = re.compile(
    r"(?:void (\w+)|static void _sr_stack_census_body_\w+)\(CpuState \*s\) \{(?:  /\*.*\*/)?")
#: What an LLVM body leaves in its C unit: the declaration of the symbol its .ll defines.
_UNIT_LLVM_DECLARATION_RE = re.compile(
    r"void (\w+)\(CpuState \*s\);  /\* body in LLVM IR \(#330\) \*/")
#: The lines of a body that start in column 0; every other line of a body is indented.
_UNIT_COLUMN_0_RE = re.compile(r"(?m)^[^ \n].*$")


def unit_body_symbols(stem, text):
    """The symbols ``text``, one emitted body text, defines at the top level of unit ``stem``.

    A unit is cut between body texts, so what stands outside a body must be known: a body
    definition, its closing brace, an LLVM body's declaration and blank lines. Inside a body
    only its closing brace and an ``#ifdef SR_VERIFY`` pair start in column 0. Anything else is
    refused by name (#4967): a new kind of construct is added here on purpose, with a thought
    for where a unit may be cut, never passed through.
    """
    def refuse(at):
        line = text[text.rfind("\n", 0, at) + 1:].split("\n", 1)[0]
        raise _Refusal(1, f"codegen: GENERATED_UNIT_UNKNOWN_CONSTRUCT: {stem}: a top-level "
                          f"construct the unit writer does not know: {ascii(line[:120])}\n")

    symbols = []
    in_body = in_directive = False
    end = 0  # the end of the last top-level construct
    for match in _UNIT_COLUMN_0_RE.finditer(text):
        line = match.group(0)
        if in_body:
            if line == "}" and not in_directive:
                in_body, end = False, match.end()
            elif line == ("#endif" if in_directive else "#ifdef SR_VERIFY"):
                in_directive = not in_directive
            else:
                refuse(match.start())
            continue
        between = text[end:match.start()]
        if between.strip():
            refuse(end + len(between) - len(between.lstrip()))
        definition = _UNIT_DEFINITION_RE.fullmatch(line)
        if definition is not None:
            in_body = True
        elif isinstance(text, codegen_llvm.LLVMBody):
            definition = _UNIT_LLVM_DECLARATION_RE.fullmatch(line)
        if definition is None:
            refuse(match.start())
        end = match.end()
        symbol = definition.group(1)
        # A census body is reached only through its wrapper, which has the entry's symbol.
        if symbol is not None and not symbol.startswith("_sr_stack_census_body_"):
            symbols.append(symbol)
    rest = text[end:]
    if in_body or rest.strip():
        refuse(len(text) - 1 if in_body else end + len(rest) - len(rest.lstrip()))
    return symbols


def check_unit_bodies(named_units, expected):
    """Refuse units that do not hold each body of ``expected`` exactly once (#4967).

    ``named_units`` is ``(stem, body texts)`` for each unit about to be written; ``expected``
    names the bodies the translation emitted, from its own list of entries rather than from
    the text, so a body lost or repeated between the two is named here and not by the linker.
    Returns the number of bodies.
    """
    unit_of = {}
    for stem, texts in named_units:
        for text in texts:
            for symbol in unit_body_symbols(stem, text):
                if symbol in unit_of:
                    raise _Refusal(1, f"codegen: GENERATED_UNIT_BODY_REPEATED: {symbol} is in "
                                      f"{unit_of[symbol]} and in {stem}\n")
                unit_of[symbol] = stem
    expected = set(expected)
    for name, symbols in (("GENERATED_UNIT_BODY_MISSING: in no unit", expected - set(unit_of)),
                          ("GENERATED_UNIT_BODY_UNKNOWN: in a unit but never emitted",
                           set(unit_of) - expected)):
        if symbols:
            shown = ", ".join(sorted(symbols)[:8])
            raise _Refusal(1, f"codegen: {name}: {len(symbols)} ({shown})\n")
    return len(unit_of)


def fallback_unit_row(stem, unit, renames=None):
    """``(object stem, body symbol, bytes)`` when ``unit`` compiles at BODY_FALLBACK_OPT.

    The symbol is the one the written unit defines (``renames``: symbol_map_renames).
    """
    if len(unit) != 1 or isinstance(unit[0], codegen_llvm.LLVMBody):
        return None
    weight = _body_weight(unit[0])
    if weight <= BODY_FALLBACK_BYTES:
        return None
    match = re.search(r"(?m)^void (\w+)\(CpuState \*s\) \{", unit[0])
    if match is None:
        raise AssertionError(f"{stem}: an oversized unit with no body definition")
    return stem, (renames or {}).get(match.group(1), match.group(1)), weight


def write_unit_opt_makefile(path, rows):
    """``<game>_recomp_opt.mk``: the units that compile at BODY_FALLBACK_OPT, always written.

    Each ``# unit`` comment names the body; tools/title_codegen_plan.py reads them for the
    build report. An empty file means every unit compiles at the build's level.
    """
    lines = [
        "# Generated by tools/codegen.py. Do not edit by hand.",
        f"# Units holding one generated body over {BODY_FALLBACK_BYTES} bytes of C compile at",
        f"# {BODY_FALLBACK_OPT}, after RECOMP_FLAGS (#1730).",
    ]
    for stem, symbol, weight in rows:
        lines.append(f"# unit {stem} body {symbol} bytes {weight}")
        lines.append(f"RECOMP_UNIT_OPT_{stem} := {BODY_FALLBACK_OPT}")
    with open(path, "w", encoding="ascii", newline="\n") as f:
        f.write("\n".join(lines) + "\n")


def shared_library_units(module, options=None):
    """``(file name, bodies)`` for each shared unit, named by its bytes and codegen variant."""
    options = _options_for_call(options)
    units = partition_units(module.texts, LIBRARY_UNIT_TARGET_BYTES, LIBRARY_UNIT_MAX_FUNCS)
    unit_hash = module.file_fnv1a64
    variant = (b"\0SR_NULL_PAGE_GUARD=1" if options.null_page_guard else b"") + (
        b"\0state-resume" if options.state_resume else b"")
    if variant:
        unit_hash = fnv1a64(module.file_sha256.encode("ascii") + variant)
    stem = f"nk_lib_{unit_hash:016x}"
    if len(units) == 1:
        return [(f"{stem}.c", units[0])]
    return [(f"{stem}_{n}.c", unit) for n, unit in enumerate(units)]


def shared_library_source_text(module, texts, options=None):
    """One translation unit of a shared module: some of its bodies, with every declaration.

    Nothing in it names the game, so the build of every game carrying this module writes
    the same bytes. The first comment names the module for the build log; comments do
    not reach the compiler.
    """
    options = _options_for_call(options)
    shown = _ascii_module_comment(module.name)
    lines = [
        "/* Generated by tools/codegen.py. Do not edit by hand. */",
        f"/* system library {shown} */",
    ]
    if options.null_page_guard:
        lines.append("#define SR_NULL_PAGE_GUARD 1")
    lines += [
        '#include "recomp.h"',
        "#include <math.h>",
        "#include <string.h>",
        "#include <stdio.h>",
        "",
        "#ifndef SR_CPUSTATE_ABI_VERSION",
        '#error "generated functions require SR_CPUSTATE_ABI_VERSION"',
        f"#elif SR_CPUSTATE_ABI_VERSION != {CPU_STATE_ABI_VERSION}u",
        f'#error "generated functions require CpuState ABI version {CPU_STATE_ABI_VERSION}u"',
        "#endif",
        "",
        f"extern uint32_t {module.base_symbol};",
    ]
    lines.extend(f"void {module.prefix}_{a:08x}(CpuState *s);" for a, _nwords in module.functions)
    lines.append("")
    if options.static_verify:
        lines += [SR_SV_CHECK, ""]
    return "\n".join(lines) + "\n" + "\n\n".join(texts) + "\n"


def _replace_if_changed(staged, path):
    """Move ``staged`` over ``path`` unless ``path`` already holds the same bytes.

    A regeneration rewrites every chunk, and Make rebuilds each chunk object from its source
    and the shared header, so keeping a file whose bytes are unchanged keeps its time and
    recompiles only the units that did change (#3399). Returns whether ``path`` was replaced.
    """
    try:
        with open(path, "rb") as current, open(staged, "rb") as fresh:
            same = current.read() == fresh.read()
    except FileNotFoundError:
        same = False
    if same:
        os.remove(staged)
        return False
    os.replace(staged, path)
    return True


def _write_generated(path, text):
    """Write generated ASCII ``text`` to ``path`` through a staged copy, keeping an identical file."""
    staged = f"{path}.tmp.{os.getpid()}"
    try:
        with open(staged, "w", encoding="ascii", newline="\n") as f:
            f.write(text)
        return _replace_if_changed(staged, path)
    finally:
        if os.path.exists(staged):
            os.remove(staged)


def write_shared_library_sources(out_dir, module_translations, options=None):
    """Write each shared module's translation units and remove ones a previous run left.

    Returns the fallback_unit_row of each unit that compiles at BODY_FALLBACK_OPT.
    """
    options = _options_for_call(options)
    written, fallbacks = set(), []
    for module in module_translations:
        if not module.shared or not module.texts:
            continue
        for name, texts in shared_library_units(module, options=options):
            written.add(name)
            row = fallback_unit_row(name[:-2], texts)
            if row is not None:
                fallbacks.append(row)
            _write_generated(os.path.join(out_dir, name),
                             shared_library_source_text(module, texts, options=options))
    for entry in os.listdir(out_dir):
        stem, suffix = os.path.splitext(entry)
        source = stem + ".c"
        if suffix in (".c", ".o", ".d") and SHARED_LIBRARY_SOURCE_RE.fullmatch(source) and \
                source not in written:
            os.remove(os.path.join(out_dir, entry))
    return fallbacks


def runtime_module_descriptor_lines(module):
    """The generated SrModuleCode for one runtime-placed module."""
    k = module.index
    lines = [f"uint32_t {module.base_symbol};"]
    funcs = spans = "NULL"
    if module.functions:
        funcs = f"sr_m{k}_funcs"
        lines.append(f"static const SrModuleFunc {funcs}[] = {{")
        lines.extend(f"    {{ 0x{a:08x}u, {n}u, {module.prefix}_{a:08x} }},"
                     for a, n in module.functions)
        lines.append("};")
    if module.spans:
        spans = f"sr_m{k}_spans"
        lines.append(f"static const SrModuleSpan {spans}[] = {{")
        lines.extend(f"    {{ 0x{lo:08x}u, 0x{hi:08x}u }}," for lo, hi in module.spans)
        lines.append("};")
    var_imports = "NULL"
    if module.var_imports:
        var_imports = f"sr_m{k}_var_imports"
        lines.extend(var_import_table_lines(var_imports, module.var_imports))
    check_spans = "NULL"
    if module.overlay_check_spans:
        check_spans = f"sr_m{k}_check_spans"
        lines.append(f"static const SrModuleSpan sr_m{k}_check_spans[] = {{")
        lines.extend(f"    {{ 0x{lo:08x}u, 0x{hi:08x}u }},"
                     for lo, hi in module.overlay_check_spans)
        lines.append("};")
    reason = c_string(module.unsupported_reason) if module.unsupported_reason else "NULL"
    records = []
    if module.non_code:
        # Only a module with withdrawals carries the record (and sr_register_all registers it),
        # so every other descriptor is unchanged.
        records.append(f"static const SrModuleSpan sr_m{k}_non_code_spans[] = {{")
        records.extend(f"    {{ 0x{lo:08x}u, 0x{hi:08x}u }}," for lo, hi in module.non_code_spans)
        records += [
            "};",
            f"static const SrModuleNonCode sr_m{k}_non_code = {{",
            f"    &sr_m{k}_code, sr_m{k}_non_code_spans, {len(module.non_code_spans)}u, "
            f"{len(module.non_code)}u, "
            f"{sum(hi - lo for lo, hi in module.non_code_spans) // 4}u,",
            "};",
            "",
        ]
    if module.resumable:
        # Only a --state-resume build has any, so every other descriptor is unchanged.
        records += [
            f"static const uint32_t sr_m{k}_resumable[] = {{",
            *(f"    0x{a:08x}u," for a in module.resumable),
            "};",
            f"static const SrModuleResume sr_m{k}_resume = {{ &sr_m{k}_code, sr_m{k}_resumable, "
            f"{len(module.resumable)}u }};",
            "",
        ]
    lines += [
        f"static const SrModuleCode sr_m{k}_code = {{",
        f"    {c_string(module.name)}, 0x{module.file_size:08x}u, \"{module.file_sha256}\",",
        f"    0x{module.link_low:08x}u, 0x{module.link_high:08x}u, 0x{module.alignment:x}u, "
        f"{1 if module.relocatable else 0}u,",
        f"    {reason}, &{module.base_symbol},",
        f"    {funcs}, {len(module.functions)}u, {spans}, {len(module.spans)}u,",
        f"    0x{module.overlay_check_len:08x}u, 0x{module.overlay_check_fnv1a64:016x}ull,",
        f"    {var_imports}, {len(module.var_imports)}u, "
        f"{check_spans}, {len(module.overlay_check_spans)}u"
        + (", .is_capture = 1u" if module.is_capture else ""),
        "};",
        "",
    ] + records
    return lines


def zero_based_offset0_pointers(data, base, label="<module>"):
    """Relocation sites that take the address of module offset 0 when it lands at address 0.

    #1375: generated code and the interpreter treat a computed jr/jalr target of 0 as a null
    code pointer. That is exact only while no code pointer to guest address 0 can exist. A
    fixed-address PSP image never has code at 0 (user memory starts far above it), and a
    relocatable module placed at a nonzero base has its offset 0 at that base. What remains
    is a relocatable module the build places at base 0: the loader would write 0 for every
    pointer to its offset 0, indistinguishable from null. Every absolute address a
    relocatable module forms passes through a relocation, so its relocation records decide:
    a word32 or hi16 site whose value at this base is 0, or an lo16 site that forms 0 from
    $zero with addiu/ori, takes that address. A jump26 site is a static j/jal and is
    emitted as a direct transfer, never through a register, so it is not one.

    Returns ``(site, kind)`` pairs; raises ``prx_reloc_model.RelocationModelError`` when the
    records cannot be modelled, since the question then has no answer.
    """
    import prx_reloc_model
    if is_code_overlay(data):
        return []  # a code overlay loads only at its own (fixed, nonzero) address
    model = prx_reloc_model.model_relocations(data, label)
    if not model.relocatable or ((base or 0) + model.load_low) & 0xFFFFFFFF:
        return []
    offset0 = model.load_low
    found = []
    for site, record in sorted(model.sites.items()):
        if record.constant != offset0:
            continue
        if record.kind in (prx_reloc_model.KIND_WORD32, prx_reloc_model.KIND_HI16):
            found.append((site, record.kind))
        elif record.kind == prx_reloc_model.KIND_LO16:
            word = None
            for segment in model.segments:
                offset = site - segment.vaddr
                if 0 <= offset and offset + 4 <= len(segment.data):
                    word = struct.unpack_from("<I", segment.data, offset)[0]
                    break
            # addiu/ori rt, $zero, %lo(offset 0): an absolute address with no hi16 half.
            if word is not None and (word >> 26) in (0x09, 0x0D) and ((word >> 21) & 31) == 0:
                found.append((site, record.kind))
    return found


_USAGE = (
    "usage: codegen.py <elf> <out.c> [--base=HEX] [--profile=NAME] "
    "[--funcs-per-chunk=N] [--target-chunk-bytes=N] [--extra-span=LO,HI] "
    "[--extra-elf=ELF@BASE]... [--cfg-report=out.json] [--cfg-gate] "
    "[--stack-census] [--symbol-map=FILE] [--name-imports] [--backend=c|llvm] "
    "[--miss-seeds=FILE] [--code-capture=PATH]... [--code-capture-list=FILE]\n"
    "       codegen.py --env-elf <out.c> [--base=HEX] [...]\n"
)


def _command_line_parser():
    """The ``--option`` half of the command line.

    Positionals (``<elf> <out.c>``) are the arguments that do not start with ``--``; ``main``
    splits them off and they never reach this parser.  Options are spelled ``--name=value`` or
    bare ``--name``.  Values stay strings here: ``main`` validates them in one place so each
    refusal keeps its exact message and exit status.  Abbreviations are off, and an unknown
    ``--option`` is an error (exit status 2, ``_translate``).  ``--help`` is not an
    option: ``_USAGE`` is printed when the positionals are missing.
    """
    parser = argparse.ArgumentParser(
        prog="codegen.py", usage=_USAGE[len("usage: "):].rstrip("\n"),
        add_help=False, allow_abbrev=False,
    )

    def flag(name, help):
        parser.add_argument(name, action="store_true", help=help)

    def value(name, help):
        parser.add_argument(name, default=None, metavar="VALUE", help=help)

    flag("--env-elf", "read the ELF path from the environment; the one positional is <out.c>")
    flag("--env-extra-elfs", "read the extra module list from the environment")
    value("--base", "load address of the primary image, in hex")
    value("--profile", "title profile name (for example hst)")
    value("--funcs-per-chunk", "functions per generated chunk (default 2000)")
    value("--target-chunk-bytes", "cut a chunk near this many bytes of C")
    value("--extra-span", "extra executable span LO,HI of the primary image")
    parser.add_argument("--extra-elf", action="append", default=[], metavar="ELF@BASE",
                        help="another module: ELF@BASE, or ELF@runtime for a runtime-placed one")
    value("--cfg-report", "write the canonical CFG report to this path")
    flag("--cfg-gate", "fail on any CFG ownership finding")
    flag("--stack-census", "run the dynamic stack census (implies --cfg-gate)")
    value("--symbol-map", "guest symbol map naming functions and sites")
    flag("--name-imports", "name each import stub after the function its NID imports")
    value("--backend", "c (default) or llvm")
    value("--miss-seeds", "a dispatch-miss seed list (tools/miss_seeds.py): extra function entries")
    parser.add_argument("--code-capture-list", action="append", default=[], metavar="FILE",
                        help="a UTF-8 list of captures, one full file path per line")
    parser.add_argument("--code-capture", action="append", default=[], metavar="PATH",
                        help="a code capture a run wrote (SR_CODE_CAPTURE), or a folder of them "
                             "(tools/code_capture.py)")
    parser.add_argument("--omit-aot", action="append", default=[], metavar="ADDR[,ADDR...]",
                        help="leave these entries to the dispatcher instead of direct C calls")
    value("--enhancement-package", "enhancement package to apply")
    value("--record-timing-identity", "observe native startup timing for a verified DISC_ID:DISC_VERSION")
    value("--code-hook-package", "a guest_memory_code_hook package applied beside --enhancement-package")
    value("--enhancement-data-root", "the title's extracted files, for package data_files")
    value("--region-split-threshold", "split regions at this many conditional edges, or off")
    flag("--static-verify", "emit the static-verify prediction table")
    flag("--cheat-variant", "mark a package built with a CWCheat code patch")
    flag("--lle-cpu", "LLE CPU mode: SYSCALL/BREAK raise guest exceptions")
    flag("--lle-import-seam", "route import stubs through sr_import_call")
    flag("--stale-detect", "TD-27 stale-code detection")
    flag("--promote-registers", "register promotion")
    flag("--state-resume", "#2172 resume points for direct save states")
    flag("--nan-trap", "SR_NAN_TRAP result checks")
    return parser


class _Refusal(Exception):
    """A run the generator turns down: ``message`` goes to stderr and the process exits with ``status``."""

    def __init__(self, status, message):
        super().__init__(message)
        self.status = status
        self.message = message


@dataclass(frozen=True)
class _CheckedOptions:
    """The command-line values that have a shape, once ``_validated_options`` has accepted them."""
    backend: str
    region_split_threshold_given: bool
    region_split_threshold: object
    funcs_per_chunk: int
    chunk_target_bytes: int
    omit_aot: object


def _validated_options(cli):
    """Check every option value that has a shape (a path, a number, a backend, addresses).

    Each refusal keeps its exact message and exit status 2, in the order the options are checked.
    Nothing is changed here: ``_apply_options`` sets the module options once all are accepted.
    """
    for option, given in (("--enhancement-data-root", cli.enhancement_data_root),
                          ("--enhancement-package", cli.enhancement_package),
                          ("--code-hook-package", cli.code_hook_package),
                          ("--symbol-map", cli.symbol_map),
                          ("--miss-seeds", cli.miss_seeds),
                          ("--cfg-report", cli.cfg_report)):
        if given == "":
            raise _Refusal(2, f"{option} requires a path\n")
    if cli.code_hook_package is not None and cli.enhancement_package is None:
        raise _Refusal(2, "--code-hook-package is applied beside --enhancement-package; a code-hook "
                          "package on its own is the --enhancement-package\n")
    backend = "c"
    if cli.backend is not None:
        # #330: --backend=llvm lowers each function the LLVM backend supports to
        # LLVM IR (<g>_recomp_<n>.ll beside its C chunk) and keeps a C body, with
        # the recorded reason, for every other one. The default is C, unchanged.
        backend = cli.backend
        if backend not in ("c", "llvm"):
            raise _Refusal(2, f"--backend must be c or llvm, not {backend!r}\n")
    if cli.state_resume:
        # #2172: a resume point restores a C body's one frame local. A census wrapper, a
        # promoted register and an LLVM body each hold state a point does not restore.
        # With the LLE CPU every direct call is followed on its line by a flow check, so no
        # call would get a point: refused by name instead of translating a build in which
        # only one-frame threads can be described.
        for option, given in (("--stack-census", cli.stack_census),
                              ("--promote-registers", cli.promote_registers),
                              ("--backend=llvm", backend == "llvm"),
                              ("--lle-cpu", cli.lle_cpu),
                              ("--lle-import-seam", cli.lle_import_seam)):
            if given:
                raise _Refusal(2, f"--state-resume cannot be combined with {option}\n")
    threshold_arg = cli.region_split_threshold
    threshold = None
    if threshold_arg is not None:
        try:
            threshold = None if threshold_arg == "off" else int(threshold_arg, 10)
        except ValueError:
            threshold = -1
        if threshold is not None and threshold < 0:
            raise _Refusal(
                2, f"invalid --region-split-threshold value: --region-split-threshold={threshold_arg}\n")
    funcs_per_chunk = 2000
    if cli.funcs_per_chunk is not None:
        try:
            funcs_per_chunk = int(cli.funcs_per_chunk, 10)
        except ValueError:
            raise _Refusal(
                2, f"invalid --funcs-per-chunk value: --funcs-per-chunk={cli.funcs_per_chunk}\n") from None
        if funcs_per_chunk < 1:
            raise _Refusal(2, "--funcs-per-chunk must be at least 1\n")
    chunk_target_bytes = 0
    if cli.target_chunk_bytes is not None:
        try:
            chunk_target_bytes = int(cli.target_chunk_bytes, 10)
        except ValueError:
            raise _Refusal(
                2, f"invalid --target-chunk-bytes value: --target-chunk-bytes={cli.target_chunk_bytes}\n"
            ) from None
        if chunk_target_bytes < 1:
            raise _Refusal(2, "--target-chunk-bytes must be at least 1\n")
    omit_aot = _OmitAot()
    for occurrence in cli.omit_aot:
        for part in occurrence.split(","):
            part = part.strip()
            if not part:
                continue
            try:
                omit_aot.addrs.add(int(part, 16))
            except ValueError:
                raise _Refusal(2, f"invalid --omit-aot address: --omit-aot={occurrence}\n") from None
    return _CheckedOptions(backend, threshold_arg is not None, threshold, funcs_per_chunk,
                           chunk_target_bytes, omit_aot)


def _extra_images(use_env_extra, cli_extra_specs):
    """``(fixed-base extra ELFs as (path, base), runtime-placed module paths)`` from ``--extra-elf``."""
    try:
        extra_specs = build_profile.resolve_list(
            "GAME_EXTRA_ELFS_ENV", use_env=use_env_extra, cli_values=cli_extra_specs,
            flag="--env-extra-elfs",
        )
    except build_profile.BuildInputError as exc:
        raise _Refusal(2, f"codegen: {exc}\n") from None
    extra_elfs = []  # list of (elf_path, base_addr)
    runtime_modules = []  # module paths placed by the runtime's guest allocator
    runtime_names = set()
    for spec in extra_specs:
        if "@" not in spec:
            raise _Refusal(2, f"invalid extra-elf format (want ELF@BASE or ELF@runtime): {spec}\n")
        extra_path, base_str = spec.rsplit("@", 1)
        if base_str == RUNTIME_PLACEMENT:
            name = os.path.basename(extra_path)
            if not name or name.casefold() in runtime_names:
                raise _Refusal(2, f"runtime-placed module names must be distinct: {spec}\n")
            runtime_names.add(name.casefold())
            runtime_modules.append(extra_path)
            continue
        try:
            extra_elfs.append((extra_path, int(base_str, 16)))
        except ValueError:
            raise _Refusal(2, f"invalid extra-elf base address: {spec}\n") from None
    return extra_elfs, runtime_modules


def _refuse_offset0_pointers(images):
    """Refuse an image whose relocations take the address of module offset 0 (#1375).

    ``images`` is a list of ``(path, base)``; a module placed at base 0 cannot tell such a pointer
    from a null code pointer.
    """
    import prx_reloc_model
    for image_path, image_base in images:
        try:
            with open(image_path, "rb") as source:
                image_data = source.read()
            offset0_sites = zero_based_offset0_pointers(image_data, image_base, image_path)
        except (OSError, prx_reloc_model.RelocationModelError) as exc:
            raise _Refusal(
                2, f"codegen: {image_path}: cannot tell a pointer to module offset 0 from a "
                   f"null code pointer at base 0x{image_base or 0:08x}: {exc}\n") from None
        if offset0_sites:
            listed = ", ".join(f"{kind} at 0x{site:08x}" for site, kind in offset0_sites[:8])
            more = f" and {len(offset0_sites) - 8} more" if len(offset0_sites) > 8 else ""
            raise _Refusal(
                2, f"codegen: {image_path}: relocations take the address of module offset 0 "
                   f"({listed}{more}), which a module placed at base 0 cannot tell from a null "
                   "code pointer; place it at a nonzero base\n")


def _cfg_report_and_gate(elf, analyzed, ranges, extra_spans, cfg_report_path, cfg_gate,
                         miss_seed_outcome=None):
    """The canonical CFG report of the primary image, written when asked, and the opt-in ownership gate.

    Returns the report, or None when neither ``--cfg-report`` nor ``--cfg-gate`` is on.
    """
    if cfg_report_path is None and not cfg_gate:
        return None
    # This opt-in gate audits the primary image. Extra modules have their own
    # analyzer invocation and remain a separate bring-up surface until
    # their ownership roots have an equivalent source-owned contract.
    report_entries, report_ranges = analyzed, ranges
    if not cfg_gate:
        # A report-only run describes gate-mode analysis but must not change
        # the entry set that feeds code emission.
        try:
            report_entries, report_ranges = analyze(
                elf, extra_spans=extra_spans, cfg_gate=True,
                **({"seeds": seeds_in_analysis(miss_seed_outcome)}
                   if miss_seed_outcome is not None else {}))
        except ImportTableError as exc:
            raise _Refusal(1, f"codegen: {format_boundary(exc)}\n") from None
    cfg_report = canonical_cfg_report(elf, ranges=report_ranges, entries=report_entries)
    if cfg_report_path is not None:
        parent = os.path.dirname(cfg_report_path)
        if parent:
            os.makedirs(parent, exist_ok=True)
        with open(cfg_report_path, "w", encoding="ascii", newline="\n") as output:
            output.write(canonical_cfg_json(cfg_report))
        print("wrote CFG report:", cfg_report_path)
    if cfg_gate:
        cfg_findings = canonical_cfg_gate(cfg_report)
        if cfg_findings:
            raise _Refusal(1, "".join(
                f"CFG_GATE {finding['code']}: {finding['message']}\n" for finding in cfg_findings))
        print(
            "CFG_GATE PASS: "
            f"{len(cfg_report['instructions'])} executable words, "
            f"{len(cfg_report['entries'])} entries, "
            f"{len(cfg_report['unowned_executable'])} unowned words recorded"
        )
    return cfg_report


def _refuse_unemitted_enhancement_sites():
    """Fail closed when a verified package site was never rewritten by an emitted statement."""
    if ENHANCEMENT_PKG_META is None:
        return
    missing = sorted(
        site["id"] for addr, site in (*ENHANCEMENT_SITES.items(), *ENHANCEMENT_ACE_SITES.items())
        if addr not in ENHANCEMENT_APPLIED
    )
    if (ENHANCEMENT_UPDATE_BOUNDARY is not None
            and ENHANCEMENT_UPDATE_BOUNDARY not in ENHANCEMENT_APPLIED):
        missing.append("update_boundary")
    if missing:
        # A verified site that no emitted statement rewrites (an unreached address, a
        # stubbed function, a fused fast path) would leave the epoch stamp claiming
        # it: refuse before anything is written.
        raise _Refusal(
            1, "codegen: enhancement package refused (fail-closed): "
               f"{len(missing)} of {len(ENHANCEMENT_SITES) + len(ENHANCEMENT_ACE_SITES)} sites were not emitted: "
               + ", ".join(missing) + "\n")


def _registrable_exec_spans(owned_exec_ranges):
    """The analyzer's exact end-exclusive executable spans, deduplicated, for generated registration."""
    # The analyzer, not mapped-RAM reachability, owns executable-byte authority.
    # Preserve its exact end-exclusive ranges in generated registration. Exact
    # duplicates can arise when an extra module describes the same span; removing
    # those does not widen or merge ownership across a gap.
    exec_spans = sorted(set((lo, hi) for lo, hi in owned_exec_ranges if hi > lo))
    for lo, hi in exec_spans:
        if lo < 0 or hi > 0xffffffff:
            raise _Refusal(
                2, f"codegen: executable span 0x{lo:x},0x{hi:x} cannot be "
                   "represented by the runtime registry\n")
    return exec_spans


def _apply_options(cli, checked, options):
    """Apply the accepted command-line switches to one translation's options object.

    The options are set only once every option has been accepted. Each default (the switch absent)
    reproduces the historical output byte for byte.
    """
    if cli.record_timing_identity is not None:
        disc_id, _, disc_version = cli.record_timing_identity.partition(":")
        if enhancement_package.timing_disc_identity(disc_id, disc_version) is None:
            raise _Refusal(2, "--record-timing-identity expects DISC_ID:DISC_VERSION\n")
        options.timing_run_identity = disc_id, disc_version
    if cli.static_verify:
        options.static_verify = True
    options.cheat_variant = cli.cheat_variant
    if cli.lle_cpu:
        # LLE CPU mode (PR 2): SYSCALL/BREAK raise guest exceptions.
        # Default (absent) preserves the HLE sr_raw_syscall/sr_break path.
        options.lle_cpu = True
    if cli.lle_import_seam:
        # LLE import seam (PR 3): import stubs route through
        # sr_import_call instead of sr_syscall. Default (absent)
        # preserves byte-identical HLE stubs.
        enable_lle_import_seam(options)
    if checked.region_split_threshold_given:
        options.region_split_threshold = checked.region_split_threshold
    if cli.stale_detect:
        # TD-27 stale-code detection: emit the compact translation-time
        # record table and route `cache` through the check hook.
        # Default (absent) preserves byte-identical output.
        options.stale_detect = True
    if cli.promote_registers:
        # #284: keep guest GPRs in C locals inside runs of simple
        # instructions, written back at every boundary. Default (absent)
        # leaves the generated C byte-identical.
        options.promote_registers = True
    if cli.state_resume:
        # #2172: resume points for direct save states. Default (absent) leaves the
        # generated C byte-identical.
        options.state_resume = True
    if cli.nan_trap:
        # SR_NAN_TRAP: follow every FPU/VFPU result write with a check that
        # names the instruction whose result went non-finite from all-finite
        # operands. Default (absent) emits no check statement at all, so the
        # generated C is byte-identical to a pre-trap build.
        options.nan_trap = True


def _package_symbol_map(elf, pkg_validated, pkg_path, symbols, symbol_map_path, data_root,
                        read_words, read_loaded_data, *, explicit_map_digest=None):
    """The validated package, the resolved symbols and any effective external map digest.

    A published package (ENHANCEMENT_CONTRACT.md section 5.1) resolves only through its own
    site map, after its keyed digests match this executable. A private one uses the ELF's own
    function symbols, plus the guest symbol map when the run has one, else the
    ``<package>.symbols.json`` sidecar beside the package.
    """
    from pathlib import Path
    if enhancement_package.is_published_package(pkg_validated):
        resolved, sym_map = enhancement_package.resolve_published_package(
            pkg_validated, executable=elf.data, read_words_fn=read_words,
            read_data_fn=read_loaded_data, data_root=data_root,
        )
        return resolved, sym_map, None
    sym_map = enhancement_package.extract_elf_func_symbols(elf)
    map_digest = None
    if symbol_map_path is not None:
        # The guest symbol map names the package's sites too, in place of the
        # <package>.symbols.json sidecar.
        sym_map.update(site_names_from_symbol_map(symbols))
        map_digest = explicit_map_digest
    else:
        sidecar = Path(pkg_path).with_suffix(".symbols.json")
        if sidecar.is_file():
            sidecar_symbols, map_digest = enhancement_package.load_symbol_map_with_digest(sidecar)
            sym_map.update(sidecar_symbols)
    return pkg_validated, timing_package.package_symbols(pkg_validated, sym_map), map_digest


def _refuse_uncallable_control_sites(sites):
    """Among control transfers, only a jal call site can be rewritten (fail closed)."""
    for addr, site in sites.items():
        stock = site["stock_words"][0]
        if is_control(stock) and not (
            (stock >> 26) == 3 and not is_jal_pc_read(addr, stock) and site["rewrite"]["kind"] in (
                "gate", "clip_x_widen", "gate_phase", "launch_from_rest", "wait_test_first")
        ):
            raise enhancement_package.EnhancementPackageError(
                f"site {site['id']}: only a jal call site can be rewritten among "
                "control transfers (fail-closed refusal)"
            )


def _rewritten_words():
    """{word address: what rewrites it} for every word the enhancement package's statements
    change: each rewritten site word and, for a control transfer, its delay slot (emitted with
    the call), each ace_parts site and its delay slot, and the update_boundary."""
    words: dict[int, str] = {}
    for table in (ENHANCEMENT_SITES, ENHANCEMENT_ACE_SITES):
        for addr, site in table.items():
            words[addr] = f"site {site['id']}"
            if is_control(site["stock_words"][0]):
                words.setdefault(addr + 4, f"the delay slot of site {site['id']}")
    if ENHANCEMENT_UPDATE_BOUNDARY is not None:
        words.setdefault(ENHANCEMENT_UPDATE_BOUNDARY, "the update_boundary")
    return words


def _load_code_hook_package(elf, known, symbols, code_hook_pkg_path, symbol_map_path, read_words,
                            read_loaded_data, enhancement_pkg, data_root=None):
    """Load, verify and resolve the ``--code-hook-package`` and add its sites to ENHANCEMENT_SITES.

    A build carries one enhancement package (``--enhancement-package``) and at most one
    code-hook package beside it (ENHANCEMENT_CONTRACT.md section 9.9). The second package must
    be a ``guest_memory_code_hook`` package for the same title and executable, the first must
    not be one, and no site of the second may touch a word the first rewrites: each is refused
    by name, never merged. Returns the package's header metadata.
    """
    import hashlib
    pkg = enhancement_package.validate_package(enhancement_package.load_package(code_hook_pkg_path))
    file_patches = enhancement_package.is_file_patch_package(pkg)
    if pkg["category"] == "guest_memory_code_hook" and not pkg.get("sites") and not file_patches:
        raise enhancement_package.EnhancementPackageError(
            f"code-hook package {pkg['id']!r} has no sites (fail-closed refusal)")
    if pkg["category"] != "guest_memory_code_hook":
        raise enhancement_package.EnhancementPackageError(
            f"code-hook package {pkg['id']!r}: category {pkg['category']!r} is not "
            "'guest_memory_code_hook' (fail-closed refusal)")
    if enhancement_pkg["category"] == "guest_memory_code_hook":
        raise enhancement_package.EnhancementPackageError(
            f"code-hook package {pkg['id']!r}: the enhancement package {enhancement_pkg['id']!r} "
            "is a code-hook package too, and a build carries at most one (fail-closed refusal)")
    if "ace_parts" in pkg:
        raise enhancement_package.EnhancementPackageError(
            f"Package {pkg['id']} has Ace parts ({', '.join(sorted(pkg['ace_parts']))}). They work only when it is "
            "the main package. Pass it with --enhancement-package, not with --code-hook-package.")
    if pkg["target_title_id"] != enhancement_pkg["target_title_id"]:
        raise enhancement_package.EnhancementPackageError(
            f"code-hook package {pkg['id']!r}: target_title_id {pkg['target_title_id']!r} is not "
            f"the enhancement package's {enhancement_pkg['target_title_id']!r} (fail-closed refusal)")
    pkg, sym_map, _ = _package_symbol_map(elf, pkg, code_hook_pkg_path, symbols, symbol_map_path, None,
                                       read_words, read_loaded_data)
    sites = enhancement_package.verify_and_resolve_sites(
        pkg,
        executable_sha256=hashlib.sha256(elf.data).hexdigest(),
        symbol_to_addr=sym_map,
        read_words_fn=read_words,
        known_functions=sorted(known),
        read_const_fn=enhancement_package.elf_constant_reader(elf),
    )
    _refuse_uncallable_control_sites(sites)
    for site in sites.values():
        # Run-time state is numbered over the enhancement package's sites before these join the
        # table (_number_enhancement_store_sites), so a code-hook site may not carry any.
        rw = site["rewrite"]
        if (rw["kind"] == "launch_from_rest"
                or {"requires", "stock_values", "stock_value_digests", "half_step"} & set(rw)):
            raise enhancement_package.EnhancementPackageError(
                f"code-hook site {site['id']}: transform {site['transform']!r} keeps run-time state, "
                "which a code-hook package beside an enhancement package cannot carry (fail-closed refusal)")
    first_ids = {site["id"] for site in enhancement_pkg.get("sites", ())}
    for part in enhancement_pkg.get("ace_parts", {}).values():
        for list_key in ("sites", "textures"):
            first_ids.update(entry["id"] for entry in part.get(list_key, ()))
    for site in pkg["sites"]:
        if site["id"] in first_ids:
            raise enhancement_package.EnhancementPackageError(
                f"code-hook site {site['id']}: the enhancement package has a site with that id; "
                "site ids are one namespace across both packages (fail-closed refusal)")
    taken = _rewritten_words()
    # A gate_30hz_alt site calls its alternates itself on alternate updates, bypassing the gated
    # function's own call to them: a hook on such a call would act only on the other updates.
    alternates = {alt: f"site {s['id']}" for s in ENHANCEMENT_SITES.values()
                  for alt in s["rewrite"].get("alternates", ())}
    for addr, site in sorted(sites.items()):
        stock = site["stock_words"][0]
        if (stock >> 26) == 3 and jump_target(addr, stock) in alternates:
            raise enhancement_package.EnhancementPackageError(
                f"code-hook site {site['id']} at 0x{addr:08x}: its call to 0x{jump_target(addr, stock):08x} "
                f"is an alternate that {alternates[jump_target(addr, stock)]} of the enhancement package "
                "calls itself on alternate updates, where the hook would not run (fail-closed refusal)")
        if addr in taken:
            raise enhancement_package.EnhancementPackageError(
                f"code-hook site {site['id']}: address 0x{addr:08x} collides with {taken[addr]} of "
                f"the enhancement package (fail-closed refusal)")
        if is_control(site["stock_words"][0]) and addr + 4 in taken:
            raise enhancement_package.EnhancementPackageError(
                f"code-hook site {site['id']} at 0x{addr:08x}: its delay slot 0x{addr + 4:08x} is "
                f"{taken[addr + 4]} of the enhancement package, inside a span it rewrites "
                "(fail-closed refusal)")
    ENHANCEMENT_SITES.update(sites)
    if file_patches:
        _load_file_patches(pkg, data_root)
    return {
        "id": pkg["id"],
        "version": pkg["version"],
        "digest": enhancement_package.compute_package_digest(pkg),
        "sites_count": len(sites),
    }


def _reset_enhancement_tables() -> None:
    """Empty every ``ENHANCEMENT_*`` table, so no package is active.

    A run loads its package into these tables before it translates; ``main`` empties them again
    when the run ends, so a package never stays active for code translated later in the same
    process (an in-process caller of ``main``, then ``emit_function`` and the like).
    """
    global ENHANCEMENT_SITES, ENHANCEMENT_PKG_META, ENHANCEMENT_UPDATE_BOUNDARY, ENHANCEMENT_STORE_KEY
    global ENHANCEMENT_ACE_SITES, ENHANCEMENT_HOOK_META, ENHANCEMENT_SOFT_SHADOW_KEY, ENHANCEMENT_STOCK_INTERVAL
    ENHANCEMENT_SITES = {}
    ENHANCEMENT_ACE_SITES = {}
    ENHANCEMENT_STORE_KEY = None
    ENHANCEMENT_SOFT_SHADOW_KEY = None
    ENHANCEMENT_SOFT_SHADOWS.clear()
    ENHANCEMENT_PKG_META = None
    ENHANCEMENT_HOOK_META = None
    ENHANCEMENT_UPDATE_BOUNDARY = None
    ENHANCEMENT_STOCK_INTERVAL = None
    ENHANCEMENT_APPLIED.clear()
    ENHANCEMENT_DATA_PATCHES.clear()
    ENHANCEMENT_DATA_FILES.clear()
    ENHANCEMENT_FILE_PATCHES.clear()
    ENHANCEMENT_STORE_SITES.clear()
    ENHANCEMENT_PHASE_STEPS.clear()
    ENHANCEMENT_LAUNCH_SITES.clear()


def _load_enhancement_package(elf, known, symbols, enhancement_pkg_path, enhancement_data_root,
                              symbol_map_path, code_hook_pkg_path=None, *, explicit_map_digest=None):
    """Load, verify and resolve the ``--enhancement-package`` into the ``ENHANCEMENT_*`` tables,
    then the ``--code-hook-package`` beside it, if any (``_load_code_hook_package``).

    The tables are reset first, so a run without a package starts empty. A package that fails
    verification refuses the run (fail closed).
    """
    global ENHANCEMENT_SITES, ENHANCEMENT_PKG_META, ENHANCEMENT_UPDATE_BOUNDARY, ENHANCEMENT_STORE_KEY
    global ENHANCEMENT_ACE_SITES, ENHANCEMENT_HOOK_META, ENHANCEMENT_SOFT_SHADOW_KEY, ENHANCEMENT_STOCK_INTERVAL
    _reset_enhancement_tables()
    if enhancement_pkg_path is not None:
        import hashlib
        try:
            pkg_raw = enhancement_package.load_package(enhancement_pkg_path)
            pkg_validated = enhancement_package.validate_package(pkg_raw)
            declaration_digest = enhancement_package.compute_package_digest(pkg_validated)
            declaration_disc_id = pkg_validated.get("disc_id")
            elf_sha256 = hashlib.sha256(elf.data).hexdigest()
            # Instruction words as codegen reads them, and initialised data as the loader
            # places it (enhancement_package.elf_readers).
            _read_words, _read_loaded_data = enhancement_package.elf_readers(elf)
            pkg_validated, sym_map, map_digest = _package_symbol_map(
                elf, pkg_validated, enhancement_pkg_path, symbols, symbol_map_path,
                enhancement_data_root, _read_words, _read_loaded_data,
                explicit_map_digest=explicit_map_digest)

            declared = pkg_validated
            plan = None
            if declared["schema_version"] == timing_package.SCHEMA_VERSION:
                plan = timing_package.resolve_package(
                    declared, executable_sha256=elf_sha256, symbol_to_addr=sym_map,
                    read_words_fn=_read_words, known_functions=sorted(known),
                    imports=timing_package.import_names(primary_import_map(elf)),
                    read_data_fn=_read_loaded_data,
                    read_const_fn=enhancement_package.elf_constant_reader(elf))
                if plan["delegated"]:
                    # A stock interval of 2 whose every site has a version 1 form: from here on the
                    # package is that version 1 declaration, so its code is version 1's.
                    pkg_validated = enhancement_package.validate_package(plan["version_1"])
                    plan = None
            if plan is not None:
                ENHANCEMENT_STOCK_INTERVAL = plan["rate"]
                ENHANCEMENT_SITES = plan["sites"]
            else:
                ENHANCEMENT_SITES = enhancement_package.verify_and_resolve_sites(
                    pkg_validated,
                    executable_sha256=elf_sha256,
                    symbol_to_addr=sym_map,
                    read_words_fn=_read_words,
                    known_functions=sorted(known),
                    read_const_fn=enhancement_package.elf_constant_reader(elf),
                )
            # A value_reference site pins a stock value for other sites and rewrites nothing:
            # it is resolved and checked above, and no statement is emitted for it.
            ENHANCEMENT_SITES = {a: site for a, site in ENHANCEMENT_SITES.items()
                                 if site["rewrite"]["kind"] != "reference"}
            _refuse_uncallable_control_sites(ENHANCEMENT_SITES)
            _check_wait_test_first_targets(elf, ENHANCEMENT_SITES)
            _number_enhancement_store_sites()
            if any(row["digests"] for row in ENHANCEMENT_STORE_SITES):
                ENHANCEMENT_STORE_KEY = enhancement_package.published_digest_key(elf.data)
            boundary = plan["boundary"] if plan is not None else enhancement_package.verify_and_resolve_update_boundary(
                pkg_validated,
                symbol_to_addr=sym_map,
                read_words_fn=_read_words,
                known_functions=sorted(known),
            )
            if boundary is not None:
                if is_control(boundary["stock_word"]):
                    raise enhancement_package.EnhancementPackageError(
                        "update_boundary: a control transfer cannot begin a logic update "
                        "(fail-closed refusal)"
                    )
                if boundary["site_addr"] in ENHANCEMENT_SITES:
                    raise enhancement_package.EnhancementPackageError(
                        "update_boundary: the boundary is also a rewritten site (fail-closed refusal)"
                    )
                ENHANCEMENT_UPDATE_BOUNDARY = boundary["site_addr"]
            # A plan at another rate has refused every Ace part already.
            ENHANCEMENT_ACE_SITES = {} if plan is not None else _verified_ace_part_sites(
                elf, pkg_validated, sym_map, _read_words, known, boundary)
            # Soft-shadow textures are matched at run time, by a digest keyed by this executable.
            for texture in enhancement_package.soft_shadow_textures(pkg_validated):
                ENHANCEMENT_SOFT_SHADOWS.append(
                    (texture["texture_digest"], int(texture["edge_texels"]), texture["id"]))
            if ENHANCEMENT_SOFT_SHADOWS:
                ENHANCEMENT_SOFT_SHADOW_KEY = enhancement_package.published_digest_key(elf.data)

            for patch in plan["data_sites"] if plan is not None else enhancement_package.verify_and_resolve_data_sites(
                pkg_validated, symbol_to_addr=sym_map, read_data_fn=_read_loaded_data,
            ):
                ENHANCEMENT_DATA_PATCHES.append(
                    (G(patch["addr"]), patch["stock"], patch["data"], patch["id"]))
            data_files = pkg_validated.get("data_files", ())
            if enhancement_package.is_file_patch_package(pkg_validated):
                _load_file_patches(pkg_validated, enhancement_data_root)
                data_files = ()
            if data_files and enhancement_data_root is None:
                raise enhancement_package.EnhancementPackageError(
                    "data_files need --enhancement-data-root, the title's extracted files "
                    "(fail-closed refusal)"
                )
            for entry in data_files:
                stock = enhancement_package.find_data_file(entry, enhancement_data_root)
                ENHANCEMENT_DATA_FILES.append((
                    entry["path"], entry["sha256"],
                    timing_package.rescale_binary_file(entry, stock, plan["rate"]) if plan is not None else
                    enhancement_package.transform_data_file(entry, stock), entry["id"]))
            ENHANCEMENT_PKG_META = {
                "id": pkg_validated["id"],
                "version": pkg_validated["version"],
                "epoch": (plan["epoch"] if plan is not None
                          else enhancement_package.AOT_ENHANCEMENT_PACKAGE_EPOCH),
                "digest": enhancement_package.compute_package_digest(declared),
                "declaration_digest": declaration_digest,
                "disc_id": declaration_disc_id,
                "game_version": pkg_validated.get("game_version"),
                "timing": pkg_validated["category"] == "timing_frame_presentation",
                "symbol_map_sha256": map_digest,
                "sites_count": len(ENHANCEMENT_SITES),
                "data_sites_count": len(ENHANCEMENT_DATA_PATCHES),
                "data_files_count": len(ENHANCEMENT_DATA_FILES) + len(ENHANCEMENT_FILE_PATCHES),
            }
            if code_hook_pkg_path is not None:
                ENHANCEMENT_HOOK_META = _load_code_hook_package(
                    elf, known, symbols, code_hook_pkg_path, symbol_map_path, _read_words,
                    _read_loaded_data, pkg_validated, enhancement_data_root)
        except enhancement_package.EnhancementPackageError as exc:
            raise _Refusal(1, f"codegen: enhancement package refused (fail-closed): {exc}\n") from None


def _check_wait_test_first_targets(elf, sites):
    """A vblank_wait_test_first site's jal must reach the primary image's import stub of
    sceDisplayWaitVblankStart: skipping any other call is not what the transform declares
    (contract section 9.2). Refuses the package otherwise."""
    tested = {addr: site for addr, site in sites.items() if site["rewrite"]["kind"] == "wait_test_first"}
    if not tested:
        return
    impmap = primary_import_map(elf)
    for addr, site in sorted(tested.items()):
        stock = site["stock_words"][0]
        if is_jal_pc_read(addr, stock):
            raise enhancement_package.EnhancementPackageError(
                f"site {site['id']}: a jal PC-read site cannot carry a call rewrite (fail-closed refusal)")
        target = jump_target(addr, stock)
        import_ = impmap.get(target)
        if import_ is None or import_[1] != enhancement_package.VBLANK_WAIT_SKIP_NID:
            called = f"import NID 0x{import_[1]:08x}" if import_ is not None else "no import stub"
            raise enhancement_package.EnhancementPackageError(
                f"site {site['id']}: vblank_wait_test_first needs a jal to the "
                f"{enhancement_package.VBLANK_WAIT_SKIP_IMPORT} import stub; its jal reaches "
                f"0x{target:08x}, {called} (fail-closed refusal)")


def _verified_ace_part_sites(elf, pkg_validated, sym_map, read_words, known, boundary):
    """The package's ace_parts sites, verified (contract section 9.8). A vblank_wait_skip site is
    a jal whose target is the primary image's import stub of sceDisplayWaitVblankStart, in a
    function other than the resolved update boundary's; any other target, a word another site
    or the update boundary rewrites, a package with no boundary, or a site in the boundary's
    function by address (whatever name the package gives it) refuses the package. No other
    function is checked (a caller or callee of the boundary's passes; contract 11.3.10).
    ``boundary`` is verify_and_resolve_update_boundary's result."""
    sites = enhancement_package.verify_and_resolve_ace_parts(
        pkg_validated, symbol_to_addr=sym_map, read_words_fn=read_words, known_functions=sorted(known),
    )
    if not sites:
        return {}
    impmap = primary_import_map(elf)
    for addr, site in sites.items():
        where = f"site {site['id']}"
        if addr in ENHANCEMENT_SITES or addr == ENHANCEMENT_UPDATE_BOUNDARY:
            raise enhancement_package.EnhancementPackageError(
                f"{where}: its word is also a 60 Hz site or the update_boundary (fail-closed refusal)")
        if boundary is None:
            raise enhancement_package.EnhancementPackageError(
                f"{where}: an ace_parts.load site needs the package's update_boundary (fail-closed refusal)")
        if site["fn_addr"] == boundary["fn_addr"]:
            raise enhancement_package.EnhancementPackageError(
                f"{where}: its function {site['function']!r} resolves to 0x{site['fn_addr']:08x}, the "
                f"update_boundary's function: skipping that wait would run logic updates unpaced "
                f"(fail-closed refusal)")
        if site["rewrite"]["kind"] != "vblank_wait_skip":
            raise enhancement_package.EnhancementPackageError(
                f"{where}: transform {site['rewrite']['kind']!r} has no rewrite (fail-closed refusal)")
        stock = site["stock_words"][0]
        if is_jal_pc_read(addr, stock):
            raise enhancement_package.EnhancementPackageError(
                f"{where}: a jal PC-read site cannot carry a call rewrite (fail-closed refusal)")
        target = jump_target(addr, stock)
        import_ = impmap.get(target)
        if import_ is None or import_[1] != enhancement_package.VBLANK_WAIT_SKIP_NID:
            called = (f"import NID 0x{import_[1]:08x}" if import_ is not None
                      else "no import stub")
            raise enhancement_package.EnhancementPackageError(
                f"{where}: vblank_wait_skip needs a jal to the "
                f"{enhancement_package.VBLANK_WAIT_SKIP_IMPORT} import stub; its jal reaches "
                f"0x{target:08x}, {called} (fail-closed refusal)")
    return sites


def _symbol_names(symbol_map_path, name_imports, symbols, import_nids, emitted, resume_owners, func_texts):
    """``(renames, symbol_table)`` from ``--symbol-map`` and ``--name-imports``; both empty without them."""
    # Names from --symbol-map and --name-imports are applied as each file is
    # written, after the partition, so they change symbol spellings and nothing
    # else. A map's name for an address wins over the stub's NID name.
    renames = {}
    symbol_table = []
    if symbol_map_path is not None or name_imports:
        names = import_stub_names(import_nids) if name_imports else {}
        named_imports = sum(1 for a in names if a not in symbols)
        names.update(symbols)
        renames = symbol_map_renames(names, emitted, resume_owners)
        collisions = symbol_map_collisions(renames, func_texts)
        if collisions:
            raise _Refusal(2, "codegen: symbol map: a name would spell a generator-owned symbol: "
                           + ", ".join(collisions) + "\n")
        emitted_set = set(emitted)
        emitted_sorted = sorted(emitted_set)

        def holds_an_entry(a, size):
            i = bisect.bisect_left(emitted_sorted, a)
            return i < len(emitted_sorted) and emitted_sorted[i] - a < size

        # The runtime names an address inside a function from this table, so a
        # function whose own start is not an entry is in it when an entry is inside.
        symbol_table = sorted(
            (a, name, size) for a, (name, size) in names.items()
            if a in emitted_set or (size and holds_an_entry(a, size)))
        if symbol_map_path is not None:
            renamed = [int(symbol[2:], 16) for symbol in renames]
            named_resumes = sum(1 for a in renamed
                                if a in resume_owners and resume_owners[a] in names)
            inside = sum(1 for a in renamed if a not in names
                         and not (a in resume_owners and resume_owners[a] in names))
            sys.stderr.write(
                f"symbol map: {sum(1 for a in symbols if a in emitted_set)} of {len(symbols)} "
                f"function name(s) name an emitted entry; {named_resumes} resume bodies take "
                f"their owner's name; {inside} entries inside a named function take its name\n")
        if name_imports:
            sys.stderr.write(
                f"import names: {named_imports} of {len(import_nids)} import stubs named "
                "from the NID corpus\n")
    return renames, symbol_table


# The generated image is compiled with only the build directory and src/rt on its include
# path (mk/pipeline.mk), so it declares the src/core diagnostic itself rather than including
# nk_shared_helpers.h. The declaration must stay identical to the one in that header.
TIMING_RUN_OBSERVED_PROTOTYPE = (
    "void nk_shared_timing_run_observed(bool timing, const char *disc_id, const char *disc_version,\n"
    "                                   const char *executable_sha256, const char *declaration_id,\n"
    "                                   const char *declaration_sha256, const char *symbol_map_sha256);"
)


def _timing_run_observation(elf, identity):
    """Emit only observations tied to the verified primary image's startup."""
    if identity is None:
        return []
    disc_id, disc_version = identity
    package = ENHANCEMENT_PKG_META
    timing = package is not None and package["timing"]
    if timing and (package["game_version"] != disc_version
                   or package["disc_id"] not in (None, disc_id)):
        # Preserve launch semantics for existing local declarations, but don't
        # report a mismatched declaration as an observed timing identity.
        return []
    declaration_id = package["id"] if timing else "-"
    declaration_digest = package["declaration_digest"] if timing else "-"
    symbols = (package["symbol_map_sha256"] or "-") if timing else "-"
    mode = "nk_enhancement_on()" if timing else "0"
    facts = (disc_id, disc_version, hashlib.sha256(elf.data).hexdigest(),
             declaration_id, declaration_digest, symbols)
    return [f"    nk_shared_timing_run_observed({mode}, {', '.join(c_string(value) for value in facts)});"]


def _registration_lines(elf, ranges, known, base_name, num_files, emitted, resume_owners, dispatch_boundaries,
                        *, stack_census, module_translations, symbol_table, module_record, main_var_imports,
                        main_var_exports, main_func_exports, fixed_var_imports, exec_spans, stale_funcs,
                        options=None, precomputed_stale_records=None):
    """The lines of the main generated file: the registration of every chunk, module and span."""
    options = _options_for_call(options)
    # Main recomp.c
    main_out = [
        "/* Generated by tools/codegen.py. Do not edit by hand. */",
        f'#include "{os.path.basename(base_name)}_funcs.h"',
        "#include <math.h>",
        "#include <stdlib.h>",
        "#include <string.h>",
        "#include <stdio.h>",
        ""
    ]
    timing_run_observation = _timing_run_observation(elf, options.timing_run_identity)
    if timing_run_observation:
        main_out.extend((TIMING_RUN_OBSERVED_PROTOTYPE, ""))
    if ENHANCEMENT_PKG_META is not None:
        main_out.append(
            f"/* AOT Enhancement Epoch: {ENHANCEMENT_PKG_META['epoch']} "
            f"id={ENHANCEMENT_PKG_META['id']} v={ENHANCEMENT_PKG_META['version']} "
            f"sites={ENHANCEMENT_PKG_META['sites_count']} "
            f"sha256={ENHANCEMENT_PKG_META['digest']} */"
        )
        if ENHANCEMENT_HOOK_META is not None:
            main_out.append(
                f"/* AOT Code-Hook Package: id={ENHANCEMENT_HOOK_META['id']} "
                f"v={ENHANCEMENT_HOOK_META['version']} sites={ENHANCEMENT_HOOK_META['sites_count']} "
                f"sha256={ENHANCEMENT_HOOK_META['digest']} */"
            )
        main_out += [
            "int nk_enhancement_on(void) {",
            "    static int on = -1;",
            "    if (on < 0) {",
            '        const char *v = getenv("SR_EXPERIMENTAL_60HZ");',
            "        on = (v && v[0] == '1' && v[1] == '\\0') ? 1 : 0;",
            "    }",
            "    return on;",
            "}",
            "uint32_t nk_enhancement_updates;",
            *(["uint32_t nk_enhancement_phase;"] if ENHANCEMENT_STOCK_INTERVAL is not None else []),
            "void nk_enhancement_factor_kept(int *reported, const char *site, uint32_t pc, float value) {",
            "    if (*reported) return;",
            "    *reported = 1;",
            '    fprintf(stderr, "ENHANCEMENT_FACTOR_KEPT: site %s at 0x%08x loaded %.9g, outside (0, 1); "',
            '            "it keeps its stock value\\n", site, (unsigned)pc, (double)value);',
            "}",
            "",
        ]
        main_out += _enhancement_phase_lines()
        main_out += _enhancement_launch_lines()
        main_out += _enhancement_store_lines()
        main_out += _enhancement_data_lines()
        main_out += _enhancement_soft_shadow_lines()
        main_out += _enhancement_file_patch_lines()
    census_entries, census_unwrapped = stack_census_partition(emitted, resume_owners)
    if stack_census:
        census_values = census_entries or [0]
        main_out.append(
            "static const uint32_t sr_stack_census_expected_entries[] = {"
            + ", ".join(f"0x{addr:08x}u" for addr in census_values)
            + "};"
        )
        main_out.append("")
    for i in range(num_files):
        main_out.append(f"void sr_register_chunk_{i}(void);")
    if module_translations:
        main_out.append("")
    for module in module_translations:
        main_out.extend(runtime_module_descriptor_lines(module))
    if symbol_table:
        main_out.append("")
        main_out.append("/* Guest function names from --symbol-map and --name-imports: "
                        "names and addresses only. */")
        main_out.append("static const SrGuestSymbol sr_guest_symbol_table[] = {")
        for a, name, size in symbol_table:
            main_out.append(f'    {{0x{a:08x}u, 0x{size:08x}u, "{name}"}},')
        main_out.append("};")
    if module_record is not None:
        main_out.append("")
        main_out.extend(main_module_record_lines(module_record))
    if main_var_imports:
        main_out.append("")
        main_out.extend(var_import_table_lines("sr_main_var_imports", main_var_imports))
    for index, (_name, imports_of) in enumerate(fixed_var_imports):
        main_out.extend(var_import_table_lines(f"sr_x{index}_var_imports", imports_of))
    if main_var_exports:
        main_out.append("static const SrVarExportDecl sr_main_var_exports[] = {")
        main_out.extend(f"    {{ {c_library_name(e.library)}, 0x{e.nid:08x}u, 0x{e.address:08x}u }},"
                        for e in main_var_exports)
        main_out.append("};")
    if main_func_exports:
        main_out.append("static const SrMainFuncExport sr_main_func_exports[] = {")
        main_out.extend(f"    {{ 0x{nid:08x}u, 0x{address:08x}u }},"
                        for nid, address in main_func_exports)
        main_out.append("};")
    slots = code_capture.capture_slots(elf)
    if slots:
        main_out.append("static const SrModuleSpan sr_capture_slots[] = {")
        main_out.extend(f"    {{ 0x{lo:08x}u, 0x{hi:08x}u }}," for lo, hi in slots)
        main_out.append("};")
    main_out.append("\nvoid sr_register_all(void) {")
    if slots:
        main_out.append(f"    sr_code_capture_slots_register(sr_capture_slots, {len(slots)}u);")
    if module_record is not None:
        main_out.append("    sr_main_module_register(&sr_main_module_record);")
    if main_var_exports:
        main_out.append(f"    sr_main_var_exports_register(sr_main_var_exports, "
                        f"{len(main_var_exports)}u);")
    if main_func_exports:
        main_out.append(f"    sr_main_func_exports_register(sr_main_func_exports, "
                        f"{len(main_func_exports)}u);")
    if main_var_imports:
        main_out.append(f"    sr_main_var_imports_register(sr_main_var_imports, "
                        f"{len(main_var_imports)}u);")
    for index, (name, imports_of) in enumerate(fixed_var_imports):
        main_out.append(f"    sr_fixed_var_imports_register({c_string(name)}, "
                        f"sr_x{index}_var_imports, {len(imports_of)}u);")
    if symbol_table:
        main_out.append(
            f"    sr_guest_symbols_register(sr_guest_symbol_table, {len(symbol_table)}u);")
    if options.lle_cpu:
        main_out.append("    sr_cpu_lle_set_enabled(1);")
    if options.cheat_variant:
        main_out.append("    extern void sr_cheats_register_patch(void);")
        main_out.append("    sr_cheats_register_patch();")
    main_out.append("    sr_exec_span_reset();")
    for module in module_translations:
        main_out.append(f"    sr_module_code_register(&sr_m{module.index}_code);")
        if module.non_code:
            main_out.append(f"    sr_module_code_non_code_register(&sr_m{module.index}_non_code);")
        if module.resumable:
            main_out.append(f"    sr_module_code_resume_register(&sr_m{module.index}_resume);")
    for lo, hi in exec_spans:
        main_out.append(
            f"    if (!sr_exec_span_register(0x{lo:08x}u, 0x{hi:08x}u)) {{"
        )
        main_out.append(
            f'        fprintf(stderr, "sr_register_all: executable span '
            f'0x{lo:08x},0x{hi:08x} rejected\\n");'
        )
        main_out.append("        exit(1);")
        main_out.append("    }")
    main_out.extend(unverified_vfpu_report_lines())
    if stack_census:
        main_out.append(
            "    sr_stack_census_begin(sr_stack_census_expected_entries, "
            f"{len(census_entries)}u, {len(census_unwrapped)}u);"
        )
    if options.stale_detect:
        # TD-27 compact translation-time records (address + entry word +
        # word count + FNV-1a per translated primary-image function). No raw
        # code bodies are embedded; the runtime compares these against live
        # guest bytes at cache-invalidate time behind SR_STALE_DETECT.
        main_out.append("    sr_stale_reset();")
        stale_records = 0
        for a in stale_funcs:
            if precomputed_stale_records is not None and a in precomputed_stale_records:
                rec = precomputed_stale_records[a]
            else:
                rec = stale_block_for_function(
                    elf, a, ranges, known, resume_owners, dispatch_boundaries, options=options)
            if rec is None:
                sys.stderr.write(f"stale-detect: no record for 0x{a:08x} (unreadable entry)\n")
                continue
            entry_word, nwords, digest = rec
            main_out.append(f"    sr_stale_register_word(0x{a:08x}u, 0x{entry_word:08x}u);")
            main_out.append(f"    sr_stale_register_block(0x{a:08x}u, {nwords}u, 0x{digest:08x}u);")
            stale_records += 1
        main_out.append(
            f'    fprintf(stderr, "sr_register_all: registered {stale_records} '
            'stale-detect record(s)\\n");'
        )
    main_out.append(
        f'    fprintf(stderr, "sr_register_all: registered {len(exec_spans)} '
        'executable span(s)\\n");'
    )
    if ENHANCEMENT_PKG_META is not None:
        if ENHANCEMENT_PKG_META["timing"]:
            # The runtime learns that the rewritten logic is on (#3946), before any of it is applied,
            # whatever the launch line says and whether or not the timing identity is recorded:
            # the acceptance checkpoint, the boot log and the flight bundle read it.
            main_out.append(f"    if (nk_enhancement_on()) "
                            f"sr_timing_package_activate({c_string(ENHANCEMENT_PKG_META['id'])});")
        main_out.append("    if (nk_enhancement_on()) nk_enhancement_apply_data();")
        main_out += _enhancement_soft_shadow_call()
        main_out += _enhancement_file_patch_calls()
        if ENHANCEMENT_STORE_SITES:
            main_out.append("    nk_enh_sites_start();")
    main_out.append(f'    fprintf(stderr, "sr_register_all: starting {len(emitted)} registrations\\n");')
    for i in range(num_files):
        main_out.append(f"    sr_register_chunk_{i}();")
    main_out.extend(timing_run_observation)
    main_out.append('    fprintf(stderr, "sr_register_all: completed\\n");\n}')
    return main_out


def _write_chunks(base_name, boundaries, renames, backend, llvm_lowered, llvm_fallbacks,
                  options=None):
    """Write each chunk's C (and LLVM IR) and the LLVM manifest; returns the manifest's path."""
    options = _options_for_call(options)
    for i, chunk in enumerate(boundaries):
        parts = ["/* Generated by tools/codegen.py. Do not edit by hand. */\n",
                 f'#include "{os.path.basename(base_name)}_funcs.h"\n#include <math.h>\n#include <string.h>\n#include <stdio.h>\n\n']
        if options.static_verify:
            parts.append(SR_SV_CHECK + "\n\n")
        parts.append("\n\n".join(chunk) + "\n\n")
        parts.append(f"void sr_register_chunk_{i}(void) {{\n")
        for ft in chunk:
            if isinstance(ft, ModuleText):
                continue  # reached through its module descriptor, never at a fixed address
            m = re.search(r'void ([fr])_([0-9a-fA-F]+)\(', ft)
            if m:
                prefix = m.group(1)
                a_val = int(m.group(2), 16)
                parts.append(f"    sr_register(0x{a_val:08x}u, {prefix}_{a_val:08x});\n")
                if STATE_RESUME_MARK in ft:
                    parts.append(f"    sr_resume_register_body(0x{a_val:08x}u, "
                                 f"{prefix}_{a_val:08x});\n")
        parts.append("}\n")
        _write_generated(f"{base_name}_{i}.c", rename_generated_entries("".join(parts), renames))
        llvm_bodies = [ft for ft in chunk if isinstance(ft, codegen_llvm.LLVMBody)]
        llvm_path = f"{base_name}_{i}.ll"
        if llvm_bodies:
            module = codegen_llvm.chunk_module(os.path.basename(llvm_path), llvm_bodies, renames)
            _write_generated(llvm_path, module.render())
        else:
            for stale in (llvm_path, f"{base_name}_{i}_ll.o", f"{base_name}_{i}_ll.bc"):
                if os.path.exists(stale):
                    os.remove(stale)
    llvm_manifest_path = f"{base_name}_llvm.json"
    if backend == "llvm":
        with open(llvm_manifest_path, "w", encoding="ascii", newline="\n") as f:
            f.write(codegen_llvm.manifest(llvm_lowered, llvm_fallbacks))
    elif os.path.exists(llvm_manifest_path):
        os.remove(llvm_manifest_path)
    return llvm_manifest_path


def _write_unit_fallbacks(base_name, boundaries, renames, module_translations, options=None):
    """The makefile naming the units that build at a lower optimisation level, and a line for each."""
    options = _options_for_call(options)
    unit_fallbacks = [
        row for row in (fallback_unit_row(f"{os.path.basename(base_name)}_{i}", chunk, renames)
                        for i, chunk in enumerate(boundaries))
        if row is not None
    ]
    unit_fallbacks += write_shared_library_sources(os.path.dirname(base_name) or ".",
                                                   module_translations, options=options)
    write_unit_opt_makefile(f"{base_name}_opt.mk", unit_fallbacks)
    for stem, symbol, weight in unit_fallbacks:
        print(f"CODEGEN_OPT_FALLBACK unit={stem} body={symbol} bytes={weight} "
              f"level={BODY_FALLBACK_OPT}")


def _remove_stale_chunks(base_name, num_files):
    """Delete the chunk files of an earlier, longer run.

    The build compiles and links every ``<game>_recomp_<n>.c`` it finds (mk/pipeline.mk
    CHUNK_OBJS), so every number from ``num_files`` on goes, past a gap in them too (#4967).
    """
    directory, stem = os.path.split(base_name)
    chunk_file = re.compile(re.escape(stem) + r"_([0-9]+)(?:\.c|\.o|\.ll|_ll\.o|_ll\.bc)")
    for entry in os.listdir(directory or "."):
        match = chunk_file.fullmatch(entry)
        if match and int(match.group(1)) >= num_files:
            os.remove(os.path.join(directory, entry))


def _check_generated_units(base_name, boundaries, emitted, resume_owners, module_translations,
                           options=None):
    """check_unit_bodies over every unit of this run, before the first one is written."""
    game = os.path.basename(base_name)
    symbols = [entry_symbol(a, resume_owners) for a in emitted]
    named_units = [(f"{game}_{i}", chunk) for i, chunk in enumerate(boundaries)]
    for module in module_translations:
        module_symbols = [f"{module.prefix}_{a:08x}" for a, _nwords in module.functions]
        if module.shared:
            check_unit_bodies(shared_library_units(module, options=options), module_symbols)
        else:
            symbols.extend(module_symbols)
    check_unit_bodies(named_units, symbols)


def _print_summary(out_c, base_name, num_files, funcs_per_chunk, chunk_target_bytes, emitted, resume_owners,
                   stubbed, backend, llvm_lowered, llvm_fallbacks, llvm_manifest_path, options=None):
    """The closing lines: what was written and which opt-in modes added statistics."""
    options = _options_for_call(options)
    resume_count = sum(1 for a in emitted if a in resume_owners)
    if chunk_target_bytes > 0:
        chunk_desc = f"{num_files} chunks (target {chunk_target_bytes} bytes, cap {funcs_per_chunk} functions)"
    else:
        chunk_desc = f"{num_files} chunks ({funcs_per_chunk} functions/chunk)"
    print(f"wrote {out_c} and {chunk_desc}; "
          f"{len(emitted) - resume_count} callable functions + {resume_count} resume entries, "
          f"{len(stubbed)} fallbacks. "
          f"Stub list: {base_name}_stubs.txt")
    if backend == "llvm":
        print(f"llvm backend: {len(llvm_lowered)} functions lowered to LLVM IR, "
              f"{len(llvm_fallbacks)} kept in C (reasons: {llvm_manifest_path})")
    if options.static_verify:
        print(f"static-verify: {SV_STATS['checks']} register assertions "
              f"across {SV_STATS['funcs']} functions")
    if options.promote_registers:
        print(promotion_summary())
    if options.state_resume:
        print(f"state-resume: {STATE_RESUME_STATS['points']} resume points in "
              f"{STATE_RESUME_STATS['bodies']} bodies; "
              f"{STATE_RESUME_STATS['plain_bodies']} bodies have none")



def _translate(argv):
    """Run one translation: the options, the images, the emitted functions, then the files.

    In order: validate and apply the options, resolve the extra images, analyse the primary
    image (the CFG report and gate), load the enhancement package, emit every entry of the
    primary image, the fixed-base extra modules and the runtime-placed modules, then write the
    registration source, the chunks and the reports. A refusal is raised as ``_Refusal``;
    ``main`` turns it into the message and exit status.
    """
    reset_unverified_vfpu_uses()
    for stats in (SV_STATS, PROMOTION_STATS, STATE_RESUME_STATS):
        for name in stats:
            stats[name] = 0
    args = [a for a in argv[1:] if not a.startswith("--")]
    try:
        cli = _command_line_parser().parse_args([a for a in argv[1:] if a.startswith("--")])
    except SystemExit as exc:  # argparse has printed the usage and the unknown option
        raise _Refusal(exc.code, "") from None
    try:
        for path in cli.code_capture_list:
            cli.code_capture.extend(code_capture.read_capture_list(path))
    except code_capture.CaptureError as exc:
        raise _Refusal(2, f"codegen: {exc}\n") from exc

    use_env_elf = cli.env_elf
    use_env_extra = cli.env_extra_elfs
    # The ELF is a positional only in the legacy form; with --env-elf the first
    # positional is the output .c.  Supplying both is a conflict, not a
    # precedence question: silently treating the ELF as the output path would
    # overwrite the guest image with generated C.
    expected = 1 if use_env_elf else 2
    if len(args) < expected:
        sys.stderr.write(_USAGE)
        return 2
    if use_env_elf and len(args) > 1:
        sys.stderr.write(
            "codegen: --env-elf takes exactly one positional (<out.c>); refusing to guess "
            f"which of {args!r} is the output. Pass the ELF or --env-elf, not both.\n"
        )
        return 2

    cli_elf = None if use_env_elf else args[0]
    out_c = args[0] if use_env_elf else args[1]
    try:
        elf_path = build_profile.resolve_path(
            "GAME_ELF", cli_value=cli_elf, use_env=use_env_elf,
            cli_label="<elf> argument", flag="--env-elf",
        )
    except build_profile.BuildInputError as exc:
        sys.stderr.write(f"codegen: {exc}\n")
        return 2

    base = int(cli.base, 16) if cli.base is not None else None
    profile = cli.profile
    extra_span_arg = cli.extra_span
    cfg_gate = cli.cfg_gate
    stack_census = cli.stack_census
    enhancement_pkg_path = cli.enhancement_package
    enhancement_data_root = cli.enhancement_data_root
    code_hook_pkg_path = cli.code_hook_package
    cli_extra_specs = cli.extra_elf  # raw "ELF@BASE" strings from --extra-elf=
    cfg_report_path = cli.cfg_report
    symbol_map_path = cli.symbol_map
    name_imports = cli.name_imports  # name each import stub after its NID's function
    checked = _validated_options(cli)
    backend, funcs_per_chunk = checked.backend, checked.funcs_per_chunk
    chunk_target_bytes, omit_aot = checked.chunk_target_bytes, checked.omit_aot
    options = CodegenOptions()
    _apply_options(cli, checked, options)

    if stack_census:
        # The dynamic run is meaningful only after the static ownership floor
        # accepts the same image.
        cfg_gate = True

    symbols = {}
    explicit_map_digest = None
    if symbol_map_path is not None:
        # Read before the analysis so a bad map fails in a second, not after it.
        try:
            if options.timing_run_identity is not None and enhancement_pkg_path is not None:
                symbols, explicit_map_digest = _load_symbol_map_with_digest(symbol_map_path)
            else:
                symbols = load_symbol_map(symbol_map_path)
        except (OSError, UnicodeDecodeError, SymbolMapError) as exc:
            sys.stderr.write(f"codegen: symbol map: {exc}\n")
            return 2

    extra_elfs, runtime_modules = _extra_images(use_env_extra, cli_extra_specs)
    _refuse_offset0_pointers([(elf_path, base)] + extra_elfs)
    elf = Elf(elf_path, base=base, cheat_variant=options.cheat_variant)
    options.null_page_guard = (
        min(seg["vaddr"] for seg in elf.segments if seg["type"] == 1) < PSP_UNMAPPED_END)
    try:
        module_record = main_module_record(elf)
    except MainModuleRecordError as exc:
        # The image still translates; the runtime answers a module-info query for it with
        # a named refusal instead of a guessed record.
        sys.stderr.write(f"codegen: MAIN_MODULE_RECORD_REFUSED: {exc}\n")
        module_record = None
    # Only the primary image may carry an explicit extra executable span (its title's
    # configuration, from --extra-span or the TITLE_EXTRA_SPANS seam). Every extra guest
    # module below is rebased to its own load address and is analyzed with no extra
    # span at all, so one module's title configuration can never reach another's.
    extra_spans = resolve_extra_spans(extra_span_arg)
    # Seeds from a run's dispatch misses (tools/miss_seeds.py, #1848) are extra entries for the
    # primary image only. Without --miss-seeds the analysis call is exactly the one it always was.
    # The analysis report carries the seeds withdrawn as non-code in an image without
    # relocation evidence (analyze, "Non-code in an image without relocation evidence").
    seed_args = {"report": {}}
    if cli.miss_seeds is not None:
        try:
            seed_args = {"seeds": set(miss_seeds.read_seed_file(cli.miss_seeds).seeds),
                         "report": {}}
        except miss_seeds.SeedFileError as exc:
            sys.stderr.write(f"codegen: {exc}\n")
            return 2
    try:
        if "seeds" in seed_args:
            seed_args["seed_check"] = emitter_seed_check(elf, profile, frozenset(omit_aot.addrs),
                                                         stack_census, options=options)
        analyzed, ranges = analyze(elf, extra_spans=extra_spans, cfg_gate=cfg_gate, **seed_args)
    except ImportTableError as exc:
        sys.stderr.write(f"codegen: {format_boundary(exc)}\n")
        return 1
    miss_seed_outcome = seed_args["report"]["miss_seeds"] if "seeds" in seed_args else None
    # A withdrawn seed is no entry, and stays a boundary no body runs through.
    main_non_code = {a: hit for a, hit in seed_args["report"].get("non_code", {}).items()
                     if a not in analyzed}
    if miss_seed_outcome is not None:
        miss_seeds.report_outcome(miss_seed_outcome, prefix="CODEGEN_MISS_SEEDS")
    cfg_report = _cfg_report_and_gate(elf, analyzed, ranges, extra_spans, cfg_report_path, cfg_gate,
                                      miss_seed_outcome)
    # The words only withdrawn seeds reached are no code: the interpreter may not run them.
    main_non_code_words = (frozenset(seed_args["report"].get("non_code_words", ()))
                           if main_non_code else frozenset())
    owned_exec_ranges = (spans_without(list(ranges), main_non_code_words) if main_non_code_words
                         else list(ranges))
    if main_non_code:
        _non_code_summary("executable", main_non_code, main_non_code_words, owned_exec_ranges)
    catalog = build_entry_catalog(analyzed, ranges, profile=profile, elf=elf)
    # The catalog leaves out an entry outside the ranges. The analysis owns the code of every
    # entry it returns, so that is a translator bug (#6294): name it.
    spans = span_index(ranges)
    for a in sorted(a for a in analyzed if not in_ranges(a, spans)):
        sys.stderr.write(f"codegen: ENTRY_WITHOUT_BODY: executable@0x{a:08x}: "
                         "it lies in no executable range; a call to it stops the game by name\n")
    omitted = omit_aot.apply(catalog, elf.entry)
    dispatch_boundaries = set(omit_aot.addrs) | set(main_non_code)
    if omitted:
        for addr in sorted(omit_aot.addrs):
            sys.stderr.write(f"CODEGEN_OMIT_AOT 0x{addr:08x} dispatch-fallback\n")
    known = {addr for addr, info in catalog.items() if info.callable}
    resume_owners = {
        addr: info.owner for addr, info in catalog.items() if info.resumable
    }

    GUEST_SP_ENTRIES.clear()
    _load_enhancement_package(elf, known, symbols, enhancement_pkg_path, enhancement_data_root,
                              symbol_map_path, code_hook_pkg_path,
                              explicit_map_digest=explicit_map_digest)

    try:
        impmap = primary_import_map(elf)
    except ImportTableError as e:
        sys.stderr.write(f"codegen: {format_boundary(e)}\n")
        return 1
    # The executable's variable imports: the runtime linker patches their reference sites,
    # so the code reads those immediates from memory (AddressSpace.patched).
    global ADDRESS_SPACE
    try:
        main_var_imports, main_var_sites = variable_import_sites(elf)
    except ImportTableError as e:
        sys.stderr.write(f"codegen: {format_boundary(e)}\n")
        return 1
    ADDRESS_SPACE = AddressSpace(patched=main_var_sites, run_off=seed_args["report"].get("run_off", ()))
    is_stub = import_stub_test(elf, impmap)
    # The executable's entries are the analysis's; a stub outside its ranges is only named.
    outside, _spans, homeless = import_stub_placement(elf, impmap, ranges)
    name_homeless_stubs("executable", impmap,
                        homeless + [(a, "it lies in no executable range") for a in outside])

    emitted = []
    stubbed = []
    func_texts = []
    stale_funcs = []  # TD-27: primary-image addresses with real translations
    llvm_lowered = []   # --backend=llvm: addresses whose body is LLVM IR
    llvm_fallbacks = []  # --backend=llvm: (address, reason) kept in C

    def llvm_body(text, image, a, image_ranges, image_known, **kwargs):
        """--backend=llvm: the function's LLVM body, else its C text with the reason."""
        if backend != "llvm":
            return text
        if options.null_page_guard:
            llvm_fallbacks.append((a, "the LLVM backend has no null-page guard"))
            return text
        try:
            body = codegen_llvm.lower(sys.modules[__name__], image, a, image_ranges, image_known,
                                      c_text=text, stack_census=stack_census, profile=profile,
                                      options=options,
                                      **kwargs)
        except codegen_llvm.LLVMUnsupported as exc:
            llvm_fallbacks.append((a, str(exc)))
            return text
        llvm_lowered.append(a)
        return body
    import_nids = {}  # import stub address -> NID, for --name-imports

    # Semantic name overrides for known HST functions. Single source of truth is
    # host_stubs.HST_SIMPLE_STUBS: addr -> (name, retflag). retflag=1 means the
    # stub returns a meaningful value (r2=1); retflag=0 means it returns success
    # (r2=0) and otherwise does nothing.
    hst_profile = profile == "hst"
    SIMPLE_STUBS = HST_SIMPLE_STUBS if hst_profile else {}
    primary_walked_words = set()
    precomputed_stale_records = {}
    regions = _Regions(resume_owners)
    spans = span_index(ranges)

    for a in sorted(catalog):
        # The hand-written --profile=hst bodies are data: HST_CUSTOM_STUBS maps an address to
        # its C text (tools/codegen_hst_stubs.py).
        if hst_profile and a in HST_CUSTOM_STUBS:
            func_texts.append(HST_CUSTOM_STUBS[a]); emitted.append(a); continue

        if a in SIMPLE_STUBS:
            name, ret_val = SIMPLE_STUBS[a]
            text = f"""void f_{a:08x}(CpuState *s) {{  /* custom stub: {name} - return static val */
   {compat_fired_stmt("HST_SIMPLE_STUBS", a)}
    s->r[2] = {ret_val};
    s->pc = s->r[31];
}}"""
            func_texts.append(text); emitted.append(a); continue

        if is_stub(a):
            lib_nid = impmap.get(a)
            if lib_nid is not None:
                lib, nid = lib_nid
                text = import_stub_text(a, lib, nid, options=options)
                import_nids[a] = nid
            else:
                text = f"void f_{a:08x}(CpuState *s) {{  /* {NO_NID_IMPORT_STUB} */\n"
                text += f"    sr_unimplemented(0x{a:08x}u, \"{NO_NID_IMPORT_STUB}\");\n}}"
            func_texts.append(text)
            emitted.append(a)
            continue
        applied_before = (set(ENHANCEMENT_APPLIED) if ENHANCEMENT_SITES or ENHANCEMENT_ACE_SITES
                          else None)
        try:
            flow = function_flow(elf, a, spans, known, resume_owners=resume_owners,
                                 dispatch_boundaries=dispatch_boundaries, options=options, regions=regions)
            if main_non_code_words:
                _count_words(primary_walked_words, flow[0])
            body = "\n".join(emit_function(
                elf, a, spans, known, resume_owners=resume_owners,
                resumable=catalog[a].resumable, profile=profile,
                dispatch_boundaries=dispatch_boundaries, stack_census=stack_census,
                flow=flow, options=options))
            func_texts.append(llvm_body(body, elf, a, ranges, known,
                resume_owners=resume_owners, resumable=catalog[a].resumable,
                dispatch_boundaries=dispatch_boundaries))
            emitted.append(a)
            if options.stale_detect:
                stale_funcs.append(a)
                precomputed_stale_records[a] = stale_block_for_function(
                    elf, a, ranges, known, resume_owners, dispatch_boundaries,
                    options=options, flow=flow)
        except Unsupported as e:
            if applied_before is not None:
                # The stub replaces the body, so its rewrites were not emitted.
                ENHANCEMENT_APPLIED.intersection_update(applied_before)
            reason = str(e).replace('"', "'")
            text = f"void {entry_symbol(a, resume_owners)}(CpuState *s) {{  /* untranslatable: {reason} */\n"
            text += "    (void)s;  /* a stub never reads the state; keeps -Werror builds clean */\n"
            text += f'    sr_unimplemented(0x{a:08x}u, "{reason}");\n}}'
            func_texts.append(text)
            emitted.append(a)
            stubbed.append((a, reason))
            sys.stderr.write(f"skip 0x{a:08x}: {e}\n")

    if main_non_code_words:
        owned = set(analyzed) | primary_walked_words
        if not _non_code_disjoint("executable", owned, main_non_code_words):
            return 1
    primary_emitted = tuple(sorted(set(emitted)))
    primary_stubbed = {a for a, _ in stubbed}
    coverage_images = [{
        "image": "executable",
        **static_coverage(elf, ranges, analyzed,
                          translated=set(primary_emitted) - primary_stubbed,
                          interpreted=primary_stubbed | omit_aot.addrs),
    }]

    # Variable imports of modules translated at a fixed base, linked when each loads, and the
    # variables and functions the executable exports, registered at boot (src/rt/hle.c, #308).
    fixed_var_imports = []
    try:
        from imports import function_exports, variable_exports
        main_var_exports = variable_exports(elf)
        main_func_exports = function_exports(elf, impmap)
    except ImportTableError as e:
        sys.stderr.write(f"codegen: {format_boundary(e)}\n")
        return 1

    # Process extra ELF files (PRX modules)
    for extra_elf_path, extra_base in extra_elfs:
        sys.stderr.write(f"Processing extra ELF: {extra_elf_path} @ 0x{extra_base:08x}\n")
        extra_elf = Elf(extra_elf_path, base=extra_base)
        extra_impmap = {}
        if extra_elf.reloc is not None or extra_elf.sec(".rodata.sceModuleInfo") is not None:
            try:
                from imports import parse_imports
                extra_impmap = parse_imports(extra_elf)
            except ImportTableError as e:
                sys.stderr.write(f"codegen: {format_boundary(e, extra_elf_path)}\n")
                return 1
            except Exception as e:
                sys.stderr.write(f"warning: import table parse failed for {extra_elf_path}: {e}\n")
        extra_ranges, extra_table_stubs = module_stub_ranges(
            extra_elf, extra_impmap, exec_ranges(extra_elf), os.path.basename(extra_elf_path))
        if cfg_gate:
            for lo, hi in extra_ranges:
                if hi <= lo:
                    continue
                for old_lo, old_hi in owned_exec_ranges:
                    if old_hi > old_lo and lo < old_hi and old_lo < hi:
                        sys.stderr.write(
                            "CODEGEN_EXEC_SPAN_OVERLAP: extra executable span "
                            f"0x{lo:08x},0x{hi:08x} overlaps existing span "
                            f"0x{old_lo:08x},0x{old_hi:08x}\n"
                        )
                        return 2
        extra_report = {}
        try:
            extra_analyzed, _ = analyze(extra_elf, cfg_gate=cfg_gate, report=extra_report)
        except ImportTableError as exc:
            sys.stderr.write(f"codegen: {format_boundary(exc, extra_elf_path)}\n")
            return 1
        extra_run_off = extra_report.get("run_off", ())
        extra_known = set(extra_analyzed)
        spans = span_index(extra_ranges)
        extra_known = set(a for a in extra_known if in_ranges(a, spans))
        regions = _Regions()
        # Withdrawn seeds of an image without relocation evidence, as for the executable: no
        # entry, a dispatch boundary, and the words proven non-code out of the spans.
        extra_non_code = {a: hit for a, hit in extra_report.get("non_code", {}).items()
                          if a not in extra_analyzed}
        extra_non_code_words = (frozenset(extra_report.get("non_code_words", ()))
                                if extra_non_code else frozenset())
        extra_owned = (spans_without(list(extra_ranges), extra_non_code_words)
                       if extra_non_code_words else list(extra_ranges))
        owned_exec_ranges.extend(extra_owned)
        if extra_non_code:
            _non_code_summary(os.path.basename(extra_elf_path), extra_non_code,
                              extra_non_code_words, extra_owned)
        extra_boundaries = set(extra_non_code) or None
        # Passed only when there is a withdrawal, so every other image's call is unchanged.
        extra_boundary_args = {"dispatch_boundaries": extra_boundaries} if extra_boundaries else {}
        if cfg_gate:
            extra_report = canonical_cfg_report(
                extra_elf, ranges=extra_ranges, entries=sorted(extra_known)
            )
            extra_findings = canonical_cfg_gate(extra_report)
            if extra_findings:
                for finding in extra_findings:
                    sys.stderr.write(
                        f"CFG_GATE extra-module {finding['code']}: "
                        f"{finding['message']}\n"
                    )
                return 1
            print(
                "CFG_GATE PASS: extra module "
                f"{len(extra_report['instructions'])} executable words, "
                f"{len(extra_report['entries'])} entries, "
                f"{len(extra_report['unowned_executable'])} unowned words recorded"
            )

        extra_known.update(extra_table_stubs)

        try:
            extra_var_imports, extra_var_sites = variable_import_sites(extra_elf)
        except ImportTableError as e:
            sys.stderr.write(f"codegen: {format_boundary(e, extra_elf_path)}\n")
            return 1
        if extra_var_imports:
            fixed_var_imports.append((os.path.basename(extra_elf_path), extra_var_imports))

        is_extra_stub = import_stub_test(extra_elf, extra_impmap)

        # A module at a fixed base reads its own variable-import sites from memory.
        main_space = ADDRESS_SPACE
        ADDRESS_SPACE = AddressSpace(patched=extra_var_sites, run_off=extra_run_off)
        extra_walked = set(extra_known)
        for a in sorted(extra_known):
            if is_extra_stub(a):
                lib_nid = extra_impmap.get(a)
                if lib_nid is not None:
                    lib, nid = lib_nid
                    text = import_stub_text(a, lib, nid, options=options)
                    import_nids[a] = nid
                else:
                    text = f"void f_{a:08x}(CpuState *s) {{  /* {NO_NID_IMPORT_STUB} */\n"
                    text += f'    sr_unimplemented(0x{a:08x}u, "{NO_NID_IMPORT_STUB}");\n}}'
                func_texts.append(text)
                emitted.append(a)
                continue
            flow = None
            flow_error = None
            if extra_non_code_words:
                try:
                    flow = function_flow(extra_elf, a, spans, extra_known,
                                         **extra_boundary_args, options=options, regions=regions)
                    _count_words(extra_walked, flow[0])
                except Unsupported as exc:
                    flow_error = exc
            try:
                if flow_error is not None:
                    raise flow_error
                body = "\n".join(emit_function(
                    extra_elf, a, spans, extra_known, profile=profile, regions=regions,
                    stack_census=stack_census, flow=flow, options=options, **extra_boundary_args))
                func_texts.append(llvm_body(body, extra_elf, a, extra_ranges, extra_known,
                                            **extra_boundary_args))
                emitted.append(a)
            except Unsupported as e:
                reason = str(e).replace('"', "'")
                text = f"void f_{a:08x}(CpuState *s) {{  /* untranslatable: {reason} */\n"
                text += "    (void)s;  /* a stub never reads the state; keeps -Werror builds clean */\n"
                text += f'    sr_unimplemented(0x{a:08x}u, "{reason}");\n}}'
                func_texts.append(text)
                emitted.append(a)
                stubbed.append((a, reason))
                sys.stderr.write(f"skip 0x{a:08x}: {e}\n")
        ADDRESS_SPACE = main_space
        if extra_non_code_words and not _non_code_disjoint(
                os.path.basename(extra_elf_path), extra_walked, extra_non_code_words):
            return 1
        extra_stubbed = {a for a, _ in stubbed} & extra_known
        coverage_images.append({
            "image": os.path.basename(extra_elf_path),
            **static_coverage(extra_elf, extra_ranges, extra_known,
                              translated=extra_known - extra_stubbed, interpreted=extra_stubbed),
        })

    # Runtime-placed modules: translated in their own link spaces, registered
    # only as descriptors, and bound by the module loader at the base the guest
    # allocator chooses when the game loads them.
    # A module carried once is shared: it gets its own translation unit, which another
    # game's build with the same module writes byte for byte. Two copies of one module in
    # a build keep their indexed names, and the stack census wraps every body in place.
    module_hashes = []
    for module_path in runtime_modules:
        with open(module_path, "rb") as source:
            module_hashes.append(fnv1a64(source.read()))
    module_translations = []
    main_data_words = data_section_words(elf) if runtime_modules else set()
    # Code the game installs at run time, from the captures runs wrote (#1933). Each image is
    # bound only while guest memory holds the words its translation was made from.
    try:
        capture_images = code_capture.planned_images(
            code_capture.read_captures(cli.code_capture), elf, seed_args["report"]["covered"])
    except code_capture.CaptureError as exc:
        sys.stderr.write(f"codegen: {exc}\n")
        return 2
    for index, module_path in enumerate(runtime_modules):
        shared = not stack_census and module_hashes.count(module_hashes[index]) == 1
        translated = translate_runtime_module(index, module_path, profile=profile,
                                              cfg_gate=cfg_gate, shared=shared,
                                              entry_hints=main_data_words, options=options)
        if isinstance(translated, int):
            return translated
        module_translations.append(translated)
        if not translated.shared:
            func_texts.extend(translated.texts)
    captures = []
    pairs = translate_captures(capture_images, len(runtime_modules), profile=profile,
                               cfg_gate=cfg_gate, options=options)
    if isinstance(pairs, int):
        return pairs
    for image, translated in pairs:
        if image.slot and image.sources:
            count = sum(length > 0 for _, length in translated.functions)
            sys.stderr.write(f"codegen: translated {count} functions at 0x{image.load:08x} "
                             f"({len(image.sources)} captures, {len(image.targets)} called addresses).\n")
        if image.sources:
            captures.extend(capture_outcomes(image, translated).values())
            captures.extend(["known"] * (len(image.sources) - len(image.targets)))
        module_translations.append(translated)
        func_texts.extend(translated.texts)

    if stack_census:
        try:
            func_texts = wrap_stack_census_functions(
                func_texts, emitted, resume_owners
            )
        except ValueError as exc:
            sys.stderr.write(f"codegen: {exc}\n")
            return 2

    # Deterministic size-aware partition: emitted function order is kept, and a chunk
    # closes when the next function would take it past the byte budget (the function
    # count still bounds a chunk of tiny functions). Without a byte budget, the count alone.
    boundaries = partition_units(func_texts, chunk_target_bytes, funcs_per_chunk)
    num_files = len(boundaries)
    base_name = os.path.splitext(out_c)[0]

    _refuse_unemitted_enhancement_sites()
    _check_generated_units(base_name, boundaries, emitted, resume_owners, module_translations,
                           options=options)

    renames, symbol_table = _symbol_names(symbol_map_path, name_imports, symbols, import_nids,
                                          emitted, resume_owners, func_texts)

    # Write the codegen gap report
    with open(f"{base_name}_stubs.txt", "w", encoding="utf-8", newline="\n") as f:
        for a, r in sorted(stubbed):
            f.write(f"0x{a:08x} {r}\n")
        # A runtime module's fallbacks are in its own link space, so they carry
        # the module name: <module>@0x<link address> <reason>.
        for module in module_translations:
            for a, r in sorted(module.stubbed):
                f.write(f"{module.name}@0x{a:08x} {r}\n")

    write_coverage_report(f"{base_name}_coverage.json", coverage_images, module_translations,
                          miss_seed_outcome=miss_seed_outcome, captures=captures)

    funcs_h_path = f"{base_name}_funcs.h"
    exec_spans = _registrable_exec_spans(owned_exec_ranges)

    main_out = _registration_lines(
        elf, ranges, known, base_name, num_files, emitted, resume_owners, dispatch_boundaries,
        stack_census=stack_census, module_translations=module_translations, symbol_table=symbol_table,
        module_record=module_record, main_var_imports=main_var_imports, main_var_exports=main_var_exports,
        main_func_exports=main_func_exports, fixed_var_imports=fixed_var_imports,
        exec_spans=exec_spans, stale_funcs=stale_funcs, options=options,
        precomputed_stale_records=precomputed_stale_records)

    if llvm_lowered:
        # The IR addresses CpuState fields by byte offset; this build's compiler checks them.
        main_out.append("")
        main_out.append("/* --backend=llvm (#330): the CpuState offsets the generated IR uses. */")
        main_out.extend(codegen_llvm.layout_asserts())

    llvm_manifest_path = _write_chunks(base_name, boundaries, renames, backend, llvm_lowered,
                                       llvm_fallbacks, options=options)

    _write_unit_fallbacks(base_name, boundaries, renames, module_translations, options=options)

    if cfg_report_path is not None:
        cfg_report["imports"] = [
            {"address": address, "library": library, "nid": nid}
            for address, (library, nid) in sorted(impmap.items())
        ]
        cfg_report["exports"] = [{"address": address, "nid": nid} for nid, address in main_func_exports]
        cfg_report["emitted_ownership_map"] = build_emitted_ownership_map(
            cfg_report, catalog, primary_emitted,
        )
        for row in cfg_report["emitted_ownership_map"]["regions"]:
            if row["symbol"] is not None:
                row["symbol"] = renames.get(row["symbol"], row["symbol"])
        with open(cfg_report_path, "w", encoding="ascii", newline="\n") as output:
            output.write(canonical_cfg_json(cfg_report))

    _remove_stale_chunks(base_name, num_files)

    # The main Make targets publish only after every chunk, report and stale-file cleanup has
    # succeeded. Stage each file beside its destination so a failed write never truncates a
    # previously complete translation; .DELETE_ON_ERROR handles a failure between the two
    # final replacements in mk/pipeline.mk. The shared header keeps its time when its bytes
    # are unchanged, so the chunks that include it do not all recompile (#3399); <game>_recomp.c
    # is always replaced, because it is the target that tells Make this run happened.
    funcs_h_tmp = f"{funcs_h_path}.tmp.{os.getpid()}"
    out_c_tmp = f"{out_c}.tmp.{os.getpid()}"
    try:
        write_funcs_header(funcs_h_tmp, emitted, resume_owners, module_translations, renames,
                           enhancement=ENHANCEMENT_PKG_META is not None, options=options)
        with open(out_c_tmp, "w", encoding="ascii", newline="\n") as f:
            f.write(rename_generated_entries("\n".join(main_out), renames))
        _replace_if_changed(funcs_h_tmp, funcs_h_path)
        os.replace(out_c_tmp, out_c)
    finally:
        for temporary in (funcs_h_tmp, out_c_tmp):
            if os.path.exists(temporary):
                os.remove(temporary)
    _print_summary(out_c, base_name, num_files, funcs_per_chunk, chunk_target_bytes, emitted, resume_owners,
                   stubbed, backend, llvm_lowered, llvm_fallbacks, llvm_manifest_path, options=options)
    return 0


def main(argv):
    global ADDRESS_SPACE
    try:
        return _translate(argv)
    except _Refusal as refusal:
        sys.stderr.write(refusal.message)
        return refusal.status
    finally:
        ADDRESS_SPACE = AddressSpace()
        stop_collecting_unverified_vfpu_uses()
        # The package loaded for this run ends with it (_reset_enhancement_tables).
        _reset_enhancement_tables()


if __name__ == "__main__":
    sys.exit(main(sys.argv))
