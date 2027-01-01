# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

from pathlib import Path
import subprocess
import tempfile
import sys
import time
import tracemalloc
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import history_audit
from nk_core.git_isolation import run_git
from ci_test_shards import nightly_tier
from test_git_history import offline_git, require_all_local_history
from typing import Any


class TestHistoryAudit(unittest.TestCase):
    def test_repository_baseline(self):
        # The baseline lists every object this checkout's refs reach, and in a partial clone
        # that listing fetches the absent blobs one by one: fenced and preflighted (#4080).
        self.enterContext(offline_git())
        require_all_local_history(history_audit.ROOT, label="repository baseline")
        baseline = history_audit.get_repository_baseline(history_audit.ROOT)
        # The key is always present ("unknown" when neither ref resolves), so the
        # value is what is checked: a full object name.
        self.assertRegex(baseline["git_commit_main"], r"\A[0-9a-f]{40}(?:[0-9a-f]{24})?\Z")
        self.assertGreater(baseline["total_commits"], 0)
        self.assertGreater(baseline["total_objects"], 0)
        self.assertGreater(baseline["total_refs"], 0)

    def test_repository_baseline_names_the_head_of_a_repository_without_origin(self):
        """Hermetic: with no origin/main the baseline names HEAD, independent of this clone's refs."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            run_git(["init", "-q"], cwd=root, check=True, capture_output=True)
            (root / "note.md").write_bytes(b"note\n")
            run_git(["add", "note.md"], cwd=root, check=True, capture_output=True)
            run_git(["commit", "-qm", "fixture"], cwd=root, check=True, capture_output=True)
            head = run_git(["rev-parse", "HEAD"], cwd=root, check=True,
                           capture_output=True, text=True).stdout.strip()
            baseline = history_audit.get_repository_baseline(root)
        self.assertEqual(baseline["git_commit_main"], head)
        self.assertEqual(baseline["total_commits"], 1)
        self.assertEqual(baseline["total_objects"], 3)

    def test_code_capture_is_a_forbidden_extension(self):
        # A .nkcap holds bytes of the user's own game RAM (#1933); history must flag it too.
        self.assertIn(".nkcap", history_audit.FORBIDDEN_EXTENSIONS)

    def test_zso_is_a_forbidden_extension(self):
        # A .zso is a Zstd-compressed PSP UMD disc image (like .cso/.dax); history must flag it too.
        self.assertIn(".zso", history_audit.FORBIDDEN_EXTENSIONS)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            run_git(["init", "-q"], cwd=root, check=True, capture_output=True)
            (root / "disc.zso").write_bytes(b"ZISO")
            run_git(["add", "disc.zso"], cwd=root, check=True, capture_output=True)
            run_git(["commit", "-qm", "fixture"], cwd=root, check=True, capture_output=True)
            findings = history_audit.audit_history_tree_paths(root)
        self.assertTrue(
            any(f.path == "disc.zso" and f.code == "HISTORICAL_PROHIBITED_EXTENSION" for f in findings),
            findings,
        )

    def test_redaction_and_finding_classification(self):
        token = "ghp_" + "123456789012345678901234567890123456"
        token_literal = "ghp_" + "123456789012345678901234567890123456"
        f = history_audit.HistoryFinding(
            category="DEFINITE_SECRET",
            code="TEST_SECRET",
            commit="abc12345",
            path="config/keys.py",
            detail="Found key: 0123456789abcdef0123456789abcdef and token " + token,
        )
        d = f.to_dict(redact=True)
        self.assertEqual(d["category"], "DEFINITE_SECRET")
        self.assertNotIn("0123456789abcdef0123456789abcdef", d["detail"])
        self.assertNotIn(token_literal, d["detail"])
        self.assertIn("[REDACTED_HEX_KEY]", d["detail"])
        self.assertIn("[REDACTED_API_TOKEN]", d["detail"])

    @nightly_tier
    def test_full_history_audit_report_generation(self):
        # The report reads every object this checkout's refs reach. In a partial clone Git
        # would fetch the absent ones from the promisor remote, so the read is kept offline
        # and absent history is a named result instead (#4080).
        self.enterContext(offline_git())
        require_all_local_history(history_audit.ROOT, label="full-history audit report")
        report = history_audit.generate_full_history_audit_report(history_audit.ROOT)
        self.assertIn("status", report)
        self.assertIn("baseline", report)
        self.assertIn("summary", report)
        self.assertIn("large_blobs", report)
        self.assertIn("findings", report)
        # This is a smoke test of the report on this checkout's refs, not the gate:
        # the publication gate is build_public_export.history_audit_gate_result in the
        # public_export job. What is checked here is that the report's verdict, its
        # findings and that gate agree, so a FAIL report can never read as a pass.
        import build_public_export

        self.assertIn(report["status"], ("OK", "FAIL"))
        self.assertEqual(report["status"] == "FAIL", bool(report["findings"]))
        self.assertEqual(report["summary"]["total_findings"], len(report["findings"]))
        self.assertEqual(build_public_export.history_audit_gate_result(report).passed,
                         report["status"] == "OK")

    def _blob_findings(self, content: str) -> list:
        """Commit ``content`` into a throwaway repository and scan it."""
        return self._blob_findings_bytes(content.encode("utf-8"))

    def _blob_findings_bytes(self, data: bytes, name: str = "note.md",
                             private_roots: tuple[str, ...] | None = None) -> list:
        """Commit ``data`` byte for byte into a throwaway repository and scan it."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for argv in (("init", "-q"),):
                run_git(argv, cwd=root, check=True, capture_output=True)
            (root / name).parent.mkdir(parents=True, exist_ok=True)
            (root / name).write_bytes(data)
            run_git(["-c", "core.autocrlf=false", "add", name], cwd=root, check=True)
            run_git(["commit", "-qm", "fixture"], cwd=root, check=True)
            if private_roots is None:
                returned: list[Any] = history_audit.audit_history_blob_contents(root)
            else:
                returned = history_audit.audit_history_blob_contents(root, private_roots=private_roots)
            return returned

    def test_quoted_armour_delimiter_without_a_body_is_not_a_secret(self):
        """Prose naming the PEM format is not a key.

        docs/PROVENANCE_MERGE_GATE.md told a maintainer which value to paste into
        a CI secret store and quoted both delimiters on one line to identify the
        format. That failed this gate as a DEFINITE_SECRET while containing no
        key material at all, and a gate that is red over prose is a gate people
        learn to skip past.
        """
        begin = "-----BE" + "GIN RSA PRIVATE KEY-----"
        end = "-----E" + "ND RSA PRIVATE KEY-----"
        prose = (
            "* `PROVENANCE_APP_PRIVATE_KEY` -- the full PEM text "
            "(`" + begin + "` ... `" + end + "`), newlines preserved.\n"
        )
        secrets = [f for f in self._blob_findings(prose) if f.category == "DEFINITE_SECRET"]
        self.assertEqual(
            secrets, [],
            "an armour delimiter with no key body between it and the footer is "
            "documentation, not a secret",
        )

    def test_armour_delimiter_with_a_body_is_still_a_secret(self):
        """The narrowing must not cost a single real key."""
        bodies = {
            "RSA": "MIIEowIBAAKCAQEAx7Vq9kZ3mQ8Jf2pL0sYtWn4cB6dHgR1uEvXaTzKmNpQrSuVw",
            "OPENSSH": "b3BlbnNzaC1rZXktdjEAAAAABG5vbmUAAAAEbm9uZQAAAAAAAAABAAABlwAAAAdzc2gtcn",
            "ENCRYPTED": "MIIFDjBABgkqhkiG9w0BBQ0wMzAbBgkqhkiG9w0BBQwwDgQI5yNCu9T5SnsCAggA",
        }
        for label, body in bodies.items():
            with self.subTest(key=label):
                begin = "-----BE" + "GIN " + label + " PRIVATE KEY-----"
                end = "-----E" + "ND " + label + " PRIVATE KEY-----"
                pem = begin + "\n" + body + "\n" + end + "\n"
                self.assertTrue(
                    any(f.code == "HISTORICAL_BLOB_SECRET" for f in self._blob_findings(pem)),
                    "a " + label + " key body must still be caught",
                )

    def test_blank_lines_before_the_key_body_do_not_hide_it(self):
        """What the two parts of the former pattern matched together, one part matches now (#6004)."""
        body = "MIIEowIBAAKCAQEAx7Vq9kZ3mQ8Jf2pL0sYtWn4cB6dHgR1uEvXaTzKmNpQrSuVw"
        for label in ("", "RSA ", "EC ", "OPENSSH ", "DSA ", "ENCRYPTED "):
            begin = "-----BE" + "GIN " + label + "PRIVATE KEY-----"
            for eol in ("\n", "\r\n"):
                for blank_lines in (["", ""], [" ", "\t", "  "], ["short/base64+line=="]):
                    with self.subTest(label=label, eol=eol, blank_lines=blank_lines):
                        text = eol.join([begin + " ", *blank_lines, body[:40], ""])
                        self.assertIsNotNone(history_audit.PEM_KEY_MATERIAL.search(text))
                        # One character short of a full line is no key body, whatever stands before it.
                        self.assertIsNone(history_audit.PEM_KEY_MATERIAL.search(text.replace(body[:40], body[:39])))

    def test_a_megabyte_of_line_ends_after_a_key_header_is_scanned_in_seconds(self):
        """Failing before (#6004): each blank line after a key header doubled as part of the body, so the time grew
        with the square of their number, about two hours for these files. The scan runs in a process of its own:
        a slow pattern cannot be interrupted, so it fails here at the limit instead of holding the suite."""
        begin = "-----BE" + "GIN RSA PRIVATE KEY-----"
        body = "MIIEowIBAAKCAQEAx7Vq9kZ3mQ8Jf2pL0sYtWn4cB6dHgR1uEvXaTzKmNpQrSuVw"
        blank = begin + "\n" * (1024 * 1024)
        scan = ("import sys; from pathlib import Path; sys.path.insert(0, sys.argv[1]); import history_audit\n"
                "for f in history_audit.audit_history_blob_contents(Path(sys.argv[2]), private_roots=()):\n"
                "    print(f.code, f.path)\n")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            run_git(["init", "-q"], cwd=root, check=True, capture_output=True)
            (root / "header.md").write_bytes(blank.encode())
            (root / "key.md").write_bytes((blank + body + "\n").encode())
            run_git(["-c", "core.autocrlf=false", "add", "."], cwd=root, check=True)
            run_git(["commit", "-qm", "fixture"], cwd=root, check=True)
            try:
                done = subprocess.run([sys.executable, "-c", scan, str(Path(history_audit.__file__).parent), str(root)],
                                      capture_output=True, text=True, timeout=60, check=False)
            except subprocess.TimeoutExpired:
                self.fail("two files of 1 MiB kept the audit busy for 60 s")
        self.assertEqual((done.returncode, done.stdout), (0, "HISTORICAL_BLOB_SECRET key.md\n"), done.stderr)

    def test_control_character_or_stray_byte_does_not_hide_a_secret_or_path(self):
        # A vertical tab, an ANSI colour code or one cp1252 byte made the whole blob
        # "binary", and every text signature was skipped: a coloured private log naming
        # a user's folder, or a key followed by a form feed, passed the history gate.
        begin = "-----BE" + "GIN RSA PRIVATE KEY-----"
        end = "-----E" + "ND RSA PRIVATE KEY-----"
        body = "MIIEowIBAAKCAQEAx7Vq9kZ3mQ8Jf2pL0sYtWn4cB6dHgR1uEvXaTzKmNpQrSuVw"
        pem = begin + "\n" + body + "\n" + end + "\n"

        def codes(data):
            return [f.code for f in self._blob_findings_bytes(data)]

        self.assertIn("HISTORICAL_BLOB_SECRET", codes((pem + "\t\r\n").encode()),
                      "tab, CR and LF are ordinary text")
        self.assertIn("HISTORICAL_BLOB_SECRET", codes((pem + "\x0b").encode()))
        self.assertIn("HISTORICAL_BLOB_SECRET", codes((pem + "\x0c").encode()))
        user_path = "C:" + chr(92) + "Us" + "ers" + chr(92) + "someone" + chr(92) + "logs"
        colour_log = "\x1b[31mERROR\x1b[0m opened " + user_path + "\n"
        self.assertIn("HISTORICAL_BLOB_LOCAL_PATH", codes(colour_log.encode()))
        cp1252_note = "caf\xe9 notes in ".encode("cp1252") + user_path.encode() + b"\n"
        self.assertIn("HISTORICAL_BLOB_LOCAL_PATH", codes(cp1252_note))
        self.assertIn("HISTORICAL_BLOB_PRIVATE_VOCABULARY",
                      codes(b"\x1b[1m" + ("HST" + "_PGD_VKEY").encode() + b"\n"))
        # A token inside a binary blob (a NUL byte) is still a secret.
        token = "gh" + "p_" + "7" * 36
        self.assertIn("HISTORICAL_BLOB_SECRET", codes(b"\0\x01\x02" + token.encode() + b"\0"))
        # A binary blob still runs no path signature over replacement-decoded bytes:
        # neither one with a NUL byte nor a NUL-free lookup table (one public table in
        # history is 2 MiB of such bytes) whose random bytes happen to spell a path.
        self.assertNotIn("HISTORICAL_BLOB_LOCAL_PATH", codes(b"\0" + user_path.encode() + b"\0"))
        import random
        table = bytes(b or 1 for b in random.Random(20261117).randbytes(64 * 1024))
        self.assertNotIn(b"\0", table)
        self.assertNotIn("HISTORICAL_BLOB_LOCAL_PATH",
                         codes(table[:4096] + b" /tm" + b"p/abc " + table[4096:]))
        self.assertIn("HISTORICAL_BLOB_SECRET", codes(table + b" " + token.encode() + b" " + table))

    def test_one_object_listing_serves_every_pass_and_changes_no_finding(self):
        # Fast path: the report lists history once and shares that listing with
        # every pass. Slow path: each pass lists history itself (raw_objects=None).
        # Both must agree on every pass, and the fixture must produce findings on
        # both paths so the comparison is not vacuous.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            run_git(("init", "-q"), cwd=root, check=True, capture_output=True)
            begin = "-----BE" + "GIN RSA PRIVATE KEY-----"
            end = "-----E" + "ND RSA PRIVATE KEY-----"
            body = "MIIEowIBAAKCAQEAx7Vq9kZ3mQ8Jf2pL0sYtWn4cB6dHgR1uEvXaTzKmNpQrSuVw"
            (root / "notes.md").write_text(begin + "\n" + body + "\n" + end + "\n", encoding="utf-8")
            (root / "oracle").mkdir()
            (root / "oracle" / "dump.txt").write_text("synthetic\n", encoding="utf-8")
            run_git(["add", "-A"], cwd=root, check=True)
            run_git(["commit", "-qm", "fixture"], cwd=root, check=True)
            # A blob that a ref names has no path of its own, so each pass needs the path listing.
            run_git(["update-ref", "refs/tags/file", "HEAD:notes.md"], cwd=root, check=True)

            real_git = history_audit._git
            issued: list[list[str]] = []

            def recording(cmd, repo_root=history_audit.ROOT):
                issued.append(list(cmd))
                return real_git(cmd, repo_root=repo_root)

            with mock.patch.object(history_audit, "_git", side_effect=recording):
                shared = history_audit.generate_full_history_audit_report(root, root / "absent.json")
            listings = [cmd for cmd in issued if cmd[:2] == ["rev-list", "--objects"]]
            self.assertEqual(len(listings), 1, "the report must list history exactly once")
            self.assertEqual(len([cmd for cmd in issued if "--raw" in cmd]), 1, "and its paths exactly once")
            self.assertGreater(shared["summary"]["total_findings"], 0)
            # The oracle/ path finding takes its identity from the tree entry's mode, not
            # from one `git cat-file -t` process per finding.
            self.assertEqual([cmd for cmd in issued if cmd[:1] == ["cat-file"]], [])
            self.assertIn(("HISTORICAL_PATH_PREFIX", "oracle/dump.txt"),
                          [(f["code"], f["path"]) for f in shared["findings"]])

            listing = history_audit._object_listing(root)
            info = history_audit._object_info(root, listing)
            paths = history_audit._path_listing(root)
            self.assertEqual(
                [f.to_dict() for f in history_audit.audit_history_tree_paths(root, paths)],
                [f.to_dict() for f in history_audit.audit_history_tree_paths(root)],
            )
            self.assertEqual(
                [f.to_dict() for f in history_audit.audit_history_blob_contents(root, listing, object_info=info)],
                [f.to_dict() for f in history_audit.audit_history_blob_contents(root)],
            )
            self.assertEqual(
                history_audit.audit_large_blobs(root, size_threshold=1, raw_objects=listing, object_info=info),
                history_audit.audit_large_blobs(root, size_threshold=1),
            )
            self.assertTrue(history_audit.audit_large_blobs(root, size_threshold=1))
            self.assertEqual(
                history_audit.get_repository_baseline(root, listing),
                history_audit.get_repository_baseline(root),
            )

    def _signature_seeds(self):
        """Each signature, with texts that match its pattern, at least one per branch of the pattern."""
        bs = chr(92)
        begin = "-----BE" + "GIN "
        key_body = "MII" + "Synthetic" * 5  # Made up; a key-like literal would be reported by the secret scan.
        pem, token = history_audit.SECRETS
        windows, posix, unc, cloud, temp = history_audit.LOCAL_PATHS
        root, = history_audit.private_root_signatures(("Q:/" + "synth-kiosk",))
        share, = history_audit.private_root_signatures((bs * 2 + "Kiosk" + bs + "skis",))
        return [
            (pem, [begin + kind + "PRIVATE KEY-----" + gap + key_body
                   for kind in ("", "RSA ", "EC ", "OPENSSH ", "DSA ", "ENCRYPTED ")
                   for gap in ("\n", "\r\n", " \t\n\n", "\nAES\u2003\n\n")]),
            (token, ["gh" + kind + "_" + "Ab3" * 12 for kind in "oprsu"]
             + ["github" + "_pat_" + "B" * 80, "sk" + "_live_" + "C" * 24, "AKI" + "A" + "D4" * 8]),
            (windows, ["C:" + bs + "Us" + "ers" + bs + "x", "z:" + bs * 2 + "Us" + "ers" + bs * 2 + "x",
                       "C:" + bs * 3 + "Documents and Settings" + bs * 2 + "x"]),
            (posix, ["/ho" + "me/x", "/Us" + "ers/x", "/mnt/c/Us" + "ers/x"]),
            (unc, [bs * 2 + "Server-1.a_b" + bs + "s", bs * 3 + "n" + bs + "s"]),
            (cloud, ["One" + "Drive", "One" + "Drive - Contoso"]),
            (temp, ["/tm" + "p/x", "/var/tm" + "p/x", "C:" + bs + "Windows" + bs + "Te" + "mp" + bs + "x",
                    "C:" + bs * 2 + "a" + bs * 2 + "AppData" + bs * 2 + "Local" + bs * 2 + "Te" + "mp" + bs * 2 + "x"]),
            (history_audit.PRIVATE_REPO, ["github.com/" + "Jstar269/nakagawa-recomp-" + "history-private"]),
            (history_audit.PRIVATE_VOCABULARY,
             ["HST" + "_PGD_VKEY", "HST" + "_PGD_VKEY_HEX"]
             + ["private" + separator + word for separator in "_ -" for word in
                ("save baseline", "trace\u2003\nidentity", "dumppath", "save location", "trace hash",
                 "dump capture", "save evidence")]),
            (root, ["Q:/synth-kiosk", "Q:" + bs + "synth-kiosk", "Q:" + bs * 2 + "synth-kiosk"]),
            (share, [bs * 2 + "Kiosk" + bs + "skis", "/kiosk/skis"]),
        ]

    def test_letter_forms_are_every_character_that_ignorecase_folds_to_ascii(self):
        # The needles are ASCII and lowercase. For each ASCII character, every character of
        # Unicode that a case-insensitive pattern accepts for it must fold to its lowercase.
        import re
        everything = "".join(map(chr, [*range(0xD800), *range(0xE000, 0x110000)]))
        special = set()
        for code in range(128):
            accepted = re.findall(re.escape(chr(code)), everything, re.IGNORECASE)
            self.assertIn(chr(code), accepted)
            for form in accepted:
                self.assertEqual(history_audit._fold_case(form.encode("utf-8")), chr(code).lower().encode("ascii"),
                                 f"{form!r} is accepted for {chr(code)!r}")
            special.update(form for form in accepted if not form.isascii())
        self.assertEqual(special, {form for form, _ in history_audit.ASCII_LETTER_FORMS})

    def test_no_needle_misses_a_letter_case_its_pattern_accepts(self):
        # One character at a time, every seed is written in every form that folds to it, and
        # then in capitals and in small letters: the verdict must be the pattern's alone.
        import re
        forms = {code: {chr(code), chr(code).lower(), chr(code).upper()} for code in range(128)}
        for form, letter in history_audit.ASCII_LETTER_FORMS:
            forms[letter[0]].add(form)
            forms[letter.upper()[0]].add(form)
        for signature, seeds in self._signature_seeds():
            for seed in seeds:
                self.assertIsNotNone(signature.pattern.search(seed), f"the seed must match: {seed!r}")
                variants = [seed, seed.upper(), seed.lower()]
                variants += [seed[:at] + form + seed[at + 1:] for at, char in enumerate(seed)
                             for form in forms.get(ord(char), ())]
                if signature.pattern.flags & re.IGNORECASE:
                    variants.append(seed.lower().replace("i", "\u0131").replace("s", "\u017f").replace("k", "\u212a"))
                    variants.append(seed.lower().replace("i", "\u0130"))
                for text in variants:
                    self.assertEqual(signature.found_in(history_audit.Content(text.encode("utf-8"))),
                                     signature.pattern.search(text) is not None, f"{text!r}")

    def test_needles_agree_with_their_patterns_on_edited_text_and_bytes(self):
        # Seeded random edits add near-misses, line breaks, the letters whose case folding is
        # special and bytes that are not UTF-8. found_in must give the verdict of the pattern
        # on the decoded text, and both verdicts must occur for every signature.
        import random
        rng = random.Random(20261224)
        alphabet = "abikmsuABIKMSU019 -_./:\n\r\t" + chr(92) * 3
        special = "\u0131\u0130\u017f\u212a\u212b\u00df\u1e9e\u0085\u2028\ufffd"
        for number, (signature, seeds) in enumerate(self._signature_seeds()):
            verdicts = set()
            for seed in seeds:
                for _ in range(150):
                    text = list(rng.choice(("", "x", " ", "\u00e9", "\n")) + seed + rng.choice(("", "x", "\n")))
                    for _ in range(rng.randint(0, 3)):
                        at = rng.randrange(len(text))
                        edit = rng.random()
                        if edit < 0.3:
                            text[at] = rng.choice(special + alphabet)
                        elif edit < 0.6:
                            text[at] = text[at].swapcase()
                        elif edit < 0.8 and len(text) > 1:
                            del text[at]
                        else:
                            text.insert(at, rng.choice(special + alphabet))
                    data = "".join(text).encode("utf-8")
                    # Enough clean text around a stray byte that the blob still counts as text.
                    at = rng.randrange(len(data) + 1)
                    stray = data[:at] + rng.choice((b"\xe9", b"\xc5", b"\xe2\x84", b"\xff")) + data[at:] + b" " * 99
                    for blob in (data, stray):
                        expected = signature.pattern.search(blob.decode("utf-8", errors="replace")) is not None
                        verdicts.add(expected)
                        self.assertEqual(signature.found_in(history_audit.Content(blob)), expected, f"{blob!r}")
                    binary = b"\0\xff" + data
                    self.assertEqual(
                        signature.found_in(history_audit.Content(binary)),
                        signature in history_audit.SECRETS
                        and signature.pattern.search(binary.decode("latin-1")) is not None,
                        f"{binary!r}")
            self.assertEqual(verdicts, {True, False}, f"signature {number} needs matches and near-misses")

    def test_a_private_root_outside_ascii_has_no_needle(self):
        # Bytes lowercase only ASCII letters, so a capital E acute in a root would never be
        # found through a needle that spells it.
        signature, = history_audit.private_root_signatures(("Q:/\u00c9tude/a",))
        for text, expected in (("see q:/\u00e9tude/a", True), ("see Q:/\u00c9TUDE/A", True), ("Q:/etude/a", False)):
            self.assertIs(signature.found_in(history_audit.Content(text.encode("utf-8"))), expected, text)

    def test_the_payload_test_rules_out_no_base64_or_whitespace_character(self):
        import string
        allowed = string.ascii_letters + string.digits + "+/="
        for code in range(256):
            char = chr(code)
            ruled_out = history_audit.NOT_BASE64.search(bytes([code])) is not None
            self.assertEqual(ruled_out, code < 128 and char.isprintable() and not char.isspace() and char not in allowed,
                             f"{char!r}")
        # Whitespace of every kind, in any place, does not hide a payload.
        payload = b"QUJD" * (256 * 1024)
        for gap in ("\x1c", "\x0b", "\u0085", "\u2003", "\u2028"):
            data = payload[:9] + gap.encode("utf-8") + payload[9:] + gap.encode("utf-8")
            self.assertIn("HISTORICAL_BLOB_ENCODED_PAYLOAD", [f.code for f in self._blob_findings_bytes(data)])
        for data in (payload[:-1], payload + b"-", payload + b"\xc3\xa9"):
            self.assertNotIn("HISTORICAL_BLOB_ENCODED_PAYLOAD", [f.code for f in self._blob_findings_bytes(data)])

    def test_each_content_signature_is_still_found_through_the_prefilters(self):
        # End to end, the audit must still report each signature from a committed blob.
        bs = chr(92)
        token = "gh" + "p_" + "1" * 36
        tests = {
            "HISTORICAL_BLOB_SECRET": "key " + token + chr(10),
            "HISTORICAL_BLOB_LOCAL_PATH": "see C:" + bs + "Users" + bs + "someone" + bs + "notes.txt" + chr(10),
            "HISTORICAL_BLOB_PRIVATE_REPO": "clone github.com/" + "Jstar269/nakagawa-recomp-history-private" + chr(10),
            "HISTORICAL_BLOB_PRIVATE_VOCABULARY": "run HST" + "_PGD_VKEY_HEX now" + chr(10),
        }
        for code, content in tests.items():
            with self.subTest(code=code):
                self.assertTrue(
                    any(f.code == code for f in self._blob_findings(content)),
                    f"{code} must still be reported",
                )

    def test_ancestor_only_sensitive_blob_is_scanned(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for argv in (("init", "-q"),):
                run_git(argv, cwd=root, check=True, capture_output=True)
            (root / "safe.txt").write_text("safe\n", encoding="utf-8")
            run_git(["add", "safe.txt"], cwd=root, check=True)
            run_git(["commit", "-qm", "safe"], cwd=root, check=True)
            sensitive_fixture = " ".join(("private", "save", "baseline", "capture")) + "\n"
            (root / "private.txt").write_text(sensitive_fixture, encoding="utf-8")
            run_git(["add", "private.txt"], cwd=root, check=True)
            run_git(["commit", "-qm", "temporary"], cwd=root, check=True)
            run_git(["rm", "-q", "private.txt"], cwd=root, check=True)
            run_git(["commit", "-qm", "remove"], cwd=root, check=True)

            findings = history_audit.audit_history_blob_contents(root)
            self.assertTrue(
                any(f.code == "HISTORICAL_BLOB_PRIVATE_VOCABULARY" for f in findings),
                "sensitive content existing only in an ancestor must still fail",
            )


    def _repo_with_removed_blob(self, root, name, text, object_format="sha1"):
        run_git(("init", "-q", "--object-format", object_format), cwd=root, check=True, capture_output=True)
        (root / "safe.txt").write_bytes(b"safe\n")
        run_git(["add", "safe.txt"], cwd=root, check=True)
        run_git(["commit", "-qm", "safe"], cwd=root, check=True)
        (root / name).write_text(text, encoding="utf-8")
        run_git(["add", name], cwd=root, check=True)
        run_git(["commit", "-qm", "temporary"], cwd=root, check=True)
        blob = run_git(["rev-parse", "HEAD:" + name], cwd=root, check=True,
                       capture_output=True, text=True).stdout.strip()
        run_git(["rm", "-q", name], cwd=root, check=True)
        run_git(["commit", "-qm", "remove"], cwd=root, check=True)
        return blob

    def _write_reviewed(self, path, entries):
        import json
        path.write_text(json.dumps({"schema_version": 1, "reviewed": entries}), encoding="utf-8")

    def test_removed_param_sfo_under_another_name(self):
        # The PARAM.SFO header from publish_audit._guest_header_kind, with no game data.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self._repo_with_removed_blob(root, "note.dat", "\0PSF" + "\0" * 40)
            findings = history_audit.audit_history_blob_contents(root, private_roots=())
        self.assertEqual([(f.code, f.path) for f in findings], [("HISTORICAL_BLOB_MAGIC", "note.dat")])
        self.assertIsNone(history_audit._binary_magic(b"note: \0PSF"))

    def test_a_ref_that_names_a_blob_does_not_hide_it(self):
        # Git lists such a blob without a path, whether a commit's tree holds it too or not.
        header = "\0PSF" + "\0" * 40
        for path in ("folder/note.dat", history_audit.NO_TREE_PATH):
            with self.subTest(path=path), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                (root / "folder").mkdir()
                if path == history_audit.NO_TREE_PATH:
                    self._repo_with_removed_blob(root, "other.dat", "other\n")
                    (root / "loose").write_text(header, encoding="utf-8")
                    blob = run_git(["hash-object", "-w", "loose"], cwd=root, check=True,
                                   capture_output=True, text=True).stdout.strip()
                else:
                    blob = self._repo_with_removed_blob(root, path, header)
                run_git(["update-ref", "refs/tags/file", blob], cwd=root, check=True)
                report = history_audit.generate_full_history_audit_report(root, root / "absent.json")
                self.assertEqual([(f["code"], f["commit"], f["path"]) for f in report["findings"]],
                                 [("HISTORICAL_BLOB_MAGIC", "blob:" + blob[:12], path)])
                large = history_audit.audit_large_blobs(root, size_threshold=len(header))
                self.assertIn((blob, path), [(row["sha"], row["path"]) for row in large])

    def _report_rows(self, root):
        report = history_audit.generate_full_history_audit_report(root, root / "absent.json")
        return sorted((f["code"], f["commit"], f["path"]) for f in report["findings"])

    def _tree(self, root, files):
        """A tree with ``files``, by path. ``mktree`` takes names that a file on Windows cannot have."""
        entries, folders = [], {}
        for path, text in files.items():
            folder, separator, rest = path.partition("/")
            if separator:
                folders.setdefault(folder, {})[rest] = text
                continue
            blob = run_git(["hash-object", "-w", "--stdin"], cwd=root, check=True, capture_output=True,
                           input=text.encode("utf-8")).stdout.decode("ascii").strip()
            entries.append(f"100644 blob {blob}\t{path}")
        entries += [f"040000 tree {self._tree(root, inside)}\t{folder}" for folder, inside in folders.items()]
        return run_git(["mktree", "-z"], cwd=root, check=True, capture_output=True,
                       input="\0".join([*entries, ""]).encode("utf-8")).stdout.decode("ascii").strip()

    def test_a_replacement_ref_does_not_hide_an_object(self):
        # `git replace` makes git show another object under the id. The object itself is still in the history.
        header = "\0PSF" + "\0" * 40
        for object_format in ("sha1", "sha256"):
            for replaced in ("blob", "commit"):
                with self.subTest(object_format, replaced=replaced), tempfile.TemporaryDirectory() as tmp:
                    root = Path(tmp)
                    blob = self._repo_with_removed_blob(root, "note.dat", header, object_format)
                    pair = [blob, "HEAD:safe.txt"] if replaced == "blob" else ["HEAD~1", "HEAD~2"]
                    run_git(["replace", *pair], cwd=root, check=True, capture_output=True)
                    self.assertEqual(self._report_rows(root),
                                     [("HISTORICAL_BLOB_MAGIC", "blob:" + blob[:12], "note.dat")])
                    self.assertEqual(
                        [row["sha"] for row in history_audit.audit_large_blobs(root, size_threshold=len(header))], [blob])

    def test_a_tree_that_only_a_ref_names_is_scanned_under_its_own_names(self):
        for object_format in ("sha1", "sha256"):
            for kind in ("ref", "tag", "tag of a tag", "tag and a ref on the file"):
                with self.subTest(object_format, kind=kind), tempfile.TemporaryDirectory() as tmp:
                    root = Path(tmp)
                    self._repo_with_removed_blob(root, "other.dat", "other\n", object_format)
                    # The disc image has the bytes of the committed safe.txt.
                    tree = self._tree(root, {"note.dat": "\0PSF", "folder/disc.iso": "safe\n"})
                    safe, note = (run_git(["rev-parse", name], cwd=root, check=True, capture_output=True,
                                          text=True).stdout.strip() for name in ("HEAD:safe.txt", tree + ":note.dat"))
                    if kind == "ref":
                        run_git(["update-ref", "refs/kept/tree", tree], cwd=root, check=True)
                    else:
                        run_git(["tag", "-am", "a tree", "one", tree], cwd=root, check=True)
                    if kind == "tag of a tag":
                        run_git(["tag", "-am", "a tag", "two", "one"], cwd=root, check=True)
                        run_git(["tag", "-d", "one"], cwd=root, check=True, capture_output=True)
                    elif kind == "tag and a ref on the file":
                        run_git(["update-ref", "refs/tags/file", note], cwd=root, check=True)
                    self.assertEqual(self._report_rows(root), [
                        ("HISTORICAL_BLOB_MAGIC", "blob:" + note[:12], "note.dat"),
                        ("HISTORICAL_PROHIBITED_EXTENSION", "blob:" + safe[:12], "folder/disc.iso")])

    def test_a_name_with_a_line_break_is_reported_whole(self):
        names = ["a\nb/c", "one\rtwo", "one\u2028two", " "]
        for object_format in ("sha1", "sha256"):
            with self.subTest(object_format), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                run_git(["init", "-q", "--object-format", object_format], cwd=root, check=True, capture_output=True)
                tree = self._tree(root, {name: f"\0PSF{index}" for index, name in enumerate(names)})
                commit = run_git(["commit-tree", "-m", "names", tree], cwd=root, check=True, capture_output=True,
                                 text=True).stdout.strip()
                for ref in ("refs/heads/one", "refs/heads/t\u2028wo"):
                    run_git(["update-ref", ref, commit], cwd=root, check=True)
                self.assertEqual(sorted(path for _, _, path in self._report_rows(root)), sorted(names))
                self.assertEqual(history_audit.get_repository_baseline(root)["total_refs"], 2)

    def test_reviewed_blob_is_reported_but_not_a_finding(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "repo"
            root.mkdir()
            fixture = " ".join(("private", "trace", "path")) + "\n"
            blob = self._repo_with_removed_blob(root, "notes.txt", fixture)
            reviewed = Path(tmp) / "reviewed.json"
            self._write_reviewed(reviewed, [{
                "blob": blob, "code": "HISTORICAL_BLOB_PRIVATE_VOCABULARY",
                "path": "notes.txt", "reason": "synthetic fixture"}])
            report = history_audit.generate_full_history_audit_report(root, reviewed)
            self.assertEqual(report["status"], "OK")
            self.assertEqual(report["summary"]["reviewed_findings"], 1)
            accepted = report["reviewed_findings"][0]
            self.assertEqual(accepted["reason"], "synthetic fixture")
            self.assertEqual(accepted["commit"], "blob:" + blob[:12])
            self._write_reviewed(reviewed, [{
                "blob": blob[:12] + "0" * 28, "code": accepted["code"],
                "path": accepted["path"], "reason": "same prefix"}])
            self.assertEqual(history_audit.generate_full_history_audit_report(root, reviewed)["status"], "FAIL")

    def test_reviewed_blob_accepts_its_path_findings(self):
        """A prohibited-extension finding names its blob like a content finding does, so the
        exact-blob review entry accepts it; another blob at the same path stays a finding."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "repo"
            root.mkdir()
            blob = self._repo_with_removed_blob(root, "guest.prx", "synthetic fixture bytes\n")
            findings = [f for f in history_audit.audit_history_tree_paths(root)
                        if f.code == "HISTORICAL_PROHIBITED_EXTENSION"]
            self.assertEqual([f.to_dict()["commit"] for f in findings], ["blob:" + blob[:12]])
            reviewed = Path(tmp) / "reviewed.json"
            self._write_reviewed(reviewed, [{
                "blob": blob, "code": "HISTORICAL_PROHIBITED_EXTENSION",
                "path": "guest.prx", "reason": "synthetic fixture"}])
            report = history_audit.generate_full_history_audit_report(root, reviewed)
            self.assertEqual(report["status"], "OK")
            self.assertEqual(report["summary"]["reviewed_findings"], 1)
            self._write_reviewed(reviewed, [{
                "blob": blob[:12] + "0" * 28, "code": "HISTORICAL_PROHIBITED_EXTENSION",
                "path": "guest.prx", "reason": "different content"}])
            report = history_audit.generate_full_history_audit_report(root, reviewed)
            self.assertEqual(report["status"], "FAIL")

    def test_reviewed_commit_accepts_a_gitlink_path_finding(self):
        """A gitlink under a forbidden prefix took an 8-hex id that no review entry (a
        40-hex commit compared on 12 hex) could ever equal, so it stayed a finding."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "repo"
            root.mkdir()
            run_git(("init", "-q"), cwd=root, check=True, capture_output=True)
            (root / "safe.txt").write_text("safe\n", encoding="utf-8")
            run_git(["add", "safe.txt"], cwd=root, check=True)
            run_git(["commit", "-qm", "safe"], cwd=root, check=True)
            linked = run_git(["rev-parse", "HEAD"], cwd=root, check=True,
                             capture_output=True, text=True).stdout.strip()
            run_git(["update-index", "--add", "--cacheinfo", f"160000,{linked},build/sub"],
                    cwd=root, check=True)
            run_git(["commit", "-qm", "gitlink"], cwd=root, check=True)
            # git log leaves out a submodule that this file asks it to ignore.
            (root / ".gitmodules").write_text('[submodule "sub"]\n\tpath = build/sub\n\tignore = all\n', encoding="utf-8")
            findings = [f for f in history_audit.audit_history_tree_paths(root)
                        if f.code == "HISTORICAL_PATH_PREFIX"]
            self.assertEqual([(f.to_dict()["commit"], f.path) for f in findings], [(linked[:12], "build/sub")])
            reviewed = Path(tmp) / "reviewed.json"
            self._write_reviewed(reviewed, [{
                "commit": linked, "code": "HISTORICAL_PATH_PREFIX",
                "path": "build/sub", "reason": "synthetic fixture"}])
            report = history_audit.generate_full_history_audit_report(root, reviewed)
            self.assertEqual(report["status"], "OK")
            self.assertEqual(report["summary"]["reviewed_findings"], 1)
            self._write_reviewed(reviewed, [{
                "commit": linked[:12] + "0" * 28, "code": "HISTORICAL_PATH_PREFIX",
                "path": "build/sub", "reason": "different commit"}])
            report = history_audit.generate_full_history_audit_report(root, reviewed)
            self.assertEqual(report["status"], "FAIL")

    def test_review_of_one_blob_never_excuses_other_bytes(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "repo"
            root.mkdir()
            fixture = " ".join(("private", "trace", "path")) + "\n"
            self._repo_with_removed_blob(root, "notes.txt", fixture)
            reviewed = Path(tmp) / "reviewed.json"
            self._write_reviewed(reviewed, [{
                "blob": "0" * 40, "code": "HISTORICAL_BLOB_PRIVATE_VOCABULARY",
                "path": "notes.txt", "reason": "different content"}])
            report = history_audit.generate_full_history_audit_report(root, reviewed)
            self.assertEqual(report["status"], "FAIL")
            self.assertEqual(report["summary"]["reviewed_findings"], 0)

    def _repo_with_message(self, root, subject, body):
        run_git(("init", "-q"), cwd=root, check=True, capture_output=True)
        (root / "safe.txt").write_text("safe\n", encoding="utf-8")
        run_git(["add", "safe.txt"], cwd=root, check=True)
        run_git(["commit", "-q", "-m", subject, "-m", body], cwd=root, check=True)
        return run_git(["rev-parse", "HEAD"], cwd=root, check=True,
                       capture_output=True, text=True).stdout.strip()

    def test_commit_body_is_scanned_not_only_the_subject(self):
        """A squash merge copies the PR body into the message; the body reaches history too."""
        root_literal = "Q:/" + "synthetic-private-root"
        user_path = "C:" + chr(92) + "Us" + "ers" + chr(92) + "alice" + chr(92) + "notes"
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            sha = self._repo_with_message(
                root, "clean subject",
                f"Landed from {root_literal}/landings/landing.json and {user_path}.")
            findings = history_audit.audit_history_commit_metadata(
                root, private_roots=(root_literal.upper(),))
        codes = sorted((f.code, f.to_dict()["commit"], f.path) for f in findings)
        self.assertEqual(codes, [
            ("COMMIT_LOG_LOCAL_PATH", sha[:12], "<commit_message>"),
            ("COMMIT_LOG_PRIVATE_ROOT", sha[:12], "<commit_message>"),
        ])

    def test_clean_commit_message_has_no_findings(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self._repo_with_message(root, "clean subject", "A body that names build/ and docs/ only.")
            self.assertEqual(
                history_audit.audit_history_commit_metadata(root, private_roots=("Q:/nowhere",)), [])

    def test_canonical_policy_supplies_private_roots(self):
        roots = history_audit.policy_private_roots(history_audit.ROOT)
        self.assertTrue(roots, "assets/public_source_profile.json must declare private_roots")
        with tempfile.TemporaryDirectory() as tmp:
            self.assertEqual(history_audit.policy_private_roots(Path(tmp)), ())

    def test_reviewed_commit_message_is_reported_but_not_a_finding(self):
        root_literal = "Q:/" + "synthetic-private-root"
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "repo"
            root.mkdir()
            sha = self._repo_with_message(root, "clean subject", f"see {root_literal}/x")
            reviewed = Path(tmp) / "reviewed.json"
            self._write_reviewed(reviewed, [{
                "commit": sha, "code": "COMMIT_LOG_PRIVATE_ROOT",
                "path": "<commit_message>", "reason": "synthetic fixture"}])
            with mock.patch.object(history_audit, "policy_private_roots", return_value=(root_literal,)):
                report = history_audit.generate_full_history_audit_report(root, reviewed)
                self.assertEqual(report["status"], "OK", report["findings"])
                self.assertEqual(report["summary"]["reviewed_findings"], 1)
                self._write_reviewed(reviewed, [{
                    "commit": sha[:12] + "0" * 28, "code": "COMMIT_LOG_PRIVATE_ROOT",
                    "path": "<commit_message>", "reason": "a different commit"}])
                report = history_audit.generate_full_history_audit_report(root, reviewed)
                self.assertEqual(report["status"], "FAIL")

    def test_reviewed_entry_names_exactly_one_object(self):
        with tempfile.TemporaryDirectory() as tmp:
            reviewed = Path(tmp) / "reviewed.json"
            for entry in (
                {"code": "X", "path": "p", "reason": "r"},
                {"blob": "a" * 40, "commit": "b" * 40, "code": "X", "path": "p", "reason": "r"},
                {"commit": "abc", "code": "X", "path": "p", "reason": "r"},
            ):
                with self.subTest(entry=entry):
                    self._write_reviewed(reviewed, [entry])
                    with self.assertRaises(ValueError):
                        history_audit.load_reviewed_findings(reviewed)

    def test_malformed_reviewed_file_fails_closed(self):
        with tempfile.TemporaryDirectory() as tmp:
            reviewed = Path(tmp) / "reviewed.json"
            self._write_reviewed(reviewed, [{"blob": "abc", "code": "X", "path": "p", "reason": "r"}])
            with self.assertRaises(ValueError):
                history_audit.load_reviewed_findings(reviewed)
            self._write_reviewed(reviewed, [{"blob": "a" * 40, "code": "X", "path": "p", "reason": " "}])
            with self.assertRaises(ValueError):
                history_audit.load_reviewed_findings(reviewed)

    def test_plain_title_file_name_is_not_private_vocabulary(self):
        self.assertIsNone(history_audit.PRIVATE_OPERATIONAL_VOCABULARY.search(
            "archive = " + "GAMEDATA" + ".BDL"))
        self.assertIsNotNone(history_audit.PRIVATE_OPERATIONAL_VOCABULARY.search(
            "HST" + "_PGD_VKEY_HEX"))

    def test_real_length_tokens_are_secrets_in_blobs_and_messages(self):
        # A real fine-grained PAT body is 22 characters, an underscore and 59 more; a
        # current Stripe live key runs far past 24. The fixed {80} and {24} counts, each
        # followed by \b, could match neither, so the history gate passed over both.
        tokens = {
            "fine-grained PAT": "github" + "_pat_" + "Q7" * 11 + "_" + "w3" * 29 + "x",
            "long live key": "sk" + "_live_" + "Zt9" * 33,
            "OAuth token": "gh" + "o_" + "N4" * 18,
            "server token": "gh" + "s_" + "k8" * 18,
        }
        for label, token in tokens.items():
            with self.subTest(token=label):
                self.assertTrue(history_audit._has_any(
                    history_audit.SECRETS, history_audit.Content(("value " + token + "\n").encode())))
                self.assertIn("HISTORICAL_BLOB_SECRET",
                              [f.code for f in self._blob_findings("key " + token + "\n")])
                finding = history_audit.HistoryFinding("DEFINITE_SECRET", "X", "c", "p", "saw " + token)
                self.assertNotIn(token[-8:], finding.to_dict()["detail"], "the whole token is redacted")
                with tempfile.TemporaryDirectory() as tmp:
                    root = Path(tmp)
                    self._repo_with_message(root, "clean subject", "body names " + token)
                    codes = [f.code for f in history_audit.audit_history_commit_metadata(
                        root, private_roots=("Q:/nowhere",))]
                self.assertIn("COMMIT_LOG_SECRET", codes)

    def test_escaped_windows_and_unc_paths_are_local_paths(self):
        # JSON, C and Python literals double every backslash. The single-backslash
        # patterns matched none of these, so a committed manifest naming a user's
        # folder passed the gate.
        bs = chr(92)
        escaped = bs * 2
        positives = {
            "json user path": '{"p": "C:' + escaped + "Us" + "ers" + escaped + "someone" + escaped + 'Desktop"}',
            "json legacy profile": '"D:' + escaped + "Documents and Settings" + escaped + 'someone"',
            "json temp dir": '"C:' + escaped + "Windows" + escaped + "Te" + "mp" + escaped + 'build1"',
            "plain unc share": "share = " + escaped + "fileserver" + bs + "share",
        }
        for label, text in positives.items():
            with self.subTest(text=label):
                self.assertIn("HISTORICAL_BLOB_LOCAL_PATH",
                              [f.code for f in self._blob_findings(text + "\n")])
        # The UNC rule matches publish_audit's plain form only: tracked native tests spell
        # synthetic shares and named-pipe device paths as escaped C literals, and a tree
        # publish_audit passes must not fail the full-history gate for them.
        escaped_unc = '{"p": "' + escaped * 2 + "fileserver" + escaped + 'share"}'
        self.assertIsNone(history_audit.UNC_PATH.search(escaped_unc))
        self.assertNotIn("HISTORICAL_BLOB_LOCAL_PATH",
                         [f.code for f in self._blob_findings(escaped_unc + "\n")])
        # An escape sequence in source is not a share.
        for text in ('printf("' + escaped + "n" + escaped + 't");',
                     "r'" + escaped + "w+" + bs + "d'"):
            with self.subTest(text=text):
                self.assertIsNone(history_audit.UNC_PATH.search(text))
        message_path = "C:" + escaped + "Us" + "ers" + escaped + "someone" + escaped + "x"
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self._repo_with_message(root, "clean subject", "copied " + message_path)
            codes = [f.code for f in history_audit.audit_history_commit_metadata(
                root, private_roots=("Q:/nowhere",))]
        self.assertIn("COMMIT_LOG_LOCAL_PATH", codes)

    def test_keys_directory_and_upper_case_key_names_are_forbidden_paths(self):
        # keys/ holds a user's local key constants (AGENTS.md section 5); no prefix,
        # name or extension rule covered it, and a forbidden name in another letter
        # case slipped past the exact comparison.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            run_git(("init", "-q"), cwd=root, check=True, capture_output=True)
            (root / "keys").mkdir()
            (root / "keys" / "console_values.txt").write_text("synthetic\n", encoding="utf-8")
            # Distinct bytes: rev-list names each object once, under one of its paths.
            (root / "PGD_KEYS.TXT").write_text("another synthetic\n", encoding="utf-8")
            run_git(["add", "-A"], cwd=root, check=True)
            run_git(["commit", "-qm", "fixture"], cwd=root, check=True)
            found = sorted((f.code, f.path) for f in history_audit.audit_history_tree_paths(root))
        self.assertIn(("HISTORICAL_PATH_PREFIX", "keys/console_values.txt"), found)
        self.assertIn(("HISTORICAL_GAME_ARTIFACT", "PGD_KEYS.TXT"), found)

    def test_forbidden_path_whose_bytes_sit_elsewhere_is_still_found(self):
        # rev-list --objects names each object once, under the first path it meets. An
        # empty build/x.txt, a .iso copy of an allowed file, or a forbidden name in a
        # later commit with old bytes never showed its forbidden path.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            run_git(("init", "-q"), cwd=root, check=True, capture_output=True)
            (root / "a.txt").write_bytes(b"")
            (root / "build").mkdir()
            (root / "build" / "x.txt").write_bytes(b"")
            (root / "readme.txt").write_bytes(b"same bytes\n")
            (root / "disc.iso").write_bytes(b"same bytes\n")
            run_git(["add", "-A"], cwd=root, check=True)
            run_git(["commit", "-qm", "fixture"], cwd=root, check=True)
            (root / "notes.txt").write_bytes(b"older bytes\n")
            run_git(["add", "-A"], cwd=root, check=True)
            run_git(["commit", "-qm", "second"], cwd=root, check=True)
            run_git(["mv", "notes.txt", "nidseq_mine.txt"], cwd=root, check=True)
            run_git(["commit", "-qm", "rename"], cwd=root, check=True)
            found = {(f.code, f.path) for f in history_audit.audit_history_tree_paths(root)}
            report = history_audit.generate_full_history_audit_report(root, root / "absent.json")
        self.assertIn(("HISTORICAL_PATH_PREFIX", "build/x.txt"), found)
        self.assertIn(("HISTORICAL_PROHIBITED_EXTENSION", "disc.iso"), found)
        self.assertIn(("HISTORICAL_GAME_ARTIFACT", "nidseq_mine.txt"), found)
        self.assertEqual(report["status"], "FAIL")

    def _corrupt_loose_blob(self, root, name):
        blob = run_git(["rev-parse", "HEAD:" + name], cwd=root, check=True,
                       capture_output=True, text=True).stdout.strip()
        loose = root / ".git" / "objects" / blob[:2] / blob[2:]
        loose.chmod(0o644)
        loose.write_bytes(b"not a zlib stream")

    def test_unreadable_blob_fails_the_audit_instead_of_being_skipped(self):
        # cat-file --batch-check reports a corrupt object as "missing" with exit status 0;
        # the scan dropped it and the gate said OK over a blob it never read.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            run_git(("init", "-q"), cwd=root, check=True, capture_output=True)
            for name in ("a.txt", "b.txt", "c.txt"):
                (root / name).write_text(name + " synthetic\n", encoding="utf-8")
            run_git(["add", "-A"], cwd=root, check=True)
            run_git(["commit", "-qm", "fixture"], cwd=root, check=True)
            self.assertEqual(history_audit.audit_history_blob_contents(root), [])
            self._corrupt_loose_blob(root, "b.txt")
            with self.assertRaisesRegex(RuntimeError, "cannot be read"):
                history_audit.audit_history_blob_contents(root)
            with self.assertRaises(RuntimeError):
                history_audit.generate_full_history_audit_report(root, root / "absent.json")

    def test_large_blob_inventory_raises_instead_of_reporting_none(self):
        # Asked without the report's batch-check answer, the size pass swallowed every
        # error and an unreadable object, and reported no large blobs.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            run_git(("init", "-q"), cwd=root, check=True, capture_output=True)
            for name in ("a.txt", "b.txt"):
                (root / name).write_text(name + " synthetic\n", encoding="utf-8")
            run_git(["add", "-A"], cwd=root, check=True)
            run_git(["commit", "-qm", "fixture"], cwd=root, check=True)
            self.assertEqual(len(history_audit.audit_large_blobs(root, size_threshold=1)), 2)
            self._corrupt_loose_blob(root, "b.txt")
            with self.assertRaisesRegex(RuntimeError, "cannot be read"):
                history_audit.audit_large_blobs(root, size_threshold=1)
            listing = history_audit._object_listing(root)
            with mock.patch.object(history_audit.subprocess, "run",
                                   return_value=mock.Mock(returncode=128, stdout=b"", stderr=b"fatal")):
                with self.assertRaisesRegex(RuntimeError, "batch-check failed"):
                    history_audit.audit_large_blobs(root, size_threshold=1, raw_objects=listing)

    def test_blob_scan_memory_is_bounded_by_blob_size(self):
        mib = 1024 * 1024
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            run_git(["init", "-q"], cwd=root, check=True, capture_output=True)
            for revision in range(16):
                # Distinct one-MiB blobs. Only the oldest revision triggers a finding.
                prefix = b"\x7fELF" if revision == 0 else b"data"
                data = prefix + bytes([revision]) + bytes(mib - len(prefix) - 1)
                (root / "payload.dat").write_bytes(data)
                run_git(["add", "payload.dat"], cwd=root, check=True)
                run_git(["commit", "-qm", f"fixture {revision}"], cwd=root, check=True)
            tracemalloc.start()
            try:
                findings = history_audit.audit_history_blob_contents(root, private_roots=())
                _, peak = tracemalloc.get_traced_memory()
            finally:
                tracemalloc.stop()

        self.assertEqual([(f.code, f.path) for f in findings], [("HISTORICAL_BLOB_MAGIC", "payload.dat")])
        self.assertLess(peak, 8 * mib, f"scanning 16 one-MiB blobs allocated {peak:,} bytes at peak")

    def test_incomplete_or_invalid_cat_file_response_fails_the_audit(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            run_git(("init", "-q"), cwd=root, check=True, capture_output=True)
            for name, body in (("a.txt", b"aaa"), ("b.txt", b"bbb")):
                (root / name).write_bytes(body)
            run_git(["add", "-A"], cwd=root, check=True)
            run_git(["commit", "-qm", "fixture"], cwd=root, check=True)
            blobs = history_audit._reachable_blob_ids(root)
            first, second = blobs
            first_frame = f"{first} blob 3\naaa\n".encode("ascii")
            second_header = f"{second} blob 3\n".encode("ascii")
            valid = first_frame + second_header + b"bbb\n"
            real_popen = history_audit.subprocess.Popen

            for response, exit_code, error in (
                (first_frame, 0, f"did not return blob {second}"),
                (first_frame + second_header + b"b", 0, f"returned 1 of 3 bytes of {second}"),
                (valid[:-1], 0, f"omitted the separator after blob {second}"),
                (first_frame + first_frame, 0, f"did not return blob {second}"),
                (valid.replace(second_header, second_header.replace(b" blob ", b" tree ")), 0,
                 f"did not return blob {second}"),
                (valid + b"extra", 0, "returned output past the last requested blob"),
                (valid, 1, "failed: batch fixture error"),
                # A header cut off before its newline is not a header, even with three fields.
                (first_frame + second_header[:-1], 0, f"did not return blob {second}"),
                # An ID that shares only its abbreviation with the request names another object.
                (valid.replace(second_header, second_header.replace(
                    second.encode("ascii"),
                    (second[:7] + ("1" if second[7] == "0" else "0") + second[8:]).encode("ascii"))), 0,
                 f"did not return blob {second}"),
                # A size too large to read is reported as git's fault, not as a crash.
                (first_frame + f"{second} blob 99999999999999999999999\n".encode("ascii"), 0,
                 f"returned an invalid size for {second}"),
            ):
                with self.subTest(error=error):
                    def faulting_popen(argv, *args, response=response, exit_code=exit_code, **kwargs):
                        if list(argv[-2:]) == ["cat-file", "--batch"]:
                            argv = [sys.executable, "-c",
                                    "import sys; sys.stdout.buffer.write(bytes.fromhex(sys.argv[1])); "
                                    "sys.stderr.write('batch fixture error'); sys.exit(int(sys.argv[2]))",
                                    response.hex(), str(exit_code)]
                        return real_popen(argv, *args, **kwargs)

                    with mock.patch.object(history_audit.subprocess, "Popen", side_effect=faulting_popen):
                        with self.assertRaisesRegex(RuntimeError, f"cat-file --batch {error}"):
                            history_audit.audit_history_blob_contents(root)

    def _audit_with_batch_output(self, script):
        """Run the audit on a two-blob repository with ``cat-file --batch`` replaced by ``script``."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            run_git(("init", "-q"), cwd=root, check=True, capture_output=True)
            for name, body in (("a.txt", b"aaa"), ("b.txt", b"bbb")):
                (root / name).write_bytes(body)
            run_git(["add", "-A"], cwd=root, check=True)
            run_git(["commit", "-qm", "fixture"], cwd=root, check=True)
            real_popen = history_audit.subprocess.Popen

            def faulting_popen(argv, *args, **kwargs):
                if list(argv[-2:]) == ["cat-file", "--batch"]:
                    argv = [sys.executable, "-c", script]
                return real_popen(argv, *args, **kwargs)

            with mock.patch.object(history_audit.subprocess, "Popen", side_effect=faulting_popen):
                with self.assertRaisesRegex(RuntimeError, "cat-file --batch did not return blob") as caught:
                    history_audit.audit_history_blob_contents(root)
            return caught.exception

    def test_a_malformed_response_stops_git_instead_of_waiting_for_it(self):
        # Git may still be writing when a bad header ends the read. The audit has to stop
        # it, or the process context waits for a reader that has already given up.
        started = time.monotonic()
        self._audit_with_batch_output(
            "import sys, time; sys.stdout.buffer.write(b'not a header\\n'); sys.stdout.flush(); time.sleep(30)")
        self.assertLess(time.monotonic() - started, 15)

    def test_a_header_read_is_bounded(self):
        # A response with no newline must not be read whole into the header.
        error = self._audit_with_batch_output("import sys; sys.stdout.buffer.write(b'x' * 100000)")
        self.assertLess(len(str(error)), 1000)

    def test_blob_naming_a_private_root_is_a_finding(self):
        # private_roots were checked in commit messages only, so a historical blob naming
        # the private workspace passed the Full-History Audit gate.
        bs = chr(92)
        roots = ("Q:/" + "nsynth", "Q:" + bs + "nsynth")
        positives = {
            "slash": "see Q:/nsynth/private/x\n",
            "backslash": "see Q:" + bs + "NSynth" + bs + "oracle\n",
            "json escaped": '{"p": "q:' + bs * 2 + "nsynth" + bs * 2 + 'logs"}\n',
            "bare": "root is Q:/nsynth.\n",
        }
        for label, text in positives.items():
            with self.subTest(text=label):
                self.assertIn("HISTORICAL_BLOB_PRIVATE_ROOT",
                              [f.code for f in self._blob_findings_bytes(text.encode(), private_roots=roots)])
        negatives = {
            "longer name": "see Q:/nsynthx/y\n",
            "escaped newline": 'printf("eq:' + bs + 'nsynthetic");\n',
        }
        for label, text in negatives.items():
            with self.subTest(text=label):
                self.assertNotIn("HISTORICAL_BLOB_PRIVATE_ROOT",
                                 [f.code for f in self._blob_findings_bytes(text.encode(), private_roots=roots)])
        # The policy file declares the roots; it is the one blob allowed to name them.
        self.assertNotIn("HISTORICAL_BLOB_PRIVATE_ROOT", [
            f.code for f in self._blob_findings_bytes(
                b'{"private_roots": ["Q:/nsynth"]}\n',
                name=history_audit.POLICY_PATH.as_posix(), private_roots=roots)])
        signatures = history_audit.private_root_signatures(roots)
        self.assertEqual(len(signatures), 1, "both spellings of one root are one signature")

    def test_canonical_private_roots_reach_the_blob_scan(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            run_git(("init", "-q"), cwd=root, check=True, capture_output=True)
            (root / "notes.txt").write_text("see Q:/synthroot/a\n", encoding="utf-8")
            run_git(["add", "-A"], cwd=root, check=True)
            run_git(["commit", "-qm", "fixture"], cwd=root, check=True)
            with mock.patch.object(history_audit, "policy_private_roots", return_value=("Q:/synthroot",)):
                report = history_audit.generate_full_history_audit_report(root, root / "absent.json")
        self.assertIn("HISTORICAL_BLOB_PRIVATE_ROOT", [f["code"] for f in report["findings"]])

    def test_wrapped_and_single_line_base64_payloads_are_flagged(self):
        # Standard base64 wraps at 76 columns; the payload check matched only one line.
        import base64
        import random
        payload = random.Random(20261117).randbytes(800 * 1024)
        forms = {
            "wrapped": base64.encodebytes(payload),
            "single line": base64.b64encode(payload) + b"\n",
            "wrapped CRLF": base64.encodebytes(payload).replace(b"\n", b"\r\n"),
        }
        for label, data in forms.items():
            with self.subTest(form=label):
                self.assertGreaterEqual(len(data), 1024 * 1024)
                self.assertIn("HISTORICAL_BLOB_ENCODED_PAYLOAD",
                              [f.code for f in self._blob_findings_bytes(data, name="dump.txt")])
        prose = (b"Ordinary documentation, with punctuation and words.\n" * 21000)
        self.assertNotIn("HISTORICAL_BLOB_ENCODED_PAYLOAD",
                         [f.code for f in self._blob_findings_bytes(prose, name="notes.md")])

    def test_commit_message_runs_the_blob_text_signatures(self):
        # The message pass ran only the user-path, cloud-folder, root and secret checks;
        # a squash-merge body naming a share, a temp folder, the private repository or
        # private vocabulary passed while the same text in a blob was a finding.
        bs = chr(92)
        cases = {
            "COMMIT_LOG_LOCAL_PATH": [
                "copied from " + bs * 2 + "nas" + bs + "captures",
                "staged in C:" + bs + "Windows" + bs + "Te" + "mp" + bs + "run1",
                "wrote /tm" + "p/run1",
            ],
            "COMMIT_LOG_PRIVATE_REPO": ["see github.com/" + "Jstar269/nakagawa-recomp-" + "history-private"],
            "COMMIT_LOG_PRIVATE_VOCABULARY": ["set HST" + "_PGD_VKEY_HEX first"],
        }
        for code, bodies in cases.items():
            for body in bodies:
                with self.subTest(body=body), tempfile.TemporaryDirectory() as tmp:
                    root = Path(tmp)
                    sha = self._repo_with_message(root, "clean subject", body)
                    found = [(f.code, f.to_dict()["commit"]) for f in history_audit.audit_history_commit_metadata(
                        root, private_roots=("Q:/nowhere",))]
                    self.assertIn((code, sha[:12]), found)

if __name__ == "__main__":
    unittest.main()
