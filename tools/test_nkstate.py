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
            "TLSPL": ["sceKernelGetTlsAddr"],
            "PIPE_MOVED": sorted([name + form for name in pipe for form in ("", "CB")]
                                 + ["sceKernelTrySendMsgPipe", "sceKernelTryReceiveMsgPipe"])})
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


class WalkedVariableTests(unittest.TestCase):
    """Each variable of a walk's source file is in a walk there, or here with the reason why no state needs it.

    The gate display-smoke-direct-state compares the process's variables after a load, but sees a forgotten
    one only when its guest has given it a value. This finds a new one the moment it is written.
    """

    NOT_HELD: dict[str, dict[str, str]] = {
        "hle_sound_state_walk": {
            "s_audio_src_resampler": "sound at another rate than 44100 Hz refuses a state",
            "s_vq_ff_epoch": "fast forward, whose queue model is on all the time under the deterministic clock",
            "s_sas_band_limited s_sas_lookahead s_sas_wide_mix s_sas_wide s_sas_wide_next s_sas_rs_lead_max": (
                "Ace Mode's, which refuses a state"),
            "s_rs_src s_rs_k s_rs_frac s_rs_env s_rs_out": "Ace Mode's buffers, filled before each use",
            "s_lead_last_vbl s_lead_outputs s_lead_noqueue s_lead_peak s_lead_peak_ch s_lead_last_ms": "a developer's log",
            "s_audio_wait_total_us": "a sum that only a test reads",
        },
        "hle_pool_state_walk": {},
    }

    def test_every_variable_is_walked_or_has_its_reason(self) -> None:
        for walk, reasons in self.NOT_HELD.items():
            name = hle_sources.defining_file(walk)
            source = (ROOT / name).read_text(encoding="utf-8")
            exempt = {variable for names in reasons for variable in names.split()}
            declared: set[str] = set()
            for line in re.findall(r"^(?:static )?(?!extern|typedef|return)[A-Za-z_][^()=;]*(?:\{[^}]*\} )?s_\w[^()]*?;",
                                   source, re.MULTILINE):
                if "const" not in line.split("s_", 1)[0]:
                    declared |= set(re.findall(r"\b(s_\w+)(?=\s*[\[,;=])", line))
            declared = {variable for variable in declared if not variable.endswith("_noted")}   # said once on stderr
            walks = "".join(re.findall(r"^(?:static )?void \w+_state_walk\(.*?^\}", source, re.MULTILINE | re.DOTALL))
            walked = {variable for variable in declared if re.search(rf"\b{variable}\b", walks)}
            self.assertEqual(sorted(declared - walked - exempt), [], f"{name}: neither walked nor explained")
            self.assertEqual(sorted(exempt - declared), [], f"{name}: explained, but gone")
            self.assertEqual(sorted(exempt & walked), [], f"{name}: explained, but walked")
            self.assertGreater(len(walked), 3, name)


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
