# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parent.parent


class TestDCOPolicy(unittest.TestCase):
    """The DCO surfaces carry what contributors and GitHub rely on, not a fixed wording."""

    def test_dco_policy_document_carries_the_dco_text(self):
        doc_file = ROOT / "docs" / "DCO_POLICY.md"
        self.assertTrue(doc_file.is_file(), "docs/DCO_POLICY.md file missing")
        content = doc_file.read_text(encoding="utf-8")
        for term in ("Developer Certificate of Origin", "Version 1.1",
                     "(a) The contribution was created in whole or in part by me"):
            with self.subTest(term=term):
                self.assertIn(term, content)

    def test_contributing_links_the_dco_policy(self):
        content = (ROOT / "CONTRIBUTING.md").read_text(encoding="utf-8")
        self.assertRegex(content, r"\[[^\]]+\]\(docs/DCO_POLICY\.md\)")

    def test_pr_template_keeps_the_right_to_submit_box(self):
        content = (ROOT / ".github" / "PULL_REQUEST_TEMPLATE.md").read_text(encoding="utf-8")
        boxes = [line for line in content.splitlines() if line.startswith("- [ ] ")]
        self.assertTrue(
            any("right to submit" in box and "GPL-3.0-or-later" in box for box in boxes),
            "the template needs a right-to-submit checkbox under GPL-3.0-or-later",
        )

    def test_pr_template_keeps_the_disclosure_boxes(self):
        content = (ROOT / ".github" / "PULL_REQUEST_TEMPLATE.md").read_text(encoding="utf-8")
        boxes = [line.lower() for line in content.splitlines() if line.startswith("- [ ] ")]
        for terms in (("third-party", "source", "license"), ("ai assistance", "disclosed")):
            with self.subTest(box=terms[0]):
                self.assertTrue(any(all(term in box for term in terms) for box in boxes),
                                f"the template needs a {terms[0]} disclosure checkbox")

    def test_pr_template_links_are_absolute(self):
        # A pull request body resolves relative links against the repository root URL, not the
        # template's folder, so "../docs/X.md" opens a 404 page; template links must be absolute.
        pr_tmpl = (ROOT / ".github" / "PULL_REQUEST_TEMPLATE.md").read_text(encoding="utf-8")
        relative = re.findall(r"\]\((?!https?://|#|mailto:)([^)]+)\)", pr_tmpl)
        self.assertEqual(relative, [], "PR template links must be absolute GitHub URLs")


def _heading_section(content: str, heading: str) -> str:
    """Return the section under the exact Markdown ``heading`` line, up to the next heading of its level or higher."""
    start = re.search(rf"(?m)^{re.escape(heading)}\s*$", content)
    if start is None:
        raise AssertionError(f"no section headed {heading!r}")
    level = len(heading) - len(heading.lstrip("#"))
    end = re.search(rf"(?m)^#{{1,{level}}} ", content[start.end():])
    return content[start.start(): start.end() + end.start()] if end else content[start.start():]


class TestGovernanceSurfaces(unittest.TestCase):
    """Small fail-closed checks for the public agent/configuration contract.

    They check behaviour the documents rely on (templates, anchors, private text
    kept out), not wording: no test pins a policy document's sentences or where a
    rule lives, so the maintainer can reword and move rules (#3341).
    """

    def test_agents_keeps_the_maintainer_workspace_process_out_of_the_public_contract(self):
        # The maintainer's own workspace, hardware and landing procedure lives outside the
        # repository and never enters the public file.
        content = (ROOT / "AGENTS.md").read_text(encoding="utf-8")
        self.assertNotRegex(content, r"(?m)^## Maintainer process")
        self.assertNotIn("Standing hardware authorization", content)

    def test_agents_md_fits_the_tools_that_cut_a_long_file(self):
        # Antigravity cuts a rules file after 24,000 bytes, so the sections past that point would
        # not be read (docs/AI_USAGE.md, "How each tool reads these rules"). When this fails,
        # move a rule that only one kind of change needs to the document that change already
        # reads and leave the line that says when to read it. Never delete a rule to make room.
        size = len((ROOT / "AGENTS.md").read_bytes().replace(b"\r\n", b"\n"))
        self.assertLess(size, 24_000, f"AGENTS.md is {size} bytes; some tools cut it at 24,000")

    def test_setup_keeps_the_opt_in_checklist_agents_md_links(self):
        # AGENTS.md section 5 links this heading's anchor; the section must exist.
        _heading_section((ROOT / "docs" / "SETUP.md").read_text(encoding="utf-8"), "#### Adding an opt-in host or feature")

    def test_no_policy_file_lets_agents_make_tags_or_releases(self):
        policy_text = "\n".join(
            (ROOT / rel).read_text(encoding="utf-8")
            for rel in (
                "AGENTS.md",
                "CLAUDE.md",
                ".github/copilot-instructions.md",
                ".github/PULL_REQUEST_TEMPLATE.md",
                "docs/README.md",
                "docs/PREVIEW_RELEASE.md",
            )
        )
        self.assertNotRegex(
            policy_text,
            r"(?im)^[ \t-]*(?:an? |the )?agents?\s+(?:may|can|are allowed to)\b.*\b(?:tags?|releases?)\b",
        )

    def test_ai_and_dco_guidance_never_instruct_a_history_rewrite(self):
        # The policy forbids stacked pull requests and rebasing or force-pushing a
        # pushed branch. The contributor, AI and DCO guidance must never offer either as a
        # route, in a command or in words ("rebase it onto origin/main").
        rewrite = re.compile(r"(?i)--force-with-lease|\bgit rebase\b|\brebase\b[^.\n]{0,40}\bonto\b")
        for rel in ("CONTRIBUTING.md", "docs/AI_USAGE.md", "docs/DCO_POLICY.md"):
            text = (ROOT / rel).read_text(encoding="utf-8")
            with self.subTest(document=rel):
                self.assertNotRegex(text, rewrite)
                self.assertNotIn("make the stack explicit", text)

    def test_documented_gate_paths_exist(self):
        for rel in (
            "tools/codegen.py",
            "tools/policy_sync.py",
            "tools/publish_audit.py",
            "tools/modified_file_notice_audit.py",
            "tools/lint_docs.py",
            "tools/ci_paths.py",
            "tools/test_ci_paths.py",
            "tools/test_codegen_transfer_target_timing.py",
            "tools/test_codegen_continuations.py",
            "tools/test_dispatch_c.py",
            "tools/test_dispatch_call_boundary.py",
            "tools/test_cosim_fixture.py",
            "tools/test_sched_invariants.py",
            "src/rt/guest_interp.c",
            "src/rt/recomp.c",
            "src/rt/sched.c",
        ):
            with self.subTest(path=rel):
                self.assertTrue((ROOT / rel).is_file(), f"documented gate path missing: {rel}")

    def test_pull_request_template_asks_for_what_agents_md_says_it_carries(self):
        # AGENTS.md section 10 asks for the whole template; it carries scope,
        # uncertainty, private-input and hardware status, and blockers.
        template = (ROOT / ".github" / "PULL_REQUEST_TEMPLATE.md").read_text(encoding="utf-8")
        for field in ("- Scope and uncertainty:", "- Private inputs and PSP hardware:", "- Blockers:"):
            with self.subTest(field=field):
                self.assertRegex(template, rf"(?m)^{re.escape(field)}")

    def test_single_pull_request_template_is_canonical(self):
        template = ROOT / ".github" / "PULL_REQUEST_TEMPLATE.md"
        template_dir = ROOT / ".github" / "PULL_REQUEST_TEMPLATE"
        self.assertTrue(template.is_file())
        self.assertFalse((template_dir / "default.md").exists())
        self.assertEqual(list(template_dir.glob("*.md")), [])

    def test_tracked_claude_guidance_is_public(self):
        # Every tool-specific router points at AGENTS.md's quick start and stays
        # free of private paths and of tracker numbers that go stale.
        windows_path = r"[A-Z]" + re.escape(":") + r"[\\/]"
        unix_user_path = "/" + "Users" + "/"
        for rel in ("CLAUDE.md", ".github/copilot-instructions.md"):
            with self.subTest(router=rel):
                content = (ROOT / rel).read_text(encoding="utf-8")
                self.assertIn("AGENTS.md#where-to-start", content)
                self.assertNotRegex(
                    content,
                    rf"(?i)(place_game_here|game\.iso|EBOOT|SaveBase|memstick/|{unix_user_path}|{windows_path}|session[-_ ]?[0-9a-f]{{8,}})",
                )
                self.assertNotRegex(content, r"(?i)\b(?:issue|pr)\s*#\d+")

    def test_every_issue_form_applies_a_label(self):
        """F-41f91e2c: CONTRIBUTING.md says every issue carries at least one label, so each issue
        form names one (config.yml is the chooser's settings, not a form)."""
        forms = sorted((ROOT / ".github" / "ISSUE_TEMPLATE").glob("*.yml"))
        self.assertIn("smoke_test_report.yml", [form.name for form in forms])
        for form in forms:
            if form.name == "config.yml":
                continue
            with self.subTest(form=form.name):
                text = form.read_text(encoding="utf-8")
                match = re.search(r"(?m)^labels:[ \t]*(.*)$", text)
                self.assertIsNotNone(match, f"{form.name} has no top-level labels key")
                assert match is not None
                inline = match.group(1).strip()
                if inline:
                    labels = re.findall(r"""["']?([^"',\[\]\s][^"',\[\]]*?)["']?\s*(?:,|\])""", inline)
                else:
                    block = text[match.end():].split("\n")
                    labels = []
                    for line in block[1:]:
                        item = re.match(r"^\s+-\s+(.+?)\s*$", line)
                        if not item:
                            break
                        labels.append(item.group(1).strip("\"'"))
                self.assertTrue([label for label in labels if label.strip()], f"{form.name} names no label")

    def test_claude_is_no_longer_ignored(self):
        ignore = (ROOT / ".gitignore").read_text(encoding="utf-8")
        self.assertNotIn("/CLAUDE.md", ignore.splitlines())


if __name__ == "__main__":
    unittest.main()
