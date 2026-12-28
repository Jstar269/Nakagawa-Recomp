# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""The README's own badges follow the source of each fact (tools/gen_badges.py, #5553).

tools/test_readme_images.py compares the committed badges with this checkout's sources. These tests
change one source at a time in a copy, so a badge that ignored its source would fail.
"""

from __future__ import annotations

import contextlib
import io
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import gen_badges  # noqa: E402
from nk_core.git_isolation import isolated_git_env  # noqa: E402

HEADER = "src/player/ui/player_ui_nk.h"
MANIFEST = "assets/release_manifest.json"
SVG = "{http://www.w3.org/2000/svg}"


def contrast(first: str, second: str) -> float:
    """The WCAG contrast ratio of two #RRGGBB colours."""
    def luminance(colour: str) -> float:
        channels = [int(colour[at:at + 2], 16) / 255 for at in (1, 3, 5)]
        linear = [c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4 for c in channels]
        return 0.2126 * linear[0] + 0.7152 * linear[1] + 0.0722 * linear[2]

    dark, light = sorted((luminance(first), luminance(second)))
    return (light + 0.05) / (dark + 0.05)


class BadgeSourceTests(unittest.TestCase):
    def setUp(self) -> None:
        holder = tempfile.TemporaryDirectory()
        self.addCleanup(holder.cleanup)
        self.root = Path(holder.name) / "tree"
        copied = [HEADER, MANIFEST, "README.md", gen_badges.PLATFORMS.as_posix()]
        copied += [path.relative_to(ROOT).as_posix() for path in (ROOT / gen_badges.BADGE_DIR).iterdir()]
        for name in copied:
            (self.root / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / name, self.root / name)
        self.set_release("1.2.3")
        self.set_player("1.2.3")
        self.assertEqual(self.run_tool()[0], 0)

    def set_release(self, current: str, *others: str) -> None:
        for path in (self.root / "docs").glob("RELEASE_NOTES_v*.md"):
            path.unlink()
        for version, status in ((current, "CURRENT"), *((other, "HISTORICAL") for other in others)):
            (self.root / "docs" / f"RELEASE_NOTES_v{version}.md").write_text(
                f"# Notes\n\nStatus: {status}. The current release is another one.\n", encoding="utf-8")

    def set_player(self, version: str) -> None:
        path = self.root / HEADER
        text, count = re.subn(r'(#define NK_PLAYER_VERSION )"[^"]*"', rf'\g<1>"{version}"',
                              path.read_text(encoding="utf-8"))
        self.assertEqual(count, 1)
        path.write_text(text, encoding="utf-8")

    def set_download(self, target: str, download: str) -> None:
        path = self.root / gen_badges.PLATFORMS
        text, count = re.subn(rf"(\| {re.escape(target)} \| )\w+( \|)", rf"\g<1>{download}\g<2>",
                              path.read_text(encoding="utf-8"))
        self.assertEqual(count, 1)
        path.write_text(text, encoding="utf-8")

    def run_tool(self, *args: str) -> tuple[int, str]:
        errors = io.StringIO()
        with contextlib.redirect_stderr(errors):
            code = gen_badges.main(list(args), root=self.root)
        return code, errors.getvalue()

    def test_a_new_release_without_its_badge_is_stale(self) -> None:
        self.assertEqual(self.run_tool("--row", "local"), (0, ""))
        self.assertEqual(self.run_tool("--check"), (0, ""))
        self.set_release("1.3.0", "1.2.3")
        self.set_player("1.3.0")
        code, error = self.run_tool("--check")
        self.assertEqual(code, 1)
        self.assertIn("release.svg", error)
        self.assertIn("README.md", error)
        self.assertEqual(self.run_tool()[0], 0)
        self.assertIn("Latest release: v1.3.0]", (self.root / "README.md").read_text(encoding="utf-8"))
        self.assertEqual(self.run_tool("--check"), (0, ""))

    def test_switching_rows_changes_only_the_header_badges(self) -> None:
        readme = self.root / "README.md"
        self.assertEqual(self.run_tool("--row", "local"), (0, ""))
        local = readme.read_text(encoding="utf-8").replace("\n", "\r\n").encode("utf-8")
        readme.write_bytes(local)
        before, rest = local.split(b"[![Latest release: v1.2.3]", 1)
        after = rest.split(b"\r\n\r\n", 1)[1]
        self.assertEqual(self.run_tool("--row", "live"), (0, ""))
        live = readme.read_bytes()
        self.assertTrue(live.startswith(before))
        row, tail = live[len(before):].split(b"\r\n\r\n", 1)
        self.assertEqual(tail, after)
        alts = re.findall(rb"^\[!\[([^]]+)\]", row, re.MULTILINE)
        self.assertEqual(alts[:4], [b"Latest release", b"Downloads", b"Stars on GitHub", b"Tests on main"])
        self.assertEqual(alts[4:], [badge(self.root).title.encode("utf-8")
                                    for badge in (gen_badges.license_badge, gen_badges.platform_badge)])
        repo = b"https://github.com/Jstar269/Nakagawa-Recomp"
        self.assertEqual(re.findall(rb"\]\(([^)]+)\)\r?$", row, re.MULTILINE),
                         [repo + b"/releases", repo + b"/releases", repo + b"/stargazers",
                          repo + b"/actions/workflows/ci.yml", b"LICENSE", b"docs/SETUP.md"])
        self.assertEqual(row.count(b"https://img.shields.io/"), 6)
        for kind, expected in (("live", live), ("local", local), ("live", live)):
            self.assertEqual(self.run_tool("--row", kind), (0, ""))
            self.assertEqual(self.run_tool("--check"), (0, ""))
            self.assertEqual(self.run_tool(), (0, ""))
            self.assertEqual(readme.read_bytes(), expected)

    def test_live_badges_follow_the_manifest_and_downloads(self) -> None:
        readme = self.root / "README.md"
        self.assertEqual(self.run_tool("--row", "live"), (0, ""))
        (self.root / MANIFEST).write_text('{"license": "Changed-1.0"}', encoding="utf-8")
        self.set_download("Linux x64", "Release")
        self.assertEqual(self.run_tool(), (0, ""))
        current = readme.read_bytes()
        self.assertIn(b"![License: Changed-1.0]", current)
        self.assertIn(b"![Platform: Windows 11 and Linux", current)
        for word in (b"Changed--1.0", b"Windows%2011%20and%20Linux"):
            with self.subTest(word=word):
                self.assertIn(word, current)
                stale = current.replace(word, b"old")
                readme.write_bytes(stale)
                code, error = self.run_tool("--check")
                self.assertEqual(code, 1)
                self.assertIn("README.md", error)
                self.assertEqual(readme.read_bytes(), stale)
                self.assertEqual(self.run_tool(), (0, ""))
                self.assertEqual(readme.read_bytes(), current)

    def test_a_player_version_that_contradicts_the_release_is_refused(self) -> None:
        for wrong in ("1.3.0", "1.2.2", "1.2.3-dev", "1.2.3-rc.1", "1.2.2-dev"):
            with self.subTest(player=wrong):
                self.set_player(wrong)
                code, error = self.run_tool("--check")
                self.assertEqual(code, 1)
                self.assertIn(f"the player's version is {wrong}", error)

    def test_between_two_releases_the_badge_keeps_the_released_version(self) -> None:
        for player in ("1.2.4-dev", "1.3.0-rc.1", "2.0.0-dev"):
            with self.subTest(player=player):
                self.set_player(player)
                self.assertEqual(gen_badges.release_badge(self.root).value, "v1.2.3")

    def test_exactly_one_release_is_current(self) -> None:
        self.set_release("1.2.3", "1.2.2")
        notes = self.root / "docs" / "RELEASE_NOTES_v1.2.2.md"
        text = notes.read_text(encoding="utf-8")
        notes.write_text(text.replace("HISTORICAL", "CURRENT"), encoding="utf-8")
        with self.assertRaisesRegex(gen_badges.BadgeError, "not 2"):
            gen_badges.release_badge(self.root)
        self.set_release("1.2.3")
        only = self.root / "docs" / "RELEASE_NOTES_v1.2.3.md"
        only.write_text(only.read_text(encoding="utf-8").replace("CURRENT", "DRAFT"), encoding="utf-8")
        with self.assertRaisesRegex(gen_badges.BadgeError, "not 0"):
            gen_badges.release_badge(self.root)

    def test_the_licence_badge_follows_the_release_manifest(self) -> None:
        path = self.root / MANIFEST
        manifest = json.loads(path.read_text(encoding="utf-8"))
        manifest["license"] = "Changed-1.0"
        path.write_text(json.dumps(manifest), encoding="utf-8")
        self.assertIn("license.svg", self.run_tool("--check")[1])

    def test_the_platform_badge_follows_the_download_column(self) -> None:
        for target in ("Linux x64", "Android arm64"):
            self.set_download(target, "None")
        self.assertEqual(gen_badges.platform_badge(self.root).title, "Platform: Windows 11")
        for target in ("Linux x64", "Android arm64"):
            self.set_download(target, "Experimental")
        self.assertEqual(gen_badges.platform_badge(self.root).title,
                         "Platform: Windows 11 \u00b7 Linux and Android (Experimental)")
        self.set_download("Linux x64", "Release")
        self.assertEqual(gen_badges.platform_badge(self.root).value,
                         "Windows 11 and Linux \u00b7 Android (Experimental)")
        self.set_download("Linux arm64", "Release")
        with self.assertRaisesRegex(gen_badges.BadgeError, "short name for Linux arm64"):
            gen_badges.platform_badge(self.root)
        self.set_download("Linux arm64", "Soon")
        with self.assertRaisesRegex(gen_badges.BadgeError, "'Soon'"):
            gen_badges.platform_badge(self.root)

    def test_the_hst_figure_carries_its_date_and_is_never_rounded_up(self) -> None:
        path = self.root / gen_badges.HST_RECORD
        record = json.loads(path.read_text(encoding="utf-8"))
        record.update(commit="0123456789" * 4, date="2027-02-03", matched_code_percent="99.996")
        path.write_text(json.dumps(record), encoding="utf-8")
        badge = gen_badges.hst_badge(self.root)
        self.assertEqual(badge.value, "99.9% on 3 Feb 2027")
        self.assertEqual(badge.title, "hst-decomp code matched: 99.9% on 3 February 2027 (commit 01234567)")
        self.assertIn("hst-decomp.svg", self.run_tool("--check")[1])

    def test_a_badge_missing_from_the_readme_is_refused(self) -> None:
        self.assertEqual(self.run_tool("--row", "local"), (0, ""))
        readme = self.root / "README.md"
        readme.write_text(readme.read_text(encoding="utf-8").replace("badges/license.svg", "badges/gone.svg"),
                          encoding="utf-8")
        code, error = self.run_tool("--check")
        self.assertEqual(code, 1)
        self.assertIn("license.svg 0 times", error)

    def test_refresh_reads_the_figure_and_its_commit_from_a_local_repository(self) -> None:
        upstream = self.root.parent / "upstream"
        (upstream / "docs").mkdir(parents=True)
        (upstream / gen_badges.HST_REPORT).write_text(
            '{"measures": {"matched_code_percent": 50.250}}', encoding="utf-8")
        env = isolated_git_env() | {"GIT_COMMITTER_DATE": "2027-03-04T23:30:00-0500",
                                    "GIT_AUTHOR_DATE": "2020-01-01T00:00:00+0000"}
        identity = ("-c", "user.name=t", "-c", "user.email=t@example.invalid")
        for args in (("init", "-q"), ("add", "."), (*identity, "commit", "-q", "-m", "report")):
            subprocess.run(["git", *args], cwd=upstream, env=env, check=True, capture_output=True)
        head = subprocess.run(["git", "rev-parse", "HEAD"], cwd=upstream, env=env, check=True,
                              capture_output=True, text=True).stdout.strip()
        path = self.root / gen_badges.HST_RECORD
        gen_badges.refresh_hst_record(path, upstream.as_uri())
        record = json.loads(path.read_text(encoding="utf-8"))
        self.assertEqual((record["commit"], record["date"], record["matched_code_percent"]),
                         (head, "2027-03-05", "50.250"))
        self.assertEqual(gen_badges.hst_badge(self.root).value, "50.2% on 5 Mar 2027")


class BadgeDrawingTests(unittest.TestCase):
    def test_the_text_is_readable_on_the_badges_own_colours(self) -> None:
        for ground in (gen_badges.LABEL_COLOUR, gen_badges.VALUE_COLOUR):
            with self.subTest(ground=ground):
                self.assertGreaterEqual(contrast(gen_badges.TEXT_COLOUR, ground), 4.5)

    def test_an_svg_has_a_title_and_nothing_active_or_remote(self) -> None:
        badge = gen_badges.Badge("a & b", "<1>", "a & b: <1>")
        svg = gen_badges.draw(badge)
        root = ET.fromstring(svg)
        self.assertEqual(root.get("role"), "img")
        title = root.find(f"{SVG}title")
        assert title is not None
        self.assertEqual((title.text, title.get("id")), (badge.title, root.get("aria-labelledby")))
        self.assertEqual([node.text for node in root.iter(f"{SVG}text")], ["a & b", "<1>"])
        self.assertEqual({node.tag.removeprefix(SVG) for node in root.iter()},
                         {"svg", "title", "rect", "path", "g", "text"})
        self.assertEqual(svg.replace('xmlns="http://www.w3.org/2000/svg"', "").count("://"), 0)
        self.assertNotIn("href", svg)

    def test_each_text_fits_its_half(self) -> None:
        for badge in gen_badges.generate(ROOT).values():
            with self.subTest(badge=badge.label):
                root = ET.fromstring(gen_badges.draw(badge))
                label, value = root.iter(f"{SVG}text")
                split = float(label.get("x", "")) + float(label.get("textLength", "")) + gen_badges.PADDING
                self.assertEqual(float(value.get("x", "")), split + gen_badges.PADDING)
                self.assertEqual(float(value.get("x", "")) + float(value.get("textLength", "")) + gen_badges.PADDING,
                                 float(root.get("width", "")))

    def test_a_character_without_a_width_is_refused(self) -> None:
        with self.assertRaisesRegex(gen_badges.BadgeError, "no width"):
            gen_badges.text_width("\u4e2d")


class PlatformTableTests(unittest.TestCase):
    def test_the_download_column_agrees_with_the_sentence_above_the_table(self) -> None:
        """docs/PLATFORMS.md names the platforms with a download twice: in a sentence and in the table."""
        text = (ROOT / gen_badges.PLATFORMS).read_text(encoding="utf-8")
        intro = " ".join(text.partition("## Support tiers")[2].partition("| Tier |")[0].split())
        downloads = gen_badges.platform_downloads(ROOT)
        named = {target for target in gen_badges.PLATFORM_NAMES
                 if target.replace("Windows x64", "Windows 11 x64") in intro}
        self.assertEqual({target for target, state in downloads.items() if state != "None"}, named)


if __name__ == "__main__":
    unittest.main()
