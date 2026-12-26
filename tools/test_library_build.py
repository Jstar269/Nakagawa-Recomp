# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""tools/library_build.py: a whole folder of discs into one data folder, never stopping on a title."""

from __future__ import annotations

import contextlib
import io
import json
import os
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import shutil
import sys
import tempfile
import threading
import time
import unittest
from unittest import mock

TOOLS = Path(__file__).resolve().parent
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

import library_build  # noqa: E402
from nk_core import decrypt_tool, disc_verify, git_isolation  # noqa: E402
from test_iso_parity import (
    build_plain_mips_elf, create_test_iso, create_test_iso_with_executables,
)  # noqa: E402

# A stand-in for `nk_cli.py bringup`: what it does depends on the disc file's name.
STUB_BRINGUP = r'''
import json, os, sys, time
from pathlib import Path
iso, data, work = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])
name = iso.stem


def log_line(text):
    # Stand-ins run side by side and share one log. An append on Windows is a seek to the end
    # and then a write, so two of them can land at one offset and one line is lost: each append
    # holds a lock on the log.
    fd = os.open(log, os.O_WRONLY | os.O_CREAT | os.O_APPEND | getattr(os, "O_BINARY", 0))
    try:
        if os.name == "nt":
            import msvcrt
            os.lseek(fd, 0, os.SEEK_SET)
            msvcrt.locking(fd, msvcrt.LK_LOCK, 1)
            try:
                os.write(fd, (text + "\n").encode("utf-8"))
            finally:
                os.lseek(fd, 0, os.SEEK_SET)
                msvcrt.locking(fd, msvcrt.LK_UNLCK, 1)
        else:
            import fcntl
            fcntl.flock(fd, fcntl.LOCK_EX)
            os.write(fd, (text + "\n").encode("utf-8"))
    finally:
        os.close(fd)


stages = {s: {"status": "NOT_RUN", "duration_ms": 0} for s in
          ("inspect", "prepare_import", "analyze", "codegen", "compile", "build_package", "launch")}
report = {"reached_stage": "inspect", "stages": stages, "failure_class": "NONE",
          "unsupported_imports": [], "runtime_imports": [], "counts": {
              "functions": 1, "instructions": 1, "modules": 2, "encrypted_modules": 1,
              "unsupported_opcodes": {}},
          "exit_classification": "NOT_RUN", "runtime_output_kind": "NOT_RUN",
          "process_exit_code": None, "presentation": {"status": "NOT_RUN", "frame_submissions": 0}}
log = work.parent / "calls.log"
log_line(name)
if name.startswith("slow"):
    progress = {"schema_version": 1, "stages": {"compile": {
        "status": "RUNNING", "started_at_unix_ms": 1, "finished_at_unix_ms": None,
        "duration_ms": 0}}}
    (work / "bringup-progress.json").write_text(json.dumps(progress), encoding="utf-8")
    time.sleep(60)
if name.startswith("busy"):
    # Two bring-ups of one disc ID at once would share its folders: say so in the log.
    marker = work.parent / ("running-" + name)
    try:
        marker.touch(exist_ok=False)
    except FileExistsError:
        log_line("OVERLAP")
    else:
        marker.unlink()
if name.startswith("crash"):
    sys.exit(3)
for stage in ("inspect", "prepare_import", "analyze", "codegen"):
    stages[stage]["status"] = "PASS"
if name.startswith("fail"):
    stages["compile"]["status"] = "FAIL"
    report.update(reached_stage="compile", failure_class="COMPILE_FAILED")
else:
    for stage in ("compile", "build_package", "launch"):
        stages[stage]["status"] = "PASS"
    report.update(reached_stage="launch", failure_class="NONE",
                  unsupported_imports=[{"library": "sceUsb", "nid_name": "sceUsbDeactivate"}],
                  exit_classification="EXITED_NONZERO", runtime_output_kind="UNIMPLEMENTED_IMPORT",
                  process_exit_code=7, presentation={"status": "NO_FRAME_SUBMISSIONS",
                                                     "frame_submissions": 0})
    package = data / "packages" / name.split("-")[1].upper()
    package.mkdir(parents=True, exist_ok=True)
    (package / "package.json").write_bytes(b"x" * 2048)
(work / "bringup.json").write_text(json.dumps(report), encoding="utf-8")
'''


class LibraryBuildTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="library-build-test-")
        self.root = Path(self._tmp.name)
        self.discs = self.root / "discs"
        self.data = self.root / "data"
        self.work = self.root / "work"
        self.reports = self.root / "reports"
        self.discs.mkdir()
        self.stub = self.root / "stub_bringup.py"
        self.stub.write_text(STUB_BRINGUP, encoding="utf-8")
        self.logs: list[str] = []

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def disc(self, relative: str, disc_id: str) -> Path:
        """A disc image named for the stub's behaviour, with its disc ID in PARAM.SFO."""
        path = self.discs / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        create_test_iso(path, disc_id=disc_id, title=f"Title {disc_id}")
        return path

    def command(self, iso: Path, data: Path, work: Path, _launch: int) -> list[str]:
        return [sys.executable, str(self.stub), str(iso), str(data), str(work)]

    def build(self, **overrides) -> library_build.LibraryBuild:
        options = dict(jobs=2, priority="normal", title_timeout_seconds=30,
                       launch_timeout_seconds=5, command=self.command, log=self.logs.append,
                       pause_poll_seconds=0.05)
        options.update(overrides)
        return library_build.LibraryBuild(self.discs, self.data, self.work, [self.reports],
                                          **options)

    def manifest(self, folder: Path | None = None) -> dict:
        loaded: dict = json.loads(((folder or self.reports) / "library-build.json").read_text(
            encoding="utf-8"))
        return loaded

    def by_source(self, manifest: dict) -> dict[str, dict]:
        return {record["source"]: record for record in manifest["titles"]}

    def calls(self) -> list[str]:
        log = self.work / "calls.log"
        return log.read_text(encoding="utf-8").split() if log.is_file() else []

    def test_every_disc_gets_a_record_and_one_failure_never_stops_the_batch(self) -> None:
        self.disc("ok-test70001.iso", "TEST70001")
        self.disc("A folder/fail-test70002.iso", "TEST70002")
        self.disc("crash-test70003.iso", "TEST70003")
        self.disc("ok-test70004.iso", "TEST70004")
        (self.discs / "ok-test70001.png").write_bytes(b"art")
        (self.discs / "A folder" / "DATA.EDAT").write_bytes(b"licence")
        (self.discs / "notes").write_bytes(b"")
        result = self.build().run()

        self.assertEqual(result["counts"], {"BUILD_FAILED": 1, "BUILT": 2, "NO_REPORT": 1})
        self.assertEqual(result["skipped_files"], {"(none)": 1, ".edat": 1, ".png": 1})
        records = self.by_source(result)
        built = records["ok-test70001.iso"]
        self.assertEqual((built["disc_id"], built["title"]), ("TEST70001", "Title TEST70001"))
        self.assertEqual(built["package_bytes"], 2048)
        self.assertEqual(built["unsupported_imports"], ["sceUsb:sceUsbDeactivate"])
        self.assertEqual(built["decrypt"], {"status": "PASS", "modules": 2, "encrypted_modules": 1})
        self.assertEqual(built["launch"]["exit_classification"], "EXITED_NONZERO")
        self.assertEqual(built["launch"]["runtime_output_kind"], "UNIMPLEMENTED_IMPORT")
        failed = records["A folder/fail-test70002.iso"]
        self.assertEqual((failed["outcome"], failed["failed_stage"], failed["failure_class"]),
                         ("BUILD_FAILED", "compile", "COMPILE_FAILED"))
        self.assertIsNone(failed["package_bytes"])
        self.assertEqual(records["crash-test70003.iso"]["exit_code"], 3)
        # The same record in the data folder, and a readable summary beside it.
        self.assertEqual(self.manifest(self.data)["counts"], result["counts"])
        markdown = (self.reports / "library-build.md").read_text(encoding="utf-8")
        self.assertIn("| BUILT | 2 |", markdown)
        self.assertIn("| compile | COMPILE_FAILED | 1 |", markdown)
        self.assertIn("`sceUsb:sceUsbDeactivate`", markdown)

    def test_summarize_report_treats_null_import_lists_as_empty(self) -> None:
        report = {
            "stages": {
                "prepare_import": {"status": "PASS"},
                "build_package": {"status": "PASS"},
                "launch": {"status": "PASS"},
            },
            "unsupported_imports": None,
            "runtime_imports": None,
            "counts": {},
            "presentation": {},
        }

        summary = library_build.summarize_report(report)

        self.assertEqual(summary["unsupported_imports"], [])
        self.assertEqual(summary["launch"]["runtime_imports"], [])

    def test_summarize_report_keeps_runtime_import_rows_structured_and_ordered(self) -> None:
        first = {"library": "sceZulu", "nid_name": "sceStop", "nid": 1}
        second = {"library": "sceAlpha", "nid_name": "sceOther", "nid": 2}
        report = {
            "stages": {"build_package": {"status": "PASS"}, "launch": {"status": "FAIL"}},
            "failure_class": "UNSUPPORTED_IMPORT",
            "runtime_imports": [first, second, first],
        }

        summary = library_build.summarize_report(report)

        self.assertEqual(summary["launch"]["runtime_imports"], [first, second])

    def test_post_bringup_package_measurement_error_is_recorded(self) -> None:
        self.disc("ok-test70090.iso", "TEST70090")
        with mock.patch.object(
            library_build, "_directory_bytes",
            side_effect=PermissionError("synthetic package walk failure"),
        ):
            result = self.build(jobs=1).run()

        record = self.by_source(result)["ok-test70090.iso"]
        self.assertEqual(record["outcome"], "NO_REPORT")
        self.assertIn("PermissionError", record["error"])

    def test_only_builds_the_named_discs_and_keeps_every_other_record(self) -> None:
        self.disc("ok-test70011.iso", "TEST70011")
        self.disc("Sub/ok-test70012.iso", "TEST70012")
        self.disc("ok-test70013.iso", "TEST70013")
        self.build(only=frozenset({"ok-test70011.iso"})).run()
        self.assertEqual(self.calls(), ["ok-test70011"])
        self.assertEqual(set(self.by_source(self.manifest())), {"ok-test70011.iso"})
        # A later --only run of another disc rebuilds nothing else and drops no record. The
        # name matches the folder in any case on Windows; on POSIX it keeps the folder's case.
        named = "sub/ok-test70012.iso" if os.name == "nt" else "Sub/ok-test70012.iso"
        result = self.build(only=frozenset({named}), retry_failed=True).run()
        self.assertEqual(self.calls(), ["ok-test70011", "ok-test70012"])
        self.assertEqual({source: record["outcome"] for source, record in self.by_source(result).items()},
                         {"ok-test70011.iso": "BUILT", "Sub/ok-test70012.iso": "BUILT"})

    def test_only_refuses_a_name_that_matches_no_disc(self) -> None:
        self.disc("ok-test70014.iso", "TEST70014")
        with self.assertRaises(library_build.OnlyListError):
            self.build(only=frozenset({"ok-test70014.iso", "no-such-disc.iso"})).run()
        self.assertEqual(self.calls(), [])

    def test_an_only_list_accepts_windows_separators_and_any_case(self) -> None:
        listing = self.root / "only.txt"
        windows_path = "\\".join(["Sub", "OK-Test70015.iso"])
        listing.write_text(windows_path + "\r\n\n  ok-test70016.iso  \n", encoding="utf-8")
        # Any case matches on Windows only; POSIX keeps the case (its own test below) but
        # still takes either slash and skips blank lines and surrounding spaces.
        expected = {
            "nt": frozenset({"sub/ok-test70015.iso", "ok-test70016.iso"}),
            "posix": frozenset({"Sub/OK-Test70015.iso", "ok-test70016.iso"}),
        }
        for platform, keys in expected.items():
            with self.subTest(os_name=platform):
                with mock.patch.object(library_build.os, "name", platform):
                    only = library_build.read_only_list(listing)
                self.assertEqual(only, keys)

    def test_posix_source_keys_and_only_lists_preserve_case_distinctions(self) -> None:
        root = self.root / "case-sensitive"
        first = root / "Games" / "foo.iso"
        second = root / "games" / "foo.iso"
        listing = self.root / "only-case-sensitive.txt"
        separator = chr(92)
        listing.write_text(
            f"Games{separator}foo.iso\ngames{separator}foo.iso\n", encoding="utf-8"
        )

        with mock.patch.object(library_build.os, "name", "posix"):
            first_key = library_build._source_key(first, root)
            second_key = library_build._source_key(second, root)
            only_keys = library_build.read_only_list(listing)

        self.assertEqual(first_key, "Games/foo.iso")
        self.assertEqual(second_key, "games/foo.iso")
        self.assertEqual(only_keys, frozenset({"Games/foo.iso", "games/foo.iso"}))

    def test_a_disc_id_seen_before_is_a_duplicate_and_builds_once(self) -> None:
        self.disc("a/ok-test70010.iso", "TEST70010")
        self.disc("b/ok-test70010.iso", "TEST70010")
        result = self.build().run()
        records = self.by_source(result)
        self.assertEqual(records["a/ok-test70010.iso"]["outcome"], "BUILT")
        self.assertEqual(records["b/ok-test70010.iso"]["outcome"], "DUPLICATE")
        self.assertEqual(records["b/ok-test70010.iso"]["duplicate_of"], "a/ok-test70010.iso")
        self.assertEqual(self.calls(), ["ok-test70010"])

    def test_a_modified_image_with_a_retail_disc_id_builds_as_its_own_disc(self) -> None:
        # A fan translation keeps its retail disc's ID; its contents (here, its title) differ.
        self.disc("a/ok-test70011.iso", "TEST70011")
        translated = self.discs / "b" / "ok-test70011.iso"
        translated.parent.mkdir(parents=True)
        create_test_iso(translated, disc_id="TEST70011", title="Title TEST70011 [T-En]")
        result = self.build().run()
        records = self.by_source(result)
        first = records["a/ok-test70011.iso"]
        latest = records["b/ok-test70011.iso"]
        self.assertEqual(first["outcome"], "REPLACED")
        self.assertEqual(first["replaced_by"], latest["source"])
        self.assertIsNone(first["package_bytes"])
        self.assertEqual(latest["outcome"], "BUILT")
        self.assertIsNotNone(latest["package_bytes"])
        self.assertEqual(sorted(self.calls()), ["ok-test70011", "ok-test70011"])
        hashes = {records[key]["verification"]["sha1"] for key in records}
        self.assertEqual(len(hashes), 2)
        # Without a datafile nothing is classified.
        self.assertEqual(result["verification_counts"], {"NOT_CHECKED": 2})

    def test_images_sharing_a_disc_id_never_build_at_once(self) -> None:
        self.disc("a/busy-test70016.iso", "TEST70016")
        translated = self.discs / "b" / "busy-test70016.iso"
        translated.parent.mkdir(parents=True)
        create_test_iso(translated, disc_id="TEST70016", title="Title TEST70016 [T-En]")
        self.disc("c/ok-test70017.iso", "TEST70017")
        import queue
        import threading
        from concurrent.futures import ThreadPoolExecutor

        started: queue.Queue[str] = queue.Queue()
        release_first_command = threading.Event()

        def synchronized_command(iso: Path, data: Path, work: Path,
                                 launch_timeout: int) -> list[str]:
            source = iso.relative_to(self.discs).as_posix()
            started.put(source)
            if source == "a/busy-test70016.iso" and not release_first_command.wait(timeout=10):
                raise TimeoutError("test did not release the first bring-up")
            return self.command(iso, data, work, launch_timeout)

        build = self.build(jobs=2, command=synchronized_command)
        # Every disc ID whose build_one is still running, and each source that began while
        # another build of its disc ID was still running: an overlap at any point of the run,
        # with no window that depends on how long a bring-up takes.
        in_flight: set[str | None] = set()
        overlapped: list[str] = []
        in_flight_lock = threading.Lock()
        product_build_one = build.build_one

        def tracked_build_one(record: dict) -> None:
            with in_flight_lock:
                if record.get("disc_id") in in_flight:
                    overlapped.append(record["source"])
                in_flight.add(record.get("disc_id"))
            try:
                product_build_one(record)
            finally:
                with in_flight_lock:
                    in_flight.discard(record.get("disc_id"))

        build.build_one = tracked_build_one  # type: ignore[method-assign]
        with ThreadPoolExecutor(max_workers=1) as executor:
            future = executor.submit(build.run)
            try:
                first_two = [started.get(timeout=10) for _ in range(2)]
                self.assertCountEqual(first_two, [
                    "a/busy-test70016.iso", "c/ok-test70017.iso",
                ], "a same-ID image must wait while the first build is still in flight")
            finally:
                release_first_command.set()
            result = future.result(timeout=60)
        records = self.by_source(result)
        self.assertEqual(records["a/busy-test70016.iso"]["outcome"], "REPLACED")
        self.assertEqual(records["a/busy-test70016.iso"]["replaced_by"],
                         "b/busy-test70016.iso")
        self.assertEqual(records["b/busy-test70016.iso"]["outcome"], "BUILT")
        self.assertEqual(records["c/ok-test70017.iso"]["outcome"], "BUILT")
        # No overlap was logged: the second image started only after the first one ended.
        self.assertEqual(sorted(self.calls()), ["busy-test70016", "busy-test70016", "ok-test70017"])
        self.assertEqual(overlapped, [], "a same-ID build began while another was still running")

    def test_two_discs_that_could_not_be_hashed_still_build_sequentially(self) -> None:
        self.disc("a/ok-test70015.iso", "TEST70015")
        self.disc("b/ok-test70015.iso", "TEST70015")

        def unreadable(_path: Path) -> disc_verify.DiscDigest:
            raise disc_verify.DiscVerifyError("unreadable", boundary_code="DISC_IMAGE_READ_FAILED")

        result = self.build(hash_disc=unreadable).run()
        records = self.by_source(result)
        self.assertEqual(records["a/ok-test70015.iso"]["outcome"], "REPLACED")
        self.assertEqual(records["a/ok-test70015.iso"]["replaced_by"], "b/ok-test70015.iso")
        self.assertEqual(records["b/ok-test70015.iso"]["outcome"], "BUILT")
        self.assertEqual(records["a/ok-test70015.iso"]["verification"],
                         {"error": "DISC_IMAGE_READ_FAILED"})

    def _redump_list(self, *images: Path) -> disc_verify.RedumpDat:
        rows = "".join(
            f'<game name="Disc {index}"><rom name="Disc {index}.iso" size="{digest.size_bytes}" '
            f'crc="{digest.crc32}" sha1="{digest.sha1}"/></game>'
            for index, digest in enumerate(disc_verify.hash_image(path) for path in images))
        return disc_verify.parse_dat_text(
            f"<datafile><header><name>Synthetic</name><version>1</version></header>{rows}"
            "</datafile>")

    def test_a_redump_list_gives_every_disc_its_tier_without_building(self) -> None:
        retail = self.disc("retail/ok-test70012.iso", "TEST70012")
        translated = self.discs / "translated" / "ok-test70012.iso"
        translated.parent.mkdir(parents=True)
        create_test_iso(translated, disc_id="TEST70012", title="Title TEST70012 [T-En]")
        self.disc("other/ok-test70013.iso", "TEST70013")
        hashed: list[Path] = []

        def hash_disc(path: Path) -> disc_verify.DiscDigest:
            hashed.append(path)
            return disc_verify.hash_image(path)

        dat = self._redump_list(retail)
        result = self.build(dat=dat, verify_only=True, hash_disc=hash_disc).run()
        self.assertEqual(self.calls(), [])  # nothing built
        tiers = {key: record["verification"]["tier"]
                 for key, record in self.by_source(result).items()}
        self.assertEqual(tiers, {"retail/ok-test70012.iso": "VERIFIED_RETAIL",
                                 "translated/ok-test70012.iso": "MODIFIED",
                                 "other/ok-test70013.iso": "UNKNOWN"})
        self.assertEqual(self.by_source(result)["retail/ok-test70012.iso"]["verification"]
                         ["redump_name"], "Disc 0.iso")
        self.assertEqual(result["verification_counts"],
                         {"MODIFIED": 1, "UNKNOWN": 1, "VERIFIED_RETAIL": 1})
        self.assertEqual({key: result["datafile"][key]
                          for key in ("name", "version", "discs", "serials")},
                         {"name": "Synthetic", "version": "1", "discs": 1, "serials": 0})
        markdown = (self.reports / "library-build.md").read_text(encoding="utf-8")
        self.assertIn("## Disc verification", markdown)
        # The report prints the labels docs/COMPATIBILITY.md explains, never the stored name (#5549).
        self.assertIn("| Verified retail | 1 |\n| Unlisted copy | 1 |\n| Unknown | 1 |\n| Not checked | 0 |",
                      markdown)
        self.assertRegex(markdown, r"(?m)^\| TEST70012 \| .*T-En.* \| Unlisted copy \|$")
        self.assertNotIn("MODIFIED", markdown)
        self.assertEqual(len(hashed), 3)
        # A second run reuses the hashes of the unchanged files.
        self.build(dat=dat, verify_only=True, hash_disc=hash_disc).run()
        self.assertEqual(len(hashed), 3)

    def test_the_manifest_records_the_settings_each_title_was_built_with(self) -> None:
        self.disc("ok-test70014.iso", "TEST70014")
        commit = "0123456789abcdef0123456789abcdef01234567"
        result = self.build(commit=commit).run()
        self.assertEqual(result["settings"]["title_timeout_seconds"], 30)
        self.assertEqual(result["settings"]["source_commit"], commit)
        record = self.by_source(result)["ok-test70014.iso"]
        self.assertEqual(record["run_settings"], {"title_timeout_seconds": 30,
                                                  "launch_timeout_seconds": 5,
                                                  "source_commit": commit,
                                                  "decrypt": False})

    @unittest.skipUnless(shutil.which("git"), "needs git")
    def test_a_tree_that_differs_from_its_commit_records_no_commit(self) -> None:
        repo = self.root / "repo"
        repo.mkdir()

        def git(*args: str) -> None:
            git_isolation.run_git(args, repo, check=True, capture_output=True)

        with mock.patch.dict(os.environ, {"GIT_DIR": str(self.root / "nonexistent.git")}):
            git("init", "-q")
            (repo / "tracked.txt").write_text("one\n", encoding="utf-8")
            git("add", "tracked.txt")
            git("commit", "-q", "-m", "synthetic")
        commit = library_build.source_commit(repo)
        self.assertRegex(commit or "", r"^[0-9a-f]{40}$")
        # An untracked file is not the build's source; a changed tracked one is.
        (repo / "notes.txt").write_text("private\n", encoding="utf-8")
        self.assertEqual(library_build.source_commit(repo), commit)
        (repo / "tracked.txt").write_text("two\n", encoding="utf-8")
        self.assertIsNone(library_build.source_commit(repo))

    def test_a_stopped_run_resumes_and_redoes_only_what_did_not_end(self) -> None:
        self.disc("ok-test70020.iso", "TEST70020")
        self.disc("fail-test70021.iso", "TEST70021")
        self.disc("ok-test70022.iso", "TEST70022")
        self.build(jobs=1).run()
        self.assertEqual(len(self.calls()), 3)

        # A run cut off mid-title left it RUNNING; a resume redoes that one only.
        manifest = self.manifest()
        for record in manifest["titles"]:
            if record["source"] == "ok-test70022.iso":
                record["outcome"] = "RUNNING"
        (self.reports / "library-build.json").write_text(json.dumps(manifest), encoding="utf-8")
        (self.data / "library-build.json").unlink()
        self.build(jobs=1).run()
        self.assertEqual(self.calls()[3:], ["ok-test70022"])

        # A changed disc builds again; --retry-failed builds the failure again too.
        disc = self.discs / "ok-test70020.iso"
        disc.write_bytes(disc.read_bytes() + b"\0" * 2048)
        self.build(jobs=1, retry_failed=True).run()
        self.assertEqual(sorted(self.calls()[4:]), ["fail-test70021", "ok-test70020"])
        self.assertEqual(self.manifest()["counts"], {"BUILD_FAILED": 1, "BUILT": 2})

    def test_retry_failed_limit_preserves_unselected_failure_outcomes(self) -> None:
        for index in range(3):
            self.disc(f"fail-test7008{index}.iso", f"TEST7008{index}")
        self.build(jobs=1).run()
        self.work.mkdir(parents=True, exist_ok=True)
        (self.work / "STOP").write_text("", encoding="utf-8")

        result = self.build(jobs=1, retry_failed=True, limit=1).run()

        records = self.by_source(result)
        selected = sorted(records)[0]
        self.assertEqual(records[selected]["outcome"], "PENDING")
        self.assertEqual(
            {source: record["outcome"] for source, record in records.items() if source != selected},
            {source: "BUILD_FAILED" for source in records if source != selected},
        )

    def test_a_title_over_its_time_budget_is_stopped_and_recorded(self) -> None:
        self.disc("slow-test70030.iso", "TEST70030")
        self.disc("ok-test70031.iso", "TEST70031")
        started = time.monotonic()
        result = self.build(title_timeout_seconds=3).run()
        self.assertLess(time.monotonic() - started, 50)
        records = self.by_source(result)
        slow = records["slow-test70030.iso"]
        self.assertEqual((slow["outcome"], slow["failed_stage"], slow["failure_class"]),
                         ("TIMED_OUT", "compile", "TITLE_TIME_BUDGET"))
        self.assertEqual(records["ok-test70031.iso"]["outcome"], "BUILT")

    def test_posix_title_bringup_starts_in_a_process_session(self) -> None:
        self.disc("ok-test70032.iso", "TEST70032")
        process = mock.Mock()
        process.pid = 70032
        process.wait.return_value = 0

        with (
            mock.patch.object(library_build.os, "name", "posix"),
            mock.patch.object(library_build.subprocess, "Popen", return_value=process) as popen,
        ):
            self.build(jobs=1).run()

        self.assertIs(popen.call_args.kwargs.get("start_new_session"), True)

    def test_posix_priority_is_applied_after_spawn_without_preexec(self) -> None:
        self.disc("ok-test70033.iso", "TEST70033")
        process = mock.Mock()
        process.pid = 70033
        process.wait.return_value = 0

        with (
            mock.patch.object(library_build.os, "name", "posix"),
            mock.patch.object(library_build.os, "PRIO_PROCESS", 0, create=True),
            mock.patch.object(library_build.os, "getpriority", return_value=0, create=True) as getpriority,
            mock.patch.object(library_build.os, "setpriority", create=True) as setpriority,
            mock.patch.object(library_build.subprocess, "Popen", return_value=process) as popen,
        ):
            self.build(jobs=1, priority="below").run()

        self.assertIsNone(popen.call_args.kwargs.get("preexec_fn"))
        getpriority.assert_called_once_with(0, process.pid)
        setpriority.assert_called_once_with(0, process.pid, 10)

    def test_stop_ends_the_run_and_pause_holds_new_titles(self) -> None:
        for index in range(3):
            self.disc(f"ok-test7004{index}.iso", f"TEST7004{index}")
        self.work.mkdir()
        (self.work / "STOP").write_text("", encoding="utf-8")
        result = self.build(jobs=1).run()
        self.assertEqual(self.calls(), [])
        self.assertEqual(result["counts"], {"PENDING": 3})

        (self.work / "STOP").unlink()
        (self.work / "PAUSE").write_text("", encoding="utf-8")
        build = self.build(jobs=1)
        finished = []
        import threading
        entered_pause = threading.Event()
        orig_wait = build._wait_while_paused

        def tracked_wait() -> bool:
            entered_pause.set()
            return bool(orig_wait())

        build._wait_while_paused = tracked_wait  # type: ignore[method-assign]
        paused_sleeping = threading.Event()
        release_pause_poll = threading.Event()
        real_sleep = time.sleep

        def controlled_pause_sleep(seconds: float) -> None:
            # The patch reaches every time.sleep in the process (subprocess's POSIX wait loop
            # included): once released, a sleep is a real sleep again instead of a busy loop.
            if release_pause_poll.is_set():
                real_sleep(seconds)
                return
            paused_sleeping.set()
            if not release_pause_poll.wait(timeout=10):
                raise TimeoutError("test did not release the paused build")

        runner = threading.Thread(target=lambda: finished.append(build.run()), daemon=True)
        with mock.patch.object(library_build.time, "sleep", controlled_pause_sleep):
            runner.start()
            self.assertTrue(entered_pause.wait(timeout=10), "runner did not reach PAUSE check")
            self.assertTrue(paused_sleeping.wait(timeout=10), "runner did not wait on PAUSE")
            self.assertEqual(self.calls(), [], "nothing starts while PAUSE is there")
            (self.work / "PAUSE").unlink()
            release_pause_poll.set()
            runner.join(timeout=60)
        self.assertFalse(runner.is_alive())
        self.assertEqual(finished[0]["counts"], {"BUILT": 3})

    def test_a_failed_disc_identification_is_retried_for_an_unchanged_image(self) -> None:
        self.disc("ok-test70080.iso", "TEST70080")

        def fail_identification(_path: Path) -> dict:
            raise PermissionError("synthetic transient read failure")

        self.build(identify_disc=fail_identification, verify_only=True).run()
        identify_again = mock.Mock(return_value={
            "disc_id": "TEST70080",
            "title": "Title TEST70080",
            "disc_version": None,
        })
        result = self.build(identify_disc=identify_again, verify_only=True).run()

        identify_again.assert_called_once()
        record = self.by_source(result)["ok-test70080.iso"]
        self.assertEqual(record["disc_id"], "TEST70080")
        self.assertIsNone(record["identify_error"])
        self.assertEqual(record["outcome"], "PENDING")

    def test_the_disc_check_decrypts_before_the_bringup_and_never_stops_it(self) -> None:
        self.disc("ok-test70050.iso", "TEST70050")
        self.disc("ok-test70051.iso", "TEST70051")
        order: list[str] = []

        def decrypt(iso: Path, data: Path, disc_id: str) -> list[dict]:
            order.append(disc_id)
            self.assertEqual(data, self.data.resolve())
            if disc_id == "TEST70051":
                raise RuntimeError("synthetic engine failure")
            return [{"member": "PSP_GAME/SYSDIR/EBOOT.BIN", "name": "EBOOT.elf", "status": 0,
                     "message": ""},
                    {"member": "PSP_GAME/USRDIR/A.PRX", "name": "A.PRX", "status": 1,
                     "message": "refused"}]

        result = self.build(jobs=1, decrypt=decrypt).run()
        self.assertEqual(order, ["TEST70050", "TEST70051"])
        self.assertEqual(self.calls(), ["ok-test70050", "ok-test70051"],
                         "every bring-up runs after its disc check, even a failed one")
        records = self.by_source(result)
        self.assertEqual(records["ok-test70050.iso"]["decrypt_step"],
                         {"files": 2, "failed": ["A.PRX"], "first_failure": "refused",
                          "first_failure_code": "IO_FAILURE"})
        self.assertIn("synthetic engine failure",
                      records["ok-test70051.iso"]["decrypt_step"]["first_failure"])
        self.assertEqual(records["ok-test70051.iso"]["decrypt_step"]["first_failure_code"],
                         "INTERNAL_ERROR")
        self.assertEqual(result["counts"], {"BUILT": 2})

    def test_disc_decryptor_builds_its_tool_once_under_concurrent_first_calls(self) -> None:
        decryptor = library_build.DiscDecryption()
        rendezvous = threading.Barrier(2)
        count_lock = threading.Lock()
        build_calls = 0

        def find_or_build_tool(_root: Path, user_data_root: Path) -> Path:
            nonlocal build_calls
            self.assertEqual(user_data_root, self.data)
            with count_lock:
                build_calls += 1
            try:
                rendezvous.wait(timeout=1)
            except threading.BrokenBarrierError:
                pass
            return self.root / "synthetic-decrypt-tool"

        with (
            mock.patch.object(library_build.decrypt_tool, "find_or_build_tool",
                              side_effect=find_or_build_tool),
            mock.patch.object(library_build.decrypt_tool, "decrypt_disc", return_value=[]),
            ThreadPoolExecutor(max_workers=2) as pool,
        ):
            futures = [
                pool.submit(decryptor, self.discs / f"synthetic-{index}.iso",
                            self.data, f"TEST{index:04d}")
                for index in range(2)
            ]
            for future in futures:
                future.result(timeout=5)

        self.assertEqual(build_calls, 1)

    def test_decrypt_disc_writes_the_executable_where_the_player_reads_it(self) -> None:
        encrypted = self.discs / "encrypted.iso"
        create_test_iso_with_executables(encrypted, b"~PSP" + b"\0" * 60, disc_id="TEST70060")
        plain = self.discs / "plain.iso"
        create_test_iso_with_executables(plain, b"\x7fELF" + b"\0" * 60, disc_id="TEST70061")
        seen: list[bytes] = []
        decrypted_elf = build_plain_mips_elf()

        def runner(source: Path, destination: Path) -> tuple[int, str]:
            seen.append(source.read_bytes()[:4])
            destination.write_bytes(decrypted_elf)
            return 0, "ok"

        rows = decrypt_tool.decrypt_disc(encrypted, self.data, "test70060", runner=runner)
        target = self.data / "titles" / "TEST70060" / "decrypted" / "EBOOT.elf"
        self.assertEqual([(row["member"], row["name"], row["status"], row["code"])
                          for row in rows],
                         [("PSP_GAME/SYSDIR/EBOOT.BIN", "EBOOT.elf", 0, None)])
        self.assertEqual(seen, [b"~PSP"])
        self.assertEqual(target.read_bytes(), decrypted_elf)
        again = decrypt_tool.decrypt_disc(encrypted, self.data, "TEST70060", runner=runner)
        self.assertEqual(len(seen), 1, "a decrypted copy already there is kept")
        self.assertEqual(again[0]["message"], "kept the decrypted copy already there")
        # A kept copy is told apart from a file decrypted now (#5127 review).
        self.assertIs(again[0].get("kept"), True)
        self.assertNotIn("kept", rows[0])
        self.assertEqual(decrypt_tool.decrypt_disc(plain, self.data, "TEST70061", runner=runner),
                         [], "a plain executable needs nothing")

        # A module set the intake refuses keeps its boundary; the executable is still decrypted.
        from nk_core import iso_inspect
        refused = iso_inspect.IsoInspectionError("DUPLICATE_DISC_MODULE_BASENAME: synthetic")
        target.unlink()
        with mock.patch.object(iso_inspect, "list_disc_module_candidates", side_effect=refused):
            rows = decrypt_tool.decrypt_disc(encrypted, self.data, "TEST70060", runner=runner)
        self.assertEqual([(row["name"], row["status"], row["code"]) for row in rows],
                         [("(guest modules)", -1, "GUEST_MODULE_DISCOVERY_FAILED"),
                          ("EBOOT.elf", 0, None)])
        self.assertIn("DUPLICATE_DISC_MODULE_BASENAME", rows[0]["message"])
        self.assertTrue(target.is_file())

    def test_decrypt_disc_builds_the_tool_only_when_a_file_needs_it(self) -> None:
        """The command line runs the disc check on every route (#5127), so a plain disc, or one
        whose decrypted copy is already there, must not need the tool or a compiler."""
        plain = self.discs / "plain-lazy.iso"
        create_test_iso_with_executables(plain, b"\x7fELF" + b"\0" * 60, disc_id="TEST70065")
        encrypted = self.discs / "encrypted-lazy.iso"
        create_test_iso_with_executables(encrypted, b"~PSP" + b"\0" * 60, disc_id="TEST70066")
        target = self.data / "titles" / "TEST70066" / "decrypted" / "EBOOT.elf"
        target.parent.mkdir(parents=True)
        target.write_bytes(build_plain_mips_elf())
        calls: list[str] = []

        def no_tool() -> Path:
            calls.append("built")
            raise RuntimeError("no C compiler found")

        self.assertEqual(decrypt_tool.decrypt_disc(plain, self.data, "TEST70065", no_tool), [])
        rows = decrypt_tool.decrypt_disc(encrypted, self.data, "TEST70066", no_tool)
        self.assertEqual([(row["name"], row["status"]) for row in rows], [("EBOOT.elf", 0)])
        self.assertEqual(calls, [])
        target.unlink()
        with self.assertRaisesRegex(RuntimeError, "no C compiler"):
            decrypt_tool.decrypt_disc(encrypted, self.data, "TEST70066", no_tool)
        self.assertEqual(calls, ["built"])
        self.assertEqual(sorted(path.name for path in target.parent.iterdir()), [])

    def test_decrypt_disc_does_not_publish_a_partial_output(self) -> None:
        encrypted = self.discs / "partial-output.iso"
        create_test_iso_with_executables(
            encrypted, b"~PSP" + b"\0" * 60, disc_id="TEST70063"
        )
        target = self.data / "titles" / "TEST70063" / "decrypted" / "EBOOT.elf"

        def interrupted_runner(_source: Path, destination: Path) -> tuple[int, str]:
            destination.write_bytes(b"partial decrypted bytes")
            return 1, "IO_FAILURE"

        rows = decrypt_tool.decrypt_disc(
            encrypted, self.data, "TEST70063", runner=interrupted_runner
        )

        self.assertEqual(rows[0]["status"], 1)
        self.assertFalse(target.exists(), "a failed decrypt must not leave a reusable final output")

    def test_decrypt_disc_saves_only_a_usable_file(self) -> None:
        """#5957: an engine that says "ok" and gives a wrong file leaves nothing behind."""
        from nk_core import iso_inspect
        encrypted = self.discs / "wrong-output.iso"
        create_test_iso_with_executables(encrypted, b"~PSP" + b"\0" * 60, disc_id="TEST70068")
        module = [{"kind": "encrypted", "name": "LIB.PRX",
                   "members": [["PSP_GAME", "SYSDIR", "EBOOT.BIN"]]}]
        folder = self.data / "titles" / "TEST70068" / "decrypted"
        for wrong in (b"not a program", b"", b"\x7fELF" + b"\0" * 60):
            with self.subTest(wrong=wrong), mock.patch.object(
                    iso_inspect, "list_disc_module_candidates", return_value=module):
                rows = decrypt_tool.decrypt_disc(
                    encrypted, self.data, "TEST70068",
                    runner=lambda _source, out, wrong=wrong: (out.write_bytes(wrong) * 0, "ok"))
                self.assertEqual([(row["name"], row["status"], row["code"]) for row in rows],
                                 [("EBOOT.elf", -1, "VALIDATION_FAILURE"),
                                  ("LIB.PRX", -1, "VALIDATION_FAILURE")])
                self.assertIn("wasn't saved", rows[0]["message"])
                self.assertEqual(list(folder.iterdir()), [])

    def test_a_file_that_comes_while_the_engine_runs_is_kept(self) -> None:
        """#5957: the look before a decryption that takes seconds said the name was free."""
        encrypted = self.discs / "late-file.iso"
        create_test_iso_with_executables(encrypted, b"~PSP" + b"\0" * 60, disc_id="TEST70072")
        folder = self.data / "titles" / "TEST70072" / "decrypted"
        target = folder / "EBOOT.elf"
        usable = build_plain_mips_elf() + b"mine"
        no_links = mock.patch.object(os, "link", side_effect=OSError("no hard links here"))
        for mine, expected, links in (
                (b"MINE", (-1, "OUTPUT_EXISTS", None), contextlib.nullcontext()),
                (usable, (0, None, True), contextlib.nullcontext()),
                (b"MINE", (-1, "OUTPUT_EXISTS", None), no_links)):
            target.unlink(missing_ok=True)

            def runner(_source: Path, out: Path, mine: bytes = mine) -> tuple[int, str]:
                target.write_bytes(mine)
                out.write_bytes(build_plain_mips_elf())
                return 0, "ok"

            with self.subTest(mine=mine, links=links), links:
                (row,) = decrypt_tool.decrypt_disc(
                    encrypted, self.data, "TEST70072", runner=runner)
                self.assertEqual((row["status"], row["code"], row.get("kept")), expected)
                self.assertEqual(target.read_bytes(), mine)
                self.assertEqual(list(folder.iterdir()), [target])
        # A drive without hard links still gets the decrypted file.
        target.unlink()
        with no_links:
            (row,) = decrypt_tool.decrypt_disc(
                encrypted, self.data, "TEST70072",
                runner=lambda _source, out: (out.write_bytes(build_plain_mips_elf()) * 0, "ok"))
        self.assertEqual(row["status"], 0)
        self.assertEqual(target.read_bytes(), build_plain_mips_elf())
        self.assertEqual(list(folder.iterdir()), [target])

    def test_a_link_to_a_missing_file_is_kept_and_nothing_is_decrypted(self) -> None:
        """#5957: the link is the person's, whatever became of the file it names."""
        encrypted = self.discs / "dangling.iso"
        create_test_iso_with_executables(encrypted, b"~PSP" + b"\0" * 60, disc_id="TEST70073")
        target = self.data / "titles" / "TEST70073" / "decrypted" / "EBOOT.elf"
        target.parent.mkdir(parents=True)
        try:
            target.symlink_to(self.root / "missing.elf")
        except OSError as exc:
            self.skipTest(f"no symbolic links here: {exc}")
        runner = mock.Mock(side_effect=AssertionError("nothing to decrypt"))
        (row,) = decrypt_tool.decrypt_disc(encrypted, self.data, "TEST70073", runner=runner)
        self.assertEqual((row["status"], row["code"]), (-1, "OUTPUT_EXISTS"))
        self.assertTrue(target.is_symlink())

    def test_inspect_keeps_my_own_file_and_says_why_it_cannot_be_used(self) -> None:
        """#5957: a file in the title's folder is never overwritten, usable or not."""
        import nk_cli
        encrypted = self.discs / "own-file.iso"
        create_test_iso_with_executables(encrypted, b"~PSP" + b"\0" * 60, disc_id="TEST70069")
        target = self.data / "titles" / "TEST70069" / "decrypted" / "EBOOT.elf"
        target.parent.mkdir(parents=True)
        decrypt = decrypt_tool.decrypt_disc

        def with_runner(iso: Path, data: Path, disc_id: str, _tool: object) -> list[dict]:
            def runner(_source: Path, destination: Path) -> tuple[int, str]:
                destination.write_bytes(build_plain_mips_elf())
                return 0, "ok"
            rows: list[dict] = decrypt(iso, data, disc_id, runner=runner)
            return rows

        for mine, why in ((b"my own file", "it isn't a working PSP program"),
                          (b"", "it is empty")):
            target.write_bytes(mine)
            stderr = io.StringIO()
            with self.subTest(mine=mine), \
                    mock.patch.object(decrypt_tool, "decrypt_disc", side_effect=with_runner), \
                    contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(stderr), \
                    mock.patch.object(sys, "argv", ["nk_cli.py", "inspect", str(encrypted),
                                                    "--root", str(self.data)]):
                nk_cli.main()
                self.assertEqual(target.read_bytes(), mine)
                self.assertIn("EBOOT.elf [OUTPUT_EXISTS]", stderr.getvalue())
                self.assertIn(why, stderr.getvalue())

    def test_no_decrypt_decrypts_nothing_and_the_report_says_so(self) -> None:
        """#5957: the bring-up ran its own disc check, whatever --no-decrypt said."""
        from test_psp_decrypt import CC, seal_with_builtin_table, tiny_elf
        if not CC:
            self.skipTest("TOOLCHAIN_MISSING: no C compiler on PATH")
        create_test_iso_with_executables(
            self.discs / "sealed.iso", seal_with_builtin_table(tiny_elf(b"NK5957")),
            disc_id="TEST70070")
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(library_build.main([
                str(self.discs), "--user-data-root", str(self.data), "--work-dir", str(self.work),
                "--no-decrypt"]), 0)
        self.assertEqual(list(self.data.glob("titles/*/decrypted/*")), [])
        manifest = self.manifest(self.data)
        record = self.by_source(manifest)["sealed.iso"]
        self.assertEqual((record["outcome"], record["failure_class"]),
                         ("BUILD_FAILED", "EXECUTABLE_UNSUPPORTED"))
        self.assertIs(manifest["settings"]["decrypt"], False)
        self.assertNotIn("decrypt_step", record)
        markdown = (self.data / "library-build.md").read_text(encoding="utf-8")
        self.assertIn("This run decrypted nothing (--no-decrypt).", markdown)
        log = next(self.work.rglob("bringup-stdout.log")).read_text(encoding="utf-8")
        self.assertIn("Nothing on this disc was decrypted (--no-decrypt).", log)
        # The closing line tells the same story: no check ran, so it names none.
        self.assertIn("EXECUTABLE_UNSUPPORTED", log)
        self.assertNotIn("disc check", log)
        self.assertIn("run this again without --no-decrypt", log)

    def test_a_run_without_decryption_drops_an_earlier_decryption_result(self) -> None:
        self.disc("fail-test70071.iso", "TEST70071")
        first = self.build(decrypt=lambda *_args: []).run()
        self.assertIn("decrypt_step", first["titles"][0])
        self.assertNotIn("decrypted nothing", library_build.render_markdown(first))
        second = self.build(retry_failed=True).run()
        self.assertNotIn("decrypt_step", second["titles"][0])

    def test_decrypt_input_staging_is_under_the_per_title_data_folder(self) -> None:
        encrypted = self.discs / "staged-input.iso"
        create_test_iso_with_executables(
            encrypted, b"~PSP" + b"\0" * 60, disc_id="TEST70064"
        )
        output_dir = self.data / "titles" / "TEST70064" / "decrypted"
        source_parents: list[Path] = []

        def interrupted_runner(source: Path, _destination: Path) -> tuple[int, str]:
            source_parents.append(source.parent)
            return 1, "IO_FAILURE"

        decrypt_tool.decrypt_disc(
            encrypted, self.data, "TEST70064", runner=interrupted_runner
        )

        self.assertEqual(len(source_parents), 1)
        self.assertTrue(source_parents[0].is_relative_to(output_dir))

    def test_disappeared_disc_member_is_a_named_refusal(self) -> None:
        encrypted = self.discs / "ok-test70063.iso"
        create_test_iso_with_executables(
            encrypted, b"~PSP" + b"\0" * 60, disc_id="TEST70063"
        )
        from nk_core import iso_inspect

        # Discovery named a module the image no longer holds (it changed or was cut short),
        # then one still there: the gone one is a coded row and the next one still runs.
        candidates = [
            {"kind": "encrypted", "name": "GONE.PRX",
             "members": [["PSP_GAME", "USRDIR", "GONE.PRX"]]},
            {"kind": "encrypted", "name": "AFTER.PRX",
             "members": [["PSP_GAME", "SYSDIR", "EBOOT.BIN"]]},
        ]

        def runner(source: Path, destination: Path) -> tuple[int, str]:
            # A PRX with no usable e_entry is a working module and not a working program.
            destination.write_bytes(
                build_plain_mips_elf() if source.name.startswith("EBOOT.elf")
                else build_plain_mips_elf(e_type=0xFFA0, vaddr=0, entry=0xFFFFFFFF))
            return 0, "ok"

        with mock.patch.object(iso_inspect, "list_disc_module_candidates",
                               return_value=candidates):
            rows = decrypt_tool.decrypt_disc(encrypted, self.data, "TEST70063", runner=runner)
        self.assertEqual([(row["name"], row["status"], row["code"]) for row in rows],
                         [("EBOOT.elf", 0, None),
                          ("GONE.PRX", -1, "DISC_DECRYPT_MEMBER_MISSING"),
                          ("AFTER.PRX", 0, None)])
        self.assertEqual(rows[1]["member"], "PSP_GAME/USRDIR/GONE.PRX")

        # The library record names that refusal, not INTERNAL_ERROR (a second disc, so
        # nothing decrypted above is reused).
        create_test_iso_with_executables(
            self.discs / "ok-test70064.iso", b"~PSP" + b"\0" * 60, disc_id="TEST70064"
        )
        encrypted.unlink()

        def decrypt(iso: Path, data: Path, disc_id: str) -> list[dict]:
            decrypted: list[dict] = decrypt_tool.decrypt_disc(iso, data, disc_id, runner=runner)
            return decrypted

        with mock.patch.object(iso_inspect, "list_disc_module_candidates",
                               return_value=candidates):
            result = self.build(jobs=1, decrypt=decrypt).run()
        self.assertEqual(self.by_source(result)["ok-test70064.iso"]["decrypt_step"],
                         {"files": 3, "failed": ["GONE.PRX"],
                          "first_failure": "encrypted disc member disappeared after discovery",
                          "first_failure_code": "DISC_DECRYPT_MEMBER_MISSING"})

    def test_the_manifest_names_where_each_first_launch_stopped(self) -> None:
        stages = {stage: {"status": "PASS", "duration_ms": 1} for stage in library_build.STAGES}
        stages["launch"]["status"] = "FAIL"
        record = library_build.summarize_report({
            "reached_stage": "launch", "stages": stages, "failure_class": "RUNTIME_SEMANTIC_BOUNDARY",
            "exit_classification": "EXITED_NONZERO", "runtime_output_kind": "SEMANTIC_BOUNDARY",
            "runtime_boundary": "target-not-executable", "process_exit_code": 1,
            "presentation": {"status": "NO_FRAME_SUBMISSIONS", "frame_submissions": 0},
        })
        self.assertEqual(record["outcome"], "BUILT")
        self.assertEqual(record["launch"]["runtime_boundary"], "target-not-executable")
        record.update(source="a/a.iso", disc_id="TEST70001", title="Synthetic")
        markdown = library_build.render_markdown({
            "titles": [record], "counts": {"BUILT": 1}, "started_at": "t0", "updated_at": "t1",
            "user_data_root": "data",
        })
        self.assertIn("## Where first launches stopped", markdown)
        self.assertIn("| RUNTIME_SEMANTIC_BOUNDARY | `target-not-executable` | 1 |", markdown)

    def test_the_manifest_keeps_what_a_time_limited_launch_was_doing(self) -> None:
        """#3382: the bring-up's time-limit record reaches the manifest, and the private
        summary counts the stalls by the refusal the runtime named since the last frame."""
        stages = {stage: {"status": "PASS", "duration_ms": 1} for stage in library_build.STAGES}
        stages["launch"]["status"] = "FAIL"
        records = []
        for index, (state, refusal) in enumerate((
                ("NO_NEW_FRAMES", "IO_RAW_DEVICE_OPERATION"),
                ("NO_NEW_FRAMES", "IO_RAW_DEVICE_OPERATION"),
                ("NO_NEW_FRAMES", None),
                ("PRESENTING", None))):
            time_limit = {"state": state, "frame_window_seconds": 10.0,
                          "seconds_since_last_frame": 12.5}
            if state == "NO_NEW_FRAMES":
                time_limit.update(refusal_since_last_frame=refusal, watchdog=None, threads=[],
                                  threads_omitted=0)
            record = library_build.summarize_report({
                "reached_stage": "launch", "stages": stages,
                "failure_class": f"LAUNCH_TIMEOUT_{state}",
                "exit_classification": "TIMED_OUT", "runtime_output_kind": "OTHER",
                "runtime_boundary": None, "process_exit_code": None,
                "presentation": {"status": "FRAME_SUBMITTED", "frame_submissions": 3},
                "time_limit": time_limit,
            })
            self.assertEqual(record["launch"]["time_limit"], time_limit)
            record.update(source=f"{index}/a.iso", disc_id=f"TEST7010{index}", title="Synthetic")
            records.append(record)
        markdown = library_build.render_markdown({
            "titles": records, "counts": {"BUILT": 4}, "started_at": "t0", "updated_at": "t1",
            "user_data_root": "data",
        })
        self.assertIn("## Stopped presenting before the time limit", markdown)
        self.assertIn("| `IO_RAW_DEVICE_OPERATION` | 2 |", markdown)
        self.assertIn("| none named | 1 |", markdown)

    def test_decrypt_disc_keeps_one_module_name_in_two_folders_apart(self) -> None:
        # Each encrypted module is decrypted to its own host name: the disc file name
        # when no other module-tree file carries it, else its path-qualified name, the
        # names the import and the player's disc check look for.
        from nk_core import iso_inspect
        from test_iso_parity import build_psp_container, create_test_iso_with_module_tree
        disc = self.discs / "shared-name.iso"
        first = ("PSP_GAME", "USRDIR", "data", "module", "lib.prx")
        second = ("PSP_GAME", "USRDIR", "atad", "module", "lib.prx")
        create_test_iso_with_module_tree(disc, {
            "/".join(first): build_psp_container() + b"first",
            "/".join(second): build_psp_container() + b"second",
            "PSP_GAME/USRDIR/data/module/own.prx": build_psp_container(),
        }, disc_id="TEST70062")

        def runner(source: Path, destination: Path) -> tuple[int, str]:
            # A usable module, then the bytes that tell the two apart.
            destination.write_bytes(build_plain_mips_elf(e_type=0xFFA0, vaddr=0)
                                    + source.read_bytes())
            return 0, "ok"

        rows = decrypt_tool.decrypt_disc(disc, self.data, "TEST70062", runner=runner)
        names = {row["member"]: row["name"] for row in rows}
        self.assertEqual(names, {
            "/".join(first): iso_inspect.disc_module_qualified_name(first),
            "/".join(second): iso_inspect.disc_module_qualified_name(second),
            "PSP_GAME/USRDIR/data/module/own.prx": "own.prx",
        })
        folder = self.data / "titles" / "TEST70062" / "decrypted"
        self.assertTrue((folder / names["/".join(first)]).read_bytes().endswith(b"first"))
        self.assertTrue((folder / names["/".join(second)]).read_bytes().endswith(b"second"))

    def test_decrypt_disc_has_the_engine_read_a_disc_library_out_of_the_image(self) -> None:
        # #3235: with the built engine, decrypt_disc names the image and the member and the
        # engine reads the bytes itself. A library module the game ships under
        # PSP_GAME/USRDIR is decrypted (it was FIRMWARE_OUT_OF_SCOPE before), a module with
        # a VSH firmware tag beside it still is, and no encrypted copy is staged anywhere.
        from test_iso_parity import create_test_iso_with_module_tree
        from test_psp_decrypt import (CC, DISC_LIBRARY_TAGS, build_tool, sce_wrap,
                                      seal_disc_library, seal_with_builtin_table, tiny_elf)
        if not CC:
            self.skipTest("TOOLCHAIN_MISSING: no C compiler on PATH")
        library = tiny_elf(b"NK3235-TOOLS")
        program = tiny_elf(b"NK3235-EBOOT")
        disc = self.discs / "disc-library.iso"
        create_test_iso_with_module_tree(disc, {
            "PSP_GAME/SYSDIR/EBOOT.BIN": seal_with_builtin_table(program),
            "PSP_GAME/USRDIR/module/libfont.prx":
                sce_wrap(seal_disc_library(library, DISC_LIBRARY_TAGS[1])),
            "PSP_GAME/USRDIR/module/vshlike.prx":
                sce_wrap(seal_disc_library(library, DISC_LIBRARY_TAGS[1], header_tag=0x380290F0)),
        }, disc_id="TEST70065")
        staged: list[str] = []
        real_run = decrypt_tool.subprocess.run

        def watching_run(cmd, *args, **kwargs):
            folder = self.data / "titles" / "TEST70065" / "decrypted"
            staged.extend(str(p) for p in folder.rglob("*.enc"))
            return real_run(cmd, *args, **kwargs)

        with mock.patch.object(decrypt_tool.subprocess, "run", side_effect=watching_run):
            rows = decrypt_tool.decrypt_disc(disc, self.data, "TEST70065", build_tool())
        by_name = {row["name"]: row for row in rows}
        self.assertEqual({name: (row["status"], row["code"]) for name, row in by_name.items()},
                         {"EBOOT.elf": (0, None), "libfont.prx": (0, None),
                          "vshlike.prx": (10, "FIRMWARE_OUT_OF_SCOPE")})
        self.assertEqual(by_name["libfont.prx"]["member"], "PSP_GAME/USRDIR/module/libfont.prx")
        self.assertIn("flash0 VSH firmware module", by_name["vshlike.prx"]["message"])
        folder = self.data / "titles" / "TEST70065" / "decrypted"
        self.assertEqual((folder / "libfont.prx").read_bytes(), library)
        self.assertEqual((folder / "EBOOT.elf").read_bytes(), program)
        self.assertEqual(sorted(p.name for p in folder.iterdir()), ["EBOOT.elf", "libfont.prx"])
        self.assertEqual(staged, [], "the engine reads the image; no encrypted copy is staged")

    def test_the_default_job_count_follows_the_cpus(self) -> None:
        self.assertEqual(library_build.default_jobs(None), 1)
        self.assertEqual(library_build.default_jobs(8), 1)
        self.assertEqual(library_build.default_jobs(24), 3)
        self.assertEqual(library_build.default_jobs(128), 4)

    def test_the_real_bringup_command_builds_into_the_shared_folder(self) -> None:
        command = library_build.bringup_command(
            Path("disc.iso"), self.data, self.work / "TEST70001", 30)
        self.assertEqual(command[1:4], [str(library_build.NK_CLI), "bringup", "disc.iso"])
        self.assertEqual(command[command.index("--user-data-root") + 1], str(self.data))
        self.assertEqual(command[command.index("--launch-timeout") + 1], "30")

    def test_a_launch_timeout_beyond_the_bringup_range_is_refused_at_once(self) -> None:
        # nk_cli bringup refuses a launch limit outside 1..120 s, so passing a larger one on
        # would fail every title's bring-up in turn; the build refuses it before starting.
        import nk_cli
        limit = nk_cli.BRINGUP_LAUNCH_TIMEOUT_MAX_SECONDS
        for value in (limit + 1, 300):
            stderr = io.StringIO()
            with self.subTest(value=value), mock.patch.object(
                    library_build, "LibraryBuild") as build, contextlib.redirect_stderr(
                    stderr), self.assertRaises(SystemExit) as raised:
                library_build.main([str(self.discs), "--user-data-root", str(self.data),
                                    "--work-dir", str(self.work),
                                    "--launch-timeout", str(value)])
            self.assertEqual(raised.exception.code, 2)
            build.assert_not_called()
            self.assertIn(f"--launch-timeout must be 1..{limit} seconds", stderr.getvalue())
        self.assertEqual(library_build.MAX_LAUNCH_TIMEOUT_SECONDS, limit)


if __name__ == "__main__":
    unittest.main()
