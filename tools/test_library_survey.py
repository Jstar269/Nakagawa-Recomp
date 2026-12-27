# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""tools/library_survey.py: gaps per run, the taint after the first, and who refuses the result.

``SurveyRuntimeTests`` builds a small homebrew program with PSPDEV, recompiles it and surveys the
real runtime (about two minutes on Linux). Set ``NK_LIBRARY_SURVEY_REQUIRED=1`` to run it.
"""

from __future__ import annotations

import contextlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from typing import Callable
import unittest
from unittest import mock

TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parent
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

import boot_gate  # noqa: E402
import compat_table  # noqa: E402
import evidence_model  # noqa: E402
import import_fixtures  # noqa: E402
import library_regress  # noqa: E402
import library_survey as survey  # noqa: E402

REFUSED = "HLE: controlled refusal: {} (NID 0x{:08x}) returned 0x80010086; in the works (#341)"
UNKNOWN = "HLE: unimplemented nid 0x00000007 (sceFooSeven) (thread uid 0x111)"
UNMODELLED = "UNSUPPORTED_IMPORT: sceFooEight with mode 9 is not measured; the run stops here (#308)"
UNTRANSLATED = "sr_unimplemented: function 0x{:08x}: SPECIAL funct 0x2e at 0x{:08x}"
FRAME = "HOST_PRESENT_SUBMITTED f=2 buf=0x04000000 fmt=3 stride=512"
BOUNDARY = "SEMANTIC_BOUNDARY: IO_SYNC_ARGUMENT: nonzero sceIoSync unk"
REJECT = ("  INTERP_REJECT: target=0x08900000 result=NOT_EXECUTABLE fault_pc=0x08900000 "
          "opcode=unavailable/0x00000000 address=0x08900000")
REJECT_BOUNDARY = "  SEMANTIC_BOUNDARY: target-not-executable; in the works: #308"

GUEST = """
#include <pspkernel.h>
#include <pspdisplay.h>
#include <pspge.h>
PSP_MODULE_INFO("NK_SURVEY", 0, 1, 1);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER);
int sceHttpInit(int);
int sceRtcIsLeapYear(int);
int main(void) {
    static PspGeContext context;
    sceDisplaySetMode(0, 480, 272);
    sceDisplaySetFrameBuf((void *)0x04000000, 512, 3, 1);
    sceDisplayWaitVblankStart();
    sceDisplayWaitVblankStart();
    sceGeSaveContext(&context);
    sceHttpInit(0x1000);
    sceRtcIsLeapYear(2000);
    sceKernelExitGame();
    return 0;
}
"""
GUEST_MAKEFILE = """
TARGET = nk_survey
OBJS = main.o
CFLAGS = -O2 -G0 -Wall
LIBS = -lpspdisplay -lpspge -lpsphttp -lpsprtc -lpspuser -lpspkernel
BUILD_PRX = 1
PSP_FW_VERSION = 500
PSPSDK = $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build.mak
"""


def refused(*names: str) -> list[str]:
    return [REFUSED.format(name, index + 1) for index, name in enumerate(names)]


def read(lines: list[str], exit_code: int | None = 0, title: str = "Silver Lantern") -> dict:
    """The record of a run that printed these lines and ended with this code (None: timed out)."""
    reader = survey.RunReader()
    for line in lines:
        reader.feed(line + "\n")
    record: dict = survey.title_record(title, "TEST00042", reader, reader.finish(exit_code))
    return record


class GapTests(unittest.TestCase):
    def test_the_first_gap_is_clean_and_everything_after_it_tainted(self) -> None:
        record = read([FRAME, *refused("sceFooOne"), FRAME, *refused("sceFooOne", "sceFooTwo"), UNKNOWN], 7)
        self.assertEqual([(gap["name"], gap["kind"], gap["tainted"], gap["continued"], gap["frames_before"])
                          for gap in record["gaps"]],
                         [("sceFooOne", "refusal", False, True, 1), ("sceFooTwo", "refusal", True, True, 2),
                          ("sceFooSeven", "no-handler", True, False, 2)])
        self.assertEqual((record["ended"], record["tainted"]), ("named_stop", True))
        self.assertEqual((record["gaps"][0]["nid"], record["gaps"][0]["result"]), ("0x00000001", "0x80010086"))

    def test_a_run_that_stops_at_its_first_gap_is_not_tainted(self) -> None:
        for line, kind in ((UNKNOWN, "no-handler"), (UNMODELLED, "unmodelled")):
            with self.subTest(kind=kind):
                record = read([line], 7)
                self.assertEqual([gap["kind"] for gap in record["gaps"]], [kind])
                self.assertEqual((record["ended"], record["tainted"]), ("named_stop", False))

    def test_a_boundary_ends_the_run_only_when_the_run_ended_there(self) -> None:
        self.assertEqual((read([BOUNDARY], 0)["ended"], read([BOUNDARY], 0)["tainted"]), ("exit", True))
        self.assertEqual((read([BOUNDARY], 1)["ended"], read([BOUNDARY], 1)["tainted"]), ("named_stop", False))
        # A crash after the boundary is not the boundary's stop: a signal, and Windows's access violation.
        for code in (-11, 0xC0000005):
            with self.subTest(code=code):
                record = read([BOUNDARY], code)
                self.assertEqual((record["ended"], record["tainted"]), ("failed", True))

    def test_a_boundary_that_is_the_last_allowed_gap_can_end_the_run_too(self) -> None:
        lines = [*refused(*(f"sceFoo{index}" for index in range(survey.TAINT_LIMIT - 1))), BOUNDARY]
        for after, code, ended in (
                ([], 1, "named_stop"), ([BOUNDARY, FRAME], 1, "named_stop"),
                # It went on: a normal end, a crash, an end from outside, or a later gap that ended the run.
                ([], 0, "taint_limit"), ([], -11, "taint_limit"), ([], None, "taint_limit"),
                ([UNKNOWN], 7, "taint_limit")):
            with self.subTest(after=after, code=code):
                record = read([*lines, *after], code)
                self.assertEqual((record["ended"], len(record["gaps"]), record["frames"]),
                                 (ended, survey.TAINT_LIMIT, 0))
                self.assertEqual([gap["continued"] for gap in record["gaps"]],
                                 [True] * (survey.TAINT_LIMIT - 1) + [ended != "named_stop"])

    def test_an_unowned_dispatch_is_a_gap_and_an_interpreted_one_is_not(self) -> None:
        miss = "DISPATCH_MISS_NEW[1]: target=0x08900000 caller_pc=0x08804010 ra=0x08804018 uid=0x111"
        self.assertEqual(read([miss, FRAME], 0)["gaps"], [])
        gap, = read([miss, REJECT, REJECT_BOUNDARY], 1)["gaps"]
        self.assertEqual((gap["kind"], gap["name"], gap["guest_pc"], gap["continued"]),
                         ("dispatch", "target-not-executable", "0x08900000", False))

    def test_a_run_holds_a_fixed_number_of_gaps(self) -> None:
        names = [f"sceFoo{index}" for index in range(survey.TAINT_LIMIT + 3)]
        record = read(refused(*names), 0)
        self.assertEqual([gap["name"] for gap in record["gaps"]], names[:survey.TAINT_LIMIT])
        self.assertEqual(record["ended"], "taint_limit")

    def test_a_translation_gap_is_named_without_the_guest_address(self) -> None:
        """The record keeps the generator's whole reason; the name is what titles have in common."""
        gap, = read([UNTRANSLATED.format(0x08804000, 0x08804ABC)], 1)["gaps"]
        self.assertEqual((gap["kind"], gap["name"], gap["guest_pc"], gap["detail"]),
                         ("translation", "SPECIAL funct 0x2e", "0x08804000",
                          "SPECIAL funct 0x2e at 0x08804abc"))
        gap, = read(["sr_unimplemented: function 0x08804000: import stub without NID mapping"], 1)["gaps"]
        self.assertEqual(gap["name"], "import stub without NID mapping")

    def test_no_reason_of_the_generator_puts_an_address_in_a_name(self) -> None:
        source = (ROOT / "tools" / "codegen.py").read_text(encoding="utf-8")
        reasons = [reason for reason in re.findall(r'Unsupported\(\s*f"([^"\n]*)"', source) if ":08x}" in reason]
        self.assertGreater(len(reasons), 20)
        for reason in reasons:
            text = re.sub(r"\{[^{}]*\}", "1", re.sub(r"\{[^{}]*:08x\}", "08804abc", reason))
            with self.subTest(reason=reason):
                gap = survey.parse_gap(f"sr_unimplemented: function 0x08804000: {text}")
                assert gap is not None
                self.assertEqual(gap.detail, text)
                self.assertEqual(gap.name, text.replace(" at 0x08804abc", ""))
                self.assertNotIn("08804abc", gap.name)

    def test_the_parsed_lines_are_the_ones_the_runtime_prints(self) -> None:
        hle = (ROOT / "src" / "rt" / "hle.c").read_text(encoding="utf-8")
        recomp = (ROOT / "src" / "rt" / "recomp.c").read_text(encoding="utf-8")
        for text, source in (
                ('"HLE: controlled refusal: %s (NID 0x%08x) returned 0x%08x; in the works', hle),
                ('"HLE: unimplemented nid 0x%08x (%s) (thread uid 0x%x)', hle),
                ('"UNSUPPORTED_IMPORT: %s %s; the run stops here (#%u)', hle),
                ('"  INTERP_REJECT: target=0x%08" PRIx32 " result=%s fault_pc=0x%08" PRIx32 " "', recomp),
                ('"  SEMANTIC_BOUNDARY: %s; in the works: #308', recomp),
                ('"sr_unimplemented: function 0x%08" PRIx32 ": %s', recomp)):
            self.assertIn(text, source)


class RunTests(unittest.TestCase):
    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory(prefix="nk-library-survey-")
        self.addCleanup(temporary.cleanup)
        self.out = Path(temporary.name)

    def run_program(self, lines: list[str], then: str = "", timeout: float = 30) -> dict:
        """Survey a stand-in program that prints these lines, then runs `then`."""
        source = f"import os, sys, time\nprint({chr(10).join(lines)!r}, flush=True)\n{then}\n"
        record: dict = survey.run_title([sys.executable, "-c", source], self.out,
                                        title="Silver Lantern", timeout=timeout)
        return record

    def log(self) -> list[str]:
        text: str = (self.out / survey.RUN_LOG_NAME).read_text(encoding="utf-8")
        return text.splitlines()

    def test_the_run_ends_at_the_limit_and_its_log_marks_every_tainted_line(self) -> None:
        started = time.monotonic()
        record = self.run_program(["before", *refused("a", "b", "c", "d", "e")], "time.sleep(60)")
        self.assertLess(time.monotonic() - started, 30)
        self.assertEqual((record["ended"], len(record["gaps"])), ("taint_limit", survey.TAINT_LIMIT))
        log = self.log()
        self.assertEqual(log[:2], [survey.LOG_STAMP, "before"])
        self.assertTrue(log[2].startswith("HLE: controlled refusal: a "))
        self.assertGreaterEqual(len(log), 6)
        self.assertTrue(all(line.startswith(survey.TAINT_PREFIX) for line in log[3:]), log)

    def test_a_boundary_at_the_limit_is_given_a_moment_to_end_the_run(self) -> None:
        lines = [*refused("a", "b", "c"), BOUNDARY]
        record = self.run_program(lines, "time.sleep(0.2)\nprint('last words', flush=True)\nsys.exit(3)")
        self.assertEqual((record["ended"], record["gaps"][-1]["continued"]), ("named_stop", False))
        self.assertEqual(self.log()[-1], survey.TAINT_PREFIX + "last words")
        # One that goes on is ended by the survey: after the moment, or at once at its next gap.
        for grace, more in ((0.2, []), (60, [UNKNOWN])):
            with self.subTest(grace=grace), mock.patch.object(survey, "BOUNDARY_GRACE_SECONDS", grace):
                started = time.monotonic()
                record = self.run_program([*lines, *more], "time.sleep(60)", timeout=45)
                self.assertLess(time.monotonic() - started, 30)
                self.assertEqual((record["ended"], record["gaps"][-1]["continued"]), ("taint_limit", True))

    def test_a_run_past_its_time_is_ended(self) -> None:
        record = self.run_program(refused("a"), "time.sleep(60)", timeout=2)
        self.assertEqual((record["ended"], record["tainted"]), ("timeout", True))

    def test_the_run_writes_into_no_other_record(self) -> None:
        with mock.patch.dict(os.environ, {"SR_BOOT_EVENT_FILE": "elsewhere", "SR_FLIGHT_TRIGGER": "watch",
                                          "SR_FLIGHT_SERVICE": "0x11000001"}):
            self.run_program([], "print([os.environ.get(k) for k in "
                                 "('SR_BOOT_EVENT_FILE', 'SR_FLIGHT_TRIGGER', 'SR_FLIGHT_SERVICE', 'SR_VIDEO')])")
        self.assertIn("[None, None, None, 'offscreen']", self.log())

    def test_relative_paths_are_the_callers_and_not_the_out_folders(self) -> None:
        """The program starts in --out, so its own path and the flight recorder's are made whole."""
        tool = self.out / "bin" / "python"
        tool.parent.mkdir()
        tool.write_text("", encoding="utf-8")
        seen: list[tuple[str, str]] = []

        def popen(command: list[str], *, env: dict[str, str], **_: object) -> None:
            seen.append((command[0], env["SR_FLIGHT_OUTPUT"]))
            raise FileNotFoundError(command[0])

        before = Path.cwd()
        self.addCleanup(os.chdir, before)
        os.chdir(self.out)
        here = Path.cwd()
        for command in ("./bin/python", "bin/python", str(here / "bin" / "python"), "python"):
            with self.subTest(command=command), mock.patch.object(survey.subprocess, "Popen", popen), \
                    self.assertRaises(FileNotFoundError):
                survey.run_title([command, "-V"], Path("survey"), title="Silver Lantern")
        whole = str(here / "bin" / "python")
        self.assertEqual([command for command, _flight in seen], [whole, whole, whole, "python"])
        self.assertEqual({flight for _command, flight in seen},
                         {str(here / "survey" / "library-survey-flight.json")})

    @unittest.skipUnless(os.name == "posix", "a script with a #! line is a program on POSIX only")
    def test_a_program_named_from_the_callers_folder_runs(self) -> None:
        program = self.out / "game"
        program.write_text(f"#!/bin/sh\necho '{refused('sceFooOne')[0]}'\n", encoding="utf-8")
        program.chmod(0o755)
        self.addCleanup(os.chdir, Path.cwd())
        os.chdir(self.out)
        record = survey.run_title(["./game"], Path("survey"), title="Silver Lantern", timeout=30)
        self.assertEqual([gap["name"] for gap in record["gaps"]], ["sceFooOne"])

    def test_a_log_that_would_pass_the_boot_gate_is_refused(self) -> None:
        phases = [f"BOOT_EVENT phase={phase}" for phase in boot_gate.EXPECTED]
        phases[-1] += " source=cpu nonzero_pixels=9"
        self.run_program(phases)
        result = boot_gate.parse_log(str(self.out / survey.RUN_LOG_NAME))
        self.assertEqual(result["disqualifyingReasons"], ["library-survey-run"])

    def test_the_command_writes_the_survey_and_prints_the_table(self) -> None:
        printed = io.StringIO()
        with mock.patch.object(survey, "_check_place"), contextlib.redirect_stdout(printed):
            code = survey.main(["run", "--out", str(self.out), "--title", "Silver Lantern", "--",
                                sys.executable, "-c", f"print({refused('sceFooOne')[0]!r})"])
        self.assertEqual(code, 0)
        self.assertIn("| 1 | sceFooOne | refusal | 1 | 0 | 0 | clean lead |", printed.getvalue())
        written = survey.load_survey(self.out / survey.SURVEY_NAME)
        self.assertEqual(written["titles"][0]["title"], "Silver Lantern")


class RefusalTests(unittest.TestCase):
    def test_the_evidence_model_refuses_a_tainted_run(self) -> None:
        expected = evidence_model.EvidenceIdentity("1" * 40, "2" * 64, "3" * 64, "2026-07-31T10:00:00Z")
        executed = evidence_model.EvidenceGrade.EXECUTED
        clean = survey.evidence_record(read([], 0))
        tainted = survey.evidence_record(read(refused("sceFooOne"), 0))
        self.assertTrue(evidence_model.satisfies(clean, expected, executed))
        self.assertEqual(evidence_model.grade(tainted, expected), evidence_model.EvidenceGrade.TAINTED)
        self.assertFalse(evidence_model.satisfies(tainted, expected, executed))

    def test_compatibility_records_and_baselines_refuse_a_survey(self) -> None:
        payload = survey.survey([read(refused("sceFooOne"), 0)])
        with self.assertRaisesRegex(ValueError, "not a library-build manifest"):
            library_regress.snapshot_from_manifest(payload)
        self.assertNotIn(payload["format"], (compat_table.MANIFEST_FORMAT, library_regress.SNAPSHOT_FORMAT))

    def test_it_runs_only_in_a_checkout_and_writes_only_outside_it(self) -> None:
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder) / "source"
            root.mkdir()
            with self.assertRaisesRegex(survey.SurveyError, "Git checkout"):
                survey._check_place(Path(folder) / "out", root)
            (root / ".git").mkdir()
            with self.assertRaisesRegex(survey.SurveyError, "outside the repository"):
                survey._check_place(root / "build" / "out", root)
            survey._check_place(Path(folder) / "out", root)


class LibraryTests(unittest.TestCase):
    def test_collect_reads_the_launch_logs_of_a_library_build(self) -> None:
        with tempfile.TemporaryDirectory() as folder:
            def row(name: str, outcome: str, launch: dict | None, lines: list[str] | None = None) -> dict:
                work = Path(folder) / name
                work.mkdir()
                if lines is not None:
                    (work / "bringup-launch.log").write_text("\n".join(lines) + "\n", encoding="utf-8")
                return {"title": name, "disc_id": None, "outcome": outcome, "work_dir": str(work),
                        "launch": launch, "unsupported_imports": ["sceFoo:sceFooSeven", "sceBar:?"]}

            ran = {"status": "FAIL", "exit_classification": "EXITED_NONZERO", "process_exit_code": 7}
            limit = {"status": "FAIL", "exit_classification": "TIMED_OUT", "process_exit_code": None}
            elided = "[... 900 bytes elided to keep the launch log bounded ...]"
            records = survey.collect({"format": "nakagawa-library-build", "titles": [
                row("stopped", "BUILT", ran, [*refused("sceFooOne"), UNKNOWN]),
                row("timed", "BUILT", limit, [elided, *refused("sceFooOne")]),
                row("lost", "BUILT", ran),
                row("unbuilt", "BUILD_FAILED", None, refused("sceStale")),
                row("waiting", "PENDING", None)]})
        self.assertEqual([(record["title"], record["ended"], len(record["gaps"]), record["log_incomplete"])
                          for record in records],
                         [("stopped", "named_stop", 2, False), ("timed", "timeout", 1, True),
                          ("lost", "log_missing", 0, False), ("unbuilt", "not_run", 0, False)])
        self.assertEqual([item["name"] for item in records[0]["imports_without_handler"]],
                         ["sceFooSeven", "unnamed (sceBar)"])
        with self.assertRaises(survey.SurveyError):
            survey.collect({"format": "something-else", "titles": []})

    def test_the_imports_without_a_handler_come_from_the_images(self) -> None:
        nid = 0x11000001
        blob = import_fixtures.build_import_elf([("SynthAlpha", [nid, nid + 1, nid + 2])])
        with tempfile.TemporaryDirectory() as folder:
            image = Path(folder) / "EBOOT.elf"
            image.write_bytes(blob)
            with mock.patch.object(survey.import_stub_census, "handled_nids", return_value=frozenset({nid + 1})), \
                    mock.patch.object(survey.import_audit, "_corpus_nid_names", return_value={nid: "sceSynthOne"}):
                found = survey.census_imports([image])
        self.assertEqual(found, [{"library": "SynthAlpha", "name": "sceSynthOne"},
                                 {"library": "SynthAlpha", "name": f"nid 0x{nid + 2:08x}"}])

    def test_a_damaged_survey_is_refused_by_name_and_not_by_a_traceback(self) -> None:
        whole = survey.survey([read([*refused("sceFooOne"), UNKNOWN], 7)])
        whole["titles"][0]["imports_without_handler"] = [{"library": "sceFoo", "name": "sceFooSeven"}]

        def damaged(change: Callable[[dict], object]) -> str:
            payload = json.loads(json.dumps(whole))
            change(payload["titles"][0])
            return json.dumps(payload)

        texts = {
            "cut off": json.dumps(whole)[:-40],
            "empty": "",
            "no gaps": damaged(lambda title: title.pop("gaps")),
            "no imports": damaged(lambda title: title.pop("imports_without_handler")),
            "gap is text": damaged(lambda title: title["gaps"].append("sceFooOne")),
            "no frame count": damaged(lambda title: title["gaps"][0].pop("frames_before")),
            "frame count is text": damaged(lambda title: title["gaps"][1].update(frames_before="2")),
            "no taint mark": damaged(lambda title: title["gaps"][1].pop("tainted")),
            "import without a name": damaged(lambda title: title["imports_without_handler"][0].pop("name")),
            "title is a list": json.dumps({**whole, "titles": [[]]}),
        }
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / survey.SURVEY_NAME
            path.write_text(json.dumps(whole), encoding="utf-8")
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(survey.main(["rank", str(path)]), 0)
            for name, text in texts.items():
                path.write_text(text, encoding="utf-8")
                errors = io.StringIO()
                with self.subTest(damage=name), contextlib.redirect_stderr(errors), \
                        self.assertRaises(SystemExit) as stopped:
                    survey.main(["rank", str(path)])
                self.assertEqual(stopped.exception.code, 2)
                self.assertTrue(errors.getvalue().startswith(f"library_survey: {path.name}: damaged survey ("),
                                errors.getvalue())
                if name not in ("cut off", "empty"):
                    self.assertIn("(title 1)", errors.getvalue())

    def test_the_table_ranks_by_titles_and_names_none(self) -> None:
        static = [{"library": "sceFoo", "name": "sceFooSeven"}]
        first, second = read([FRAME, *refused("sceFooOne"), UNKNOWN], 7), read([UNKNOWN], 7, "Copper Reed")
        third = {**read([], 0, "Paper Harbor"), "imports_without_handler": static}
        first["imports_without_handler"] = static   # a title counts once, however its gap was seen
        rows = survey.rank([survey.survey([first, second]), survey.survey([third])])
        self.assertEqual([(row["name"], row["titles"], row["clean"], row["tainted"], row["first_seen_frames"])
                          for row in rows], [("sceFooSeven", 3, 1, 1, 0), ("sceFooOne", 1, 1, 0, 1)])
        text = survey.render(rows, 3)
        self.assertIn("never evidence", text)
        for private in ("Silver Lantern", "Copper Reed", "Paper Harbor", "TEST00042", "0x"):
            self.assertNotIn(private, text)
        # Code that could not be translated is one gap in both titles, wherever each has it.
        rows = survey.rank([survey.survey([
            read([UNTRANSLATED.format(0x08804000, 0x08804ABC)], 1),
            read([UNTRANSLATED.format(0x08900000, 0x08912344)], 1, "Copper Reed")])])
        text = survey.render(rows, 2)
        self.assertIn("| 2 | SPECIAL funct 0x2e | translation | 2 | 0 | 0 | clean lead |", text)
        self.assertNotRegex(text, r"[0-9a-fA-F]{8}")
        tainted_only = survey.render(survey.rank([survey.survey([first])]), 1)
        self.assertIn("| 1 | sceFooSeven | no-handler | 0 | 1 | 1 | TAINTED lead |", tainted_only)


@unittest.skipUnless(os.environ.get("NK_LIBRARY_SURVEY_REQUIRED") == "1",
                     "NOT_RUN: set NK_LIBRARY_SURVEY_REQUIRED=1 to build and survey a homebrew program")
class SurveyRuntimeTests(unittest.TestCase):
    def test_a_homebrew_program_shows_several_gaps_in_one_run(self) -> None:
        pspdev = Path(os.environ.get("PSPDEV") or "/usr/local/pspdev")
        self.assertTrue((pspdev / "bin" / "psp-gcc").is_file(), "PSPDEV is not installed")
        make = shutil.which("make")
        assert make is not None, "GNU Make is not on PATH"
        env = {key: value for key, value in os.environ.items() if not key.startswith(("SR_", "MAKE"))}
        with tempfile.TemporaryDirectory(prefix="nk-survey-guest-") as folder:
            root = Path(folder)
            (root / "main.c").write_text(GUEST, encoding="utf-8")
            (root / "Makefile").write_text(GUEST_MAKEFILE, encoding="utf-8")
            guest_env = {**env, "PSPDEV": str(pspdev), "PATH": f"{pspdev / 'bin'}{os.pathsep}{env['PATH']}"}
            subprocess.run([make, "nk_survey.prx"], cwd=root, env=guest_env, check=True, timeout=120)
            prx = root / "nk_survey.prx"
            entry = 0x08804000 + struct.unpack_from("<I", prx.read_bytes(), 24)[0]
            subprocess.run(
                [make, f"-j{os.cpu_count() or 1}", "CC=gcc", f"PYTHON={sys.executable}", "all",
                 "GAME_NAME=nk_survey", f"GAME_ELF={prx}", "GAME_BASE=0x08804000", "GAME_EXTRA_ELFS=",
                 "TITLE_MANIFEST=", "PUBLIC_SAFE=1", f"BUILD_ROOT={root / 'build'}",
                 f"BUILD_DIR={root / 'out'}"], cwd=ROOT, env=env, check=True, timeout=900)
            record = survey.run_title(
                [str(root / "out" / "nk_survey"), "--image", str(root / "out" / "nk_survey_image.bin"),
                 "0x08804000", f"0x{entry:08x}", "none", "none", "--sched", "--gui"],
                root / "survey", title="Survey guest", imports=survey.census_imports([prx]))
        self.assertEqual([(gap["name"], gap["kind"], gap["tainted"], gap["continued"]) for gap in record["gaps"]],
                         [("sceGeSaveContext", "refusal", False, True), ("sceHttpInit", "refusal", True, True),
                          ("sceRtcIsLeapYear", "no-handler", True, False)])
        self.assertEqual((record["ended"], record["tainted"]), ("named_stop", True))
        self.assertTrue(all(gap["guest_pc"] for gap in record["gaps"]), record["gaps"])
        self.assertIn("sceRtcIsLeapYear", [row["name"] for row in record["imports_without_handler"]])


if __name__ == "__main__":
    unittest.main()
