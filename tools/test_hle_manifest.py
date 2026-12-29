# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2025-2026 the psp-recomp authors
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Tests for the fail-closed HLE registration manifest (tools/hle_manifest.py).

Covers the extraction equivalence guarantees (every registration form
accounted for, explicit refusal codes, no duplicates, handlers defined), the curated-metadata
cross-checks, the SetCompiledSdkVersion alias rule from issue #71's comment,
and reproducibility of the committed classification baseline.
"""

from __future__ import annotations

import ast
import contextlib
import hashlib
import io
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import types
import unittest
from typing import Any, Callable, ClassVar, cast
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]


def _matched(match: re.Match[str] | None) -> re.Match[str]:
    """Return a regex match at call sites that already rely on it being present."""
    return cast(re.Match[str], match)


sys.path.insert(0, str(ROOT / "tools"))

import hle_manifest
import hle_registry_meta as meta
import hle_sources
from import_fixtures import build_import_elf
import nid_name_proof
from hle_manifest import (
    DEFAULT_BASELINE,
    ManifestError,
    build_manifest,
    compute_findings,
    extract_registrations,
    manifest_to_baseline,
    unwaived_and_stale,
)

ROOT = Path(__file__).resolve().parents[1]

SYNTH_SOURCE = """
static uint32_t h_Alpha(CpuState *s) { (void)s; return 0; }
static uint32_t h_ok(CpuState *s) { (void)s; return 0; }
void sr_hle_register(uint32_t nid, const char *name, HleFn fn) { }
static void init(void) {
    sr_hle_register(0x00000010u, "synthAlpha", h_Alpha);
    sr_hle_register(0x00000020, "synthBeta", h_ok);
    static const uint32_t sas_ok[] = { 0x00000030, 0x00000040 };
    for (unsigned i = 0; i < 2; i++)
        sr_hle_register(sas_ok[i], "__sceSas_ok", h_ok);
}
"""


# #1139 phase 1a: the sceNetAdhocctl calls modelled for a console alone (src/rt/hle_network.c).
ADHOCCTL_MODELLED = (
    "AddHandler",
    "Connect",
    "Create",
    "DelHandler",
    "Disconnect",
    "GetAdhocId",
    "GetParameter",
    "GetPeerInfo",
    "GetPeerList",
    "GetScanInfo",
    "GetState",
    "Init",
    "Scan",
    "Term",
)

# #1139 opt-in online ad hoc tier (PPSSPP-derived, not PSP-measured): registered in
# src/rt/hle_network.c, failing closed (0x80010086) unless SR_ADHOC_ENABLED=1.
# Maps PSPSDK name -> C handler in src/rt/hle_network.c; the remaining 10 *GameMode* NIDs
# from pspsdk_adhoc_refusals() stay static_unsupported (0x80010086).
ADHOC_ONLINE_MODELLED = (
    "sceNetAdhocctlJoin",
    "sceNetAdhocctlGetAddrByName",
    "sceNetAdhocctlGetNameByAddr",
    "sceNetAdhocInit",
    "sceNetAdhocTerm",
    "sceNetAdhocPdpCreate",
    "sceNetAdhocPdpDelete",
    "sceNetAdhocPdpSend",
    "sceNetAdhocPdpRecv",
    "sceNetAdhocGetPdpStat",
    "sceNetAdhocPtpOpen",
    "sceNetAdhocPtpConnect",
    "sceNetAdhocPtpListen",
    "sceNetAdhocPtpAccept",
    "sceNetAdhocPtpSend",
    "sceNetAdhocPtpRecv",
    "sceNetAdhocPtpFlush",
    "sceNetAdhocPtpClose",
    "sceNetAdhocGetPtpStat",
    "sceNetAdhocMatchingInit",
    "sceNetAdhocMatchingTerm",
    "sceNetAdhocMatchingCreate",
    "sceNetAdhocMatchingDelete",
    "sceNetAdhocMatchingStart",
    "sceNetAdhocMatchingStop",
    "sceNetAdhocMatchingSelectTarget",
    "sceNetAdhocMatchingCancelTarget",
    "sceNetAdhocMatchingCancelTargetWithOpt",
    "sceNetAdhocMatchingSetHelloOpt",
    "sceNetAdhocMatchingGetHelloOpt",
    "sceNetAdhocMatchingGetMembers",
    "sceNetAdhocMatchingSendData",
    "sceNetAdhocMatchingAbortSendData",
    "sceNetAdhocMatchingGetPoolMaxAlloc",
    "sceNetAdhocMatchingGetPoolStat",
)

ADHOC_ONLINE_EXTRA = (
    "sceNetAdhocPollSocket",
    "sceNetAdhocSetSocketAlert",
    "sceNetAdhocGetSocketAlert",
    "sceNetAdhocMatchingStart2",
)


def _adhoc_handler_name(api_name: str) -> str:
    assert api_name.startswith("sce"), api_name
    return f"h_{api_name[3:]}"


def pspsdk_adhoc_refusals() -> dict[str, tuple[str, str]]:
    """The public ad hoc surface (#1139 phase 0): NID -> (name, refusal code).

    Names are the tracked corpus's ``pspsdk-sourced`` entries (present in the pinned PSPSDK
    headers pspnet_adhoc.h, pspnet_adhocctl.h and pspnet_adhocmatching.h); each NID is
    recomputed from its name, so nothing here is copied from another project's table.
    """
    corpus = json.loads((ROOT / "tools" / "nid_corpus.json").read_text(encoding="utf-8"))
    names = [
        e["name"] for e in corpus["entries"]
        if e["class"] == "pspsdk-sourced" and e["name"].startswith("sceNetAdhoc")
    ]
    return {f"0x{nid_name_proof.nid_of(n):08x}": (n, "0x80010086") for n in names}


# -- Live memo (#4087) -----------------------------------------------------------------------
# build_manifest() and selftest_dispatched_nids() are pure functions of what they read, and the
# live tests rebuilt them per test (about 4 s and 18-21 s each). LIVE_MEMO computes each distinct
# input once. Its key is every input the build reads: the runtime HLE source text, the oracle
# documents, and the globals of hle_manifest, hle_sources and hle_registry_meta (the curated
# metadata). A test that patches one of them, or a file that changes within the run, therefore
# gets a fresh computation. Each caller gets its own copy of a result. The evidence-file reads
# go through hle_manifest's process-lifetime _EVIDENCE_FILE_CACHE, which predates this memo, so
# that cache is not a key input here.

_UNCACHED_BUILD_MANIFEST = hle_manifest.build_manifest
_UNCACHED_SELFTEST_DISPATCHED = hle_manifest.selftest_dispatched_nids
_KEY_EXCLUDED_GLOBALS = frozenset({"_EVIDENCE_FILE_CACHE"})


def _key_item(value: Any) -> Any:
    """A hashable stand-in for one module global. A hashable value is its own key: a callable or
    an object is compared by identity, and the key keeps it alive, so its id cannot be reused.
    An unhashable value (a dict, list or set) is keyed by its repr, which is its content."""
    try:
        hash(value)
    except TypeError:
        return repr(value)
    return value


def _globals_key(module: types.ModuleType) -> tuple[tuple[str, Any], ...]:
    return tuple(
        (name, _key_item(value))
        for name, value in sorted(vars(module).items())
        if not name.startswith("__")
        and name not in _KEY_EXCLUDED_GLOBALS
        and not isinstance(value, types.ModuleType)
    )


def live_inputs() -> tuple[Any, ...]:
    """Every input the manifest build reads, read now. A memo hit costs only these reads."""
    return (
        tuple(hle_manifest.runtime_hle_sources()),
        hle_manifest._read_optional(hle_manifest.PSP_ORACLE_MANIFEST),
        hle_manifest._read_optional(hle_manifest.ROOT / "docs" / "HARDWARE_ORACLE.md"),
        _globals_key(hle_manifest),
        _globals_key(hle_sources),
        _globals_key(meta),
    )


class LiveMemo:
    """Computes each distinct live input once; see the comment above."""

    def __init__(
        self,
        build: Callable[..., dict] = _UNCACHED_BUILD_MANIFEST,
        selftest: Callable[[str], set[int]] = _UNCACHED_SELFTEST_DISPATCHED,
    ) -> None:
        self._build = build
        self._selftest = selftest
        self._manifests: dict[tuple[Any, ...], str] = {}
        self._scans: dict[tuple[Any, ...], frozenset[int]] = {}
        self.builds = 0

    def build_manifest(self, source: str | None = None) -> dict:
        if source is not None:
            return self._build(source)
        key = live_inputs()
        blob = self._manifests.get(key)
        if blob is None:
            blob = json.dumps(self._build())
            self.builds += 1
            self._manifests[key] = blob
        return cast(dict, json.loads(blob))

    def selftest_dispatched_nids(self, selftest_text: str) -> set[int]:
        key = (selftest_text, _globals_key(hle_manifest))
        nids = self._scans.get(key)
        if nids is None:
            nids = frozenset(self._selftest(selftest_text))
            self._scans[key] = nids
        return set(nids)


LIVE_MEMO = LiveMemo()


def setUpModule() -> None:
    """Route the live calls of this module, and of the evidence chain and census inside
    hle_manifest, through LIVE_MEMO for the length of the run."""
    for patcher in (
        mock.patch.object(hle_manifest, "build_manifest", LIVE_MEMO.build_manifest),
        mock.patch.object(hle_manifest, "selftest_dispatched_nids", LIVE_MEMO.selftest_dispatched_nids),
        mock.patch.object(sys.modules[__name__], "build_manifest", LIVE_MEMO.build_manifest),
    ):
        patcher.start()
        unittest.addModuleCleanup(patcher.stop)


class LiveMemoTests(unittest.TestCase):
    """LIVE_MEMO builds each distinct input once and never serves a result for an input it has
    not seen (#4087). The uncached build and scan are the real functions."""

    def test_unchanged_inputs_build_once_and_each_caller_gets_its_own_copy(self) -> None:
        calls: list[int] = []

        def counting_build(source: str | None = None) -> dict:
            calls.append(1)
            return cast(dict, _UNCACHED_BUILD_MANIFEST())

        memo = LiveMemo(build=counting_build)
        first = memo.build_manifest()
        second = memo.build_manifest()
        self.assertEqual((len(calls), memo.builds), (1, 1))
        self.assertEqual(
            json.dumps(first, sort_keys=True),
            json.dumps(_UNCACHED_BUILD_MANIFEST(), sort_keys=True),
            "the memoised manifest differs from an uncached build of the same tree",
        )
        first["registrations"].clear()
        self.assertEqual(len(memo.build_manifest()["registrations"]), len(second["registrations"]))
        self.assertEqual(len(calls), 1)

    def test_a_source_that_changes_within_the_run_is_rebuilt(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-live-memo-") as tmp:
            unit = Path(tmp) / "unit.c"

            def sources() -> list[tuple[str, str]]:
                return [("unit.c", unit.read_text(encoding="utf-8"))]

            memo = LiveMemo(build=lambda source=None: {"seen": [text for _, text in sources()]})
            with mock.patch.object(hle_manifest, "runtime_hle_sources", side_effect=sources):
                unit.write_text("int a;\n", encoding="utf-8")
                self.assertEqual(memo.build_manifest()["seen"], ["int a;\n"])
                unit.write_text("int b;\n", encoding="utf-8")
                self.assertEqual(memo.build_manifest()["seen"], ["int b;\n"])
                unit.write_text("int a;\n", encoding="utf-8")
                self.assertEqual(memo.build_manifest()["seen"], ["int a;\n"])
            self.assertEqual(memo.builds, 2)

    def test_a_patched_metadata_global_is_rebuilt_and_restored(self) -> None:
        original = meta.PROFILE_ZERO_ISSUE
        memo = LiveMemo(build=lambda source=None: {"meta": meta.PROFILE_ZERO_ISSUE})
        self.assertEqual(memo.build_manifest()["meta"], original)
        with mock.patch.object(meta, "PROFILE_ZERO_ISSUE", "#0000"):
            self.assertEqual(memo.build_manifest()["meta"], "#0000")
        self.assertEqual(memo.build_manifest()["meta"], original)
        self.assertEqual(memo.builds, 2)

    def test_the_selftest_scan_is_keyed_on_the_text_it_reads(self) -> None:
        memo = LiveMemo()
        first = "(void)sr_syscall(&cpu, 0x11111111u);\n"
        second = "(void)sr_syscall(&cpu, 0x22222222u);\n"
        self.assertEqual(memo.selftest_dispatched_nids(first), {0x11111111})
        self.assertEqual(memo.selftest_dispatched_nids(second), {0x22222222})
        self.assertEqual(memo.selftest_dispatched_nids(first), {0x11111111})
        got = memo.selftest_dispatched_nids(first)
        got.add(0x99999999)
        self.assertEqual(memo.selftest_dispatched_nids(first), {0x11111111})


class ExtractionTests(unittest.TestCase):
    def test_synthetic_source_extracts_all_forms(self) -> None:
        regs = extract_registrations(SYNTH_SOURCE)
        self.assertEqual(
            [(r["nid"], r["name"], r["handler"], r["origin"]) for r in regs],
            [
                (0x10, "synthAlpha", "h_Alpha", "static"),
                (0x20, "synthBeta", "h_ok", "static"),
                (0x30, "__sceSas_ok", "h_ok", "sas_ok_loop"),
                (0x40, "__sceSas_ok", "h_ok", "sas_ok_loop"),
            ],
        )

    def test_explicit_unsupported_registration_preserves_the_error_code(self) -> None:
        source = """
static uint32_t h_ControlledUnsupported(CpuState *s) { (void)s; return 0x80010086u; }
static void sr_hle_register_unsupported(uint32_t nid, const char *name, uint32_t error) { }
static void init(void) {
    sr_hle_register_unsupported(0x00000050u, "synthUnavailable", 0x80010086u);
}
"""
        self.assertEqual(
            extract_registrations(source),
            [{
                "nid": 0x50,
                "name": "synthUnavailable",
                "handler": "h_ControlledUnsupported",
                "origin": "static_unsupported",
                "refusal_error": 0x80010086,
                "owner_file": None,
            }],
        )

    def test_unknown_registration_form_fails_closed(self) -> None:
        src = SYNTH_SOURCE + "\nstatic void late(void) { sr_hle_register(dynamic_nid, \"x\", h_Alpha); }\n"
        with self.assertRaises(ManifestError) as ctx:
            extract_registrations(src)
        self.assertIn("cannot account for", str(ctx.exception))

    def test_direct_register_entry_call_fails_closed(self) -> None:
        src = SYNTH_SOURCE + '\nstatic void late(void) { sr_hle_register_entry(0x00000090u, "x", h_Alpha, 0u); }\n'
        with self.assertRaises(ManifestError) as ctx:
            extract_registrations(src)
        self.assertIn("cannot account for", str(ctx.exception))

    def test_wrapper_forwarding_text_outside_the_wrappers_fails_closed(self) -> None:
        wrappers = (
            "\nvoid sr_hle_register(uint32_t nid, const char *name, HleFn fn) {\n"
            "    sr_hle_register_entry(nid, name, fn, 0u);\n"
            "}\n"
            "void sr_hle_register_unsupported(uint32_t nid, const char *name, uint32_t error) {\n"
            "    sr_hle_register_entry(nid, name, h_ControlledUnsupported, error);\n"
            "}\n"
        )
        extract_registrations(SYNTH_SOURCE + wrappers)
        for copied in (
            "static void helper(uint32_t nid, const char *name, HleFn fn) {\n"
            "    sr_hle_register_entry(nid, name, fn, 0u);\n"
            "}\n",
            "static void helper(uint32_t nid, const char *name, uint32_t error) {\n"
            "    sr_hle_register_entry(nid, name, h_ControlledUnsupported, error);\n"
            "}\n",
        ):
            with self.subTest(copied=copied.splitlines()[1].strip()):
                with self.assertRaises(ManifestError) as ctx:
                    extract_registrations(SYNTH_SOURCE + wrappers + copied)
                self.assertIn("cannot account for", str(ctx.exception))

    def test_duplicate_nid_fails(self) -> None:
        src = SYNTH_SOURCE.replace('0x00000020, "synthBeta"', '0x00000010, "synthBeta"')
        with self.assertRaises(ManifestError) as ctx:
            extract_registrations(src)
        self.assertIn("duplicate NID", str(ctx.exception))

    def test_undefined_handler_fails(self) -> None:
        src = SYNTH_SOURCE + '\nstatic void extra(void) { sr_hle_register(0x00000050, "synthGamma", h_Ghost); }\n'
        with self.assertRaises(ManifestError) as ctx:
            extract_registrations(src)
        self.assertIn("h_Ghost", str(ctx.exception))

    def test_string_literal_occurrences_are_ignored(self) -> None:
        src = SYNTH_SOURCE + '\nstatic const char *hint = "add sr_hle_register(0x%08xu, ...);";\n'
        regs = extract_registrations(src)
        self.assertEqual(len(regs), 4)

    def test_line_commented_registration_is_not_extracted(self) -> None:
        src = SYNTH_SOURCE + '\n// sr_hle_register(0x00000060, "synthDead", h_Alpha);\n'
        self.assertEqual(len(extract_registrations(src)), 4)

    def test_block_commented_registration_is_not_extracted(self) -> None:
        src = SYNTH_SOURCE + '\n/* retired:\n   sr_hle_register(0x00000061, "synthDead", h_Alpha);\n*/\n'
        self.assertEqual(len(extract_registrations(src)), 4)

    def test_if0_registration_is_not_extracted(self) -> None:
        src = SYNTH_SOURCE + (
            "\n#if 0\n"
            'static void dead(void) { sr_hle_register(0x00000062, "synthDead", h_Alpha); }\n'
            "#endif\n"
        )
        regs = extract_registrations(src)
        self.assertEqual([r["nid"] for r in regs], [0x10, 0x20, 0x30, 0x40])

    def test_else_branch_of_if0_is_live(self) -> None:
        src = SYNTH_SOURCE + (
            "\n#if 0\n"
            'static void dead(void) { sr_hle_register(0x00000063, "synthDead", h_Alpha); }\n'
            "#else\n"
            'static void live(void) { sr_hle_register(0x00000064, "synthLive", h_Alpha); }\n'
            "#endif\n"
        )
        regs = extract_registrations(src)
        self.assertIn(0x64, [r["nid"] for r in regs])
        self.assertNotIn(0x63, [r["nid"] for r in regs])

    def test_elif_branch_of_if0_is_live(self) -> None:
        src = SYNTH_SOURCE + (
            "\n#if 0\n"
            'static void dead(void) { sr_hle_register(0x00000066, "synthDead", h_Alpha); }\n'
            "#elif 1\n"
            'static void live(void) { sr_hle_register(0x00000067, "synthLive", h_Alpha); }\n'
            "#endif\n"
        )
        regs = extract_registrations(src)
        nids = [r["nid"] for r in regs]
        self.assertIn(0x67, nids)
        self.assertNotIn(0x66, nids)

    def test_elif_inside_nested_if0_stays_dead(self) -> None:
        src = SYNTH_SOURCE + (
            "\n#if 0\n"
            "#if SOMETHING\n"
            "#elif 1\n"
            'static void dead(void) { sr_hle_register(0x00000068, "synthDead", h_Alpha); }\n'
            "#endif\n"
            "#endif\n"
        )
        self.assertEqual(len(extract_registrations(src)), 4)

    def test_nested_conditionals_inside_if0_stay_dead(self) -> None:
        src = SYNTH_SOURCE + (
            "\n#if 0\n"
            "#ifdef ANYTHING\n"
            "#endif\n"
            'static void dead(void) { sr_hle_register(0x00000065, "synthDead", h_Alpha); }\n'
            "#endif\n"
        )
        self.assertEqual(len(extract_registrations(src)), 4)

    def test_comment_inside_sas_array_cannot_leak_nids(self) -> None:
        src = SYNTH_SOURCE.replace(
            "{ 0x00000030, 0x00000040 }",
            "{ 0x00000030, /* retired 0x00000099 */ 0x00000040 // old 0x000000aa\n }",
        )
        regs = extract_registrations(src)
        self.assertEqual(
            [r["nid"] for r in regs if r["origin"] == "sas_ok_loop"], [0x30, 0x40]
        )

    def test_comment_opener_inside_string_does_not_eat_code(self) -> None:
        src = SYNTH_SOURCE.replace(
            '"synthAlpha"', '"synth/*Alpha"'
        )
        regs = extract_registrations(src)
        self.assertEqual(regs[0]["name"], "synth/*Alpha")
        self.assertEqual(len(regs), 4)

    def test_char_literal_quote_does_not_derail_scanner(self) -> None:
        src = SYNTH_SOURCE.replace(
            "static void init(void) {",
            "static char q = '\"';\nstatic void init(void) {",
        )
        self.assertEqual(len(extract_registrations(src)), 4)


class RegisteredNidTests(unittest.TestCase):
    """The NID set the guest-module planner compares module exports against."""

    def test_every_registration_form_counts(self) -> None:
        source = SYNTH_SOURCE + """
static uint32_t h_ControlledUnsupported(CpuState *s) { (void)s; return 0x80010086u; }
static void sr_hle_register_unsupported(uint32_t nid, const char *name, uint32_t error) { }
static void more(void) {
    sr_hle_register_unsupported(0x00000050u, "synthUnavailable", 0x80010086u);
}
"""
        self.assertEqual(
            hle_manifest.registered_nids(source),
            frozenset({0x10, 0x20, 0x30, 0x40, 0x50}),
        )

    def test_commented_out_registration_is_not_registered(self) -> None:
        source = SYNTH_SOURCE.replace(
            'sr_hle_register(0x00000020, "synthBeta", h_ok);',
            '/* sr_hle_register(0x00000020, "synthBeta", h_ok); */',
        )
        self.assertNotIn(0x20, hle_manifest.registered_nids(source))

    def test_unaccounted_registration_fails_closed(self) -> None:
        source = SYNTH_SOURCE.replace(
            'sr_hle_register(0x00000020, "synthBeta", h_ok);',
            "sr_hle_register(table[i].nid, table[i].name, table[i].fn);",
        )
        with self.assertRaises(ManifestError):
            hle_manifest.registered_nids(source)

    def test_live_set_matches_the_manifest_extraction(self) -> None:
        live = hle_manifest.registered_nids()
        regs = extract_registrations(hle_manifest.runtime_hle_source())
        self.assertEqual(live, frozenset(r["nid"] for r in regs))
        origins = {r["origin"] for r in regs}
        self.assertIn("static", origins)
        self.assertIn("static_unsupported", origins)


class SubsystemOwnershipTests(unittest.TestCase):
    """Every registration sits in its subsystem's file (#307, invariant I1).

    tools/hle_registry_meta.py gives each NID a subsystem; the split gave each subsystem a
    file, src/rt/hle_<subsystem>.c. hle.c keeps the registration API and calls the
    subsystems' registration functions in order, and the infrastructure files register
    nothing. Before the split, hle.c owned 635 registrations and this failed.
    """

    def test_each_registration_sits_in_its_subsystem_file(self) -> None:
        for r in build_manifest()["registrations"]:
            with self.subTest(nid=r["nid"], name=r["name"]):
                self.assertEqual(r["owner_file"], f"src/rt/hle_{r['subsystem']}.c")

    def test_core_and_infrastructure_files_register_nothing(self) -> None:
        owners = {r["owner_file"] for r in build_manifest()["registrations"]}
        for relative in ("src/rt/hle.c", "src/rt/hle_host.c", "src/rt/hle_data.c", "src/rt/hle_route.c"):
            self.assertNotIn(relative, owners)

    def test_every_subsystem_file_registers(self) -> None:
        owners = {r["owner_file"] for r in build_manifest()["registrations"]}
        for subsystem in sorted(set(meta.SUBSYSTEM_BY_PREFIX.values())):
            self.assertIn(f"src/rt/hle_{subsystem}.c", owners)


class PowerRegistrationOwnershipTests(unittest.TestCase):
    """scePower and sceKernelPower NIDs are registered from src/rt/hle_power.c (issue #307).

    Their handlers live in hle_power.c, so the registrations do too: one obvious owner per
    NID. The NID set is pinned here rather than derived from the sources, so the test
    cannot pass by reading the old location. scePowerSetClockFrequency630 and
    scePowerCheckWlanCoexistenceClock joined when hle.c was split.
    """

    POWER_NIDS = frozenset({
        0x34F9C463, 0xFDB5BFE9, 0x478FE6F5, 0x737486F2, 0xEBD177D6, 0xD3075926,  # clock and low battery
        0xEADB1BD7, 0x3AEE7261, 0x090CCB3F, 0xEFD3C963,                          # sceKernelPower Lock/Unlock/Tick, scePowerTick
        0x04B7766E,                                                              # scePowerRegisterCallback
        0xDFA8BAF8, 0xDB9D28DD,                                                  # both spellings of UnregisterCallback
        0xD6D016EF, 0xCA3D34C1,                                                  # scePowerLock and scePowerUnlock
        0x2085D15D, 0x1E490401, 0x0AFD0D8B, 0x87440F5E,                          # battery and power online
        0xFEE03A2F, 0xBD681969, 0xEA382A27, 0xB1A52C83, 0x9BADB3EB,              # measured clock alias, Int and Float getters (PSP-3000 6.61 oracle 2026-10-15, PSP-HLE-POWER-001)
        0xB4432BC8, 0x8EFB3FA2, 0x843FBF43,                                      # charging status, battery life time, CPU clock setter (PSP-3000 6.61, 2026-10-24)
        0xB8D7B3FB,                                                              # scePowerSetBusClockFrequency (pspautotests power/freq.expected)
        0x469989AD, 0xA85880D0,                                                  # scePowerSetClockFrequency630 (PPSSPP c9e2afb6), WLAN coexistence clock (#307)
        0x23C31FFE, 0xFA97A599, 0xB3EDD801,                                      # scePowerVolatileMem Lock/TryLock/Unlock aliases (pspautotests power/volatile, #341)
    })

    def test_power_registrations_are_owned_by_hle_power_c(self) -> None:
        """The live manifest's owner_file puts exactly the power NIDs in hle_power.c."""
        owned = {
            r["nid"] for r in build_manifest()["registrations"] if r["owner_file"] == "src/rt/hle_power.c"
        }
        self.assertEqual(owned, {f"0x{n:08x}" for n in self.POWER_NIDS})

    def test_no_other_runtime_source_registers_a_power_nid(self) -> None:
        for relative, text in hle_manifest.runtime_hle_sources():
            if relative == "src/rt/hle_power.c":
                continue
            active = hle_manifest.active_source(text)
            registered = {
                int(m.group(1), 16)
                for m in re.finditer(
                    r"sr_hle_register(?:_unsupported)?\s*\(\s*0x([0-9a-fA-F]{1,8})[uU]?\s*,", active
                )
            }
            self.assertEqual(registered & self.POWER_NIDS, set(), relative)


class RegistrationOwnerFileTests(unittest.TestCase):
    """Every registration has exactly one owner file; none is registered outside the manifest.

    A NID registered from two runtime units is rejected by extract_registrations'
    duplicate check, pinned here per file. A registration call in a production file
    the manifest does not read is a NID with no owner at all, so the live tree must
    have none.
    """

    manifest: ClassVar[dict[str, Any]]

    @classmethod
    def setUpClass(cls) -> None:
        cls.manifest = build_manifest()

    def test_every_registration_has_a_composed_owner_file(self) -> None:
        composed = {path for path, _ in hle_manifest.runtime_hle_sources()}
        for r in self.manifest["registrations"]:
            self.assertIn(r["owner_file"], composed, f"{r['nid']} {r['name']} has no owner file")

    def test_live_production_tree_registers_only_from_composed_sources(self) -> None:
        composed = [path for path, _ in hle_manifest.runtime_hle_sources()]
        files = {
            p.relative_to(ROOT).as_posix(): p.read_text(encoding="utf-8")
            for p in sorted(hle_manifest.tracked_src_c_files())
        }
        self.assertEqual(hle_manifest.registration_calls_outside(files, composed), [])

    def test_tracked_src_c_files_excludes_untracked_files(self) -> None:
        """A local untracked .c file is not part of the tree the census checks.

        Built in a throwaway repository, so the run never writes into the checkout.
        """
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            (repo / "src" / "rt").mkdir(parents=True)
            (repo / "src" / "rt" / "tracked.c").write_text("int tracked;\n", encoding="utf-8")
            (repo / "src" / "rt" / "notes.h").write_text("int header;\n", encoding="utf-8")
            (repo / "src" / "rt" / "untracked.c").write_text(
                'static void probe(void) { sr_hle_register(0x00000099u, "probe", h_Probe); }\n',
                encoding="utf-8",
            )
            subprocess.run(["git", "init", "-q"], cwd=repo, check=True)
            subprocess.run(["git", "add", "src/rt/tracked.c", "src/rt/notes.h"], cwd=repo, check=True)
            with mock.patch.object(hle_manifest, "ROOT", repo):
                found = hle_manifest.tracked_src_c_files()
            self.assertEqual(found, [repo / "src" / "rt" / "tracked.c"])

    def test_nid_registered_from_two_runtime_units_is_rejected(self) -> None:
        a = (
            "static uint32_t h_A(CpuState *s) { (void)s; return 0; }\n"
            'static void init_a(void) { sr_hle_register(0x00000010u, "synthA", h_A); }\n'
        )
        b = (
            "static uint32_t h_B(CpuState *s) { (void)s; return 0; }\n"
            'static void init_b(void) { sr_hle_register(0x00000010u, "synthB", h_B); }\n'
        )
        sources = [("src/rt/hle.c", a), ("src/rt/hle_power.c", b)]
        with self.assertRaises(ManifestError) as ctx:
            extract_registrations("\n".join(text for _, text in sources), sources)
        self.assertIn("duplicate NID", str(ctx.exception))
        self.assertIn("0x00000010", str(ctx.exception))

    def test_registration_call_outside_the_composed_sources_is_reported(self) -> None:
        files = {
            "src/rt/hle.c": SYNTH_SOURCE,
            "src/rt/hle_fs.c": 'static void init_fs(void) {\n    sr_hle_register(0x00000070u, "synthFs", h_Fs);\n}\n',
        }
        self.assertEqual(hle_manifest.registration_calls_outside(files, ["src/rt/hle.c"]), ["src/rt/hle_fs.c:2"])

    def test_owner_file_follows_the_unit_each_call_sits_in(self) -> None:
        a = (
            "static uint32_t h_A(CpuState *s) { (void)s; return 0; }\n"
            'static void init_a(void) { sr_hle_register(0x00000010u, "synthA", h_A); }\n'
        )
        b = (
            "static uint32_t h_B(CpuState *s) { (void)s; return 0; }\n"
            'static void init_b(void) { sr_hle_register(0x00000020u, "synthB", h_B); }\n'
        )
        sources = [("src/rt/a.c", a), ("src/rt/b.c", b)]
        regs = extract_registrations("\n".join(text for _, text in sources), sources)
        self.assertEqual(
            [(r["nid"], r["owner_file"]) for r in regs], [(0x10, "src/rt/a.c"), (0x20, "src/rt/b.c")]
        )

    def test_sources_must_be_the_text_that_is_extracted(self) -> None:
        with self.assertRaises(ValueError):
            extract_registrations(SYNTH_SOURCE, [("src/rt/hle.c", "static void other(void) {}\n")])


class RegistrationSubsystemTests(unittest.TestCase):
    """Every registration has exactly one subsystem owner for the HLE split (#307).

    tools/hle_registry_meta.py SUBSYSTEM_BY_PREFIX decides it by longest prefix.
    The manifest fails closed on a registration no key claims, on a key that
    decides nothing, and on a subsystem outside SUBSYSTEMS.
    """

    manifest: ClassVar[dict[str, Any]]
    raw_regs: ClassVar[list[dict[str, Any]]]

    @classmethod
    def setUpClass(cls) -> None:
        cls.manifest = build_manifest()
        cls.raw_regs = extract_registrations(hle_manifest.runtime_hle_source())

    def test_every_registration_has_exactly_one_known_subsystem(self) -> None:
        for r in self.manifest["registrations"]:
            subsystem = r.get("subsystem")
            self.assertIsInstance(subsystem, str, f"{r['nid']} {r['name']} has no subsystem")
            self.assertIn(subsystem, meta.SUBSYSTEMS, f"{r['nid']} {r['name']} has unknown subsystem {subsystem!r}")

    def test_no_prefix_is_written_twice(self) -> None:
        """A dict literal keeps only the last value of a repeated key, so one prefix could name two subsystems."""
        tree = ast.parse((ROOT / "tools" / "hle_registry_meta.py").read_text(encoding="utf-8"))
        literals = [
            node.value
            for node in tree.body
            if isinstance(node, ast.Assign)
            and any(isinstance(t, ast.Name) and t.id == "SUBSYSTEM_BY_PREFIX" for t in node.targets)
        ]
        self.assertEqual(len(literals), 1, "SUBSYSTEM_BY_PREFIX must be one dict literal")
        self.assertIsInstance(literals[0], ast.Dict)
        dictionary = cast(ast.Dict, literals[0])
        keys = [cast(str, k.value) for k in dictionary.keys if isinstance(k, ast.Constant)]
        self.assertEqual(len(keys), len(dictionary.keys), "every SUBSYSTEM_BY_PREFIX key must be a string literal")
        repeated = sorted({k for k in keys if keys.count(k) > 1})
        self.assertEqual(repeated, [], f"SUBSYSTEM_BY_PREFIX keys written more than once: {repeated}")

    def test_the_longest_prefix_decides(self) -> None:
        self.assertEqual(hle_manifest.subsystem_for("sceAudioChReserve"), "audio")
        self.assertEqual(hle_manifest.subsystem_for("sceAudiocodecDecode"), "videocodec")
        self.assertEqual(hle_manifest.subsystem_for("sceKernelPowerLock"), "power")
        self.assertEqual(hle_manifest.subsystem_for("sceKernelLockLwMutexCB"), "kernel_sync")
        self.assertEqual(hle_manifest.subsystem_for("_sceKernelLockLwMutex"), "kernel_sync")
        self.assertEqual(hle_manifest.subsystem_for("__sceSasCore"), "audio")
        self.assertEqual(hle_manifest.subsystem_for("sceKernelDelaySysClockThreadCB"), "kernel_thread")
        self.assertIsNone(hle_manifest.subsystem_for("synthUnowned"))

    def test_every_hle_power_c_registration_is_in_the_power_subsystem(self) -> None:
        """The one unit already split out agrees with the map."""
        by_owner = {r["name"]: r["subsystem"] for r in self.manifest["registrations"]
                    if r["owner_file"] == "src/rt/hle_power.c"}
        self.assertTrue(by_owner)
        self.assertEqual({name: "power" for name in by_owner}, by_owner)

    def test_registration_no_prefix_claims_fails_closed(self) -> None:
        trimmed = {k: v for k, v in meta.SUBSYSTEM_BY_PREFIX.items() if k != "sceUmd"}
        with mock.patch.object(meta, "SUBSYSTEM_BY_PREFIX", trimmed):
            with self.assertRaises(ManifestError) as ctx:
                hle_manifest.validate_meta(self.raw_regs)
        self.assertIn("no SUBSYSTEM_BY_PREFIX key claims", str(ctx.exception))
        self.assertIn("sceUmdActivate", str(ctx.exception))

    def test_prefix_that_decides_no_registration_is_stale(self) -> None:
        with mock.patch.dict(meta.SUBSYSTEM_BY_PREFIX, {"sceSynthNoSuchModule": "io"}):
            with self.assertRaises(ManifestError) as ctx:
                hle_manifest.validate_meta(self.raw_regs)
        self.assertIn("sceSynthNoSuchModule", str(ctx.exception))

    def test_subsystem_outside_the_closed_set_fails(self) -> None:
        with mock.patch.dict(meta.SUBSYSTEM_BY_PREFIX, {"sceUmd": "umd_typo"}):
            with self.assertRaises(ManifestError) as ctx:
                hle_manifest.validate_meta(self.raw_regs)
        self.assertIn("umd_typo", str(ctx.exception))


class LiveManifestTests(unittest.TestCase):
    manifest: ClassVar[dict[str, Any]]
    regs: ClassVar[dict[int, dict[str, Any]]]

    @classmethod
    def setUpClass(cls) -> None:
        cls.manifest = build_manifest()
        cls.regs = {int(r["nid"], 16): r for r in cls.manifest["registrations"]}

    def test_extraction_scale_matches_hle_c(self) -> None:
        """Every live registration is now an individually named static call.

        hle.c once registered the SAS ADSR/reverb/output setters through an
        anonymous ``sas_ok[]`` NID array whose entries all shared the generic
        ``__sceSas_ok`` label. Issue #75 replaced that loop with one named
        registration per NID so the manifest is truthful per NID, so no live
        registration carries the ``sas_ok_loop`` origin any more. The extractor
        still supports the form -- ``ExtractionTests`` covers it against
        synthetic sources -- because nothing guarantees it will not reappear.
        """
        self.assertGreaterEqual(len(self.regs), 300)
        origins = {r["origin"] for r in self.manifest["registrations"]}
        self.assertEqual(origins, {"static", "static_unsupported"})

    #: Registrations whose *name* the generated table assigns to a *different*
    #: NID. Each entry is live semantic debt: nid -> (name, canonical nid,
    #: tracking issue).
    #:
    #: Unlike a mislabelled NID -- wrong name, right NID -- this class is
    #: invisible to the nid_names.h cross-check, which looks names up *by NID*
    #: and so simply misses a NID that is not in the table at all.
    #:
    #: sceAtracGetChannel (0x31668bba -> 0x31668baa) was a member and was
    #: corrected: a single-nibble slip whose canonical value the table already
    #: carried, so the fix was mechanical. The sceUtilityLoadModule and
    #: sceUtilityUnloadModule aliases 0x2a6117a5 and 0x1579a30a were members
    #: until #1393 dropped them: neither is SHA-1 derivable from its name, and
    #: neither appears in the PPSSPP-seeded corpus behind nid_names.h or in the
    #: pspsdk libpsputility stubs, which bind only 0x2a2b3de0 and 0xe49bfe92.
    #: A title importing either alias now meets the unknown-NID path.
    #: Absence from the table is not by itself proof a NID is fabricated, so a
    #: future member needs that kind of evidence before it is removed.
    REVERSE_NID_DEBT: dict[int, tuple[str, int, int]] = {}

    def test_no_new_registration_contradicts_the_canonical_table_by_name(self) -> None:
        """Fail closed on registrations the canonical table assigns elsewhere.

        Balanced exactly, in the same spirit as ``meta.WAIVERS``: a newly
        introduced contradiction fails, and so does an entry that no longer
        reproduces, so a fix must retire its record in the same change.
        """
        table_path = ROOT / "src" / "rt" / "nid_names.h"
        table: dict[int, str] = {}
        for m in re.finditer(
            r"\{0x([0-9a-fA-F]{8})u,\s*\"([^\"]+)\"\}",
            table_path.read_text(encoding="utf-8"),
        ):
            table[int(m.group(1), 16)] = m.group(2)
        # A parser that silently yields nothing would make every check below
        # vacuously pass -- the exact fail-open this guard exists to prevent.
        self.assertGreater(len(table), 1000, "nid_names.h parsed implausibly few entries")

        nids_by_name: dict[str, set[int]] = {}
        for nid, name in table.items():
            nids_by_name.setdefault(name, set()).add(nid)

        observed: dict[int, str] = {}
        for r in self.manifest["registrations"]:
            nid = int(r["nid"], 16)
            canonical_nids = nids_by_name.get(r["name"])
            # A name absent from the table carries no claim either way; only a
            # name the table *does* know, under some other NID, is a finding.
            if canonical_nids and nid not in canonical_nids:
                observed[nid] = r["name"]

        self.assertEqual(
            observed,
            {nid: name for nid, (name, _, _) in self.REVERSE_NID_DEBT.items()},
            "a registration's name is assigned to a different NID by "
            "src/rt/nid_names.h; correct the NID, or record it in "
            "REVERSE_NID_DEBT with its tracking issue",
        )
        for nid, (name, canonical_nid, _issue) in self.REVERSE_NID_DEBT.items():
            self.assertEqual(nids_by_name[name], {canonical_nid})
            self.assertNotIn(nid, table)

    def test_utility_module_loaders_register_only_their_canonical_nids(self) -> None:
        """Regression for #1393: no alias NID routes the module loaders."""
        loaders = {
            nid: r["name"]
            for nid, r in self.regs.items()
            if r["name"] in ("sceUtilityLoadModule", "sceUtilityUnloadModule")
        }
        self.assertEqual(
            loaders,
            {0x2A2B3DE0: "sceUtilityLoadModule", 0xE49BFE92: "sceUtilityUnloadModule"},
        )
        for nid, name in loaders.items():
            digest = hashlib.sha1(name.encode("ascii")).digest()
            self.assertEqual(int.from_bytes(digest[:4], "little"), nid)

    def test_lock_mutex_cb_is_partial_on_its_one_measured_cell(self) -> None:
        """#2807: sceKernelLockMutexCB is reviewed for the mutex-interrupt-context cell of PSP-MUTEX-001 only."""
        nid, handler = 0x5BF4DD27, "h_LockMutexCB"
        cell, guest_handler = "test_lock_mutex_cb_refused_in_vblank_subintr", "mutex_intr_subintr_fn"
        registration = self.regs[nid]
        self.assertEqual(registration["name"], "sceKernelLockMutexCB")
        self.assertEqual(registration["handler"], handler)
        self.assertEqual(registration["classification"], "dedicated")
        self.assertEqual(registration["status"], "partial")
        evidence = meta.HANDLER_EVIDENCE[handler]
        self.assertEqual(
            evidence,
            [
                "docs/HARDWARE_ORACLE.md (PSP-MUTEX-001: mutex-interrupt-context)",
                f"tests/native/hle_thread_selftest.c:{cell}",
            ],
        )
        self._assert_cited_cells_are_manifest_cells(evidence)
        record = next(
            row
            for row in json.loads(hle_manifest.PSP_ORACLE_MANIFEST.read_text(encoding="utf-8"))["tests"]
            if row["id"] == "PSP-MUTEX-001"
        )
        self.assertIn("sceKernelLockMutexCB", record["apis"])
        self.assertEqual(record["hardware_evidence"], "MEASURED")
        # The limitation names the one cell, its launch, and what stays unmeasured.
        limitation = meta.HANDLER_LIMITATIONS[handler]
        for needle in (
            "one cell only", "0x80020064", "VBLANK sub-interrupt handler", "20 of 20",
            "one acceptance-eligible launch", "callback delivery", "mutex-timeout-quanta",
            "discards the return code", "timeout word and elapsed time", "slots 13 and 14",
            "does not qualify timeout behavior", "runtime check",
        ):
            self.assertIn(needle, limitation)
        # The guest handler enters the NID through sr_syscall with its named constant, and the
        # cell delivers that handler through the production sub-interrupt path.
        source = hle_manifest.SELFTEST_C.read_text(encoding="utf-8")
        self.assertIn(nid, hle_manifest.selftest_dispatched_nids(source))
        define = _matched(
            re.search(r"^#define NID_MUTEX_INTR_LOCK_MUTEX_CB[ \t]+0x5bf4dd27u$", source, re.MULTILINE)
        ).group(0)
        handler_body = _matched(
            re.search(
                rf"^static void {guest_handler}\(CpuState \*cpu\) \{{\n.*?^\}}\n", source, re.MULTILINE | re.DOTALL
            )
        ).group(0)
        self.assertIn(nid, hle_manifest.selftest_dispatched_nids(f"{define}\n{handler_body}"))
        self.assertIn("sched_is_intr_context()", handler_body)
        body = _matched(
            re.search(rf"^static void {cell}\(void\) \{{\n.*?^\}}\n", source, re.MULTILINE | re.DOTALL)
        ).group(0)
        for needle in (
            "sr_hle_init();",
            f"sr_test_register_guest_fn(MUTEX_INTR_HANDLER_ENTRY, {guest_handler});",
            "sr_syscall(&cpu, NID_SCE_KERNEL_REGISTER_SUBINTR)",
            "sr_syscall(&cpu, NID_SCE_KERNEL_CPU_RESUME_INTR)",
            "sched_raise_interrupt(SCHED_INTR_VBLANK);",
            "MUTEX_INTR_ILLEGAL_CONTEXT",
            "PSP-MUTEX-001 mutex-interrupt-context, 20 of 20 trials",
        ):
            self.assertIn(needle, body)
        self.assertRegex(source, r"(?m)^#define MUTEX_INTR_ILLEGAL_CONTEXT[ \t]+0x80020064u$")
        self.assertRegex(source, r"(?m)^#define MUTEX_INTR_TRIALS[ \t]+20$")
        # sceKernelDeleteMutex is in the record's API list only as probe teardown: the probe
        # discards every DeleteMutex result and no case deletes a mutex with a waiter, so its
        # status may not cite this record.
        self.assertEqual(self.regs[0xF8170FBE]["handler"], "h_DeleteMutex")
        self.assertFalse(any("PSP-MUTEX-001" in item for item in meta.HANDLER_EVIDENCE["h_DeleteMutex"]))

    def test_measured_single_imports_are_partial_on_their_cells(self) -> None:
        """#2807: four single handlers are reviewed on the cells a MEASURED record publishes a result for."""
        records = {
            row["id"]: row
            for row in json.loads(hle_manifest.PSP_ORACLE_MANIFEST.read_text(encoding="utf-8"))["tests"]
        }
        source = hle_manifest.SELFTEST_C.read_text(encoding="utf-8")
        dispatched = hle_manifest.selftest_dispatched_nids(source)
        expected = {
            "h_GetTlsAddr": (
                {0xFA835CDE: "sceKernelGetTlsAddr"},
                "PSP-SAFE-SCALAR-001",
                "tls-addr-normal, tls-status-normal, tls-addr-high, tls-status-high, tls-addr-high-2, tls-thread",
                ["test_psp_measured_safe_scalar_tls_20261117"],
                (
                    "PSP-SAFE-SCALAR-001 TLS cells only", "0x100-aligned", "the same address",
                    "3 of 4 blocks free", "boot 221", "86279e852", "both partition layouts",
                    "never an address", "zero-fills", "every block is held", "interrupt context",
                ),
            ),
            "h_WlanOn": (
                {0xD7763699: "sceWlanGetSwitchState", 0x93440B11: "sceWlanDevIsPowerOn"},
                "PSP-KERNEL-SEM-001",
                "wlan-state",
                ["test_wlan_state_with_the_switch_on"],
                (
                    "wlan-state cell only", "the two NIDs this handler serves", "return 1",
                    "switch on", "boot 84", "0c3cf0da", "game context", "with the switch off",
                    "wlan_switch", "XMB context",
                ),
            ),
            "h_DcacheWritebackAll": (
                {0x79D1C3FA: "sceKernelDcacheWritebackAll"},
                "PSP-CACHE-001",
                "cache-wball",
                ["test_dcache_writeback_all_cached_store_reaches_the_uncached_alias"],
                (
                    "cache-wball cell only", "0xDEADBEEF", "uncached alias", "f6ccfb33", "f2d6c91a",
                    "discards the call's return value", "one coherent array", "named stop",
                ),
            ),
            "h_IoIoctl": (
                {0x63632449: "sceIoIoctl"},
                "PSP-HLE-IO-SEEK-001",
                "io-seek-ms-*, io-seek-umd-*",
                ["test_io_memory_stick_cells_through_syscall", "test_io_ioctl_disc0_seek_range_and_position"],
                (
                    "PSP-HLE-IO-SEEK-001 and PSP-HLE-IO-OPEN-001 only", "0x80020325", "0x80010005", "writes only the low out word",
                    "boot 156", "59520eb0", "runtime checks", "PPSSPP-derived", "sceIoIoctlAsync",
                ),
            ),
        }
        for handler, (nids, record_id, cells_text, cells, needles) in expected.items():
            with self.subTest(handler=handler):
                record = records[record_id]
                self.assertEqual(record["hardware_evidence"], "MEASURED")
                # Metadata is per handler: these are every NID the handler serves.
                self.assertEqual({nid for nid, reg in self.regs.items() if reg["handler"] == handler}, set(nids))
                for nid, name in nids.items():
                    registration = self.regs[nid]
                    self.assertEqual(registration["name"], name)
                    self.assertEqual(registration["classification"], "dedicated")
                    self.assertEqual(registration["status"], "partial")
                    self.assertIn(name, record["apis"])
                    self.assertIn(nid, dispatched)
                evidence = meta.HANDLER_EVIDENCE[handler]
                self.assertEqual(
                    evidence,
                    [
                        f"docs/HARDWARE_ORACLE.md ({record_id}: {cells_text})",
                        *(["docs/HARDWARE_ORACLE.md (PSP-HLE-IO-OPEN-001: io-ioctl-ms-*)"]
                          if handler == "h_IoIoctl" else []),
                        *(f"tests/native/hle_thread_selftest.c:{cell}" for cell in cells),
                    ],
                )
                self._assert_cited_cells_are_manifest_cells(evidence)
                limitation = meta.HANDLER_LIMITATIONS[handler]
                for needle in (*needles, "one PSP-3000", "acceptance-eligible", "not reviewed here", "(#2807)"):
                    self.assertIn(needle, limitation)

        def body(cell: str) -> str:
            return _matched(
                re.search(rf"^static void {cell}\(void\) \{{\n.*?^\}}\n", source, re.MULTILINE | re.DOTALL)
            ).group(0)

        def define(name: str, value: str) -> str:
            return _matched(re.search(rf"^#define {name}[ \t]+{value}$", source, re.MULTILINE)).group(0)

        # Each new cell, cut out with its named NID constants, dispatches exactly the NIDs it
        # covers through sr_syscall and asserts the record's published results.
        wlan = body("test_wlan_state_with_the_switch_on")
        self.assertEqual(
            hle_manifest.selftest_dispatched_nids(
                "\n".join(
                    [
                        define("NID_WLAN_GET_SWITCH_STATE", "0xd7763699u"),
                        define("NID_WLAN_DEV_IS_POWER_ON", "0x93440b11u"),
                        wlan,
                    ]
                )
            ),
            {0xD7763699, 0x93440B11},
        )
        self.assertLess(
            wlan.index("sr_syscall(&cpu, NID_WLAN_GET_SWITCH_STATE)"),
            wlan.index("sr_syscall(&cpu, NID_WLAN_DEV_IS_POWER_ON)"),
        )
        for needle in ("sysreg_restart();", "switch_state == 1u", "power_on == 1u", "PSP-KERNEL-SEM-001"):
            self.assertIn(needle, wlan)

        wball = body("test_dcache_writeback_all_cached_store_reaches_the_uncached_alias")
        self.assertEqual(
            hle_manifest.selftest_dispatched_nids(
                "\n".join([define("NID_DCACHE_WRITEBACK_ALL", "0x79d1c3fau"), wball])
            ),
            {0x79D1C3FA},
        )
        self.assertRegex(source, r"(?m)^#define DCACHE_WBALL_UNCACHED_BIT[ \t]+0x40000000u$")
        self.assertRegex(source, r"(?m)^#define DCACHE_WBALL_WORD[ \t]+0xdeadbeefu$")
        self.assertLess(
            wball.index("MEM_W32(DCACHE_WBALL_BUFFER + 4u, DCACHE_WBALL_WORD);"),
            wball.index("sr_syscall(&cpu, NID_DCACHE_WRITEBACK_ALL)"),
        )
        for needle in (
            "sr_hle_test_unmodelled_stops() == stops",
            "MEM_R32((DCACHE_WBALL_BUFFER + 4u) | DCACHE_WBALL_UNCACHED_BIT) == DCACHE_WBALL_WORD",
        ):
            self.assertIn(needle, wball)

        disc0 = body("test_io_ioctl_disc0_seek_range_and_position")
        self.assertIn(define("NID_IO_IOCTL_DISC0", "0x63632449u"), source)
        self.assertRegex(source, r"(?m)^#define IOCTL_DISC0_OUT_OF_RANGE[ \t]+0x80010005u$")
        self.assertEqual(disc0.count("sr_syscall(&cpu, NID_IO_IOCTL_DISC0)"), 2)
        for needle in (
            '"disc0:/UMD_DATA.BIN", 0x0001u',
            "{-1, IOCTL_DISC0_OUT_OF_RANGE,",
            "{2048, 0u,",
            "{2049, IOCTL_DISC0_OUT_OF_RANGE,",
            "cpu.r[5] = IOCTL_DISC0_SEEK; cpu.r[6] = MS_CELL_IOCTL_IN; cpu.r[7] = 16u;",
            "cpu.r[8] = MS_CELL_IOCTL_OUT; cpu.r[9] = 8u;",
            "MEM_R32(MS_CELL_IOCTL_OUT + 4u) == IOCTL_DISC0_SENTINEL",
            "runtime check, not a published value",
        ):
            self.assertIn(needle, disc0)
        memory_stick = body("test_io_memory_stick_cells_through_syscall")
        for needle in (
            "ms_cell_ioctl(fd, 0x01010005u, MS_CELL_IOCTL_IN, 16u, 0u, 0u) ==",
            "MS_IOCTL_INVALID = 0x80020325u",
            "{0x01020007u, 8u, 8u, 8u,",
            "{0x01030008u, 4u, 0u, 0u,",
        ):
            self.assertIn(needle, memory_stick)

        get_addr = _matched(
            re.search(
                r"^static uint32_t selftest_tlspl_get_addr\(uint32_t uid\) \{\n.*?^\}\n", source, re.MULTILINE | re.DOTALL
            )
        ).group(0)
        self.assertEqual(
            hle_manifest.selftest_dispatched_nids("\n".join([define("NID_TLSPL_GET_ADDR", "0xfa835cdeu"), get_addr])),
            {0xFA835CDE},
        )
        tls = body("test_psp_measured_safe_scalar_tls_20261117")
        self.assertGreaterEqual(tls.count("selftest_tlspl_get_addr("), 7)
        for needle in (
            "a_normal - lo_head == 0x100u",
            "hi_head - a_high == 0x400u",
            "hi_head - a_high2 == 0x800u && a_high2 - a_high == 0xfffffc00u",
            "b_normal - a_normal == 0x100u && b_high - a_high == 0x100u",
            "selftest_tlspl_get_addr(normal) == a_normal",
            "sstls_status_is(normal, 0u, 0u)",
        ):
            self.assertIn(needle, tls)

        # The HARDWARE_ORACLE.md rows of PSP-DISPLAY-004 publish no sceDisplayGetCurrentHcount word,
        # so its status rests on the PSPAutotests recording alone and says so.
        self.assertIn("sceDisplayGetCurrentHcount", records["PSP-DISPLAY-004"]["apis"])
        self.assertFalse(any("PSP-DISPLAY-004" in e for e in meta.HANDLER_EVIDENCE["h_DisplayGetCurrentHcount"]))
        self.assertIn("publishes no line value", meta.HANDLER_LIMITATIONS["h_DisplayGetCurrentHcount"])

    def test_sce_atrac_get_channel_uses_the_canonical_nid(self) -> None:
        """Regression for the 0x31668bba -> 0x31668baa transcription fix."""
        self.assertNotIn(0x31668BBA, self.regs)
        self.assertEqual(self.regs[0x31668BAA]["name"], "sceAtracGetChannel")

    def test_sas_registry_routes_canonical_nids_to_distinct_handlers(self) -> None:
        """The SAS NID table must preserve each public signature's handler shape."""
        expected = {
            0x019B25EB: "h_SasSetADSR",
            0x07F58C24: "h_SasGetAllEnvelopeHeights",
            0x267A6DD2: "h_SasRevParam",
            0x2C8E6AB3: "h_SasGetPauseFlag",
            0x33D4AB37: "h_SasRevType",
            0x42778A9F: "h_SasInit",
            0x440CA7D8: "h_SasSetVolume",
            0x4AA9EAD6: "h_SasSetVoiceATRAC3",
            0x50A14DFC: "h_SasCoreWithMix",
            0x5F9529F6: "h_SasSetSL",
            0x68A46B95: "h_SasGetEndFlag",
            0x7497EA85: "h_SasConcatenateATRAC3",
            0x74AE582A: "h_SasGetEnvelopeHeight",
            0x76F01ACA: "h_SasSetKeyOn",
            0x787D04D5: "h_SasSetPause",
            0x99944089: "h_SasSetVoice",
            0x9EC3676A: "h_SasSetADSRmode",
            0xA0CF2FA4: "h_SasSetKeyOff",
            0xA232CBE6: "h_SasUnsupportedVoice",
            0xA3589D81: "h_SasCore",
            0xAD84D37F: "h_SasSetPitch",
            0xB7660A23: "h_SasSetNoise",
            0xBD11B7C2: "h_SasGetGrain",
            0xCBCD4F79: "h_SasSetSimpleADSR",
            0xD1E0A01E: "h_SasSetGrain",
            0xD5A229C9: "h_SasRevEVOL",
            0xD5EBBBCD: "h_SasUnsupportedVoice",
            0xE175EF66: "h_SasGetOutputmode",
            0xE1CD9561: "h_SasSetVoicePCM",
            0xE855BF76: "h_SasSetOutputmode",
            0xF6107F00: "h_SasUnsetATRAC3",
            0xF983B186: "h_SasRevVON",
        }
        sas = {
            nid: r for nid, r in self.regs.items() if r["name"].startswith("__sceSas")
        }
        self.assertEqual(set(sas), set(expected))
        self.assertEqual({nid: r["handler"] for nid, r in sas.items()}, expected)
        self.assertNotIn(0xD5EBBCDC, sas)
        self.assertEqual(sas[0x33D4AB37]["name"], "__sceSasRevType")
        self.assertEqual(sas[0x9EC3676A]["name"], "__sceSasSetADSRmode")
        self.assertNotEqual(sas[0x33D4AB37]["handler"], sas[0xB7660A23]["handler"])
        self.assertNotEqual(sas[0x9EC3676A]["handler"], sas[0xCBCD4F79]["handler"])
        self.assertTrue(all(r["handler"] != "h_ok" for r in sas.values()))

    def test_sas_envelope_setters_are_partial_on_their_psp_sas_002_cells(self) -> None:
        """#2807: SetADSRmode, SetADSR and SetSL are reviewed on the PSP-SAS-002 cells they reproduce only."""
        from psp_oracle import parse_golden

        cells = ("test_sas_adsr_mode_psp_sas_002_table", "test_sas_adsr_psp_sas_002_curve_runs")
        graduated = {
            0x9EC3676A: (
                "__sceSasSetADSRmode", "h_SasSetADSRmode", "NID_SAS_ADSR_SET_MODE", "sas_adsr_set_mode",
                ("0x80420013", "top bit", "baseline's heights", "mask 1", "release-only mask",
                 "0x00a76d9d", "224", "key-on delay"),
            ),
            0x019B25EB: (
                "__sceSasSetADSR", "h_SasSetADSR", "NID_SAS_ADSR_SET_RATES", "sas_adsr_set_rates",
                ("mask 0xf", "0x00400000, 0x00100000, 0, 0x00100000", "0x30000000", "refusals",
                 "key-on delay"),
            ),
            0x5F9529F6: (
                "__sceSasSetSL", "h_SasSetSL", "NID_SAS_ADSR_SET_SL", "sas_adsr_set_level",
                ("0x20000000", "0x30000000", "0x30080000", "a linear decay ends at the first step at or below the level",
                 "the DIRECT decay keeps PPSSPP's rule", "0x2ff00000"),
            ),
        }
        record = next(
            row
            for row in json.loads(hle_manifest.PSP_ORACLE_MANIFEST.read_text(encoding="utf-8"))["tests"]
            if row["id"] == "PSP-SAS-002"
        )
        self.assertEqual(record["hardware_evidence"], "MEASURED")
        self.assertIn("acceptance-eligible", record["measurement_note"])
        self.assertIn("06a6c942c", record["measurement_note"])
        source = hle_manifest.SELFTEST_C.read_text(encoding="utf-8")
        dispatched = hle_manifest.selftest_dispatched_nids(source)
        for nid, (name, handler, constant, helper, needles) in graduated.items():
            with self.subTest(handler=handler):
                registration = self.regs[nid]
                self.assertEqual(registration["name"], name)
                self.assertIn(name, record["apis"])
                self.assertEqual(registration["handler"], handler)
                self.assertEqual(registration["classification"], "dedicated")
                self.assertEqual(registration["status"], "partial")
                evidence = meta.HANDLER_EVIDENCE[handler]
                self.assertEqual(
                    evidence,
                    [
                        "docs/HARDWARE_ORACLE.md (PSP-SAS-002: sas-adsr-*)",
                        *(f"tests/native/hle_thread_selftest.c:{cell}" for cell in cells),
                    ],
                )
                self._assert_cited_cells_are_manifest_cells(evidence)
                limitation = meta.HANDLER_LIMITATIONS[handler]
                for needle in (
                    "measured cells only", "acceptance-eligible launch", "PSP-3000", "6.61", "06a6c942c",
                    "voice 0", "before KeyOn", "unmeasured", "not reviewed here", "(#2807)", *needles,
                ):
                    self.assertIn(needle, limitation)
                # Every case id the limitation names is one the sas-adsr stream registers.
                for case in re.findall(r"sas-adsr-[a-z0-9-]+", limitation):
                    self.assertIn(case, parse_golden.SAS_ADSR_CASES)
                # The NID is entered through sr_syscall with its named constant, in the helper the
                # replay uses, and the selftest credits it.
                define = _matched(
                    re.search(rf"^#define {constant}[ \t]+0x{nid:08x}u$", source, re.MULTILINE)
                ).group(0)
                body = _matched(
                    re.search(rf"^static uint32_t {helper}\(CpuState \*cpu, .*?^\}}\n", source,
                              re.MULTILINE | re.DOTALL)
                ).group(0)
                self.assertIn(f"sr_syscall(cpu, {constant})", body)
                self.assertEqual(hle_manifest.selftest_dispatched_nids(f"{define}\n{body}"), {nid})
                self.assertIn(nid, dispatched)
        # Both cells run from the selftest's main and replay the probe through production dispatch.
        for cell in cells:
            body = _matched(
                re.search(rf"^static void {cell}\(void\) \{{\n.*?^\}}\n", source, re.MULTILINE | re.DOTALL)
            ).group(0)
            self.assertIn("sas_adsr_cell_begin(&cpu);", body)
            self.assertRegex(source, rf"(?m)^    {cell}\(\);$")
        self.assertIn("sr_hle_init();", _matched(
            re.search(r"^static void sas_adsr_cell_begin\(CpuState \*cpu\) \{\n.*?^\}\n", source,
                      re.MULTILINE | re.DOTALL)
        ).group(0))
        self.assertRegex(source, r"(?m)^#define SAS_ADSR_BOUND_HEIGHT[ \t]+0x30000000u$")
        # The probe reads heights and flags. The Core return comes from sas-mix.
        for nid, name, handler in (
            (0xCBCD4F79, "__sceSasSetSimpleADSR", "h_SasSetSimpleADSR"),
            (0x74AE582A, "__sceSasGetEnvelopeHeight", "h_SasGetEnvelopeHeight"),
            (0xA3589D81, "__sceSasCore", "h_SasCore"),
        ):
            with self.subTest(handler=handler):
                self.assertIn(name, record["apis"])
                self.assertIn("PSP-SAS-003" if handler == "h_SasCore" else "PSP-SAS-002",
                              " ".join(meta.HANDLER_EVIDENCE[handler]))
                self.assertEqual(self.regs[nid]["handler"], handler)
                self.assertEqual(self.regs[nid]["status"], "partial")
        self.assertIn("expect(r->calls[9] == k_sas_adsr_simple_pairs[pair].end_flag, what);", source)
        self.assertIn("expect(runs[0].heights[0] == SAS_ADSR_EXPATK_GRAIN0,", source)
        self.assertRegex(source, r"(?m)^#define SAS_ADSR_EXPATK_GRAIN0[ \t]+0x00a76d9du$")

    def test_sas_mix_group_is_partial_on_its_psp_sas_003_cells(self) -> None:
        """#2807: CoreWithMix and SetVolume are reviewed on the PSP-SAS-003 cells they reproduce only."""
        from psp_oracle import parse_golden

        graduated = {
            0x50A14DFC: (
                "__sceSasCoreWithMix", "h_SasCoreWithMix", "NID_SAS_MIX_CORE_WITH_MIX", "sas_mix_with_mix",
                "test_sas_mix_psp_sas_003_withmix_cells",
                ("0x80420018", "0x80000004", "0xcf80", "0xa65f", "untouched", "until #2807",
                 "only the right side's lower one", "its one raw-mode cell uses good gains",
                 "CAPTURED, not measured, and no manifest record", "not in the public tree",
                 "PSP-SAS-003 extension capture 2026-11-26", "each bound alone is refused",
                 "the gain check answers before the raw-mode check", "the SetOutputmode export",
                 "voices that are playing", "the floor of the sample times the gain over 4096",
                 "first refusal of each kind in a process",
                 "order of the gain and raw-mode checks against the core, address and dispatch checks",
                 "test_sas_core_with_mix_capture_20261126_cells",
                 "test_sas_core_with_mix_capture_20261126_voice_advance"),
            ),
            0x440CA7D8: (
                "__sceSasSetVolume", "h_SasSetVolume", "NID_SAS_MIX_SET_VOLUME", "sas_mix_set_volume",
                "test_sas_mix_psp_sas_003_volume_cells",
                ("0x06fe", "0x037f", "0x80420018", "keep the previous volume", "a second init of the core",
                 "the inverted value is 0xf901"),
            ),
        }
        record = next(
            row
            for row in json.loads(hle_manifest.PSP_ORACLE_MANIFEST.read_text(encoding="utf-8"))["tests"]
            if row["id"] == "PSP-SAS-003"
        )
        self.assertEqual(record["hardware_evidence"], "MEASURED")
        self.assertEqual(record["evidence_cases"], ["sas-mix-*"])
        self.assertIn("acceptance-eligible", record["measurement_note"])
        self.assertIn("3872796c", record["measurement_note"])
        # The row names exports the runtime registers: the probe calls __sceSasCoreWithMix, and no NID
        # table has an __sceSasSetMix.
        self.assertIn("__sceSasCoreWithMix", record["apis"])
        self.assertNotIn("__sceSasSetMix", record["apis"])
        registered = {registration["name"] for registration in self.regs.values()}
        for api in record["apis"]:
            self.assertIn(api, registered)
        # Every value a limitation cites is one the document publishes for PSP-SAS-003.
        doc = (hle_manifest.ROOT / "docs" / "HARDWARE_ORACLE.md").read_text(encoding="utf-8")
        published = doc.split("### PSP-SAS-003 capture 2026-11-07", 1)[1].split("\n### ", 1)[0]
        for value in ("0x80420018", "0x80000004", "`0x9f00` becomes `0xcf80`", "`0x9f61` + `0x06fe` = `0xa65f`",
                      "(0, -0x1000), (0x2000, 0x3000) and (0x7fffffff, 0x80000000)", "`0x037f`", "`0xf901`",
                      "keep the\n  previous volume (0x800)", "33 zero samples", "-1663"):
            self.assertIn(value, published)
        source = hle_manifest.SELFTEST_C.read_text(encoding="utf-8")
        dispatched = hle_manifest.selftest_dispatched_nids(source)
        for nid, (name, handler, constant, helper, cell, needles) in graduated.items():
            with self.subTest(handler=handler):
                registration = self.regs[nid]
                self.assertEqual(registration["name"], name)
                self.assertEqual(registration["handler"], handler)
                self.assertEqual(registration["classification"], "dedicated")
                self.assertEqual(registration["status"], "partial")
                evidence = meta.HANDLER_EVIDENCE[handler]
                self.assertEqual(
                    evidence,
                    ["docs/HARDWARE_ORACLE.md (PSP-SAS-003: sas-mix-*)", f"tests/native/hle_thread_selftest.c:{cell}"],
                )
                self._assert_cited_cells_are_manifest_cells(evidence)
                limitation = meta.HANDLER_LIMITATIONS[handler]
                for needle in (
                    "measured cells only", "acceptance-eligible launch", "PSP-3000", "6.61", "3872796c",
                    "game context", "unmeasured", "not reviewed here", "(#2807)", *needles,
                ):
                    self.assertIn(needle, limitation)
                # Every case id the limitation names is one the sas-mix stream registers.
                for case in re.findall(r"sas-mix-[a-z0-9-]*[a-z0-9]", limitation):
                    self.assertIn(case, parse_golden.SAS_MIX_CASES)
                # The NID is entered through sr_syscall with its named constant, in the helper the replay
                # uses, and the selftest credits it.
                define = _matched(
                    re.search(rf"^#define {constant}[ \t]+0x{nid:08x}u$", source, re.MULTILINE)
                ).group(0)
                body = _matched(
                    re.search(rf"^static uint32_t {helper}\(CpuState \*cpu, .*?^\}}\n", source,
                              re.MULTILINE | re.DOTALL)
                ).group(0)
                self.assertIn(f"sr_syscall(cpu, {constant})", body)
                self.assertEqual(hle_manifest.selftest_dispatched_nids(f"{define}\n{body}"), {nid})
                self.assertIn(nid, dispatched)
                cell_body = _matched(
                    re.search(rf"^static void {cell}\(void\) \{{\n.*?^\}}\n", source, re.MULTILINE | re.DOTALL)
                ).group(0)
                self.assertIn("sas_mix_cell_begin(&cpu);", cell_body)
                self.assertIn(f"{helper}(&cpu, ", cell_body)
                self.assertRegex(source, rf"(?m)^    {cell}\(\);$")
        self.assertIn("sr_hle_init();", _matched(
            re.search(r"^static void sas_mix_cell_begin\(CpuState \*cpu\) \{\n.*?^\}\n", source,
                      re.MULTILINE | re.DOTALL)
        ).group(0))
        # The replay's tables are the probe's, cell for cell and in its order.
        for table, cells in (
            ("k_sas_mix_volume_cells", parse_golden.SAS_MIX_VOLUME_CELLS),
            ("k_sas_mix_withmix_cells", parse_golden.SAS_MIX_WITHMIX_CELLS),
            ("k_sas_mix_pitch_cells", tuple(cell for cell, _grains in parse_golden.SAS_MIX_PITCH_CELLS)),
        ):
            with self.subTest(table=table):
                block = _matched(
                    re.search(rf"^\}} {table}\[\] = \{{\n(.*?)^\}};$", source, re.MULTILINE | re.DOTALL)
                ).group(1)
                self.assertEqual(tuple(re.findall(r'^    \{"([a-z0-9-]+)",', block, re.MULTILINE)), cells)
        # The refusals come before the mix in the handler, so a refused call leaves the buffer alone.
        audio = (hle_manifest.ROOT / "src" / "rt" / "hle_audio.c").read_text(encoding="utf-8")
        handler_body = _matched(
            re.search(r"^static uint32_t h_SasCoreWithMix\(CpuState \*s\) \{\n.*?^\}\n", audio,
                      re.MULTILINE | re.DOTALL)
        ).group(0)
        mix_at = handler_body.index("sas_mix_stateful(")
        self.assertLess(handler_body.index("return SAS_ERROR_WITHMIX_RAW_MODE;"), mix_at)
        self.assertLess(handler_body.index("return SAS_ERROR_VOLUME_VAL;"), mix_at)
        # The volumes are checked before raw mode (the 2026-11-26 capture; the selftest's raw-mode cells with
        # a bad volume are the behaviour check).
        self.assertLess(handler_body.index("return SAS_ERROR_VOLUME_VAL;"),
                        handler_body.index("return SAS_ERROR_WITHMIX_RAW_MODE;"))
        self.assertRegex(audio, r"(?m)^#define SAS_ERROR_WITHMIX_RAW_MODE[ \t]+0x80000004u")
        # The capture is labelled as what it is. The document calls it CAPTURED and says no manifest record
        # cites it; the manifest row and the probe's stream still hold the eight measured WithMix cells only;
        # the capture's cells carry no sas-mix case id; and the document publishes the values the limitation
        # and the replay cite.
        capture = " ".join(
            doc.split("### PSP-SAS-003 extension capture 2026-11-26", 1)[1].split("\n### ", 1)[0].split()
        )
        for claim in ("`CAPTURED`, not `MEASURED`", "no manifest record cites it", "on no public branch",
                      "one console, one boot and one run"):
            self.assertIn(claim, capture)
        self.assertNotIn("2026-11-26", published)
        self.assertNotIn("2026-11-26", record["measurement_note"])
        self.assertEqual(len(parse_golden.SAS_MIX_WITHMIX_CELLS), 8)
        self.assertNotRegex(capture, r"sas-mix-[a-z0-9]")
        for value in ("(-0x1000, 0x1000), (-1, 0x1000), (0x1000, -1), (-0xfff, 0x1000), (0, -0x2000), "
                      "(0x1001, 0x1000), (0x1000, 0x1001), (0x1000, 0x1fff), (0x2000, 0x1000) and "
                      "(0x1000, 0x2000) each returned `0x80420018`",
                      "(0x555, 0xfff) and (1, 0xaab) returned 0", "floor(in * volume / 4096)",
                      "-24832 gives -7, -194 gives -1 and 21728 gives 5",
                      "(0x800, 0x800) and (0, 0) returned `0x80000004`",
                      "(0x2000, 0x3000) and (0, -0x1000) returned `0x80420018`",
                      "the volume check answers before the raw-mode check",
                      "`__sceSasSetOutputmode(1)` returned 0", "`__sceSasSetOutputmode(0)` returned 0",
                      "floor(in / 2) plus the voice's sample (1790)",
                      "an accepted call advances the voice by one grain",
                      "a refused call of either kind does not advance the voice"):
            self.assertIn(value, capture)
        capture_table = _matched(
            re.search(r"^\} k_sas_withmix_capture_cells\[\] = \{\n(.*?)^\};$", source, re.MULTILINE | re.DOTALL)
        ).group(1)
        capture_cells = re.findall(r'^    \{"([^"]+)", SAS_CAPTURE_[A-Z_]+, ', capture_table, re.MULTILINE)
        self.assertEqual(len(capture_cells), 21)
        self.assertFalse(set(capture_cells) & set(parse_golden.SAS_MIX_WITHMIX_CELLS))
        for replay in ("test_sas_core_with_mix_capture_20261126_cells",
                       "test_sas_core_with_mix_capture_20261126_voice_advance"):
            with self.subTest(capture_replay=replay):
                replay_body = _matched(
                    re.search(rf"^static void {replay}\(void\) \{{\n.*?^\}}\n", source, re.MULTILINE | re.DOTALL)
                ).group(0)
                self.assertIn("sas_mix_cell_begin(&cpu);", replay_body)
                self.assertIn("sas_mix_with_mix(&cpu, ", replay_body)
                self.assertRegex(source, rf"(?m)^    {replay}\(\);$")
        # Each refusal is reported by name once per process (AGENTS.md section 6), and the selftest checks it.
        for note, flag in (("HLE: __sceSasCoreWithMix refuses raw output mode", "s_sas_withmix_raw_noted"),
                           ("HLE: __sceSasCoreWithMix refuses volumes ", "s_sas_withmix_gain_noted")):
            with self.subTest(note=note):
                self.assertIn(note, handler_body)
                self.assertIn(f"if (!{flag}) {{", handler_body)
                self.assertIn(note, source)
        self.assertRegex(source, r"(?m)^    test_sas_core_with_mix_reports_each_refusal_once\(\);$")
        for nid, name, handler, status in (
            (0x99944089, "__sceSasSetVoice", "h_SasSetVoice", "partial"),
            (0xAD84D37F, "__sceSasSetPitch", "h_SasSetPitch", "partial"),
            (0xA3589D81, "__sceSasCore", "h_SasCore", "partial"),
            (0xE1CD9561, "__sceSasSetVoicePCM", "h_SasSetVoicePCM", "partial"),
        ):
            with self.subTest(handler=handler):
                self.assertEqual(handler in meta.HANDLER_METADATA, status == "partial")
                self.assertEqual(self.regs[nid]["name"], name)
                self.assertEqual(self.regs[nid]["handler"], handler)
                self.assertEqual(self.regs[nid]["status"], status)
        for asserted in (
            'expect((uint16_t)at64 == SAS_MIX_INVERTED, what);', 'expect(zeros == SAS_MIX_PSP_ZEROS, what);',
            'expect(in_between > 0u, "sas-mix-p-vag-1800-g*', 'expect(on_line, what);',
        ):
            self.assertIn(asserted, source)
        # A PCM voice's pitch below 0x1000 is no deviation since #5633: the selftest asserts the cell.
        self.assertIn('expect(per_sample == 4, "sas-mix-p-pcm-0800-g*', source)
        self.assertRegex(source, r"(?m)^#define SAS_MIX_INVERTED[ \t]+0xf901u")

    def test_iofilemgr_sweep_imports_have_named_production_handlers(self) -> None:
        """Common file-manager NIDs must resolve to named live handlers."""
        expected = {
            0x0FACAB19: ("sceIoWriteAsync", "h_IoWriteAsync"),
            0x1117C65F: ("sceIoRmdir", "h_IoRmdir"),
            0x55F4717D: ("sceIoChdir", "h_IoChdir"),
            0xB293727F: ("sceIoChangeAsyncPriority", "h_IoChangeAsyncPriority"),
            0x1B385D8F: ("sceIoLseek32Async", "h_IoLseek32Async"),
            0xAB96437F: ("sceIoSync", "h_IoSync"),
            0xB8A740F4: ("sceIoChstat", "h_IoChstat"),
            0xE95A012B: ("sceIoIoctlAsync", "h_IoIoctlAsync"),
            0xCB05F8D6: ("sceIoGetAsyncStat", "h_IoGetAsyncStat"),
            0xA12A0514: ("sceIoSetAsyncCallback", "h_IoSetAsyncCallback"),
        }
        observed = {
            nid: (r["name"], r["handler"])
            for nid, r in self.regs.items()
            if nid in expected
        }
        self.assertEqual(observed, expected)

    def test_rtc_callback_and_alarm_imports(self) -> None:
        dispatched = hle_manifest.selftest_dispatched_nids(hle_manifest.SELFTEST_C.read_text(encoding="utf-8"))
        for nid, suffix in (
            (0xFB3B18CD, "RegisterCallback"),
            (0x6A676D2D, "UnregisterCallback"),
            (0x81FCDA34, "IsAlarmed"),
            (0xC2DDBEB5, "GetAlarmTick"),
            (0x7D1FBED3, "SetAlarmTick"),
        ):
            with self.subTest(nid=hex(nid)):
                row = self.regs[nid]
                self.assertEqual(row["name"], "sceRtc" + suffix)
                self.assertEqual(row["handler"], "h_Rtc" + suffix)
                self.assertIn(nid, dispatched)
                self.assertEqual(row["classification"], "dedicated")
                self.assertEqual(row["status"], "partial")
                self.assertIn("alarm", meta.HANDLER_LIMITATIONS[row["handler"]])

    def test_all_classifications_present(self) -> None:
        classes = {r["classification"] for r in self.manifest["registrations"]}
        self.assertEqual(classes, {"dedicated", "fake_success", "controlled_unsupported"})

    def test_sdk_version_variants_share_the_stateful_handler(self) -> None:
        """Issue #71 comment: every SetCompiledSdkVersion variant must retain state.

        All registered SetCompiledSdkVersion firmware variants -- including
        0x1b4217bc (sceKernelSetCompiledSdkVersion603_605), once a waived
        h_ok defect -- must route to h_SetCompiledSdkVersion so g_sdk_version
        is updated, and no waiver for that NID may remain.
        """
        sdk_variants = [
            r for r in self.manifest["registrations"]
            if r["name"].startswith("sceKernelSetCompiledSdkVersion")
        ]
        self.assertGreaterEqual(len(sdk_variants), 3)
        for r in sdk_variants:
            self.assertEqual(r["handler"], "h_SetCompiledSdkVersion", r["name"])
            self.assertEqual(r["classification"], "dedicated", r["name"])
        for nid in (0x7591C7DB, 0x35669D4C, 0x1B4217BC, 0x91DE343C):
            self.assertEqual(self.regs[nid]["handler"], "h_SetCompiledSdkVersion")
        self.assertEqual(
            self.regs[0x91DE343C]["name"], "sceKernelSetCompiledSdkVersion500_505"
        )
        self.assertEqual(
            self.regs[0x1B4217BC]["name"], "sceKernelSetCompiledSdkVersion603_605"
        )
        findings = {(int(f["nid"], 16), f["finding"]) for f in self.manifest["findings"]}
        self.assertNotIn((0x1B4217BC, "alias_mismatch"), findings)
        self.assertNotIn((0x1B4217BC, "mislabeled_nid"), findings)
        self.assertEqual(
            [w for w in meta.WAIVERS if w["nid"] == 0x1B4217BC],
            [],
            "the 603_605 fix must leave no waiver behind",
        )

    def test_kernel_import_sweep_names_and_routes_every_target(self) -> None:
        expected = {
            0xEA748E31: ("sceKernelChangeCurrentThreadAttr", "h_ChangeCurrentThreadAttr", "dedicated"),
            0x912354A7: ("sceKernelRotateThreadReadyQueue", "h_RotateThreadReadyQueue", "dedicated"),
            0x75156E8F: ("sceKernelResumeThread", "h_ResumeThread", "dedicated"),
            0x9944F31F: ("sceKernelSuspendThread", "h_SuspendThread", "dedicated"),
            0x6652B8CA: ("sceKernelSetAlarm", "h_SetAlarm", "dedicated"),
            0xBA6B92E2: ("sceKernelSysClock2USec", "h_SysClock2USec", "dedicated"),
            0x110DEC9A: ("sceKernelUSec2SysClock", "h_USec2SysClock", "dedicated"),
            0x7E65B999: ("sceKernelCancelAlarm", "h_CancelAlarm", "dedicated"),
            0x034A921F: ("sceKernelGetVTimerTime", "h_GetVTimerTime", "dedicated"),
            0x50F61D8A: ("sceKernelFreeMemoryBlock", "h_FreeMemoryBlock", "dedicated"),
            0xDB83A952: ("sceKernelGetMemoryBlockAddr", "h_GetMemoryBlockAddr", "dedicated"),
            0xFE707FDF: ("sceKernelAllocMemoryBlock", "h_AllocMemoryBlock", "dedicated"),
            0x342061E5: ("sceKernelSetCompiledSdkVersion370", "h_SetCompiledSdkVersion", "dedicated"),
            0x1C0D95A6: ("sceGeListEnQueueHead", "h_GeListEnQueueHead", "dedicated"),
            0x4C06E472: ("sceGeContinue", "h_GeContinue", "dedicated"),
            0xB448EC0D: ("sceGeBreak", "h_GeBreak", "dedicated"),
            0xBD2F1094: ("sceKernelLoadExec", "h_LoadExec", "dedicated"),
            0xD675EBB8: ("sceKernelSelfStopUnloadModule", "h_SelfStopUnloadModule", "dedicated"),
            0x40F1469C: ("sceDisplayWaitVblankStartMulti", "h_DisplayWaitVblankStartMulti", "dedicated"),
            0xBC6FEBC5: ("sceKernelReferSemaStatus", "h_ReferSemaStatus", "dedicated"),
            0x438A385A: ("sceGeSaveContext", "h_ControlledUnsupported", "controlled_unsupported"),
            0x0BF608FB: ("sceGeRestoreContext", "h_ControlledUnsupported", "controlled_unsupported"),
            0x0CAE832B: ("sceRegCloseCategory", "h_RegCloseCategory", "dedicated"),
            0x1D8A762E: ("sceRegOpenCategory", "h_RegOpenCategory", "dedicated"),
        }
        self.assertEqual(len(expected), 24)
        for nid, (name, handler, classification) in expected.items():
            with self.subTest(nid=f"0x{nid:08x}"):
                if nid not in self.regs:
                    self.fail(f"{name} (NID 0x{nid:08x}) is missing from production registration")
                registration = self.regs[nid]
                self.assertEqual(registration["name"], name)
                self.assertEqual(registration["handler"], handler)
                self.assertEqual(registration["classification"], classification)
                if classification == "controlled_unsupported" and nid not in (0x0CAE832B, 0x1D8A762E):
                    self.assertEqual(int(registration["refusal_error"], 16), 0x80020002)

    def test_usec_sysclock_wide_and_umd_unregister_routes_are_dedicated(self) -> None:
        expected = {
            0xC8CD158C: ("sceKernelUSec2SysClockWide", "h_USec2SysClockWide"),
            0xBD2BDE07: ("sceUmdUnRegisterUMDCallBack", "h_UmdUnRegisterUMDCallBack"),
        }
        for nid, (name, handler) in expected.items():
            with self.subTest(nid=f"0x{nid:08x}"):
                registration = self.regs[nid]
                self.assertEqual(registration["name"], name)
                self.assertEqual(registration["handler"], handler)
                self.assertEqual(registration["classification"], "dedicated")
                self.assertEqual(registration["status"], "partial")
        # #341: the unregister codes now follow pspautotests tests/umd/register.expected.
        self.assertTrue(any(
            "tests/umd/register.expected" in item for item in meta.HANDLER_EVIDENCE["h_UmdUnRegisterUMDCallBack"]
        ))

    def test_findings_and_waivers_are_in_exact_balance(self) -> None:
        findings = [{**f, "nid": int(f["nid"], 16)} for f in self.manifest["findings"]]
        unwaived, stale = unwaived_and_stale(findings)
        self.assertEqual(unwaived, [], "new finding needs a fix or a waiver with an issue link")
        self.assertEqual(stale, [], "fixed defect must retire its waiver")

    def test_every_waiver_links_an_issue(self) -> None:
        for w in meta.WAIVERS:
            self.assertIn("github.com/Jstar269/nakagawa-recomp/issues", w["issue"])

    def test_curated_statuses_are_valid_and_live(self) -> None:
        handlers = {r["handler"] for r in self.manifest["registrations"]}
        for handler, status in meta.HANDLER_STATUS.items():
            self.assertIn(status, meta.HANDLER_STATUSES)
            self.assertIn(handler, handlers)

    def test_route_a_kernel_ge_batch_has_evidence_and_named_limits(self) -> None:
        expected = {
            0xB77905EA: "h_GeEdramSetAddrTranslation",
            0x71040D5C: "h_TryLockLwMutex",
            0x15B6446B: "h_UnlockLwMutex",
            0xD979E9BF: "h_AllocateFpl",
            0xBED27435: "h_AllocateVpl",
        }
        for nid, handler in expected.items():
            with self.subTest(nid=f"0x{nid:08x}"):
                registration = self.regs[nid]
                self.assertEqual(registration["handler"], handler)
                self.assertEqual(registration["classification"], "dedicated")
                self.assertEqual(registration["status"], "partial")
                self.assertTrue(meta.HANDLER_EVIDENCE[handler])
                evidence = meta.HANDLER_EVIDENCE[handler]
                self.assertTrue(any("HARDWARE_ORACLE.md" in item for item in evidence))
                # A later #341 batch may add the PSPAutotests cell and the selftest that pins it.
                self.assertTrue(all(
                    "HARDWARE_ORACLE.md" in item or item.startswith(("PSPAutotests ", "tests/native/"))
                    for item in evidence
                ))
                self.assertTrue(meta.HANDLER_LIMITATIONS[handler])

    def test_route_a_kernel_object_batch_three_has_evidence_and_named_limits(self) -> None:
        expected = {
            0xCD203292: "h_CancelEventFlag",
            0x8FFDF9A2: "h_CancelSema",
            0x812346E4: "h_ClearEventFlag",
            0xC07BB470: "h_CreateFpl",
            0x19CFF145: "h_CreateLwMutex",
            0xB7D098C6: "h_CreateMutex",
            0xD6DA4BA1: "h_CreateSema",
            0x56C039B5: "h_CreateVpl",
            0xED1410E0: "h_DeleteFpl",
            0x60107536: "h_DeleteLwMutex",
        }
        for nid, handler in expected.items():
            with self.subTest(nid=f"0x{nid:08x}"):
                registration = self.regs[nid]
                self.assertEqual(registration["handler"], handler)
                self.assertEqual(registration["classification"], "dedicated")
                self.assertEqual(registration["status"], "partial")
                self.assertTrue(meta.HANDLER_EVIDENCE[handler])
                self.assertTrue(
                    all("HARDWARE_ORACLE.md" in item for item in meta.HANDLER_EVIDENCE[handler])
                )
                self.assertTrue(meta.HANDLER_LIMITATIONS[handler])
                if handler == "h_ClearEventFlag":
                    self.assertIn("0x8002019A", meta.HANDLER_LIMITATIONS[handler])
                if handler == "h_DeleteFpl":
                    self.assertIn("UNKNOWN_FPLID", meta.HANDLER_LIMITATIONS[handler])

    def test_route_a_kernel_lifecycle_batch_four_has_evidence_and_named_limits(self) -> None:
        expected = {
            0x28B6489C: "h_DeleteSema",
            0x9FA03CD3: "h_DeleteThread",
            0x89B3D48C: "h_DeleteVpl",
            0x809CE29B: "h_ExitDeleteThread",
            0xAA73C935: "h_ExitThread",
            0xF6414A71: "h_FreeFpl",
            0xB736E9FF: "h_FreeVpl",
            0x2C34E053: "h_ReleaseWaitThread",
            0x623AE665: "h_TryAllocateFpl",
            0xAF36D708: "h_TryAllocateVpl",
        }
        for nid, handler in expected.items():
            with self.subTest(nid=f"0x{nid:08x}"):
                registration = self.regs[nid]
                self.assertEqual(registration["handler"], handler)
                self.assertEqual(registration["classification"], "dedicated")
                self.assertEqual(registration["status"], "partial")
                self.assertTrue(meta.HANDLER_EVIDENCE[handler])
                evidence = meta.HANDLER_EVIDENCE[handler]
                self.assertTrue(any("HARDWARE_ORACLE.md" in item for item in evidence))
                # A later #341 batch may add the PSPAutotests cell and the selftest that pins it.
                self.assertTrue(all(
                    "HARDWARE_ORACLE.md" in item or item.startswith(("PSPAutotests ", "tests/native/"))
                    for item in evidence
                ))
                self.assertTrue(meta.HANDLER_LIMITATIONS[handler])
                if handler == "h_ExitDeleteThread":
                    self.assertIn("PSP-TEARDOWN-001", meta.HANDLER_LIMITATIONS[handler])
                if handler == "h_TryAllocateVpl":
                    self.assertIn("unmeasured", meta.HANDLER_LIMITATIONS[handler])
        # CreateThread and StartThread left this exclusion in the profile-zero #341 batch: the
        # PSPAutotests create/start cells measure their own contracts (see
        # test_profile_zero_batch_graduates_with_cited_cells).

    def test_route_a_kernel_sync_batch_five_has_evidence_and_named_limits(self) -> None:
        expected = {
            0xB011B11F: "h_LockMutex",
            0xC11BA8C4: "h_NotifyCallback",
            0x30FD48F0: "h_PollEventFlag",
            0x74829B76: "h_ReceiveMsgPipe",
            0xA66B0120: "h_ReferEventFlagStatus",
            0xD8199E4C: "h_ReferFplStatus",
            0xA9C2CB9A: "h_ReferMutexStatus",
            0x876DBFAD: "h_SendMsgPipe",
            0x1FB15A32: "h_SetEventFlag",
            0x3F53E640: "h_SignalSema",
        }
        for nid, handler in expected.items():
            with self.subTest(nid=f"0x{nid:08x}"):
                registration = self.regs[nid]
                self.assertEqual(registration["handler"], handler)
                self.assertEqual(registration["classification"], "dedicated")
                self.assertEqual(registration["status"], "partial")
                self.assertTrue(meta.HANDLER_EVIDENCE[handler])
                self.assertTrue(
                    all("HARDWARE_ORACLE.md" in item for item in meta.HANDLER_EVIDENCE[handler])
                )
                self.assertTrue(meta.HANDLER_LIMITATIONS[handler])

    def test_route_a_kernel_wait_batch_six_has_evidence_and_named_limits(self) -> None:
        expected = {
            0x9ACE131E: "h_SleepThread",
            0x0DDCD2C9: "h_TryLockMutex",
            0xDF52098F: "h_TryReceiveMsgPipe",
            0x884C9F90: "h_TrySendMsgPipe",
            0x6B30100F: "h_UnlockMutex",
            0x402FCF22: "h_WaitEventFlag",
            0x4E3A1105: "h_WaitSema",
            0xD59EAD2F: "h_WakeupThread",
        }
        for nid, handler in expected.items():
            with self.subTest(nid=f"0x{nid:08x}"):
                registration = self.regs[nid]
                self.assertEqual(registration["handler"], handler)
                self.assertEqual(registration["classification"], "dedicated")
                self.assertEqual(registration["status"], "partial")
                self.assertTrue(meta.HANDLER_EVIDENCE[handler])
                self.assertTrue(
                    all("HARDWARE_ORACLE.md" in item for item in meta.HANDLER_EVIDENCE[handler])
                )
                self.assertTrue(meta.HANDLER_LIMITATIONS[handler])
                if handler == "h_WaitEventFlag":
                    self.assertIn("0x8002019A", meta.HANDLER_LIMITATIONS[handler])

    def test_route_a_system_time_wide_has_measured_delta_and_named_limits(self) -> None:
        registration = self.regs[0x82BC5777]
        self.assertEqual(registration["handler"], "h_GetSystemTimeWide")
        self.assertEqual(registration["classification"], "dedicated")
        self.assertEqual(registration["status"], "partial")
        self.assertEqual(
            meta.HANDLER_EVIDENCE["h_GetSystemTimeWide"],
            [
                "docs/HARDWARE_ORACLE.md (PSP-HLE-VTIMER-002: system-clock reads around "
                "the bounded delay)"
            ],
        )
        limitation = meta.HANDLER_LIMITATIONS["h_GetSystemTimeWide"]
        self.assertIn("220,608", limitation)
        self.assertIn("8%", limitation)
        self.assertIn("precise rate", limitation)

    def test_route_a_io_batch_eight_has_measured_cells_and_named_limits(self) -> None:
        expected = {
            0xB29DDF9C: (
                "h_IoDopen",
                [
                    "tests/native/hle_thread_selftest.c:test_umd_io_console_model",
                    "docs/HARDWARE_ORACLE.md (PSP-UMDIO-001: io-dopen-0000..0005)",
                    "PSPAutotests tests/io/directory/directory.expected (recorded on a PSP): a missing folder, named "
                    "relative to the current one, answers 0x80010002",
                    "tests/native/hle_thread_selftest.c:test_ms0_unified_namespace",
                ],
            ),
            0x27EB27B8: (
                "h_IoLseek",
                [
                    "docs/HARDWARE_ORACLE.md (PSP-IO-001: io-lseek and io-append)",
                    "docs/HARDWARE_ORACLE.md (PSP-KERNEL-SEM-001: io-seek64, io-seek64-rdwr)",
                    "docs/HARDWARE_ORACLE.md (PSP-IO-EOF-001: io-eof-seek-negative, io-eof-seek-negative-rdonly, io-eof-write-past, io-eof-read-past)",
                    "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-SEEK-001: io-seek-flash-*)",
                    "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-SEEK-002: io-edge-flash-*)",
                    "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-OPEN-001: io-seek-*, io-flash-font-*)",
                    "docs/HARDWARE_ORACLE.md (PSP-IO-EOF-002: umd-eof-raw-seek-past)",
                    "tests/native/hle_thread_selftest.c:test_flash0_font_device",
                    "tests/native/hle_thread_selftest.c:test_umd_block_device_sectors",
                    "tests/native/hle_thread_selftest.c:test_io_memory_stick_cells_through_syscall",
                ],
            ),
            0x109F50BC: (
                "h_IoOpen",
                [
                    "docs/HARDWARE_ORACLE.md (PSP-IO-001: io-open-create, io-write, io-read-verify, io-append, io-errors)",
                    "docs/HARDWARE_ORACLE.md (PSP-UMDIO-001: io-open-0000..0012)",
                    "docs/HARDWARE_ORACLE.md (PSP-KERNEL-SEM-001: io-missing-parent, io-excl-new, io-excl-existing)",
                    "docs/HARDWARE_ORACLE.md (PSP-IO-EOF-001: io-eof-missing)",
                    "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-SEEK-001: io-seek-ms-*)",
                    "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-SEEK-002: io-edge-ms-*)",
                    "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-OPEN-001: io-open-*)",
                    "tests/native/hle_thread_selftest.c:test_ms0_unified_namespace",
                    "tests/native/hle_thread_selftest.c:test_io_memory_stick_cells_through_syscall",
                ],
            ),
        }
        for nid, (handler, evidence) in expected.items():
            with self.subTest(nid=f"0x{nid:08x}"):
                registration = self.regs[nid]
                self.assertEqual(registration["handler"], handler)
                self.assertEqual(registration["classification"], "dedicated")
                self.assertEqual(registration["status"], "partial")
                self.assertEqual(meta.HANDLER_EVIDENCE[handler], evidence)
                self.assertIn("measur", meta.HANDLER_LIMITATIONS[handler].lower())

    def test_tennis_import_reviews_name_their_sources_and_limits(self) -> None:
        for nid, handler, source in (
            (0x779103A0, "h_IoRename", "rename.expected"),
            (0x874624D6, "h_MpegFinish", "mpeg_finish"),
            (0x7DB31251, "h_AtracAddStreamData", "addstreamdata.expected"),
            (0x6A8C3CD5, "h_AtracDecodeData", "decode.expected"),
            (0x36FAABFB, "h_AtracGetNextSample", "atractest.expected"),
            (0x68A46B95, "h_SasGetEndFlag", "sas-init"),
            (0x74AE582A, "h_SasGetEnvelopeHeight", "getheight.expected"),
            (0x76F01ACA, "h_SasSetKeyOn", "keyon.expected"),
            (0x99944089, "h_SasSetVoice", "vag.expected"),
            (0xA3589D81, "h_SasCore", "delays.expected"),
            (0xAD84D37F, "h_SasSetPitch", "pitch.expected"),
            (0xCBCD4F79, "h_SasSetSimpleADSR", "setadsr.expected"),
        ):
            with self.subTest(handler=handler):
                self.assertEqual(self.regs[nid]["handler"], handler)
                self.assertEqual(self.regs[nid]["classification"], "dedicated")
                self.assertEqual(self.regs[nid]["status"], "partial")
                self.assertNotIn(handler, meta.UNREVIEWED_REASONS)
                self.assertIn(source, " ".join(meta.HANDLER_EVIDENCE[handler]))
                self.assertTrue(meta.HANDLER_LIMITATIONS[handler])

    def test_route_a_io_batch_nine_has_measured_cells_and_named_limits(self) -> None:
        expected = {
            0x810C4BC3: (
                "h_IoClose",
                [
                    "docs/HARDWARE_ORACLE.md (PSP-IO-001: io-write)",
                    "docs/HARDWARE_ORACLE.md (PSP-UMDIO-001: io-open-0000..0012)",
                    "tests/native/hle_thread_selftest.c:test_umd_io_console_model",
                    "tests/native/hle_thread_selftest.c:test_io_async_and_path_imports",
                ],
            ),
            0xEB092469: (
                "h_IoDclose",
                [
                    "docs/HARDWARE_ORACLE.md (PSP-UMDIO-001: io-dopen-0004 and io-dopen-0005 close results)",
                    "tests/native/hle_thread_selftest.c:test_umd_io_console_model",
                ],
            ),
            0x6A638D83: (
                "h_IoRead",
                [
                    "docs/HARDWARE_ORACLE.md (PSP-IO-001: io-read-verify and io-errors)",
                    "tests/native/hle_thread_selftest.c:test_ms0_unified_namespace",
                    "tests/native/hle_thread_selftest.c:test_umd_block_device_sectors",
                    "tests/native/hle_thread_selftest.c:test_umd_read_parks_its_thread_for_the_drives_time",
                ],
            ),
            0x42EC03AC: (
                "h_IoWrite",
                [
                    "docs/HARDWARE_ORACLE.md (PSP-IO-001: io-write and io-append)",
                    "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-SEEK-001: io-seek-ms-*)",
                    "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-SEEK-002: io-edge-ms-*)",
                    "tests/native/hle_thread_selftest.c:test_ms0_unified_namespace",
                    "tests/native/hle_thread_selftest.c:test_io_memory_stick_cells_through_syscall",
                ],
            ),
        }
        for nid, (handler, evidence) in expected.items():
            with self.subTest(nid=f"0x{nid:08x}"):
                registration = self.regs[nid]
                self.assertEqual(registration["handler"], handler)
                self.assertEqual(registration["classification"], "dedicated")
                self.assertEqual(registration["status"], "partial")
                self.assertEqual(meta.HANDLER_EVIDENCE[handler], evidence)
                self.assertIn("measur", meta.HANDLER_LIMITATIONS[handler].lower())
                self._assert_cited_oracle_cells_exist(evidence)

    ROUTE_A_BATCH_11 = {
        0xA5DA2406: "h_GetSystemParamInt",
        0x34B78343: "h_GetSystemParamString",
        0x0B588501: "h_CtrlReadLatch",
        0x208DB1BD: "h_HprmIsRemoteExist",
        0x7E69EDA4: "h_HprmIsHeadphoneExist",
        0x219C58F1: "h_HprmIsMicrophoneExist",
        0x34F9C463: "h_PowerGetPllClockFrequencyInt",
        0xFDB5BFE9: "h_PowerGetCpuClockFrequencyInt",
        0xFEE03A2F: "h_PowerGetCpuClockFrequencyInt",
        0x478FE6F5: "h_PowerGetBusClockFrequencyInt",
        0xBD681969: "h_PowerGetBusClockFrequencyInt",
        0x03444EB4: "h_GeListSync",
        0xB287BD61: "h_GeDrawSync",
        0x3EE30821: "h_DcacheRangeMaintenance",
        0xBFA98062: "h_DcacheRangeMaintenance",
        0xCEADEB47: "h_DelayThread",
        0x68DA9E36: "h_DelayThreadCB",
        0x05572A5F: "h_ExitGame",
        0x278C0DF5: "h_WaitThreadEnd",
        0x46EBB729: "h_UmdCheckMedium",
        0x6B4A146C: "h_UmdDriveStat",
    }
    ROUTE_A_BATCH_12 = {
        0x55C20A00: ("h_CreateEventFlag", "tests/threads/events/create/create.expected"),
        0xEF9E4C70: ("h_DeleteEventFlag", "tests/threads/events/delete/delete.expected"),
        0xF0B7DA1C: ("h_DeleteMsgPipe", "tests/threads/msgpipe/delete.expected"),
        0x9D9A5BA1: ("h_GetBlockHeadAddr", "tests/sysmem/partition.expected"),
        0xB6D61D02: ("h_FreePartitionMemory", "tests/sysmem/partition.expected"),
    }

    def test_route_a_batch_eleven_cites_published_hardware_cells(self) -> None:
        """#341 batch 11: each handler cites published PSP cells and a production-NID selftest."""
        for nid, handler in self.ROUTE_A_BATCH_11.items():
            with self.subTest(nid=f"0x{nid:08x}", handler=handler):
                registration = self.regs[nid]
                self.assertEqual(registration["handler"], handler)
                self.assertEqual(registration["classification"], "dedicated")
                self.assertEqual(registration["status"], "partial")
                evidence = meta.HANDLER_EVIDENCE[handler]
                self.assertTrue(any(e.startswith("docs/HARDWARE_ORACLE.md (PSP-") for e in evidence))
                self.assertTrue(any(e.startswith("tests/native/hle_thread_selftest.c:test_") for e in evidence))
                self.assertTrue(meta.HANDLER_LIMITATIONS[handler].strip())
                self._assert_cited_cells_are_manifest_cells(evidence)
                self.assertNotIn(nid, meta.PROFILE_ZERO_UNREVIEWED_IMPORTS)

    def test_route_a_batch_twelve_cites_psp_recorded_autotests(self) -> None:
        """#341 batch 12: PSPAutotests 2ed7c9c5 expectations plus a production-NID selftest."""
        for nid, (handler, expected_file) in self.ROUTE_A_BATCH_12.items():
            with self.subTest(nid=f"0x{nid:08x}", handler=handler):
                registration = self.regs[nid]
                self.assertEqual(registration["handler"], handler)
                self.assertEqual(registration["status"], "partial")
                evidence = meta.HANDLER_EVIDENCE[handler]
                self.assertTrue(any(f"PSPAutotests {expected_file} at 2ed7c9c5" in e for e in evidence))
                self.assertTrue(any(e.startswith("tests/native/hle_thread_selftest.c:test_") for e in evidence))
                self.assertTrue(meta.HANDLER_LIMITATIONS[handler].strip())
                self.assertNotIn(nid, meta.PROFILE_ZERO_UNREVIEWED_IMPORTS)

    def test_profile_zero_batch_graduates_with_cited_cells(self) -> None:
        # #341: seven profile-zero imports leave PROFILE_ZERO_UNREVIEWED_IMPORTS. Each cites a
        # PSPAutotests cell recorded on a PSP (or, for GetThreadId, the cell that observes it)
        # and a production-dispatch self-test, and names what stays unmeasured.
        batch = {
            0x446D8DE6: "h_CreateThread",
            0xF475845D: "h_StartThread",
            0x0E20F177: "h_DisplaySetMode",
            0xE0D68148: "h_GeListUpdateStallAddr",
            0xACE946E8: "h_IoGetstat",
            0xE3EB004C: "h_IoDread",
            0x293B45B8: "h_GetThreadIdSched",
        }
        for nid, handler in batch.items():
            with self.subTest(handler=handler):
                self.assertEqual(self.regs[nid]["handler"], handler)
                self.assertEqual(self.regs[nid]["status"], "partial")
                evidence = meta.HANDLER_EVIDENCE[handler]
                self.assertTrue(any(e.startswith("PSPAutotests tests/") for e in evidence))
                self.assertTrue(any(e.startswith("tests/native/hle_thread_selftest.c:test_") for e in evidence))
                self.assertTrue(meta.HANDLER_LIMITATIONS[handler].strip())
                self.assertNotIn(nid, meta.PROFILE_ZERO_UNREVIEWED_IMPORTS)
        # What stays has a one-line reason on its own line in the source.
        source = (hle_manifest.ROOT / "tools" / "hle_registry_meta.py").read_text(encoding="utf-8")
        for nid, entry in meta.PROFILE_ZERO_UNREVIEWED_IMPORTS.items():
            with self.subTest(remaining=entry["name"]):
                line = next(l for l in source.splitlines() if f'0x{nid:08X}: {{"name"' in l)
                self.assertRegex(line, r"# h_\w+: \S")

    def test_utility_none_dialogs_are_partial_on_their_measured_sequence(self) -> None:
        """#2807: savedata, message dialog, netconf, gamedata install and game sharing GetStatus,
        Update and ShutdownStart are reviewed for the no-InitStart sequence of
        PSP-HLE-UTILITY-NONE-001 only."""
        kinds = {
            "utility-none-savedata": (
                "test_savedata_calls_with_no_dialog_started",
                {
                    0x8874DBE0: ("sceUtilitySavedataGetStatus", "h_DlgGetStatus", "NID_SAVEDATA_DIALOG_STATUS"),
                    0xD4B95FFB: ("sceUtilitySavedataUpdate", "h_SavedataUpdate", "NID_SAVEDATA_DIALOG_UPDATE"),
                    0x9790B33C: (
                        "sceUtilitySavedataShutdownStart", "h_DlgShutdown", "NID_SAVEDATA_DIALOG_SHUTDOWN"
                    ),
                },
            ),
            "utility-none-msgdialog": (
                "test_msg_dialog_calls_with_no_dialog_started",
                {
                    0x9A1C91D7: ("sceUtilityMsgDialogGetStatus", "h_MsgDialogStatus", "NID_MSG_DIALOG_STATUS"),
                    0x95FC253B: ("sceUtilityMsgDialogUpdate", "h_MsgDialogUpdate", "NID_MSG_DIALOG_UPDATE"),
                    0x67AF3428: (
                        "sceUtilityMsgDialogShutdownStart", "h_MsgDialogShutdown", "NID_MSG_DIALOG_SHUTDOWN"
                    ),
                },
            ),
            "utility-none-netconf": (
                "test_netconf_calls_with_no_dialog_started",
                {
                    0x6332AA39: ("sceUtilityNetconfGetStatus", "h_NetDialogStatus", "NID_NETCONF_DIALOG_STATUS"),
                    0x91E70E35: ("sceUtilityNetconfUpdate", "h_NetDialogUpdate", "NID_NETCONF_DIALOG_UPDATE"),
                    0xF88155F6: (
                        "sceUtilityNetconfShutdownStart", "h_NetDialogShutdown", "NID_NETCONF_DIALOG_SHUTDOWN"
                    ),
                },
            ),
            "utility-none-gamedata": (
                "test_gamedata_install_calls_with_no_dialog_started",
                {
                    0xB57E95D9: (
                        "sceUtilityGamedataInstallGetStatus", "h_GamedataDialogStatus", "NID_GAMEDATA_DIALOG_STATUS"
                    ),
                    0x4AECD179: (
                        "sceUtilityGamedataInstallUpdate", "h_GamedataDialogUpdate", "NID_GAMEDATA_DIALOG_UPDATE"
                    ),
                    0x32E32DCB: (
                        "sceUtilityGamedataInstallShutdownStart",
                        "h_GamedataDialogShutdown",
                        "NID_GAMEDATA_DIALOG_SHUTDOWN",
                    ),
                },
            ),
            "utility-none-sharing": (
                "test_game_sharing_calls_with_no_dialog_started",
                {
                    0x946963F3: (
                        "sceUtilityGameSharingGetStatus", "h_SharingDialogStatus", "NID_SHARING_DIALOG_STATUS"
                    ),
                    0x7853182D: ("sceUtilityGameSharingUpdate", "h_SharingDialogUpdate", "NID_SHARING_DIALOG_UPDATE"),
                    0xEFC6F80F: (
                        "sceUtilityGameSharingShutdownStart", "h_SharingDialogShutdown", "NID_SHARING_DIALOG_SHUTDOWN"
                    ),
                },
            ),
        }
        # The five kinds are every dialog cell of the record, and the metadata loop names the same
        # cells and handlers.
        record = next(
            row
            for row in json.loads(hle_manifest.PSP_ORACLE_MANIFEST.read_text(encoding="utf-8"))["tests"]
            if row["id"] == "PSP-HLE-UTILITY-NONE-001"
        )
        self.assertEqual(set(kinds), set(record["evidence_cases"]) - {"hle-utility-none-done"})
        self.assertEqual(
            {(oracle_cell, cell, *(handler for _, handler, _ in handlers.values()))
             for oracle_cell, (cell, handlers) in kinds.items()},
            {(oracle_cell, cell, *rest) for _, oracle_cell, cell, *rest in meta._UTILITY_NONE_KINDS},
        )
        source = hle_manifest.SELFTEST_C.read_text(encoding="utf-8")
        dispatched = hle_manifest.selftest_dispatched_nids(source)
        for oracle_cell, (cell, handlers) in kinds.items():
            body = _matched(
                re.search(rf"^static void {cell}\(void\) \{{\n.*?^\}}\n", source, re.MULTILINE | re.DOTALL)
            ).group(0)
            defines = []
            for nid, (name, handler, constant) in handlers.items():
                with self.subTest(handler=handler):
                    registration = self.regs[nid]
                    self.assertEqual(registration["name"], name)
                    self.assertEqual(registration["handler"], handler)
                    self.assertEqual(registration["classification"], "dedicated")
                    self.assertEqual(registration["status"], "partial")
                    # Metadata is per handler: each one here serves this NID and no other, so the
                    # review of its one measured NID covers every registration it has.
                    self.assertEqual(
                        [n for n, r in self.regs.items() if r["handler"] == handler], [nid]
                    )
                    evidence = meta.HANDLER_EVIDENCE[handler]
                    self.assertEqual(
                        evidence,
                        [
                            f"docs/HARDWARE_ORACLE.md (PSP-HLE-UTILITY-NONE-001: {oracle_cell})",
                            f"tests/native/hle_thread_selftest.c:{cell}",
                        ],
                    )
                    self._assert_cited_cells_are_manifest_cells(evidence)
                    limitation = meta.HANDLER_LIMITATIONS[handler]
                    for needle in (
                        "one measured sequence only", "no InitStart", "0x80110005",
                        "one launch from the XMB context", "synthetic reset", "nothing after an InitStart",
                        "game context", "another dialog kind holds the slot", "unmeasured",
                        "separate handlers", "not reviewed here",
                    ):
                        self.assertIn(needle, limitation)
                    self.assertIn(nid, dispatched)
                    defines.append(
                        _matched(
                            re.search(rf"^#define {constant}[ \t]+0x{nid:08x}u$", source, re.MULTILINE)
                        ).group(0)
                    )
            with self.subTest(cell=cell):
                # Cut from the selftest with its three constants, the cell dispatches its own kind's
                # three NIDs and no other, starts no dialog, and asserts the measured sequence in order:
                # GetStatus, Update(1), GetStatus, ShutdownStart, GetStatus, ShutdownStart, GetStatus,
                # each answering 0x80110005.
                self.assertEqual(hle_manifest.selftest_dispatched_nids("\n".join([*defines, body])), set(handlers))
                self.assertIn("sr_hle_init();", body)
                self.assertNotIn("_INIT", body)
                status, update, shutdown = (constant for _, _, constant in handlers.values())
                calls = re.findall(r"sr_syscall\(&cpu, (NID_\w+)\) == (0x[0-9a-f]+u)", body)
                self.assertEqual(
                    calls,
                    [(c, "0x80110005u") for c in (status, update, status, shutdown, status, shutdown, status)],
                )
                self.assertEqual(len(re.findall(r"sr_syscall\(", body)), 7)
                self.assertIn(f"cpu.r[4] = 1u;\n    expect(sr_syscall(&cpu, {update})", body)
                self.assertIn(f"PSP-HLE-UTILITY-NONE-001 {oracle_cell}", body)
                self.assertIn("XMB context", body)

    def test_std_handle_imports_graduate_on_the_measured_handles(self) -> None:
        """#341: the three standard-handle imports leave the profile-zero list on PSP-HLE-STDIO-001."""
        batch = {
            0x172D316E: ("sceKernelStdin", "h_KernelStdin", "0x0093a513"),
            0xA6BAB2E9: ("sceKernelStdout", "h_KernelStdout", "0x00938a15"),
            0xF78BA90A: ("sceKernelStderr", "h_KernelStderr", "0x00936f17"),
        }
        dispatched = hle_manifest.selftest_dispatched_nids(
            hle_manifest.SELFTEST_C.read_text(encoding="utf-8")
        )
        for nid, (name, handler, value) in batch.items():
            with self.subTest(name=name):
                registration = self.regs[nid]
                self.assertEqual(registration["name"], name)
                self.assertEqual(registration["handler"], handler)
                self.assertEqual(registration["classification"], "dedicated")
                self.assertEqual(registration["status"], "partial")
                evidence = meta.HANDLER_EVIDENCE[handler]
                self.assertTrue(
                    any(e.startswith("docs/HARDWARE_ORACLE.md (PSP-HLE-STDIO-001: stdio-handles") for e in evidence)
                )
                self.assertIn("tests/native/hle_thread_selftest.c:test_std_handles_measured", evidence)
                self._assert_cited_cells_are_manifest_cells(evidence)
                self.assertIn(nid, dispatched)
                # The limitation names the returned value, both launch contexts and what neither measured.
                limitation = meta.HANDLER_LIMITATIONS[handler]
                for needle in (value, "both measured launch contexts", "PSPLink", "unmeasured",
                               "IO_STD_HANDLE_OPERATION"):
                    self.assertIn(needle, limitation)
                self.assertNotIn(nid, meta.PROFILE_ZERO_UNREVIEWED_IMPORTS)
        # One handler per import: a shared handler could not return three handles.
        self.assertEqual(len({handler for _, handler, _ in batch.values()}), 3)
        # The Stdout close differs by launch context; the limitation names both answers and the one modelled.
        stdout_limitation = meta.HANDLER_LIMITATIONS["h_KernelStdout"]
        for needle in ("0x800200d1 from the XMB", "0x80020325 in the game context", "starts its programs as games"):
            self.assertIn(needle, stdout_limitation)
        # A read from Stdin is unmeasured: the Stdin status covers the handle value only. It cites
        # the handle cell and the measured selftest, and no evidence entry stands for a read.
        stdin_limitation = meta.HANDLER_LIMITATIONS["h_KernelStdin"]
        self.assertIn("covers the returned handle value only", stdin_limitation)
        self.assertIn("a read from Stdin is UNMEASURED and unclaimed", stdin_limitation)
        self.assertIn("not a PSP result", stdin_limitation)
        self.assertEqual(
            meta.HANDLER_EVIDENCE["h_KernelStdin"],
            [
                "docs/HARDWARE_ORACLE.md (PSP-HLE-STDIO-001: stdio-handles)",
                "tests/native/hle_thread_selftest.c:test_std_handles_measured",
            ],
        )

    def test_mp3_low_level_comparisons_name_the_decoder_and_window(self) -> None:
        # PPSSPP v2.0 sceMp3.cpp and SimpleAudioDec.cpp, JPCSP 00ac4d6daedd sceMp3.java.
        for handler in ("h_Mp3LowLevelInit", "h_Mp3LowLevelDecode"):
            with self.subTest(handler=handler):
                evidence = " ".join(meta.HANDLER_EVIDENCE[handler])
                self.assertIn("PPSSPP 0028f30d", evidence)
                self.assertIn("JPCSP 00ac4d6daedd", evidence)
                self.assertIn("not PSP-measured", meta.HANDLER_LIMITATIONS[handler])
        decode = meta.HANDLER_LIMITATIONS["h_Mp3LowLevelDecode"]
        self.assertIn("10000", decode)
        self.assertIn("57.48.101", decode)
        self.assertIn("0x80672001", decode)

    def test_panned_blocking_output_graduates_on_derived_evidence(self) -> None:
        """#341: sceAudioOutputPannedBlocking leaves the profile-zero list as partial, PPSSPP-derived."""
        nid = 0x13F592BC
        registration = self.regs[nid]
        self.assertEqual(registration["name"], "sceAudioOutputPannedBlocking")
        self.assertEqual(registration["handler"], "h_AudioOutputPannedBlocking")
        self.assertEqual(registration["classification"], "dedicated")
        self.assertEqual(registration["status"], "partial")
        evidence = meta.HANDLER_EVIDENCE["h_AudioOutputPannedBlocking"]
        for selftest in ("test_audio_output_panned_blocking_unreserved_channel",
                         "test_audio_regular_output_refuses_bad_channels",
                         "test_audio_regular_output_refuses_bad_volumes"):
            self.assertIn(f"tests/native/hle_thread_selftest.c:{selftest}", evidence)
        self.assertTrue(any(
            e.startswith("PPSSPP caa91b54b53585811b0fd84405ea04aec72a952b Core/HLE/sceAudio.cpp")
            and "derived, not PSP-measured" in e for e in evidence
        ))
        autotests = [e for e in evidence if e.startswith("PSPAutotests tests/audio/sceaudio/output.expected")]
        self.assertEqual(len(autotests), 1)
        self.assertIn("ea71108f00933712c4662276261b39cd42249b1e", autotests[0])
        self.assertIn("corroboration only", autotests[0])
        self.assertIn("recorded for sceAudioOutputBlocking only", autotests[0])
        # Derived evidence only: no PSP oracle record is cited, because none measures this API.
        self.assertFalse(any(re.search(r"PSP-[A-Z0-9]+(?:-[A-Z0-9]+)*-\d{3}", e) for e in evidence))
        self._assert_cited_cells_are_manifest_cells(evidence)
        dispatched = hle_manifest.selftest_dispatched_nids(
            hle_manifest.SELFTEST_C.read_text(encoding="utf-8")
        )
        self.assertIn(nid, dispatched)
        limitation = meta.HANDLER_LIMITATIONS["h_AudioOutputPannedBlocking"]
        for needle in ("PPSSPP-derived, not PSP-measured", "0x80260001", "0x80260003", "0x8026000b",
                       "for sceAudioOutputBlocking only", "no PSP measurement of this API",
                       "blocking duration and wake timing", "the mixer result", "a busy channel",
                       "stay unmeasured"):
            self.assertIn(needle, limitation)
        self.assertNotIn(nid, meta.PROFILE_ZERO_UNREVIEWED_IMPORTS)

    def test_profile_zero_self_stop_cites_only_the_reproduced_forms(self) -> None:
        nid = 0xD675EBB8
        handler = "h_SelfStopUnloadModule"
        registration = self.regs[nid]
        self.assertEqual(registration["handler"], handler)
        self.assertEqual(registration["classification"], "dedicated")
        self.assertEqual(registration["status"], "partial")
        evidence = meta.HANDLER_EVIDENCE[handler]
        self.assertIn("docs/HARDWARE_ORACLE.md (PSP-HLE-SELFSTOP-001: self-stop-arg0, self-stop-arg1)", evidence)
        self.assertIn("tests/native/hle_thread_selftest.c:test_self_stop_unload_measured_forms", evidence)
        self.assertTrue(any("hle-module-self-live" in reference for reference in evidence))
        self._assert_cited_cells_are_manifest_cells(evidence)
        self.assertIn(nid, hle_manifest.selftest_dispatched_nids(hle_manifest.SELFTEST_C.read_text(encoding="utf-8")))
        limitation = meta.HANDLER_LIMITATIONS[handler]
        self.assertTrue(any("selfunload.expected" in reference for reference in evidence))
        self.assertNotIn("0x80000103", limitation)
        for term in ("(0, 0, NULL)", "(1, 0, NULL)", "zero", "past RAM", "module_start thread",
                     "negative module_stop result", "unmeasured"):
            self.assertIn(term, limitation)
        self.assertNotIn(nid, meta.PROFILE_ZERO_UNREVIEWED_IMPORTS)

    def test_route_a_batches_eleven_and_twelve_leave_uncovered_contracts_unreviewed(self) -> None:
        # The instruction-cache range call is not measured. It may not ride along with the
        # batches above.
        # AllocPartitionMemory left this list in the later #341 batch: its partition and type
        # refusals now follow partition.expected, and the NULL-name and placement divergences
        # are named in its partial limitation instead of keeping it unreviewed.
        for nid, handler in ((0xC2DF770E, "h_CacheInvalidateRangeOther"),):
            with self.subTest(handler=handler):
                self.assertEqual(self.regs[nid]["handler"], handler)
                self.assertEqual(self.regs[nid]["status"], "unreviewed")
                self.assertNotIn(handler, meta.HANDLER_METADATA)

    def test_reviewed_audio_and_wait_contracts(self) -> None:
        for handler, record in {
            "h_AtracGetLoopStatus": "stream.expected",
            "h_AtracGetNextDecodePosition": "stream.expected",
            "h_AtracResetPlayPosition": "resetpos.expected",
            "h_AtracSetSecondBuffer": "second/setbuffer.expected",
            "h_AudioOutputPanned": "blocking/errors.expected",
            "h_SasGetAllEnvelopeHeights": "getheight.expected",
            "h_SasSetVoicePCM": "pcm.expected",
            "h_CreateThread": "stackfree.expected",
            "h_StartThread": "test_thread_stack_free_size_contract",
            "h_DisplayWaitVblankStart": "waitcontext.expected",
            "h_DisplayWaitVblankStartCB": "waitcontext.expected",
            "h_DisplayWaitVblankStartMulti": "waitcontext.expected",
        }.items():
            with self.subTest(handler=handler):
                self.assertEqual(meta.HANDLER_STATUS.get(handler), "partial")
                self.assertIn(record, " ".join(meta.HANDLER_EVIDENCE[handler]))
                self.assertTrue(meta.HANDLER_LIMITATIONS[handler])

    def test_every_unreviewed_handler_names_what_its_review_needs(self) -> None:
        """#2807: a dedicated handler has a reviewed status, or a named reason it has none."""
        rows = json.loads(hle_manifest.PSP_ORACLE_MANIFEST.read_text(encoding="utf-8"))["tests"]
        called = {api for row in rows if row["hardware_evidence"] == "MEASURED" for api in row["apis"]}
        unreviewed = {
            registration["handler"]
            for registration in self.regs.values()
            if registration["classification"] == "dedicated" and registration["status"] == "unreviewed"
        }
        self.assertEqual(set(meta.UNREVIEWED_REASONS), unreviewed)
        for handler, reason in meta.UNREVIEWED_REASONS.items():
            with self.subTest(handler=handler):
                self.assertGreater(len(reason.split()), 5)
                if re.search(r"\bno record", reason):
                    calls = {r["name"] for r in self.regs.values() if r["handler"] == handler}
                    self.assertFalse(calls & called, "a run measured on a PSP calls it")

    def test_public_abi_evidence_is_never_passed_off_as_a_psp_result(self) -> None:
        """#2807: a partial status with no PSP recording behind it says so in its limitation."""
        sources = ("PSPAutotests", "docs/HARDWARE_ORACLE.md", "PSP-3000", "uOFW")
        for handler, evidence in meta.HANDLER_EVIDENCE.items():
            if meta.HANDLER_METADATA[handler]["status"] != "partial" or not any(
                item.startswith("public ABI (PSPSDK") for item in evidence
            ) or any(source in item for item in evidence for source in sources):
                continue
            with self.subTest(handler=handler):
                self.assertRegex(
                    meta.HANDLER_LIMITATIONS[handler],
                    r"no PSP measurement|no recorded cell|nothing here is measured|not PSP-measured|[Uu]nmeasured|not (hardware[- ])?measured",
                )

    def test_unload_returns_uid(self) -> None:
        """PSP-HLE-MODULE-NOSTART-001 and PSP-HLE-MODULE-CALLS-002 both record the UID."""
        limitation = meta.HANDLER_LIMITATIONS["h_UnloadModule_Trace"]
        self.assertIn("a successful unload returns the module's UID", limitation)
        self.assertIn("last handle", limitation)

    def test_recorded_differences_stay_named(self) -> None:
        """#2807: where a PSP recording and the handler differ, the limitation gives both answers."""
        differences = {
            "h_StopModule_Trace": "0x80020136",
            "h_MpegRingbufferDestruct": "where the PSP recorded them unchanged",
            "h_DcacheWritebackInvalidateRange": "where the PSP recorded 0x80000104",
        }
        for handler, needle in differences.items():
            with self.subTest(handler=handler):
                self.assertIn(needle, meta.HANDLER_LIMITATIONS[handler])

    def test_negative_pipe_size_matches_recording(self) -> None:
        """PSPAutotests tests/intr/waits.expected, bad size before context."""
        codes_in = self._handler_result_codes()
        for handler in ("h_ReceiveMsgPipeCB", "h_SendMsgPipeCB"):
            with self.subTest(handler=handler):
                self.assertIn(0x800200D3, codes_in(handler))
                self.assertNotIn("0x80000103", meta.HANDLER_LIMITATIONS[handler])

    # Words an evidence line quotes that the handler itself does not return, each with where it
    # comes from. An entry the check below no longer needs fails it.
    EVIDENCE_WORDS_FROM_ELSEWHERE: ClassVar[dict[tuple[str, int], str]] = {
        ("h_Mp3TermResource", 0x80671201): "a later sceMp3ReserveMp3Handle answers it",
        ("h_MpegDelete", 0x80618009): "a later sceMpegRingbufferAvailableSize answers it",
        ("h_SasSetPause", 0x80000000): "a pause value the recording passes in",
        ("h_GetThreadIdSched", 0x800201A4): "sceKernelStartThread answers it for the returned id",
        ("h_SleepThreadCB", 0x800201AA): "sceKernelReleaseWaitThread hands it to the sleeper",
        ("h_WaitEventFlagCB", 0x800201A9): "sceKernelCancelEventFlag hands it to the waiter",
        ("h_WaitSemaCB", 0x800201A9): "sceKernelCancelSema hands it to the waiter",
        ("h_UmdWaitDriveStat", 0x800201A9): "sceUmdCancelWaitDriveStat hands it to the waiter",
        ("h_UmdWaitDriveStatCB", 0x800201A9): "sceUmdCancelWaitDriveStat hands it to the waiter",
    }

    RESULT_CODE: ClassVar[re.Pattern[str]] = re.compile(r"0x8[0-9A-Fa-f]{7}(?![0-9A-Fa-f])")

    @classmethod
    def _handler_result_codes(cls) -> Callable[[str], set[int]]:
        """A function from a handler's name to the codes in it.

        "In it" is its body and the functions it calls, two calls deep, with constants resolved.
        """
        code = cls.RESULT_CODE
        constants: dict[str, list[str]] = {}
        bodies: dict[str, list[str]] = {}
        sources = [text for _, text in hle_manifest.runtime_hle_sources()]
        # What the handlers call or name outside their own files. A code that moves elsewhere fails here.
        sources += [
            (ROOT / "src" / "rt" / name).read_text(encoding="utf-8")
            for name in ("evf.h", "hle_internal.h", "sce_kernel_errors.h", "mpeg.c", "sched.c")
        ]
        for text in map(hle_manifest._strip_comments, sources):
            for found in re.finditer(
                r"(?m)^[ \t]*#[ \t]*define[ \t]+(\w+)(?:\([^)]*\))?[ \t]+((?:.*\\\n)*.*)$", text
            ):
                constants.setdefault(found[1], []).append(found[2])
            for found in re.finditer(r"\b([A-Z][A-Z0-9_]+)\s*=\s*(0x[0-9A-Fa-f]+)", text):
                constants.setdefault(found[1], []).append(found[2])
            # A definition starts in column 0; its body ends on its own line or at a "}" in column 0.
            for found in re.finditer(
                r"(?m)^[A-Za-z_][\w \t*]*?\b(\w+)[ \t]*\([^;{}]*\)[ \t\n]*"
                r"\{((?:[^\n]*\}[ \t]*$)|(?:[^\n]*\n(?:(?!\}).*\n)*))",
                text,
            ):
                bodies.setdefault(found[1], []).append(found[2])

        def codes_in(handler: str) -> set[int]:
            codes: set[int] = set()
            seen = {handler}
            level = {handler}
            for _ in range(3):
                pending = [body for name in level for body in bodies.get(name, [])]
                level = set()
                resolved: set[str] = set()
                while pending:
                    text = pending.pop()
                    codes |= {int(word, 16) for word in code.findall(text)}
                    level |= {name for name in re.findall(r"\b(\w+)\s*\(", text) if name in bodies}
                    for name in set(re.findall(r"\b[A-Z]\w+\b", text)) & constants.keys() - resolved:
                        resolved.add(name)
                        pending += constants[name]
                level -= seen
                seen |= level
            return codes

        return codes_in

    def test_evidence_result_codes_are_answered_or_named_as_a_difference(self) -> None:
        """#2807: a code quoted as evidence is in the handler, or its limitation names it.

        That is a tripwire for a hidden difference, not a proof of when a code is returned.
        """
        code, codes_in = self.RESULT_CODE, self._handler_result_codes()
        unexplained = set()
        for handler, evidence in meta.HANDLER_EVIDENCE.items():
            quoted = {int(word, 16) for item in evidence for word in code.findall(item)}
            quoted -= {int(word, 16) for word in code.findall(meta.HANDLER_LIMITATIONS.get(handler, ""))}
            if quoted:
                unexplained |= {(handler, word) for word in quoted - codes_in(handler)}
        self.assertEqual(
            {(handler, hex(word)) for handler, word in unexplained},
            {(handler, hex(word)) for handler, word in self.EVIDENCE_WORDS_FROM_ELSEWHERE},
        )

    # Recorded codes a limitation calls missing although the handler does answer them, each with when.
    # An entry the check below no longer needs fails it.
    ANSWERED_ELSEWHERE_IN_THE_HANDLER: ClassVar[dict[tuple[str, int], str]] = {
        ("h_AtracGetSoundSample", 0x80630010): "for a context with no data, not for an unused id",
    }

    def test_a_named_difference_is_still_in_the_handler(self) -> None:
        """#2807: a difference that was fixed leaves the limitation too.

        Two shapes are read: "X here where the PSP recorded Y" and "Y ... not produced here". X must
        still be in the handler and Y must not. A difference told in other words is not checked.
        """
        code, codes_in = self.RESULT_CODE, self._handler_result_codes()
        read: set[str] = set()
        gone: set[tuple[str, str]] = set()
        answered: set[tuple[str, int]] = set()
        for handler, limitation in meta.HANDLER_LIMITATIONS.items():
            for clause in limitation.split(";"):
                recorded = ""
                difference = re.search(r"^(.*?)\bhere where the PSP \w+ ([^,]*)", clause)
                if difference:
                    recorded = difference[2]
                    gone |= {(handler, word) for word in code.findall(difference[1])
                             if int(word, 16) not in codes_in(handler)}
                missing = re.search(r"\bthe recorded codes? (.*)\bnot produced here", clause)
                if missing:
                    recorded += " " + missing[1]
                if difference or missing:
                    read.add(handler)
                answered |= {(handler, int(word, 16)) for word in code.findall(recorded)
                             if int(word, 16) in codes_in(handler)}
        self.assertLessEqual({"h_AtracGetSoundSample", "h_DcacheWritebackInvalidateRange", "h_AtracGetRemainFrame"}, read)
        with self.subTest("a code the handler no longer answers"):
            self.assertEqual(gone, set())
        with self.subTest("a recorded code the handler answers now"):
            self.assertEqual({(handler, hex(word)) for handler, word in answered},
                             {(handler, hex(word)) for handler, word in self.ANSWERED_ELSEWHERE_IN_THE_HANDLER})

    # Recorded handlers that log one refusal or answer of their own that no recording covers. The
    # limitation of each names it too. Only this sentence may say so, not the rest of the handler.
    UNMEASURED_REFUSAL_LINES = {
        "h_AudioOneshotOutput": "sceAudioOneshotOutput refused a buffer that cannot be read, "
                                "0x%08x (0x%08x, not PSP-measured)",
        "h_KernelUtilsMt19937Init": "sceKernelUtilsMt19937Init refused a context that cannot be written, "
                                    "0x%08x (0x%08x, not PSP-measured)",
        "h_RtcGetDosTime": "PPSSPP-derived, not PSP-measured: sceRtcGetDosTime's output for a year outside 1980-2107",
        "h_RtcParseDateTime": "PPSSPP-derived, not PSP-measured: sceRtcParseDateTime with a fraction, an RFC 2822 "
                              "time zone or a first word that is no weekday",
        "h_HtmlViewerInit": "PPSSPP-derived, not PSP-measured: what sceUtilityHtmlViewer answers from a valid "
                            "InitStart on",
        "h_ExtendThreadStack": "PPSSPP-derived, not PSP-measured: the first stack pointer of "
                               "sceKernelExtendThreadStack's function, and the first stack coming back after it",
        "h_StartModule": "its library is registered by the instance uid=0x%x; %s "
                         "(uOFW-read, not PSP-measured)",
    }

    def test_a_recorded_handler_does_not_report_itself_as_unmeasured(self) -> None:
        """#2807: a handler reviewed on a PSP recording does not log "not PSP-measured"."""
        bodies: dict[str, str] = {}
        for _, source in hle_manifest.runtime_hle_sources():
            bodies.update(hle_manifest._handler_bodies(hle_manifest.active_source(source)))
        self.assertIn("h_LockLwMutexCB", bodies)
        for handler, evidence in meta.HANDLER_EVIDENCE.items():
            if any("recorded on a PSP" in item for item in evidence):
                with self.subTest(handler=handler):
                    body = re.sub(r'"\s*"', "", bodies.get(handler, ""))
                    refusal = self.UNMEASURED_REFUSAL_LINES.get(handler)
                    if refusal:
                        self.assertEqual(body.count(refusal), 1)
                        body = body.replace(refusal, "")
                    self.assertNotIn("not PSP-measured", body)

    def _assert_cited_cells_are_manifest_cells(self, evidence: list[str]) -> None:
        """Every `(PSP-ID: cell, cell, prefixN..prefixM)` citation names cells of that oracle record."""
        document = json.loads(hle_manifest.PSP_ORACLE_MANIFEST.read_text(encoding="utf-8"))
        cells_by_id = {
            row["id"]: set(row.get("evidence_cases", [])) | set(row.get("case_ids", []))
            for row in document["tests"]
        }
        for citation in evidence:
            if "(PSP-" not in citation:
                continue
            match = re.search(r"\((PSP-[A-Z0-9-]+): ([^)]*)\)", citation)
            self.assertIsNotNone(match, f"unparsed hardware citation: {citation}")
            oracle_id, cells_text = _matched(match).groups()
            self.assertIn(oracle_id, cells_by_id, citation)
            cited: set[str] = set()
            for part in cells_text.split(", "):
                ranged = re.fullmatch(r"([a-z-]+?)(\d+)\.\.\1(\d+)", part)
                if ranged:
                    prefix, first, last = ranged.groups()
                    cited.update(f"{prefix}{n}" for n in range(int(first), int(last) + 1))
                else:
                    cited.add(part)
            self.assertLessEqual(cited, cells_by_id[oracle_id], citation)

    def _assert_cited_oracle_cells_exist(self, evidence: list[str]) -> None:
        """Check batch 9's `(PSP-IO-001|PSP-UMDIO-001: io-... cells)` citations.

Scoped to the four IoFileMgr handlers of batch 9 on purpose: the grammar is
`(<oracle id>: <io- cell names, io-x-NNNN..NNNN ranges or a cell glob such as
io-x-* that the oracle row lists itself>)`, and the ids come
from `tools/psp_oracle/manifest.json`. Any citation naming a PSP id that does
not parse in that shape fails instead of being skipped. Other handlers' older
citations (PSP-B1-01, no-colon forms) need their own check.
"""
        document = json.loads(hle_manifest.PSP_ORACLE_MANIFEST.read_text(encoding="utf-8"))
        cells_by_id = {
            row["id"]: set(row.get("evidence_cases", [])) | set(row.get("case_ids", []))
            for row in document["tests"]
        }
        for citation in evidence:
            if "PSP-" not in citation:
                continue  # a selftest citation, not a hardware cell
            match = re.search(r"\((PSP-[A-Z0-9-]+): ([^)]*)\)", citation)
            self.assertIsNotNone(match, f"unparsed hardware citation: {citation}")
            oracle_id, cells_text = _matched(match).groups()
            self.assertIn(oracle_id, cells_by_id, citation)
            cited: set[str] = set()
            for prefix, first, last in re.findall(r"(io-[a-z]+-)(\d{4})\.\.(\d{4})", cells_text):
                cited.update(f"{prefix}{n:04d}" for n in range(int(first), int(last) + 1))
            cells_text = re.sub(r"io-[a-z]+-\d{4}\.\.\d{4}", "", cells_text)
            cited.update(re.findall(r"io-[a-z0-9]+(?:-[a-z0-9]+)*(?:-\*)?", cells_text))
            self.assertTrue(cited, citation)
            self.assertLessEqual(cited, cells_by_id[oracle_id], citation)

    def test_psmf_getters_are_dedicated_partial(self) -> None:
        # Both getters drive the media producer and a host codec backend now, so
        # they are dedicated handlers with an honest `partial` status rather than
        # the blanket refusal they used to be.  Pinned per NID so a silent
        # downgrade back to a non-implementing class fails here as well as in the
        # baseline diff.
        self.assertEqual(self.regs[0x46F61F8B]["classification"], "dedicated")
        self.assertEqual(self.regs[0x46F61F8B]["status"], "partial")
        self.assertEqual(self.regs[0xB9848A74]["classification"], "dedicated")
        self.assertEqual(self.regs[0xB9848A74]["status"], "partial")

    def test_sas_voice_codec_gap_cites_no_stale_public_tracker(self) -> None:
        # Public #31 is a closed dependency-bump PR unrelated to the PSMF demux
        # surface; the metadata must describe the implemented contract instead of
        # pointing at a live-but-wrong tracker object.
        source = Path(meta.__file__).read_text(encoding="utf-8")
        self.assertNotIn("issue #31", source)

    def test_public_adhoc_surface_is_refused_by_name(self) -> None:
        """#1139: public PSPSDK ad hoc NIDs are either real handlers or named 0x80010086 refusals.

        The split is the three public headers' prototype counts (22, 21 and 16 = 59 total):
        the 14 lone-console sceNetAdhocctl calls (ADHOCCTL_MODELLED, PSP recordings) plus the
        35 opt-in online handlers (ADHOC_ONLINE_MODELLED, PPSSPP-derived, returning 0x80010086
        when offline) are registered in src/rt/hle_network.c as ``dedicated``. The 10 unbuilt
        *GameMode* NIDs (plus sceNetAdhocDiscoverStop) stay ``controlled_unsupported``.
        """
        modelled = {f"sceNetAdhocctl{n}": f"h_NetAdhocctl{n}" for n in ADHOCCTL_MODELLED}
        modelled.update({n: _adhoc_handler_name(n) for n in ADHOC_ONLINE_MODELLED})
        expected = pspsdk_adhoc_refusals()
        names = [name for name, _ in expected.values()]
        self.assertEqual(
            (
                sum(1 for n in names if n.startswith("sceNetAdhocctl")),
                sum(1 for n in names if n.startswith("sceNetAdhocMatching")),
                len(names),
            ),
            (21, 16, 59),
        )
        baseline = json.loads(DEFAULT_BASELINE.read_text(encoding="ascii"))
        for nid, (name, error) in sorted(expected.items()):
            with self.subTest(nid=nid, name=name):
                self.assertTrue(
                    nid in baseline, f"{nid} {name} is missing from tools/import_audit_baseline.json"
                )
                if name in modelled:
                    self.assertEqual(
                        {k: baseline[nid].get(k) for k in ("name", "classification", "handler")},
                        {"name": name, "classification": "dedicated", "handler": modelled[name]},
                    )
                    reg = cast(dict[str, Any], self.regs.get(int(nid, 16)))
                    self.assertEqual(
                        (reg["handler"], reg["owner_file"]), (modelled[name], "src/rt/hle_network.c")
                    )
                    continue
                self.assertIn("GameMode", name)
                self.assertEqual(
                    {k: baseline[nid].get(k) for k in ("name", "classification", "refusal_error", "status")},
                    {
                        "name": name,
                        "classification": "controlled_unsupported",
                        "refusal_error": error,
                        "status": "controlled_unsupported",
                    },
                )
                reg = cast(dict[str, Any], self.regs.get(int(nid, 16)))
                self.assertIsNotNone(reg, "public ad hoc NID has no production registration")
                self.assertEqual(
                    (reg["origin"], reg["handler"], reg["owner_file"]),
                    ("static_unsupported", "h_ControlledUnsupported",
                     f"src/rt/hle_{hle_manifest.subsystem_for(name)}.c"),
                )
        for name in ADHOC_ONLINE_EXTRA:
            nid = f"0x{nid_name_proof.nid_of(name):08x}"
            with self.subTest(nid=nid, name=name):
                extra_reg: dict[str, Any] | None
                if name == "sceNetAdhocMatchingStart2":
                    extra_reg = next((r for r in self.regs.values() if r["name"] == name), None)
                else:
                    extra_reg = self.regs.get(int(nid, 16))
                self.assertIsNotNone(extra_reg, f"{name} missing from production manifest")
                assert extra_reg is not None
                self.assertEqual(
                    (extra_reg["name"], extra_reg["handler"], extra_reg["classification"],
                     extra_reg["owner_file"]),
                    (name, _adhoc_handler_name(name), "dedicated", "src/rt/hle_network.c"),
                )

    def test_committed_baseline_is_current_and_reproducible(self) -> None:
        baseline = json.loads(DEFAULT_BASELINE.read_text(encoding="ascii"))
        self.assertEqual(
            baseline,
            manifest_to_baseline(self.manifest),
            "tools/import_audit_baseline.json is stale; run python tools/regen_all.py",
        )

    def test_manifest_build_is_deterministic(self) -> None:
        # Two real builds, not LIVE_MEMO's: a memo hit would compare one result with itself (#4087).
        a = json.dumps(_UNCACHED_BUILD_MANIFEST(), sort_keys=True)
        b = json.dumps(_UNCACHED_BUILD_MANIFEST(), sort_keys=True)
        self.assertEqual(a, b)


class FindingRuleTests(unittest.TestCase):
    def test_alias_rule_flags_prefix_with_wrong_handler(self) -> None:
        regs = [
            {"nid": 0x1, "name": "sceKernelSetCompiledSdkVersion999", "handler": "h_ok", "origin": "static"},
            {"nid": 0x2, "name": "sceKernelSetCompiledSdkVersion", "handler": "h_SetCompiledSdkVersion",
             "origin": "static"},
        ]
        findings = compute_findings(regs)
        self.assertEqual(
            [(f["nid"], f["finding"]) for f in findings], [(0x1, "alias_mismatch")]
        )

    def test_mislabel_rule_uses_canonical_names(self) -> None:
        regs = [{"nid": 0x1B4217BC, "name": "sceKernelSetCompiledSdkVersion603_605",
                 "handler": "h_SetCompiledSdkVersion", "origin": "static"}]
        findings = compute_findings(regs)
        self.assertEqual([f["finding"] for f in findings], [])

    def test_generic_success_handler_forces_fake_success(self) -> None:
        self.assertEqual(hle_manifest.classify("h_ok"), ("fake_success", "stub"))
        self.assertEqual(
            hle_manifest.classify("h_ControlledUnsupported"),
            ("controlled_unsupported", "controlled_unsupported"),
        )
        self.assertEqual(hle_manifest.classify("h_Anything"), ("dedicated", "unreviewed"))
        self.assertEqual(
            hle_manifest.classify("h_SasUnsupportedVoice"),
            ("controlled_unsupported", "controlled_unsupported"),
        )
        # The PSMF getters are no longer a blanket refusal: they drive the media
        # producer and the host codecs, so their classification is pinned to the
        # implemented status rather than the old controlled-unsupported one.
        self.assertEqual(hle_manifest.classify("h_PsmfGetVideo"), ("dedicated", "partial"))
        self.assertEqual(hle_manifest.classify("h_PsmfGetAudio"), ("dedicated", "partial"))

    def test_float_return_nid_rejects_integer_stub(self) -> None:
        regs = [
            {"nid": 0xDBA6C4C4, "name": "sceDisplayGetFramePerSec", "handler": "h_ok",
             "origin": "static"},
        ]
        findings = compute_findings(regs)
        self.assertEqual(
            [(f["nid"], f["finding"], f["handler"]) for f in findings],
            [(0xDBA6C4C4, "float_return_handler_mismatch", "h_ok")],
        )

    def test_float_return_nid_accepts_float_handler(self) -> None:
        regs = [
            {"nid": 0xDBA6C4C4, "name": "sceDisplayGetFramePerSec", "handler": "h_DisplayGetFramePerSec",
             "origin": "static"},
        ]
        findings = compute_findings(regs)
        self.assertEqual(findings, [])

    def test_float_return_metadata_is_live_and_dedicated(self) -> None:
        manifest = build_manifest()
        regs = {r["nid"]: r for r in manifest["registrations"]}
        entry = regs["0xdba6c4c4"]
        self.assertEqual(entry["name"], "sceDisplayGetFramePerSec")
        self.assertNotEqual(entry["handler"], "h_ok")
        self.assertNotEqual(entry["classification"], "fake_success")
        self.assertEqual(entry["status"], "complete")
        self.assertIn(entry["handler"], meta.FLOAT_RETURN_HANDLERS)


class MechanicalStubTests(unittest.TestCase):
    """Zero-returning dedicated stubs are detected by body shape, not by name.

    A new one-line `return 0` stub or log-then-return-0 stub must join the
    fake-success census without anyone hand-listing its handler name; a real
    handler that writes guest state must not be swept in by adding a log line.
    """

    SYNTH_STUB_SOURCE = """
static uint32_t h_SynthStub(CpuState *s) { (void)s; return 0; }
static uint32_t h_SynthLogStub(CpuState *s) {
    char dev[64];
    if (!guest_cstr(A0, dev, sizeof(dev)))
        return 0x80010016u;
    uint32_t cmd = A1;
    if (hle_log_on())
        fprintf(stderr, "synth: dev='%s', cmd=0x%08x\\n", dev, cmd);
    return 0;
}
static uint32_t h_SynthReal(CpuState *s) {
    if (A0) MEM_W32(A0, 1u);
    return 0;
}
"""

    def test_dedicated_and_logging_stubs_flagged_real_handler_not(self) -> None:
        stubs = hle_manifest.mechanical_stub_handlers(self.SYNTH_STUB_SOURCE)
        self.assertIn("h_SynthStub", stubs)
        self.assertIn("h_SynthLogStub", stubs)
        self.assertNotIn("h_SynthReal", stubs)

    def test_hex_zero_return_stub_is_flagged_as_mechanical_stub(self) -> None:
        src = (
            "static uint32_t h_HexZero(CpuState *s) { (void)s; return 0x0; }\n"
            "static uint32_t h_HexZeroU(CpuState *s) { (void)s; return (uint32_t)0x00000000U; }\n"
            "static uint32_t h_NonZero(CpuState *s) { (void)s; return 0x10; }\n"
            "static uint32_t h_NamedOk(CpuState *s) { (void)s; return SCE_OK; }\n"
        )
        stubs = hle_manifest.mechanical_stub_handlers(src)
        self.assertIn("h_HexZero", stubs)
        self.assertIn("h_HexZeroU", stubs)
        self.assertNotIn("h_NonZero", stubs)
        # No runtime source defines SCE_OK, so it is not a zero spelling the census may assume.
        self.assertNotIn("h_NamedOk", stubs)

    def test_mechanical_stubs_classify_as_fake_success(self) -> None:
        stubs = hle_manifest.mechanical_stub_handlers(self.SYNTH_STUB_SOURCE)
        self.assertEqual(
            hle_manifest.classify("h_SynthStub", stubs), ("fake_success", "stub")
        )
        self.assertEqual(
            hle_manifest.classify("h_SynthLogStub", stubs), ("fake_success", "stub")
        )
        self.assertEqual(
            hle_manifest.classify("h_SynthReal", stubs), ("dedicated", "unreviewed")
        )

    def test_h_ok_classification_unchanged(self) -> None:
        # h_ok stays fake_success via its curated generic handler even when the
        # mechanical set is empty; the body pass only unions with that path.
        self.assertEqual(hle_manifest.classify("h_ok"), ("fake_success", "stub"))
        self.assertIn("h_ok", meta.GENERIC_SUCCESS_HANDLERS)

    def test_live_census_has_only_named_fake_success_exceptions(self) -> None:
        manifest = build_manifest()
        fake = {
            r["nid"]: r["name"]
            for r in manifest["registrations"]
            if r["classification"] == "fake_success"
        }
        self.assertEqual(
            fake,
            {
                # sceKernelVolatileMemUnlock left this list once its PSP-measured states were
                # implemented (#1135), sceUtilityOskUpdate once its #363-measured states
                # were checked under the dialog lock (#1386), and sceAtracGetOutputChannel
                # once it checked its ID and wrote the channel count DecodeData interleaves.
                # Profiler refers return NULL because no profiler is modeled, which is what
                # firmware with profiling off reports. The body is a bare `return 0`, so the
                # mechanical stub detector classifies it fake_success; the handler is curated
                # partial with that limitation recorded in tools/hle_registry_meta.py.
                "0x64d4540e": "sceKernelReferThreadProfiler",
                "0x8218b4dd": "sceKernelReferGlobalProfiler",
            },
            "only the two profiler NULL results may remain fake-success",
        )

        by_nid = {r["nid"]: r for r in manifest["registrations"]}
        self.assertEqual(by_nid["0x2255551e"]["handler"], "h_HttpGetNetworkPspError")
        self.assertEqual(by_nid["0xcc393e48"]["handler"], "h_NetGetMallocStat")
        unsupported = {
            r["nid"]: (r["name"], r.get("refusal_error"))
            for r in manifest["registrations"]
            if r["classification"] == "controlled_unsupported"
            and r["handler"] == "h_ControlledUnsupported"
        }
        self.assertEqual(
            unsupported,
            {
                "0x0c116e1b": ("sceAtracLowLevelDecode", "0x80630004"),
                "0x1575d64b": ("sceAtracLowLevelInitDecoder", "0x80630004"),
                "0x941b3877": ("sceNetAdhocDiscoverInitStart", "0x80010086"),
                "0x52de1b97": ("sceNetAdhocDiscoverUpdate", "0x80010086"),
                "0x944ddbc6": ("sceNetAdhocDiscoverGetStatus", "0x80010086"),
                "0xa423a21b": ("sceNetAdhocDiscoverRequestSuspend", "0x80010086"),
                "0xf7d13214": ("sceNetAdhocDiscoverStop", "0x80010086"),
                "0xa2246614": ("sceNetAdhocDiscoverTerm", "0x80010086"),
                # Both spellings now return the full tick. See the dedicated checks below.
                # sceNetApctlDelHandler left this list once the offline Apctl handlers were
                # modelled from PSPAutotests net/inet/offline (#4317).
                "0x438a385a": ("sceGeSaveContext", "0x80020002"),
                "0x0bf608fb": ("sceGeRestoreContext", "0x80020002"),
                "0x8c943191": ("sceImposeGetBatteryIconStatus", "0x80010086"),
                "0xd1f59fdb": ("sceAtracStartEntry", "0x80630004"),
                # sceMp3 entry points whose contracts are not established are refused by name.
                "0x8ab81558": ("sceMp3StartEntry", "0x80010086"),
                "0x732b042a": ("sceMp3EndEntry", "0x80010086"),
                # The 59 public PSPSDK ad hoc entry points refuse under the offline network policy (#1139).
                # The 14 lone-console sceNetAdhocctl calls (ADHOCCTL_MODELLED) plus the 35 opt-in
                # online ad hoc calls (ADHOC_ONLINE_MODELLED) have their own handlers in
                # src/rt/hle_network.c; the remaining 10 *GameMode* NIDs stay controlled_unsupported.
                **{nid: entry for nid, entry in pspsdk_adhoc_refusals().items()
                   if entry[0] not in ({f"sceNetAdhocctl{n}" for n in ADHOCCTL_MODELLED} | set(ADHOC_ONLINE_MODELLED))},
            },
        )
        self.assertEqual(
            [(r["nid"], r["name"], r["handler"], r["classification"], r["status"])
             for r in manifest["registrations"] if r["nid"] == "0x54f5fb11"],
            [("0x54f5fb11", "sceIoDevctl", "h_IoDevctl", "dedicated", "partial")],
            "sceIoDevctl must remain a real, partially implemented handler",
        )
        self.assertEqual(
            [(r["nid"], r["name"], r["classification"], r["status"])
             for r in manifest["registrations"] if r["name"] == "sceUmdGetErrorStat"],
            [("0x20628e6f", "sceUmdGetErrorStat", "dedicated", "compatibility")],
        )
        self.assertEqual(
            [(r["nid"], r["classification"], r["status"])
             for r in manifest["registrations"] if r["name"] == "scePowerCheckWlanCoexistenceClock"],
            [("0xa85880d0", "dedicated", "partial")],
        )
        self.assertEqual(len(fake), 2, "expected 2 fake_success registrations in the live census")
        rows = {row["nid"]: row for row in manifest["registrations"]}
        for nid in ("0x011f03c1", "0x029ca3b3"):
            self.assertEqual(rows[nid]["handler"], "h_RtcGetAccumulativeTime")
            self.assertEqual(rows[nid]["status"], "partial")
        self.assertEqual(rows["0x72189c48"]["handler"], "h_ImposeSetUMDPopup")


class ControlledRefusalDiagnosticTests(unittest.TestCase):
    def test_runtime_diagnostics_name_api_nid_issue_and_exit_summary(self) -> None:
        source = hle_manifest.runtime_hle_source()
        self.assertIn(
            "HLE: controlled refusal: %s (NID 0x%08x) returned 0x%08x; in the works (#341)",
            source,
        )
        self.assertIn(
            "HLE unimplemented summary: %s (NID 0x%08x) -> 0x%08x; in the works (#341)",
            source,
        )
        self.assertIn(
            "HLE: sceIoDevctl refused device '%s' command 0x%08x -> 0x%08x; in the works (#341)",
            source,
        )
        self.assertIn("hle_devctl_refusal_first(device, command)", source)
        self.assertIn("HLE: compatibility exception: %s (NID 0x%08x)", source)
        self.assertIn("atexit(hle_unsupported_summary)", source)
        # A stream the demuxer refuses is a product boundary, not a debug line: the named
        # reason and its tracking issue must survive any refactor of the emitting helper.
        self.assertIn(
            'PSMF_CONTRACT: scePsmfPlayer: stream rejected by the demuxer: %s ',
            source,
        )
        self.assertIn(
            "at source offset %llu; no further access unit is decoded and the player keeps ",
            source,
        )
        self.assertIn("its current status; in the works (#286)", source)


class MpegDirtyNotificationContractTests(unittest.TestCase):
    def test_mpeg_avc_decode_dirty_notification_invariants(self) -> None:
        mpeg_src = (ROOT / "src" / "rt" / "mpeg.c").read_text(encoding="utf-8")
        self.assertIn("target.guest_buffer = buffer;", mpeg_src,
                      "mpeg_avc_decode must pass the guest buffer address to the H.264 backend")
        self.assertIn("gotFrame = mpeg_direct_picture(ctx, eos, &target, &info);", mpeg_src,
                      "mpeg_avc_decode must decode through the backend-neutral frame target")
        self.assertIn("return sr_h264_frame_ex(ctx->h264, eos, target, info);", mpeg_src,
                      "mpeg_direct_picture must hand that same target to the decoder")
        self.assertIn("if (gotFrame <= 0 && !ctx->h264Frames) {", mpeg_src,
                      "mpeg_avc_decode must scope full-buffer dirty notification strictly to clear_video_buffer")

    def test_h264_mf_convert_frame_dirty_notification_invariants(self) -> None:
        # #1049: the picture may sit behind a swizzled VRAM mirror, so convert_frame builds each
        # row in a host scratch row and hands it to sr_guest_copy_out, which prepares renderer-
        # owned VRAM before and commits it after every physically contiguous piece it stores.
        # convert_frame itself must therefore never form a host pointer into the guest buffer.
        h264_src = (ROOT / "src" / "rt" / "h264_mf.c").read_text(encoding="utf-8")
        convert = h264_src[h264_src.index("static int convert_frame"):
                           h264_src.index("/* Try to pull one decoded frame")]
        self.assertIn("sr_guest_copy_out(buffer + (uint32_t)y * pitchBytes, row, rowBytes);", convert,
                      "convert_frame must write each row through the piecewise guest write helper")
        self.assertNotIn("SR_HOST(", convert,
                         "convert_frame must not form a host pointer over a VRAM view")
        self.assertNotIn("sr_guest_vram_write_commit_bytes", convert,
                         "the write helper owns the per-piece commit")
        recomp = (ROOT / "src" / "rt" / "recomp.h").read_text(encoding="utf-8")
        copy_out = recomp[recomp.index("static inline int sr_guest_copy_out"):
                          recomp.index("/* Fill guest [dst, dst + size) with one byte value. */")]
        self.assertLess(copy_out.index("sr_guest_vram_write_prepare_bytes(dst, run)"),
                        copy_out.index("memcpy(SR_HOST(dst), in, run)"),
                        "renderer-owned VRAM must be prepared before the piece is stored")
        self.assertLess(copy_out.index("memcpy(SR_HOST(dst), in, run)"),
                        copy_out.index("sr_guest_vram_write_commit_bytes(dst, run)"),
                        "the dirty notification must follow the stored piece")


CHAIN_SOURCE = """
static uint32_t h_Prod(CpuState *s) { (void)s; return 0; }
static uint32_t h_Shared(CpuState *s) { (void)s; return 0; }
static uint32_t h_ok(CpuState *s) { (void)s; return 0; }
void sr_hle_register(uint32_t nid, const char *name, HleFn fn) { }

static void register_shared(void) {
    sr_hle_register(0x00000050u, "synthShared", h_Shared);
}

void sr_hle_init(void) {
#ifdef SR_HLE_THREAD_SELFTEST
    register_shared();
    sr_hle_register(0x00000060u, "synthTestOnly", h_ok);
#else
    register_shared();
    sr_hle_register(0x00000070u, "synthProdOnly", h_Prod);
#endif
    sr_hle_register(0x00000080u, "synthAlways", h_Prod);
}
"""


class RegistrationScopeTests(unittest.TestCase):
    """Production reachability is what makes a registration production evidence."""

    def setUp(self) -> None:
        self.scopes = hle_manifest.registration_scopes(CHAIN_SOURCE)

    def test_helper_called_from_both_branches_is_reachable_from_production(self) -> None:
        entry = self.scopes[0x50]
        self.assertEqual(entry["declared_in"], "register_shared")
        self.assertEqual(entry["reachable_from"], ["production", "selftest"])

    def test_registration_only_under_the_selftest_macro_is_not_production(self) -> None:
        self.assertEqual(self.scopes[0x60]["reachable_from"], ["selftest"])

    def test_registration_in_the_else_branch_is_production_only(self) -> None:
        self.assertEqual(self.scopes[0x70]["reachable_from"], ["production"])

    def test_registration_outside_any_conditional_is_reachable_from_both(self) -> None:
        self.assertEqual(self.scopes[0x80]["reachable_from"], ["production", "selftest"])

    def test_helper_chains_resolve_to_the_outermost_call_site(self) -> None:
        """A registration run called from a helper that only the selftest calls is not production."""
        source = (
            "static void register_inner(void) {\n"
            '    sr_hle_register(0x00000090u, "synthInner", h_Prod);\n'
            "}\n"
            "static void register_outer(void) {\n"
            "    register_inner();\n"
            "}\n"
            "static void register_both_inner(void) {\n"
            '    sr_hle_register(0x000000a0u, "synthBothInner", h_Prod);\n'
            "}\n"
            "static void register_both_outer(void) {\n"
            "    register_both_inner();\n"
            "}\n"
            "void sr_hle_init(void) {\n"
            "#ifdef SR_HLE_THREAD_SELFTEST\n"
            "    register_outer();\n"
            "#endif\n"
            "    register_both_outer();\n"
            "}\n"
        )
        scopes = hle_manifest.registration_scopes(source)
        self.assertEqual(scopes[0x90]["declared_in"], "register_inner")
        self.assertEqual(scopes[0x90]["reachable_from"], ["selftest"],
                         "one level of call sites sees register_outer() called unconditionally and "
                         "would call a selftest-only registration production evidence")
        self.assertEqual(scopes[0xA0]["reachable_from"], ["production", "selftest"])

    def test_unrelated_conditionals_do_not_narrow_production_reachability(self) -> None:
        source = CHAIN_SOURCE.replace(
            'sr_hle_register(0x00000080u, "synthAlways", h_Prod);',
            "#ifdef SR_SOME_OTHER_FEATURE\n"
            '    sr_hle_register(0x00000080u, "synthAlways", h_Prod);\n'
            "#endif",
        )
        self.assertEqual(
            hle_manifest.registration_scopes(source)[0x80]["reachable_from"],
            ["production", "selftest"],
            "a registration guarded by an unrelated #ifdef still ships; treating it "
            "as selftest-only would understate production reachability",
        )

    def test_selftest_scope_elif_and_else_branches_do_not_toggle_back_to_selftest(self) -> None:
        source = (
            "void sr_hle_init(void) {\n"
            "#ifdef SR_HLE_THREAD_SELFTEST\n"
            '    sr_hle_register(0x00000081u, "synthSelf", h_Prod);\n'
            "#elif defined(SR_OTHER)\n"
            '    sr_hle_register(0x00000082u, "synthElif", h_Prod);\n'
            "#else\n"
            '    sr_hle_register(0x00000083u, "synthElse", h_Prod);\n'
            "#endif\n"
            "}\n"
        )
        scopes = hle_manifest.registration_scopes(source)
        self.assertEqual(scopes[0x81]["reachable_from"], ["selftest"])
        self.assertEqual(scopes[0x82]["reachable_from"], ["production"])
        self.assertEqual(scopes[0x83]["reachable_from"], ["production"])

    def test_uncalled_or_inline_called_registration_helper_is_not_assumed_production(self) -> None:
        source = (
            "static void register_inline(void) {\n"
            '    sr_hle_register(0x00000091u, "synthInline", h_Prod);\n'
            "}\n"
            "static void register_dead(void) {\n"
            '    sr_hle_register(0x00000092u, "synthDead", h_Prod);\n'
            "}\n"
            "void sr_hle_init(void) {\n"
            "#ifdef SR_HLE_THREAD_SELFTEST\n"
            "    if (1) register_inline();\n"
            "#endif\n"
            "}\n"
        )
        scopes = hle_manifest.registration_scopes(source)
        self.assertEqual(scopes[0x91]["reachable_from"], ["selftest"])
        self.assertEqual(scopes[0x92]["reachable_from"], [])


class ConformanceJoinTests(unittest.TestCase):
    def test_probe_rows_group_by_dispatched_nid(self) -> None:
        header = (
            "static const IcProbe kIcMatrix[] = {\n"
            '{ "sceKernelWaitSema", 0x4e3a1105u, "Bad sema", ICG_SEMA, 0,\n'
            "  {0, 1, 2, 3}, {ICU, CNW, ILCTX, CNW}, {ICB, CNW, IC_NOTRUN, CNW}},\n"
            '{ "sceKernelWaitSema", 0x4e3a1105u, "Valid sema", ICG_SEMA, 2,\n'
            "  {0, 4, 5, 6}, {ICU, CNW, ILCTX, CNW}, {ICB, CNW, IC_NOTRUN, CNW}},\n"
            "};\n"
        )
        cells = hle_manifest.conformance_cells(header)
        self.assertEqual(
            cells[0x4E3A1105],
            [
                {"api": "sceKernelWaitSema", "scenario": "Bad sema"},
                {"api": "sceKernelWaitSema", "scenario": "Valid sema"},
            ],
        )

    def test_text_before_the_matrix_is_not_scanned(self) -> None:
        self.assertEqual(hle_manifest.conformance_cells('{ "notAProbe", 0x1u, "" }'), {})

    def test_selftest_dispatch_needs_the_define_to_be_used(self) -> None:
        used = "#define NID_USED 0x11111111u\n" "static void t(void) { CpuState cpu; sr_syscall(&cpu, NID_USED); }\n"
        unused = "#define NID_UNUSED 0x22222222u\n"
        non_dispatch_define = (
            "#define NID_PREFIX 0x33333333u\n"
            "#define NID_PREFIX_EX 0x44444444u\n"
            "/* NID_PREFIX in a comment */\n"
            "static void t2(void) { sr_hle_test_is_registered(NID_PREFIX); }\n"
        )
        found = hle_manifest.selftest_dispatched_nids(used + unused + non_dispatch_define)
        self.assertIn(0x11111111, found)
        self.assertNotIn(
            0x22222222, found, "an unreferenced NID define is not an exercise"
        )
        self.assertNotIn(
            0x33333333, found, "a NID_* define mentioned only in comments/prefixes/is_registered is not dispatched"
        )

    def test_selftest_dispatch_sees_a_bare_literal(self) -> None:
        self.assertIn(
            0x05572A5F,
            hle_manifest.selftest_dispatched_nids("(void)sr_syscall(&cpu, 0x05572a5fu);"),
        )

    def test_selftest_dispatch_sees_enum_and_const_constants(self) -> None:
        source = (
            "static void test_a(void) {\n"
            "    enum { NID_A = 0x11111111u, OTHER = 3 };\n"
            "    static const uint32_t nid_b = 0x22222222u;\n"
            "    CpuState cpu;\n"
            "    expect(sr_syscall(&cpu, NID_A) == 0u, \"a\");\n"
            "    expect(sr_syscall(&cpu, (uint32_t)nid_b) == 0u, \"b\");\n"
            "}\n"
        )
        found = hle_manifest.selftest_dispatched_nids(source)
        self.assertIn(0x11111111, found)
        self.assertIn(0x22222222, found)

    def test_selftest_dispatch_follows_helpers_that_forward_the_nid(self) -> None:
        source = (
            "static uint32_t call4(uint32_t nid, uint32_t a0) {\n"
            "    CpuState cpu;\n"
            "    cpu.r[4] = a0;\n"
            "    return sr_syscall(&cpu, nid);\n"
            "}\n"
            "static uint32_t call_twice(uint32_t a0, uint32_t id) {\n"
            "    return call4(id, a0) + call4(id, a0);\n"
            "}\n"
            "static void test_b(void) {\n"
            "    enum { NID_VIA_HELPER = 0x33333333u, NID_VIA_CHAIN = 0x44444444u };\n"
            "    expect(call4(NID_VIA_HELPER, 0u) == 0u, \"helper\");\n"
            "    expect(call4(0x55555555u, 0u) == 0u, \"literal through a helper\");\n"
            "    expect(call_twice(0u, NID_VIA_CHAIN) == 0u, \"two levels\");\n"
            "}\n"
        )
        found = hle_manifest.selftest_dispatched_nids(source)
        self.assertEqual(found, {0x33333333, 0x55555555, 0x44444444})

    def test_selftest_dispatch_ignores_names_that_are_not_dispatched(self) -> None:
        """Decoys: a constant that only appears near a test is not an exercise."""
        source = (
            "static uint32_t check_only(uint32_t nid) {\n"
            "    return sr_hle_test_is_registered(nid);\n"
            "}\n"
            "static void test_c(void) {\n"
            "    enum { NID_REG_ONLY = 0x66666666u, NID_IN_TABLE = 0x77777777u,\n"
            "           NID_IN_COMMENT = 0x88888888u, NID_IN_STRING = 0x99999999u,\n"
            "           NID_UNUSED = 0xaaaaaaaau, NID_VIA_CHECK = 0xbbbbbbbbu };\n"
            "    static const uint32_t table[] = { NID_IN_TABLE };\n"
            "    CpuState cpu;\n"
            "    expect(sr_hle_test_is_registered(NID_REG_ONLY), \"registered\");\n"
            "    expect(check_only(NID_VIA_CHECK), \"a helper that does not dispatch\");\n"
            "    /* sr_syscall(&cpu, NID_IN_COMMENT); */\n"
            "    puts(\"sr_syscall(&cpu, NID_IN_STRING)\");\n"
            "    (void)table; (void)cpu;\n"
            "}\n"
        )
        self.assertEqual(hle_manifest.selftest_dispatched_nids(source), set())

    def test_selftest_dispatch_resolves_a_constant_in_its_own_function(self) -> None:
        """Two tests may reuse a name for different NIDs; only the dispatching one counts."""
        source = (
            "static void test_d(void) {\n"
            "    enum { NID_SAME = 0xc1c1c1c1u };\n"
            "}\n"
            "static void test_e(void) {\n"
            "    enum { NID_SAME = 0x1d1d1d1du };\n"
            "    expect(sr_hle_test_is_registered(NID_SAME), \"registered only\");\n"
            "}\n"
            "static void test_f(void) {\n"
            "    enum { NID_SAME = 0x2e2e2e2eu };\n"
            "    CpuState cpu;\n"
            "    expect(sr_syscall(&cpu, NID_SAME) == 0u, \"dispatched\");\n"
            "}\n"
        )
        found = hle_manifest.selftest_dispatched_nids(source)
        self.assertIn(0x2E2E2E2E, found)
        self.assertNotIn(0x1D1D1D1D, found)

    def test_selftest_dispatch_preserves_scopes_after_alternate_function_heads(self) -> None:
        prefix = (
            "#ifdef _WIN32\n"
            "static unsigned __stdcall thread_entry(void *arg) {\n"
            "#else\n"
            "static void *thread_entry(void *arg) {\n"
            "#endif\n"
            "    return 0;\n"
            "}\n"
        )
        tail = (
            "static uint32_t call(uint32_t nid) { CpuState cpu; return sr_syscall(&cpu, nid); }\n"
            "static void test_call(void) {\n"
            "    enum { NID_SAME = 0x12345678u };\n"
            "    CpuState cpu;\n"
            "    sr_syscall(&cpu, NID_SAME);\n"
            "    call(0x24681357u);\n"
            "}\n"
            "static void unrelated(void) { enum { NID_SAME = 0x87654321u }; }\n"
        )
        shared_brace = prefix.replace("arg) {", "arg)").replace("#endif\n", "#endif\n{\n")
        variants = {
            "alternate heads": prefix,
            "consecutive alternate pairs": prefix + prefix.replace("thread_entry", "second_entry"),
            "shared brace": shared_brace,
        }
        for description, variant in variants.items():
            with self.subTest(header=description):
                self.assertEqual(hle_manifest.selftest_dispatched_nids(variant + tail),
                                 {0x12345678, 0x24681357})

    def test_selftest_dispatch_ignores_disabled_branch_calls_and_names(self) -> None:
        source = (
            "static void test_call(void) {\n"
            "    enum { NID_SAME = 0x12345678u };\n"
            "#if 0\n"
            "    enum { NID_SAME = 0x87654321u };\n"
            "#ifdef INNER\n"
            "    sr_syscall(&cpu, 0x11111111u);\n"
            "#else\n"
            "    sr_syscall(&cpu, 0x22222222u);\n"
            "#endif\n"
            "#elif 0\n"
            "    sr_syscall(&cpu, 0x33333333u);\n"
            "#elif 1\n"
            "    sr_syscall(&cpu, NID_SAME);\n"
            "#else\n"
            "    sr_syscall(&cpu, 0x44444444u);\n"
            "#endif\n"
            "}\n"
        )
        self.assertEqual(hle_manifest.selftest_dispatched_nids(source), {0x12345678})

    def test_selftest_dispatch_credits_an_iterated_initializer_table(self) -> None:
        """`sr_syscall(&cpu, rows[i].nid)` over a `{NID_X, error}` table dispatches every row's NID."""
        source = (
            "#define NID_ROW_A 0x0a0a0a0au\n"
            "#define NID_ROW_B 0x0b0b0b0bu\n"
            "#define NID_TYPED 0x0c0c0c0cu\n"
            "#define NID_PLAIN 0x0d0d0d0du\n"
            "#define NID_ERR_ONLY 0x0e0e0e0eu\n"
            "#define NID_UNREAD 0x0f0f0f0fu\n"
            "#define NID_REG_ONLY 0x1a1a1a1au\n"
            "typedef struct Row { const char *name; uint32_t init, update; } Row;\n"
            "static const uint32_t s_file_nids[2] = { NID_PLAIN, 0x1b1b1b1bu };\n"
            "static uint32_t call(uint32_t nid) { CpuState cpu; return sr_syscall(&cpu, nid); }\n"
            "static void test_rows(void) {\n"
            "    static const struct { uint32_t nid; uint32_t error; const char *name; } refused[] = {\n"
            "        {NID_ROW_A, NID_ERR_ONLY, \"a, b\"},\n"
            "        {NID_ROW_B, 0x80020002u, \"b\"},\n"
            "    };\n"
            "    static const Row rows[] = { { \"x\", NID_REG_ONLY, NID_TYPED } };\n"
            "    static const uint32_t unread[] = { NID_UNREAD };\n"
            "    CpuState cpu;\n"
            "    for (size_t i = 0; i < 2; i++) {\n"
            "        expect(sr_hle_test_is_registered(rows[i].init), \"registered\");\n"
            "        expect(sr_syscall(&cpu, refused[i].nid) == refused[i].error, \"refused\");\n"
            "        expect(call(rows[i].update) == 0u, \"typedef row through a helper\");\n"
            "        expect(sr_syscall(&cpu, s_file_nids[i]) == 0u, \"file-scope table\");\n"
            "    }\n"
            "    (void)unread;\n"
            "}\n"
        )
        self.assertEqual(
            hle_manifest.selftest_dispatched_nids(source),
            {0x0A0A0A0A, 0x0B0B0B0B, 0x0C0C0C0C, 0x0D0D0D0D, 0x1B1B1B1B},
            "only the dispatched column of an iterated table counts: not the error column, "
            "not a column only checked for registration, and not a table no dispatch reads",
        )

    def test_selftest_dispatch_credits_both_arms_and_assigned_variables(self) -> None:
        source = (
            "#define NID_RECV 0x21212121u\n"
            "#define NID_RECV_CB 0x22222222u\n"
            "#define NID_DELAY 0x23232323u\n"
            "#define NID_DELAY_CB 0x24242424u\n"
            "#define NID_ALIASED 0x25252525u\n"
            "static uint32_t s_delay_nid = NID_DELAY;\n"
            "static void delay_entry(void) { CpuState cpu; (void)sr_syscall(&cpu, s_delay_nid); }\n"
            "static void test_g(int cb) {\n"
            "    CpuState cpu;\n"
            "    const uint32_t alias = NID_ALIASED, other = 0u;\n"
            "    s_delay_nid = NID_DELAY_CB;\n"
            "    (void)sr_syscall(&cpu, cb ? NID_RECV_CB : NID_RECV);\n"
            "    (void)sr_syscall(&cpu, alias);\n"
            "    (void)other;\n"
            "}\n"
        )
        self.assertEqual(
            hle_manifest.selftest_dispatched_nids(source),
            {0x21212121, 0x22222222, 0x23232323, 0x24242424, 0x25252525},
        )

    def test_live_selftest_table_dispatches_are_credited(self) -> None:
        """The kernel import sweep dispatches sceGeSaveContext and sceGeRestoreContext from a table."""
        found = hle_manifest.selftest_dispatched_nids(hle_manifest._read_optional(hle_manifest.SELFTEST_C))
        self.assertIn(0x438A385A, found)  # sceGeSaveContext
        self.assertIn(0x0BF608FB, found)  # sceGeRestoreContext


class EvidenceTierTests(unittest.TestCase):
    @staticmethod
    def _entry(classification="dedicated", cells=(), selftest=False, oracle=(),
               reach=("production", "selftest")):
        return {
            "registration": {"classification": classification, "reachable_from": list(reach)},
            "exercised": {
                "conformance_cells": list(cells),
                "hle_selftest_dispatch": selftest,
                "psp_oracle_probes": list(oracle),
            },
        }

    def test_a_hardware_probe_outranks_host_coverage(self) -> None:
        tier, _ = hle_manifest.evidence_tier(self._entry(oracle=["PSP-SMOKE-001"]))
        self.assertEqual(tier, "HARDWARE_MEASURED")

    def test_capture_without_accepted_run_does_not_promote_api(self) -> None:
        manifest = {
            "tests": [{
                "id": "PSP-TRANSPORT-001",
                "status": "implemented",
                "hardware_evidence": "CAPTURED",
                "apis": ["sceIoOpen"],
            }],
        }
        oracle_apis = hle_manifest.oracle_exercised_apis(manifest)
        tier, _ = hle_manifest.evidence_tier(
            self._entry(oracle=oracle_apis.get("sceIoOpen", ()))
        )
        self.assertNotEqual(tier, "HARDWARE_MEASURED")

    def test_missing_hardware_evidence_defaults_to_not_run(self) -> None:
        self.assertEqual(
            hle_manifest.oracle_exercised_apis({
                "tests": [{"id": "PSP-LEGACY-001", "status": "implemented", "apis": ["sceIoOpen"]}],
            }),
            {},
        )

    def test_unknown_hardware_evidence_fails_closed(self) -> None:
        for evidence in ("accepted", None):
            with self.subTest(hardware_evidence=evidence):
                with self.assertRaisesRegex(ManifestError, "unknown hardware_evidence"):
                    hle_manifest.oracle_exercised_apis({
                        "tests": [{"id": "PSP-UNKNOWN-001", "hardware_evidence": evidence}],
                    })

    def test_dmac_note_does_not_call_measured_tier_b_cells_unrun_or_uncited(self) -> None:
        document = json.loads(hle_manifest.PSP_ORACLE_MANIFEST.read_text(encoding="utf-8"))
        row = next(test for test in document["tests"] if test["id"] == "PSP-DMAC-001")
        note = row["measurement_note"]
        self.assertNotIn("Tier B owned-overrun controls are built but hardware NOT_RUN", note)
        self.assertNotIn("B1-B4 subcells remain uncited", note)
        self.assertIn("sixteen Tier B cells", note)
        self.assertIn("2026-11-06 PSP-3000 runs", note)
        self.assertIn("Tier E", note)
        self.assertIn("measured Tier B cells", row["invariant"])

    #: Cited records that have no row: older runs, a program that prints an id of its own, the host's stand-in for a
    #: probe, and PSP-GE-EXACT-007, whose row comes with the other PSP records of 29 December 2026.
    RECORDS_WITHOUT_ROW = frozenset({
        "PSP-AT3-002", "PSP-AT3-003", "PSP-FONTFILES-001", "PSP-GE-EXACT-007", "PSP-HLE-MODULE-RESULT-001",
        "PSP-MPEG-001", "PSP-REGISTRY-002", "PSP-SAS-001", "PSP-THREAD-K0-001", "PSP-VFPU-001",
    })

    def test_every_cited_record_has_a_row(self) -> None:
        document = json.loads(hle_manifest.PSP_ORACLE_MANIFEST.read_text(encoding="utf-8"))
        rows = {test["id"] for test in document["tests"]}
        root = Path(__file__).resolve().parents[1]
        cited: dict[str, str] = {}
        for folder in ("src", "docs", "tests/native"):
            for path in sorted((root / folder).rglob("*")):
                if path.suffix in {".c", ".h", ".md", ".py", ".inc"}:
                    for record in re.findall(r"\bPSP-[A-Z][A-Z0-9]*(?:-[A-Z0-9]+)*-\d{3}\b", path.read_text(encoding="utf-8")):
                        cited.setdefault(record, path.relative_to(root).as_posix())
        self.assertIn("PSP-VFPU-PREFIX-004", cited)
        self.assertEqual({record: where for record, where in cited.items()
                          if record not in rows and record not in self.RECORDS_WITHOUT_ROW}, {})
        self.assertEqual({record for record in self.RECORDS_WITHOUT_ROW if record in rows or record not in cited}, set(),
                         "these have a row now, or nothing cites them: take them out of RECORDS_WITHOUT_ROW")

    def test_clut_mip_marks_t32_and_the_mask_order_unmeasured(self) -> None:
        """#2031 acceptance: the ge-clut-mip cells draw no T32 texture and mask no index at or
        above the per-level offset, so the manifest and the oracle doc name both unmeasured."""
        document = json.loads(hle_manifest.PSP_ORACLE_MANIFEST.read_text(encoding="utf-8"))
        row = next(test for test in document["tests"] if test["id"] == "PSP-GE-MIP-002")
        self.assertIn("Unmeasured: T32 textures, and whether the per-level offset is added before "
                      "or after the index mask", row["measurement_note"])
        self.assertNotIn("t32-", " ".join(row["case_ids"]))
        doc = (Path(__file__).resolve().parents[1] / "docs" / "HARDWARE_ORACLE.md").read_text(
            encoding="utf-8")
        table_row = next(line for line in doc.splitlines() if line.startswith("  | `PSP-GE-MIP-002` |"))
        not_cited = table_row.split(" | ")[3]
        self.assertIn("T32 textures", not_cited)
        self.assertIn("whether the per-level offset comes before or after the index mask", not_cited)
        self.assertIn("  - *Unmeasured:* T32 textures, and whether the per-level offset is added before or "
                      "after the index mask\n", doc)

    @staticmethod
    def _measured_row(**overrides) -> dict:
        """A MEASURED row citing a committed section that really names its case."""
        row = {
            "id": "PSP-CITED-001",
            "status": "implemented",
            "hardware_evidence": "MEASURED",
            "apis": ["sceDisplayGetAccumulatedHcount"],
            "case_ids": ["display-ge-mask"],
            "evidence_ref": "docs/ARCHITECTURE.md#clocks",
            "evidence_cases": ["display-ge-mask", "sceDisplayGetAccumulatedHcount"],
        }
        row.update(overrides)
        return row

    def test_a_resolvable_citation_promotes_the_apis_it_names(self) -> None:
        oracle_apis = hle_manifest.oracle_exercised_apis({"tests": [self._measured_row()]})
        self.assertEqual(oracle_apis, {"sceDisplayGetAccumulatedHcount": ["PSP-CITED-001"]})

    def test_an_api_the_citation_does_not_name_is_not_promoted(self) -> None:
        # A citation of one case must not stand for every API the row lists.
        row = self._measured_row(apis=["sceDisplayGetAccumulatedHcount", "sceGeSetCallback"])
        oracle_apis = hle_manifest.oracle_exercised_apis({"tests": [row]})
        self.assertEqual(oracle_apis, {"sceDisplayGetAccumulatedHcount": ["PSP-CITED-001"]})

    def test_every_case_id_is_cited_or_explicitly_uncited(self) -> None:
        row = self._measured_row(case_ids=["display-ge-mask", "display-mask-duty"])
        with self.assertRaisesRegex(ManifestError, "neither cited in evidence_cases nor listed"):
            hle_manifest.oracle_exercised_apis({"tests": [row]})
        row["uncited_cases"] = ["display-mask-duty"]
        self.assertIn("sceDisplayGetAccumulatedHcount",
                      hle_manifest.oracle_exercised_apis({"tests": [row]}))
        for bad, message in (
            (["not-a-case"], "are not its case_ids"),
            (["display-ge-mask", "display-mask-duty"], "in both evidence_cases and uncited_cases"),
            ("display-mask-duty", "must be a list"),
        ):
            with self.subTest(uncited=bad):
                row["uncited_cases"] = bad
                with self.assertRaisesRegex(ManifestError, message):
                    hle_manifest.oracle_exercised_apis({"tests": [row]})

    def test_citations_resolve_headings_the_way_github_renders_them(self) -> None:
        text = "\n".join([
            "# Doc",
            "## Clocks",
            "first-clocks-body",
            "```sh",
            "# not a heading",
            "fenced-body",
            "```",
            "## Clocks",
            "second-clocks-body",
            "",
        ])
        policy = mock.Mock()
        policy.resolve.return_value = mock.Mock(disposition="included", rule="include_paths")
        with mock.patch.object(hle_manifest.publication_policy, "load_policy", return_value=policy), \
                mock.patch.object(hle_manifest.Path, "read_text", return_value=text):
            first = hle_manifest._cited_section("docs/X.md#clocks", "T")
            second = hle_manifest._cited_section("docs/X.md#clocks-1", "T")
            with self.assertRaisesRegex(ManifestError, "names no heading"):
                hle_manifest._cited_section("docs/X.md#not-a-heading", "T")
        self.assertIn("first-clocks-body", first)
        self.assertIn("fenced-body", first)
        self.assertNotIn("second-clocks-body", first)
        self.assertIn("second-clocks-body", second)
        self.assertNotIn("first-clocks-body", second)

    def test_measured_without_a_citation_fails_closed(self) -> None:
        for missing in ("evidence_ref", "evidence_cases"):
            with self.subTest(missing=missing):
                row = self._measured_row()
                del row[missing]
                with self.assertRaisesRegex(ManifestError, missing):
                    hle_manifest.oracle_exercised_apis({"tests": [row]})

    def test_measured_citation_must_resolve_to_a_public_section(self) -> None:
        cases = {
            "docs/ARCHITECTURE.md": "must be a repo-relative",
            "docs/ARCHITECTURE.md#no-such-heading": "names no heading",
            "docs/../secrets.md#clocks": "must be a repo-relative",
            "docs/PSP_HARDWARE_ORACLE.md#hardware-oracle-plan-a-real-psp-as-an-external-verification-source": "resolves as excluded",
            "docs/UNCOMMITTED_EVIDENCE.md#clocks": "resolves as unclassified",
        }
        for ref, message in cases.items():
            with self.subTest(ref=ref):
                with self.assertRaisesRegex(ManifestError, message):
                    hle_manifest.oracle_exercised_apis({
                        "tests": [self._measured_row(evidence_ref=ref)],
                    })

    def test_measured_citation_must_exist_in_the_tree(self) -> None:
        policy = mock.Mock()
        policy.resolve.return_value = mock.Mock(
            disposition="included", rule="include_paths"
        )
        with mock.patch.object(
            hle_manifest.publication_policy, "load_policy", return_value=policy
        ):
            with self.assertRaisesRegex(ManifestError, "not readable"):
                hle_manifest.oracle_exercised_apis({
                    "tests": [self._measured_row(evidence_ref="docs/GONE.md#clocks")],
                })

    def test_measured_evidence_cases_must_belong_to_the_row(self) -> None:
        with self.assertRaisesRegex(ManifestError, "neither its case_ids nor its apis"):
            hle_manifest.oracle_exercised_apis({
                "tests": [self._measured_row(evidence_cases=["display-mask-vcount"])],
            })

    def test_measured_evidence_cases_must_be_named_by_the_citation(self) -> None:
        with self.assertRaisesRegex(ManifestError, "does not name"):
            hle_manifest.oracle_exercised_apis({
                "tests": [self._measured_row(
                    case_ids=["ge-mask-primary-masked-release"],
                    evidence_cases=["ge-mask-primary-masked-release"],
                )],
            })
        # Substring prefix collision: "display-ge" is a prefix of "display-ge-mask", not its own token.
        with self.assertRaisesRegex(ManifestError, "does not name"):
            hle_manifest.oracle_exercised_apis({
                "tests": [self._measured_row(
                    case_ids=["display-ge"],
                    evidence_cases=["display-ge"],
                )],
            })

    _PROBE = (
        "static void run_cells(void) {\n"
        '    probe_step(emulated, "g", "cell-case");\n'
        "    int a = sceDisplaySetHoldMode(0);\n"
        "    int b = sceDisplayGetAccumulatedHcount();\n"
        '    emit_record_extended(emulated, "PSP-CITED-001", "cell-case", "PASS", 0, &a, 1);\n'
        "    int c = sceGeSetCallback(&x);\n"
        '    emit_record_extended(emulated, "PSP-CITED-001", "other-case", "PASS", 0, &c, 1);\n'
        "}\n"
    )

    def _cells_row(self, entries=None, **overrides) -> dict:
        row = self._measured_row(
            apis=["sceDisplaySetHoldMode", "sceDisplayGetAccumulatedHcount", "sceGeSetCallback"],
            case_ids=["cell-case", "other-case"],
            evidence_cases=["cell-case", "other-case"],
            source="probe.c",
            case_apis={"cell-case": entries if entries is not None else [
                {"call": "sceDisplaySetHoldMode(0)", "cell": "mode 0 from a user thread"}]},
        )
        row.update(overrides)
        return row

    def _cells(self, row: dict) -> dict[str, list[dict]]:
        with mock.patch.object(hle_manifest, "_cited_section", return_value="cell-case other-case"):
            cells: dict[str, list[dict]] = hle_manifest.oracle_measured_cells(
                {"tests": [row]}, {"probe.c": self._PROBE})
        return cells

    def test_a_case_api_cell_is_recorded_for_the_exact_call_and_does_not_promote_the_function(self) -> None:
        row = self._cells_row()
        cells = self._cells(row)
        self.assertEqual(list(cells), ["sceDisplaySetHoldMode"])
        self.assertEqual(cells["sceDisplaySetHoldMode"][0]["cell"], "mode 0 from a user thread")
        self.assertEqual(cells["sceDisplaySetHoldMode"][0]["case"], "cell-case")
        # The case name alone is not the API name: the partial cell grants no whole-function tier.
        with mock.patch.object(hle_manifest, "_cited_section", return_value="cell-case other-case"):
            self.assertEqual(hle_manifest.oracle_exercised_apis({"tests": [row]}), {})

    def test_a_case_api_cell_never_changes_the_tier_grant(self) -> None:
        # Only the citation rule (api named in evidence_cases) grants a tier; a cell, however it
        # is written, is annotation (a stray `complete` key included). Compare the grant with and without the cells.
        entries = [
            {"call": "sceDisplaySetHoldMode(0)", "cell": "mode 0", "complete": True},
            {"call": "sceDisplayGetAccumulatedHcount()", "cell": "one read"},
        ]
        section = "cell-case other-case sceDisplayGetAccumulatedHcount"
        with mock.patch.object(hle_manifest, "_cited_section", return_value=section):
            for cited in (["cell-case", "other-case"],
                          ["cell-case", "other-case", "sceDisplayGetAccumulatedHcount"]):
                with self.subTest(cited=cited):
                    plain = self._cells_row(entries, evidence_cases=cited)
                    plain.pop("case_apis")
                    expected = hle_manifest.oracle_exercised_apis({"tests": [plain]})
                    got = hle_manifest.oracle_exercised_apis(
                        {"tests": [self._cells_row(entries, evidence_cases=cited)]})
                    self.assertEqual(got, expected)
                    self.assertNotIn("sceDisplaySetHoldMode", got)

    def test_a_complete_key_on_a_cell_is_refused_not_honored(self) -> None:
        row = self._cells_row([
            {"call": "sceDisplaySetHoldMode(0)", "cell": "mode 0", "complete": True}])
        with self.assertRaisesRegex(ManifestError, "no other key"):
            self._cells(row)

    def test_a_case_api_call_must_be_made_by_that_cases_own_source(self) -> None:
        # A wrong argument, and a call made only in the other case's record.
        for call in ("sceDisplaySetHoldMode(1)", "sceGeSetCallback(&x)"):
            with self.subTest(call=call):
                with self.assertRaisesRegex(ManifestError, "is not made in the source"):
                    self._cells(self._cells_row([{"call": call, "cell": "x"}]))

    def test_case_api_shape_errors_fail_closed(self) -> None:
        bad = (
            (self._cells_row(case_apis={"unknown-case": [{"call": "sceGeSetCallback(&x)", "cell": "x"}]}),
             "not one of its cited case_ids"),
            (self._cells_row([{"call": "sceNotListed(0)", "cell": "x"}]), "not one of its apis"),
            (self._cells_row([{"call": "sceGeSetCallback", "cell": "x"}]), "must be"),
            (self._cells_row([{"call": "sceGeSetCallback(&x)", "cell": ""}]), "must be"),
            (self._cells_row(hardware_evidence="CAPTURED"), "not a MEASURED row"),
        )
        for row, message in bad:
            with self.subTest(message=message):
                with self.assertRaisesRegex(ManifestError, message):
                    self._cells(row)

    def test_the_committed_display_basic_case_maps_its_calls(self) -> None:
        document = json.loads(hle_manifest.PSP_ORACLE_MANIFEST.read_text(encoding="utf-8"))
        cells = hle_manifest.oracle_measured_cells(document)
        hold = cells["sceDisplaySetHoldMode"]
        self.assertEqual([(c["oracle_id"], c["case"], c["call"]) for c in hold],
                         [("PSP-KERNEL-MISC-001", "display-basic", "sceDisplaySetHoldMode(0)")])
        self.assertNotIn("sceDisplaySetHoldMode", hle_manifest.oracle_exercised_apis(document))

    def test_malformed_oracle_manifest_json_fails_closed(self) -> None:
        with mock.patch.object(hle_manifest, "_read_optional", side_effect=lambda p: "{bad json" if p == hle_manifest.PSP_ORACLE_MANIFEST else ""):
            with self.assertRaisesRegex(ManifestError, "not valid JSON"):
                hle_manifest.build_evidence_chain(self._entry_manifest())

    @staticmethod
    def _entry_manifest() -> dict:
        return {"source": "synth", "registrations": [], "findings": []}

    def test_the_committed_manifest_only_promotes_cited_measured_rows(self) -> None:
        document = json.loads(
            hle_manifest.PSP_ORACLE_MANIFEST.read_text(encoding="utf-8")
        )
        promoted = hle_manifest.oracle_exercised_apis(document)
        self.assertEqual(
            sorted(t["id"] for t in document["tests"] if t.get("hardware_evidence") == "MEASURED"),
            [
                "PSP-ALARM-001", "PSP-AT3-004", "PSP-AT3-006", "PSP-AUDIO-001", "PSP-CACHE-001",
                "PSP-CPU-COSTS-001",
                "PSP-CPU-EDGES-001",
                "PSP-CPU-TIMING-001",
                "PSP-DISPLAY-001",
                "PSP-DISPLAY-002", "PSP-DISPLAY-003", "PSP-DISPLAY-004", "PSP-DMAC-001",
                "PSP-DMAC-002", "PSP-DMAC-003",
                "PSP-EXCEPTION-001", "PSP-FPU-001", "PSP-FPU-CC-001", "PSP-GE-001",
                "PSP-GE-CONTROL-001", "PSP-GE-EXACT-001", "PSP-GE-EXACT-002", "PSP-GE-EXACT-006",
                "PSP-GE-EXACT-008", "PSP-GE-FAMILY-001", "PSP-GE-FAMILY-002", "PSP-GE-FAMILY-003",
                "PSP-GE-LIGHT-001", "PSP-GE-MIP-001", "PSP-GE-MIP-002",
                "PSP-GE-OVERLAP-001", "PSP-GE-PIXEL-001", "PSP-GE-RASTER-001", "PSP-GE-RASTER-002",
                "PSP-GE-RASTER-003", "PSP-GE-RASTER-004", "PSP-GE-RTT-001",
                "PSP-GE-SAMPLE-001", "PSP-GE-SIGNAL-002",
                "PSP-GE-SYNC-001", "PSP-GE-TEXCACHE-001", "PSP-GE-TEXCACHE-002", "PSP-GE-THROUGHZ-001", "PSP-GE-TIMING-001", "PSP-GE-WEIGHT-001",
                "PSP-GE-XFER-MIRROR-001",
                "PSP-HLE-ADHOCCTL-SWITCH-001", "PSP-HLE-ASYNC-POOLS-001", "PSP-HLE-AUDIO-CHAN-001",
                "PSP-HLE-AUDIO-REST-001", "PSP-HLE-AUDIO-REST-002", "PSP-HLE-AUDIO-SRC-001",
                "PSP-HLE-CTRL-LATCH-001",
                "PSP-HLE-GE-EDRAM-001", "PSP-HLE-HPRM-001", "PSP-HLE-HPRM-002", "PSP-HLE-INTR-001",
                "PSP-HLE-INTR-002",
                "PSP-HLE-IO-NAMES-001", "PSP-HLE-IO-OPEN-001",
                "PSP-HLE-IO-SEEK-001", "PSP-HLE-IO-SEEK-002", "PSP-HLE-IO-TRUNC-001", "PSP-HLE-ISSUES-001",
                "PSP-HLE-KERNEL-STATUS-001", "PSP-HLE-KERNEL-STATUS-002", "PSP-HLE-LIBC-PTR-001",
                "PSP-HLE-MODULE-CALLS-001", "PSP-HLE-MODULE-CALLS-002", "PSP-HLE-MODULE-CALLS-003",
                "PSP-HLE-MODULE-NOSTART-001", "PSP-HLE-MODULE-SELF-001",
                "PSP-HLE-NICKNAME-001",
                "PSP-HLE-POWER-001", "PSP-HLE-POWER-002", "PSP-HLE-RTC-CALLBACK-001", "PSP-HLE-SAVEDATA-GETSIZE-001",
                "PSP-HLE-SELFSTOP-001", "PSP-HLE-STDIO-001", "PSP-HLE-SYSPARAM-001",
                "PSP-HLE-THREAD-TIME-001", "PSP-HLE-THREAD-TIME-002",
                "PSP-HLE-TIMER-ORDER-001", "PSP-HLE-UNLOAD-ARMED-001", "PSP-HLE-USER-MISC-001",
                "PSP-HLE-UTILITY-DIALOG-003", "PSP-HLE-UTILITY-DIALOG-004",
                "PSP-HLE-UTILITY-NONE-001", "PSP-HLE-VTIMER-001", "PSP-HLE-VTIMER-002",
                "PSP-HLE-VTIMER-003", "PSP-INTR-CAUSE-001", "PSP-IO-001", "PSP-IO-EOF-001", "PSP-IO-EOF-002", "PSP-KERNEL-001",
                "PSP-KERNEL-002", "PSP-KERNEL-MISC-001", "PSP-KERNEL-PARTITION-001",
                "PSP-KERNEL-PARTITION-002", "PSP-KERNEL-PARTITION-003", "PSP-KERNEL-SEM-001",
                "PSP-KERNEL-STATUS-001",
                "PSP-LLSC-001",
                "PSP-MODULE-START-001", "PSP-MPEG-YCBCR-001", "PSP-MUTEX-001", "PSP-REGISTRY-001", "PSP-SAFE-SCALAR-001", "PSP-SAS-002", "PSP-SAS-003",
                "PSP-SAS-004", "PSP-SAS-005", "PSP-SAS-006", "PSP-SAS-007", "PSP-SAS-008", "PSP-SAS-009", "PSP-SAS-010",
                "PSP-SAS-012",
                "PSP-SMOKE-001", "PSP-SYSTEM-001",
                "PSP-THREAD-003", "PSP-THREAD-EXIT-001", "PSP-TRACE-001", "PSP-TRANSPORT-001",
                "PSP-UMDIO-001", "PSP-VFPU-BASICARITH-001", "PSP-VFPU-CCCMOV-001", "PSP-VFPU-CMP-001",
                "PSP-VFPU-CONSTANTS-001", "PSP-VFPU-CONVERT-001", "PSP-VFPU-FORMS-001",
                "PSP-VFPU-FORMS2-001", "PSP-VFPU-FUNNEL-001", "PSP-VFPU-MFVMTV-001", "PSP-VFPU-PREFIX-001",
                "PSP-VFPU-PREFIX-002", "PSP-VFPU-PREFIX-003", "PSP-VFPU-PREFIX-004",
                "PSP-VFPU-QUADWB-001", "PSP-VFPU-RESERVED-001", "PSP-VFPU-ROUNDSEP-001", "PSP-VFPU-SORT-001",
                "PSP-VFPU-TRANSCENDENTAL-001", "PSP-VFPU-UNMODELED-001", "PSP-VFPU-VUS2I-001", "PSP-VFPU-WIDEDOT-001",
                "PSP-VFPU-WIDEROPS-001", "PSP-VRAM-MIRROR-001", "PSP-WAIT-001", "PSP-WAIT-KINDS-001",
            ],
        )
        self.assertIn("sceDmacTryMemcpy", promoted)
        rows = {t["id"]: t for t in document["tests"]}
        for api, test_ids in promoted.items():
            for test_id in test_ids:
                self.assertIn(api, rows[test_id]["apis"])
                self.assertEqual(rows[test_id]["hardware_evidence"], "MEASURED")

    def test_executable_coverage_of_a_dedicated_handler_is_host_tested(self) -> None:
        tier, _ = hle_manifest.evidence_tier(self._entry(selftest=True))
        self.assertEqual(tier, "HOST_TESTED")

    def test_exercising_a_generic_stub_is_not_evidence(self) -> None:
        tier, why = hle_manifest.evidence_tier(
            self._entry(classification="fake_success", cells=[{"api": "x", "scenario": ""}])
        )
        self.assertEqual(
            tier, "NOT_EVIDENCE",
            "entering h_ok proves the registry resolves, not that the API behaves",
        )
        self.assertIn("stub", why)

    def test_hardware_probe_on_fake_success_stub_stays_not_evidence(self) -> None:
        tier, why = hle_manifest.evidence_tier(
            self._entry(classification="fake_success", oracle=["PSP-SMOKE-001"])
        )
        self.assertEqual(tier, "NOT_EVIDENCE")
        self.assertIn("stub", why)

    def test_a_dedicated_handler_with_no_coverage_is_only_static(self) -> None:
        tier, _ = hle_manifest.evidence_tier(self._entry())
        self.assertEqual(tier, "STATICALLY_SUPPORTED")

    def test_every_tier_is_in_the_declared_vocabulary(self) -> None:
        for entry in (
            self._entry(oracle=["p"]), self._entry(selftest=True),
            self._entry(classification="fake_success"), self._entry(),
        ):
            self.assertIn(hle_manifest.evidence_tier(entry)[0], hle_manifest.EVIDENCE_TIERS)


class LiveEvidenceChainTests(unittest.TestCase):
    """The chain over the real tree, checked for shape rather than for a count."""

    chain: ClassVar[dict[str, Any]]
    by_nid: ClassVar[dict[str, dict[str, Any]]]

    @classmethod
    def setUpClass(cls) -> None:
        cls.chain = hle_manifest.build_evidence_chain()
        cls.by_nid = {e["nid"]: e for e in cls.chain["entries"]}

    def test_every_registration_appears_exactly_once(self) -> None:
        self.assertEqual(len(self.chain["entries"]), self.chain["registrations"])
        self.assertEqual(len(self.by_nid), self.chain["registrations"])

    def test_every_registration_is_reachable_from_the_production_runtime(self) -> None:
        self.assertEqual(
            self.chain["summary"]["not_reachable_from_production"], [],
            "a registration the shipping runtime cannot reach is either dead or a "
            "test-only registration masquerading as production evidence",
        )

    def test_tier_counts_cover_every_entry(self) -> None:
        self.assertEqual(
            sum(self.chain["summary"]["by_tier"].values()), len(self.chain["entries"])
        )

    def test_only_a_handler_that_always_stops_counts_as_a_stop(self) -> None:
        # sceKernelCreateVTimer stops for one unmeasured argument and works for every other.
        stops = {e["canonical_name"]: e["registration"]["stop_only"] for e in self.chain["entries"]}
        self.assertTrue(stops["sceKernelCreateNotifyCallback"])
        self.assertFalse(stops["sceKernelCreateVTimer"])
        self.assertTrue(self.by_nid["0x20fff560"]["exercised"]["hle_selftest_dispatch"])

    def test_a_label_whose_nid_is_not_reproducible_carries_a_shape(self) -> None:
        for entry in self.chain["entries"]:
            if entry["nid_derivation"]["independently_derived"]:
                self.assertIsNone(entry["nid_derivation"]["shape"])
            else:
                shape = entry["nid_derivation"]["shape"]
                self.assertIsNotNone(shape, entry["nid"])
                self.assertIn(shape["classification"], nid_name_proof.CLASSIFICATIONS)

    def test_the_imported_link_is_unknown_without_an_import_manifest(self) -> None:
        sample = next(iter(self.chain["entries"]))
        self.assertEqual(
            sample["imported"], "unknown: no import manifest supplied",
            "the retail import manifest is a private input; its absence must never "
            "be reported as 'this NID is not imported'",
        )

    def test_exercised_stubs_are_reported_rather_than_counted_as_coverage(self) -> None:
        expected_stubs = [
            {"nid": e["nid"], "name": e["canonical_name"], "handler": e["registration"]["handler"]}
            for e in self.chain["entries"]
            if e["registration"]["classification"] == "fake_success"
            and (
                e["exercised"]["conformance_cells"]
                or e["exercised"]["hle_selftest_dispatch"]
                or e["exercised"]["psp_oracle_probes"]
            )
        ]
        self.assertEqual(self.chain["summary"]["exercised_stubs"], expected_stubs)
        for stub in self.chain["summary"]["exercised_stubs"]:
            entry = self.by_nid[stub["nid"]]
            self.assertTrue(entry["exercised_stub"])
            self.assertEqual(entry["evidence_tier"], "NOT_EVIDENCE")

    def test_a_hardware_probe_api_reaches_its_registration(self) -> None:
        manifest = json.loads(hle_manifest.PSP_ORACLE_MANIFEST.read_text(encoding="utf-8"))
        apis = hle_manifest.oracle_exercised_apis(manifest)
        registered = {e["canonical_name"] for e in self.chain["entries"]}
        matched = []
        for api, probes in apis.items():
            if api in registered:
                matched.append(api)
                entry = next(e for e in self.chain["entries"] if e["canonical_name"] == api)
                self.assertEqual(entry["exercised"]["psp_oracle_probes"], probes)
        self.assertGreater(len(matched), 0, "at least one hardware-probe API must join a registration")


class ProfileZeroImportGateTests(unittest.TestCase):
    """#341 acceptance item 2: profile-zero imports may not silently stay unreviewed."""

    manifest: ClassVar[dict[str, Any]]
    live_unreviewed: ClassVar[list[int]]

    SYNTH_MANIFEST = {
        "registrations": [
            {"nid": "0x00000010", "name": "synthUnreviewed", "handler": "h_Alpha",
             "classification": "dedicated", "status": "unreviewed"},
            {"nid": "0x00000020", "name": "synthPartial", "handler": "h_Beta",
             "classification": "dedicated", "status": "partial"},
            {"nid": "0x00000030", "name": "synthStub", "handler": "h_ok",
             "classification": "fake_success", "status": "stub"},
        ],
    }

    @classmethod
    def setUpClass(cls) -> None:
        cls.manifest = build_manifest()
        cls.live_unreviewed = sorted(
            int(r["nid"], 16) for r in cls.manifest["registrations"]
            if r["classification"] == "dedicated" and r["status"] == "unreviewed"
        )

    def _module(self, tmp: str, nids: list[int]) -> Path:
        path = Path(tmp) / "guest.prx"
        path.write_bytes(build_import_elf([("SynthImports", nids)]))
        return path

    def _main(self, *argv: str) -> tuple[int, str]:
        err = io.StringIO()
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
            rc = hle_manifest.main(list(argv))
        return rc, err.getvalue()

    def test_an_unreviewed_import_missing_from_the_allowlist_fails(self) -> None:
        gate = hle_manifest.unreviewed_import_gate(self.SYNTH_MANIFEST, {0x10, 0x20, 0x30, 0x99}, {})
        self.assertEqual([r["nid"] for r in gate["imported_unreviewed"]], ["0x00000010"])
        self.assertEqual([r["nid"] for r in gate["unallowed"]], ["0x00000010"])
        self.assertEqual(gate["stale"], [])

    def test_an_allowlisted_unreviewed_import_passes(self) -> None:
        allow = {0x10: {"name": "synthUnreviewed", "issue": meta.PROFILE_ZERO_ISSUE}}
        gate = hle_manifest.unreviewed_import_gate(self.SYNTH_MANIFEST, {0x10, 0x20}, allow)
        self.assertEqual((gate["unallowed"], gate["stale"]), ([], []))

    def test_an_entry_that_is_no_longer_unreviewed_is_stale(self) -> None:
        allow = {
            0x20: {"name": "synthPartial", "issue": meta.PROFILE_ZERO_ISSUE},
            0x30: {"name": "synthStub", "issue": meta.PROFILE_ZERO_ISSUE},
        }
        gate = hle_manifest.unreviewed_import_gate(self.SYNTH_MANIFEST, {0x20, 0x30}, allow)
        self.assertEqual([r["nid"] for r in gate["stale"]], ["0x00000020", "0x00000030"])
        self.assertIn("no longer unreviewed", gate["stale"][0]["reason"])

    def test_an_entry_the_module_no_longer_imports_is_stale(self) -> None:
        allow = {0x10: {"name": "synthUnreviewed", "issue": meta.PROFILE_ZERO_ISSUE}}
        gate = hle_manifest.unreviewed_import_gate(self.SYNTH_MANIFEST, {0x20}, allow)
        self.assertEqual([(r["nid"], r["reason"]) for r in gate["stale"]],
                         [("0x00000010", "not imported by the module")])

    def test_an_empty_import_set_fails_closed(self) -> None:
        with self.assertRaises(ManifestError):
            hle_manifest.unreviewed_import_gate(self.SYNTH_MANIFEST, set(), {})

    def test_a_psp_module_supplies_its_imported_nids(self) -> None:
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            imports = hle_manifest.load_imports(self._module(tmp, [0x11111111, 0x22222222]))
        link = {"source": "psp module import table"}
        self.assertEqual(imports, {0x11111111: link, 0x22222222: link})

    def test_an_unreadable_module_import_table_is_an_error(self) -> None:
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "guest.prx"
            path.write_bytes(build_import_elf([("SynthImports", [0x11111111])], corrupt="null_nid_table"))
            with self.assertRaises(ManifestError):
                hle_manifest.load_imports(path)

    def test_the_live_allowlist_has_no_remaining_entries(self) -> None:
        self.assertEqual(meta.PROFILE_ZERO_UNREVIEWED_IMPORTS, {})

    def test_metadata_rejects_an_allowlist_entry_whose_handler_was_reviewed(self) -> None:
        reviewed = next(
            r for r in self.manifest["registrations"]
            if r["classification"] == "dedicated" and r["status"] == "partial"
        )
        stale = {int(reviewed["nid"], 16): {"name": reviewed["name"], "issue": meta.PROFILE_ZERO_ISSUE}}
        with mock.patch.object(meta, "PROFILE_ZERO_UNREVIEWED_IMPORTS", stale):
            with self.assertRaisesRegex(ManifestError, "is stale"):
                build_manifest()

    def test_metadata_rejects_an_allowlist_entry_without_the_tracking_issue(self) -> None:
        nid = self.live_unreviewed[0]
        name = next(r["name"] for r in self.manifest["registrations"] if int(r["nid"], 16) == nid)
        with mock.patch.object(meta, "PROFILE_ZERO_UNREVIEWED_IMPORTS", {nid: {"name": name, "issue": ""}}):
            with self.assertRaisesRegex(ManifestError, "tracking issue"):
                build_manifest()

    def test_the_cli_fails_on_an_unallowlisted_unreviewed_import(self) -> None:
        import tempfile
        extra = next(n for n in self.live_unreviewed if n not in meta.PROFILE_ZERO_UNREVIEWED_IMPORTS)
        with tempfile.TemporaryDirectory() as tmp:
            module = self._module(tmp, sorted(meta.PROFILE_ZERO_UNREVIEWED_IMPORTS) + [extra])
            rc, err = self._main("--out", str(Path(tmp) / "m.json"), "--imports", str(module),
                                 "--check-profile-zero-imports")
        self.assertEqual(rc, 1)
        self.assertIn(f"0x{extra:08x}", err)
        self.assertIn("not on PROFILE_ZERO_UNREVIEWED_IMPORTS", err)

    def test_the_cli_fails_on_a_stale_allowlist_entry(self) -> None:
        import tempfile
        unreviewed_nid = self.live_unreviewed[0]
        unreviewed = next(r for r in self.manifest["registrations"] if int(r["nid"], 16) == unreviewed_nid)
        allow = {unreviewed_nid: {"name": unreviewed["name"], "issue": meta.PROFILE_ZERO_ISSUE}}
        reviewed = next(
            int(r["nid"], 16) for r in self.manifest["registrations"]
            if r["classification"] == "dedicated" and r["status"] == "partial"
        )
        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(meta, "PROFILE_ZERO_UNREVIEWED_IMPORTS", allow):
            module = self._module(tmp, [reviewed])
            rc, err = self._main("--out", str(Path(tmp) / "m.json"), "--imports", str(module),
                                 "--check-profile-zero-imports")
        self.assertEqual(rc, 1)
        self.assertIn(f"stale PROFILE_ZERO_UNREVIEWED_IMPORTS entry 0x{unreviewed_nid:08x}", err)

    def test_the_cli_passes_when_every_unreviewed_import_is_allowlisted(self) -> None:
        import tempfile
        unreviewed_nid = self.live_unreviewed[0]
        unreviewed = next(r for r in self.manifest["registrations"] if int(r["nid"], 16) == unreviewed_nid)
        allow = {unreviewed_nid: {"name": unreviewed["name"], "issue": meta.PROFILE_ZERO_ISSUE}}
        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(meta, "PROFILE_ZERO_UNREVIEWED_IMPORTS", allow):
            module = self._module(tmp, [unreviewed_nid])
            rc, err = self._main("--out", str(Path(tmp) / "m.json"), "--imports", str(module),
                                 "--check-profile-zero-imports")
        self.assertEqual((rc, err), (0, ""))

    def test_the_cli_passes_for_the_reviewed_self_stop_with_empty_allowlist(self) -> None:
        import tempfile
        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(meta, "PROFILE_ZERO_UNREVIEWED_IMPORTS", {}):
            module = self._module(tmp, [0xD675EBB8])
            rc, err = self._main("--out", str(Path(tmp) / "m.json"), "--imports", str(module),
                                 "--check-profile-zero-imports")
        self.assertEqual((rc, err), (0, ""))

    def test_the_cli_requires_an_import_source(self) -> None:
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            hle_manifest.main(["--check-profile-zero-imports"])

    def test_the_evidence_chain_lists_imported_unreviewed_handlers(self) -> None:
        import tempfile
        nid = self.live_unreviewed[0]
        with tempfile.TemporaryDirectory() as tmp:
            chain = hle_manifest.build_evidence_chain(self.manifest, self._module(tmp, [nid]))
        self.assertEqual([r["nid"] for r in chain["summary"]["imported_unreviewed"]], [f"0x{nid:08x}"])
        entry = next(e for e in chain["entries"] if e["nid"] == f"0x{nid:08x}")
        self.assertEqual(entry["imported"], {"source": "psp module import table"})


class PpssppGapTests(unittest.TestCase):
    """#5680: the comparison with a PPSSPP checkout, on a synthetic one."""

    TABLES = """
const HLEFunction sceSynth[] = {
    {0X00000010, &WrapI_I<sceSynthHandled>, "sceSynthHandled", 'i', "i"},
    {0x0000ABCD, &WrapI_IU<sceSynthMissing>, "sceSynthMissing", 'i', "ix", HLE_NOT_IN_INTERRUPT},
    {0x00000020, nullptr, "sceSynthNobodyHas", '?', ""},
    // {0x00000030, &WrapI_V<sceSynthOld>, "sceSynthOld", 'i', ""},
};
"""

    def test_lists_only_what_ppsspp_implements_and_the_runtime_lacks(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp) / "Core" / "HLE"
            folder.mkdir(parents=True)
            (folder / "sceSynth.cpp").write_text(self.TABLES, encoding="utf-8")
            self.assertEqual(
                hle_manifest.ppsspp_gaps(Path(tmp), {0x10}),
                [{"nid": "0x0000abcd", "name": "sceSynthMissing", "source": "sceSynth.cpp"}],
            )

    def test_a_folder_without_the_tables_is_an_error(self) -> None:
        with tempfile.TemporaryDirectory() as tmp, self.assertRaisesRegex(ManifestError, "not a PPSSPP checkout"):
            hle_manifest.ppsspp_gaps(Path(tmp), set())


class ModuleBucketTests(unittest.TestCase):
    def test_sce_prefix_becomes_the_module_bucket(self) -> None:
        self.assertEqual(hle_manifest.derive_module("sceKernelWaitSema"), "sceKernel")
        self.assertEqual(hle_manifest.derive_module("sceAudioChReserve"), "sceAudio")

    def test_a_reserved_prefix_does_not_hide_the_module(self) -> None:
        self.assertEqual(hle_manifest.derive_module("__sceSasCore"), "sceSas")
        self.assertEqual(hle_manifest.derive_module("_sceKernelLockLwMutex"), "sceKernel")
        self.assertEqual(hle_manifest.derive_module("_sceAtracGetContextAddress"), "sceAtrac")

    def test_newlib_and_unknown_shapes_are_named_not_guessed(self) -> None:
        self.assertEqual(hle_manifest.derive_module("newlibSomeCall"), "newlib")
        self.assertEqual(hle_manifest.derive_module("moduleLogPrint"), "other")
        self.assertEqual(hle_manifest.derive_module("SomethingElse"), "other")
        # sceMpegBase* calls belong to the sceMpegbase library, not sceMpeg (#286).
        self.assertEqual(hle_manifest.derive_module("sceMpegBaseCscAvc"), "sceMpegbase")
        self.assertEqual(hle_manifest.derive_module("sceMpegbase_0530BE4E"), "sceMpegbase")
        self.assertEqual(hle_manifest.derive_module("sceMpegCreate"), "sceMpeg")


class TriageTests(unittest.TestCase):
    @staticmethod
    def _entry(nid, name, tier="STATICALLY_SUPPORTED", classification="dedicated",
               module="sceKernel", refs=()):
        return {
            "nid": nid,
            "canonical_name": name,
            "module": module,
            "evidence_tier": tier,
            "public_test_references": list(refs),
            "registration": {"handler": "h_X", "classification": classification},
        }

    def test_registrations_with_executable_evidence_are_not_ranked(self) -> None:
        entries = [
            self._entry("0x1", "a", tier="HOST_TESTED"),
            self._entry("0x2", "b", tier="HARDWARE_MEASURED"),
            self._entry("0x3", "c"),
        ]
        ranked = hle_manifest.triage_candidates(entries, 10)
        self.assertEqual([t["nid"] for t in ranked], ["0x3"],
                         "triage exists to rank what has no evidence yet")

    def test_an_unexercised_stub_outranks_an_unexercised_dedicated_handler(self) -> None:
        entries = [
            self._entry("0x1", "dedicated", classification="dedicated"),
            self._entry("0x2", "stub", tier="NOT_EVIDENCE", classification="fake_success"),
        ]
        ranked = hle_manifest.triage_candidates(entries, 10)
        self.assertEqual(
            ranked[0]["nid"], "0x2",
            "a stub nothing exercises silently reports success, which is worse than "
            "a dedicated handler nothing exercises",
        )

    def test_ranking_is_deterministic_for_equal_scores(self) -> None:
        entries = [self._entry("0x2", "b"), self._entry("0x1", "a")]
        ranked = hle_manifest.triage_candidates(entries, 10)
        self.assertEqual([t["nid"] for t in ranked], ["0x1", "0x2"])

    def test_every_score_component_is_published_with_the_score(self) -> None:
        ranked = hle_manifest.triage_candidates([self._entry("0x1", "a", refs=["t.py"])], 10)
        components = ranked[0]["score_components"]
        self.assertEqual(
            set(components),
            {"module_family_size", "family_norm", "public_test_mentions", "unexercised_stub"},
            "a ranking that cannot be argued with is editorial judgement in disguise",
        )
        self.assertEqual(ranked[0]["rank"], 1)

    def test_top_bounds_the_ranked_list(self) -> None:
        entries = [self._entry(f"0x{i}", f"n{i}") for i in range(1, 6)]
        self.assertEqual(len(hle_manifest.triage_candidates(entries, 2)), 2)

    def test_test_mentions_saturate_so_one_api_cannot_dominate(self) -> None:
        many = hle_manifest.triage_candidates(
            [self._entry("0x1", "a", refs=[f"t{i}.py" for i in range(10)])], 10
        )
        capped = hle_manifest.triage_candidates(
            [self._entry("0x1", "a", refs=["t0.py", "t1.py", "t2.py"])], 10
        )
        self.assertEqual(many[0]["score"], capped[0]["score"])


class LiveTriageTests(unittest.TestCase):
    chain: ClassVar[dict[str, Any]]

    @classmethod
    def setUpClass(cls) -> None:
        cls.chain = hle_manifest.build_evidence_chain(top=5)

    def test_triage_is_bounded_and_ranked(self) -> None:
        triage = self.chain["triage"]
        self.assertLessEqual(len(triage), 5)
        self.assertEqual([t["rank"] for t in triage], list(range(1, len(triage) + 1)))
        self.assertEqual(sorted(triage, key=lambda t: -t["score"]), triage)

    def test_nothing_already_exercised_is_ranked(self) -> None:
        for candidate in self.chain["triage"]:
            self.assertIn(candidate["evidence_tier"], ("STATICALLY_SUPPORTED", "NOT_EVIDENCE"))

    def test_module_counts_cover_every_registration(self) -> None:
        self.assertEqual(
            sum(self.chain["summary"]["by_module"].values()), len(self.chain["entries"])
        )

    def test_a_public_test_mention_is_not_reported_as_coverage(self) -> None:
        mentioned = [
            e for e in self.chain["entries"]
            if e["public_test_references"] and e["evidence_tier"] == "STATICALLY_SUPPORTED"
        ]
        self.assertTrue(
            mentioned,
            "a test file naming a NID must not by itself promote it out of "
            "STATICALLY_SUPPORTED; if nothing is left in that state the mention "
            "signal has silently become a coverage claim",
        )


class CensusTests(unittest.TestCase):
    manifest: ClassVar[dict[str, Any]]
    census: ClassVar[dict[str, Any]]
    raw_regs: ClassVar[list[dict[str, Any]]]

    @classmethod
    def setUpClass(cls) -> None:
        cls.manifest = build_manifest()
        cls.census = hle_manifest.build_census(cls.manifest)
        cls.raw_regs = [
            {"nid": int(r["nid"], 16), "handler": r["handler"], "name": r["name"]}
            for r in cls.manifest["registrations"]
        ]

    def test_route_a_mixed_handlers_are_split_from_unmeasured_nids(self) -> None:
        by_nid = {
            int(row["nid"], 16): row["handler"]
            for row in self.manifest["registrations"]
        }
        groups = (
            (
                "LwMutex blocking versus callback locks",
                (0x7CFF8CF3, 0xBEA46419),
                (0x31327F19, 0x1FC64E09),
            ),
            (
                "Dcache range operations versus writeback-invalidate and Icache",
                (0x3EE30821, 0xBFA98062),
                (0x34B9FA9E, 0xC2DF770E),
            ),
            (
                "Dcache writeback-all versus writeback-invalidate and Icache",
                (0x79D1C3FA,),
                (0xB435DEC5, 0x920F104A, 0xD8779AC6),
            ),
        )
        for label, route_a_nids, unmeasured_nids in groups:
            with self.subTest(group=label):
                self.assertTrue(
                    all(nid in by_nid for nid in (*route_a_nids, *unmeasured_nids)),
                    f"{label}: expected registrations disappeared",
                )
                route_a_handlers = {by_nid[nid] for nid in route_a_nids}
                unmeasured_handlers = {by_nid[nid] for nid in unmeasured_nids}
                self.assertTrue(
                    route_a_handlers.isdisjoint(unmeasured_handlers),
                    f"{label}: a measured route-A handler still owns unmeasured NIDs",
                )

    def test_census_covers_every_dedicated_handler(self) -> None:
        generic = set(meta.GENERIC_SUCCESS_HANDLERS) | {"h_ControlledUnsupported"}
        expected_handlers = {
            r["handler"]
            for r in self.manifest["registrations"]
            if r["handler"] not in generic and r["classification"] != "fake_success"
        }
        census_handlers = {h["handler"] for h in self.census["handlers"]}
        self.assertEqual(census_handlers, expected_handlers)
        self.assertGreaterEqual(len(census_handlers), 350)
        self.assertEqual(self.census["summary"]["total_dedicated_handlers"], len(expected_handlers))

    def test_census_totals_are_internally_consistent(self) -> None:
        # Invariants rather than pinned totals: adding a registration must not need
        # a hand edit here (the generated inventory block guards the published counts).
        summary = self.census["summary"]
        self.assertEqual(sum(summary["registration_classification"].values()),
                         summary["total_registrations"])
        self.assertEqual(summary["total_registrations"], len(self.manifest["registrations"]))
        self.assertEqual(sum(summary["by_status"].values()), summary["total_dedicated_handlers"])
        self.assertEqual(sum(summary["by_status_registrations"].values()),
                         summary["total_dedicated_registrations"])
        self.assertEqual(set(summary["by_status"]), set(summary["by_status_registrations"]))
        for status, handlers in summary["by_status"].items():
            with self.subTest(status=status):
                self.assertLessEqual(handlers, summary["by_status_registrations"][status])

    def test_partial_census_entries_preserve_named_route_evidence(self) -> None:
        by_handler = {entry["handler"]: entry for entry in self.census["handlers"]}
        for handler in ("h_DisplaySetFrameBuf", "h_DisplayWaitVblankStart"):
            with self.subTest(handler=handler):
                self.assertTrue(by_handler[handler]["evidence"])
                self.assertTrue(by_handler[handler]["limitation"])

    def test_issue_341_route_a_batch_1_is_tied_to_cited_cells(self) -> None:
        expected = {
            "h_AudioChRelease": ("partial", "PSP-AUDIO-001", "audio-ch-release"),
            "h_AudioChReserve": ("partial", "PSP-AUDIO-001", "audio-ch-reserve"),
            "h_AudioRestLen": ("partial", "PSP-AUDIO-001", "audio-ch-query-before"),
            "h_AudioOutput2Rest": ("partial", "PSP-AUDIO-001", "audio-out2-query-before"),
            "h_AudioOutput2Blocking": ("partial", "PSP-AUDIO-001", "audio-out2-output-blocking"),
            "h_AudioOutput2Release": ("partial", "PSP-AUDIO-001", "audio-out2-release"),
            "h_AudioOutput2Reserve": ("partial", "PSP-AUDIO-001", "audio-out2-reserve"),
            "h_AudioOutputBlocking": ("partial", "PSP-AUDIO-001", "audio-ch-output-blocking-0"),
            "h_GeEdramGetAddr": ("complete", "PSP-HLE-GE-EDRAM-001", "edram-addr"),
            "h_GeEdramGetSize": ("complete", "PSP-HLE-GE-EDRAM-001", "edram-size"),
        }
        by_handler = {entry["handler"]: entry for entry in self.census["handlers"]}
        for handler, (status, evidence_id, cell) in expected.items():
            with self.subTest(handler=handler):
                entry = by_handler[handler]
                self.assertEqual(entry["status"], status)
                evidence = "\n".join(entry.get("evidence", []))
                self.assertIn(evidence_id, evidence)
                self.assertIn(cell, evidence)
                if status == "partial":
                    self.assertTrue(entry.get("limitation"))

    @staticmethod
    def _fixture_constant(path: Path, name: str) -> int | tuple[int, ...]:
        tree = ast.parse(path.read_text(encoding="utf-8"))
        assignments = {}
        for statement in tree.body:
            if isinstance(statement, ast.Assign):
                for target in statement.targets:
                    if isinstance(target, ast.Name):
                        assignments[target.id] = statement.value

        def resolve(node: ast.expr) -> int | tuple[int, ...]:
            if isinstance(node, ast.Constant) and type(node.value) is int:
                return node.value
            if isinstance(node, ast.Name):
                if node.id not in assignments:
                    raise AssertionError(f"{path} refers to undefined constant {node.id!r}")
                return resolve(assignments[node.id])
            if isinstance(node, (ast.Tuple, ast.List)):
                return cast(tuple[int, ...], tuple(resolve(element) for element in node.elts))
            raise AssertionError(f"{path} has unsupported import constant {name!r}")

        if name not in assignments:
            raise AssertionError(f"{path} has no {name!r} import constant")
        return resolve(assignments[name])

    def test_public_smoke_route_imports_are_not_unreviewed(self) -> None:
        # Covers the production-smoke and display-smoke guests only. The
        # profile-zero guest's imports (audio, controller, I/O, threads) still
        # route to unreviewed handlers; that gate is open work under #341.
        production_nid = cast(
            int,
            self._fixture_constant(ROOT / "tests" / "fixtures" / "production_smoke" / "generate.py", "NID"),
        )
        display_nids = cast(
            tuple[int, ...],
            self._fixture_constant(ROOT / "tests" / "fixtures" / "display_smoke" / "generate.py", "NIDS"),
        )
        route_nids = {production_nid, *display_nids}
        registrations = {
            int(reg["nid"], 16): reg for reg in self.manifest["registrations"]
        }
        missing = sorted(route_nids - registrations.keys())
        self.assertEqual(
            missing,
            [],
            "public production-smoke imports must resolve to an HLE registration",
        )
        unreviewed = [
            f"{registrations[nid]['name']} ({nid:#010x})"
            for nid in sorted(route_nids)
            if registrations[nid]["status"] == "unreviewed"
        ]
        self.assertEqual(
            unreviewed,
            [],
            "public production/display smoke imports must have a reviewed semantic status",
        )

    def test_documented_hle_census_matches_generated_source(self) -> None:
        text = (ROOT / "docs" / "HLE_AND_WORKAROUND_INVENTORY.md").read_text(
            encoding="utf-8"
        )
        begin = "<!-- BEGIN GENERATED HLE STATUS CENSUS -->"
        end = "<!-- END GENERATED HLE STATUS CENSUS -->"
        self.assertEqual(text.count(begin), 1, "inventory needs one generated census block")
        self.assertEqual(text.count(end), 1, "inventory needs one generated census block")
        actual = text.split(begin, 1)[1].split(end, 1)[0].strip("\r\n")
        expected = hle_manifest.render_census_markdown(
            self.census, heading_level=3
        ).rstrip("\r\n")
        self.assertEqual(
            actual,
            expected,
            "HLE inventory census is stale; run python tools/regen_all.py",
        )

    def test_partial_with_evidence_still_needs_a_limitation(self) -> None:
        with mock.patch.dict(meta.HANDLER_LIMITATIONS, {"h_DisplaySetFrameBuf": ""}):
            self.assertTrue(meta.HANDLER_EVIDENCE.get("h_DisplaySetFrameBuf"))
            with self.assertRaises(ManifestError) as ctx:
                hle_manifest.validate_meta(self.raw_regs)
        self.assertIn("has no named limitation", str(ctx.exception))

    def test_evidence_anchor_must_exist_in_the_cited_file(self) -> None:
        for bogus in ("Makefile:display-smoke-run-renamed",
                      "tests/fixtures/display_smoke/generate.py:verify_renamed",
                      "tools/test_sched_invariants.py:test_no_such_test_341"):
            with self.subTest(evidence=bogus):
                with mock.patch.dict(meta.HANDLER_EVIDENCE, {"h_DisplaySetFrameBuf": [bogus]}):
                    with self.assertRaises(ManifestError) as ctx:
                        hle_manifest.validate_meta(self.raw_regs)
                self.assertIn("does not define", str(ctx.exception))

    def test_documented_regeneration_command_reproduces_the_inventory_block(self) -> None:
        import tempfile
        text = (ROOT / "docs" / "HLE_AND_WORKAROUND_INVENTORY.md").read_text(encoding="utf-8")
        block = text.split("<!-- BEGIN GENERATED HLE STATUS CENSUS -->", 1)[1]
        block = block.split("<!-- END GENERATED HLE STATUS CENSUS -->", 1)[0].strip("\r\n")
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "hle_census.md"
            manifest_out = Path(tmp) / "hle_manifest.json"
            rc = hle_manifest.main(["--out", str(manifest_out), "--census-markdown", str(out),
                                    "--census-heading-level", "3"])
            self.assertEqual(rc, 0)
            self.assertEqual(out.read_text(encoding="utf-8").strip("\r\n"), block)

    def test_complete_without_evidence_is_rejected(self) -> None:
        with mock.patch.dict(meta.HANDLER_EVIDENCE, {"h_DisplayGetFramePerSec": []}):
            with self.assertRaises(ManifestError) as ctx:
                hle_manifest.validate_meta(self.raw_regs)
            self.assertIn("has no evidence metadata", str(ctx.exception))

    def test_complete_without_executable_evidence_is_rejected(self) -> None:
        with mock.patch.dict(
            meta.HANDLER_EVIDENCE,
            {"h_DisplayGetFramePerSec": ["public ABI contract (sceDisplayGetFramePerSec)"]},
        ):
            with self.assertRaises(ManifestError) as ctx:
                hle_manifest.validate_meta(self.raw_regs)
            self.assertIn("has no named executable evidence", str(ctx.exception))

    def test_complete_with_nonexistent_evidence_file_is_rejected(self) -> None:
        with mock.patch.dict(
            meta.HANDLER_EVIDENCE, {"h_DisplayGetFramePerSec": ["tools/test_nonexistent_341.py"]}
        ):
            with self.assertRaises(ManifestError) as ctx:
                hle_manifest.validate_meta(self.raw_regs)
            self.assertIn("cites non-existent evidence file", str(ctx.exception))

    def test_partial_with_nonexistent_evidence_file_is_rejected(self) -> None:
        with mock.patch.dict(
            meta.HANDLER_EVIDENCE,
            {"h_DisplaySetFrameBuf": ["tests/fixtures/test_nonexistent_341.py"]},
        ):
            with self.assertRaises(ManifestError) as ctx:
                hle_manifest.validate_meta(self.raw_regs)
            self.assertIn("cites non-existent evidence file", str(ctx.exception))

    def test_partial_without_limitation_is_rejected(self) -> None:
        with mock.patch.dict(meta.HANDLER_LIMITATIONS, {"h_DmacMemcpy": ""}):
            with self.assertRaises(ManifestError) as ctx:
                hle_manifest.validate_meta(self.raw_regs)
            self.assertIn("has no named limitation", str(ctx.exception))

    def test_compatibility_without_limitation_is_rejected(self) -> None:
        with mock.patch.dict(meta.HANDLER_LIMITATIONS, {"h_UmdGetErrorStat": ""}):
            with self.assertRaises(ManifestError) as ctx:
                hle_manifest.validate_meta(self.raw_regs)
            self.assertIn("has no named limitation", str(ctx.exception))

    def test_new_partial_without_evidence_is_rejected(self) -> None:
        self.assertNotIn("h_CreateNotifyCallback", meta.HANDLER_EVIDENCE)
        with mock.patch.dict(meta.HANDLER_STATUS, {"h_CreateNotifyCallback": "partial"}), \
                mock.patch.dict(meta.HANDLER_LIMITATIONS, {"h_CreateNotifyCallback": "a limit (#341)"}):
            with self.assertRaises(ManifestError) as ctx:
                hle_manifest.validate_meta(self.raw_regs)
        self.assertIn("cites no evidence", str(ctx.exception))

    def test_ratchet_entry_that_gained_evidence_is_rejected(self) -> None:
        self.assertTrue(meta.HANDLER_EVIDENCE["h_DmacMemcpy"])
        with mock.patch.object(meta, "PARTIAL_WITHOUT_EVIDENCE", meta.PARTIAL_WITHOUT_EVIDENCE | {"h_DmacMemcpy"}):
            with self.assertRaises(ManifestError) as ctx:
                hle_manifest.validate_meta(self.raw_regs)
        self.assertIn("now cites evidence", str(ctx.exception))

    def test_ratchet_entry_that_left_partial_is_rejected(self) -> None:
        with mock.patch.object(meta, "PARTIAL_WITHOUT_EVIDENCE", meta.PARTIAL_WITHOUT_EVIDENCE | {"h_DmacMemcpy"}), \
                mock.patch.dict(meta.HANDLER_EVIDENCE), \
                mock.patch.dict(meta.HANDLER_STATUS, {"h_DmacMemcpy": "unreviewed"}):
            del meta.HANDLER_EVIDENCE["h_DmacMemcpy"]
            with self.assertRaises(ManifestError) as ctx:
                hle_manifest.validate_meta(self.raw_regs)
        self.assertIn("no longer a partial or compatibility handler", str(ctx.exception))

    def test_cited_oracle_id_must_exist(self) -> None:
        with mock.patch.dict(
            meta.HANDLER_EVIDENCE,
            {"h_DisplaySetFrameBuf": ["docs/HARDWARE_ORACLE.md (PSP-NOSUCH-ROW-999)"]},
        ):
            with self.assertRaises(ManifestError) as ctx:
                hle_manifest.validate_meta(self.raw_regs)
        self.assertIn("PSP-NOSUCH-ROW-999", str(ctx.exception))

    def test_interrupt_display_timer_ctrl_batch_has_evidence_and_named_limits(self) -> None:
        """The #341 graduation batch: each handler cites evidence and names what is unmeasured."""
        batch = (
            "h_CpuSuspendIntr", "h_CpuResumeIntr", "h_CpuResumeIntrWithSync",
            "h_CpuIsIntrSuspended", "h_DisplayGetAccumulatedHcount", "h_DisplayGetVcount",
            "h_SetVTimerHandler", "h_SetVTimerHandlerWide", "h_CancelVTimerHandler",
            "h_AllocPartitionMemory", "h_CtrlReadBuffer", "h_CtrlPeekBufferPositive",
            "h_CtrlReadBufferNegative", "h_CtrlPeekBufferNegative",
        )
        for handler in batch:
            with self.subTest(handler=handler):
                self.assertEqual(meta.HANDLER_STATUS.get(handler), "partial")
                self.assertTrue(meta.HANDLER_EVIDENCE.get(handler))
                self.assertIn("#341", meta.HANDLER_LIMITATIONS.get(handler, ""))
                self.assertNotIn(handler, meta.PARTIAL_WITHOUT_EVIDENCE)
        # The profile-zero imports that moved off `unreviewed` leave the allowlist.
        for nid in (0x092968F4, 0x5F10D406, 0x237DBD4F, 0x1F803938):
            self.assertNotIn(nid, meta.PROFILE_ZERO_UNREVIEWED_IMPORTS)

    def test_profile_zero_thread_memory_ge_batch_has_evidence_and_named_limits(self) -> None:
        """The second #341 profile-zero batch: cited evidence, named limits, allowlist shrunk."""
        batch = ("h_MaxFreeMemSize", "h_GeSetCallback", "h_GeUnsetCallback", "h_LockLwMutex")
        for handler in batch:
            with self.subTest(handler=handler):
                self.assertEqual(meta.HANDLER_STATUS.get(handler), "partial")
                self.assertTrue(meta.HANDLER_EVIDENCE.get(handler))
                self.assertIn("#341", meta.HANDLER_LIMITATIONS.get(handler, ""))
                self.assertNotIn(handler, meta.PARTIAL_WITHOUT_EVIDENCE)
        for nid in (0xA291F107, 0xA4FC06A4, 0x05DB22CE, 0xBEA46419):
            self.assertNotIn(nid, meta.PROFILE_ZERO_UNREVIEWED_IMPORTS)

    def test_census_is_deterministic(self) -> None:
        c1 = hle_manifest.build_census(self.manifest)
        c2 = hle_manifest.build_census(self.manifest)
        self.assertEqual(json.dumps(c1, sort_keys=True), json.dumps(c2, sort_keys=True))
        self.assertEqual(hle_manifest.render_census_markdown(c1), hle_manifest.render_census_markdown(c2))

    def test_census_cli_output(self) -> None:
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            manifest_out = Path(td) / "manifest.json"
            json_out = Path(td) / "census.json"
            md_out = Path(td) / "census.md"
            rc = hle_manifest.main([
                "--out", str(manifest_out),
                "--census", str(json_out),
                "--census-markdown", str(md_out),
            ])
            self.assertEqual(rc, 0)
            self.assertTrue(manifest_out.exists())
            self.assertTrue(json_out.exists())
            self.assertTrue(md_out.exists())
            loaded = json.loads(json_out.read_text(encoding="ascii"))
            self.assertEqual(loaded["schema"], 2)
            self.assertEqual(loaded["schema"], hle_manifest.CENSUS_SCHEMA)
            self.assertGreaterEqual(loaded["summary"]["total_dedicated_handlers"], 350)
            md_text = md_out.read_text(encoding="utf-8")
            self.assertIn("# HLE Semantic Status Census", md_text)
            self.assertIn("| `sceKernel` |", md_text)

    def test_census_json_alias_writes_the_same_machine_artifact(self) -> None:
        import tempfile

        with tempfile.TemporaryDirectory() as td:
            canonical_json = Path(td) / "census.json"
            alias_json = Path(td) / "alias.json"
            args = ["--out", str(Path(td) / "manifest.json")]
            self.assertEqual(hle_manifest.main([*args, "--census", str(canonical_json)]), 0)
            self.assertEqual(hle_manifest.main([*args, "--census-json", str(alias_json)]), 0)
            self.assertEqual(
                alias_json.read_text(encoding="ascii"),
                canonical_json.read_text(encoding="ascii"),
                "--census-json must be the same artifact as --census, not a second format",
            )

    def test_one_artifact_surfaces_every_status_and_registration_class(self) -> None:
        # The census is the one current machine source for HLE status, so a status or
        # a registration class missing from it is a count a reader has to recompute.
        import tempfile

        with tempfile.TemporaryDirectory() as td:
            json_out = Path(td) / "census.json"
            md_out = Path(td) / "census.md"
            self.assertEqual(
                hle_manifest.main([
                    "--out", str(Path(td) / "manifest.json"),
                    "--census-json", str(json_out),
                    "--census-markdown", str(md_out),
                    "--census-heading-level", "3",
                ]),
                0,
            )
            census = json.loads(json_out.read_text(encoding="ascii"))
            md_text = md_out.read_text(encoding="utf-8")

        summary = census["summary"]
        self.assertEqual(set(summary["by_status"]), set(hle_manifest.CENSUS_STATUSES))
        self.assertEqual(
            set(summary["registration_classification"]),
            {"dedicated", "fake_success", "controlled_unsupported"},
        )
        self.assertEqual(
            sum(summary["registration_classification"].values()),
            summary["total_registrations"],
        )
        # Dedicated-but-unreviewed, fake-success, controlled-unsupported, partial and
        # compatibility all have to be readable from the artifact, not just summed.
        for status in hle_manifest.CENSUS_STATUSES:
            with self.subTest(status=status):
                self.assertIn(
                    f"| `{status}` | {summary['by_status'][status]} | "
                    f"{summary['by_status_registrations'][status]} |",
                    md_text,
                )
        for classification, count in summary["registration_classification"].items():
            with self.subTest(classification=classification):
                self.assertIn(f"{classification} **{count}**", md_text)
        printed = hle_manifest.format_census_summary(census)
        self.assertIn(f"{summary['total_registrations']} registrations", printed)
        self.assertIn(f"fake_success {summary['registration_classification']['fake_success']}", printed)
        for status in hle_manifest.CENSUS_STATUSES:
            self.assertIn(f"{status} {summary['by_status'][status]}", printed)

    def test_live_metadata_promotion_and_limitation_invariants(self) -> None:
        for handler, status in meta.HANDLER_STATUS.items():
            if status == "complete":
                ev = meta.HANDLER_EVIDENCE.get(handler, [])
                self.assertTrue(ev, f"{handler} must have evidence")
                for e in ev:
                    self.assertTrue(isinstance(e, str) and e.strip(), f"{handler} has empty evidence")
            elif status in ("partial", "compatibility"):
                lim = meta.HANDLER_LIMITATIONS.get(handler, "")
                self.assertTrue(isinstance(lim, str) and lim.strip(), f"{handler} must have limitation")

    def test_issue_1380_io_seek_002_limits_are_recorded(self) -> None:
        open_lim = meta.HANDLER_LIMITATIONS["h_IoOpen"]
        self.assertIn("PSP-HLE-IO-SEEK-002", open_lim)
        self.assertIn("ms0:", open_lim)
        self.assertIn("fatms0:", open_lim)
        self.assertIn("missing parent", open_lim.lower())

        write_lim = meta.HANDLER_LIMITATIONS["h_IoWrite"]
        self.assertIn("PSP-HLE-IO-SEEK-002", write_lim)
        self.assertIn("pending", write_lim.lower())
        self.assertIn("fatms0:", write_lim)

        async_write_lim = meta.HANDLER_LIMITATIONS["h_IoWriteAsync"]
        self.assertIn("PSP-HLE-IO-SEEK-002", async_write_lim)
        self.assertIn("pending", async_write_lim.lower())
        self.assertIn("fatms0:", async_write_lim)

        for handler in ("h_IoLseek", "h_IoLseek32"):
            with self.subTest(handler=handler):
                limitation = meta.HANDLER_LIMITATIONS[handler]
                self.assertIn("PSP-HLE-IO-SEEK-002", limitation)
                self.assertIn("flash0:/font/ltn0.pgf", limitation)
                self.assertIn("async", limitation.lower())


class _AnchorScanGuard:
    """``re`` for the evidence-anchor check: records each anchored attempt, refuses any scan."""

    escape = staticmethod(re.escape)
    MULTILINE = re.MULTILINE

    def __init__(self) -> None:
        self.attempts: list[int] = []

    def compile(self, source: str, flags: int = 0) -> _AnchorScanGuard._Pattern:
        return self._Pattern(re.compile(source, flags), self.attempts)

    def __getattr__(self, name: str) -> Any:
        raise AssertionError(f"the anchor check called re.{name}, which tries every position of the file")

    class _Pattern:
        def __init__(self, pattern: re.Pattern[str], attempts: list[int]) -> None:
            self.pattern = pattern
            self.attempts = attempts

        def match(self, text: str, pos: int = 0) -> re.Match[str] | None:
            self.attempts.append(pos)
            return self.pattern.match(text, pos)

        def __getattr__(self, name: str) -> Any:
            raise AssertionError(f"the anchor check called Pattern.{name}, which tries every position")


class EvidenceAnchorScanTests(unittest.TestCase):
    """The evidence-anchor check answers as a search of the whole file would, without that search.

    ``validate_meta`` checks about 500 cited anchors against the Makefile and the cited tests on
    every ``build_manifest`` call. One ``re.search`` per name over the whole file, with a pattern
    that opens with ``\\b`` or a multiline ``^``, tried every position: about 6 s of each call,
    paid by every tool and test that builds the manifest.
    """

    # (file name, text, anchor, whether the file defines the anchor)
    CASES = (
        ("evidence.py", "def test_alpha(self):\n", "test_alpha", True),
        ("evidence.py", "test_alpha", "test_alpha", True),
        ("evidence.py", "def test_alphabet(self):\n", "test_alpha", False),
        ("evidence.py", "def xtest_alpha(self):\n", "test_alpha", False),
        ("evidence.py", "def _test_alpha(self):\n", "test_alpha", False),
        ("evidence.py", "def étest_alpha(self):\n", "test_alpha", False),
        ("evidence.py", "xtest_alpha test_alphas\ntest_alpha()\n", "test_alpha", True),
        ("evidence.py", "xa-a-a\n", "a-a", True),
        ("evidence.py", "class Cells:\n    def test_one(self): ...\n", "Cells.test_one", True),
        ("evidence.py", "class Cells:\n    def test_two(self): ...\n", "Cells.test_one", False),
        ("Makefile", "display-smoke-run: display-smoke\n", "display-smoke-run", True),
        ("Makefile", "x := 1\ndisplay-smoke-run :\n", "display-smoke-run", True),
        ("Makefile", "all: display-smoke-run\n", "display-smoke-run", False),
        ("Makefile", "\tdisplay-smoke-run: x\n", "display-smoke-run", False),
        ("Makefile", "display-smoke-run-renamed: x\n", "display-smoke-run", False),
        ("Makefile", "# display-smoke-run: x\ndisplay-smoke-run:\n", "display-smoke-run", True),
    )

    def _cited(self, index: int, name: str, text: str) -> Path:
        holder = tempfile.TemporaryDirectory(prefix="nk-anchor-scan-")
        self.addCleanup(holder.cleanup)
        path = Path(holder.name) / str(index) / name
        path.parent.mkdir()
        path.write_bytes(text.encode("utf-8"))
        self.addCleanup(hle_manifest._EVIDENCE_FILE_CACHE.pop, path.resolve(), None)
        return path

    @staticmethod
    def _searched(name: str, text: str, anchor: str) -> bool:
        """The answer of one whole-file search per name, as the check gave it before."""
        if name == "Makefile":
            return re.search(rf"^{re.escape(anchor)}\s*:", text, re.MULTILINE) is not None
        return all(re.search(rf"\b{re.escape(part)}\b", text) for part in anchor.split(".") if part)

    def test_the_check_answers_as_a_whole_file_search(self) -> None:
        for index, (name, text, anchor, defined) in enumerate(self.CASES):
            with self.subTest(name=name, text=text, anchor=anchor):
                self.assertEqual(self._searched(name, text, anchor), defined)
                path = self._cited(index, name, text)
                self.assertEqual(hle_manifest._evidence_anchor_present(path, anchor), defined)

    def test_each_attempt_starts_where_the_cited_name_does(self) -> None:
        """No whole-file scan: the pattern is tried only where the name starts, in file order."""
        for index, (name, text, anchor, defined) in enumerate(self.CASES):
            with self.subTest(name=name, text=text, anchor=anchor):
                path = self._cited(index, name, text)
                guard = _AnchorScanGuard()
                with mock.patch.object(hle_manifest, "re", guard):
                    self.assertEqual(hle_manifest._evidence_anchor_present(path, anchor), defined)
                parts = [anchor] if name == "Makefile" else [part for part in anchor.split(".") if part]
                starts = sorted({index for part in parts for index in _occurrences(text, part)})
                self.assertTrue(set(guard.attempts) <= set(starts), guard.attempts)
                self.assertEqual(len(guard.attempts), len(set(guard.attempts)), guard.attempts)
        # The name's third occurrence is the first whole word: three attempts, at each start.
        path = self._cited(len(self.CASES), "evidence.py", "xtest_alpha test_alphas\ntest_alpha()\n")
        guard = _AnchorScanGuard()
        with mock.patch.object(hle_manifest, "re", guard):
            self.assertTrue(hle_manifest._evidence_anchor_present(path, "test_alpha"))
        self.assertEqual(guard.attempts, [1, 12, 24])


def _occurrences(text: str, literal: str) -> list[int]:
    """Every index where ``literal`` starts in ``text``, overlapping ones included."""
    return [index for index in range(len(text)) if text.startswith(literal, index)]


if __name__ == "__main__":
    unittest.main()
