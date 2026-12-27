# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""A developer survey: every gap one run of a title shows, ranked across titles (#4011).

    python tools/library_survey.py run --out <folder> --title <name> [--disc-id <id>]
        [--image <plain executable or module> ...] [--timeout <seconds>] -- <runtime command ...>
    python tools/library_survey.py collect --out <folder> <library-build.json>
    python tools/library_survey.py rank <survey.json> [<survey.json> ...]

``run`` launches one built program and reads its output as it arrives. ``collect`` reads the
launch logs a ``library_build.py`` run left in its work folder and launches nothing. ``rank``
prints one table over any number of surveys: which gap, and how many titles have it.

**Nothing here makes a miss permissive.** The survey sets no switch in the runtime and builds
nothing. The runtime already answers some operations with a modelled PSP error, names each one
and lets the game go on; those are the gaps a run can hold several of. An import with no handler,
a call shape nobody measured or an unowned dispatch still ends the run by name, because there is
no known result to return. It is the last gap of its run.

**A survey is never evidence.** The first gap is seen on a clean run. The run is *tainted* from
there on: the game continued from an error it may never see on a PSP, so each later gap is a lead
to verify. After TAINT_LIMIT gaps the run is ended, and ``collect`` records no later gap. The run log
starts with a line ``boot_gate.py`` refuses, every line after the first gap starts with
``[tainted]``, and ``evidence_model.py`` gives a tainted record no credit.

**Limits.** Without a recorded input route a run mostly reaches the title screen. "No handler"
imports come from the import tables, so a title may list one it never calls. A guest PC is the one
the runtime last knew: often the calling function, not the call.

Surveys and run logs name your own games, so they stay private and are only written outside the
repository. The table of ``rank`` holds no title, disc ID, path or address. The tool runs only from a
Git checkout, so the copy of the source inside a release refuses to run it.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import json
import os
from pathlib import Path
import re
import subprocess
import threading
from typing import Any, Callable, Iterable, TextIO

import evidence_model
import import_audit
import import_stub_census
from library_build import MANIFEST_FORMAT
from library_sweep import _terminate_process_tree
import nk_cli

ROOT = Path(__file__).resolve().parents[1]
SURVEY_FORMAT = "nakagawa-library-survey"
SURVEY_SCHEMA_VERSION = 1
SURVEY_NAME = "library-survey.json"
RUN_LOG_NAME = "library-survey-run.log"
NOTICE = "leads for developers, never evidence; everything after a run's first gap is tainted"
#: The gaps one run may hold. Fixed: a later one is mostly an effect of the first.
TAINT_LIMIT = 4
#: The first line of a survey's run log. boot_gate.py refuses a log that holds it.
LOG_STAMP = "LIBRARY_SURVEY: on (developer survey, never evidence)"
TAINT_PREFIX = "[tainted] "
LOG_MAX_CHARS = 4 * 1024 * 1024
LINE_MAX_CHARS = 16 * 1024
DEFAULT_TIMEOUT_SECONDS = 60
MAX_TIMEOUT_SECONDS = 600
#: How long a run may take to end by itself after a boundary that is its last allowed gap.
BOUNDARY_GRACE_SECONDS = 5.0

REFUSAL = "refusal"          # answered with a registered PSP error; the game goes on
NO_HANDLER = "no-handler"    # an import the runtime does not have; the run ends
UNMODELLED = "unmodelled"    # a known import called in a way nobody measured; the run ends
BOUNDARY = "boundary"        # a named boundary: some return a PSP error, some end the run
DISPATCH = "dispatch"        # a jump to code the build does not own; the run ends
TRANSLATION = "translation"  # code the generator could not translate; the run ends
#: Kinds whose line is always the run's last word.
STOP_KINDS = frozenset({NO_HANDLER, UNMODELLED, DISPATCH, TRANSLATION})

_REFUSAL = re.compile(r"^HLE: controlled refusal: ([A-Za-z_][A-Za-z0-9_]{0,95}) "
                      r"\(NID (0x[0-9a-f]{8})\) returned (0x[0-9a-f]{8});")
_NO_HANDLER = re.compile(r"^HLE: unimplemented nid (0x[0-9a-f]{8}) \(([A-Za-z_][A-Za-z0-9_.$-]{0,95})\) ")
_REJECT = re.compile(r"^INTERP_REJECT: target=0x[0-9a-f]{8} result=\S+ fault_pc=(0x[0-9a-f]{8}) ")
_TRANSLATION = re.compile(r"^sr_unimplemented: function (0x[0-9a-f]{8}): ([ -~]{1,120})$")
#: Where in the title the generator stopped. It differs per title, so it is no part of a gap's name.
_REASON_ADDRESS = re.compile(r"(?: at)? 0x[0-9A-Fa-f]{8}\b")
_ELIDED = re.compile(r"^\[\.\.\. \d+ bytes elided to keep the launch log bounded \.\.\.\]$")


class SurveyError(ValueError):
    """The survey cannot run or read what it was given."""


@dataclass
class Gap:
    kind: str
    name: str
    nid: str | None = None
    result: str | None = None
    guest_pc: str | None = None
    detail: str | None = None    # the generator's whole reason, which can hold a guest address
    frames: int = 0


def parse_gap(line: str) -> Gap | None:
    """The gap one line of runtime output names, or None."""
    line = line.strip()
    if match := _REFUSAL.match(line):
        return Gap(REFUSAL, match[1], nid=match[2], result=match[3])
    if match := _NO_HANDLER.match(line):
        return Gap(NO_HANDLER, f"nid {match[1]}" if match[2] == "unknown" else match[2], nid=match[1])
    if match := _TRANSLATION.match(line):
        return Gap(TRANSLATION, _REASON_ADDRESS.sub("", match[2]), guest_pc=match[1], detail=match[2])
    if match := nk_cli._RUNTIME_IMPORT_STOP.fullmatch(line):
        return Gap(UNMODELLED, match[1])
    if name := nk_cli._runtime_refusal(line):
        return Gap(BOUNDARY, name)
    return None


class RunReader:
    """One run's gaps in the order they came, each once, up to TAINT_LIMIT."""

    def __init__(self) -> None:
        self.gaps: list[Gap] = []
        self.frames = 0
        self.incomplete = False
        self.went_past = False    # a further gap came after the last one kept
        self._rejected_pc: str | None = None

    @property
    def full(self) -> bool:
        return len(self.gaps) >= TAINT_LIMIT

    def feed(self, line: str) -> None:
        line = line.strip()
        if nk_cli._HOST_PRESENT_SUBMITTED.fullmatch(line):
            if not self.full:
                self.frames += 1
        elif _ELIDED.fullmatch(line):
            self.incomplete = True
        elif match := _REJECT.match(line):
            # The runtime names the boundary on its next line, then ends the run. A dispatch miss
            # without this line is no gap: owned code went on in the interpreter.
            self._rejected_pc = match[1]
        elif gap := parse_gap(line):
            if gap.kind == BOUNDARY and self._rejected_pc:
                gap.kind, gap.guest_pc = DISPATCH, self._rejected_pc
            if any((seen.kind, seen.name) == (gap.kind, gap.name) for seen in self.gaps):
                return
            if self.full:
                self.went_past = True
                return
            gap.frames = self.frames
            self.gaps.append(gap)

    def finish(self, exit_code: int | None) -> str:
        """How the run ended: exit, named_stop, failed, timeout or taint_limit.

        ``exit_code`` is None for a run that did not end by itself.
        """
        last = self.gaps[-1].kind if self.gaps else None
        if last in STOP_KINDS:
            return "named_stop"
        # A run that a signal or a crash ended was not ended by the boundary it last named. A signal
        # is a negative code on POSIX, a crash one of 0x80000000 and more on Windows.
        if last == BOUNDARY and not self.went_past and exit_code is not None and 0 < exit_code < 0x80000000:
            return "named_stop"
        if self.full:
            return "taint_limit"
        if exit_code is None:
            return "timeout"
        return "exit" if exit_code == 0 else "failed"


def title_record(title: str, disc_id: str | None, reader: RunReader | None, ended: str,
                 imports: Iterable[dict[str, Any]] = ()) -> dict[str, Any]:
    """One title's survey record: what its import tables show, then what its run showed."""
    gaps = reader.gaps if reader else []
    rows = []
    for index, gap in enumerate(gaps):
        rows.append({
            "order": index + 1, "kind": gap.kind, "name": gap.name, "nid": gap.nid,
            "result": gap.result, "guest_pc": gap.guest_pc, "detail": gap.detail,
            "frames_before": gap.frames,
            "continued": not (ended == "named_stop" and index == len(gaps) - 1),
            "tainted": index > 0,
        })
    return {
        "title": title, "disc_id": disc_id, "ended": ended,
        "tainted": any(row["continued"] for row in rows),
        "frames": reader.frames if reader else 0,
        "log_incomplete": bool(reader and reader.incomplete),
        "imports_without_handler": sorted(imports, key=lambda row: (row["name"], row["library"] or "")),
        "gaps": rows,
    }


def evidence_record(record: dict[str, Any]) -> evidence_model.EvidenceRecord:
    """The run as the evidence model sees it. A tainted one never earns a claim any credit."""
    return evidence_model.EvidenceRecord(
        claim=f"survey run of {record['title']}"[:160].strip(),
        executed=record["ended"] not in ("not_run", "log_missing"), tainted=record["tainted"])


def survey(titles: list[dict[str, Any]]) -> dict[str, Any]:
    return {"format": SURVEY_FORMAT, "schema_version": SURVEY_SCHEMA_VERSION, "notice": NOTICE,
            "taint_limit": TAINT_LIMIT, "titles": titles}


def _whole_title(record: object) -> bool:
    """Whether this title's record holds what the table reads, each of its kind."""
    def rows(key: str, /, **fields: type) -> bool:
        found = record.get(key) if isinstance(record, dict) else None
        return isinstance(found, list) and all(
            isinstance(row, dict) and all(type(row.get(field)) is wanted for field, wanted in fields.items())
            for row in found)

    return (rows("imports_without_handler", name=str)
            and rows("gaps", kind=str, name=str, tainted=bool, frames_before=int))


def load_survey(path: Path) -> dict[str, Any]:
    try:
        payload = json.loads(path.read_text(encoding="utf-8"))
    except ValueError as error:
        raise SurveyError(f"{path.name}: damaged survey ({error}); run the survey again") from None
    if (not isinstance(payload, dict) or payload.get("format") != SURVEY_FORMAT
            or payload.get("schema_version") != SURVEY_SCHEMA_VERSION
            or not isinstance(payload.get("titles"), list)):
        raise SurveyError(f"{path.name}: not a library survey")
    for number, record in enumerate(payload["titles"], 1):
        if not _whole_title(record):
            raise SurveyError(f"{path.name}: damaged survey (title {number}); run the survey again")
    return payload


# -- what the import tables show -------------------------------------------------------------

def census_imports(images: Iterable[Path]) -> list[dict[str, Any]]:
    """The imports of these plain images that no HLE handler serves (import_stub_census.py)."""
    names = import_audit._corpus_nid_names()
    handled = import_stub_census.handled_nids()
    found: dict[tuple[str, str], dict[str, Any]] = {}
    for image in images:
        record = import_stub_census.census_image(
            str(image), import_stub_census.default_base(str(image)), label=image.name, handled=handled)
        if record["status"] != "ok":
            raise SurveyError(f"{image.name}: {record['refusal'] or record['detail']}")
        for row in record["trapped_imports"]:
            nid = row["nid"]
            name = "unreadable nid" if nid is None else names.get(nid) or f"nid 0x{nid:08x}"
            found[(row["library"], name)] = {"library": row["library"], "name": name}
    return list(found.values())


def _manifest_imports(rows: object) -> list[dict[str, Any]]:
    """library_build.py's "library:name" rows; a name it did not know is "?"."""
    result = []
    for row in rows if isinstance(rows, list) else []:
        library, _, name = str(row).partition(":")
        result.append({"library": library, "name": name if name not in ("", "?") else f"unnamed ({library})"})
    return result


# -- one run ---------------------------------------------------------------------------------

def _add_guest_pcs(gaps: list[Gap], flight: Path) -> None:
    """Fill in the guest PC the flight recorder kept for each refused or unknown import."""
    try:
        events = json.loads(flight.read_text(encoding="utf-8"))["events"]
        pcs: dict[int, int] = {}
        for event in events:
            if event.get("class") == "unsupported":
                pcs.setdefault(event["arg0"], event["arg3"])
    except (OSError, ValueError, KeyError, TypeError, AttributeError):
        return  # no usable bundle, as after a kill: the PC stays unknown
    for gap in gaps:
        if gap.guest_pc is None and gap.nid is not None and (pc := pcs.get(int(gap.nid, 16))):
            gap.guest_pc = f"0x{pc:08x}"


def _run_environment(flight: Path) -> dict[str, str]:
    """The caller's environment, headless, with nothing that writes into another run's record.

    A service list without the service class would switch the flight recorder off.
    """
    env = dict(os.environ)
    for name in ("SR_BOOT_EVENT_FILE", "SR_FLIGHT_TRIGGER", "SR_FLIGHT_SERVICE", "SR_QUIET"):
        env.pop(name, None)
    env.update({
        "SDL_VIDEO_DRIVER": "dummy", "SDL_VIDEODRIVER": "dummy",
        "SDL_AUDIO_DRIVER": "dummy", "SDL_AUDIODRIVER": "dummy",
        "SR_VIDEO": "offscreen", "SR_PRESENT_TRACE": "1",
        "SR_FLIGHT": "unsupported,fatal;4096", "SR_FLIGHT_OUTPUT": str(flight),
    })
    return env


def _read_run(process: subprocess.Popen[str], reader: RunReader, log: TextIO, end: Callable[[], None]) -> None:
    """Copy the run's output to its log, marking what follows the first gap; `end` the run at the limit."""
    assert process.stdout is not None
    log.write(LOG_STAMP + "\n")
    written = 0
    grace: threading.Timer | None = None
    try:
        while line := process.stdout.readline(LINE_MAX_CHARS):
            prefix = TAINT_PREFIX if reader.gaps else ""
            if written < LOG_MAX_CHARS:
                written += log.write(f"{prefix}{line.rstrip()}\n")
            reader.feed(line)
            # A stop is the runtime's own end, and a boundary may be: its line does not say, so the
            # run gets a moment to end by itself. Anything else at the limit is ended here.
            if not reader.full or reader.gaps[-1].kind in STOP_KINDS or process.poll() is not None:
                continue
            if reader.gaps[-1].kind != BOUNDARY or reader.went_past:
                end()
            elif grace is None:
                grace = threading.Timer(BOUNDARY_GRACE_SECONDS, end)
                grace.start()
    finally:
        if grace is not None:
            grace.cancel()


def run_title(command: list[str], out: Path, *, title: str, disc_id: str | None = None,
              imports: Iterable[dict[str, Any]] = (),
              timeout: float = DEFAULT_TIMEOUT_SECONDS) -> dict[str, Any]:
    """Run one built program to its end, its time limit or its last allowed gap."""
    # The program starts in `out`, so the paths it is given and is started by are made whole first.
    out = out.absolute()
    if os.path.dirname(command[0]):   # a bare name is looked up on PATH
        command = [str(Path(command[0]).absolute()), *command[1:]]
    out.mkdir(parents=True, exist_ok=True)
    flight = out / "library-survey-flight.json"
    flight.unlink(missing_ok=True)
    reader = RunReader()
    ended_here = threading.Event()
    with (out / RUN_LOG_NAME).open("w", encoding="utf-8", newline="\n") as log, subprocess.Popen(
            command, cwd=out, env=_run_environment(flight), stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, encoding="utf-8", errors="replace",
            start_new_session=os.name != "nt",
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)) as process:

        def end() -> None:
            ended_here.set()
            _terminate_process_tree(process, process_group=True)

        timer = threading.Timer(timeout, end)
        timer.start()
        try:
            _read_run(process, reader, log, end)
            exit_code = process.wait()
        except BaseException:
            _terminate_process_tree(process, process_group=True)
            raise
        finally:
            timer.cancel()
    ended = reader.finish(None if ended_here.is_set() else exit_code)
    _add_guest_pcs(reader.gaps, flight)
    return title_record(title, disc_id, reader, ended, imports)


# -- a library's launch logs -----------------------------------------------------------------

def collect(manifest: object) -> list[dict[str, Any]]:
    """One record per title of a library_build.py manifest that this run ended."""
    if not isinstance(manifest, dict) or manifest.get("format") != MANIFEST_FORMAT \
            or not isinstance(manifest.get("titles"), list):
        raise SurveyError("not a library-build manifest")
    records = []
    for row in manifest["titles"]:
        if row.get("outcome") in (None, "PENDING", "RUNNING", "DUPLICATE", "REPLACED"):
            continue
        title = str(row.get("title") or row.get("disc_id") or "unnamed title")
        imports = _manifest_imports(row.get("unsupported_imports"))
        launch = row.get("launch") or {}
        log = Path(str(row.get("work_dir"))) / nk_cli.BRINGUP_LAUNCH_LOG_NAME
        # A stale log of an earlier run says nothing about a title this run did not launch.
        if row["outcome"] != "BUILT" or launch.get("status") in (None, "NOT_RUN"):
            records.append(title_record(title, row.get("disc_id"), None, "not_run", imports))
            continue
        if not log.is_file():
            records.append(title_record(title, row.get("disc_id"), None, "log_missing", imports))
            continue
        reader = RunReader()
        with log.open(encoding="utf-8", errors="replace") as lines:
            for line in lines:
                reader.feed(line)
        code = None if launch.get("exit_classification") == "TIMED_OUT" else launch.get("process_exit_code")
        records.append(title_record(title, row.get("disc_id"), reader, reader.finish(code), imports))
    return records


# -- the ranked table ------------------------------------------------------------------------

def rank(surveys: Iterable[dict[str, Any]]) -> list[dict[str, Any]]:
    """The gaps of every title, those that most titles have first."""
    rows: dict[tuple[str, str], dict[str, Any]] = {}
    title_number = 0
    for payload in surveys:
        for record in payload["titles"]:
            title_number += 1
            seen = [(NO_HANDLER, row["name"], None) for row in record["imports_without_handler"]]
            seen += [(gap["kind"], gap["name"], gap) for gap in record["gaps"]]
            for kind, name, gap in seen:
                row = rows.setdefault((kind, name), {
                    "kind": kind, "name": name, "members": set(), "clean": 0, "tainted": 0,
                    "first_seen_frames": None})
                row["members"].add(title_number)
                if gap is None:
                    continue
                row["tainted" if gap["tainted"] else "clean"] += 1
                before = row["first_seen_frames"]
                row["first_seen_frames"] = (gap["frames_before"] if before is None
                                            else min(before, gap["frames_before"]))
    ranked = [{**row, "titles": len(row.pop("members"))} for row in rows.values()]
    ranked.sort(key=lambda row: (-row["titles"], -row["clean"], -row["tainted"], row["kind"], row["name"]))
    return ranked


def _status(row: dict[str, Any]) -> str:
    if row["clean"]:
        return "clean lead"
    return "TAINTED lead" if row["tainted"] else "import only, not reached"


def render(rows: list[dict[str, Any]], titles: int) -> str:
    """The table: gaps and counts, with no title, disc ID, path or address."""
    lines = [f"Library survey of {titles} title(s): {NOTICE}.", "",
             "| Titles | Gap | Kind | Reached clean | Reached tainted | Frames before it | Status |",
             "| ---: | --- | --- | ---: | ---: | ---: | --- |"]
    for row in rows:
        frames = "-" if row["first_seen_frames"] is None else row["first_seen_frames"]
        name = row["name"].replace("|", "\\|")
        lines.append(f"| {row['titles']} | {name} | {row['kind']} | {row['clean']} | "
                     f"{row['tainted']} | {frames} | {_status(row)} |")
    return "\n".join(lines) + "\n"


# -- command line ----------------------------------------------------------------------------

def _check_place(out: Path, root: Path = ROOT) -> None:
    if not (root / ".git").exists():
        raise SurveyError("this tool runs only from a Git checkout of the project, for its developers")
    if out.resolve().is_relative_to(root.resolve()):
        raise SurveyError("--out must be outside the repository: a survey names your own games")


def _write_survey(out: Path, records: list[dict[str, Any]]) -> None:
    out.mkdir(parents=True, exist_ok=True)
    path = out / SURVEY_NAME
    path.write_text(json.dumps(survey(records), indent=1, sort_keys=True, ensure_ascii=False) + "\n",
                    encoding="utf-8", newline="\n")
    print(render(rank([survey(records)]), len(records)), end="")


def _timeout(value: str) -> int:
    seconds = int(value)
    if not 1 <= seconds <= MAX_TIMEOUT_SECONDS:
        raise argparse.ArgumentTypeError(f"must be 1 to {MAX_TIMEOUT_SECONDS}")
    return seconds


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Survey the gaps a title's run shows (developers only).")
    commands = parser.add_subparsers(dest="mode", required=True)
    one = commands.add_parser("run", help="run one built program")
    one.add_argument("--out", type=Path, required=True, help="private folder outside the repository")
    one.add_argument("--title", required=True)
    one.add_argument("--disc-id")
    one.add_argument("--image", type=Path, action="append", default=[],
                     help="a plain executable or module whose imports to list (repeatable)")
    one.add_argument("--timeout", type=_timeout, default=DEFAULT_TIMEOUT_SECONDS)
    one.add_argument("command", nargs="+", help="the runtime command, after --; it runs in --out, so give its own file "
                          "arguments as whole paths")
    many = commands.add_parser("collect", help="read the launch logs of a library_build.py run")
    many.add_argument("--out", type=Path, required=True, help="private folder outside the repository")
    many.add_argument("manifest", type=Path)
    table = commands.add_parser("rank", help="print one table over surveys")
    table.add_argument("surveys", type=Path, nargs="+")
    args = parser.parse_args(argv)
    try:
        if args.mode == "rank":
            surveys = [load_survey(path) for path in args.surveys]
            print(render(rank(surveys), sum(len(item["titles"]) for item in surveys)), end="")
            return 0
        _check_place(args.out)
        if args.mode == "run":
            records = [run_title(args.command, args.out, title=args.title, disc_id=args.disc_id,
                                 imports=census_imports(args.image), timeout=args.timeout)]
        else:
            records = collect(json.loads(args.manifest.read_text(encoding="utf-8")))
        _write_survey(args.out, records)
    except (SurveyError, OSError, ValueError) as error:
        parser.exit(2, f"library_survey: {error}\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
