# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Pin the nkstate v1 container (#2146, #2147) in Python and against the C reader.

The executable proof is ``make nkstate-selftest`` (tests/native/nkstate_selftest.c): a
guest program saved mid-run, restored into a clobbered arena and continued, against an
uninterrupted run. These tests run anywhere and keep ``tools/nkstate.py``, ``src/rt/nkstate.c``
and the CpuState ABI in step: one golden file both writers must produce byte for byte, the
same refusal names in the same order, and every refusal the Python reader makes.
"""

from __future__ import annotations

import ast
import hashlib
import re
import struct
import unittest
from pathlib import Path
from typing import BinaryIO, cast
from unittest import mock

from tools import hle_sources, nkstate
from tools.test_cpu_lle import makefile_link_recipes

ROOT = Path(__file__).resolve().parents[1]
RECOMP_H = (ROOT / "src" / "rt" / "recomp.h").read_text(encoding="utf-8")
NKSTATE_C = (ROOT / "src" / "rt" / "nkstate.c").read_text(encoding="utf-8")
NKSTATE_H = (ROOT / "src" / "rt" / "nkstate.h").read_text(encoding="utf-8")
SELFTESTS_MK = (ROOT / "mk" / "selftests.mk").read_text(encoding="utf-8")
SELFTEST_C = (ROOT / "tests" / "native" / "nkstate_selftest.c").read_text(encoding="utf-8")

#: The file tests/native/nkstate_selftest.c test_golden writes.
GOLDEN_SHA256 = "2be4fb0c0c28c07cc701b8a1ba35283fcaad29bee3fa8b590b9a8ac2f8555a2d"

SELF = nkstate.Identity(
    kind=nkstate.KIND_STATE,
    executable=bytes(0xA0 + i for i in range(32)),
    runtime="4f1d2c3b4a5968778695a4b3c2d1e0f001122334",
    disc_id="NKTEST00001",
    flags=nkstate.FLAG_DETERMINISTIC_CLOCK,
)
SEGMENTS = [nkstate.Segment("SEGA", 1, b"segment-a"), nkstate.Segment("SEGB", 2, b"segment-b-longer")]
VERSIONS = {"SEGA": 1, "SEGB": 2}

OFF_FORMAT, OFF_KIND, OFF_ABI, OFF_CPUSIZE = 8, 12, 16, 20
OFF_EXE, OFF_RUNTIME, OFF_DISC, OFF_FLAGS, OFF_COUNT, OFF_TABLE = 24, 56, 120, 136, 140, 144


def _good() -> bytes:
    return nkstate.build(SELF, SEGMENTS)


def _put32(data: bytearray, offset: int, value: int) -> None:
    struct.pack_into("<I", data, offset, value)


def _rehash(data: bytearray) -> None:
    data[-32:] = hashlib.sha256(bytes(data[:-32])).digest()


class GoldenTest(unittest.TestCase):
    def test_python_writer_matches_the_c_golden(self) -> None:
        image = nkstate.build(SELF, [nkstate.Segment("TEST", 1, b"nakagawa-state")])
        self.assertEqual(hashlib.sha256(image).hexdigest(), GOLDEN_SHA256)
        self.assertIn(f'#define GOLDEN_SHA256 "{GOLDEN_SHA256}"', SELFTEST_C)

    def test_cpustate_abi_matches_recomp_h(self) -> None:
        match = re.search(r"#define SR_CPUSTATE_ABI_VERSION (\d+)u", RECOMP_H)
        assert match is not None, "recomp.h has no SR_CPUSTATE_ABI_VERSION"
        self.assertEqual(int(match.group(1)), nkstate.ABI_VERSION)

    def test_header_layout_matches_c(self) -> None:
        self.assertEqual(nkstate.HEADER.size, OFF_TABLE)
        self.assertIn('#define NKSTATE_MAGIC "NKSTATE1"', NKSTATE_H)
        self.assertIn("#define NKSTATE_FORMAT_VERSION 1u", NKSTATE_H)
        self.assertIn(f"#define NKSTATE_MAX_SEGMENTS {nkstate.MAX_SEGMENTS}u", NKSTATE_H)

    def test_refusal_names_match_c_in_order(self) -> None:
        names = re.findall(r'\[NKSTATE_[A-Z_]+\] = "([a-z-]+)"', NKSTATE_C)
        # The C table also has the names only a capture or a load can give.
        self.assertEqual(tuple(n for n in names if n in nkstate.REASONS), nkstate.REASONS)
        self.assertEqual(names[1:1 + len(nkstate.REASONS)], list(nkstate.REASONS))


class ParseTest(unittest.TestCase):
    def assertRefused(self, data: bytes, reason: str, **kwargs) -> None:
        kwargs.setdefault("self_identity", SELF)
        kwargs.setdefault("segment_versions", VERSIONS)
        kwargs.setdefault("require_deterministic_clock", True)
        with self.assertRaises(nkstate.StateError) as ctx:
            nkstate.parse(data, **kwargs)
        self.assertEqual(ctx.exception.reason, reason, str(ctx.exception))

    def test_round_trip(self) -> None:
        state = nkstate.parse(_good(), self_identity=SELF, segment_versions=VERSIONS,
                              require_deterministic_clock=True)
        self.assertEqual(state.identity, SELF)
        self.assertEqual(state.segments, SEGMENTS)

    def test_each_header_refusal(self) -> None:
        cases = [
            ("bad-magic", lambda d: d.__setitem__(0, ord("X"))),
            ("format-version", lambda d: _put32(d, OFF_FORMAT, 2)),
            ("kind", lambda d: _put32(d, OFF_KIND, nkstate.KIND_RECORDING)),
            ("abi-version", lambda d: _put32(d, OFF_ABI, nkstate.ABI_VERSION + 1)),
            ("cpustate-size", lambda d: _put32(d, OFF_CPUSIZE, nkstate.CPUSTATE_SIZE + 4)),
            ("executable-identity", lambda d: d.__setitem__(OFF_EXE + 31, d[OFF_EXE + 31] ^ 1)),
            ("runtime-identity", lambda d: d.__setitem__(OFF_RUNTIME, ord("f"))),
            ("disc-id", lambda d: d.__setitem__(OFF_DISC + 10, ord("2"))),
            ("flags", lambda d: _put32(d, OFF_FLAGS, 3)),
            ("clock-not-deterministic", lambda d: _put32(d, OFF_FLAGS, 0)),
            ("too-many-segments", lambda d: _put32(d, OFF_COUNT, nkstate.MAX_SEGMENTS + 1)),
            ("bad-tag", lambda d: d.__setitem__(OFF_TABLE, 1)),
            ("duplicate-segment", lambda d: d.__setitem__(slice(OFF_TABLE + 48, OFF_TABLE + 52), b"SEGA")),
            ("unknown-segment", lambda d: d.__setitem__(slice(OFF_TABLE, OFF_TABLE + 4), b"SEGZ")),
            ("segment-version", lambda d: _put32(d, OFF_TABLE + 4, 9)),
            ("segment-hash", lambda d: d.__setitem__(OFF_TABLE + 96, d[OFF_TABLE + 96] ^ 1)),
            ("file-hash", lambda d: d.__setitem__(len(d) - 1, d[-1] ^ 1)),
        ]
        for reason, edit in cases:
            with self.subTest(reason=reason):
                data = bytearray(_good())
                edit(data)
                self.assertRefused(bytes(data), reason)

    def test_an_identity_less_build_loads_no_file(self) -> None:
        # Mirrors the C loader: an empty runtime field in the file would compare equal to
        # this build's empty identity, so the load is refused before any identity compare.
        anon = nkstate.Identity(SELF.kind, SELF.executable, "", SELF.disc_id, SELF.flags)
        data = bytearray(_good())
        data[OFF_RUNTIME:OFF_RUNTIME + 64] = bytes(64)
        _rehash(data)
        self.assertRefused(bytes(data), "no-runtime-identity", self_identity=anon)

    def test_a_tampered_payload_is_caught_even_after_a_rehash(self) -> None:
        data = bytearray(_good())
        data[OFF_TABLE + 96] ^= 1
        _rehash(data)
        self.assertRefused(bytes(data), "segment-hash")

    def test_flags_edit_without_the_clock_requirement_is_the_file_hash(self) -> None:
        data = bytearray(_good())
        _put32(data, OFF_FLAGS, 0)
        self.assertRefused(bytes(data), "file-hash", require_deterministic_clock=False)

    def test_trailing_bytes_and_lengths(self) -> None:
        self.assertRefused(_good() + b"x", "trailing-bytes")
        data = bytearray(_good())
        _put32(data, OFF_TABLE + 8, 0x7FFFFFFF)
        self.assertRefused(bytes(data), "truncated")
        _put32(data, OFF_TABLE + 8, 0)
        _put32(data, OFF_TABLE + 12, 0x80000000)
        self.assertRefused(bytes(data), "truncated")

    def test_every_prefix_is_truncated(self) -> None:
        good = _good()
        for n in range(len(good)):
            with self.subTest(prefix=n):
                self.assertRefused(good[:n], "truncated")

    def test_segments_this_build_requires_or_cannot_load(self) -> None:
        self.assertRefused(_good(), "missing-segment", segment_versions={**VERSIONS, "SEGC": 1})
        self.assertRefused(_good(), "unknown-segment", segment_versions={"SEGA": 1})

    def test_info_mode_checks_structure_and_hashes_only(self) -> None:
        state = nkstate.parse(_good())
        self.assertEqual([s.tag for s in state.segments], ["SEGA", "SEGB"])
        data = bytearray(_good())
        data[OFF_TABLE + 96] ^= 1
        with self.assertRaises(nkstate.StateError) as ctx:
            nkstate.parse(bytes(data))
        self.assertEqual(ctx.exception.reason, "segment-hash")


class WriterTest(unittest.TestCase):
    def test_no_runtime_identity_writes_nothing(self) -> None:
        anon = nkstate.Identity(SELF.kind, SELF.executable, "", SELF.disc_id, SELF.flags)
        with self.assertRaises(nkstate.StateError) as ctx:
            nkstate.build(anon, SEGMENTS)
        self.assertEqual(ctx.exception.reason, "no-runtime-identity")

    def test_duplicate_and_bad_tags_are_refused(self) -> None:
        for segments, reason in (
            ([SEGMENTS[0], SEGMENTS[0]], "duplicate-segment"),
            ([nkstate.Segment("AB\x01C", 1, b"")], "bad-tag"),
        ):
            with self.subTest(reason=reason), self.assertRaises(nkstate.StateError) as ctx:
                nkstate.build(SELF, segments)
            self.assertEqual(ctx.exception.reason, reason)

    def test_info_command(self) -> None:
        import contextlib
        import io
        import tempfile

        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "x.nkstate"
            path.write_bytes(_good())
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                self.assertEqual(nkstate.main(["info", str(path)]), 0)
            self.assertIn("segment 'SEGB' v2: 16 bytes", out.getvalue())
            path.write_bytes(_good()[:-1])
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                self.assertEqual(nkstate.main(["info", str(path)]), 2)
            self.assertTrue(out.getvalue().startswith("REFUSED truncated"))

    def test_info_enforces_size_limit_and_bounded_read_size(self) -> None:
        import contextlib
        import io
        import tempfile

        good = _good()
        exact = len(good)
        requested: list[int] = []
        real_open = Path.open

        class RecordingHandle:
            def __init__(self, inner: BinaryIO) -> None:
                self._inner: BinaryIO = inner

            def read(self, size: int = -1) -> bytes:
                requested.append(size)
                return self._inner.read(size)

            def __enter__(self):
                return self

            def __exit__(self, *exc):
                return self._inner.__exit__(*exc)

        with tempfile.TemporaryDirectory(prefix="nkstate_bound_") as tmp:
            path = Path(tmp) / "x.nkstate"
            path.write_bytes(good)

            def wrapped_open(path_self: Path, mode: str = "r", *args, **kwargs):
                handle = real_open(path_self, mode, *args, **kwargs)
                if path_self.resolve() == path.resolve() and "b" in mode:
                    return RecordingHandle(cast(BinaryIO, handle))
                return handle

            out = io.StringIO()
            # create=True: a reader without the limit fails on its unbounded read below, not on this patch.
            with mock.patch.object(nkstate, "MAX_STATE_BYTES", exact, create=True), \
                    mock.patch.object(Path, "open", wrapped_open), \
                    contextlib.redirect_stdout(out):
                self.assertEqual(nkstate.main(["info", str(path)]), 0)
            self.assertIn("segment 'SEGB' v2: 16 bytes", out.getvalue())
            self.assertEqual(requested, [exact + 1])

            requested.clear()
            out = io.StringIO()
            with mock.patch.object(nkstate, "MAX_STATE_BYTES", exact - 1, create=True), \
                    mock.patch.object(Path, "open", wrapped_open), \
                    contextlib.redirect_stdout(out):
                self.assertEqual(nkstate.main(["info", str(path)]), 2)
            self.assertTrue(out.getvalue().startswith("REFUSED file-too-large"), out.getvalue())
            self.assertEqual(requested, [exact])


#: The line tests/native/nkstate_selftest.c writes for frame 42 with one digest "sched" of b"abc".
PINNED_LINE = ("NKCKPT v=1 frame=42 n=1 "
               "sched=ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad\n")


def _line(frame: int, digests: list[tuple[str, bytes]]) -> str:
    body = "".join(f" {name}={hashlib.sha256(data).hexdigest()}" for name, data in digests)
    return f"NKCKPT v=1 frame={frame} n={len(digests)}{body}\n"


class TestSeamGuardTest(unittest.TestCase):
    """The write and sync fault seams exist only in a build that asks for them (review of #2869)."""

    GUARD = "NK_NKSTATE_TEST_SEAMS"

    @staticmethod
    def _guarded(text: str, needle: str) -> bool:
        """True when needle sits between an '#if defined(GUARD)' and its '#else' or '#endif'."""
        start = text.index(needle)
        open_at = text.rfind("#if defined(NK_NKSTATE_TEST_SEAMS)", 0, start)
        if open_at < 0:
            return False
        closes = [i for i in (text.find("#else", open_at), text.find("#endif", open_at)) if i >= 0]
        return start < min(closes)

    def test_the_seam_setters_are_guarded(self) -> None:
        for text in (NKSTATE_C, NKSTATE_H):
            for name in ("void nkstate_test_set_write_fault(", "void nkstate_test_set_sync_fault("):
                self.assertTrue(self._guarded(text, name), name)
        self.assertTrue(self._guarded(NKSTATE_C, "static long s_test_write_fault"))
        self.assertTrue(self._guarded(NKSTATE_C, "static int s_test_sync_fault"))

    def test_only_the_selftest_recipe_defines_the_guard(self) -> None:
        recipe = SELFTESTS_MK[SELFTESTS_MK.index("nkstate-selftest: ") :].split("\n\n", 1)[0]
        self.assertIn("-D" + self.GUARD, recipe)
        self.assertEqual(SELFTESTS_MK.count("-D" + self.GUARD), 1)


class SaveStateWiringTest(unittest.TestCase):
    """Save states, stage 1 (#2146): the runtime writes and reads NKSTATE1 files itself.

    ``src/rt/replay_checkpoint.c`` builds a state with ``nkstate_capture`` and loads one with
    ``nkstate_restore``, so every program that links it links the container too, and the state's one
    segment keeps the tag and version the documentation names.
    """

    RUNTIME_SOURCES_MK = (ROOT / "mk" / "runtime_sources.mk").read_text(encoding="utf-8")
    CMAKE = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    REPLAY_H = (ROOT / "src" / "rt" / "replay_checkpoint.h").read_text(encoding="utf-8")

    def test_the_runtime_links_the_container(self) -> None:
        rt_srcs = self.RUNTIME_SOURCES_MK[self.RUNTIME_SOURCES_MK.index("RT_SRCS    :="):].split("\n\n", 1)[0]
        self.assertIn("src/rt/replay_checkpoint.c", rt_srcs)
        self.assertIn("src/rt/nkstate.c", rt_srcs)
        self.assertIn("src/rt/state_direct.c", rt_srcs)
        cmake = self.CMAKE[self.CMAKE.index("set(NK_RUNTIME_SOURCES"):].split(")", 1)[0]
        self.assertIn("src/rt/replay_checkpoint.c", cmake)
        self.assertIn("src/rt/nkstate.c", cmake)
        self.assertIn("src/rt/state_direct.c", cmake)

    def test_every_selftest_that_links_the_replay_links_the_container(self) -> None:
        # A link names its sources on its own lines, through a variable, or through the response
        # file of a per-object selftest (the production-HLE selftests, #4169): the link audit
        # resolves all three, so each link is checked against everything it links.
        links = makefile_link_recipes(SELFTESTS_MK, "src/rt/replay_checkpoint.c")
        self.assertGreaterEqual(len(links), 4)
        for number, command, linked in links:
            self.assertIn("src/rt/nkstate.c", linked, f"mk/selftests.mk:{number}: {command[:160]}")

    def test_direct_pad_uses_the_version_checked_before_restore(self) -> None:
        direct = (ROOT / "src/rt/state_direct.c").read_text(encoding="utf-8")
        self.assertIn('{"CTRL", "pad", NKSTATE_CTRL_VERSION, walk_save, walk_load, &s_ctrl_walk}', direct)
        self.assertIn("#define NKSTATE_CTRL_VERSION 2u", NKSTATE_H)

    def test_the_state_segment_is_pinned(self) -> None:
        self.assertIn('#define NKSTATE_RPLY_TAG "RPLY"', self.REPLAY_H)
        self.assertIn("#define NKSTATE_RPLY_VERSION 1u", self.REPLAY_H)

    def test_the_selftest_has_a_runtime_identity(self) -> None:
        recipe = SELFTESTS_MK[SELFTESTS_MK.index("nkstate-selftest: "):].split("\n\n", 1)[0]
        self.assertIn('-DSR_BUILD_ID=\\"$(NKSTATE_SELFTEST_BUILD_ID)\\"', recipe)
        self.assertIn("test_save_load();", SELFTEST_C)


class DirectStateImportListTest(unittest.TestCase):
    """Direct save states (#2146): the imports whose state a segment holds, ``src/rt/state_direct.c``.

    A wrong NID there would let a state miss something without a word, so each one is the import its
    comment names, and the route's guest calls every listed one and one that must be refused.
    """

    SOURCE = (ROOT / "src" / "rt" / "state_direct.c").read_text(encoding="utf-8")
    NAMES = dict(re.findall(r'\{(0x[0-9a-f]{8})u, "(\w+)"\}',
                            (ROOT / "src" / "rt" / "nid_names.h").read_text(encoding="utf-8")))

    def held(self) -> dict[str, str]:
        table = self.SOURCE.split("k_held_imports[] = {", 1)[1].split("};", 1)[0]
        return dict(re.findall(r"(0x[0-9a-f]{8})u, /\* (\w+) \*/", table))

    def test_every_listed_nid_is_the_import_it_names(self) -> None:
        held = self.held()
        self.assertGreater(len(held), 20)
        self.assertEqual(held, {nid: self.NAMES.get(nid) for nid in held})
        self.assertEqual(len(re.findall(r"^    0x", self.SOURCE.split("k_held_imports[] = {", 1)[1].split("};", 1)[0],
                                        re.MULTILINE)), len(held))

    def test_a_wait_that_continues_from_data_is_a_listed_import(self) -> None:
        table = self.SOURCE.split("k_import_waits[] = {", 1)[1].split("\n};", 1)[0]
        rows = re.findall(r"^    \{(0x[0-9a-f]{8})u, (SR_PARK_\w+)\}, +/\* (\w+) \*/$", table, re.MULTILINE)
        self.assertEqual(len(rows), table.count("{"))
        waits: dict[str, list[str]] = {}
        for _, wait, name in rows:
            waits.setdefault(wait.removeprefix("SR_PARK_"), []).append(name)
        pipe = [f"sceKernel{call}MsgPipe" for call in ("Send", "Receive")]
        self.assertEqual({wait: sorted(names) for wait, names in waits.items()}, {
            "VBLANK": ["sceDisplayWaitVblank", "sceDisplayWaitVblankStart"],
            "DELAY": ["sceKernelDelaySysClockThread", "sceKernelDelayThread"],
            "DELAY_CB": ["sceKernelDelaySysClockThreadCB", "sceKernelDelayThreadCB"],
            "SLEEP": ["sceKernelSleepThread"], "SLEEP_CB": ["sceKernelSleepThreadCB"],
            "SEMA": ["sceKernelWaitSema", "sceKernelWaitSemaCB"],
            "JOIN": ["sceKernelWaitThreadEnd", "sceKernelWaitThreadEndCB"],
            "EVF": ["sceKernelWaitEventFlag", "sceKernelWaitEventFlagCB"],
            "SOUND": ["sceAudioOutput2OutputBlocking", "sceAudioOutputBlocking", "sceAudioOutputPannedBlocking",
                      "sceAudioSRCOutputBlocking", "sceVaudioOutputBlocking"],
            "ATRAC": ["sceAtracDecodeData"],
            "MBX": ["sceKernelReceiveMbx", "sceKernelReceiveMbxCB"],
            "MUTEX": ["sceKernelLockMutex", "sceKernelLockMutexCB"],
            "LWMUTEX": ["_sceKernelLockLwMutex", "_sceKernelLockLwMutexCB", "sceKernelLockLwMutex",
                        "sceKernelLockLwMutexCB"],
            "IO_READ": ["sceIoRead"],
            "UMD": ["sceUmdWaitDriveStat", "sceUmdWaitDriveStatWithTimer"],
            "UMD_CB": ["sceUmdWaitDriveStatCB"],
            "UMD_ACTIVATE": ["sceUmdActivate"],
            "FPL": ["sceKernelAllocateFpl", "sceKernelAllocateFplCB"],
            "VPL": ["sceKernelAllocateVpl", "sceKernelAllocateVplCB"],
            "VPL_GRANTED": ["sceKernelAllocateVpl", "sceKernelAllocateVplCB"],
            "VOLATILE": ["sceKernelVolatileMemLock", "scePowerVolatileMemLock"],
            "PIPE": sorted(name + form for name in pipe for form in ("", "CB")),
            "TLSPL": ["sceKernelGetTlsAddr"]})
        cases = {nid: name for nid, _, name in rows}
        self.assertEqual(cases, {nid: self.held().get(nid) for nid in cases})

    def test_the_guest_calls_every_listed_import_and_one_more(self) -> None:
        """An import that nothing calls stands on reading its handler alone."""
        generator = (ROOT / "tests" / "fixtures" / "display_smoke" / "generate.py").read_text(encoding="utf-8")
        tables = [part.split("\n)\n", 1)[0] for part in re.split(r"^DIRECT_IMPORTS \+?= \(", generator, flags=re.MULTILINE)[1:]]
        self.assertEqual(len(tables), 2)
        imported = {nid.lower(): name for name, nid in re.findall(r'\("(\w+)", (0x[0-9A-F]{8})\)', "".join(tables))}
        self.assertEqual(imported, {nid: self.NAMES.get(nid) for nid in imported})
        self.assertEqual(sorted(set(imported.values()) ^ set(self.held().values())), ["sceMp3InitResource", "sceMp3TermResource"])
        code = generator.split("def _direct_code(", 1)[1].split("\ndef ", 1)[0]
        self.assertEqual([name for name in imported.values() if not re.search(rf'(?:"| = ){name}"', code)], [])


#: A variable of a type without a name: `static struct { ... } name;`, with a first value or without.
OWN_STRUCT = re.compile(r"(?:static\s+)?(?:struct|union)\b[^{;]*\{.*\}\s*\w[^{};=]*(?:=.*)?;", re.DOTALL)


def _direct_host_only() -> set[str]:
    """The names of DIRECT_HOST_ONLY in the display smoke's generator: variables that the gate found to differ
    after a load, each with its reason there."""
    path = ROOT / "tests" / "fixtures" / "display_smoke" / "generate.py"
    for node in ast.parse(path.read_text(encoding="utf-8")).body:
        if isinstance(node, ast.Assign) and getattr(node.targets[0], "id", "") == "DIRECT_HOST_ONLY":
            return {name for names in ast.literal_eval(node.value).values() for name in names.split()}
    raise AssertionError("no DIRECT_HOST_ONLY")


class WalkedVariableTests(unittest.TestCase):
    """Each variable of a file with a walk is given to one, or listed with the reason why no state needs it.

    The gate display-smoke-direct-state compares the process's variables after a load, but sees a forgotten
    one only when its guest has given it a value. This finds a new one the moment it is written.
    """

    #: The variables that no walk names, by why. The list of 2026-12-26 was read name by name, the
    #: doubtful ones in their source, not each one. A new variable belongs in a walk, or here, or in
    #: DIRECT_HOST_ONLY.
    NOT_HELD: dict[str, str] = {
        "rebuilt from loaded descriptors and the VRAM dirtiness flags": "s_io_async_pending g_sr_vram_read_pending",
        "the scheduler resumes outside threads and interrupt handlers": "s_cur s_interrupted",
        "the start arguments of a program, kept on the host only until its first thread has them; no thread runs before that": (
            "s_root_args s_root_args_size"),
        "lengths of the configured route and the executable's fixed variable tables": (
            "s_route_nsteps s_route_legacy_nseg s_var_fixed_table_count"),
        "what is under way: a display list, its finish or signal, DMA, an interrupt, a thread's end; a state waits for it": (
            "s_ge_finish_masked "
            "g_ge_signal_stack_limit g_ge_stall_addr s_dlg_list_rows "
            "s_ge_masked_gp s_ge_masked_list s_ge_masked_signal s_ge_old_suspend s_ge_signal_from_ge_interrupt "
            "s_ge_signal_switch_owed "
            "s_dlg_list_waiting s_exit_delete_request s_ge_finish_from_ge_interrupt "
            "s_ge_finish_masked_count s_ge_finish_masked_head s_ge_late_stall_ignored s_ge_run_clk "
            "s_ge_run_stop s_ge_run_stopped s_ge_signal_depth s_ge_signal_dispatch "
            "s_ge_signal_dispatch_count s_ge_signal_fault s_ge_signal_owner s_ge_signal_suspended "
            "s_guest_reset_requested s_hw_floor s_prx_staging s_scanout_batch_clean "
            "s_servicing_interrupts s_sig_sp s_sig_stack s_sp s_stack_offset s_stack_pc s_stalled_signal "
            "s_stalled_signal_op s_vblank_batch_remaining s_vtimer_in_handler s_xfer_deadline s_xfer_obj "
            "s_xfer_owner_uid s_xfer_queue s_xfer_queued s_xfer_reserved"),
        "what refuses a state by name: the Vulkan renderer, Ace Mode, widescreen, a motion listener, a movie, "
        "MP3, the keyboard, the web browser, online play, a folder or a program change, another sample rate": (
            "g_ge_ram_hi g_ge_ram_lo g_ge_whole_depth sr_sched_pause_keep_alive s_host_work_id s_host_work_thread "
            "s_wide_run s_video_spans s_scanout_cpu_watch s_html_viewer s_ctrl_live_remapped "
            "s_ctrl_newest_remapped s_pad_update_epoch "
            "s_audio_src_resampler s_dirfds s_enh_boundary_seen s_enh_hud_last s_enh_hud_total "
            "s_enh_press_seen s_enh_press_update s_enh_slow_rate s_enh_slow_windows s_enh_updates "
            "s_enh_updates_last s_enh_vblank_mark s_gpu s_host_work_cond s_host_work_head "
            "s_host_work_mutex s_host_work_state s_host_work_tail s_host_work_test_force "
            "s_loadexec_boot_uid s_loadexec_pending s_loadexec_program_path s_loadexec_request "
            "s_motion_corner s_motion_corners s_motion_tap s_movie_clock s_movie_dropped s_movie_notes "
            "s_movie_tracking s_mp3 s_mp3_ll s_mp3_ll_cap s_mp3_ll_count s_mp3_notify_dropped "
            "s_mp3_resource_inited s_osk_answer_count s_osk_answers s_osk_field s_osk_notice s_osk_param "
            "s_osk_repeat s_osk_request_open s_osk_script_read s_osk_status s_pad_update_pauses "
            "s_pad_update_speed s_pad_update_uid s_picture_probe_vcount s_picture_watch s_route_learn "
            "s_rs_env s_rs_frac s_rs_k s_rs_out s_rs_src s_sas_band_limited s_sas_lookahead "
            "s_sas_rs_lead_max s_sas_wide s_sas_wide_mix s_sas_wide_next s_sreg_dirty s_twin_fmt "
            "s_twin_px s_twin_refused_report s_twin_show_authentic s_twin_slot s_twin_units_copied "
            "s_wide_d s_wide_epochs s_wide_last s_wide_slot s_wing s_wing_x0 s_wing_x1"),
        "the user's or the host's: quitting, pausing, fast forward, pacing to the host's clock or screen, "
        "headphones, battery, the keyboard as the window showed it, whether it could draw the last dialog, "
        "whether Windows schedules the paced thread as a game's": (
            "s_av_revert s_av_set s_last_error s_mmcss_handle s_mmcss_heavy s_mmcss_look_cpu_ns "
            "s_mmcss_look_ns s_mmcss_out s_mmcss_wanted s_mmcss_was_in s_thread_times "
            "s_dialog_draw_failed s_osk_shown s_pace_follows s_pace_period3 s_screen "
            "s_ms0_renames_kept s_flip_unshown s_flip_unshown_read_seq s_host_long_sleep "
            "s_ff_setting "
            "s_auto_load_audio_ticks s_auto_load_audio_transition s_auto_load_checked "
            "s_auto_load_disc_ticks s_auto_load_input s_auto_load_quitting s_auto_load_running "
            "s_auto_load_silent s_det_clock s_dialog_lock s_display_hold_mode s_exit_request_deadline_us "
            "s_exit_request_pending s_ff_epoch s_ff_speed s_flip_counted_seq s_flip_read_seq s_flip_set "
            "s_host_audio_restart_owed s_host_block_count s_host_ns_fn s_host_pump_audio_held "
            "s_host_pump_audio_stopped s_host_pump_depth s_host_pump_held s_hprm_headphone_attached "
            "s_hprm_microphone_attached s_hprm_remote_attached s_input_budget s_io_disc_fetches "
            "s_io_disc_serving s_pace_on s_pause_active s_pause_count s_pause_exit_reason "
            "s_pause_requested s_pause_requested_duration_ms s_pause_script_audio_wait_started "
            "s_pause_script_count s_pause_script_deferred s_pause_script_deferred_audio_required "
            "s_pause_script_deferred_duration_ms s_pause_script_deferred_source "
            "s_pause_script_deferred_target_vcount s_pause_script_deferred_vcount s_pause_script_index "
            "s_pause_script_loaded s_pause_script_steps s_pause_script_timed s_pause_source "
            "s_power_battery_low s_power_external s_preempt_timer_cond s_preempt_timer_mode "
            "s_preempt_timer_mutex s_preempt_timer_published s_preempt_timer_quit s_preempt_timer_thread "
            "s_present_used_gpu s_pump_away s_pump_away_cap s_pump_away_n s_quit_stop_armed "
            "s_quit_stop_deadline_us s_readout_old_clock_us s_readout_old_vblanks s_savestate_host_paced "
            "s_sched_thread_priority s_vbl_period_rem s_vblank_host s_vblank_late_service_yields "
            "s_vq_ff_epoch sr_preempt_due sr_sched_stop_requested"),
        "off under the deterministic clock, which a state needs: the thread for display lists, and the sound "
        "kept in reserve for the host's device": (
            "g_ge_thread_busy s_ge_async s_ge_thread_current s_ge_thread_fatal "
            "s_ge_thread_wait s_audio_hitch s_audio_late_frames s_audio_owed s_audio_second_block "
            "s_audio_window"),
        "set up again in every process before the first guest instruction, from the program, the settings or "
        "the first use": (
            "ge_hd_double_uv s_hd_disc "
            "s_var_fixed_tables s_route_legacy s_vtimer_list_due s_wait_expired_hook "
            "g_ge_signal_handler s_alloc_max_req s_arena_release_hook s_callbacks_cap s_console s_cpu "
            "s_fpl_table s_ge_timing s_ge_timing_drawing s_ge_timing_model s_ge_timing_next "
            "s_ge_timing_service s_ge_waiting_deliver s_hle_by_nid s_hle_init_state s_hle_lock s_hle_n "
            "s_hle_registry_full s_io_aliases_ready s_iofilemgr_handlers_registered "
            "s_main_func_export_count s_main_func_exports s_main_module_record s_main_var_import_count "
            "s_main_var_imports s_mbx_table s_module_start_attr s_module_start_gp s_module_start_name "
            "s_module_start_priority s_module_start_stack_size s_nid_namer s_partition_hole_alloc "
            "s_partition_hole_release s_pgf_latin_index s_pgf_slot s_pgf_slot_source s_pgf_sources "
            "s_route_btn s_route_cols s_route_cp s_route_legacy_seg s_route_loaded s_route_ncp "
            "s_route_nlegacy s_route_prog s_route_rows s_route_sample_every s_route_tol "
            "s_route_widths_reads s_route_widths_set s_sched_coro s_sreg_corrupt_on_disk "
            "s_sreg_measured_ints s_sreg_next_id s_sreg_nodes s_sreg_owner_name s_sreg_owner_name_ready "
            "s_sreg_seq s_sreg_sysparam_keys s_sreg_tree s_sreg_unreadable_on_disk s_sync_chunk_count "
            "s_sync_chunks s_thread_exit_hook s_vpl_table s_vtimer_next s_vtimer_service s_wait_describer s_wait_timing "
            "sched_state_thread_host_bytes sr_import_active sr_import_nid sr_libc_death_wish "
            "sr_run_end_note sr_sched_on sr_sched_pause_host sr_sched_resume_thread sr_sched_state_detach "
            "sr_sched_state_due"),
        "for tests alone": (
            "s_2d_disabled s_2d_paths "
            "s_audio_wait_late_us s_ge_test_left_hook sr_hle_test_ge_between_reads "
            "s_test_rename_checks s_test_rename_grow_check s_test_rename_leaf_alloc_fails s_test_rename_wait_fails "
            "s_audio_wait_hook s_audio_wait_total_us s_ctrl_test_lx s_ctrl_test_ly s_ctrl_test_stick "
            "s_draw_observer s_draw_observer_ctx s_draw_observer_index s_ge_test_preempt_hook "
            "s_hle_test_scheduled_args s_hle_test_scheduled_call_uid s_hle_test_scheduled_gp "
            "s_hle_test_scheduled_nid s_hle_test_scheduled_result s_multi_clut_mutant s_raster_mutant "
            "s_test_card_clusters s_test_card_used s_test_card_walks s_test_host_capacity "
            "s_test_host_query_fails s_test_rename_after_check s_test_rename_after_check_ctx "
            "s_test_unlistable s_test_walk_hook s_test_write_fd s_test_write_limit "
            "s_test_write_refuse_seek s_tr_bone_drop s_tr_proj_drop s_tr_view_drop s_tr_watch_dropped "
            "s_tr_world_drop sr_ge_texture_sample_hook sr_test_scanout_comparisons"),
        "counts, reports, captures and switches of the developer's tools, and tables or buffers filled before "
        "each use": (
            "s_draw_tex "
            "s_exdata_missing "
            "s_atex s_tnl_window g_cc sr_service_call s_zbuf_refused_base s_zbuf_refused_stride "
            "s_atrac_aa3_named s_prim_last s_prim_uv s_texcache s_texcache_clock s_texcache_n s_texcache_on "
            "s_texcache_prim_held s_texcache_prim_ram s_texcache_prim_sure s_texcache_prim_vram s_texcache_vram "
            "g_atrac_frames g_atrac_frames_nonzero g_atrac_out_bufs g_atrac_out_nbufs "
            "g_atrac_peak g_audio_bufs g_audio_nbufs g_callcount g_ge_list_transform_cmds "
            "g_ge_list_transform_sprites g_ge_list_transform_vertices g_ge_list_vram_checks "
            "g_ge_list_vram_words g_ge_mip_draws g_ge_mip_lines_printed g_ge_specular_skips "
            "g_ge_vertex_cache_bypasses g_ge_vertex_cache_hits g_ge_vertex_cache_misses "
            "g_ge_vertex_vram_spans g_list_clearpx g_ncc g_sas_bufs g_sas_calls g_sas_calls_add "
            "g_sas_erased g_sas_nbufs g_sas_no_voice g_sas_no_voice_overwrite g_sas_post_nonzero "
            "g_sas_post_peak g_sas_pre_nonzero g_sas_pre_peak g_tex_nonzero g_tex_samples "
            "ge_vram_cli_bad_read s_ashade s_bbox_visible s_capture_done s_capture_exit "
            "s_capture_exit_deferred s_capture_exit_due s_capture_frame s_capture_frame_end "
            "s_capture_min_prims s_capture_path s_capture_total_prims s_cpu_profile_stats s_cull_calls "
            "s_cull_live s_cull_on s_cull_seen s_cull_untracked s_exitsnap_armed s_fb_accessor_accesses "
            "s_fbcap_armed s_fbcap_legacy s_fbsnap_after s_fbsnap_every s_fbsnap_last s_fbsnap_win_hi "
            "s_fbsnap_win_lo s_fbsnap_win_n s_ge3d s_ge3d_sigs s_ge_arm_x0 s_ge_arm_x1 s_ge_arm_y0 "
            "s_ge_arm_y1 s_ge_capture_own_store s_ge_finish_report_lines s_ge_log_env_reads "
            "s_ge_prim_vtx_share s_ge_trace_callback s_ge_trace_hle s_ge_trace_seq "
            "s_hle_devctl_refusal_log_count s_hle_devctl_refusals s_hle_libfont_startup_stops "
            "s_hle_unmodelled_stops s_hle_unsupported_summary_registered s_in3d s_io_iolog_env_reads "
            "s_io_statlog_env_reads s_last_worker_exit s_last_worker_exit_count s_last_worker_exit_valid "
            "s_lead_last_ms s_lead_last_vbl s_lead_noqueue s_lead_outputs s_lead_peak s_lead_peak_ch "
            "s_light_consts s_list_prims s_list_sig s_list_window_on s_neardump s_patch_alloc_failed "
            "s_patch_capped s_patch_exit_hooked s_patch_quads s_patch_tess s_pixwho_n "
            "s_primitive_profile_calibration s_primitive_profile_counting "
            "s_primitive_profile_current_phase s_primitive_profile_draw_counter "
            "s_primitive_profile_pending_phase s_primitive_profile_pending_started "
            "s_primitive_profile_total_pending_started s_primitive_profile_triangle_counter "
            "s_primitive_profile_vertex_counter s_pxc s_pxpass s_rt_active s_rt_cur_frame s_rt_draw "
            "s_rt_draws_f s_rt_fbudget s_rt_frames s_rtrace s_sample_out s_samples "
            "s_scene_dump_exit_hooked s_scene_dump_file s_scene_dump_frame s_scene_dump_path "
            "s_scene_dump_records s_scene_dump_state s_scene_user s_sched_liveness "
            "s_sched_liveness_event_total s_sched_liveness_events s_sched_liveness_owner_count "
            "s_sched_liveness_owner_uid s_sched_liveness_owners s_sched_liveness_starvation_ages "
            "s_sched_liveness_starvation_limit s_shot_path s_stack_range_refusal s_stranded_nested_frames "
            "s_strip_cache s_tex_host s_tex_host_addr s_texdump_exit s_tnl_cpu s_tnl_on s_tnl_refs "
            "s_tnl_refs_cap s_tnl_taken s_tnl_tri s_tnl_tri_cap s_tnl_why s_tr_bone_w s_tr_draw_ordinal "
            "s_tr_fp s_tr_ordinal_frame s_tr_proj_w s_tr_view_w s_tr_watch s_tr_watch_n s_tr_world_w "
            "s_vertex_cache s_vertex_cache_draw s_vertex_cache_epoch s_vertex_cache_on "
            "s_vram_capture_count s_vram_captures s_vramdump_count s_vramdump_dir s_vramdump_done "
            "s_vramdump_vblanks s_vtx_bytes s_wall_last s_watchdog_fires s_watchdog_spin_observations "
            ""),
    }
    @staticmethod
    def transfers(body: str) -> set[str]:
        code = hle_sources.blank_comments_and_literals(body)
        # Count arguments to transfers, including helpers walking an element or a
        # dynamic array. A diagnostic, size check or validation alone holds nothing.
        fields = set(re.findall(
            r"\b(?:SR_STATE_FIELD|sr_state_bytes|hle_state_array|\w+_state_walk\w*|var_link_state)"
            r"\s*\(\s*io\s*,\s*&?(\w+)", code))
        for alias, source in re.findall(
                r"\b(\w+)\s*=\s*(?:atomic_load_explicit\(\s*)?[&*]?(\w+)\s*(?=\[|,|;)", code):
            if alias in fields:
                fields.add(source)
        return fields

    def test_a_mention_is_not_a_transfer(self) -> None:
        self.assertEqual(self.transfers("""
            /* SR_STATE_FIELD(io, s_omitted); */
            if (s_omitted || s_guest_ns) sr_state_fail(io, "SR_STATE_FIELD(io, s_guest_ns)");
            SR_STATE_FIELD(io, s_real);
        """), {"s_real"})

    def test_every_variable_is_walked_or_has_its_reason(self) -> None:
        declared: dict[str, set[str]] = {}
        local: set[tuple[str, str]] = set()
        walked: dict[str, set[str]] = {}
        for path in sorted((ROOT / "src" / "rt").glob("*.c")):
            source = path.read_text(encoding="utf-8")
            if "SrStateIo" not in source or path.name == "state_direct.c":
                continue
            names = declared[path.name] = set()
            fields = walked[path.name] = set()
            for item in hle_sources.split_items(source):
                if item.kind == "func":
                    if "SrStateIo" in item.text[:item.text.index("{")]:
                        fields.update(self.transfers(item.text))
                elif hle_sources.is_object_definition(item) or OWN_STRUCT.match(item.text):
                    head = re.sub(r"/\*.*?\*/", "", item.text, flags=re.DOTALL).split("=")[0]
                    if not re.search(r"\bconst\b(?![^;]*\*\s*\w)", head):
                        names.update(item.names)
                        if re.search(r"\bstatic\b", head):
                            local.update((path.name, name) for name in item.names)
        self.assertGreater(len(declared), 18)
        listed = {name for names in self.NOT_HELD.values() for name in names.split()}
        host = _direct_host_only()
        external = {v for f in walked for v in walked[f] if (f, v) not in local}
        for file, names in declared.items():
            for name in sorted(names):
                held = name in walked[file] or ((file, name) not in local and name in external)
                key = f"{file}:{name}" if (file, name) in local else name
                if held:
                    self.assertNotIn(name, listed, f"{key} is both walked and explained")
                elif key not in host and not name.endswith(("noted", "logged", "reported")):
                    with self.subTest(variable=key):
                        self.assertTrue(name in listed, "neither walked nor explained")
        everything = set().union(*declared.values())
        self.assertEqual(sorted(listed - everything), [], "explained, but gone")

    def test_a_new_variable_counts_as_one(self) -> None:
        item = hle_sources.split_items("static int s_a_new_variable;\n")[0]
        self.assertTrue(hle_sources.is_object_definition(item))
        self.assertEqual(list(item.names), ["s_a_new_variable"])


class CheckpointTest(unittest.TestCase):
    def test_pinned_line_matches_c(self) -> None:
        self.assertIn('"NKCKPT v=1 frame=42 n=1 "', SELFTEST_C)
        self.assertIn('"sched=' + PINNED_LINE.split("sched=")[1].rstrip("\n") + '\\n"', SELFTEST_C)
        ckpt = nkstate.parse_checkpoint(PINNED_LINE)
        self.assertEqual(ckpt.frame, 42)
        self.assertEqual(ckpt.digests, (("sched", hashlib.sha256(b"abc").hexdigest()),))
        self.assertEqual(_line(42, [("sched", b"abc")]), PINNED_LINE)

    def test_malformed_lines_are_refused(self) -> None:
        for bad in ("NKCKPT v=2 frame=0 n=0", "NKCKPT v=1 frame=0 n=1", "NKCKPT v=1 frame=0 n=0 extra",
                    "NKCKPT v=1 frame=0 n=1 a b=00", "NKCKPT v=1 frame=x n=0",
                    "NKCKPT v=1 frame=0 n=1 " + "x" * 24 + "=" + "0" * 64):
            with self.subTest(line=bad), self.assertRaises(ValueError):
                nkstate.parse_checkpoint(bad)

    def _diff(self, a: str, b: str) -> tuple[int, str]:
        import contextlib
        import io
        import tempfile

        with tempfile.TemporaryDirectory() as tmp:
            pa, pb = Path(tmp) / "a.log", Path(tmp) / "b.log"
            pa.write_text(a, encoding="utf-8")
            pb.write_text(b, encoding="utf-8")
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = nkstate.main(["ckpt-diff", str(pa), str(pb)])
        return rc, out.getvalue().strip()

    def test_diff_names_the_first_divergent_frame_and_digest(self) -> None:
        run = [_line(f, [("cpu.00000001", b"r%d" % f), ("ram.08800000", b"m%d" % f)]) for f in range(5)]
        noise = "HLE: something else\n"
        self.assertEqual(self._diff(noise.join(run), "".join(run)), (0, "MATCH checkpoints=5"))
        other = list(run)
        other[3] = _line(3, [("cpu.00000001", b"r3"), ("ram.08800000", b"changed")])
        other[4] = _line(4, [("cpu.00000001", b"changed"), ("ram.08800000", b"changed")])
        self.assertEqual(self._diff("".join(run), "".join(other)),
                         (1, "MISMATCH frame=3 index=3 kind=digest digest=ram.08800000"))
        other = list(run)
        other[2] = _line(2, [("cpu.00000001", b"r2"), ("cpu.00000002", b"x"), ("ram.08800000", b"m2")])
        self.assertEqual(self._diff("".join(run), "".join(other)),
                         (1, "MISMATCH frame=2 index=2 kind=names digest=ram.08800000"))

    def test_runs_with_other_settings_are_not_compared(self) -> None:
        run = "".join(_line(f, [("sched", b"%d" % f)]) for f in range(3))
        det = "NKCKPT_RUN v=1 every=60 clock=deterministic\n"
        host = "NKCKPT_RUN v=1 every=60 clock=host\n"
        self.assertEqual(self._diff(det + run, det + run), (0, "MATCH checkpoints=3"))
        rc, out = self._diff(det + run, host + run)
        self.assertEqual(rc, 3)
        self.assertTrue(out.startswith("NOT_RUN different-settings"), out)

    def test_a_recording_compares_with_a_stream(self) -> None:
        run = "".join(_line(f, [("sched", b"%d" % f)]) for f in range(3))
        stream = "NKCKPT_RUN v=1 every=60 clock=deterministic\n"
        record = ("NKREC v=1 every=60 clock=deterministic exe=" + "ab" * 32 + " disc=- abi=3 cpustate=1000\n"
                  "NKANSW v=1 call=osk request=0 pending=2 result=cancel units=-\n")
        self.assertEqual(self._diff(stream + run, record + run + "NKREC_END frame=2\n"),
                         (0, "MATCH checkpoints=3"))
        rc, out = self._diff(stream.replace("every=60", "every=4") + run, record + run)
        self.assertEqual(rc, 3)
        self.assertTrue(out.startswith("NOT_RUN different-settings"), out)

    def test_a_short_run_is_not_run(self) -> None:
        run = [_line(f, [("sched", b"%d" % f)]) for f in range(4)]
        self.assertEqual(self._diff("".join(run), "".join(run[:2])), (3, "NOT_RUN ended-early a=4 b=2"))
        self.assertEqual(self._diff("", ""), (3, "NOT_RUN no-checkpoints a=0 b=0"))
        self.assertEqual(self._diff("NKCKPT v=1 frame=0 n=1\n", "")[0], 3)

    def test_different_frames_take_precedence_over_digest_differences(self) -> None:
        # The recorded scheduler digest includes the VBLANK as well as virtual time.
        baseline = _line(42, [("sched", struct.pack("<QII", 700_000, 42, 0))])
        candidate = _line(43, [("sched", struct.pack("<QII", 716_667, 43, 0))])
        self.assertEqual(self._diff(baseline, candidate),
                         (1, "MISMATCH frame=42 index=0 kind=frame digest=-"))

    def test_extra_digest_after_the_shared_prefix_does_not_match(self) -> None:
        # Standalone checkpoints exercise the format's variable-length named digest list.
        short = _line(42, [("cpu.00000001", b"same")])
        long = _line(42, [("cpu.00000001", b"same"), ("cpu.00000002", b"extra")])
        for a, b in ((short, long), (long, short)):
            with self.subTest(extra_on_baseline=a == long):
                self.assertEqual(self._diff(a, b), (1, "MISMATCH frame=42 index=0 kind=names digest=cpu.00000002"))

    def test_equal_checkpoints_above_the_digest_limit_are_malformed(self) -> None:
        digests = [(f"cpu.{uid:08x}", b"same") for uid in range(1, 1025)]
        at_limit = _line(42, digests)
        over_limit = _line(42, digests + [("sched", b"extra")])
        self.assertEqual(self._diff(at_limit, at_limit), (0, "MATCH checkpoints=1"))
        rc, out = self._diff(over_limit, over_limit)
        self.assertEqual(rc, 3)
        self.assertEqual(out.split()[:2], ["NOT_RUN", "malformed"], out)

    def test_malformed_checkpoint_after_matching_prefix_is_not_run(self) -> None:
        good = _line(42, [("sched", b"same")])
        bad = good + "NKCKPT v=1 frame=43 n=1\n"
        for a, b in ((good, bad), (bad, good)):
            with self.subTest(malformed_on_baseline=a == bad):
                rc, out = self._diff(a, b)
                self.assertEqual(rc, 3)
                self.assertEqual(out.split()[:2], ["NOT_RUN", "malformed"], out)

    def test_missing_settings_on_one_side_prevent_comparison(self) -> None:
        bare = _line(42, [("sched", b"same")])
        recorded = "NKCKPT_RUN v=1 every=60 clock=deterministic\n" + bare
        for a, b in ((bare, recorded), (recorded, bare)):
            with self.subTest(bare_baseline=a == bare):
                rc, out = self._diff(a, b)
                self.assertEqual(rc, 3)
                self.assertEqual(out.split()[:2], ["NOT_RUN", "different-settings"], out)

    def test_a_later_header_in_a_conflicting_stream_cannot_produce_a_match(self) -> None:
        checkpoint = _line(42, [("sched", b"same")])
        deterministic = "NKCKPT_RUN v=1 every=60 clock=deterministic\n"
        paced = "NKCKPT_RUN v=1 every=60 clock=host\n"
        rc, out = self._diff(deterministic + checkpoint, paced + checkpoint + deterministic)
        self.assertEqual(rc, 3)
        self.assertEqual(out.split()[:1], ["NOT_RUN"], out)

    def test_ckpt_diff_splits_unicode_line_separators_like_splitlines(self) -> None:
        base_lines = [_line(f, [("sched", b"%d" % f)]).rstrip("\n") for f in range(3)]
        clean = "\n".join(base_lines) + "\n"
        for sep in ("\x0c", "\x0b", "\u2028"):
            with self.subTest(sep=repr(sep)):
                with_sep = "".join(f"{ln}{sep}noise\n" for ln in base_lines)
                self.assertEqual(self._diff(with_sep, clean), (0, "MATCH checkpoints=3"))


if __name__ == "__main__":
    unittest.main()
