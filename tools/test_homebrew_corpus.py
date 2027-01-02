# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""The public homebrew corpus must stay pinned, licence-compatible and honest (#2144).

These tests use no network. The build and runtime integrations are opt-in.
They check ``tests/fixtures/homebrew_corpus/corpus.json``
against the PSPDEV lock, against PROVENANCE.md and CREDITS.md, and against the unit rules in
``tools/homebrew_corpus.py``. Where a PSPDEV is installed (``PSPDEV`` or ``/usr/local/pspdev``)
they also recompute every pinned file's Git blob ID from its samples, so a toolchain that
carries other sources than the pin fails here instead of being used silently.

Run the gu-cube runtime test on Linux with the locked PSPDEV, GCC, SDL3,
Vulkan, a working desktop display (Xvfb is sufficient), and CPython 3.14 or
3.15. Set ``NK_HOMEBREW_RUNTIME_REQUIRED=1`` to enable it. Set ``PYTHON`` to
the supported CPython executable if it differs from the test interpreter.
"""

from __future__ import annotations

import copy
from contextlib import redirect_stderr, redirect_stdout, suppress
import io
import json
import os
from pathlib import Path
import re
import select
import shutil
import signal
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import homebrew_corpus  # noqa: E402
from make_showcase_animation import HEIGHT, WIDTH, read_ppm  # noqa: E402
from scratch_dir import TemporaryDirectory  # noqa: E402

PROVENANCE = ROOT / "tests" / "fixtures" / "homebrew_corpus" / "PROVENANCE.md"
CREDITS = ROOT / "CREDITS.md"
COMPATIBILITY = ROOT / "docs" / "COMPATIBILITY.md"
REQUIRED_ENV = "NK_HOMEBREW_CORPUS_REQUIRED"
SOURCES_ENV = "NK_HOMEBREW_SOURCES"
RUNTIME_REQUIRED_ENV = "NK_HOMEBREW_RUNTIME_REQUIRED"

# The pinned sample clears to PSP GU ABGR 0xff554433 before drawing the cubes.
CUBE_BACKGROUND = bytes.fromhex("334455")
CUBE_MIN_FOREGROUND = 1000
CUBE_PRESENTS = 120


def cube_face_counts(pixels: list[bytes]) -> list[int]:
    """Count red, green and blue faces where GU_TFX_ADD adds a gray texel."""
    counts = [0, 0, 0]
    for pixel in pixels:
        if pixel == CUBE_BACKGROUND:
            continue
        channel = pixel.index(max(pixel))
        weak_a, weak_b = pixel[(channel + 1) % 3], pixel[(channel + 2) % 3]
        if abs(weak_a - weak_b) <= 6 and pixel[channel] - max(weak_a, weak_b) >= 32:
            counts[channel] += 1
    return counts


def check_cube_frames(frames: list[Path]) -> tuple[int, int, list[int]]:
    """Count textured cube frames and measure motion in their RGB pixels."""
    reference = None
    textured = 0
    motion = 0
    face_totals = [0, 0, 0]
    bottom = (HEIGHT - 1) * WIDTH
    required_background = (0, WIDTH - 1, bottom, bottom + WIDTH - 1)
    for frame in frames:
        rgb = read_ppm(frame)
        pixels = [rgb[i:i + 3] for i in range(0, len(rgb), 3)]
        if any(pixels[i] != CUBE_BACKGROUND for i in required_background):
            continue
        foreground = len(pixels) - pixels.count(CUBE_BACKGROUND)
        if not CUBE_MIN_FOREGROUND <= foreground < WIDTH * HEIGHT // 2:
            continue
        if pixels[(HEIGHT // 2) * WIDTH + WIDTH // 2] == CUBE_BACKGROUND or len(set(pixels)) <= 16:
            continue
        # With gray texture values added to the pinned vertices' primary
        # colors, most foreground pixels keep one dominant channel.
        faces = cube_face_counts(pixels)
        if 5 * sum(faces) < 3 * foreground:
            continue
        textured += 1
        for channel, count in enumerate(faces):
            face_totals[channel] += count
        if reference is None:
            reference = pixels
        else:
            motion = max(motion, sum(a != b for a, b in zip(reference, pixels, strict=True)))
    if textured < 2:
        raise ValueError(f"only {textured} of {len(frames)} captures showed the textured cube")
    if motion < CUBE_MIN_FOREGROUND:
        raise ValueError(f"textured cube did not move: only {motion} pixels changed")
    if sum(count >= CUBE_MIN_FOREGROUND for count in face_totals) < 2:
        raise ValueError(f"fewer than two textured primary face colors appeared: {face_totals}")
    return textured, motion, face_totals


def installed_samples_root() -> Path | None:
    for prefix in (os.environ.get("PSPDEV"), "/usr/local/pspdev"):
        if prefix:
            candidate = Path(prefix) / str(homebrew_corpus.load_corpus()["source"]["delivery"]["samples_root"])
            if candidate.is_dir():
                return candidate
    return None


class CorpusPinTests(unittest.TestCase):
    def setUp(self) -> None:
        self.corpus = homebrew_corpus.load_corpus()

    def test_checked_in_corpus_is_valid(self) -> None:
        homebrew_corpus.validate(self.corpus)
        self.assertGreaterEqual(len(self.corpus["programs"]), 3)

    def test_unknown_ids_blob_ids_and_unpinned_revisions_are_refused(self) -> None:
        def refused(mutate, message: str) -> None:
            broken = copy.deepcopy(self.corpus)
            mutate(broken)
            with self.assertRaisesRegex(homebrew_corpus.CorpusError, message):
                homebrew_corpus.validate(broken)

        refused(lambda c: c["source"].update(commit="master"), "exact 40-hex revision")
        refused(lambda c: c["source"].update(commit="0" * 40), "PSPDEV lock pins")
        refused(lambda c: c["source"].update(license_expression="GPL-2.0-only"), "compatible")
        refused(lambda c: c["source"]["delivery"].update(archive_sha256="0" * 64), "SHA-256 the PSPDEV lock")
        refused(lambda c: c["programs"][0]["files"][0].update(git_blob_sha1="abc"), "40-hex git_blob_sha1")
        refused(lambda c: c["programs"][0]["files"][0].update(path="../escape.c"), "inside the samples root")
        refused(lambda c: c["programs"].__delitem__(slice(2, None)), "at least 3 programs")
        refused(lambda c: c["programs"][1].update(id=c["programs"][0]["id"]), "malformed or repeated")
        refused(lambda c: c["programs"][0].update(smoke_checks=["nonblank_frame"]), "first_frame")
        refused(lambda c: c["programs"][0]["expected"].update(status="PASSED"), "expected.status")
        refused(lambda c: c["programs"][0]["files"].append(dict(c["programs"][0]["files"][0])), "listed twice")
        refused(lambda c: c["programs"][0]["files"].__delitem__(0), "Makefile is not pinned")
        refused(lambda c: c["programs"][0].pop("sample_dir"), "sample_dir is required")
        refused(lambda c: c["programs"][0].update(target="../cube"), "plain filename stem")
        refused(lambda c: c["programs"][0].update(smoke_checks=["first_frame", "bogus"]), "only the vocabulary")
        refused(lambda c: c["programs"][0]["files"][0].update(upstream_path="elsewhere/x.c"), "under src/samples/")
        # Windows joins a backslash or drive-qualified path outside the root, so none passes.
        for escape in ("..\\..\\x.c", "gu\\cube\\..\\..\\..\\x.c", "C:/Windows/win.ini", "C:x.c",
                       "gu//cube.c", "./gu/cube.c", "gu/./cube.c", "/abs.c"):
            refused(lambda c, p=escape: c["programs"][0]["files"][0].update(path=p), "inside the samples root")
        refused(lambda c: c["programs"][0].update(sample_dir="..\\..\\gu"), "sample_dir must be relative")
        refused(lambda c: c["programs"][0].update(sample_dir="C:/gu/cube"), "sample_dir must be relative")
        refused(lambda c: c["programs"][0]["files"][0].update(upstream_path="src/samples/../../x.c"),
                "under src/samples/")

    def test_ids_and_pins_must_match_the_whole_value(self) -> None:
        broken = copy.deepcopy(self.corpus)
        source = broken["source"]
        program = broken["programs"][0]
        for entry, field, message in (
            (source, "commit", "exact 40-hex revision"),
            (source, "license_blob_sha1", "license_blob_sha1"),
            (source["delivery"], "archive_sha256", "archive_sha256"),
            (program, "id", "malformed or repeated"),
            (program["files"][0], "git_blob_sha1", "40-hex git_blob_sha1"),
        ):
            with self.subTest(field=field), patch.dict(entry, {field: entry[field] + "\n"}):
                with self.assertRaisesRegex(homebrew_corpus.CorpusError, message):
                    homebrew_corpus.validate(broken)

    def test_non_string_program_ids_are_refused(self) -> None:
        invalid_ids: tuple[object, ...] = (None, 7, [])
        for value in invalid_ids:
            with self.subTest(value=value):
                broken = copy.deepcopy(self.corpus)
                broken["programs"][0]["id"] = value
                with self.assertRaisesRegex(homebrew_corpus.CorpusError, "malformed or repeated"):
                    homebrew_corpus.validate(broken)

    def test_a_result_without_backing_evidence_is_refused(self) -> None:
        def refused(**expected: object) -> None:
            broken = copy.deepcopy(self.corpus)
            broken["programs"][0]["expected"].update(expected)
            with self.assertRaises(homebrew_corpus.CorpusError):
                homebrew_corpus.validate(broken)

        evidence = self.corpus["programs"][0]["expected"]["evidence"]
        for broken_evidence in (None, "", "reports/smoke/gu-cube.log", {}, evidence | {"note": "extra"},
                                {key: value for key, value in evidence.items() if key != "gate"}):
            refused(status="PASS", evidence=broken_evidence)
        for change in (
            {"commit": "7edfd673c"},
            {"environment": "a local container"},
            {"gate": " "},
            {"checks": ["first_frame"]},
            {"checks": ["first_frame", "nonblank_frame", "audio_output"]},
            {"run": "https://github.com/someone/fork/actions/runs/1/job/2"},
            {"run": evidence["run"] + "\n"},
        ):
            refused(status="PASS", evidence=evidence | change)
        # Only a PASS carries evidence.
        refused(status="UNMEASURED")
        refused(status="KNOWN_FAIL", issue=2144)
        for issue in (True, "308", 0, -1, 3.5):
            refused(status="KNOWN_FAIL", issue=issue)

    def test_known_fail_must_name_its_issue(self) -> None:
        broken = copy.deepcopy(self.corpus)
        broken["programs"][1]["expected"].update(status="KNOWN_FAIL", issue=None)
        with self.assertRaisesRegex(homebrew_corpus.CorpusError, "KNOWN_FAIL needs"):
            homebrew_corpus.validate(broken)
        broken["programs"][1]["expected"]["issue"] = 308
        # Without the name of its stop, or with one that any fault or host can give, it would hide another failure.
        for boundary in (None, "", 308, "RUN_FAILED", "TIMED_OUT", "SMOKE_ERROR", "window-unavailable"):
            broken["programs"][1]["expected"]["boundary"] = boundary
            with (self.subTest(boundary=boundary),
                  self.assertRaisesRegex(homebrew_corpus.CorpusError, "KNOWN_FAIL needs expected.boundary")):
                homebrew_corpus.validate(broken)

        self.corpus["programs"][1]["expected"] = {"status": "KNOWN_FAIL", "issue": 2144, "boundary": "sceExampleCall"}
        homebrew_corpus.validate(self.corpus)
        self.corpus["programs"][1]["expected"] = {"status": "UNMEASURED", "issue": None, "boundary": "sceExampleCall"}
        with self.assertRaisesRegex(homebrew_corpus.CorpusError, "where a KNOWN_FAIL stops"):
            homebrew_corpus.validate(self.corpus)

    def test_a_git_source_is_pinned_licensed_and_named(self) -> None:
        def refused(message: str, **changes: object) -> None:
            corpus = copy.deepcopy(self.corpus)
            corpus["git_sources"]["pspsdk-git"].update(changes)
            with self.assertRaisesRegex(homebrew_corpus.CorpusError, message):
                homebrew_corpus.validate(corpus)

        refused("not GPL-3.0-or-later compatible", license_expression="GPL-2.0-only")
        refused("commit must be a full 40-hex", commit="master")
        refused("commit must be a full 40-hex", commit="687501d0")
        refused("license_blob_sha1 must be a full 40-hex", license_blob_sha1="")
        refused("plain https:// URL", repository="git@github.com:pspdev/pspsdk")
        refused("plain https:// URL", repository="https://someone@example.com/a/b")
        refused("project and license_file", license_file="../LICENSE")
        corpus = copy.deepcopy(self.corpus)
        corpus["programs"][-1]["source"] = "elsewhere"
        with self.assertRaisesRegex(homebrew_corpus.CorpusError, "not one of the corpus's git_sources"):
            homebrew_corpus.validate(corpus)

    def test_smoke_settings_must_be_able_to_prove_their_checks(self) -> None:
        def refused(message: str, smoke: object, checks: list[str] | None = None) -> None:
            corpus = copy.deepcopy(self.corpus)
            corpus["programs"][0]["smoke"] = smoke
            corpus["programs"][0]["smoke_checks"] = checks or ["first_frame"]
            with self.assertRaisesRegex(homebrew_corpus.CorpusError, message):
                homebrew_corpus.validate(corpus)

        refused("takes only vblanks, pad and save_file", {"frames": 3})
        refused("takes only vblanks, pad and save_file", [])
        refused("from 60 to 3600", {"vblanks": 59})
        refused("from 60 to 3600", {"vblanks": True})
        # A route's other steps, and a line break that would smuggle one in, are not pad steps.
        refused("smoke.pad takes only", {"pad": ["WAIT TITLE 20"]})
        refused("smoke.pad takes only", {"pad": ["DELAY 4\nEND"]})
        refused("scripted_input needs a PRESS", {"pad": ["DELAY 40"]}, ["first_frame", "scripted_input"])
        saves = ["first_frame", "save_round_trip"]
        refused("needs smoke.save_file", {"pad": ["PRESS CROSS 6", "PRESS CIRCLE 6"]}, saves)
        refused("needs smoke.save_file", {"pad": ["PRESS CROSS 6", "PRESS CIRCLE 6"], "save_file": "../X"}, saves)
        refused("a press that saves and a later one", {"pad": ["PRESS CROSS 6"], "save_file": "A/DATA.BIN"}, saves)
        self.corpus["programs"][0]["prx"] = "yes"
        with self.assertRaisesRegex(homebrew_corpus.CorpusError, "prx must be true or false"):
            homebrew_corpus.validate(self.corpus)

    def test_a_project_program_is_built_from_the_tracked_files(self) -> None:
        program = next(item for item in self.corpus["programs"] if item["id"] == "sdl-rect")
        self.assertEqual(program["source"], homebrew_corpus.PROJECT_SOURCE)
        folder = homebrew_corpus.CORPUS_PATH.parent
        tracked = {f"sdl-rect/{path.name}" for path in (folder / "sdl-rect").iterdir()}
        self.assertEqual({entry["path"] for entry in program["files"]}, tracked)

        def refused(mutate, message: str) -> None:
            broken = copy.deepcopy(self.corpus)
            mutate(next(item for item in broken["programs"] if item["id"] == "sdl-rect"))
            with self.assertRaisesRegex(homebrew_corpus.CorpusError, message):
                homebrew_corpus.validate(broken)

        refused(lambda p: p.update(source="elsewhere"), "source must be 'project'")
        refused(lambda p: p.pop("source"), "40-hex git_blob_sha1")
        refused(lambda p: p["files"][0].update(git_blob_sha1="0" * 40), "its path is all")
        refused(lambda p: p["files"][0].update(path="../corpus.json"), "inside the samples root")

        with tempfile.TemporaryDirectory(prefix="nk-corpus-project-") as tmp:
            pspdev, output = Path(tmp) / "pspdev", Path(tmp) / "out.elf"
            (pspdev / "bin").mkdir(parents=True)
            for tool in ("psp-gcc", "psp-config"):
                (pspdev / "bin" / tool).touch()

            def make(argv: list[str], *, cwd: Path, **_: object) -> None:
                self.assertEqual(argv, ["a-make", "sdl_rect.elf"])
                for entry in program["files"]:
                    self.assertEqual((cwd.parent / entry["path"]).read_bytes(), (folder / entry["path"]).read_bytes())
                (cwd / "sdl_rect.elf").write_bytes(b"elf")

            with (patch.object(homebrew_corpus, "_make_program", return_value="a-make"),
                  patch.object(homebrew_corpus.subprocess, "run", side_effect=make)):
                homebrew_corpus.build_program("sdl-rect", pspdev, output)
            self.assertEqual(output.read_bytes(), b"elf")

    def test_git_blob_id_matches_git(self) -> None:
        self.assertEqual(homebrew_corpus.git_blob_sha1(b"hello world"),
                         "95d09f2b10159347eece71399a7e2e907ea3df4f")
        self.assertEqual(homebrew_corpus.git_blob_sha1(b""),
                         "e69de29bb2d1d6434b8b29ae775ad8c2e48c5391")

    def test_installed_pspdev_carries_exactly_the_pinned_sources(self) -> None:
        root = installed_samples_root()
        if root is None:
            if os.environ.get(REQUIRED_ENV) == "1":
                self.fail(f"{REQUIRED_ENV}=1, but no PSPDEV samples were found")
            self.skipTest("NOT_RUN: PSPDEV samples are not installed on this host")
        self.assertEqual(homebrew_corpus.verify_sources(self.corpus, root), [])

    def test_verify_sources_reports_a_changed_and_a_missing_file(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-corpus-") as tmp:
            root = Path(tmp)
            first = self.corpus["programs"][0]["files"][0]
            target = root / first["path"]
            target.parent.mkdir(parents=True)
            target.write_bytes(b"not the pinned bytes")
            differences = homebrew_corpus.verify_sources(self.corpus, root)
        self.assertTrue(any(first["path"] in line and "pinned" in line for line in differences))
        self.assertTrue(any("missing" in line for line in differences))

    def test_verify_sources_never_reads_outside_the_samples_root(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-corpus-") as tmp:
            outside = Path(tmp) / "outside.c"
            outside.write_bytes(b"outside")
            root = Path(tmp) / "samples"
            root.mkdir()
            broken = copy.deepcopy(self.corpus)
            entry = broken["programs"][0]["files"][0]
            entry.update(path="..\\outside.c", git_blob_sha1=homebrew_corpus.git_blob_sha1(b"outside"))
            differences = homebrew_corpus.verify_sources(broken, root)
        self.assertTrue(any("outside.c" in line and "inside the samples root" in line
                            for line in differences), differences)


    def test_build_refuses_modified_sources_before_make(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-corpus-tamper-") as tmp:
            pspdev = Path(tmp)
            for tool in ("psp-gcc", "psp-config"):
                binary = pspdev / "bin" / tool
                binary.parent.mkdir(exist_ok=True)
                binary.touch()
            root = pspdev / self.corpus["source"]["delivery"]["samples_root"]
            first = root / self.corpus["programs"][0]["files"][0]["path"]
            first.parent.mkdir(parents=True)
            first.write_text("other bytes", encoding="ascii")
            output = pspdev / "sample.elf"
            with patch.object(homebrew_corpus.subprocess, "run") as make:
                with self.assertRaisesRegex(homebrew_corpus.CorpusError, "pinned"):
                    homebrew_corpus.build_program("gu-cube", pspdev, output)
            make.assert_not_called()
            self.assertFalse(output.exists())

    def test_make_is_found_by_either_name(self) -> None:
        """#6032: an MSYS2 UCRT64 setup has only mingw32-make. Failing before: the build started "make" whatever
        PATH held, and a PATH without it ended in the system's own error, which names no program."""
        suffix = ".exe" if os.name == "nt" else ""
        with tempfile.TemporaryDirectory(prefix="nk-corpus-make-") as tmp:
            for names, found in (((), None), (("make",), "make"), (("mingw32-make",), "mingw32-make"),
                                 (("make", "mingw32-make"), "mingw32-make")):
                with self.subTest(on_path=names):
                    folder = Path(tmp) / ("+".join(names) or "none")
                    folder.mkdir()
                    for name in names:
                        (folder / (name + suffix)).touch(mode=0o755)
                    if found is None:
                        with self.assertRaisesRegex(homebrew_corpus.CorpusError, "neither mingw32-make nor make"):
                            homebrew_corpus._make_program(str(folder))
                    else:
                        self.assertEqual(Path(homebrew_corpus._make_program(str(folder))).name.lower(), found + suffix)

    def test_a_program_is_built_from_its_pinned_commit_and_no_other_bytes(self) -> None:
        """fetch_source gets the commit once; build_program reads the pinned blobs from it, never a checkout.

        Only the build itself needs Make: without one every other check still runs, and the test then ends as a
        skip, which hosted python_tools fails on (TOOLCHAIN_MISSING, docs/CI.md)."""
        make = shutil.which("mingw32-make") or shutil.which("make")
        makefile, licence = b"demo.prx:\n\tcp main.c demo.prx\n", b"A licence\n"
        with tempfile.TemporaryDirectory(prefix="nk-corpus-git-") as tmp:
            upstream, sources, pspdev = Path(tmp) / "upstream", Path(tmp) / "sources", Path(tmp) / "pspdev"
            (upstream / "demo").mkdir(parents=True)
            (upstream / "LICENSE").write_bytes(licence)
            (upstream / "demo" / "Makefile.sample").write_bytes(makefile)
            (upstream / "demo" / "main.c").write_bytes(b"pinned")
            (pspdev / "bin").mkdir(parents=True)
            for tool in ("psp-gcc", "psp-config"):
                (pspdev / "bin" / tool).touch()

            def git(*args: str) -> str:
                identity = ["-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                            "-c", "commit.gpgsign=false"]
                return str(homebrew_corpus._git("-C", upstream, *identity, *args).decode().strip())

            homebrew_corpus._git("init", "--quiet", upstream)
            git("add", ".")
            git("commit", "--quiet", "-m", "pinned")
            source = {"repository": str(upstream), "commit": git("rev-parse", "HEAD"), "license_file": "LICENSE",
                      "license_blob_sha1": homebrew_corpus.git_blob_sha1(licence)}
            (upstream / "demo" / "main.c").write_bytes(b"newer")
            git("commit", "--quiet", "-am", "newer")
            entries = [{"path": "demo/Makefile", "upstream_path": "demo/Makefile.sample",
                        "git_blob_sha1": homebrew_corpus.git_blob_sha1(makefile)},
                       {"path": "demo/main.c", "upstream_path": "demo/main.c",
                        "git_blob_sha1": homebrew_corpus.git_blob_sha1(b"pinned")}]
            corpus = {"source": {"delivery": {"samples_root": "none"}}, "git_sources": {"demo-git": source},
                      "programs": [{"id": "demo", "source": "demo-git", "sample_dir": "demo", "target": "demo",
                                    "prx": True, "files": entries, "shared_files": []}]}
            out = Path(tmp) / "demo.elf"
            with (patch.object(homebrew_corpus, "load_corpus", return_value=corpus),
                  patch.object(homebrew_corpus, "validate")):
                with self.assertRaisesRegex(homebrew_corpus.CorpusError, "pass --sources"):
                    homebrew_corpus.build_program("demo", pspdev, out)
                with self.assertRaisesRegex(homebrew_corpus.CorpusError, "is not fetched"):
                    homebrew_corpus.build_program("demo", pspdev, out, sources)
                repository = homebrew_corpus.fetch_source("demo-git", source, sources)
                # A fetched pin needs no second fetch, and a build none at all.
                shutil.move(upstream, Path(tmp) / "gone")
                self.assertEqual(homebrew_corpus.fetch_source("demo-git", source, sources), repository)
                if make:
                    homebrew_corpus.build_program("demo", pspdev, out, sources)
                    self.assertEqual(out.read_bytes(), b"pinned")

                # Git prints a replaced object's bytes under the pinned ID; the build must see they are others.
                def replaced(pinned: bytes, other: bytes, message: str) -> None:
                    (Path(tmp) / "other").write_bytes(other)
                    blob = homebrew_corpus._git("-C", repository, "hash-object", "-w", Path(tmp) / "other")
                    pin = homebrew_corpus.git_blob_sha1(pinned)
                    homebrew_corpus._git("-C", repository, "replace", pin, blob.decode().strip())
                    with self.assertRaisesRegex(homebrew_corpus.CorpusError, message):
                        homebrew_corpus.build_program("demo", pspdev, Path(tmp) / "replaced.elf", sources)
                    self.assertFalse((Path(tmp) / "replaced.elf").exists())
                    homebrew_corpus._git("-C", repository, "replace", "-d", pin)

                replaced(b"pinned", b"newer", "demo/main.c: the repository holds other bytes")
                replaced(licence, b"Another licence\n", "not the pinned licence text: LICENSE: the repository holds")

                entries[1]["git_blob_sha1"] = homebrew_corpus.git_blob_sha1(b"newer")
                with self.assertRaisesRegex(homebrew_corpus.CorpusError, "demo/main.c: blob"):
                    homebrew_corpus.build_program("demo", pspdev, Path(tmp) / "other.elf", sources)
                source["license_blob_sha1"] = homebrew_corpus.git_blob_sha1(b"Another licence\n")
                with self.assertRaisesRegex(homebrew_corpus.CorpusError, "not the pinned licence text"):
                    homebrew_corpus.fetch_source("demo-git", source, sources)
        if not make:
            self.skipTest("TOOLCHAIN_MISSING: PATH has neither mingw32-make nor make, so the program was not built")

    def test_validate_enforces_schema_pin_formats_and_custom_lock(self) -> None:
        """Callers rely on validate() to enforce schema version, lowercase hex pins, and lock agreement."""
        def refused(mutate, message: str, *, lock: dict[str, object] | None = None) -> None:
            broken = copy.deepcopy(self.corpus)
            mutate(broken)
            with self.assertRaisesRegex(homebrew_corpus.CorpusError, message):
                homebrew_corpus.validate(broken, lock=lock)

        refused(lambda c: c.update(schema_version=2), "schema_version must be 1")
        refused(lambda c: c["source"].pop("license_blob_sha1"), "license_blob_sha1 is missing")
        refused(lambda c: c["source"].update(license_blob_sha1="A" * 40), "license_blob_sha1 is missing")
        refused(lambda c: c["source"]["delivery"].update(archive_sha256="a" * 32), "archive_sha256 is missing")
        refused(lambda c: c["source"]["delivery"].update(release="v99990101"), "corpus delivery differs")
        refused(lambda c: c["source"].update(license_expression="MIT"), "corpus licence differs")

        custom = copy.deepcopy(self.corpus)
        custom_commit = "1" * 40
        custom_sha256 = "2" * 64
        custom["source"]["commit"] = custom_commit
        custom["source"]["license_expression"] = "MIT"
        custom["source"]["delivery"]["release"] = "v20990101"
        custom["source"]["delivery"]["archive_sha256"] = custom_sha256
        custom_lock = {
            "components": {"pspsdk": {"commit": custom_commit, "license_expression": "MIT"}},
            "distribution": {"release": "v20990101", "archive_sha256": custom_sha256},
        }
        homebrew_corpus.validate(custom, lock=custom_lock)

    def test_validate_enforces_program_metadata_shared_files_and_identifiers(self) -> None:
        """Build and provenance callers rely on validate() to reject bad IDs, targets, credits, and shared_files."""
        def refused(mutate, message: str) -> None:
            broken = copy.deepcopy(self.corpus)
            mutate(broken)
            with self.assertRaisesRegex(homebrew_corpus.CorpusError, message):
                homebrew_corpus.validate(broken)

        for bad_id in ("Gu_Cube", "UPPER", ""):
            refused(lambda c, i=bad_id: c["programs"][0].update(id=i), "malformed or repeated")
        for bad_target in ("-cube", "_cube", "cube/evil", "cube.elf"):
            refused(lambda c, t=bad_target: c["programs"][0].update(target=t), "plain filename stem")
        refused(lambda c: c["programs"][0].update(copyright=[]), "title and copyright holders are required")
        refused(lambda c: c["programs"][0].update(title=""), "title and copyright holders are required")
        refused(lambda c: c["programs"][0]["files"][0].update(path=123), "inside the samples root")
        refused(
            lambda c: c["programs"][0]["shared_files"][0].update(git_blob_sha1="not-a-sha1"),
            "40-hex git_blob_sha1",
        )

    def test_verify_sources_accepts_matching_tree_and_checks_shared_files_and_file_kind(self) -> None:
        """verify_sources() must pass a matching tree and report shared_files, directories, and outside resolves."""
        main_bytes = b"int main(void) { return 0; }\n"
        shared_bytes = b"void helper(void) {}\n"
        synthetic = {
            "programs": [
                {
                    "id": "demo-app",
                    "files": [{"path": "demo/main.c", "git_blob_sha1": homebrew_corpus.git_blob_sha1(main_bytes)}],
                    "shared_files": [
                        {"path": "common/helper.c", "git_blob_sha1": homebrew_corpus.git_blob_sha1(shared_bytes)},
                    ],
                },
            ],
        }
        with tempfile.TemporaryDirectory(prefix="nk-corpus-verify-") as tmp:
            root = Path(tmp) / "samples"
            main_file = root / "demo" / "main.c"
            shared_file = root / "common" / "helper.c"
            main_file.parent.mkdir(parents=True)
            shared_file.parent.mkdir(parents=True)
            main_file.write_bytes(main_bytes)
            shared_file.write_bytes(shared_bytes)

            self.assertEqual(homebrew_corpus.verify_sources(synthetic, root), [])

            shared_file.write_bytes(b"tampered shared file")
            shared_diffs = homebrew_corpus.verify_sources(synthetic, root)
            self.assertEqual(len(shared_diffs), 1, shared_diffs)
            self.assertIn("common/helper.c", shared_diffs[0])
            self.assertIn("pinned", shared_diffs[0])
            shared_file.write_bytes(shared_bytes)

            main_file.unlink()
            main_file.mkdir()
            dir_diffs = homebrew_corpus.verify_sources(synthetic, root)
            self.assertEqual(len(dir_diffs), 1, dir_diffs)
            self.assertIn("demo/main.c", dir_diffs[0])
            self.assertIn("missing", dir_diffs[0])
            main_file.rmdir()
            main_file.write_bytes(main_bytes)

            outside = Path(tmp) / "outside.c"
            outside.write_bytes(main_bytes)
            real_resolve = Path.resolve

            def fake_resolve(path_obj: Path, strict: bool = False) -> Path:
                if path_obj.name == "main.c":
                    return real_resolve(outside, strict=strict)
                return real_resolve(path_obj, strict=strict)

            with patch.object(Path, "resolve", fake_resolve):
                escape_diffs = homebrew_corpus.verify_sources(synthetic, root)
            self.assertEqual(len(escape_diffs), 1, escape_diffs)
            self.assertIn("resolves outside the samples root", escape_diffs[0])

    def test_build_program_validates_id_toolchain_and_stages_isolated_make(self) -> None:
        """build_program() must guard unknown IDs and missing tools, stage shared files with clean env, and not overwrite."""
        makefile_bytes = b"all:\n"
        shared_bytes = b"/* shared */\n"
        synthetic_corpus = {
            "source": {"delivery": {"samples_root": "psp/sdk/samples"}},
            "programs": [
                {
                    "id": "demo-app",
                    "sample_dir": "demo",
                    "target": "demo",
                    "files": [
                        {"path": "demo/Makefile", "git_blob_sha1": homebrew_corpus.git_blob_sha1(makefile_bytes)},
                    ],
                    "shared_files": [
                        {"path": "common/helper.c", "git_blob_sha1": homebrew_corpus.git_blob_sha1(shared_bytes)},
                    ],
                },
            ],
        }
        with tempfile.TemporaryDirectory(prefix="nk-corpus-build-unit-") as tmp:
            pspdev = Path(tmp) / "pspdev"
            (pspdev / "bin").mkdir(parents=True)
            samples = pspdev / "psp" / "sdk" / "samples"
            (samples / "demo").mkdir(parents=True)
            (samples / "common").mkdir(parents=True)
            (samples / "demo" / "Makefile").write_bytes(makefile_bytes)
            (samples / "common" / "helper.c").write_bytes(shared_bytes)
            out = Path(tmp) / "out" / "demo.elf"

            with (
                patch.object(homebrew_corpus, "load_corpus", return_value=synthetic_corpus),
                patch.object(homebrew_corpus, "validate"),
            ):
                with self.assertRaisesRegex(homebrew_corpus.CorpusError, "unknown corpus program"):
                    homebrew_corpus.build_program("no-such-program", pspdev, out)

                (pspdev / "bin" / "psp-gcc").touch()
                with self.assertRaisesRegex(homebrew_corpus.CorpusError, "missing bin/psp-config"):
                    homebrew_corpus.build_program("demo-app", pspdev, out)

                (pspdev / "bin" / "psp-config").touch()
                expected_elf = b"\x7fELF-synthetic-demo"
                observed: dict[str, object] = {}

                def fake_run(cmd: list[str], *, cwd: Path, env: dict[str, str], check: bool, timeout: int) -> None:
                    observed["cmd"] = cmd
                    observed["check"] = check
                    observed["env"] = dict(env)
                    observed["shared_staged"] = (cwd.parent / "common" / "helper.c").read_bytes()
                    (cwd / "demo.elf").write_bytes(expected_elf)

                dirty_env = {
                    "MAKEFLAGS": "-j99",
                    "GNUMAKEFLAGS": "-k",
                    "MFLAGS": "-s",
                    "MAKEFILES": "extra.mk",
                }
                with (
                    patch.dict(os.environ, dirty_env, clear=False),
                    patch.object(homebrew_corpus, "_make_program", return_value="a-make") as make_program,
                    patch.object(homebrew_corpus.subprocess, "run", side_effect=fake_run),
                ):
                    homebrew_corpus.build_program("demo-app", pspdev, out)

                self.assertEqual(observed["cmd"], ["a-make", "demo.elf"])
                self.assertIs(observed["check"], True)
                self.assertEqual(observed["shared_staged"], shared_bytes)
                run_env = observed["env"]
                assert isinstance(run_env, dict)
                resolved_pspdev = pspdev.resolve()
                self.assertEqual(run_env.get("PSPDEV"), str(resolved_pspdev))
                self.assertTrue(str(run_env.get("PATH", "")).startswith(str(resolved_pspdev / "bin") + os.pathsep))
                make_program.assert_called_once_with(run_env["PATH"])
                for flag in dirty_env:
                    self.assertNotIn(flag, run_env)
                self.assertEqual(out.read_bytes(), expected_elf)

                with (
                    patch.object(homebrew_corpus, "_make_program", return_value="a-make"),
                    patch.object(homebrew_corpus.subprocess, "run", side_effect=fake_run),
                    self.assertRaises(FileExistsError),
                ):
                    homebrew_corpus.build_program("demo-app", pspdev, out)

    def test_main_cli_returns_zero_on_success_and_exits_nonzero_on_error(self) -> None:
        """CLI callers rely on exit code 0 on build success and non-zero exit with diagnostics on failure."""
        argv = ["homebrew_corpus.py", "build", "gu-cube", "--pspdev", "pspdev-dir", "--out", "out.elf"]
        stdout_buf = io.StringIO()
        with (
            patch.object(sys, "argv", argv),
            patch.object(homebrew_corpus, "build_program") as mock_build,
            redirect_stdout(stdout_buf),
        ):
            rc = homebrew_corpus.main()
        self.assertEqual(rc, 0)
        self.assertIn("Built gu-cube:", stdout_buf.getvalue())
        mock_build.assert_called_once_with("gu-cube", Path("pspdev-dir"), Path("out.elf"))

        stderr_buf = io.StringIO()
        with (
            patch.object(sys, "argv", argv),
            patch.object(homebrew_corpus, "build_program", side_effect=homebrew_corpus.CorpusError("bad pin")),
            redirect_stderr(stderr_buf),
            self.assertRaises(SystemExit) as ctx,
        ):
            homebrew_corpus.main()
        self.assertEqual(ctx.exception.code, 1)
        self.assertIn("homebrew corpus: bad pin", stderr_buf.getvalue())

    @unittest.skipUnless(os.environ.get(REQUIRED_ENV) == "1", "NOT_RUN: corpus build was not requested")
    def test_pinned_samples_build_to_guest_elfs(self) -> None:
        root = installed_samples_root()
        self.assertIsNotNone(root, "PSPDEV samples are not installed on this host")
        assert root is not None
        prefix = root.parents[2]
        sources = os.environ.get(SOURCES_ENV)
        with tempfile.TemporaryDirectory(prefix="nk-corpus-build-") as tmp:
            for program in self.corpus["programs"]:
                # The PSPDEV has its samples, and the repository has its own program. The sources of a pinned Git
                # repository must be fetched first, which no test does: such a program is named here and not skipped,
                # because the hosted step that asks for this test accepts no skip.
                fetched = program.get("source", homebrew_corpus.PROJECT_SOURCE) != homebrew_corpus.PROJECT_SOURCE
                if fetched and not sources:
                    print(f"NOT_RUN: {program['id']}: {SOURCES_ENV} names no folder the fetch command wrote",
                          file=sys.stderr)
                    continue
                with self.subTest(program=program["id"]):
                    output = Path(tmp) / (program["id"] + ".elf")
                    homebrew_corpus.build_program(program["id"], prefix, output, Path(sources) if sources else None)
                    header = output.read_bytes()[:20]
                    self.assertEqual(header[:6], b"\x7fELF\x01\x01")
                    self.assertEqual(int.from_bytes(header[18:20], "little"), 8)  # EM_MIPS


class CorpusRecordsTests(unittest.TestCase):
    def setUp(self) -> None:
        self.corpus = homebrew_corpus.load_corpus()
        self.provenance = PROVENANCE.read_text(encoding="utf-8")

    def test_provenance_lists_the_pin_and_every_program_file(self) -> None:
        source = self.corpus["source"]
        for pin in (source["commit"], source["delivery"]["archive_sha256"], source["delivery"]["release"],
                    source["license_blob_sha1"], source["license_expression"]):
            self.assertIn(pin, self.provenance)
        for program in self.corpus["programs"]:
            if program.get("source") != homebrew_corpus.PROJECT_SOURCE:
                origin = self.corpus["git_sources"][program["source"]] if "source" in program else source
                self.assertIn(origin["commit"], self.provenance)
                self.assertIn(origin["repository"], self.provenance)
            for entry in program["files"] + program["shared_files"]:
                if program.get("source") == homebrew_corpus.PROJECT_SOURCE:
                    self.assertIn(f"`{entry['path']}`", self.provenance)
                    continue
                self.assertIn(entry["git_blob_sha1"], self.provenance, entry["path"])
                self.assertIn(entry["upstream_path"], self.provenance, entry["path"])

    def test_credits_name_pspsdk_samples_and_the_corpus_page_lists_every_program(self) -> None:
        credits = CREDITS.read_text(encoding="utf-8")
        self.assertIn("tests/fixtures/homebrew_corpus/PROVENANCE.md", credits)
        page = COMPATIBILITY.read_text(encoding="utf-8")
        self.assertIn("## Homebrew corpus", page)
        for program in self.corpus["programs"]:
            row = next((line for line in page.splitlines() if line.startswith(f"| `{program['id']}` |")), None)
            self.assertIsNotNone(row, program["id"])
            assert row is not None
            self.assertTrue(row.rstrip(" |").endswith(f"| {program['expected']['status'].lower()}"), row)

    def test_a_recorded_pass_names_a_step_hosted_ci_still_runs(self) -> None:
        workflow = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")
        page = COMPATIBILITY.read_text(encoding="utf-8")
        measured = set()
        for program in self.corpus["programs"]:
            if program["expected"]["status"] == "PASS":
                evidence = program["expected"]["evidence"]
                self.assertIn(f"      - name: {evidence['gate']}\n", workflow)
                self.assertIn(evidence["run"], page)
                measured.add(program["id"])
        # Three hosted programs are what #2144 asks for.
        self.assertLessEqual({"gu-cube", "controller-basic", "audio-polyphonic"}, measured)

    def test_every_copyright_holder_is_credited(self) -> None:
        for program in self.corpus["programs"]:
            for holder in program["copyright"]:
                self.assertIn(holder, self.provenance, program["id"])


class CubeFrameChecksTests(unittest.TestCase):
    @staticmethod
    def write_frame(path: Path, left: int, *, background: bytes = CUBE_BACKGROUND,
                    row: bytes | None = None) -> None:
        pixels = bytearray(background * (WIDTH * HEIGHT))
        if row is None:
            # Two textured primary colors, with a gray ramp added to both faces.
            row = b"".join(bytes((i + 127, i, i)) if i < 32 else bytes((i, i, i + 127))
                           for i in range(64))
        for y in range(100, 164):
            start = (y * WIDTH + left) * 3
            pixels[start:start + len(row)] = row
        path.write_bytes(f"P6\n{WIDTH} {HEIGHT}\n255\n".encode("ascii") + pixels)

    def test_moving_textured_frames_pass(self) -> None:
        with TemporaryDirectory(prefix="nk-cube-frames-") as tmp:
            frames = [Path(tmp) / name for name in ("frame_v28.ppm", "frame_v36.ppm")]
            self.write_frame(frames[0], 200)
            self.write_frame(frames[1], 216)
            self.assertEqual(check_cube_frames(frames), (2, 5120, [4096, 0, 4096]))

    def test_wrong_background_and_static_texture_are_refused(self) -> None:
        with TemporaryDirectory(prefix="nk-cube-mutant-") as tmp:
            frames = [Path(tmp) / name for name in ("frame_v28.ppm", "frame_v36.ppm")]
            for frame in frames:
                self.write_frame(frame, 200)
            with self.assertRaisesRegex(ValueError, "did not move"):
                check_cube_frames(frames)
            self.write_frame(frames[1], 216, background=b"\x00\x00\x00")
            with self.assertRaisesRegex(ValueError, "only 1 of 2 captures"):
                check_cube_frames(frames)

    def test_moving_arbitrary_colors_and_one_face_color_are_refused(self) -> None:
        with TemporaryDirectory(prefix="nk-cube-colors-") as tmp:
            frames = [Path(tmp) / name for name in ("frame_v28.ppm", "frame_v36.ppm")]
            arbitrary = b"".join(bytes((i, i * 2, 255)) for i in range(64))
            for frame, left in zip(frames, (200, 216), strict=True):
                self.write_frame(frame, left, row=arbitrary)
            with self.assertRaisesRegex(ValueError, "only 0 of 2 captures"):
                check_cube_frames(frames)
            red_only = b"".join(bytes((i + 127, i, i)) for i in range(64))
            for frame, left in zip(frames, (200, 216), strict=True):
                self.write_frame(frame, left, row=red_only)
            with self.assertRaisesRegex(ValueError, "fewer than two textured primary face colors"):
                check_cube_frames(frames)


def picture(drawn: int, shade: int = 255, *, offset: int = 0, background: int = 0) -> bytes:
    """A 480x272 picture on ``background`` with ``drawn`` grey pixels starting at ``offset``."""
    start = bytes((background,)) * 3 * offset + bytes((shade,)) * 3 * drawn
    return start.ljust(3 * WIDTH * HEIGHT, bytes((background,)))


class SmokeCheckTests(unittest.TestCase):
    """What each smoke check accepts from a run, and the boundary it names when it does not."""

    PRESS = ("ctrl_read: vcount=2 guest read scripted 0x0000 (latched 1 samples since vblank 1)\n"
             "ctrl_read: vcount=10 guest read scripted 0x4000 (latched 1 samples since vblank 10)\n"
             "ctrl_read: vcount=20 guest read scripted 0x0000 (latched 1 samples since vblank 20)\n")
    SAVE = ("savedata: SAVE stick/A/DATA.BIN (8 bytes)\n"
            "SavedataUpdate: FINISHED result=0x00000000 written to 0x09fbf7bc\n")
    LOAD = ("savedata: LOAD stick/A (8 bytes) -> buf=0x089321e0 cap=32 first=73636f72\n"
            "SavedataUpdate: FINISHED result=0x00000000 written to 0x09fbf7bc\n")

    def refused(self, boundary: str, check, evidence) -> homebrew_corpus.SmokeFailure:
        with self.assertRaises(homebrew_corpus.SmokeFailure) as caught:
            check(evidence)
        self.assertEqual(caught.exception.boundary, boundary)
        return caught.exception

    def test_a_blank_or_missing_picture_is_not_a_frame(self) -> None:
        check, evidence = homebrew_corpus.check_nonblank_frame, homebrew_corpus.RunEvidence
        self.refused("BLANK_PICTURE", check, evidence("", {}))
        self.refused("BLANK_PICTURE", check, evidence("", {2: picture(0), 4: picture(WIDTH * HEIGHT)}))
        self.refused("BLANK_PICTURE", check, evidence("", {2: picture(199)}))
        self.assertEqual(check(evidence("", {2: picture(0), 4: picture(200)})), "200 drawn pixels")

    def test_input_counts_only_when_the_press_changed_a_still_picture(self) -> None:
        check, evidence = homebrew_corpus.check_scripted_input, homebrew_corpus.RunEvidence
        idle, torn, held = picture(300), picture(150), picture(500)
        still = {2: idle, 4: idle, 6: torn, 8: idle, 10: idle}
        self.assertEqual(check(evidence(self.PRESS, still | {12: held, 14: held, 16: idle, 22: idle})),
                         "2 of 3 pictures changed while the button was held")
        self.refused("PRESS_NOT_READ", check, evidence(self.PRESS.splitlines()[0] + "\n", still))
        # Nothing new while it is held, whatever changes after the release; and a torn picture is not news.
        self.refused("PICTURE_UNCHANGED", check, evidence(self.PRESS, still | {12: idle, 14: torn, 22: held}))
        self.refused("PICTURE_UNCHANGED", check, evidence(self.PRESS, still))
        # Half-drawn pictures never seen before the press still do not count as a change.
        new_torn, blank = picture(100), picture(0)
        unchanged = self.refused("PICTURE_UNCHANGED", check,
                                 evidence(self.PRESS, still | {12: new_torn, 14: blank, 16: idle}))
        self.assertIn("only 0 of 3", unchanged.detail)
        # Most pictures before the press may be half drawn, as long as the fullest appears at least twice
        # and the others only lack pixels it has.
        mostly_torn = {2: picture(100), 4: idle, 6: picture(150), 8: picture(200), 10: idle}
        self.assertEqual(check(evidence(self.PRESS, mostly_torn | {12: held, 14: held, 16: idle})),
                         "2 of 3 pictures changed while the button was held")
        # A different colour at already-drawn positions counts as a change.
        recoloured = picture(300, shade=128)
        self.assertEqual(check(evidence(self.PRESS, still | {12: recoloured, 14: recoloured, 16: idle})),
                         "2 of 3 pictures changed while the button was held")
        # Too few pictures, only one complete picture, or extra/moved pixels are refused with both counts.
        too_few = self.refused("PICTURE_NOT_STILL", check, evidence(self.PRESS, {2: idle, 4: idle, 6: idle}))
        self.assertIn("3 pictures before the press (3 the same)", too_few.detail)
        once = self.refused("PICTURE_NOT_STILL", check,
                            evidence(self.PRESS, {2: picture(100), 4: picture(150), 6: idle, 8: picture(200), 10: blank}))
        self.assertIn("1 of 5 matched the fullest, 0 had pixels it lacked", once.detail)
        moving = {vblank: picture(300 + vblank) for vblank in range(2, 20, 2)}
        growing = self.refused("PICTURE_NOT_STILL", check, evidence(self.PRESS, moving))
        self.assertIn("1 of 5 matched the fullest, 0 had pixels it lacked", growing.detail)
        shifted = picture(300, offset=50)
        extra = self.refused("PICTURE_NOT_STILL", check,
                             evidence(self.PRESS, {2: idle, 4: idle, 6: shifted, 8: idle, 10: idle}))
        self.assertIn("4 of 5 matched the fullest, 1 had pixels it lacked", extra.detail)
        alternating = self.refused("PICTURE_NOT_STILL", check,
                                   evidence(self.PRESS, {2: idle, 4: shifted, 6: idle, 8: shifted}))
        self.assertIn("2 of 4 matched the fullest, 2 had pixels it lacked", alternating.detail)
        # Non-black background behaves the same way.
        grey_idle, grey_torn, grey_held = (picture(n, background=128) for n in (300, 150, 500))
        grey_before = {2: grey_torn, 4: grey_idle, 6: picture(100, background=128), 8: grey_torn, 10: grey_idle}
        self.assertEqual(check(evidence(self.PRESS, grey_before | {12: grey_held, 14: grey_held, 16: grey_idle})),
                         "2 of 3 pictures changed while the button was held")
        self.refused("PICTURE_UNCHANGED", check,
                     evidence(self.PRESS, grey_before | {12: picture(50, background=128), 14: grey_idle}))

    def test_silence_is_not_audio_output(self) -> None:
        def log(silent: int, peak: int) -> str:
            return (f"AUDIODUMP: mix.wav rate=44100 channels=2 frames=44100 seconds=1.000 silent_frames={silent} "
                    f"clipped_samples=0 peak={peak} dropped_frames=0\n")

        check, evidence = homebrew_corpus.check_audio_output, homebrew_corpus.RunEvidence
        self.assertEqual(check(evidence(log(22050, 900))), "0.50 s of sound, peak 900")
        self.refused("SILENT", check, evidence(log(44100, 0)))
        self.refused("SILENT", check, evidence(log(44000, 900)))
        self.refused("NO_AUDIO_MIX", check, evidence("AUDIODUMP: writing device mix to mix.wav (44100Hz)\n"))

    def test_hosted_samples_reject_an_unchanged_picture_and_silence(self) -> None:
        programs = {p["id"]: p for p in homebrew_corpus.load_corpus()["programs"]}
        silent = "AUDIODUMP: mix.wav rate=44100 channels=2 frames=44100 silent_frames=44100 peak=0 dropped_frames=0\n"
        evidence = homebrew_corpus.RunEvidence(self.PRESS + silent, dict.fromkeys(range(2, 20, 2), picture(300)))
        for name, boundary in (("controller-basic", "PICTURE_UNCHANGED"), ("audio-polyphonic", "SILENT")):
            with self.subTest(name), tempfile.TemporaryDirectory() as tmp:
                host = homebrew_corpus.SmokeHost(Path(tmp), Path(tmp), None, sys.executable)
                with patch.object(homebrew_corpus, "_play", return_value=evidence):
                    result = homebrew_corpus.smoke_program(host, programs[name])
                self.assertEqual((result["status"], result.get("boundary")), ("FAIL", boundary))

    def test_a_save_must_be_stored_and_then_loaded_back(self) -> None:
        check = homebrew_corpus.check_save_round_trip
        with tempfile.TemporaryDirectory(prefix="nk-corpus-save-") as tmp:
            stored = Path(tmp) / "DATA.BIN"
            stored.write_bytes(b"score: 1")

            def evidence(log: str, files: list[Path] | None = None) -> homebrew_corpus.RunEvidence:
                return homebrew_corpus.RunEvidence(log, {}, [stored] if files is None else files)

            self.assertEqual(check(evidence(self.SAVE + self.LOAD)),
                             "8 bytes saved and stored; the load has the same size and first 4 bytes")
            self.refused("NOT_SAVED", check, evidence(""))
            self.refused("NOT_SAVED", check, evidence(self.LOAD))
            self.refused("NOT_READ_BACK", check, evidence(self.SAVE))
            self.refused("NOT_READ_BACK", check, evidence(self.SAVE + self.LOAD.splitlines()[0] + "\n"))
            self.refused("0x80110307", check, evidence(
                self.SAVE + "SavedataUpdate: FINISHED result=0x80110307 written to 0x09fbf7bc\n"))
            self.refused("SAVE_FILE_MISSING", check, evidence(self.SAVE + self.LOAD, []))
            self.refused("SAVE_DIFFERS", check, evidence(self.SAVE.replace("(8 bytes)", "(9 bytes)") + self.LOAD))
            stored.write_bytes(b"other: 1")
            self.refused("SAVE_DIFFERS", check, evidence(self.SAVE + self.LOAD))
            stored.write_bytes(bytes(8))
            self.refused("SAVE_DIFFERS", check, evidence(self.SAVE + self.LOAD.replace("73636f72", "00000000")))

    def test_a_stopped_run_names_the_runtime_s_boundary(self) -> None:
        boundary = homebrew_corpus.runtime_boundary
        self.assertIsNone(boundary("BOOT_EVENT phase=init public_safe=1\n"))
        self.assertEqual(boundary("HLE: unimplemented nid 0x2bcec83e (sceHprmPeekCurrentKey) (thread uid 0x111)\n"),
                         "sceHprmPeekCurrentKey")
        self.assertEqual(boundary("SEMANTIC_BOUNDARY: guest-deadlock; no thread can run\n"), "guest-deadlock")
        # The stop event names what ended the run, over a limit that was only reported before it.
        event = "BOOT_EVENT phase=stop reason=semantic-boundary boundary="
        self.assertEqual(boundary(f"WINDOW_UNAVAILABLE: window-unavailable: no window\n{event}window-unavailable\n"),
                         "window-unavailable")
        self.assertEqual(boundary(f"{event}display-unsupported\nSEMANTIC_BOUNDARY: ge-limit; reported\n"
                                  f"{event}guest-deadlock issue=3382\n"), "guest-deadlock")
        # An import keeps the name the program imports it by; the event writes it in lower case.
        self.assertEqual(boundary("UNSUPPORTED_IMPORT: sceExampleCall is not served; the run stops here (#308)\n"
                                  f"{event}unsupported-import-sceexamplecall issue=308\n"), "sceExampleCall")
        self.assertEqual(homebrew_corpus.named_code("[PLAYER] HOMEBREW_FOLDER_UNSUPPORTED: WRONG.PBP"),
                         "HOMEBREW_FOLDER_UNSUPPORTED")
        self.assertIsNone(homebrew_corpus.named_code("[PLAYER] SOMETHING_ELSE happened"))


class SmokeResultTests(unittest.TestCase):
    """A result is judged against what the corpus expects, and never silently skipped."""

    def smoke(self, expected: dict[str, object], outcome: object) -> tuple[int, str, dict[str, object]]:
        corpus = homebrew_corpus.load_corpus()
        program = corpus["programs"][0]
        program["expected"], program["smoke_checks"] = expected, ["first_frame", "nonblank_frame"]
        printed = io.StringIO()
        with (tempfile.TemporaryDirectory(prefix="nk-corpus-result-") as tmp, redirect_stdout(printed),
              patch.object(homebrew_corpus, "load_corpus", return_value=corpus),
              patch.object(homebrew_corpus, "validate"),
              patch.object(homebrew_corpus, "host_problems", return_value=[]),
              patch.object(homebrew_corpus, "_make_program", return_value="a-make"),
              patch.object(homebrew_corpus, "_run_stage", return_value=""),
              patch.object(homebrew_corpus, "_play", side_effect=[outcome])):
            status = homebrew_corpus.smoke([program["id"]], Path(tmp), Path(tmp) / "work", None)
            result = json.loads((Path(tmp) / "work" / program["id"] / "result.json").read_text(encoding="utf-8"))
        return status, printed.getvalue(), result

    def test_results_follow_the_expected_status(self) -> None:
        unmeasured: dict[str, object] = {"status": "UNMEASURED", "issue": None}
        known: dict[str, object] = {"status": "KNOWN_FAIL", "issue": 5678, "boundary": "sceHprmPeekCurrentKey"}
        good = homebrew_corpus.RunEvidence("", {2: picture(300)})

        def stop(boundary: str) -> homebrew_corpus.SmokeFailure:
            return homebrew_corpus.SmokeFailure("first_frame", boundary, "the run ended")

        cases: tuple[tuple[dict[str, object], object, int, str], ...] = (
            (unmeasured, good, 0, "PASS"),
            (unmeasured, stop("guest-deadlock"), 1, "FAIL"),
            (unmeasured, homebrew_corpus.RunEvidence(""), 1, "FAIL"),
            (known, stop("sceHprmPeekCurrentKey"), 0, "KNOWN_FAIL"),
            (known, stop("guest-deadlock"), 1, "FAIL"),
            (known, good, 1, "UNEXPECTED_PASS"),
            # The host's fault, whatever the corpus expects of the program: neither its pass nor its failure.
            (unmeasured, stop("window-unavailable"), 2, "BLOCKED"),
            (known, stop("window-unavailable"), 2, "BLOCKED"),
            ({"status": "KNOWN_FAIL", "issue": 5678}, stop("RUN_FAILED"), 1, "FAIL"),
            (unmeasured, ValueError("two images"), 1, "FAIL"),
        )
        for expected, outcome, status, word in cases:
            with self.subTest(expected=expected["status"], word=word):
                code, printed, result = self.smoke(expected, outcome)
                self.assertEqual((code, result["status"]), (status, word))
                self.assertIn(f"program=gu-cube status={word}", printed)
                self.assertEqual(result["as_expected"], status == 0)
                if "boundary" in result:
                    self.assertIn(f"boundary={result['boundary']} issue={expected['issue']}", printed)

    def test_a_smoke_uses_either_make_and_names_both_when_there_is_none(self) -> None:
        """#6055: the check of the host and the build of the project's own tools ask for Make as the build of a
        program does. Failing before: both knew only "make"."""
        def problems(on_path: set[str]) -> list[str]:
            with (patch.object(sys, "platform", "linux"),
                  patch.object(homebrew_corpus, "linux_pidfds_available", return_value=True),
                  patch.object(homebrew_corpus.shutil, "which",
                               side_effect=lambda tool, path=None: tool if tool in on_path else None)):
                return [problem for problem in homebrew_corpus.host_problems(Path("none")) if "on PATH" in problem]

        for make in ("make", "mingw32-make"):
            self.assertEqual(problems({make, "gcc"}), [], make)
        self.assertEqual(problems(set()), ["mingw32-make or make on PATH", "gcc on PATH"])

        found, stages = {"make": None, "mingw32-make": "somewhere/mingw32-make"}, []
        with (tempfile.TemporaryDirectory(prefix="nk-corpus-tools-") as tmp, redirect_stdout(io.StringIO()),
              patch.object(homebrew_corpus, "host_problems", return_value=[]),
              patch.object(homebrew_corpus.shutil, "which",
                           side_effect=lambda tool, path=None: found.get(tool, tool)),
              patch.object(homebrew_corpus, "_run_stage", side_effect=lambda stage, argv, *_, **__: stages.append(argv)),
              patch.object(homebrew_corpus, "smoke_program", return_value={
                  "as_expected": True, "program": "gu-cube", "status": "PASS", "checks": {}})):
            self.assertEqual(homebrew_corpus.smoke(["gu-cube"], Path(tmp), Path(tmp) / "work", None), 0)
        self.assertEqual([argv[0] for argv in stages], ["somewhere/mingw32-make"])

    def test_one_program_s_fault_leaves_the_others_their_results(self) -> None:
        """An error of the smoke itself is a named failure, and it outranks a later BLOCKED."""
        blocked = homebrew_corpus.SmokeFailure("first_frame", "window-unavailable", "no window")
        printed = io.StringIO()
        with (tempfile.TemporaryDirectory(prefix="nk-corpus-fault-") as tmp, redirect_stdout(printed),
              patch.object(homebrew_corpus, "host_problems", return_value=[]),
              patch.object(homebrew_corpus, "_make_program", return_value="a-make"),
              patch.object(homebrew_corpus, "_run_stage", return_value=""),
              patch.object(homebrew_corpus, "_play", side_effect=[ValueError("two images"), blocked])):
            work = Path(tmp) / "work"
            self.assertEqual(homebrew_corpus.smoke(["gu-cube", "controller-basic"], Path(tmp), work, None), 1)
            first, second = (json.loads((work / name / "result.json").read_text(encoding="utf-8"))
                             for name in ("gu-cube", "controller-basic"))
            self.assertIn("Traceback", (work / "gu-cube" / "error.txt").read_text(encoding="utf-8"))
        self.assertEqual((first["status"], first["stage"], first["boundary"]), ("FAIL", "smoke", "SMOKE_ERROR"))
        self.assertIn("ValueError: two images", first["detail"])
        self.assertEqual((second["status"], second["boundary"]), ("BLOCKED", "window-unavailable"))

    def test_a_host_that_cannot_run_the_smoke_is_blocked_not_passed(self) -> None:
        printed = io.StringIO()
        with (tempfile.TemporaryDirectory(prefix="nk-corpus-host-") as tmp, redirect_stdout(printed),
              patch.dict(os.environ, {"DISPLAY": "", "WAYLAND_DISPLAY": ""})):
            self.assertEqual(homebrew_corpus.smoke(["gu-cube"], Path(tmp), Path(tmp) / "work", None), 2)
            self.assertFalse((Path(tmp) / "work").exists())
        self.assertRegex(printed.getvalue(), r"^HOMEBREW_SMOKE status=BLOCKED needs=")

    def test_a_smoke_never_reuses_an_old_result_or_a_missing_source(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-corpus-reuse-") as tmp:
            (Path(tmp) / "gu-cube").mkdir()
            with self.assertRaisesRegex(homebrew_corpus.CorpusError, "already holds a result"):
                homebrew_corpus.smoke(["gu-cube"], Path(tmp), Path(tmp), None)
            with self.assertRaisesRegex(homebrew_corpus.CorpusError, "needs --sources"):
                homebrew_corpus.smoke(["savedata-utility"], Path(tmp), Path(tmp), None)


class SmokePlayTests(unittest.TestCase):
    """_play takes evidence only from a run whose every stage ended as it must."""

    FRAME = "BOOT_EVENT phase=first_frame source=gpu presented=1\n"
    END = "BOOT_EVENT phase=exit_at_vblank vblanks=240 (SR_EXIT_AT_VBLANK=240)\n"
    ROUTE = "ROUTE_OK: 4 steps completed by vblank 62\n"

    def play(self, log: str, *, launch: int = 0, package: int = 0) -> homebrew_corpus.RunEvidence:
        """Play controller-basic with every command faked: the run leaves ``log`` and ends with ``launch``."""
        program = homebrew_corpus._program(homebrew_corpus.load_corpus(), "controller-basic")
        disc_id = "XABC12345"

        def fake_session(argv: list[str | Path], env: dict[str, str], *, timeout: int) -> homebrew_corpus.SessionResult:
            args = [str(item) for item in argv]
            output, status = "", 0
            if "--stage-only" in args:
                output, status = f"Disc ID: {disc_id}, Title: {program['title']}, Supported: 0\n", 3
                profile = user / "experimental" / disc_id / "profile.json"
                profile.parent.mkdir(parents=True)
                profile.write_text(json.dumps({"manifest": {"id": "demo"}}), encoding="utf-8")
                (user / "discs" / disc_id).mkdir(parents=True)
                (user / "discs" / disc_id / "demo.iso").touch()
            elif "--build-package" in args:
                output, status = "PACKAGE_BUILD_ROUTE status=PASS\n", package
            elif "--validate-package" in args:
                output = "PACKAGE_STATUS=OK\n"
            elif "--launch-index=0" in args:
                (user / "logs").mkdir()
                (user / "logs" / f"game-{disc_id}-last.txt").write_text(log, encoding="utf-8")
                frames = user / "packages" / disc_id
                frames.mkdir(parents=True)
                (frames / "frame_v2.ppm").write_bytes(b"P6\n%d %d\n255\n" % (WIDTH, HEIGHT) + picture(300))
                status = launch
            return homebrew_corpus.SessionResult(output, status, False, False)

        with (tempfile.TemporaryDirectory(prefix="nk-corpus-play-") as tmp,
              patch.object(homebrew_corpus, "run_session", side_effect=fake_session)):
            folder = Path(tmp) / "work" / program["id"]
            user = folder / "user"
            folder.mkdir(parents=True)
            host = homebrew_corpus.SmokeHost(Path(tmp) / "pspdev", folder.parent, None, sys.executable)
            return homebrew_corpus._play(host, program, folder)

    def test_a_finished_run_gives_its_log_and_pictures(self) -> None:
        evidence = self.play(self.FRAME + self.ROUTE + self.END)
        self.assertEqual((evidence.log, evidence.frames), (self.FRAME + self.ROUTE + self.END, {2: picture(300)}))

    def test_a_limit_seen_late_still_ends_the_run(self) -> None:
        late = self.FRAME + self.ROUTE + self.END.replace("vblanks=240", "vblanks=241")
        self.assertEqual(self.play(late).log, late)

    def test_a_run_that_did_not_finish_is_no_evidence(self) -> None:
        stop = "BOOT_EVENT phase=stop reason=semantic-boundary boundary=window-unavailable\n"
        good = self.FRAME + self.ROUTE + self.END
        cases: tuple[tuple[str, str, dict[str, int], str, str], ...] = (
            ("no frame", self.ROUTE + self.END, {}, "first_frame", "NO_FRAME"),
            ("ended early", self.FRAME + self.ROUTE, {}, "first_frame", "ENDED_EARLY"),
            ("another length", good.replace("240", "24"), {}, "first_frame", "ENDED_EARLY"),
            ("under its limit", good.replace("vblanks=240", "vblanks=239"), {}, "first_frame", "ENDED_EARLY"),
            ("pad steps left", self.FRAME + self.END, {}, "scripted_input", "ROUTE_INCOMPLETE"),
            ("launch status", good, {"launch": 1}, "first_frame", "RUN_FAILED"),
            ("no log", "", {}, "first_frame", "RUN_FAILED"),
            ("no window", stop, {"launch": 1}, "first_frame", "window-unavailable"),
            ("stage status", good, {"package": 1}, "compile", "UNNAMED_FAILURE"),
        )
        for name, log, statuses, stage, boundary in cases:
            with self.subTest(name), self.assertRaises(homebrew_corpus.SmokeFailure) as caught:
                self.play(log, **statuses)
            self.assertEqual((caught.exception.stage, caught.exception.boundary), (stage, boundary))


class CorpusRuntimeSmokeTests(unittest.TestCase):
    def run_phase(self, phase: str, argv: list[str | Path], env: dict[str, str],
                  *, timeout: int = 120, exit_code: int = 0) -> str:
        result = homebrew_corpus.run_session(argv, env, timeout=timeout)
        output: str = result.output
        self.assertFalse(result.timed_out, f"{phase} timed out after {timeout}s\n{output[-6000:]}")
        self.assertFalse(result.leaked, f"{phase} exited with live session members\n{output[-6000:]}")
        self.assertEqual(result.returncode, exit_code, f"{phase}\n{output[-6000:]}")
        return output

    @unittest.skipUnless(sys.platform.startswith("linux"), "NOT_RUN: Linux session cleanup test")
    def test_timed_out_phase_stops_another_process_group(self) -> None:
        self.check_phase_cleanup("timeout", AssertionError, "fixture phase timed out")

    @unittest.skipUnless(sys.platform.startswith("linux"), "NOT_RUN: Linux session cleanup test")
    def test_phase_cleanup_keeps_session_after_early_exit_and_interrupt(self) -> None:
        with self.subTest(mode="early-exit"):
            self.check_phase_cleanup("early-exit", AssertionError, "fixture phase exited with live session members")
        # A shell can start its background jobs (CI's quick test lanes) with SIGINT ignored, and this
        # process inherits that. The interrupt needs the handler a terminal gives.
        previous = signal.signal(signal.SIGINT, signal.default_int_handler)
        self.addCleanup(signal.signal, signal.SIGINT, previous)
        with self.subTest(mode="interrupt"):
            self.check_phase_cleanup("interrupt", KeyboardInterrupt, "")

    def check_phase_cleanup(self, mode: str, error: type[BaseException], message: str) -> None:
        if not homebrew_corpus.linux_pidfds_available():
            self.skipTest("NOT_RUN: Linux pidfds are unavailable")
        # The leader and its child can exit naturally after the bounded wait,
        # even if the cleanup under test leaves a process alive.
        code = """
import os
from pathlib import Path
import signal
import sys
import time

marker, stop, mode = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3]
caller = int(sys.argv[4])
child = os.fork()
if child == 0:
    os.setpgid(0, 0)
    ready = marker.with_suffix(".tmp")
    ready.write_text(f"{os.getpid()} {os.getpgrp()} {os.getsid(0)}")
    ready.replace(marker)
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline and not stop.exists():
        time.sleep(0.02)
else:
    if mode == "timeout":
        os.waitpid(child, 0)
    else:
        deadline = time.monotonic() + 5
        while not marker.exists() and time.monotonic() < deadline:
            time.sleep(0.02)
        if mode == "interrupt" and marker.exists() and os.getppid() == caller:
            fd = os.pidfd_open(caller)
            try:
                if os.getppid() == caller:
                    signal.pidfd_send_signal(fd, signal.SIGINT)
            finally:
                os.close(fd)
        os._exit(0)
"""
        with TemporaryDirectory(prefix="nk-cube-session-") as tmp:
            marker, stop = Path(tmp) / "child", Path(tmp) / "stop"
            try:
                with self.assertRaisesRegex(error, message):
                    self.run_phase(
                        "fixture phase", [sys.executable, "-c", code, marker, stop, mode, str(os.getpid())],
                        dict(os.environ), timeout=2 if mode == "timeout" else 8,
                    )
                pid, group, session = map(int, marker.read_text(encoding="utf-8").split())
                self.assertEqual(pid, group)
                self.assertNotEqual(group, session)
                with suppress(ProcessLookupError):
                    fd = os.pidfd_open(pid)
                    try:
                        if os.getsid(pid) == session:
                            watcher = select.poll()
                            watcher.register(fd, select.POLLIN)
                            stopped = bool(watcher.poll(0))
                            stop.touch()
                            self.assertTrue(watcher.poll(2000), "fixture child did not stop")
                            self.assertTrue(stopped, "child in another process group survived")
                    finally:
                        os.close(fd)
            finally:
                stop.touch()

    @unittest.skipUnless(
        os.environ.get(RUNTIME_REQUIRED_ENV) == "1",
        f"NOT_RUN: opt in with {RUNTIME_REQUIRED_ENV}=1 on a Linux Vulkan display",
    )
    def test_gu_cube_runtime_smoke(self) -> None:
        """Go from the pinned PSPDEV sample to a changing cube in real player presents."""
        self.assertTrue(sys.platform.startswith("linux"), "gu-cube smoke requires Linux host PSPDEV")
        self.assertTrue(homebrew_corpus.linux_pidfds_available(),
                        "gu-cube smoke requires Linux pidfds to clean up its build and runtime children")
        samples = installed_samples_root()
        self.assertIsNotNone(samples, "gu-cube smoke requires the locked PSPDEV installation")
        assert samples is not None
        pspdev = samples.parents[2]
        make = homebrew_corpus._find_make()
        self.assertIsNotNone(make, "gu-cube smoke needs mingw32-make or make on PATH")
        assert make is not None
        self.assertIsNotNone(shutil.which("gcc"), "gu-cube smoke needs gcc on PATH")
        for tool in ("mksfoex", "pack-pbp"):
            self.assertTrue((pspdev / "bin" / tool).is_file(), f"PSPDEV is missing bin/{tool}")
        self.assertTrue(os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY"),
                        "gu-cube smoke needs a real Vulkan presentation surface (Xvfb works)")
        self.assertNotIn(os.environ.get("SDL_VIDEODRIVER"), ("dummy", "offscreen"),
                         "gu-cube smoke needs a windowed SDL video driver")
        python = shutil.which(os.environ.get("PYTHON") or sys.executable)
        self.assertIsNotNone(python, "PYTHON must name a runnable CPython 3.14 or 3.15")
        assert python is not None

        with TemporaryDirectory(prefix="nk-gu-cube-smoke-") as tmp:
            root = Path(tmp)
            child_tmp = root / "tmp"
            child_tmp.mkdir()
            # Limit the route to its new profiles, build and caches. Ignore inherited runtime
            # debug knobs that could alter rendering or direct a child to another profile.
            env = {key: value for key, value in os.environ.items()
                   if not key.startswith(("NK_", "NAKAGAWA_", "SR_")) or key == "SR_SOURCE_COMMIT"}
            for key in ("MAKEFLAGS", "GNUMAKEFLAGS", "MFLAGS", "MAKEFILES"):
                env.pop(key, None)
            env.update(
                PYTHON=python,
                TMPDIR=str(child_tmp),
                XDG_CONFIG_HOME=str(root / "config"),
                XDG_DATA_HOME=str(root / "data"),
                XDG_CACHE_HOME=str(root / "cache"),
                XDG_STATE_HOME=str(root / "state"),
                NK_BUILD_ROOT=str(root / "runtime-build"),
                SDL_AUDIODRIVER="dummy",
            )
            stage_env = env | {"SDL_VIDEODRIVER": "dummy"}
            elf = root / "cube.elf"
            # End the whole build session before the CLI's own 180 s Make timeout.
            self.run_phase("build the pinned gu-cube ELF",
                           [python, ROOT / "tools" / "homebrew_corpus.py", "build", "gu-cube",
                            "--pspdev", pspdev, "--out", elf], env, timeout=120)
            sfo = root / "PARAM.SFO"
            eboot = root / "GUCUBE" / "EBOOT.PBP"
            eboot.parent.mkdir()
            self.run_phase("create the homebrew SFO", [pspdev / "bin" / "mksfoex", "Cube Sample", sfo], env)
            self.run_phase("package the pinned ELF", [pspdev / "bin" / "pack-pbp", eboot, sfo,
                           "NULL", "NULL", "NULL", "NULL", "NULL", elf, "NULL"], env)
            expected_pbp = eboot.read_bytes()
            wrong = root / "wrong" / "GUCUBE" / "WRONG.PBP"
            wrong.parent.mkdir(parents=True)
            shutil.copyfile(eboot, wrong)
            self.assertEqual(wrong.read_bytes(), expected_pbp)

            tools = root / "tools"
            self.run_phase("build native test entry points",
                           [make, "-j4", "CC=gcc", f"BUILD_ROOT={tools}", "player",
                            "package-builder-test-bin", "player-state-test-bin"], stage_env, timeout=600)
            player = tools / "nakagawa_player"
            wrong_user = root / "wrong-profile"
            wrong_user.mkdir()
            wrong_log = self.run_phase(
                "refuse the byte-identical wrong basename",
                [player, f"--user-data-root={wrong_user}", f"--iso={wrong}", "--stage-only"],
                stage_env, exit_code=1,
            )
            self.assertIn("HOMEBREW_FOLDER_UNSUPPORTED", wrong_log)
            self.assertIn("WRONG.PBP", wrong_log)
            self.assertEqual(wrong.read_bytes(), expected_pbp)
            self.assertFalse((wrong_user / "library.json").exists())
            for folder in ("discs", "experimental", "packages"):
                self.assertEqual(list((wrong_user / folder).glob("*")), [])

            user = root / "user"
            user.mkdir()
            imported = self.run_phase(
                "import the standard EBOOT.PBP",
                [player, f"--user-data-root={user}", f"--iso={eboot}", "--stage-only"],
                stage_env, exit_code=3,  # Experimental import stops at the title list.
            )
            found = re.search(r"Disc ID: (X[A-Z]{3}\d{5}), Title: Cube Sample, Supported: 0", imported)
            self.assertIsNotNone(found, imported)
            assert found is not None
            disc_id = found[1]
            profile = json.loads((user / "experimental" / disc_id / "profile.json").read_text(encoding="utf-8"))
            manifest = profile["manifest"]
            self.assertEqual(manifest["verification_profile"], "experimental-unverified")
            self.assertEqual(manifest["display_name"], "Cube Sample")
            disc = user / "discs" / disc_id
            iso, = disc.glob("*.iso")
            view = disc / f"{disc_id}.ms0" / "PSP" / "GAME" / "GUCUBE" / "EBOOT.PBP"
            self.assertEqual(view.read_bytes(), expected_pbp)
            self.assertEqual(eboot.read_bytes(), expected_pbp)

            # Like the production package-route tests, stage the record ADD TO LIBRARY writes,
            # then use the native BUILD PACKAGE harness and production package validator.
            title_id = manifest["id"]
            (user / "library.json").write_text(json.dumps({
                "schema_version": 1,
                "games": [{
                    "disc_id": disc_id, "title_id": title_id, "title_name": "Cube Sample",
                    "is_experimental": True, "selected_executable": "EBOOT.BIN", "iso_path": str(iso),
                }],
            }), encoding="utf-8")
            # Frame pacing off: with it on, the runtime drops a present that comes outside its
            # host-time output slot, and the frame capture armed for it. On a slow machine that
            # can take every capture after the resume (#5526).
            (user / "config").mkdir(exist_ok=True)
            (user / "config" / "settings.json").write_text(
                json.dumps({"schema_version": 2, "fps_cap": 0}), encoding="utf-8")
            package = user / "packages" / disc_id
            self.assertFalse(package.exists())
            built = self.run_phase(
                "build the AOT package",
                [tools / "test_package_builder", "--build-package", ROOT, user, disc_id, user / "logs"],
                stage_env, timeout=960,
            )
            self.assertIn("PACKAGE_BUILD_ROUTE status=PASS", built)
            self.assertIn("Package checked and ready:", built, "the fresh profile must compile its package")
            validated = self.run_phase(
                "validate the built package",
                [tools / "test_player_state", "--validate-package", user, disc_id, title_id, "1", "EBOOT.BIN"],
                stage_env,
            )
            self.assertIn("PACKAGE_STATUS=OK", validated)
            self.assertEqual(list(package.glob("frame_v*.ppm")), [])

            launch_env = env | {
                "SR_WINDOW_HIDDEN": "1",
                "SR_DETERMINISTIC_CLOCK": "1",
                "SR_FBSNAP": "8",
                "SR_FBSNAP_WINDOWS": "28-130",
                "SR_PAUSE_SCRIPT": "50:1500",
            }
            launched = self.run_phase(
                "play through the real Vulkan presenter",
                [player, "--empty", "--launch-index=0", "--headless-launch",
                 f"--runtime-root={user}", f"--user-data-root={user}",
                 f"--headless-accept-presented-frames={CUBE_PRESENTS}", "--headless-timeout-ms=60000"],
                launch_env,
            )
            self.assertIn(f"PLAY NOW available for {disc_id}", launched)
            self.assertIn(f"HEADLESS_ACCEPTANCE status=PASS presented_frames={CUBE_PRESENTS} child_exit=42", launched)
            # The run's output is kept as the title's last log once the child ends (#4201).
            self.assertEqual(list((user / "cache").glob("player-boot-*.events")), [])
            boot = (user / "logs" / f"game-{disc_id}-last.txt").read_text(encoding="utf-8", errors="replace")
            self.assertIn("phase=render_path presenter=vulkan ge=gpu ", boot)
            self.assertIn("COMPAT_PATCH_REPORT: fired=0 none", boot)
            entered = re.search(r"^SR_PAUSE: entered source=script vcount=(\d+) vbl=(\d+) "
                                r"vtime_us=(\d+) ", boot, re.M)
            resumed = re.search(r"^SR_PAUSE: resumed vcount=(\d+) vbl=(\d+) vtime_us=(\d+) "
                                r"paused_ms=(\d+) ", boot, re.M)
            self.assertIsNotNone(entered, "the running guest never entered the pause menu")
            self.assertIsNotNone(resumed, "the running guest never resumed")
            assert entered is not None and resumed is not None
            self.assertEqual(entered.groups(), resumed.groups()[:3],
                             "guest VBlank or virtual time advanced during the pause")
            self.assertGreaterEqual(int(resumed[4]), 1500)
            self.assertNotIn("the overlay pages are unavailable", boot)
            self.assertNotIn("the overlay image", boot)
            stats = re.search(r"^SR_PAUSE: stats canvas=(\d+)x(\d+) [^\n]* presents=(\d+) [^\n]* "
                              r"menu_pixels=(\d+)$", boot[entered.end():resumed.start()], re.M)
            self.assertIsNotNone(stats, "the pause logged no stats line")
            assert stats is not None
            width, height, presents, menu_pixels = map(int, stats.groups())
            self.assertGreater(presents, 0, "the pause presented no frame")
            # The frozen frame under the menu is presented even when the pages draw nothing, so
            # presents alone prove no page. The menu's panel covers far more than a twentieth.
            self.assertGreater(menu_pixels, width * height // 20,
                               "the pause menu drew no page over the frozen frame")
            self.assertNotRegex(boot, r"FBSNAP f=\d+ swapchain capture -> SKIPPED",
                                "a present was dropped, and its frame capture with it")
            captures = re.findall(r"FBSNAP f=(\d+) swapchain capture -> frame_v\1\.ppm \(result=(-?\d+)\)", boot)
            self.assertTrue(captures and all(result == "1" for _, result in captures), captures)
            self.assertTrue(any(int(vcount) < int(entered[1]) for vcount, _ in captures), captures)
            self.assertTrue(any(int(vcount) > int(resumed[1]) for vcount, _ in captures),
                            f"no frame was captured after the resume at VBlank {resumed[1]}: {captures}")
            frames = sorted(package.glob("frame_v*.ppm"))
            self.assertEqual({frame.name for frame in frames}, {f"frame_v{vcount}.ppm" for vcount, _ in captures})
            textured, motion, faces = check_cube_frames(frames)
            # CI looks for this at the start of a line, and unittest -v leaves the test's own line open.
            print(f"\nGU_CUBE_RUNTIME_SMOKE presents={CUBE_PRESENTS} textured={textured}/{len(frames)} "
                  f"moving_pixels={motion} face_pixels_rgb={faces}")


if __name__ == "__main__":
    unittest.main()
