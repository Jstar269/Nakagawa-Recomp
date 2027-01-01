# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Offline deterministic tests for tools/lint_docs.py and the tools/README.md index."""

from contextlib import redirect_stdout
import io
import ipaddress
import json
import os
import pathlib
import re
import shutil
import sys
import subprocess
import tempfile
import unittest
from pathlib import PurePosixPath
from typing import ClassVar
from unittest.mock import patch

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))

from tools import lint_docs
from tools.nk_core.git_isolation import run_git
from tools.lint_docs import (
    ROOT,
    get_tracked_markdown_files,
    lint_capability_disposition_table,
    lint_doc_links_and_topology,
    lint_doc_truth,
    lint_docs_index_completeness,
    lint_font_updater_limit,
    lint_hle_census_counts,
    lint_pages_url_case,
    lint_readme,
    lint_titles_readme,
    lint_toolchain_baseline_marker,
    run_all_doc_lints,
)


# Sentences the README and the website once said that the record does not back
# (PR #3410): Nakagawa's runtime re-creates the PSP like an emulator, not every
# missing piece stops by name (docs/COMPATIBILITY.md), it builds Windows programs,
# and the interpreter runs only valid code inside code the analyzer found
# (docs/ARCHITECTURE.md). Matched across line breaks, case-insensitively.
PUBLIC_OVERCLAIM_FILES = ("README.md", "docs/index.html")
# An apostrophe as typed, as a typographic one, or as an HTML entity.
_APOS = r"(?:'|’|&#39;|&#x27;|&rsquo;|&apos;)"
PUBLIC_OVERCLAIM_PATTERNS = (
    re.compile(rf"\bis(?:n{_APOS}t| not) an emulator\b", re.IGNORECASE),
    re.compile(r"\bit stops and names what is missing\b", re.IGNORECASE),
    re.compile(r"\bnative PC programs?\b", re.IGNORECASE),
    re.compile(rf"\bruns any code that wasn{_APOS}t translated\b", re.IGNORECASE),
)


def public_overclaims(repo_root: pathlib.Path) -> list[str]:
    """Each retired overclaim in the README or on the website, as 'file:line: phrase'."""
    found: list[str] = []
    for rel in PUBLIC_OVERCLAIM_FILES:
        path = repo_root / rel
        if not path.is_file():
            continue
        text = path.read_text(encoding="utf-8")
        flat = re.sub(r"\s+", " ", text)
        # Map each offset of the flattened text back to its line in the file.
        lines: list[int] = []
        line = 1
        for chunk in re.split(r"(\s+)", text):
            if not chunk:
                continue
            if chunk.isspace():
                lines.append(line)
                line += chunk.count("\n")
            else:
                lines.extend([line] * len(chunk))
        for pattern in PUBLIC_OVERCLAIM_PATTERNS:
            for match in pattern.finditer(flat):
                found.append(f"{rel}:{lines[match.start()]}: {match.group(0)}")
    return found


class TestDocFreshnessLinter(unittest.TestCase):
    def test_repository_documentation_freshness(self) -> None:
        errors = run_all_doc_lints(ROOT)
        self.assertEqual(
            errors,
            [],
            "Documentation freshness linter found staleness defects:\n" + "\n".join(errors),
        )

    def test_readme_dated_current_status_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            readme = pathlib.Path(temp_dir) / "README.md"
            readme.write_text("Project status as of 2026-07-25 is green.\n", encoding="utf-8")
            errors = lint_readme(readme)
        self.assertTrue(any("volatile dated status claim" in error for error in errors))

    def test_readme_and_site_carry_no_retired_overclaim(self) -> None:
        found = public_overclaims(ROOT)
        self.assertEqual(found, [], "a corrected overclaim came back:\n" + "\n".join(found))

    def test_retired_public_overclaims_are_rejected(self) -> None:
        cases = {
            "README.md": [
                "Nakagawa translates code. It isn't an emulator.\n",
                "When a game needs something missing, it stops and\nnames what is missing.\n",
                "a small interpreter runs any code\nthat wasn't translated.\n",
            ],
            "docs/index.html": [
                "<h1>Play your PSP games as native\n          PC programs.</h1>\n",
                "<p>It is not an emulator.</p>\n",
                "<p>An interpreter runs any code that wasn&#39;t translated.</p>\n",
                "<p>It isn’t an emulator.</p>\n",
            ],
        }
        for rel, texts in cases.items():
            for text in texts:
                with self.subTest(rel=rel, text=text), tempfile.TemporaryDirectory() as temp_dir:
                    root = pathlib.Path(temp_dir)
                    path = root / rel
                    path.parent.mkdir(parents=True, exist_ok=True)
                    path.write_text("Intro line.\n" + text, encoding="utf-8")
                    found = public_overclaims(root)
                    self.assertEqual(len(found), 1, found)
                    self.assertTrue(found[0].startswith(f"{rel}:2: "), found)

    def test_corrected_public_wording_passes_the_overclaim_guard(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            (root / "docs").mkdir()
            (root / "README.md").write_text(
                "Like an emulator, its runtime re-creates the PSP. A small interpreter runs valid\n"
                "code that wasn't translated, inside code the analyzer found. It builds native\n"
                "Windows programs.\n",
                encoding="utf-8",
            )
            (root / "docs" / "index.html").write_text(
                "<h1>Play your PSP games as native Windows programs.</h1>\n", encoding="utf-8"
            )
            self.assertEqual(public_overclaims(root), [])

    def test_obsolete_public_topology_wording_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            doc = root / "docs" / "PUBLICATION_READINESS.md"
            doc.parent.mkdir()
            doc.write_text("For the **new public repository**, configure rulesets.\n", encoding="utf-8")
            errors = lint_doc_links_and_topology(doc, root)
        self.assertTrue(any("obsolete private-repository topology" in error for error in errors))

    def test_historical_record_may_preserve_retired_issue_url(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            doc = root / "docs" / "STATUS_HISTORY.md"
            doc.parent.mkdir()
            doc.write_text(
                "Historical tracker: https://github.com/Jstar269/nakagawa-recomp/issues/98\n",
                encoding="utf-8",
            )
            errors = lint_doc_links_and_topology(doc, root)
        self.assertEqual(errors, [])

    def test_missing_repository_relative_link_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            doc = root / "docs" / "README.md"
            doc.parent.mkdir()
            doc.write_text("See [missing](NOT_PRESENT.md).\n", encoding="utf-8")
            errors = lint_doc_links_and_topology(doc, root)
        self.assertTrue(any("missing repository-relative link target" in error for error in errors))

    def test_existing_repository_relative_link_and_fenced_example_are_allowed(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            doc = root / "docs" / "README.md"
            target = root / "NOTICE.md"
            doc.parent.mkdir()
            target.write_text("notice\n", encoding="utf-8")
            doc.write_text(
                "See [notice](../NOTICE.md).\n\n```md\n[example](ABSENT.md)\n```\n",
                encoding="utf-8",
            )
            errors = lint_doc_links_and_topology(doc, root)
        self.assertEqual(errors, [])

    def test_markdown_links_with_percent_encoding_anchors_and_nested_dirs(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            doc_dir = root / "docs" / "nested"
            doc_dir.mkdir(parents=True)
            (root / "NOTICE.md").write_text("# Some section\n\nnotice\n", encoding="utf-8")
            (root / "docs" / "file with spaces.md").write_text(
                "## Section\n\ncontent\n\n## Section\n\nmore\n", encoding="utf-8")

            doc = doc_dir / "TEST.md"
            doc.write_text(
                "1. [anchor](#some-section)\n"
                "2. [file](../../NOTICE.md#some-section)\n"
                "3. [space](../file%20with%20spaces.md)\n"
                "4. [space-anchor](../file%20with%20spaces.md#section-1)\n"
                "5. [missing](../../MISSING.md#section)\n",
                encoding="utf-8",
            )
            errors = lint_doc_links_and_topology(doc, root)
        self.assertEqual(len(errors), 1)
        self.assertTrue(
            any("missing repository-relative link target: ../../MISSING.md#section" in error for error in errors)
        )

    def test_a_fragment_must_name_a_heading_or_anchor_of_the_target(self) -> None:
        """Failing-before: the fragment was dropped, so a renamed heading left a dead link passing."""
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            (root / "docs").mkdir()
            (root / "docs" / "PACKAGING.md").write_text(
                "# Packaging\n\n## 5. Local AOT package contract (v3)\n\n"
                "### The `nk_pkg` header\n\n<a id=\"explicit-anchor\"></a>\n\n"
                "Setext heading\n--------------\n\n```md\n# Not a heading\n```\n",
                encoding="utf-8",
            )
            doc = root / "docs" / "README.md"
            live = (
                "[a](PACKAGING.md#5-local-aot-package-contract-v3)",
                "[b](PACKAGING.md#the-nk_pkg-header)",
                "[c](PACKAGING.md#explicit-anchor)",
                "[d](PACKAGING.md#setext-heading)",
                "[e](PACKAGING.md#5-Local-AOT-package-contract-v3)",
            )
            doc.write_text("\n".join(live) + "\n", encoding="utf-8")
            self.assertEqual(lint_doc_links_and_topology(doc, root), [])
            for dead in ("PACKAGING.md#5-local-aot-package-contract-v2", "PACKAGING.md#not-a-heading"):
                with self.subTest(dead=dead):
                    doc.write_text(f"[x]({dead})\n", encoding="utf-8")
                    errors = lint_doc_links_and_topology(doc, root)
                    self.assertEqual(len(errors), 1, errors)
                    self.assertIn(f"heading anchor the target does not have: {dead}", errors[0])

    def test_titled_angle_and_reference_links_are_checked(self) -> None:
        """Failing-before: these CommonMark forms never matched the link pattern, so their targets passed."""
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            (root / "docs").mkdir()
            (root / "docs" / "a b.md").write_text("# A\n", encoding="utf-8")
            doc = root / "docs" / "README.md"
            doc.write_text(
                '[t](GONE_TITLED.md "a title")\n'
                "[s](<GONE SPACED.md>)\n"
                "[ref]: GONE_REF.md\n"
                '[ok](<a b.md> "title")\n'
                "[ok2]: <a b.md>\n"
                "[^1]: a footnote, not a link\n",
                encoding="utf-8",
            )
            errors = lint_doc_links_and_topology(doc, root)
        self.assertEqual(len(errors), 3, errors)
        for name in ("GONE_TITLED.md", "GONE SPACED.md", "GONE_REF.md"):
            self.assertTrue(any(error.endswith(f"missing repository-relative link target: {name}")
                                for error in errors), (name, errors))

    def test_a_linked_badge_whose_alt_text_ends_in_a_bracket_is_relocated_once(self) -> None:
        """#5553: the packaged README got source/source/... for an image after "(Experimental)]"."""
        badge = "[![Platform: A (Experimental)](docs/a.svg)](docs/B.md) ![C (d)](docs/c.svg)"
        self.assertEqual(
            lint_docs.relocate_doc_links(badge, "source"),
            "[![Platform: A (Experimental)](source/docs/a.svg)](source/docs/B.md) ![C (d)](source/docs/c.svg)")

    def test_parentheses_in_a_badge_do_not_hide_its_link(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            doc = root / "README.md"
            remote = 'https://example.org/a.svg "Release (beta)"'
            for image, staged in ((remote, remote), ("a(v2).svg", "source/a(v2).svg"),
                                  ("<a (v2).svg> (title)", "<source/a (v2).svg> (title)")):
                with self.subTest(image=image):
                    badge = f"[![A]({image})](missing(v2).md)"
                    doc.write_text(badge, encoding="utf-8")
                    errors = lint_doc_links_and_topology(doc, root)
                    self.assertTrue(any(error.endswith("target: missing(v2).md") for error in errors), errors)
                    self.assertEqual(lint_docs.relocate_doc_links(badge, "source"),
                                     f"[![A]({staged})](source/missing(v2).md)")

    def test_an_escaped_quote_in_a_title_does_not_hide_the_link(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            doc = root / "README.md"
            for title in (r'"a \"quote\""', r"'it\'s'", r"(a \) b)", '"plain"'):
                with self.subTest(title=title):
                    badge = f"[![A](https://example.org/a.svg)](missing.md {title})"
                    doc.write_text(badge, encoding="utf-8")
                    errors = lint_doc_links_and_topology(doc, root)
                    self.assertTrue(any(error.endswith("target: missing.md") for error in errors), errors)
                    self.assertEqual(lint_docs.relocate_doc_links(badge, "source"),
                                     f"[![A](https://example.org/a.svg)](source/missing.md {title})")

    def test_a_link_differing_only_in_letter_case_is_rejected(self) -> None:
        """Failing-before on a case-insensitive file system: docs/setup.md found docs/SETUP.md."""
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            (root / "docs").mkdir()
            (root / "docs" / "SETUP.md").write_text("# Setup\n", encoding="utf-8")
            doc = root / "docs" / "README.md"
            doc.write_text("[ok](SETUP.md)\n", encoding="utf-8")
            self.assertEqual(lint_doc_links_and_topology(doc, root), [])
            doc.write_text("[bad](setup.md)\n", encoding="utf-8")
            errors = lint_doc_links_and_topology(doc, root)
        self.assertEqual(len(errors), 1, errors)
        self.assertTrue(errors[0].endswith("setup.md"), errors)

    def test_recursive_fallback_includes_nested_markdown(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            nested = root / "nested" / "README.md"
            nested.parent.mkdir()
            nested.write_text("# Interface\n", encoding="utf-8")
            with patch("tools.lint_docs.subprocess.run", side_effect=OSError("git missing")):
                files = get_tracked_markdown_files(root)
        self.assertIn(nested, files)

    def test_tracked_markdown_listing_ignores_worktree_deletions(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            docs = root / "docs"
            docs.mkdir()
            (docs / "README.md").write_text(
                "# Documentation\n\n| Path | Status |\n| --- | --- |\n", encoding="utf-8")
            (docs / "gone.md").unlink(missing_ok=True)
            result = subprocess.CompletedProcess(
                args=["git", "ls-files"], returncode=0,
                stdout="docs/README.md\ndocs/gone.md\n", stderr="")
            with patch("tools.lint_docs.subprocess.run", return_value=result):
                self.assertEqual(get_tracked_markdown_files(root), [docs / "README.md"])
                self.assertEqual(lint_docs_index_completeness(root), [])

    def test_docs_index_completeness_passes_on_repo(self) -> None:
        errors = lint_docs_index_completeness(ROOT)
        self.assertEqual(errors, [])

    def test_docs_index_completeness_fails_when_entry_missing(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            docs_dir = root / "docs"
            docs_dir.mkdir()
            (docs_dir / "README.md").write_text(
                "# Documentation\n\n| Path | Status |\n| --- | --- |\n| `ALPHA.md` | CURRENT |\n",
                encoding="utf-8",
            )
            (docs_dir / "ALPHA.md").write_text("# Alpha\n", encoding="utf-8")
            (docs_dir / "BETA.md").write_text("# Beta\n", encoding="utf-8")
            errors = lint_docs_index_completeness(root)
            self.assertTrue(any("docs/BETA.md is not indexed" in e for e in errors))


class TestPagesUrlCase(unittest.TestCase):
    """GitHub Pages paths are case-sensitive: the site is /Nakagawa-Recomp/, and the lowercase form is a 404."""

    # Built from pieces so this file does not match the lint's own search.
    HOST = "github." + "io/"

    def _lint(self, stdout: str) -> list[str]:
        result = subprocess.CompletedProcess(args=["git", "grep"], returncode=0, stdout=stdout, stderr="")
        with patch("tools.lint_docs.subprocess.run", return_value=result):
            return lint_pages_url_case(ROOT)

    def test_repository_pages_urls_use_the_published_case(self) -> None:
        self.assertEqual(lint_pages_url_case(ROOT), [])

    def test_wrong_case_pages_path_is_rejected(self) -> None:
        lines = [
            f"README.md:13:{self.HOST}nakagawa-recomp",
            f"docs/index.html:41:{self.HOST}NAKAGAWA-RECOMP",
        ]
        errors = self._lint("\n".join(lines) + "\n")
        self.assertEqual(len(errors), 2)
        self.assertTrue(errors[0].startswith("README.md:13:"))
        self.assertTrue(errors[1].startswith("docs/index.html:41:"))

    def test_a_git_grep_error_is_reported_not_passed(self) -> None:
        result = subprocess.CompletedProcess(args=["git", "grep"], returncode=2, stdout="", stderr="fatal: boom")
        with patch("tools.lint_docs.subprocess.run", return_value=result):
            errors = lint_pages_url_case(ROOT)
        self.assertEqual(len(errors), 1)
        self.assertIn("git grep failed (exit 2): fatal: boom", errors[0])

    def test_outside_a_git_repository_the_lint_skips(self) -> None:
        """Failing-before: the lint returned a clean [] with no note, so a run without Git passed."""
        result = subprocess.CompletedProcess(args=["git", "grep"], returncode=128, stdout="",
                                             stderr="fatal: not a git repository (or any of the parent directories): .git")
        skips: list[str] = []
        with patch("tools.lint_docs.subprocess.run", return_value=result):
            self.assertEqual(lint_pages_url_case(ROOT, skips), [])
        self.assertEqual(skips, ["lint_pages_url_case: not a git repository, so no tracked files were checked"])
        skips.clear()
        with patch("tools.lint_docs.subprocess.run", side_effect=OSError("git missing")):
            self.assertEqual(lint_pages_url_case(ROOT, skips), [])
        self.assertEqual(len(skips), 1)
        self.assertIn("lint_pages_url_case: git is not available", skips[0])

    def test_main_prints_each_skip_and_never_a_bare_ok(self) -> None:
        notes = ["lint_pages_url_case: not a git repository, so no tracked files were checked"]

        def fake_run_all(repo_root: pathlib.Path, skips: list[str] | None = None) -> list[str]:
            assert skips is not None
            skips.extend(notes)
            return []

        out = io.StringIO()
        with patch.object(lint_docs, "run_all_doc_lints", side_effect=fake_run_all), \
                patch.object(sys, "argv", ["lint_docs.py"]), redirect_stdout(out):
            self.assertEqual(lint_docs.main(), 0)
        self.assertIn(f"SKIP: {notes[0]}", out.getvalue())
        self.assertIn("1 check(s) skipped (SKIP is not a pass)", out.getvalue())

    def test_published_case_is_allowed(self) -> None:
        self.assertEqual(self._lint(f"README.md:13:{self.HOST}Nakagawa-Recomp\n"), [])

    def test_real_git_repository_with_a_wrong_case_url_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            run_git(["init", "-q"], cwd=root, check=True)
            site = "https://jstar269." + self.HOST
            (root / "good.md").write_text(site + "Nakagawa-Recomp/\n", encoding="utf-8")
            (root / "bad.md").write_text(site + "nakagawa-recomp/media/x.mp4\n", encoding="utf-8")
            run_git(["add", "."], cwd=root, check=True)
            errors = lint_pages_url_case(root)
            self.assertEqual(len(errors), 1)
            self.assertIn("bad.md:1:", errors[0])


class TestPlayerGuideReview(unittest.TestCase):
    root = pathlib.Path(__file__).resolve().parents[1]

    def test_first_game_names_the_settings_button(self) -> None:
        guide = (self.root / "docs/FIRST_GAME.md").read_text(encoding="utf-8")
        text = (self.root / "src/ui/nk_ui_text.h").read_text(encoding="utf-8")
        label = re.search(r'^#define NK_UI_EN_SETTINGS_ONLINE_AND_DEVELOPER "([^"]+)"', text, re.M)
        assert label is not None
        self.assertIn(f"**{label[1]}**, and choose **Nickname**", guide)

    def test_first_game_says_cancel_build_asks_first(self) -> None:
        guide = (self.root / "docs/FIRST_GAME.md").read_text(encoding="utf-8")
        cancel = " ".join(next(p for p in guide.split("\n\n") if p.startswith("While a build runs")).split())
        self.assertRegex(cancel, r"\*\*Cancel build\*\*\. It asks \*\*Cancel the build\?\*\* first\..*\*\*Keep building\*\*")
        self.assertNotIn("cancels immediately", cancel, "only v0.0.4 and older cancelled without asking")

    def test_first_game_retries_only_a_failed_update_check(self) -> None:
        guide = (self.root / "docs/FIRST_GAME.md").read_text(encoding="utf-8")
        updates = " ".join(guide.split("Wait for the result.", 1)[1].split("The steps in full:", 1)[0].split())
        self.assertIn("If the check failed, choose **Check again** to retry.", updates)
        self.assertIn("the card says **You have the newest version.**, stop here", updates)

    def test_design_names_the_menu_sounds_setting(self) -> None:
        guide = (self.root / "docs/PLAYER_UI_DESIGN.md").read_text(encoding="utf-8")
        text = (self.root / "src/ui/nk_ui_text.h").read_text(encoding="utf-8")
        label = re.search(r'^#define NK_UI_EN_SETTINGS_MENU_SOUNDS "([^"]+)"', text, re.M)
        assert label is not None
        self.assertIn(f"**{label[1]}** (`ui_sounds`) and **Launcher music**", guide)

    def test_design_documents_minimum_and_resume_sizes(self) -> None:
        guide = " ".join((self.root / "docs/PLAYER_UI_DESIGN.md").read_text(encoding="utf-8").split())
        self.assertIn("main actions are at least 44 px", guide)
        self.assertIn("RESUME is 52 px in the full menu and 44 px in the compact menu", guide)


class TestDiscordSetupGuide(unittest.TestCase):
    root = pathlib.Path(__file__).resolve().parents[1]

    def test_setup_documents_discord_switch_with_stored_on(self) -> None:
        guide = (self.root / "docs/SETUP.md").read_text(encoding="utf-8")
        discord = next(p for p in guide.split("\n\n") if "Discord application ID" in p)
        paragraph = " ".join(discord.split())
        self.assertRegex(paragraph, r"Linux and macOS .*stored setting is On.*turned off")


class TestDocTruthInvariants(unittest.TestCase):
    def _write_doc(self, root: pathlib.Path, rel: str, text: str) -> pathlib.Path:
        doc = root / rel
        doc.parent.mkdir(parents=True, exist_ok=True)
        doc.write_text(text, encoding="utf-8")
        return doc

    def test_checked_in_hst_manifest_claim_is_rejected_while_untracked(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            doc = self._write_doc(
                root, "docs/PORTING.md",
                "The manager accepts only the checked-in HST manifest.\n",
            )
            errors = lint_doc_truth(doc, root, hst_manifest_tracked=False)
        self.assertTrue(any("checked-in" in error for error in errors))

    def test_negated_checked_in_wording_is_allowed(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            doc = self._write_doc(
                root, "assets/titles/README.md",
                "`hst-ucus98701.json` is intentionally not checked in.\n"
                "The local manifest is publication-excluded, never checked in.\n",
            )
            errors = lint_doc_truth(doc, root, hst_manifest_tracked=False)
        self.assertEqual(errors, [])

    def test_gitignored_hst_manifest_claim_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            doc = self._write_doc(
                root, "docs/SETUP.md",
                "hst-ucus98701.json is the local, Git-ignored HST title manifest.\n",
            )
            errors = lint_doc_truth(doc, root, hst_manifest_tracked=False)
        self.assertTrue(any("Git-ignored" in error for error in errors))

    def test_manifest_checks_stand_down_once_the_file_is_tracked(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            doc = self._write_doc(
                root, "docs/PORTING.md",
                "The manager accepts only the checked-in HST manifest.\n",
            )
            errors = lint_doc_truth(doc, root, hst_manifest_tracked=True)
        self.assertEqual(errors, [])

    def test_private_hst_manifest_claim_is_rejected_while_tracked(self) -> None:
        stale = (
            "`hst-ucus98701.json` is intentionally not checked in.\n",
            "The HST title manifest is publication-excluded.\n",
            "assets/titles/hst-ucus98701.json is the local HST title manifest.\n",
            "hst-ucus98701.json is the local, Git-ignored HST title manifest.\n",
        )
        for line in stale:
            with self.subTest(line=line), tempfile.TemporaryDirectory() as temp_dir:
                root = pathlib.Path(temp_dir)
                doc = self._write_doc(root, "docs/SETUP.md", line)
                errors = lint_doc_truth(doc, root, hst_manifest_tracked=True)
                self.assertTrue(any("tracked and public" in error for error in errors), errors)

    def test_public_hst_manifest_wording_passes_while_tracked(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            doc = self._write_doc(
                root, "docs/SETUP.md",
                "`assets/titles/hst-ucus98701.json` is the HST title manifest, part of the repository.\n"
                "Private title manifests for other games stay outside the repository.\n",
            )
            self.assertEqual(lint_doc_truth(doc, root, hst_manifest_tracked=True), [])

    def test_manifest_checks_skip_without_git_evidence(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            doc = self._write_doc(
                root, "docs/SETUP.md",
                "`hst-ucus98701.json` is intentionally not checked in.\n"
                "The manager accepts only the checked-in HST manifest.\n",
            )
            self.assertEqual(lint_doc_truth(doc, root, hst_manifest_tracked=None), [])

    def test_unknown_manifest_tracking_is_reported_as_a_skip(self) -> None:
        """Failing-before: run_all_doc_lints dropped the manifest wording checks without a note."""
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            (root / "README.md").write_text("# Readme\n", encoding="utf-8")
            skips: list[str] = []
            with patch.object(lint_docs, "_is_hst_manifest_tracked", return_value=None), \
                    patch.object(lint_docs, "get_tracked_markdown_files", return_value=[]):
                lint_docs.run_all_doc_lints(root, skips)
        self.assertTrue(any(note.startswith("lint_doc_truth HST manifest wording: Git could not report")
                            for note in skips), skips)

    def test_frozen_hle_census_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            doc = self._write_doc(
                root, "docs/STATUS.md",
                "46 title guest addresses across 59 sites in `src/rt/hle.c`.\n",
            )
            errors = lint_doc_truth(doc, root, hst_manifest_tracked=False)
        self.assertTrue(any("frozen HLE census" in error for error in errors))

    def test_dead_repo_commit_link_is_rejected_and_live_passes(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            run_git(["init", "-q"], cwd=root, check=True)
            (root / "a.txt").write_text("x", encoding="utf-8")
            run_git(["add", "."], cwd=root, check=True)
            run_git(["commit", "-qm", "x"], cwd=root, check=True)
            live = run_git(
                ["rev-parse", "HEAD"],
                cwd=root,
                capture_output=True,
                text=True,
                check=True,
            ).stdout.strip()
            run_git(["update-ref", "refs/remotes/origin/main", live], cwd=root, check=True)
            doc = self._write_doc(
                root, "docs/NOTE.md",
                "base https://github.com/Jstar269/nakagawa-recomp/tree/deadbee1234abcd end\n",
            )
            errors = lint_doc_truth(doc, root, hst_manifest_tracked=False)
            self.assertTrue(any("unavailable in public history" in e for e in errors))
            doc.write_text(
                f"base https://github.com/Jstar269/nakagawa-recomp/tree/{live} end\n",
                encoding="utf-8",
            )
            self.assertEqual(lint_doc_truth(doc, root, hst_manifest_tracked=False), [])

    def test_a_commit_only_in_the_local_store_is_not_public_history(self) -> None:
        """Failing-before: `git cat-file -e` passed an unpushed commit and a tree SHA in a commit URL."""
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            run_git(["init", "-q"], cwd=root, check=True)
            (root / "a.txt").write_text("x", encoding="utf-8")
            run_git(["add", "."], cwd=root, check=True)
            run_git(["commit", "-qm", "x"], cwd=root, check=True)

            def rev(name: str) -> str:
                out: str = run_git(["rev-parse", name], cwd=root, capture_output=True, text=True,
                                   check=True).stdout
                return out.strip()

            public = rev("HEAD")
            tree = rev("HEAD^{tree}")
            (root / "a.txt").write_text("y", encoding="utf-8")
            run_git(["commit", "-qam", "unpushed"], cwd=root, check=True)
            unpushed = rev("HEAD")
            doc = self._write_doc(root, "docs/NOTE.md", "placeholder\n")

            def lint(sha: str) -> list[str]:
                doc.write_text(f"see https://github.com/Jstar269/nakagawa-recomp/commit/{sha}\n",
                               encoding="utf-8")
                return lint_doc_truth(doc, root, hst_manifest_tracked=False)

            # No public ref: the link cannot be checked, which is said by name, never passed.
            errors = lint(public)
            self.assertEqual(len(errors), 1, errors)
            self.assertIn("cannot be checked against public history", errors[0])
            run_git(["update-ref", "refs/remotes/origin/main", public], cwd=root, check=True)
            self.assertEqual(lint(public), [])
            for sha in (unpushed, tree):
                with self.subTest(sha=sha):
                    errors = lint(sha)
                    self.assertEqual(len(errors), 1, errors)
                    self.assertIn("unavailable in public history", errors[0])

    def test_truth_snapshot_dir_is_excluded(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            doc = self._write_doc(
                root, "docs/research/project-truth/SNAP.md",
                "The checked-in HST manifest held 46 title guest addresses across 59 sites.\n",
            )
            errors = lint_doc_truth(doc, root, hst_manifest_tracked=False)
            self.assertEqual(errors, [])
            self.assertEqual(lint_doc_links_and_topology(doc, root), [])

    def test_titles_readme_must_name_tracked_manifests(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            run_git(["init", "-q"], cwd=root, check=True)
            titles = root / "assets" / "titles"
            titles.mkdir(parents=True)
            (titles / "synthetic.json").write_text("{}\n", encoding="utf-8")
            (titles / "README.md").write_text("no inventory here\n", encoding="utf-8")
            run_git(["add", "."], cwd=root, check=True)
            errors = lint_titles_readme(root)
            self.assertTrue(any("synthetic.json" in e for e in errors))
            (titles / "README.md").write_text("inventory: synthetic.json\n", encoding="utf-8")
            self.assertEqual(lint_titles_readme(root), [])

    def test_toolchain_baseline_requires_non_current_marker(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            doc_dir = root / "docs"
            doc_dir.mkdir()
            baseline = doc_dir / "archive" / "TOOLCHAIN_BASELINE_2026-08.md"
            baseline.parent.mkdir()
            baseline.write_text("# Toolchain baseline\n", encoding="utf-8")
            self.assertTrue(lint_toolchain_baseline_marker(root))
            baseline.write_text(
                "# Toolchain baseline\n\nSTATUS = HISTORICAL / REFERENCE.\n",
                encoding="utf-8",
            )
            self.assertEqual(lint_toolchain_baseline_marker(root), [])


class TestHostNeutralSeamMap(unittest.TestCase):
    """docs/ARCHITECTURE.md's map of host-neutral parts holds in the source (#4968)."""

    HEADING = "### Host-neutral parts and their seams\n"
    #: Headers that tie a unit to the guest, the player or a host window, GPU or audio device.
    TIED = re.compile(r"(?:^|/)(?:recomp|hle_internal|player_state)\.h$|^(?:SDL3|vulkan)/")
    INCLUDE = re.compile(r'^[ \t]*#[ \t]*include[ \t]*([<"])([^>"]+)[>"]', re.MULTILINE)

    def mapped_rows(self) -> dict[str, str]:
        """Each mapped unit with its "Also needs at link time" cell."""
        text = (ROOT / "docs" / "ARCHITECTURE.md").read_text(encoding="utf-8")
        self.assertEqual(text.count(self.HEADING), 1, "the seam map is missing")
        section = re.split(r"^#{2,3} ", text.split(self.HEADING)[1], maxsplit=1, flags=re.MULTILINE)[0]
        return dict(re.findall(r"^\| [^|]+ \| `(src/[^`]+\.c)` \| [^|]+ \| ([^|]+) \|$", section, re.MULTILINE))

    def include_folders(self) -> list[str]:
        """The project folders the player's build searches for headers (PLAYER_INCLUDES)."""
        makefile = (ROOT / "mk" / "pipeline.mk").read_text(encoding="utf-8")
        flags = re.search(r"^PLAYER_INCLUDES := (.+)$", makefile, re.MULTILINE)
        assert flags is not None, "mk/pipeline.mk no longer sets PLAYER_INCLUDES on one line"
        return re.findall(r"-I(\S+)", flags[1])

    def ties(self, unit: str, root: pathlib.Path = ROOT) -> list[str]:
        """Each tied header that ``unit`` reaches through project includes, with its includer.

        A quoted include that no searched folder holds is reported too: the scan cannot follow it.
        """
        root = root.resolve()
        folders = [root / folder for folder in self.include_folders()]
        found: list[str] = []
        seen: set[pathlib.Path] = set()
        queue = [root / unit]
        while queue:
            path = queue.pop().resolve()
            if path in seen:
                continue
            seen.add(path)
            where = path.relative_to(root).as_posix()
            for quote, name in self.INCLUDE.findall(path.read_text(encoding="utf-8")):
                if self.TIED.search(name):
                    found.append(f"{where} includes {name}")
                    continue
                header = next((f / name for f in (path.parent, *folders) if (f / name).is_file()), None)
                if header is not None:
                    queue.append(header)
                elif quote == '"':
                    found.append(f"{where} includes {name}, which no include folder holds")
        return found

    def link_errors(self, compiler: str, unit: str, needs: str, scratch: pathlib.Path, *flags: str) -> list[str]:
        """What is missing when ``unit`` is linked with only the files ``needs`` names."""
        names = re.findall(r"`(\w+\.c)`", needs)
        if "platform layer" in needs:
            names.append("nk_platform_posix.c")
        sources = [ROOT / unit]
        for name in dict.fromkeys(names):
            sources += [folder / name for folder in (ROOT / "src/core", ROOT / "src/core/generated")
                        if (folder / name).is_file()]
        self.assertEqual(len(sources), 1 + len(set(names)), f"{unit}: a file its row names is missing: {needs}")
        includes = [f"-I{ROOT / folder}" for folder in self.include_folders()]
        includes.append(f"-I{ROOT / 'third_party/libchdr/include'}")
        objects: list[str] = []
        for source in sources:
            obj = scratch / f"{source.stem}{''.join(flags)}.o"
            if not obj.is_file():
                built = subprocess.run([compiler, "-std=c99", "-O0", *flags, *includes, "-c", str(source), "-o", str(obj)],
                                       capture_output=True, text=True, check=False)
                self.assertEqual(built.returncode, 0, built.stderr)
            objects.append(str(obj))
        main = scratch / "main.c"
        main.write_text("int main(void) { return 0; }\n", encoding="utf-8")
        linked = subprocess.run([compiler, str(main), *objects, "-lm", "-o", str(scratch / "linked")],
                                capture_output=True, text=True, check=False, env={**os.environ, "LC_ALL": "C"})
        missing = sorted(set(re.findall(r"undefined reference to [`']([^`']+)'", linked.stderr)))
        if linked.returncode and not missing:
            return [linked.stderr]
        # libchdr is a library of its own, so its row is held to everything but libchdr's functions.
        return [name for name in missing if not ("libchdr" in needs and name.startswith("chd_"))]

    @unittest.skipUnless(sys.platform.startswith("linux"), "links with nk_platform_posix.c on Linux")
    def test_every_mapped_unit_links_with_only_what_its_row_names(self) -> None:
        compiler = shutil.which("gcc") or shutil.which("cc")
        if not compiler:
            self.skipTest("TOOLCHAIN_MISSING: no C compiler on PATH")
        rows = self.mapped_rows()
        expand = rows["src/core/nk_disc_expand.c"]
        with tempfile.TemporaryDirectory() as temp_dir:
            scratch = pathlib.Path(temp_dir)
            for unit, needs in rows.items():
                if "every file its row names" in needs:
                    needs = f"{needs}, {expand}"
                with self.subTest(unit=unit):
                    self.assertEqual(self.link_errors(compiler, unit, needs, scratch), [], needs)
            alone = rows["src/core/nk_iso.c"].split(";")[0]
            with self.subTest(unit="src/core/nk_iso.c without the player's extras"):
                self.assertNotIn("nk_title_catalog.c", alone)
                self.assertEqual(self.link_errors(
                    compiler, "src/core/nk_iso.c", alone, scratch, "-DNK_ISO_NO_PLAYER_EXTRAS"), [], alone)

    def test_the_scan_follows_the_players_include_folders_and_reports_what_it_cannot_find(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            for name, text in (
                ("src/core/unit.c", '#include "iso_reader.h"\n#include <stdio.h>\n'),
                ("src/player/iso_reader.h", '#include "player_state.h"\n'),
                ("src/core/lost.c", '#include "nowhere.h"\n'),
            ):
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).write_text(text, encoding="utf-8")
            self.assertEqual(self.ties("src/core/unit.c", root), ["src/player/iso_reader.h includes player_state.h"])
            self.assertEqual(self.ties("src/core/lost.c", root),
                             ["src/core/lost.c includes nowhere.h, which no include folder holds"])

    def test_every_mapped_unit_is_free_of_guest_player_and_device_headers(self) -> None:
        units = self.mapped_rows()
        self.assertGreaterEqual(len(units), 8, units)
        for unit in units:
            with self.subTest(unit=unit):
                self.assertEqual(self.ties(unit), [])

    def test_the_scan_sees_the_ties_the_map_names(self) -> None:
        for unit, header in (
            ("src/player/iso_reader.c", "player_state.h"),
            ("src/rt/gpu_sdl3vk/sdl3vk.h", "recomp.h"),
            ("src/rt/audio_sdl3.c", "SDL3/SDL.h"),
        ):
            with self.subTest(unit=unit):
                self.assertTrue(any(tie.endswith(header) for tie in self.ties(unit)), self.ties(unit))


class TestHleCensusDocGuard(unittest.TestCase):
    """A CURRENT page may not hand-write HLE census counts as live state.

    The census is generated (`tools/hle_manifest.py --census-json` /
    `--census-markdown`) and the block embedded in the inventory is pinned
    against the generator, so a number typed into a paragraph rots silently.
    These tests pin the three escapes -- generated block, historical label,
    non-CURRENT page -- and the boundary between them.
    """

    STALE = (
        "At revision 8e58c6b the HLE table carried 380 registrations and "
        "59 fake-success stubs.\n"
    )

    def _write_doc(self, root: pathlib.Path, rel: str, text: str) -> pathlib.Path:
        doc = root / rel
        doc.parent.mkdir(parents=True, exist_ok=True)
        doc.write_text(text, encoding="utf-8")
        return doc

    def _taxonomy(self, root: pathlib.Path, rows: str = "") -> dict[str, str]:
        self._write_doc(
            root,
            "docs/README.md",
            "# Docs\n\n| Document | Status | Meaning |\n| :--- | :--- | :--- |\n" + rows,
        )
        return lint_docs.docs_index_statuses(root)

    def test_unlabelled_census_counts_on_a_current_page_are_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            doc = self._write_doc(
                root,
                "docs/HLE_AND_WORKAROUND_INVENTORY.md",
                "The HLE table registers 380 NIDs today, of which 51 are fake-success.\n",
            )
            errors = lint_hle_census_counts(doc, root, self._taxonomy(root))
        self.assertEqual(len(errors), 2, errors)
        self.assertTrue(all("hand-codes an HLE census count" in e for e in errors))
        self.assertTrue(all("--census-markdown" in e for e in errors))

    def test_the_guard_catches_every_census_noun_not_just_the_old_numbers(self) -> None:
        # A denylist of numbers that already drifted would miss the next drift.
        claims = [
            "The table has 512 registrations.\n",
            "There are 512 NIDs in the table.\n",
            "512 handlers are registered.\n",
            "512 import registrations were added.\n",
            "3 fake-success stubs remain.\n",
            "1 controlled unsupported registration is documented.\n",
        ]
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            statuses = self._taxonomy(root)
            for claim in claims:
                with self.subTest(claim=claim.strip()):
                    doc = self._write_doc(root, "docs/PORTING.md", claim)
                    self.assertTrue(lint_hle_census_counts(doc, root, statuses))

    def test_an_unindexed_document_is_treated_as_current(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            doc = self._write_doc(root, "docs/NEW_PAGE.md", "There are 380 registrations.\n")
            self.assertTrue(lint_hle_census_counts(doc, root, {}))
            doc = self._write_doc(root, "README.md", "The layer has 380 registrations.\n")
            self.assertTrue(lint_hle_census_counts(doc, root, {}))

    def test_a_past_verb_counts_only_directly_before_an_uncharged_count(self) -> None:
        cases = (
            ("The census was 380 registrations and 51 fake-success stubs.\n", 0),
            ("The census fell to about 51 fake-success stubs.\n", 0),
            # Comparatives bound a figure; they do not capture one.
            ("The census was over 380 registrations.\n", 1),
            ("There were 380 registrations added.\n", 1),
            ("There were 380 registrations across every library family in the "
             "table, all of them added.\n", 1),
            ("Coverage was improved and now has 380 registrations.\n", 1),
            ("The census was 380 registrations and is 51 fake-success stubs.\n", 1),
        )
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            statuses = self._taxonomy(root)
            for claim, expected in cases:
                with self.subTest(claim=claim.strip()):
                    doc = self._write_doc(root, "docs/AUDIT.md", claim)
                    errors = lint_hle_census_counts(doc, root, statuses)
                    self.assertEqual(len(errors), expected, errors)

    def test_an_explicitly_labelled_historical_count_is_allowed(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            statuses = self._taxonomy(root)
            for claim in (
                self.STALE,
                "The census was 380 registrations at 8e58c6b; generate the live "
                "figure with `tools/hle_manifest.py --census`.\n",
                "Capture-time example: 404 NIDs, 406 NIDs, 322 NIDs, 319 NIDs.\n",
            ):
                with self.subTest(claim=claim.strip()):
                    doc = self._write_doc(root, "docs/AUDIT.md", claim)
                    self.assertEqual(lint_hle_census_counts(doc, root, statuses), [])

    def test_archive_and_non_current_pages_are_exempt(self) -> None:
        rows = (
            "| `archive/OLD_AUDIT.md` | ARCHIVED | Pre-republication audit |\n"
            "| `OLD_STATUS.md` | HISTORICAL | Pre-republication evidence |\n"
            "| `DATED_REFERENCE.md` | REFERENCE | Dated evidence |\n"
            "| `SUPERSEDED_PLAN.md` | SUPERSEDED | Superseded by inline markers |\n"
            "| `DRAFT_SPEC.md` | DRAFT | Intent, not built state |\n"
        )
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            statuses = self._taxonomy(root, rows)
            exempt = [
                "docs/archive/UNINDEXED_OLD.md",
                "docs/archive/OLD_AUDIT.md",
                "docs/OLD_STATUS.md",
                "docs/DATED_REFERENCE.md",
                "docs/SUPERSEDED_PLAN.md",
                "docs/DRAFT_SPEC.md",
            ]
            for rel in exempt:
                with self.subTest(rel=rel):
                    doc = self._write_doc(root, rel, self.STALE)
                    self.assertEqual(lint_hle_census_counts(doc, root, statuses), [])

    def test_the_generated_census_block_is_exempt_and_its_boundary_is_exact(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            statuses = self._taxonomy(root)
            doc = self._write_doc(
                root,
                "docs/HLE_AND_WORKAROUND_INVENTORY.md",
                "Preamble.\n\n"
                f"{lint_docs.HLE_CENSUS_BLOCK_BEGIN}\n"
                "370 handlers across 21 API families, 380 registrations.\n"
                f"{lint_docs.HLE_CENSUS_BLOCK_END}\n"
                "370 handlers across 21 API families.\n",
            )
            errors = lint_hle_census_counts(doc, root, statuses)
        self.assertEqual(len(errors), 1, errors)
        self.assertIn(":6:", errors[0])

    def test_census_markers_exempt_only_the_generated_inventory(self) -> None:
        """Failing-before: the markers exempted any CURRENT page, and a lone BEGIN the rest of it."""
        block = (
            f"{lint_docs.HLE_CENSUS_BLOCK_BEGIN}\n"
            "412 registrations.\n"
            f"{lint_docs.HLE_CENSUS_BLOCK_END}\n"
        )
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            statuses = self._taxonomy(root)
            doc = self._write_doc(root, "docs/PORTING.md", block)
            errors = lint_hle_census_counts(doc, root, statuses)
            self.assertEqual(sum("carries a generated HLE census marker" in e for e in errors), 2, errors)
            self.assertTrue(any(":2:" in e and "hand-codes" in e for e in errors), errors)

            cases = {
                "unterminated": (f"{lint_docs.HLE_CENSUS_BLOCK_BEGIN}\n412 registrations.\n",
                                 "never closed"),
                "stray end": (f"{lint_docs.HLE_CENSUS_BLOCK_END}\n412 registrations.\n",
                              "never opened"),
                "nested": (f"{lint_docs.HLE_CENSUS_BLOCK_BEGIN}\n{block}412 registrations.\n",
                           "inside the one opened at line 1"),
            }
            for name, (text, marker_error) in cases.items():
                with self.subTest(case=name):
                    doc = self._write_doc(root, lint_docs.HLE_CENSUS_BLOCK_DOC, text)
                    errors = lint_hle_census_counts(doc, root, statuses)
                    self.assertTrue(any(marker_error in e for e in errors), errors)
                    if name != "nested":
                        self.assertTrue(any("hand-codes" in e for e in errors), errors)

    def test_a_bare_then_is_not_a_historical_label(self) -> None:
        """Failing-before: any line containing "then" skipped every count on it."""
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            statuses = self._taxonomy(root)
            doc = self._write_doc(root, "docs/PORTING.md",
                                  "There are 412 registrations; then run the census.\n")
            self.assertEqual(len(lint_hle_census_counts(doc, root, statuses)), 1)
            doc = self._write_doc(root, "docs/PORTING.md",
                                  "Count at the time: 412 registrations.\n")
            self.assertEqual(lint_hle_census_counts(doc, root, statuses), [])

    def test_the_repository_inventory_passes_the_census_guard(self) -> None:
        doc = ROOT / "docs" / "HLE_AND_WORKAROUND_INVENTORY.md"
        self.assertEqual(lint_hle_census_counts(doc, ROOT), [])

    def test_the_guard_is_load_bearing_in_the_full_lint_run(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            (root / "docs").mkdir()
            self._write_doc(root, "docs/README.md", "# Docs\n")
            self._write_doc(root, "docs/PORTING.md", "There are 380 registrations.\n")
            with patch.object(lint_docs, "get_tracked_markdown_files", return_value=[
                root / "docs" / "PORTING.md"
            ]), patch.object(lint_docs, "_is_hst_manifest_tracked", return_value=True):
                errors = run_all_doc_lints(root)
        self.assertTrue(any("hand-codes an HLE census count" in e for e in errors), errors)


class TestCapabilityDispositionTable(unittest.TestCase):
    """The per-capability disposition of the retired web UI must name real evidence.

    Every row answers one question a consumer asks before adding an ISO: what does
    this product actually do, on which surface, and which test proves it. A row that
    cannot answer is the failure this table exists to prevent, so the linter rejects
    a missing section, an unknown status, a PASS/PARTIAL row whose test path does not
    exist, and an UNBUILT/DROPPED row with no tracking issue.
    """

    HEADER = (
        "| ID | Capability | Status | Surface | Owning evidence |\n"
        "| --- | :--- | :---: | :--- | :--- |\n"
    )

    @staticmethod
    def _matrix(root: pathlib.Path, rows: str) -> pathlib.Path:
        root.mkdir(parents=True, exist_ok=True)
        (root / "tools").mkdir(exist_ok=True)
        (root / "tools" / "test_nk_core.py").write_text("# scratch\n", encoding="utf-8")
        doc = root / lint_docs.CAPABILITY_MATRIX_DOC
        doc.parent.mkdir(parents=True, exist_ok=True)
        doc.write_text(
            "# Native UI Regression Matrix\n\n"
            f"{lint_docs.CAPABILITY_TABLE_BEGIN}\n\n"
            f"{TestCapabilityDispositionTable.HEADER}{rows}"
            f"{lint_docs.CAPABILITY_TABLE_END}\n",
            encoding="utf-8",
        )
        return doc

    def test_repository_disposition_table_is_complete(self) -> None:
        errors = lint_capability_disposition_table(ROOT)
        self.assertEqual(
            errors,
            [],
            "the capability disposition table declares no valid status or evidence:\n"
            + "\n".join(errors),
        )

    def test_pass_row_naming_an_existing_test_is_accepted(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            self._matrix(
                root,
                "| `ISO_ADD` | Add an ISO | **PASS** | native player | "
                "`tools/test_nk_core.py` |\n",
            )
            errors = lint_capability_disposition_table(root)
        self.assertEqual(errors, [])

    def test_unknown_status_is_rejected(self) -> None:
        """The older vocabularies (`IN_PROGRESS`, `NOT_SUPPORTED`) escape both rules."""
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            self._matrix(
                root,
                "| `MULTI_TITLE` | Many discs | IN_PROGRESS | native player | "
                "`tools/test_nk_core.py` |\n",
            )
            errors = lint_capability_disposition_table(root)
        self.assertTrue(
            any("has status 'IN_PROGRESS'" in error for error in errors), errors)

    def test_pass_row_naming_a_test_that_does_not_exist_is_rejected(self) -> None:
        """A named test that was never written is an unbacked claim, so it must fail."""
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            self._matrix(
                root,
                "| `HUD` | Frame overlay | PASS | native runtime | "
                "`tools/test_never_written.py` |\n",
            )
            errors = lint_capability_disposition_table(root)
            self.assertTrue(
                any("names no repository path that exists" in error for error in errors), errors)
            # The same row becomes valid once the path it names actually exists.
            (root / "tools" / "test_never_written.py").write_text("# scratch\n", encoding="utf-8")
            self.assertEqual(lint_capability_disposition_table(root), [])

    def test_pass_row_naming_only_a_command_is_rejected(self) -> None:
        """A backticked make target is not a repository path and proves nothing."""
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            self._matrix(
                root,
                "| `HUD` | Frame overlay | PASS | native runtime | "
                "`mingw32-make display-smoke-player` |\n",
            )
            errors = lint_capability_disposition_table(root)
        self.assertTrue(any("names no backticked repository test path" in error for error in errors),
                        errors)

    def test_unbuilt_row_without_an_issue_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            self._matrix(
                root,
                "| `VRAM_VIEWER` | Guest VRAM inspection | UNBUILT | none | "
                "Not implemented yet. |\n",
            )
            errors = lint_capability_disposition_table(root)
            self.assertTrue(
                any("UNBUILT row VRAM_VIEWER names no tracking issue" in error for error in errors),
                errors)
            doc = root / lint_docs.CAPABILITY_MATRIX_DOC
            doc.write_text(
                doc.read_text(encoding="utf-8").replace(
                    "Not implemented yet. |",
                    "In the works: [#314](https://github.com/Jstar269/nakagawa-recomp/issues/314) |"),
                encoding="utf-8",
            )
            self.assertEqual(lint_capability_disposition_table(root), [])

    def test_dropped_row_without_a_reference_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            self._matrix(
                root,
                "| `DASHBOARD` | Localhost web dashboard | DROPPED | none | "
                "The browser UI is gone. |\n",
            )
            errors = lint_capability_disposition_table(root)
        self.assertTrue(
            any("DROPPED row DASHBOARD names no tracking issue" in error for error in errors),
            errors)

    def test_missing_or_empty_table_fails_closed(self) -> None:
        """No table, and an empty table, must both be errors rather than an agreeing set."""
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            (root / "docs").mkdir()
            doc = root / lint_docs.CAPABILITY_MATRIX_DOC
            doc.write_text("# Native UI Regression Matrix\n\n## 1. Status\n\nNo table yet.\n",
                           encoding="utf-8")
            errors = lint_capability_disposition_table(root)
            self.assertTrue(
                any("must be delimited by exactly one" in error for error in errors), errors)
            self._matrix(root, "")
            errors = lint_capability_disposition_table(root)
            self.assertTrue(any("declares no rows" in error for error in errors), errors)

    def test_wrong_column_count_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            self._matrix(
                root,
                "| `HUD` | Frame overlay | PASS | native runtime |\n",
            )
            errors = lint_capability_disposition_table(root)
        self.assertTrue(any("has 4 columns, not 5" in error for error in errors), errors)


# The native UI regression matrix (#314). lint_docs proves that a PASS or PARTIAL row names
# an existing path. The rules below add what that cannot prove: a PASS names a test file,
# every section 2 checklist item carries a status with real evidence, and the matrix names
# no open font family, makes no bundled-font claim and states no unmeasured latency.
NATIVE_UI_CHECKLIST_HEADING = "## 2. Regression gate checklist for native slices"
NATIVE_UI_CHECKLIST_ITEM_PAT = re.compile(r"^(\d+)\. (.*)$")
NATIVE_UI_ITEM_STATUS_PAT = re.compile(r"^\*\*(PASS|PARTIAL|UNBUILT)\*\*\s")
NATIVE_UI_OPEN_FONT_PAT = re.compile(
    r"\b(?:M PLUS|Rubik|Nunito|Teko|Bebas|Inter|Roboto Flex|JetBrains Mono|"
    r"Intel One Mono|Kosugi|Zen Maru)\b")
NATIVE_UI_BUNDLED_FONT_PAT = re.compile(r"bundl|embedded", re.IGNORECASE)
NATIVE_UI_LATENCY_PAT = re.compile(
    r"(?:<|&lt;|\bunder\b|\bwithin\b|\bless than\b)\s*\d+(?:\.\d+)?\s*ms\b", re.IGNORECASE)


def _is_test_file(rel_path: str) -> bool:
    """A test file lives under tests/, is named test_*, or is a *selftest* source."""
    name = PurePosixPath(rel_path).name
    return rel_path.startswith("tests/") or name.startswith("test_") or "selftest" in name


def _native_ui_matrix(repo_root: pathlib.Path) -> tuple[str, list[str]]:
    doc = repo_root / lint_docs.CAPABILITY_MATRIX_DOC
    if not doc.is_file():
        return "", [f"{lint_docs.CAPABILITY_MATRIX_DOC}: is missing"]
    return doc.read_text(encoding="utf-8"), []


def _native_ui_pass_rows_without_test_file(repo_root: pathlib.Path) -> list[str]:
    text, errors = _native_ui_matrix(repo_root)
    if errors:
        return errors
    section, first_line, errors = lint_docs._marked_capability_section(
        text, lint_docs.CAPABILITY_MATRIX_DOC)
    if errors:
        return errors
    for offset, line in enumerate(section):
        cells = lint_docs._capability_row_cells(line)
        if cells is None or len(cells) != lint_docs.CAPABILITY_COLUMN_COUNT:
            continue
        if cells[2].strip().strip("*_").strip() != "PASS":
            continue
        existing = lint_docs._existing_capability_paths(cells[4], repo_root)
        if not any(_is_test_file(path) for path in existing):
            errors.append(
                f"{lint_docs.CAPABILITY_MATRIX_DOC}:{first_line + offset}: PASS row "
                f"{cells[0].strip('` ')} names no existing test file")
    return errors


def _native_ui_checklist_errors(repo_root: pathlib.Path) -> list[str]:
    text, errors = _native_ui_matrix(repo_root)
    if errors:
        return errors
    label = lint_docs.CAPABILITY_MATRIX_DOC
    lines = text.splitlines()
    headings = [i for i, line in enumerate(lines) if line.strip() == NATIVE_UI_CHECKLIST_HEADING]
    if len(headings) != 1:
        return [f"{label}: the section 2 checklist heading must appear exactly once"]
    start = headings[0]
    end = next((i for i in range(start + 1, len(lines)) if lines[i].startswith("## ")),
               len(lines))
    items: list[tuple[int, str, str]] = []
    for offset, line in enumerate(lines[start + 1:end]):
        lineno = start + 2 + offset
        if "[ ]" in line or "[x]" in line.lower():
            errors.append(f"{label}:{lineno}: a checkbox records no evidence; use a status")
        match = NATIVE_UI_CHECKLIST_ITEM_PAT.match(line)
        if match:
            items.append((lineno, match.group(1), match.group(2)))
        elif items and line.startswith("   ") and line.strip():
            lineno_, number_, body_ = items[-1]
            items[-1] = (lineno_, number_, f"{body_} {line.strip()}")
    if not items:
        errors.append(f"{label}: section 2 declares no checklist items")
    for lineno, number, item in items:
        status = NATIVE_UI_ITEM_STATUS_PAT.match(item)
        if status is None:
            errors.append(f"{label}:{lineno}: checklist item {number} has no PASS, PARTIAL "
                          "or UNBUILT status")
            continue
        for named in lint_docs.CAPABILITY_PATH_TOKEN_PAT.findall(item):
            if not (repo_root / named).exists():
                errors.append(f"{label}:{lineno}: checklist item {number} names a missing "
                              f"path {named}")
        existing = lint_docs._existing_capability_paths(item, repo_root)
        kind = status.group(1)
        if kind == "PASS" and not any(_is_test_file(path) for path in existing):
            errors.append(f"{label}:{lineno}: PASS checklist item {number} names no existing "
                          "test file")
        elif kind == "PARTIAL" and not existing:
            errors.append(f"{label}:{lineno}: PARTIAL checklist item {number} names no "
                          "existing path")
        elif kind == "UNBUILT" and not lint_docs.CAPABILITY_ISSUE_REF_PAT.search(item):
            errors.append(f"{label}:{lineno}: UNBUILT checklist item {number} names no "
                          "tracking issue")
    return errors


def _native_ui_units(text: str) -> list[str]:
    """Split Markdown into units: a table row, a list item with its continuation, or a paragraph."""
    units: list[str] = []
    for line in text.splitlines():
        stripped = line.strip()
        if not stripped:
            units.append("")
        elif re.match(r"(?:\d+\. |- |\|)", stripped) or not units or not units[-1]:
            units.append(stripped)
        else:
            units[-1] += " " + stripped
    return [unit for unit in units if unit]


def _native_ui_font_errors(repo_root: pathlib.Path) -> list[str]:
    text, errors = _native_ui_matrix(repo_root)
    if errors:
        return errors
    label = lint_docs.CAPABILITY_MATRIX_DOC
    for unit in _native_ui_units(text):
        snippet = unit[:72]
        if NATIVE_UI_OPEN_FONT_PAT.search(unit):
            errors.append(f"{label}: names an open font family the player does not ship: "
                          f"{snippet!r}")
        if re.search(r"font", unit, re.IGNORECASE) and NATIVE_UI_BUNDLED_FONT_PAT.search(unit):
            errors.append(f"{label}: makes a bundled-font claim: {snippet!r}")
    return errors


def _native_ui_latency_errors(repo_root: pathlib.Path) -> list[str]:
    text, errors = _native_ui_matrix(repo_root)
    if errors:
        return errors
    label = lint_docs.CAPABILITY_MATRIX_DOC
    for match in NATIVE_UI_LATENCY_PAT.finditer(text):
        lineno = text.count("\n", 0, match.start()) + 1
        errors.append(f"{label}:{lineno}: states a latency threshold no measurement backs; "
                      "remove it or mark it UNMEASURED")
    return errors


class TestNativeUiMatrixEvidence(unittest.TestCase):
    """The native UI matrix must not claim more than its tests and source show (#314)."""

    GOOD_ROW = ("| `HUD` | Frame overlay | **PASS** | native player | "
                "`tests/native/test_ok.c` |\n")
    GOOD_CHECKLIST = (
        "1. **PASS** **Build:** `tests/native/test_ok.c` runs in `native-core-tests`.\n"
        "2. **PARTIAL** **Window:** `src/player/main.c` presents the window. Window latency is\n"
        "   UNMEASURED.\n"
        "3. **UNBUILT** **Viewer:** not built; see "
        "[#314](https://github.com/Jstar269/nakagawa-recomp/issues/314).\n"
    )

    @staticmethod
    def _matrix(root: pathlib.Path, table_rows: str = "", checklist: str = "",
                extra: str = "") -> pathlib.Path:
        for rel in ("tests/native/test_ok.c", "src/player/main.c", "docs/DEBUGGING.md"):
            (root / rel).parent.mkdir(parents=True, exist_ok=True)
            (root / rel).write_text("/* scratch */\n", encoding="utf-8")
        doc = root / lint_docs.CAPABILITY_MATRIX_DOC
        doc.parent.mkdir(parents=True, exist_ok=True)
        doc.write_text(
            "# Native UI Regression Matrix\n\n"
            f"{lint_docs.CAPABILITY_TABLE_BEGIN}\n\n"
            f"{TestCapabilityDispositionTable.HEADER}{table_rows}"
            f"{lint_docs.CAPABILITY_TABLE_END}\n\n"
            f"{extra}"
            f"{NATIVE_UI_CHECKLIST_HEADING}\n\n{checklist}",
            encoding="utf-8",
        )
        return root

    def test_repository_pass_rows_name_a_test_file(self) -> None:
        errors = _native_ui_pass_rows_without_test_file(ROOT)
        self.assertEqual(errors, [], "PASS rows without a test file:\n" + "\n".join(errors))

    def test_repository_checklist_items_carry_status_and_evidence(self) -> None:
        errors = _native_ui_checklist_errors(ROOT)
        self.assertEqual(errors, [], "section 2 checklist evidence:\n" + "\n".join(errors))

    def test_repository_matrix_names_no_open_font_family_or_bundled_font(self) -> None:
        errors = _native_ui_font_errors(ROOT)
        self.assertEqual(errors, [], "font claims the player cannot back:\n" + "\n".join(errors))

    def test_repository_matrix_states_no_unmeasured_latency_threshold(self) -> None:
        errors = _native_ui_latency_errors(ROOT)
        self.assertEqual(errors, [], "unmeasured latency thresholds:\n" + "\n".join(errors))

    def test_well_formed_matrix_is_accepted(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = self._matrix(pathlib.Path(temp_dir), self.GOOD_ROW, self.GOOD_CHECKLIST)
            self.assertEqual(_native_ui_pass_rows_without_test_file(root), [])
            self.assertEqual(_native_ui_checklist_errors(root), [])
            self.assertEqual(_native_ui_font_errors(root), [])
            self.assertEqual(_native_ui_latency_errors(root), [])

    def test_pass_row_citing_only_a_document_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = self._matrix(
                pathlib.Path(temp_dir),
                "| `FB` | Framebuffer | **PASS** | native runtime | `docs/DEBUGGING.md` |\n",
                self.GOOD_CHECKLIST)
            errors = _native_ui_pass_rows_without_test_file(root)
        self.assertTrue(any("PASS row FB names no existing test file" in error
                            for error in errors), errors)

    def test_checklist_without_status_checkbox_or_evidence_is_rejected(self) -> None:
        checklist = (
            "1. [ ] **Build:** `src/player/main.c` builds.\n"
            "2. **PASS** **Window:** `src/player/main.c` presents the window.\n"
            "3. **PASS** **Viewer:** `docs/DEBUGGING.md` shows the viewer.\n"
            "4. **PARTIAL** **Frame:** `tools/test_missing_frame.py` is partial.\n"
            "5. **UNBUILT** **VRAM:** not built yet.\n")
        with tempfile.TemporaryDirectory() as temp_dir:
            root = self._matrix(pathlib.Path(temp_dir), self.GOOD_ROW, checklist)
            errors = "\n".join(_native_ui_checklist_errors(root))
        self.assertIn("a checkbox records no evidence", errors)
        self.assertIn("checklist item 1 has no PASS, PARTIAL or UNBUILT status", errors)
        self.assertIn("PASS checklist item 2 names no existing test file", errors)
        self.assertIn("PASS checklist item 3 names no existing test file", errors)
        self.assertIn("checklist item 4 names a missing path tools/test_missing_frame.py",
                      errors)
        self.assertIn("PARTIAL checklist item 4 names no existing path", errors)
        self.assertIn("UNBUILT checklist item 5 names no tracking issue", errors)

    def test_bundled_font_claim_and_open_font_family_are_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = self._matrix(pathlib.Path(temp_dir), self.GOOD_ROW, self.GOOD_CHECKLIST,
                                extra="The repository bundles the Rubik font with the player.\n\n")
            errors = "\n".join(_native_ui_font_errors(root))
            control = self._matrix(pathlib.Path(temp_dir) / "control", self.GOOD_ROW,
                                   self.GOOD_CHECKLIST,
                                   extra="No font file ships with the player.\n\n")
            control_errors = _native_ui_font_errors(control)
        self.assertIn("names an open font family", errors)
        self.assertIn("makes a bundled-font claim", errors)
        self.assertEqual(control_errors, [])

    def test_unmeasured_latency_threshold_is_rejected(self) -> None:
        checklist = (
            "1. **PASS** **Build:** `tests/native/test_ok.c` runs.\n"
            "2. **PARTIAL** **Window:** the window must appear\n"
            "   within 100 ms of launch, per `src/player/main.c`.\n")
        with tempfile.TemporaryDirectory() as temp_dir:
            root = self._matrix(pathlib.Path(temp_dir), self.GOOD_ROW, checklist)
            errors = _native_ui_latency_errors(root)
        self.assertTrue(any("latency threshold no measurement backs" in error
                            for error in errors), errors)



class RetiredIssueDenylistExpiry(unittest.TestCase):
    """GitHub numbers issues and PRs from one sequence, so the public repository
    reallocates the private-era numbers over time. A denylist entry that has been
    reallocated flags a LIVE object and blocks legitimate work, so the module must
    refuse to load with one present."""

    def test_no_denylisted_number_is_already_reallocated(self) -> None:
        self.assertTrue(
            all(n > lint_docs.PUBLIC_ISSUE_NUMBER_FRONTIER
                for n in lint_docs.RETIRED_PRIVATE_ISSUE_NUMBERS),
            "a denylisted number is at or below the public numbering frontier",
        )

    # The URL form the denylist matches, with the number captured. Case-insensitive
    # because tracked files spell the repository both `Nakagawa-Recomp` and
    # `nakagawa-recomp`; GitHub resolves either.
    CITED_ISSUE_URL = re.compile(
        r"github\.com/Jstar269/nakagawa-recomp/(?:issues|pull)/(\d+)\b", re.IGNORECASE)

    def _highest_cited_issue_number(self) -> int:
        """The highest issue or PR number a tracked file links to. Any such number is
        a live public object, whatever PUBLIC_ISSUE_NUMBER_FRONTIER says."""
        result = run_git(
            ["grep", "-I", "-h", "-o", "-i", "-E",
             r"github\.com/Jstar269/nakagawa-recomp/(issues|pull)/[0-9]+"],
            cwd=ROOT, capture_output=True, text=True, encoding="utf-8", errors="replace",
        )
        # git grep exits 1 when nothing matches; anything else is a real failure.
        self.assertIn(result.returncode, (0, 1), result.stderr)
        cited = [int(m.group(1)) for m in self.CITED_ISSUE_URL.finditer(result.stdout)]
        return max(cited, default=0)

    def _assert_denylist_above_live_numbers(self) -> None:
        live = max(self._highest_cited_issue_number(), lint_docs.PUBLIC_ISSUE_NUMBER_FRONTIER)
        live_entries = sorted(n for n in lint_docs.RETIRED_PRIVATE_ISSUE_NUMBERS if n <= live)
        if live_entries:
            self.fail(
                f"RETIRED_PRIVATE_ISSUE_NUMBERS {live_entries} are at or below {live}, the "
                "highest of PUBLIC_ISSUE_NUMBER_FRONTIER and the issue/PR numbers tracked "
                "files cite, so they name live public objects; remove them"
            )

    def test_no_denylisted_number_is_cited_as_a_live_public_object(self) -> None:
        """The frontier constant may lag the public repository, so the denylist is
        also checked against the numbers the tracked tree actually links to: every
        entry must be above both."""
        self._assert_denylist_above_live_numbers()

    def test_the_tree_check_is_load_bearing(self) -> None:
        """MUTATION: a denylisted number above the frontier but below a number the
        tree cites must fail the check."""
        cited = self._highest_cited_issue_number()
        if cited <= lint_docs.PUBLIC_ISSUE_NUMBER_FRONTIER + 1:
            self.skipTest("the tree cites no number above the frontier to mutate against")
        with patch.object(lint_docs, "RETIRED_PRIVATE_ISSUE_NUMBERS",
                          (lint_docs.PUBLIC_ISSUE_NUMBER_FRONTIER + 1,)):
            with self.assertRaises(AssertionError) as caught:
                self._assert_denylist_above_live_numbers()
        self.assertIn("name live public objects", str(caught.exception))

    ANCHOR = "RETIRED_PRIVATE_ISSUE_NUMBERS: tuple[int, ...] = ()"

    def _load_with_denylist(self, numbers: str) -> dict:
        source = (ROOT / "tools" / "lint_docs.py").read_text(encoding="utf-8")
        mutated = source.replace(
            self.ANCHOR, f"RETIRED_PRIVATE_ISSUE_NUMBERS: tuple[int, ...] = ({numbers},)", 1)
        self.assertNotEqual(mutated, source, "mutation anchor not found")
        namespace = {"__file__": str(ROOT / "tools" / "lint_docs.py"), "__name__": "tools.x", "__package__": "tools"}
        exec(compile(mutated, "lint_docs", "exec"), namespace)  # noqa: S102
        return namespace

    def test_the_frontier_guard_is_load_bearing(self) -> None:
        """MUTATION: reintroduce a reallocated number and the module must refuse to
        load, rather than silently flagging a live public issue."""
        with self.assertRaises(ValueError) as caught:
            self._load_with_denylist(str(lint_docs.PUBLIC_ISSUE_NUMBER_FRONTIER))
        self.assertIn("reallocated", str(caught.exception))

    def test_a_denylisted_number_is_caught_and_a_live_one_is_not(self) -> None:
        """Every private-era number has been reallocated, so the live denylist is empty.
        The mechanism must still flag a number above the frontier and nothing else."""
        dead = lint_docs.PUBLIC_ISSUE_NUMBER_FRONTIER + 1000
        pattern = self._load_with_denylist(str(dead))["RETIRED_PRIVATE_ISSUE_URLS"]
        self.assertTrue(pattern.search(f"see github.com/Jstar269/nakagawa-recomp/issues/{dead} x"))
        live = f"github.com/Jstar269/nakagawa-recomp/issues/{lint_docs.PUBLIC_ISSUE_NUMBER_FRONTIER}"
        self.assertIsNone(pattern.search(live))

    def test_an_empty_denylist_matches_no_issue_url(self) -> None:
        self.assertEqual(lint_docs.RETIRED_PRIVATE_ISSUE_NUMBERS, ())
        self.assertIsNone(lint_docs.RETIRED_PRIVATE_ISSUE_URLS.search(
            "https://github.com/Jstar269/nakagawa-recomp/issues/301"))


# --- tools/README.md module index -------------------------------------------------
#
# The index is the discoverability contract for tools/: a reader must be able to find
# every top-level module and what it does, and a module that exists but is not indexed
# is invisible to the next contributor. The subpackage list is the same contract one
# level down. Both sets are therefore compared against the tracked tree exactly, in
# both directions.

TOOLS_README = pathlib.Path(__file__).resolve().parent / "README.md"
TOOLS_DIR = "tools"
TOOLS_INDEX_BEGIN = "<!-- tools-index:begin -->"
TOOLS_INDEX_END = "<!-- tools-index:end -->"
TOOLS_SUBPACKAGES_BEGIN = "<!-- tools-subpackages:begin -->"
TOOLS_SUBPACKAGES_END = "<!-- tools-subpackages:end -->"

# An index entry is a list item or a table row inside a delimited section. The first
# backticked ``*.py`` token on such a line is the indexed module; later tokens are
# descriptive cross-references, so a row may mention a sibling tool freely. A
# backticked *path* such as ``nk_core/fonts.py`` matches no token at all rather than
# being read as the bare ``fonts.py``, and the lookbehind rejects a token still glued
# to a path or an identifier. At most three leading spaces count: four spaces or a tab
# opens an indented code block, which documents the row format rather than declaring
# a row, and fenced blocks are examples too, so neither kind of example is an entry.
TOOLS_INDEX_ENTRY_PAT = re.compile(r"^ {0,3}(?:[-*+]\s|\d+[.)]\s|\|)")
TOOLS_MODULE_TOKEN_PAT = re.compile(r"(?<![\w./-])`([A-Za-z0-9_]+\.py)`")
TOOLS_SUBPACKAGE_TOKEN_PAT = re.compile(r"(?<![\w./-])`([A-Za-z0-9_]+)/`")
TOOLS_FENCE_PAT = re.compile(r"^\s*(?:```|~~~)")


def marked_section(readme_text: str, begin: str, end: str, label: str) -> tuple[list[str], int, list[str]]:
    """Return a marker-delimited section's lines, its 1-based first line, and errors.

    Fails closed: a missing, duplicated or inverted marker pair is an error rather
    than an empty section, because an empty section would silently agree with an
    empty inventory.
    """
    errors: list[str] = []
    lines = readme_text.splitlines()
    begins = [i for i, line in enumerate(lines) if line.strip() == begin]
    ends = [i for i, line in enumerate(lines) if line.strip() == end]
    if len(begins) != 1 or len(ends) != 1:
        errors.append(
            f"{TOOLS_README.name}: the {label} must be delimited by exactly one "
            f"'{begin}' / '{end}' pair"
        )
        return [], 0, errors
    if ends[0] <= begins[0]:
        errors.append(f"{TOOLS_README.name}: the {label} end marker appears before its begin marker")
        return [], 0, errors
    return lines[begins[0] + 1:ends[0]], begins[0] + 2, errors


def marked_entries(section_lines: list[str], first_line: int, token_pat: re.Pattern[str]) -> list[tuple[str, int]]:
    """Return the (token, line) pairs a marker-delimited section declares as entries."""
    entries: list[tuple[str, int]] = []
    in_fence = False
    for offset, line in enumerate(section_lines):
        if TOOLS_FENCE_PAT.match(line):
            in_fence = not in_fence
            continue
        if in_fence or not TOOLS_INDEX_ENTRY_PAT.match(line):
            continue
        match = token_pat.search(line)
        if match:
            entries.append((match.group(1), first_line + offset))
    return entries


def parse_tools_index(readme_text: str) -> tuple[list[tuple[str, int]], list[str]]:
    """Return the indexed tool modules (name, line) in file order, plus structural errors.

    Fails closed: an absent, duplicated, inverted or empty index section is reported as
    an error rather than as an empty set, because an empty set would silently agree with
    an empty module list.
    """
    section, first_line, errors = marked_section(
        readme_text, TOOLS_INDEX_BEGIN, TOOLS_INDEX_END, "module index")
    entries = marked_entries(section, first_line, TOOLS_MODULE_TOKEN_PAT)
    if not errors and not entries:
        errors.append(f"{TOOLS_README.name}: the module index section lists no tool modules")
    return entries, errors


def parse_tools_subpackages(readme_text: str) -> tuple[list[tuple[str, int]], list[str]]:
    """Return the listed tool subpackages (name, line) in file order, plus errors.

    An empty list is not an error here: whether the list must be non-empty depends on
    the tracked tree, so :func:`lint_tools_index` decides that.
    """
    section, first_line, errors = marked_section(
        readme_text, TOOLS_SUBPACKAGES_BEGIN, TOOLS_SUBPACKAGES_END, "subpackage list")
    return marked_entries(section, first_line, TOOLS_SUBPACKAGE_TOKEN_PAT), errors


def tracked_tools_paths(repo_root: pathlib.Path) -> set[str]:
    """Return every tracked path under ``tools/``, normalised to POSIX separators.

    Tracked rather than on-disk so a developer's scratch file is not a documentation
    obligation, and read from the index rather than the worktree so a local run before
    staging reports the set hosted CI will see.
    """
    result = run_git(
        ["ls-files", "--", TOOLS_DIR],
        cwd=repo_root,
        capture_output=True,
        text=True,
        check=True,
    )
    return {
        line.strip().replace("\\", "/")
        for line in result.stdout.splitlines()
        if line.strip()
    }


def tracked_tool_modules(repo_root: pathlib.Path) -> set[str]:
    """Return the tracked top-level ``tools/*.py`` module names.

    Subpackage files are excluded by the depth filter and are the subject of
    :func:`tracked_tool_subpackages` instead.
    """
    return {
        PurePosixPath(path).name
        for path in tracked_tools_paths(repo_root)
        if path.count("/") == 1 and path.endswith(".py")
    }


def tracked_tool_subpackages(repo_root: pathlib.Path) -> set[str]:
    """Return the names of the tracked ``tools/`` subdirectories.

    Derived from every tracked file at any depth rather than from ``*.py``, so a
    subpackage holding only data or only scripts (``tools/psp_oracle/manifest.json``,
    ``tools/ghidra_scripts/*.java``) is still a subpackage a reader must be able to
    find. Only the top-level directory is named, which is what the README lists.
    """
    return {
        PurePosixPath(path).parts[1]
        for path in tracked_tools_paths(repo_root)
        if path.count("/") >= 2
    }


def lint_tools_index(repo_root: pathlib.Path = ROOT) -> list[str]:
    """Every tracked top-level tools module and tools/ subdirectory must be listed once."""
    readme = repo_root / TOOLS_DIR / "README.md"
    if not readme.is_file():
        return [f"{TOOLS_DIR}/README.md is missing; the tool module index cannot be verified"]

    readme_text = readme.read_text(encoding="utf-8")
    entries, errors = parse_tools_index(readme_text)
    subpackages, subpackage_errors = parse_tools_subpackages(readme_text)
    errors.extend(subpackage_errors)
    try:
        modules = tracked_tool_modules(repo_root)
        tracked_subpackages = tracked_tool_subpackages(repo_root)
    except (OSError, subprocess.SubprocessError) as error:
        errors.append(
            f"{TOOLS_DIR}/README.md: tracked {TOOLS_DIR} modules could not be enumerated "
            f"({error}); the module index is unverified"
        )
        return errors
    if not modules:
        errors.append(
            f"{TOOLS_DIR}/README.md: no tracked {TOOLS_DIR} modules were found; the module index is unverified"
        )
        return errors

    first_line: dict[str, int] = {}
    for name, lineno in entries:
        if name in first_line:
            errors.append(
                f"{TOOLS_DIR}/README.md:{lineno}: {name} is indexed more than once "
                f"(first at line {first_line[name]})"
            )
            continue
        first_line[name] = lineno
    # A module without a row carries its own index entry: the first paragraph of its
    # module docstring (lint_docs.py --tools-index prints the full index). New tools use
    # that, so independent pull requests stop conflicting on this table (#1673).
    for name in sorted(modules - set(first_line)):
        if lint_docs.tool_module_summary(repo_root / TOOLS_DIR / name):
            continue
        errors.append(
            f"{TOOLS_DIR}/README.md: tracked module {TOOLS_DIR}/{name} has no index entry; "
            "give it a module docstring whose first paragraph says what it does"
        )
    for name in sorted(set(first_line) - modules):
        errors.append(
            f"{TOOLS_DIR}/README.md:{first_line[name]}: indexed module {name} is not a tracked "
            f"top-level {TOOLS_DIR} module"
        )

    listed_subpackages: dict[str, int] = {}
    for name, lineno in subpackages:
        if name in listed_subpackages:
            errors.append(
                f"{TOOLS_DIR}/README.md:{lineno}: subpackage {name}/ is listed more than once "
                f"(first at line {listed_subpackages[name]})"
            )
            continue
        listed_subpackages[name] = lineno
    # Only a tracked subdirectory makes an empty list a defect: a tools/ with no
    # subdirectory at all is correctly documented by an empty section.
    if tracked_subpackages and not listed_subpackages:
        errors.append(
            f"{TOOLS_DIR}/README.md: the tool subpackage list names no {TOOLS_DIR} subdirectory; "
            "restore the marked subpackage section"
        )
        return errors
    for name in sorted(tracked_subpackages - set(listed_subpackages)):
        errors.append(
            f"{TOOLS_DIR}/README.md: tracked subpackage {TOOLS_DIR}/{name}/ is not listed in the "
            "tool subpackage list; add it to the marked subpackage section"
        )
    for name in sorted(set(listed_subpackages) - tracked_subpackages):
        errors.append(
            f"{TOOLS_DIR}/README.md:{listed_subpackages[name]}: listed subpackage {name}/ is not a "
            f"tracked {TOOLS_DIR} subdirectory"
        )
    return errors


class TestToolsModuleIndex(unittest.TestCase):
    @staticmethod
    def _readme_text(index_body: str, subpackage_body: str = "") -> str:
        """Build a scratch tools/README.md with both marked sections."""
        return (
            f"# tools\n\n{TOOLS_INDEX_BEGIN}\n\n{index_body}\n{TOOLS_INDEX_END}\n\n"
            f"{TOOLS_SUBPACKAGES_BEGIN}\n{subpackage_body}\n{TOOLS_SUBPACKAGES_END}\n"
        )

    @staticmethod
    def _make_repo(root: pathlib.Path, *relative_paths: str) -> None:
        """Create and stage a scratch repository holding the given tools/ files."""
        for relative_path in relative_paths:
            target = root / relative_path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text("# scratch\n", encoding="utf-8")
        run_git(["init", "-q"], cwd=root, check=True)
        run_git(["add", "tools"], cwd=root, check=True)

    # Built from pieces so this file does not match its own scan (compare TestPagesUrlCase.HOST).
    RETIRED_AUDITOR_NAME = "nid_" + "auditor"
    ALLOWED_RETIRED_AUDITOR_LINE = (
        "tools/hle_manifest.py",
        "This replaces ad hoc regular-expression scraping "
        f"(tools/{RETIRED_AUDITOR_NAME}.py) with a",
    )

    def test_repository_tools_index_is_complete(self) -> None:
        errors = lint_tools_index(ROOT)
        self.assertEqual(
            errors,
            [],
            "tools/README.md module index does not match the tracked tools modules:\n"
            + "\n".join(errors),
        )

    def test_tools_readme_tables_exist_and_retired_tool_unreferenced(self) -> None:
        """Every tools/<name>.py named in tools/README.md tables must exist in tools/,
        and no tracked *.py, Makefile, mk/*.mk or workflow-free text file under tools/,
        mk/ or the repository root may import or run the retired NID auditor."""
        readme_text = TOOLS_README.read_text(encoding="utf-8")
        entries, parse_errors = parse_tools_index(readme_text)
        self.assertEqual(parse_errors, [], f"tools/README.md index parse errors: {parse_errors}")

        with self.subTest("readme_tables_exist"):
            missing = [
                f"{TOOLS_DIR}/README.md:{lineno}: {TOOLS_DIR}/{name} does not exist"
                for name, lineno in entries
                if not (ROOT / TOOLS_DIR / name).is_file()
            ]
            self.assertEqual(
                missing,
                [],
                "tools/README.md tables name missing file(s) in tools/:\n"
                + "\n".join(missing),
            )

        with self.subTest("retired_tool_unreferenced"):
            tracked_raw = run_git(
                ["ls-files", "-z"],
                cwd=ROOT,
                capture_output=True,
                text=True,
                check=True,
            ).stdout
            tracked_paths = [
                item.replace("\\", "/")
                for item in tracked_raw.split("\0")
                if item
            ]
            allowed_path, allowed_line = self.ALLOWED_RETIRED_AUDITOR_LINE
            unexpected_refs: list[str] = []
            for rel_path in sorted(tracked_paths):
                if rel_path.startswith(".github/"):
                    continue
                if not (
                    rel_path.endswith(".py")
                    or PurePosixPath(rel_path).name == "Makefile"
                    or rel_path.startswith(("tools/", "mk/"))
                    or "/" not in rel_path
                ):
                    continue
                source = ROOT / rel_path
                if not source.is_file():
                    continue
                for lineno, line in enumerate(
                    source.read_text(encoding="utf-8", errors="replace").splitlines(),
                    start=1,
                ):
                    if self.RETIRED_AUDITOR_NAME not in line:
                        continue
                    if rel_path == allowed_path and line.strip() == allowed_line:
                        continue
                    unexpected_refs.append(f"{rel_path}:{lineno}: {line.strip()}")
            self.assertEqual(
                unexpected_refs,
                [],
                f"retired tool {self.RETIRED_AUDITOR_NAME} is still referenced:\n"
                + "\n".join(unexpected_refs),
            )

    def test_an_inherited_git_dir_does_not_list_another_repository(self) -> None:
        """Failing-before: `git ls-files` ran without the isolated environment, so a GIT_DIR and
        GIT_WORK_TREE inherited from a hook listed the caller's repository, not *repo_root*."""
        git_dir = run_git(["rev-parse", "--absolute-git-dir"], cwd=ROOT, capture_output=True,
                          text=True, check=True).stdout.strip()
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            self._make_repo(root, "tools/alpha.py")
            with patch.dict(os.environ, {"GIT_DIR": git_dir, "GIT_WORK_TREE": str(ROOT)}):
                rows = lint_docs.tools_index_rows(root)
        self.assertEqual([name for name, _summary in rows], ["alpha.py"])

    def test_new_module_without_an_index_row_is_reported(self) -> None:
        """A module that exists but is unindexed is undiscoverable, so it must fail closed."""
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            tools = root / TOOLS_DIR
            tools.mkdir()
            (tools / "alpha.py").write_text("ALPHA = 1\n", encoding="utf-8")
            (tools / "beta.py").write_text("BETA = 1\n", encoding="utf-8")
            (tools / "nk_core").mkdir()
            (tools / "nk_core" / "gamma.py").write_text("GAMMA = 1\n", encoding="utf-8")
            run_git(["init", "-q"], cwd=root, check=True)
            run_git(["add", "tools"], cwd=root, check=True)
            readme = tools / "README.md"
            readme.write_text(
                self._readme_text(
                    "| Module | Purpose |\n| --- | --- |\n| `alpha.py` | does alpha |",
                    "| Subpackage | Purpose |\n| --- | --- |\n| `nk_core/` | the library |",
                ),
                encoding="utf-8",
            )
            self.assertEqual(
                lint_tools_index(root),
                [f"{TOOLS_DIR}/README.md: tracked module {TOOLS_DIR}/beta.py has no index entry; "
                 "give it a module docstring whose first paragraph says what it does"],
            )

            # A docstring too short to say anything is not an entry either.
            (tools / "beta.py").write_text('"""Beta."""\nBETA = 1\n', encoding="utf-8")
            self.assertEqual(len(lint_tools_index(root)), 1)

            # A real docstring summary is the module's index entry, with no README row.
            (tools / "beta.py").write_text(
                '"""Compute the beta report for the synthetic fixture.\n\nDetails.\n"""\n'
                "BETA = 1\n", encoding="utf-8")
            self.assertEqual(lint_tools_index(root), [])
            self.assertEqual(
                lint_docs.tools_index_rows(root),
                [("alpha.py", "does alpha"),
                 ("beta.py", "Compute the beta report for the synthetic fixture.")],
            )
            (tools / "beta.py").write_text("BETA = 1\n", encoding="utf-8")

            # The subpackage module is out of the top-level set, so indexing beta clears
            # the report; the subpackage itself is already listed.
            readme.write_text(
                self._readme_text(
                    "| Module | Purpose |\n| --- | --- |\n"
                    "| `alpha.py` | does alpha, with `beta.py` |\n| `beta.py` | does beta |",
                    "| Subpackage | Purpose |\n| --- | --- |\n| `nk_core/` | the library |",
                ),
                encoding="utf-8",
            )
            self.assertEqual(lint_tools_index(root), [])

    def test_unlisted_subpackage_is_reported(self) -> None:
        """A new tools/<package>/ is as undiscoverable as a new top-level module."""
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            self._make_repo(
                root,
                f"{TOOLS_DIR}/alpha.py",
                f"{TOOLS_DIR}/nk_core/beta.py",
                f"{TOOLS_DIR}/brandnewpkg/gamma.py",
                f"{TOOLS_DIR}/brandnewpkg/data.json",
            )
            readme = root / TOOLS_DIR / "README.md"
            readme.write_text(
                self._readme_text(
                    "| Module | Purpose |\n| --- | --- |\n| `alpha.py` | does alpha |",
                    "| Subpackage | Purpose |\n| --- | --- |\n| `nk_core/` | the library |",
                ),
                encoding="utf-8",
            )
            self.assertEqual(
                lint_tools_index(root),
                [f"{TOOLS_DIR}/README.md: tracked subpackage {TOOLS_DIR}/brandnewpkg/ is not "
                 "listed in the tool subpackage list; add it to the marked subpackage section"],
            )

            # Listing it, naming a subdirectory that does not exist, and duplicating a
            # row are all reported rather than accepted.
            readme.write_text(
                self._readme_text(
                    "| Module | Purpose |\n| --- | --- |\n| `alpha.py` | does alpha |",
                    "| Subpackage | Purpose |\n| --- | --- |\n| `nk_core/` | the library |\n"
                    "| `brandnewpkg/` | the new package |\n| `ghostpkg/` | does not exist |\n"
                    "| `nk_core/` | again |",
                ),
                encoding="utf-8",
            )
            errors = lint_tools_index(root)
            self.assertTrue(any("subpackage nk_core/ is listed more than once" in error
                                for error in errors), errors)
            self.assertTrue(any("listed subpackage ghostpkg/ is not a tracked tools subdirectory"
                                in error for error in errors), errors)

            # Removing the section is fail-closed rather than an empty, agreeing set.
            readme.write_text(
                f"# tools\n\n{TOOLS_INDEX_BEGIN}\n\n| Module | Purpose |\n| --- | --- |\n"
                "| `alpha.py` | does alpha |\n\n" + f"{TOOLS_INDEX_END}\n",
                encoding="utf-8",
            )
            errors = lint_tools_index(root)
            self.assertTrue(any("subpackage list must be delimited by exactly one" in error
                                for error in errors), errors)
            self.assertTrue(any("names no tools subdirectory" in error
                                for error in errors), errors)

    def test_stale_row_and_duplicate_row_are_reported(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            self._make_repo(root, f"{TOOLS_DIR}/alpha.py")
            readme = root / TOOLS_DIR / "README.md"
            readme.write_text(
                self._readme_text(
                    "| Module | Purpose |\n| --- | --- |\n| `alpha.py` | does alpha |\n"
                    "| `alpha.py` | again |\n| `retired.py` | gone |"),
                encoding="utf-8",
            )
            errors = lint_tools_index(root)
        self.assertTrue(any("alpha.py is indexed more than once" in error for error in errors))
        self.assertTrue(any("retired.py is not a tracked top-level tools module" in error
                            for error in errors))

    def test_indented_code_block_is_not_an_index_entry(self) -> None:
        """Documenting the row format must not become a row: four spaces open a code block."""
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            self._make_repo(root, f"{TOOLS_DIR}/alpha.py")
            readme = root / TOOLS_DIR / "README.md"
            readme.write_text(
                self._readme_text("A row looks like this:\n\n    | `alpha.py` | does alpha |"),
                encoding="utf-8",
            )
            self.assertEqual(
                [error for error in lint_tools_index(root) if "lists no tool modules" in error],
                [f"{TOOLS_README.name}: the module index section lists no tool modules"],
            )

            # A documented example alongside the real row is not a duplicate either.
            readme.write_text(
                self._readme_text(
                    "A row looks like this:\n\n    | `alpha.py` | example row |\n\n"
                    "| Module | Purpose |\n| --- | --- |\n| `alpha.py` | does alpha |"),
                encoding="utf-8",
            )
            self.assertEqual(lint_tools_index(root), [])

    def test_missing_or_empty_index_section_fails_closed(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            self._make_repo(root, f"{TOOLS_DIR}/alpha.py")
            readme = root / TOOLS_DIR / "README.md"
            readme.write_text("# tools\n\n`alpha.py` is mentioned in prose only.\n", encoding="utf-8")
            self.assertTrue(any("must be delimited by exactly one" in error
                                for error in lint_tools_index(root)))
            readme.write_text(
                self._readme_text("Prose mentions `alpha.py`, and this fenced\nexample is "
                                  "documentation, not an entry:\n\n```text\n"
                                  "| `alpha.py` | example row |\n```"),
                encoding="utf-8",
            )
            self.assertEqual(
                [error for error in lint_tools_index(root) if "lists no tool modules" in error],
                [f"{TOOLS_README.name}: the module index section lists no tool modules"],
            )


# Digest inventory guard (#969). SECURITY.md "## Digest inventory" classifies every digest
# the project's own code computes, by purpose. SHA-256 is the project default and is
# classified as a whole; every other use is listed as one `path` | algorithm row. The scan
# reads tracked production files under tools/ and src/ (test files are oracles, not uses)
# and fails when a detected path/algorithm pair is not listed, or a listed pair is gone.
DIGEST_DOC = "SECURITY.md"
DIGEST_SECTION_HEADING = "## Digest inventory"
DIGEST_SCAN_DIRS = ("tools", "src")
DIGEST_SCAN_SUFFIXES = frozenset({".py", ".c", ".h", ".cc", ".cpp"})
DIGEST_DEFAULT_ALGORITHM = "SHA-256"
DIGEST_HASHLIB_CALL_PAT = re.compile(r"\bhashlib\.([A-Za-z0-9_]+)\s*\(")
DIGEST_HASHLIB_NAMED_PAT = re.compile(r"""\s*\(\s*(?:[^,()'"]+,\s*)?['"]([A-Za-z0-9_-]+)['"]""")
DIGEST_HASHLIB_LABELS = {"sha1": "SHA-1", "md5": "MD5", "sha256": "SHA-256"}
DIGEST_CONSTANT_PATS = (
    # zlib/binascii checksums named by call.
    (re.compile(r"\b(?:zlib|binascii)\.crc32\s*\("), "CRC-32"),
    (re.compile(r"\bzlib\.adler32\s*\("), "Adler-32"),
    # Hand-rolled helpers named by the constant every variant must use: the FNV primes
    # (FNV-1 and FNV-1a share them) and the CRC-32 polynomial in either bit order.
    (re.compile(r"(?<![\w.])(?:16777619|0x0*1000193)[uUlL]*\b", re.IGNORECASE), "FNV-32"),
    (re.compile(r"(?<![\w.])(?:1099511628211|0x0*100000001b3)[uUlL]*\b", re.IGNORECASE), "FNV-64"),
    (re.compile(r"(?<![\w.])0x(?:edb88320|04c11db7)[uUlL]*\b", re.IGNORECASE), "CRC-32"),
    # Hand-rolled SHA-1 and MD5, named by constants no other common digest shares: SHA-1's
    # fifth initial word and last round constant (MD4, MD5 and SHA-1 share 0x67452301 and
    # 0xefcdab89, and MD4 shares 0x5a827999 and 0x6ed9eba1), and MD5's first sine constant.
    (re.compile(r"(?<![\w.])0x0*(?:c3d2e1f0|ca62c1d6)[uUlL]*\b", re.IGNORECASE), "SHA-1"),
    (re.compile(r"(?<![\w.])0x0*d76aa478[uUlL]*\b", re.IGNORECASE), "MD5"),
)
DIGEST_ROW_PAT = re.compile(r"^\|\s*`([^`]+)`\s*\|\s*([^|]+?)\s*\|")


def digest_uses_in_text(text: str) -> dict[str, int]:
    """Return {algorithm label: first 1-based line} for the digest uses in one file's text."""
    found: dict[str, int] = {}
    for line_no, line in enumerate(text.splitlines(), start=1):
        labels = []
        for match in DIGEST_HASHLIB_CALL_PAT.finditer(line):
            name = match.group(1).lower()
            if name in {"new", "file_digest"}:
                named = DIGEST_HASHLIB_NAMED_PAT.match(line, match.end() - 1)
                # A computed algorithm name cannot be classified, so it is its own label.
                name = named.group(1).lower().replace("-", "") if named else f"{name}(dynamic)"
            labels.append(DIGEST_HASHLIB_LABELS.get(name, f"hashlib.{name}"))
        labels.extend(label for pattern, label in DIGEST_CONSTANT_PATS if pattern.search(line))
        for label in labels:
            found.setdefault(label, line_no)
    return found


def digest_inventory_rows(doc_text: str) -> tuple[dict[tuple[str, str], int], list[str]]:
    """Parse the inventory section's `path` | algorithm rows: ({pair: line}, errors)."""
    lines = doc_text.splitlines()
    starts = [i for i, line in enumerate(lines) if line.strip() == DIGEST_SECTION_HEADING]
    if len(starts) != 1:
        return {}, [f"{DIGEST_DOC}: needs exactly one '{DIGEST_SECTION_HEADING}' section"]
    rows: dict[tuple[str, str], int] = {}
    errors: list[str] = []
    for index in range(starts[0] + 1, len(lines)):
        line = lines[index]
        if line.startswith("## "):
            break
        match = DIGEST_ROW_PAT.match(line.strip())
        if not match:
            continue
        pair = (match.group(1), match.group(2))
        if pair in rows:
            errors.append(f"{DIGEST_DOC}:{index + 1}: duplicate digest row {pair[0]} / {pair[1]}")
        rows.setdefault(pair, index + 1)
    if not rows:
        errors.append(f"{DIGEST_DOC}: the '{DIGEST_SECTION_HEADING}' section lists no digest uses")
    return rows, errors


def lint_digest_inventory(repo_root: pathlib.Path = ROOT) -> list[str]:
    """Compare the tracked tree's digest uses with the SECURITY.md inventory."""
    doc = repo_root / DIGEST_DOC
    if not doc.is_file():
        return [f"{DIGEST_DOC}: missing; it holds the digest inventory"]
    rows, errors = digest_inventory_rows(doc.read_text(encoding="utf-8"))
    tracked = run_git(["ls-files", "--", *DIGEST_SCAN_DIRS], cwd=repo_root,
                      capture_output=True, text=True, check=True).stdout.splitlines()
    detected: dict[tuple[str, str], int] = {}
    for rel_path in sorted(path.strip().replace("\\", "/") for path in tracked if path.strip()):
        if PurePosixPath(rel_path).suffix not in DIGEST_SCAN_SUFFIXES or _is_test_file(rel_path):
            continue
        source = repo_root / rel_path
        if not source.is_file():
            continue
        uses = digest_uses_in_text(source.read_text(encoding="utf-8", errors="replace"))
        for label, line_no in uses.items():
            if label != DIGEST_DEFAULT_ALGORITHM:
                detected[(rel_path, label)] = line_no
    for (rel_path, label), line_no in sorted(detected.items()):
        if (rel_path, label) not in rows:
            errors.append(f"{rel_path}:{line_no}: {label} digest use is not classified in "
                          f"{DIGEST_DOC} '{DIGEST_SECTION_HEADING}'; add a `{rel_path}` | {label} row")
    for (rel_path, label), doc_line in sorted(rows.items()):
        if (rel_path, label) not in detected:
            errors.append(f"{DIGEST_DOC}:{doc_line}: lists {rel_path} / {label}, but the scan finds "
                          "no such use; correct or remove the row")
    return errors


class TestDigestInventory(unittest.TestCase):
    def test_repository_digest_uses_are_classified(self) -> None:
        self.assertEqual(lint_digest_inventory(ROOT), [])

    def test_detects_each_algorithm_family(self) -> None:
        text = "\n".join([
            "nid = hashlib.sha1(name).digest()",
            "h = hashlib.md5(usedforsecurity=False)",
            "ok = hashlib.sha256(data)",
            "x = hashlib.new('sha512', data)",
            "y = hashlib.file_digest(handle, \"blake2b\")",
            "z = hashlib.new(algorithm)",
            "crc = zlib.crc32(tag + payload)",
            "a = zlib.adler32(data)",
            "    h *= 16777619u;",
            "    h = (h * 0x01000193) & 0xFFFFFFFF",
            "        hash *= UINT64_C(1099511628211);",
            "        h *= 0x100000001B3ull;",
            "#define POLY 0xEDB88320u",
        ])
        self.assertEqual(digest_uses_in_text(text), {
            "SHA-1": 1, "MD5": 2, "SHA-256": 3, "hashlib.sha512": 4, "hashlib.blake2b": 5,
            "hashlib.new(dynamic)": 6, "CRC-32": 7, "Adler-32": 8, "FNV-32": 9, "FNV-64": 11,
        })

    def test_detects_hand_rolled_sha1_and_md5(self) -> None:
        """Failing-before: only hashlib calls named SHA-1 and MD5, so a C implementation passed."""
        self.assertEqual(digest_uses_in_text("#define h4init  0xC3D2E1F0L\n"), {"SHA-1": 1})
        self.assertEqual(digest_uses_in_text("            k = 0xCA62C1D6u;\n"), {"SHA-1": 1})
        self.assertEqual(digest_uses_in_text("    a = b + ((a + F(b,c,d) + x[0] + 0xd76aa478) << 7);\n"),
                         {"MD5": 1})
        # The words MD4, MD5 and SHA-1 share do not name one of them.
        self.assertEqual(digest_uses_in_text("s[0] = 0x67452301; s[1] = 0xefcdab89; k = 0x5a827999;\n"), {})
        self.assertEqual(digest_uses_in_text("x = 0xc3d2e1f01; v_0xd76aa478 = 1\n"), {})

    def test_ignores_lookalike_numbers(self) -> None:
        # The constants must stand alone: longer numbers, decimals and identifiers are not uses.
        text = "\n".join([
            "x = 167776190", "y = 0.16777619", "v_16777619 = 1", "z = 21099511628211",
            "w = 0x0100019300", "hashlib_sha1(x)", "my.hashlib.sha1",
        ])
        self.assertEqual(digest_uses_in_text(text), {})

    def _make_repo(self, root: pathlib.Path, files: dict[str, str], doc: str | None) -> None:
        for rel_path, text in files.items():
            path = root / rel_path
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")
        if doc is not None:
            (root / DIGEST_DOC).write_text(doc, encoding="utf-8")
        run_git(["init", "-q"], cwd=root, check=True)
        run_git(["add", "."], cwd=root, check=True)

    @staticmethod
    def _doc(*rows: str) -> str:
        table = "\n".join(["| File | Algorithm | Purpose | Disposition |",
                           "| --- | --- | --- | --- |", *rows])
        return f"# Security\n\n{DIGEST_SECTION_HEADING}\n\n{table}\n\n## Next\n\n| `x.py` | MD5 | a | b |\n"

    def test_unlisted_and_stale_pairs_fail(self) -> None:
        files = {
            "tools/nid.py": "hashlib.sha1(n)\nhashlib.sha256(n)\n",
            "src/rt/cache.c": "h *= 16777619u;\n",
            "tools/test_nid.py": "hashlib.md5(n)\n",
            "src/rt/x_selftest.c": "h *= 1099511628211ull;\n",
            "tools/notes.md": "hashlib.md5(n)\n",
        }
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            self._make_repo(root, files, self._doc(
                "| `tools/nid.py` | SHA-1 | NID | Keep |",
                "| `tools/gone.py` | MD5 | old | Keep |",
            ))
            errors = lint_digest_inventory(root)
        self.assertEqual(len(errors), 2, errors)
        self.assertIn("src/rt/cache.c:1: FNV-32 digest use is not classified", errors[0])
        self.assertIn("lists tools/gone.py / MD5, but the scan finds no such use", errors[1])

    def test_listed_tree_passes_and_untracked_files_are_ignored(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            self._make_repo(root, {"tools/nid.py": "hashlib.sha1(n)\n"},
                            self._doc("| `tools/nid.py` | SHA-1 | NID | Keep |"))
            (root / "tools" / "scratch.py").write_text("hashlib.md5(n)\n", encoding="utf-8")
            self.assertEqual(lint_digest_inventory(root), [])

    def test_missing_section_or_duplicate_rows_fail_closed(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            self._make_repo(root, {"tools/nid.py": "hashlib.sha1(n)\n"}, "# Security\n")
            errors = lint_digest_inventory(root)
            self.assertIn(f"needs exactly one '{DIGEST_SECTION_HEADING}' section", errors[0])
            (root / DIGEST_DOC).write_text(self._doc(
                "| `tools/nid.py` | SHA-1 | NID | Keep |",
                "| `tools/nid.py` | SHA-1 | NID again | Keep |"), encoding="utf-8")
            self.assertEqual(lint_digest_inventory(root),
                             [f"{DIGEST_DOC}:8: duplicate digest row tools/nid.py / SHA-1"])
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            self._make_repo(root, {}, None)
            self.assertEqual(lint_digest_inventory(root),
                             [f"{DIGEST_DOC}: missing; it holds the digest inventory"])


class TestPpssppComparisons(unittest.TestCase):
    def test_texture_pack_differences(self) -> None:
        # PPSSPP v2.0 (30ac244e), IniFile.cpp, TextureReplacer.cpp and ReplacedTexture.cpp.
        page = (ROOT / "docs/ENHANCEMENT_CONTRACT.md").read_text(encoding="utf-8")
        pack = " ".join(page.split("**The pack.**", 1)[1].split("**How it draws.**", 1)[0].split())
        for rule in ("first identical key", "skips a line containing `|`", "zero or over 8192",
                     "separate 32-bit field", "no password for encrypted entries", "bundled libpng17"):
            with self.subTest(rule=rule):
                self.assertTrue(rule in pack, f"Missing texture pack rule: {rule}")
        self.assertNotIn("PPSSPP uploads them", pack)

    def test_sas_gain_scope(self) -> None:
        # PSP-SAS-003 and PPSSPP v2.0 Core/HLE/sceSas.cpp, _sceSasCoreWithMix.
        page = (ROOT / "docs/COMPATIBILITY.md").read_text(encoding="utf-8")
        audio = next(line for line in page.splitlines() if line.startswith("| Audio output (SAS"))
        self.assertIn("PSP-SAS-003", audio)
        self.assertNotIn("mix gain follow PPSSPP", audio)


class RecompListingMetadataTests(unittest.TestCase):
    """.recomp.json is published metadata recomp.fyi consumes; its notes must say what
    README.md's Legal section says, not deny what the player does with the user's own disc."""

    def test_notes_agree_with_the_readme_legal_claims(self) -> None:
        listing = json.loads((ROOT / ".recomp.json").read_text(encoding="utf-8"))
        notes = " ".join(listing["notes"].split())
        readme = " ".join((ROOT / "README.md").read_text(encoding="utf-8").split())
        # README.md carries the wording the listing follows; both move together.
        self.assertIn(
            "Nakagawa decrypts your own disc locally with the public game key tables PPSSPP ships", readme)
        # The firmware claim describes what the boundary does (it refuses system software by
        # tag, form and disc path; docs/SETUP.md, Encrypted executables), not a "never" the
        # code does not guarantee (#3235).
        self.assertIn("it is built to refuse PSP system software", readme)
        self.assertNotIn("does not decrypt", notes)
        self.assertIn("decrypts your own disc locally", notes)
        self.assertIn("it is built to refuse PSP system software", notes)
        for text in (readme, notes):
            self.assertIn("refuse PSP system software when opening a game", text)
            self.assertNotIn("never decrypts firmware", text)
        # The key claim names the console-bound keys the project never ships, not the public
        # game key tables src/core/nk_psp_builtin_keys.c does ship.
        self.assertIn("console-bound keys", notes)
        self.assertIn("no game data", notes)


class TestFontUpdaterLimit(unittest.TestCase):
    """#5340: the newest updater the font reader takes is stated where a player looks."""

    HEADER = "src/core/nk_psp_psar_fonts.h"
    DOCS = ("docs/SETUP.md", "docs/FAILURE_CODES.md")

    def lint_with(self, changed: str, old: str, new: str) -> list[str]:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            for rel in (self.HEADER, *self.DOCS):
                text = (ROOT / rel).read_text(encoding="utf-8")
                if rel == changed:
                    self.assertIn(old, text)
                    text = text.replace(old, new)
                (root / rel).parent.mkdir(parents=True, exist_ok=True)
                (root / rel).write_text(text, encoding="utf-8")
            return lint_font_updater_limit(root)

    def test_the_repository_states_the_limit(self) -> None:
        self.assertEqual(lint_font_updater_limit(ROOT), [])

    def test_a_changed_limit_or_doc_is_reported(self) -> None:
        moved = self.lint_with(self.HEADER, '"6.61"', '"6.62"')
        self.assertEqual([error.split(":", 1)[0] for error in moved], list(self.DOCS))
        for rel in self.DOCS:
            with self.subTest(doc=rel):
                errors = self.lint_with(rel, "updaters up to version 6.61", "updaters")
                self.assertEqual([error.split(":", 1)[0] for error in errors], [rel])
        # Said elsewhere in the guide, it no longer covers the section that needs it.
        moved = self.lint_with("docs/SETUP.md", "\n### Your own firmware\n",
                               "\n### Your own firmware\n\n### Another section\n")
        self.assertEqual([error.split(":", 1)[0] for error in moved], ["docs/SETUP.md"])
        self.assertEqual(len(self.lint_with(self.HEADER, "NK_PSAR_FONT_LAST_VERSION", "RENAMED")), 1)

    def test_the_full_lint_runs_the_check(self) -> None:
        with patch.object(lint_docs, "lint_font_updater_limit", return_value=["font limit"]):
            self.assertIn("font limit", run_all_doc_lints(ROOT))


class TestContributorRules(unittest.TestCase):
    """Compare the rules reviewed in #6393 with the tools that apply them."""

    @staticmethod
    def section(path: str, start: str, end: str) -> str:
        text = (ROOT / path).read_text(encoding="utf-8")
        return text.partition(start)[2].partition(end)[0]

    def test_new_file_admission(self) -> None:
        from tools import provenance_ledger as ledger

        rules = set(ledger._DECLARATIONS.values())
        rules.update((ledger.new_file_rule("docs/"), ledger.new_file_rule("tools/")))
        labels = {"documentation": "pages", "test-file": "tests", "Ace": "Ace packages"}
        exempt = sorted(labels.get(rule, rule + "s") for rule in rules)
        for path, heading, end in (("AGENTS.md", "### New files:", "For each new file"),
                                   ("CONTRIBUTING.md", "### What admission means", "In your pull request")):
            claim = " ".join(self.section(path, heading, end).split())
            names = re.findall(r"\[([^]]+)\]\(", claim)
            listed = sorted(re.split(r", | and ", ", ".join(names)))
            evidence = f"{path}: {claim}\ntools/provenance_ledger.py new_file_rule: {rules}"
            self.assertRegex(claim, r"(?i)unless a (trusted )?class rule covers it", evidence)
            self.assertIn("maintainer", claim, evidence)
            if path == "CONTRIBUTING.md":
                self.assertIn("need no admission", claim, evidence)
            self.assertEqual(listed, exempt, evidence)

    def test_local_admission_warning(self) -> None:
        from tools import publish_audit

        guide = self.section("docs/PUBLICATION_READINESS.md", "### Pushing before admission", "Everything else")
        hooks = re.findall(r"`(tools/\w+\.py)", guide.partition("--admission-pending-base")[0])
        findings = re.findall(r"`([A-Z_]+)`", guide.partition("Those findings are:")[2])
        self.assertEqual(sorted(findings), sorted(publish_audit.ADMISSION_PENDING_CODES),
                         "docs/PUBLICATION_READINESS.md vs tools/publish_audit.py ADMISSION_PENDING_CODES")
        claim = self.section("CONTRIBUTING.md", "### What admission means", "([Pushing before")
        claim = " ".join(claim.rpartition("Until")[2].split())
        config = (ROOT / ".pre-commit-config.yaml").read_text(encoding="utf-8")
        entries = [block for block in config.split("      - id: ")
                   if re.search(r"^ +entry: .* --admission-pending-base origin/main$", block, re.M)]
        paths = re.findall(r"entry: python (tools/\w+\.py)", "\n".join(entries))
        self.assertTrue(hooks and sorted(hooks) == sorted(paths),
                        f"docs/PUBLICATION_READINESS.md: {hooks}\n.pre-commit-config.yaml: {paths}")
        for path, entry in zip(paths, entries, strict=True):
            warning = re.findall(r'print\(f"(\w+) \(warning\): {path}', (ROOT / path).read_text(encoding="utf-8"))
            evidence = (f"CONTRIBUTING.md: {claim}\ndocs/PUBLICATION_READINESS.md: {guide}\n"
                        f".pre-commit-config.yaml: {entry}\n{path}: {warning}")
            self.assertRegex(entry, r"(?m)^ +verbose: true$", evidence)
            self.assertIn("stages: [pre-commit, pre-push]", entry, evidence)
            count = ("no", "one", "two", "three", "four", "five", "six")[len(paths)]
            self.assertIn(f"the {count} hooks that do so run verbose", claim, evidence)
            self.assertIn("local commit and push hooks let the commit and the push go ahead", claim, evidence)
            self.assertTrue(warning, evidence)
            self.assertEqual(re.findall(r"as an? `([A-Z_]+)` warning", guide), warning, evidence)
            self.assertEqual(re.findall(r"print an? `(\w+)` warning", claim), warning, evidence)
        # Not every new file gets the warning: a font, for example, still stops the commit.
        self.assertIn("whose only findings are about admission", claim)
        self.assertRegex(claim, r"Every other finding, a high-risk path .* still stop")
        text = " ".join((ROOT / "CONTRIBUTING.md").read_text(encoding="utf-8").split())
        for sentence in re.split(r"(?<=[.;]) ", text):
            if "`ADMISSION_PENDING`" in sentence:
                self.assertIn("eligible new", sentence, "CONTRIBUTING.md promises the warning to every new file")

    def test_before_push_and_hosted_checks(self) -> None:
        policy = " ".join(self.section("AGENTS.md", "## 9. Validation", "- A publication").split())
        guide = " ".join(self.section("CONTRIBUTING.md", "### The fast path", "### The full gates").split())
        hosted = " ".join(self.section("docs/CI.md", "\n`CI required` needs ", ".").split())
        local = self.section("tools/contrib_check.py", "def run(base:", "\ndef ")
        gates = set(re.findall(r"\b(\w+_gate)\(", local))
        jobs = self.section(".github/workflows/ci.yml", "\n  ci_required:", "\n    env:")
        needs = re.findall(r"^    needs: \[(.+)\]$", jobs, re.M)
        listed = guide.partition("The gates are ")[2].partition(". ")[0]
        words = {"ruff_gate": "Ruff", "unit_gate": "Python test modules", "c_gate": "C compile",
                 "markdown_gate": "markdownlint", "docs_gate": "documentation-freshness lint",
                 "purity_gate": "purity gate", "publication_gate": "publication-safety audit"}
        evidence = (f"AGENTS.md: {policy}\nCONTRIBUTING.md: {listed}\ndocs/CI.md: {hosted}\n"
                    f"tools/contrib_check.py run: {gates}\n.github/workflows/ci.yml ci_required: {needs}")
        self.assertTrue(gates and needs, evidence)
        self.assertIn("Before the push, run `contrib-check`, then the local focused gates", policy, evidence)
        self.assertIn("Run the other full gates that apply too.", policy, evidence)
        # Most pull requests get the full hosted checks on the batch that lands them (docs/CI.md), not on their own head.
        self.assertNotIn("published head", policy, evidence)
        self.assertEqual({gate for gate, name in words.items() if name in listed}, gates, evidence)
        self.assertCountEqual(re.findall(r"`(\w+)`", hosted), needs[0].split(", "), evidence)
        # The table says the same: what only GitHub can run stands after "On the published head:".
        table = self.section("CONTRIBUTING.md", "### The full gates", "The whole Python suite")
        order = " ".join(table.partition("#9-validation-and-gate-routing)")[2].partition("| Changed surface")[0].split())
        self.assertRegex(order, r"local focused gates .* before the push, and the hosted ones .* on the published head")
        rows = [row for row in table.splitlines() if row.startswith("|") and "hosted" in row]
        self.assertTrue(rows, table)
        for row in rows:
            self.assertNotIn("hosted", row.partition("On the published head:")[0], "asked for before the push")

    def test_main_smoke(self) -> None:
        from tools import ci_paths

        row = self.section("CONTRIBUTING.md", "| Main smoke steps", "\n")
        summary = self.section("CONTRIBUTING.md", "| Hygiene and security |", "\n")
        workflow = ".github/workflows/ci.yml"
        native = self.section(workflow, "\n  native_tools:", "\n  linux_gcc")
        hygiene = self.section(workflow, "\n  hygiene:", "\n  public_export:")
        words = {"workflow_dispatch": "manual", "schedule": "nightly", "merge_group": "merge-group",
                 "push": "push to `main`", "pull_request": "pull requests"}
        self.assertEqual(ci_paths.FULL_MATRIX_EVENTS, words.keys() - {"push", "pull_request"})
        sentences = re.split(r"(?<=\.) ", row.partition("| ")[2].partition(" |")[0])
        with patch.dict(os.environ, GITHUB_REF="refs/heads/main"):
            for event, word in words.items():
                flags = ci_paths.classify(["README.md"], event_name=event)
                core = flags["run_native"] == flags["allow_substantive"] == "true"
                place = "skipped" if flags["run_main_smoke"] == "false" else "`core`" if core else "This job"
                said = [sentence for sentence in (*sentences, summary) if word in sentence]
                evidence = f"tools/ci_paths.py: {event} runs the main smoke in: {place}\nCONTRIBUTING.md: {said}"
                self.assertTrue(any(place in sentence for sentence in said), evidence)
                # No sentence may put a run that starts the native gates into this job as well.
                self.assertTrue(event == "push" or all(place in sentence for sentence in said), evidence)
        guard = " ".join(native.partition("needs.classify.result == 'success' &&")[2].partition("}}")[0].split())
        commands = re.findall(r"`(python tools/[^`]+)`", row)
        part = re.findall(r"their `(\w+)` part runs the same commands instead", row)
        smoke = [step for step in hygiene.split("\n      - name: ") if "outputs.run_main_smoke ==" in step]
        runs = re.findall(r"^        run: (.+)$", "\n".join(smoke), re.M)
        evidence = f"CONTRIBUTING.md: {row}\n{workflow} hygiene: {runs}, native_tools: {guard}"
        self.assertTrue(commands and guard and part, evidence)
        self.assertIn("the main smoke when it runs here", summary, f"{evidence}\n{summary}")
        self.assertCountEqual(commands, runs, evidence)
        for command in commands:
            for job, block, condition in (
                ("native_tools", native, f"matrix.part == '{part[0]}'"),
                ("hygiene", hygiene, "${{ needs.classify.outputs.run_main_smoke == 'true' && !(" + guard + ") }}"),
            ):
                steps = [step for step in block.split("\n      - name: ") if f"        run: {command}\n" in step]
                conditions = re.findall(r"^        if: (.+)$", "\n".join(steps), re.M)
                self.assertEqual(conditions, [condition], f"{evidence}\n{job} {command}: {conditions}")

    def test_network_in_tests(self) -> None:
        policy = self.section("AGENTS.md", "**No network use**", "(Section 5)")
        review = self.section(".github/REVIEW.md", "#isolation)).", "(`AGENTS.md` hard limits)")
        checklist = self.section("docs/SETUP.md", "#### Adding an opt-in host or feature", "\n### ")
        binding = " ".join(" ".join(item.split()) for item in checklist.split("\n- ") if item.startswith("Tests "))
        fixture = self.section("tools/test_prereq_fetcher.py", "class TestPrerequisiteFetcher", "    def test_")
        server = re.findall(r'self.server = ThreadingHTTPServer\(\("([^"]+)", 0\)', fixture)
        client = re.findall(r'"url": f"http://([^:]+):{self.server.server_port}', fixture)
        hosts = re.findall(r'"allowed_hosts": \["([^"]+)"\]', fixture)
        evidence = (f"AGENTS.md: {policy}\n.github/REVIEW.md: {review}\n"
                    f"tools/test_prereq_fetcher.py server: {server}, client: {client}, allowed_hosts: {hosts}")
        self.assertTrue(server and server == client == hosts, evidence)
        self.assertIn("no external service in tests", " ".join(policy.split()), evidence)
        try:
            loopback = ipaddress.ip_address(server[0]).is_loopback
        except ValueError:
            self.fail(evidence)
        self.assertTrue(loopback, evidence)
        self.assertRegex(" ".join(review.split()), r"^No test contacts an external service: .*or a loopback server "
                         r"of its own$", evidence)
        # The checklist binds a network change, so it must allow the same servers.
        self.assertIn("no external service", binding, evidence)
        self.assertIn("their own loopback servers", binding, evidence)

    def test_no_firmware_or_anything_made_from_it(self) -> None:
        limit = " ".join(self.section("AGENTS.md", "- **No firmware in the project**", "\n- ").split())
        verbs = ("ships", "commits", "packages", "uploads", "downloads", "sends anywhere")
        self.assertRegex(limit, r"Nothing " + r"[^.]*\b".join(verbs)
                         + r" PSP firmware or anything decrypted or generated from it\b")

    def test_private_workspace_covers_both_limits(self) -> None:
        limits = [" ".join(item.split()) for item in
                  self.section("AGENTS.md", "### Hard limits", "\n## ").split("\n- ")[1:]]
        game_data, captures, workspace = limits[:3]
        self.assertIn("credentials", game_data)
        self.assertIn("private captures", captures)
        self.assertRegex(workspace, r"^Everything the two limits above prohibit stays in a private workspace")
        usage = " ".join(self.section("docs/AI_USAGE.md", "## Information boundaries", "\n- Keep").split())
        self.assertRegex(usage, r"Nothing the first two \[hard limits\]\S+ prohibit \(.*\bcredentials\b")

    def test_reviewers_accept_a_newer_claim_from_main(self) -> None:
        # tools/test_contrib_refresh.py checks that a refresh picks such a claim up.
        rule = " ".join(self.section(".github/REVIEW.md", "## Do not flag", "\n- New ").split())
        accepted, _, flagged = rule.partition(" Flag a ledger ")
        self.assertIn("a newer claim from `main`", accepted)
        self.assertRegex(flagged, r"^change that none of these explains")

    def test_every_class_a_file_gets_without_a_record_is_named(self) -> None:
        from tools import provenance_ledger as ledger

        names = {"docs/SETUP.md": "documentation", ".markdownlint-cli2.jsonc": "configuration",
                 "assets/titles/hst-ucus98701.json": "public factual metadata",
                 "tools/test_lint_docs.py": "tests", "tests/fixtures/data.json": "fixture data"}
        classes = {ledger._class_for(path, None)[0] for path in names}
        self.assertEqual(classes, ledger.DETERMINISTIC_REFRESH_CLASSES - {"reviewed_other"})
        claim = " ".join(self.section("AGENTS.md", "- Every public path has a provenance record.", "\n- ").split())
        for path, name in names.items():
            self.assertRegex(claim, rf"Only .*\b{name}\b.* use the narrow classes", path)

    def test_interpreter_floor(self) -> None:
        contract = self.section("docs/ARCHITECTURE.md", "## Current execution contract", "\n## ")
        source = (ROOT / "src/rt/guest_interp.c").read_text(encoding="utf-8")
        functions = dict(re.findall(r"^static SrGuestInterpResult (\w+)\((.*?)\n}", source, re.M | re.S))
        fetch = set(re.findall(r"SR_GUEST_INTERP_\w+", functions["fetch_instruction"])) - {"SR_GUEST_INTERP_AOT_HANDOFF"}
        rule = " ".join(" ".join(item.split()) for item in contract.split("\n- ") if "interpreter floor" in item.lower())
        said, _, rest = rule.partition("`fetch_instruction`")[2].partition("`execute_noncontrol`")
        evidence = f"docs/ARCHITECTURE.md: {rule}\nsrc/rt/guest_interp.c fetch_instruction refuses with: {fetch}"
        # Every way a fetch is refused, so the page cannot promise one reason for all of them.
        self.assertEqual(set(re.findall(r"`(SR_GUEST_INTERP_\w+)`", said)), fetch, evidence)
        # Each reason stands behind its own condition, in the order in which the source checks them.
        expected = (("not a multiple of four", "MISALIGNED_PC"), ("not wholly in its translated code", "NOT_EXECUTABLE"),
                    ("guest memory does not", "MEMORY_FAULT"), ("inside a span or at its end", "FETCH_BOUNDARY"),
                    ("every other address", "NOT_EXECUTABLE"))
        steps = re.findall(r"(.*?)`SR_GUEST_INTERP_(\w+)`", said)
        self.assertEqual([reason for _, reason in steps], [reason for _, reason in expected], evidence)
        for (text, _), (condition, _) in zip(steps, expected, strict=True):
            self.assertIn(condition, text, evidence)
        self.assertTrue(functions["execute_noncontrol"].endswith("return SR_GUEST_INTERP_UNSUPPORTED;"), evidence)
        self.assertRegex(rest, r"^ ends an instruction without a supported form with `SR_GUEST_INTERP_UNSUPPORTED`", evidence)
        self.assertIn("only analyzer-owned spans run", rule, evidence)
        self.assertRegex(rule, r"Do not broaden the interpreter floor without .*new execution contract "
                         r"and adding a test", evidence)


class TestPlayerExitCodeGuide(unittest.TestCase):
    def test_the_setup_guide_lists_the_exit_code_table_in_main_c(self) -> None:
        """src/player/main.c's k_player_exit_codes is the one table (--help prints it; the
        built player's output is checked in tests/native/test_player_ui.py). docs/SETUP.md must
        list the same rows, code and wording."""
        source = (ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        block = source.split("k_player_exit_codes[] = {", 1)[1].split("};", 1)[0]
        table = [(int(code), meaning)
                 for code, meaning in re.findall(r'\{(\d+), "([^"]*)"\}', block)]
        self.assertGreaterEqual(len(table), 10, table)
        self.assertEqual([code for code, _ in table], list(range(len(table))))
        guide = (ROOT / "docs" / "SETUP.md").read_text(encoding="utf-8")
        for code, meaning in table:
            self.assertIn(f"- `{code}`: {meaning}\n", guide)
        listed = re.findall(r"^- `(\d+)`: ", guide, re.M)
        self.assertEqual(listed, [str(code) for code, _ in table])


class TestAccessibilityInputGuide(unittest.TestCase):
    guide_input: ClassVar[str]
    launcher: ClassVar[str]
    sdl_input: ClassVar[str]

    @classmethod
    def setUpClass(cls) -> None:
        guide = (ROOT / "ACCESSIBILITY.md").read_text(encoding="utf-8")
        cls.guide_input = " ".join(guide.split("### Input\n", 1)[1].split("\n### ", 1)[0].split())
        cls.launcher = (ROOT / "src/player/main.c").read_text(encoding="utf-8")
        cls.sdl_input = (ROOT / "src/ui/nk_ui_sdl_input.c").read_text(encoding="utf-8")

    def test_keyboard_back_and_its_exceptions(self) -> None:
        self.assertRegex(self.sdl_input, r"case SDLK_ESCAPE:\s+case SDLK_BACKSPACE: button = NK_UI_BTN_BACK;")
        back = self.launcher.split("static const SDL_Event *player_back_as_escape(", 1)[1].split("\n}", 1)[0]
        for guard in ("event->key.key == SDLK_BACKSPACE", "!player_ui_nk_find_open(next_ui)",
                      "!player_ui_nk_nickname_open(next_ui)", "VIEW_CONTROLLER_SETTINGS",
                      "INPUT_DEVICE_KEYBOARD", "input_settings_is_capturing(&app->input_settings)"):
            self.assertIn(guard, back)
        self.assertIn("escape->key.key = SDLK_ESCAPE;", back)
        self.assertIn("Esc is Back", self.guide_input)
        self.assertIn(
            "Backspace also goes back, except while typing text or choosing a new key in *Settings > Controls*.",
            self.guide_input,
        )

    def test_any_key_pad_button_or_click_restores_focus_after_touch(self) -> None:
        for direction in ("UP", "DOWN", "LEFT", "RIGHT"):
            for key in (f"SDLK_{direction}", f"SDL_GAMEPAD_BUTTON_DPAD_{direction}"):
                self.assertIn(f"case {key}: button = NK_UI_BTN_{direction};", self.sdl_input)
        state = (ROOT / "src/ui/nk_ui_input.c").read_text(encoding="utf-8")
        note_device = state.split("static size_t nk_ui_input_note_device", 1)[1].split("\n}", 1)[0]
        self.assertIn("input->touch = false;", note_device)
        host_press = state.split("size_t nk_ui_input_host_press(", 1)[1].split("\n}", 1)[0]
        self.assertIn("return nk_ui_input_note_device(", host_press)

        # Every key but the system's Back, and every pad button: no list of keys or buttons (#4629).
        sdl_press = self.sdl_input.rsplit("size_t nk_ui_sdl_input_host_press(", 1)[1].split("\n}", 1)[0]
        self.assertRegex(sdl_press,
                         r"if \(event->type == SDL_EVENT_KEY_DOWN && !event->key\.repeat &&\s+"
                         r"event->key\.key != SDLK_AC_BACK && event->key\.scancode != SDL_SCANCODE_AC_BACK\) \{"
                         r"\s+return nk_ui_input_host_press\(")
        self.assertRegex(sdl_press,
                         r"if \(event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN\) \{"
                         r"\s+return nk_ui_input_host_press\(")

        # The launcher notes the press before it answers any event itself, except in the two text editors.
        dispatch = self.launcher.split("static bool player_dispatch_ui_event(", 1)[1].split("\n}", 1)[0]
        self.assertRegex(dispatch.split("switch (event->type)", 1)[0].split("player_ui_nk_take_secret(", 1)[0],
                         r"if \(use_next_ui && !player_ui_nk_find_open\(next_ui\) && "
                         r"!player_ui_nk_nickname_open\(next_ui\)\) \{"
                         r"\s+player_ui_nk_note_host_press\(next_ui, event\);")

        # A click ends touch; a tap starts it.
        for source, touch in (("pointer", "false"), ("touch", "true")):
            body = state.split(f"size_t nk_ui_input_{source}(", 1)[1].split("\n}", 1)[0]
            self.assertIn(f"nk_ui_input_pointer_from(input, x, y, down, {touch}, out, cap)", body)

        self.assertIn("After a tap, the launcher hides the focus ring", self.guide_input)
        self.assertIn("The next key or controller press, or a click, shows the ring again.", self.guide_input)
        self.assertIn("Letters typed into the find box or the nickname editor keep the touch prompts, as does the "
                      "system Back action, such as Android's Back button.", self.guide_input)

    def test_controller_developer_log_shortcut(self) -> None:
        self.assertRegex(self.launcher,
                         r"SDL_GAMEPAD_BUTTON_BACK\) \{\s+s_pad_select_held = true;")
        self.assertRegex(self.launcher,
                         r"SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER &&\s+s_pad_select_held && app->settings.developer_mode")
        self.assertIn("With Developer mode on, hold Select and press the right shoulder button to open or close "
                      "the developer log.", self.guide_input)


class TestReleaseCutPageChecklist(unittest.TestCase):
    def test_the_release_checklist_names_every_page_that_names_the_latest_release(self) -> None:
        recipe = (ROOT / "docs" / "PREVIEW_RELEASE.md").read_text(encoding="utf-8")
        heading = "### Release-cut page checklist"
        self.assertIn(heading, recipe)
        section = recipe.split(heading, 1)[1].split("\n### ", 1)[0]
        pages = (
            "docs/FIRST_GAME.md",
            "README.md",
            "ACCESSIBILITY.md",
            "docs/README.md",
            "docs/SETUP.md",
            "docs/YOUR_OWN_GAMES.md",
            "docs/index.html",
            "SECURITY.md",
            ".github/ISSUE_TEMPLATE/bug_report.yml",
            ".github/ISSUE_TEMPLATE/smoke_test_report.yml",
            "docs/STATUS.md",
            "docs/RELEASE_NOTES_v0.0.4.md",
            "docs/RELEASE_NOTES_v0.0.1.md",
            "docs/RELEASE_NOTES_v0.0.2.md",
            "docs/RELEASE_NOTES_v0.0.3.md",
        )
        for page in pages:
            with self.subTest(page=page):
                self.assertIn(f"`{page}`", section)
                # A renamed or removed page would still pass on its name alone (#5066).
                self.assertTrue((ROOT / page).is_file(), f"{page} is not a file")

    def test_every_which_version_banner_page_is_on_the_checklist(self) -> None:
        """The "Which version is this?" banner names an example release tag, so every page that
        carries it changes in the release commit (#5066)."""
        recipe = (ROOT / "docs" / "PREVIEW_RELEASE.md").read_text(encoding="utf-8")
        section = recipe.split("### Release-cut page checklist", 1)[1].split("\n### ", 1)[0]
        banner = "> **Which version is this?**"
        pages = sorted(path.relative_to(ROOT).as_posix()
                       for path in [ROOT / "README.md", *(ROOT / "docs").glob("*.md")]
                       if banner in path.read_text(encoding="utf-8"))
        self.assertIn("docs/README.md", pages)
        for page in pages:
            with self.subTest(page=page):
                self.assertIn(f"`{page}`", section)


class TestMainGuard(unittest.TestCase):
    def test_the_main_guard_is_the_last_statement(self) -> None:
        """`python tools/test_lint_docs.py` runs unittest.main(), which runs the classes defined so
        far and exits. Failing-before: the guard stood halfway down the file, so a direct run skipped
        the tools README index and digest inventory gates and still reported OK."""
        import ast  # noqa: PLC0415

        tree = ast.parse(pathlib.Path(__file__).read_text(encoding="utf-8"))
        guards = [index for index, node in enumerate(tree.body)
                  if isinstance(node, ast.If) and "__main__" in ast.unparse(node.test)]
        self.assertEqual(guards, [len(tree.body) - 1])


if __name__ == "__main__":
    unittest.main()
