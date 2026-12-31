# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Regressions for Python lock snapshot binding in generated SBOMs."""

import contextlib
import hashlib
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import generate_sbom
import json_schema_subset
import nk_cli
import verify_sbom

RELEASE_MANIFEST = ROOT / "assets" / "release_manifest.json"
PY_LOCK = ROOT / "tools" / "requirements-lock.txt"
PY_LOCK_ID = "SPDXRef-File-python-requirements-lock"
PY_LOCK_IDENTITY = "tools/requirements-lock.txt"
# The official SPDX 2.3 JSON schema, vendored byte-identical (third_party/spdx/PROVENANCE.md).
SPDX23_SCHEMA = ROOT / "third_party" / "spdx" / "spdx-schema-2.3.json"


def validate_spdx23(document):
    """Raise ValueError unless ``document`` conforms to the vendored official SPDX 2.3 schema."""
    schema = json.loads(SPDX23_SCHEMA.read_text(encoding="utf-8"))
    json_schema_subset.validate(document, schema, "spdx")


def schema_nodes(schema):
    """Every subschema of ``schema`` that the validator can visit."""
    yield schema
    children = [*schema.get("properties", {}).values(), *schema.get("$defs", {}).values(),
                *schema.get("definitions", {}).values()]
    children += [schema[key] for key in ("items", "additionalProperties", "propertyNames")
                 if isinstance(schema.get(key), dict)]
    for child in children:
        yield from schema_nodes(child)


class BindingFixture(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.tmp_path = Path(self._tmp.name)
        self.lock = self.tmp_path / PY_LOCK_IDENTITY
        self.lock.parent.mkdir(parents=True)
        self.lock.write_bytes(PY_LOCK.read_bytes())

    def parse(self):
        return generate_sbom.parse_lockfiles(self.lock, repo_root=self.tmp_path)

    def generate(self):
        parsed = self.parse()
        manifest = json.loads(RELEASE_MANIFEST.read_text(encoding="utf-8"))
        return generate_sbom.generate_spdx23(
            manifest, parsed["py_packages"],
            lock_files=parsed["lock_files"],
            lock_relationships=parsed["lock_relationships"],
        )

    def verify_with_digests(self, spdx):
        spdx_path = self.tmp_path / "sbom.json"
        spdx_path.write_text(json.dumps(spdx), encoding="utf-8", newline="\n")
        return verify_sbom.verify_sbom_matches(spdx_path, RELEASE_MANIFEST, self.lock)

    def verify(self, spdx):
        errors, _digests = self.verify_with_digests(spdx)
        return errors


class TestStandardsConformantLockBinding(BindingFixture):
    def test_no_custom_root_level_evidence_property(self):
        document = self.generate()
        self.assertNotIn("dependencyLockEvidence", document)
        self.assertEqual(
            set(document) & {"dependencyLockEvidence", "lockEvidence", "lock_evidence"}, set()
        )

    def test_lock_binding_uses_schema_valid_python_file_entry(self):
        document = self.generate()
        entry = next(file for file in document["files"] if file["SPDXID"] == PY_LOCK_ID)
        self.assertEqual(entry["fileName"], PY_LOCK_IDENTITY)
        self.assertEqual(
            entry["checksums"],
            [{"algorithm": "SHA256", "checksumValue": hashlib.sha256(self.lock.read_bytes()).hexdigest()}],
        )
        self.assertEqual(entry["licenseConcluded"], "NOASSERTION")
        self.assertEqual(
            set(entry) - {"SPDXID", "fileName", "checksums", "copyrightText",
                          "licenseConcluded", "licenseInfoInFiles", "comment"}, set()
        )

    def test_lockfile_related_to_root_package_with_dependency_manifest_of(self):
        document = self.generate()
        relationships = {
            (rel["spdxElementId"], rel["relationshipType"], rel["relatedSpdxElement"])
            for rel in document["relationships"]
        }
        self.assertIn((PY_LOCK_ID, "DEPENDENCY_MANIFEST_OF", "SPDXRef-Package-nakagawa-recomp"), relationships)

    def test_generated_document_validates_against_official_spdx23_schema(self):
        validate_spdx23(self.generate())

    def test_non_conforming_document_fails_the_official_spdx23_schema(self):
        cases = {
            "missing spdxVersion": (lambda d: d.pop("spdxVersion"), "missing required property 'spdxVersion'"),
            "extra root field": (lambda d: d.__setitem__("lockEvidence", {}),
                                 "property 'lockEvidence' is not allowed"),
            "empty creators": (lambda d: d["creationInfo"].__setitem__("creators", []),
                               r"spdx\.creationInfo\.creators: array is too short"),
            "unknown relationship type": (
                lambda d: d["relationships"][0].__setitem__("relationshipType", "DEPENDS"),
                r"relationshipType: expected one of"),
        }
        for name, (mutate, message) in cases.items():
            with self.subTest(name):
                document = self.generate()
                mutate(document)
                with self.assertRaisesRegex(ValueError, message):
                    validate_spdx23(document)

    def test_no_machine_local_paths_in_generated_document(self):
        document = self.generate()
        serialized = json.dumps(document)
        self.assertNotIn(str(self.tmp_path), serialized)
        self.assertNotIn(str(self.lock), serialized)
        self.assertNotIn("Temp", serialized.replace("NOASSERTION", ""))
        self.assertEqual([item["fileName"] for item in document["files"]], [PY_LOCK_IDENTITY])

    def test_lock_outside_repo_root_fails_closed(self):
        with tempfile.TemporaryDirectory() as other_root:
            outside = Path(other_root) / "requirements-lock.txt"
            outside.write_bytes(PY_LOCK.read_bytes())
            with self.assertRaises(generate_sbom.LockfileParseError) as ctx:
                generate_sbom.parse_lockfiles(outside, repo_root=self.tmp_path)
        self.assertIn("outside the repository root", str(ctx.exception))

    def test_cross_format_root_version_mismatch_rejected(self):
        parsed = self.parse()
        manifest = json.loads(RELEASE_MANIFEST.read_text(encoding="utf-8"))
        spdx23 = generate_sbom.generate_spdx23(
            manifest, parsed["py_packages"],
            lock_files=parsed["lock_files"],
            lock_relationships=parsed["lock_relationships"],
        )
        cyclonedx = generate_sbom.generate_cyclonedx(manifest, parsed["py_packages"])
        spdx3 = generate_sbom.generate_spdx301(manifest, parsed["py_packages"])

        # Confirm valid documents pass verification
        cdx_valid_path = self.tmp_path / "cyclonedx_valid.json"
        cdx_valid_path.write_text(json.dumps(cyclonedx), encoding="utf-8")
        spdx3_valid_path = self.tmp_path / "spdx3_valid.json"
        spdx3_valid_path.write_text(json.dumps(spdx3), encoding="utf-8")
        self.assertEqual(self.verify(spdx23), [])
        self.assertEqual(
            verify_sbom.verify_additional_sbom_root_versions(spdx3_valid_path, cdx_valid_path, RELEASE_MANIFEST),
            [],
        )

        # Mismatch the root version in each format. The roots are found the way the verifier
        # finds them (by identifier, or by type and name), not by their position in the list.
        spdx23_root = next(p for p in spdx23["packages"] if p.get("SPDXID") == "SPDXRef-Package-nakagawa-recomp")
        spdx23_root["versionInfo"] = "1.2.3-mismatch-spdx"
        cdx_root = next(c for c in cyclonedx["components"]
                        if c.get("type") == "application" and c.get("name") == manifest.get("name"))
        cdx_root["version"] = "4.5.6-mismatch-cdx"
        spdx3_root_id = generate_sbom.spdx3_root_package_id(manifest.get("version"))
        spdx3_root = next(item for item in spdx3["@graph"]
                          if item.get("@id") == spdx3_root_id and item.get("@type") == "spdx:Package")
        spdx3_root["spdx:packageVersion"] = "7.8.9-mismatch-spdx3"

        cdx_bad_path = self.tmp_path / "cyclonedx_bad.json"
        cdx_bad_path.write_text(json.dumps(cyclonedx), encoding="utf-8")
        spdx3_bad_path = self.tmp_path / "spdx3_bad.json"
        spdx3_bad_path.write_text(json.dumps(spdx3), encoding="utf-8")

        spdx_errors = self.verify(spdx23)
        extra_errors = verify_sbom.verify_additional_sbom_root_versions(spdx3_bad_path, cdx_bad_path, RELEASE_MANIFEST)

        self.assertTrue(
            any("SPDX root package version '1.2.3-mismatch-spdx' does not match" in err for err in spdx_errors),
            str(spdx_errors),
        )
        self.assertTrue(
            any("CycloneDX root application version '4.5.6-mismatch-cdx' does not match" in err for err in extra_errors),
            str(extra_errors),
        )
        self.assertTrue(
            any("SPDX 3 root package version '7.8.9-mismatch-spdx3' does not match" in err for err in extra_errors),
            str(extra_errors),
        )


class TestSingleSnapshotNoTOCTOU(BindingFixture):
    def test_parse_and_evidence_share_one_read(self):
        with mock.patch.object(Path, "read_bytes", autospec=True, side_effect=Path.read_bytes) as spy:
            parsed = self.parse()
        reads = [call.args[0] for call in spy.call_args_list]
        self.assertEqual(reads.count(self.lock), 1, reads)
        self.assertEqual(
            parsed["lock_evidence"]["python"]["sha256"],
            hashlib.sha256(PY_LOCK.read_bytes()).hexdigest(),
        )
        self.assertEqual(len(parsed["py_packages"]), 6)

    def test_verification_uses_one_snapshot_for_inventory_and_checksum(self):
        document = self.generate()
        original_read = Path.read_bytes
        counts = {}
        def recording_read(path):
            counts[path] = counts.get(path, 0) + 1
            return original_read(path)
        with mock.patch.object(Path, "read_bytes", autospec=True, side_effect=recording_read):
            errors, _digests = self.verify_with_digests(document)
        self.assertEqual(errors, [], str(errors))
        self.assertEqual(counts.get(self.lock), 1, counts)

    def test_changed_lock_bytes_fail_verification_via_file_entry_checksum(self):
        document = self.generate()
        self.lock.write_text(self.lock.read_text(encoding="utf-8") + "\n# changed bytes\n", encoding="utf-8")
        errors = self.verify(document)
        self.assertTrue(any("lockfile binding evidence mismatch for tools/requirements-lock.txt" in error
                            for error in errors), str(errors))

    def test_missing_files_entries_fail_verification(self):
        document = self.generate()
        del document["files"]
        self.assertTrue(any("no `files` entries" in error for error in self.verify(document)))

    def test_wrong_lockfile_identity_in_files_entry_fails(self):
        document = self.generate()
        document["files"][0]["fileName"] = "somewhere/else/requirements-lock.txt"
        errors = self.verify(document)
        self.assertTrue(any("files entry missing for declared dependency lockfile" in error
                            for error in errors), str(errors))

    def test_missing_dependency_manifest_of_relationship_fails(self):
        document = self.generate()
        document["relationships"] = [
            rel for rel in document["relationships"]
            if not (rel["spdxElementId"] == PY_LOCK_ID
                    and rel["relationshipType"] == "DEPENDENCY_MANIFEST_OF")
        ]
        errors = self.verify(document)
        self.assertTrue(any("missing DEPENDENCY_MANIFEST_OF relationship" in error
                            and PY_LOCK_ID in error for error in errors), str(errors))


class TestExactIdentityVerification(BindingFixture):
    def test_correct_name_with_wrong_version_fails(self):
        document = self.generate()
        package = next(p for p in document["packages"] if p.get("name") == "compiledb")
        package["versionInfo"] = "9.9.9"
        package["externalRefs"][0]["referenceLocator"] = "pkg:pypi/compiledb@9.9.9"
        errors = self.verify(document)
        self.assertTrue(any("compiledb" in error and "missing or under-represented" in error
                            for error in errors), str(errors))

    def test_removing_a_locked_dependency_fails(self):
        document = self.generate()
        document["packages"] = [p for p in document["packages"] if p.get("name") != "compiledb"]
        errors = self.verify(document)
        self.assertTrue(any("pkg:pypi/compiledb@0.10.7" in error
                            and "missing or under-represented" in error for error in errors), str(errors))

    def test_unrelated_package_manager_record_fails_as_extra(self):
        document = self.generate()
        document["packages"].append({
            "SPDXID": "SPDXRef-unrelated", "name": "unrelated", "versionInfo": "1.0",
            "externalRefs": [{"referenceCategory": "PACKAGE-MANAGER", "referenceType": "purl",
                              "referenceLocator": "pkg:pypi/unrelated@1.0"}],
        })
        errors = self.verify(document)
        self.assertTrue(any("Unexpected package-manager package record" in error
                            and "pkg:pypi/unrelated@1.0" in error for error in errors), str(errors))

    def test_over_represented_package_identity_fails(self):
        document = self.generate()
        original = next(p for p in document["packages"] if p.get("name") == "compiledb")
        clone = json.loads(json.dumps(original))
        clone["SPDXID"] = "SPDXRef-duplicate-compiledb"
        document["packages"].append(clone)
        errors = self.verify(document)
        self.assertTrue(any("over-represented" in error and "compiledb" in error for error in errors), str(errors))

    def test_existing_repository_sbom_passes(self):
        parsed = generate_sbom.parse_lockfiles(PY_LOCK, repo_root=ROOT)
        manifest = json.loads(RELEASE_MANIFEST.read_text(encoding="utf-8"))
        document = generate_sbom.generate_spdx23(
            manifest, parsed["py_packages"], lock_files=parsed["lock_files"],
            lock_relationships=parsed["lock_relationships"],
        )
        errors, digests = self.verify_with_digests(document)
        self.assertEqual(errors, [], str(errors))
        self.assertEqual(digests["python"], hashlib.sha256(self.lock.read_bytes()).hexdigest())


class TestCliBinding(unittest.TestCase):
    def test_cli_generation_from_repository_lock_succeeds(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "spdx.json"
            code = generate_sbom.main([
                "--manifest", str(RELEASE_MANIFEST), "--py-lock", str(PY_LOCK),
                "--spdx-out", str(output),
            ])
            self.assertEqual(code, 0)
            self.assertTrue(output.is_file())

    def test_cli_rejects_lock_outside_manifest_declaration(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "spdx.json"
            alternate = Path(directory) / "requirements-lock.txt"
            alternate.write_bytes(PY_LOCK.read_bytes())
            code = generate_sbom.main([
                "--manifest", str(RELEASE_MANIFEST), "--py-lock", str(alternate),
                "--spdx-out", str(output),
            ])
            self.assertEqual(code, 1)
            self.assertFalse(output.exists())

    def test_verify_cli_reports_verified_snapshot_digest(self):
        with tempfile.TemporaryDirectory() as directory:
            sbom = Path(directory) / "spdx.json"
            parsed = generate_sbom.parse_lockfiles(PY_LOCK, repo_root=ROOT)
            manifest = json.loads(RELEASE_MANIFEST.read_text(encoding="utf-8"))
            doc = generate_sbom.generate_spdx23(
                manifest, parsed["py_packages"], lock_files=parsed["lock_files"],
                lock_relationships=parsed["lock_relationships"],
            )
            sbom.write_text(json.dumps(doc), encoding="utf-8")
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                code = verify_sbom.main([
                    "--manifest", str(RELEASE_MANIFEST), "--py-lock", str(PY_LOCK),
                    "--spdx", str(sbom),
                ])
            self.assertEqual(code, 0)
            self.assertIn(hashlib.sha256(PY_LOCK.read_bytes()).hexdigest(), output.getvalue())


def _fake_imports(path):
    """The import table the fixture binaries stand for: the player imports SDL3.dll."""
    return ["SDL3.dll", "KERNEL32.dll"] if path.suffix.lower() == ".exe" else ["KERNEL32.dll"]


class TestRuntimeManifestBinding(unittest.TestCase):
    """The SBOMs carry the SHA-256 bin/runtime-manifest.json records (#324)."""

    def setUp(self):
        import package_notices
        import stage_runtime_dlls
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.root = Path(self._tmp.name)
        self.bin = self.root / "stage" / "bin"
        (self.bin / "THIRD_PARTY_NOTICES").mkdir(parents=True)
        (self.bin / "nakagawa_player.exe").write_bytes(b"MZ player bytes")
        (self.bin / "SDL3.dll").write_bytes(b"MZ sdl3 bytes")
        (self.bin / "SDL3_ttf.dll").write_bytes(b"MZ sdl3_ttf bytes")
        (self.bin / "THIRD_PARTY_NOTICES" / "index.json").write_text(json.dumps({
            "schema_version": 1,
            "components": [{"name": "SDL3", "binary": "SDL3.dll", "version": "3.4.20",
                            "spdx_id": "Zlib", "source_path": "share/licenses/SDL3/LICENSE.txt"},
                           {"name": "SDL3_ttf", "binary": "SDL3_ttf.dll", "version": "3.2.2",
                            "spdx_id": "Zlib", "source_path": "share/licenses/SDL3_ttf/LICENSE.txt"}],
        }), encoding="utf-8")
        stage_runtime_dlls.write_runtime_manifest(self.bin, imports_of=_fake_imports)
        self.sha = {name: hashlib.sha256((self.bin / name).read_bytes()).hexdigest()
                    for name in ("nakagawa_player.exe", "SDL3.dll", "SDL3_ttf.dll")}
        patcher = mock.patch.object(package_notices, "get_binary_imports", _fake_imports)
        patcher.start()
        self.addCleanup(patcher.stop)
        self.out = {"spdx": self.root / "sbom.spdx.json", "spdx3": self.root / "sbom.spdx3.jsonld",
                    "cyclonedx": self.root / "sbom.cyclonedx.json"}

    def generate(self, *extra):
        stderr = io.StringIO()
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(stderr):
            code = generate_sbom.main([
                "--manifest", str(RELEASE_MANIFEST), "--py-lock", str(PY_LOCK),
                "--spdx-out", str(self.out["spdx"]), "--spdx3-out", str(self.out["spdx3"]),
                "--cyclonedx-out", str(self.out["cyclonedx"]), *extra,
            ])
        return code, stderr.getvalue()

    def load(self, kind):
        return json.loads(self.out[kind].read_text(encoding="utf-8"))

    def save(self, kind, document):
        self.out[kind].write_text(json.dumps(document), encoding="utf-8")

    def verify(self):
        stderr = io.StringIO()
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(stderr):
            code = verify_sbom.main([
                "--manifest", str(RELEASE_MANIFEST), "--py-lock", str(PY_LOCK),
                "--spdx", str(self.out["spdx"]), "--spdx3", str(self.out["spdx3"]),
                "--cyclonedx", str(self.out["cyclonedx"]), "--package-dir", str(self.bin),
            ])
        return code, stderr.getvalue()

    def test_all_three_formats_carry_the_manifest_hashes(self):
        code, stderr = self.generate("--package-dir", str(self.bin))
        self.assertEqual(code, 0, stderr)
        spdx = self.load("spdx")
        dll = next(p for p in spdx["packages"] if p["name"] == "SDL3.dll")
        self.assertEqual(dll["checksums"], [{"algorithm": "SHA256", "checksumValue": self.sha["SDL3.dll"]}])
        self.assertEqual(dll["packageFileName"], "bin/SDL3.dll")
        player = next(p for p in spdx["packages"] if p.get("packageFileName") == "bin/nakagawa_player.exe")
        self.assertEqual(player["checksums"],
                         [{"algorithm": "SHA256", "checksumValue": self.sha["nakagawa_player.exe"]}])
        self.assertEqual((player["name"], player["filesAnalyzed"], player["primaryPackagePurpose"]),
                         ("nakagawa_player.exe", False, "APPLICATION"))
        # The player links GPL-3.0-only parts beside the project's GPL-3.0-or-later code.
        self.assertEqual(player["licenseDeclared"], "GPL-3.0-or-later AND GPL-3.0-only")
        relations = {(r["spdxElementId"], r["relationshipType"], r["relatedSpdxElement"])
                     for r in spdx["relationships"]}
        self.assertIn(("SPDXRef-Package-nakagawa-recomp", "GENERATES", player["SPDXID"]), relations)
        # SPDX 2.3 7.8: a package with filesAnalyzed false contains no files.
        self.assertFalse([r for r in relations if r[1] in {"CONTAINS", "CONTAINED_BY"}])
        self.assertEqual([f["fileName"] for f in spdx["files"]], [PY_LOCK_IDENTITY])
        graph = self.load("spdx3")["@graph"]
        dll3 = next(n for n in graph if n.get("spdx:name") == "SDL3.dll")
        self.assertEqual(dll3["spdx:verifiedUsing"][0]["spdx:hashValue"], self.sha["SDL3.dll"])
        player3 = next(n for n in graph if n.get("spdx:name") == "bin/nakagawa_player.exe")
        self.assertEqual(player3["@type"], "spdx:File")
        self.assertEqual(player3["spdx:verifiedUsing"][0]["spdx:hashValue"], self.sha["nakagawa_player.exe"])
        components = self.load("cyclonedx")["components"]
        dllc = next(c for c in components if c["name"] == "SDL3.dll")
        self.assertEqual(dllc["hashes"], [{"alg": "SHA-256", "content": self.sha["SDL3.dll"]}])
        playerc = next(c for c in components if c["name"] == "bin/nakagawa_player.exe")
        self.assertEqual((playerc["type"], playerc["hashes"][0]["content"]),
                         ("file", self.sha["nakagawa_player.exe"]))
        self.assertNotIn(str(self.root), json.dumps([spdx, graph, components]))
        code, stderr = self.verify()
        self.assertEqual(code, 0, stderr)

    def test_bound_document_validates_against_official_spdx23_schema(self):
        self.assertEqual(self.generate("--package-dir", str(self.bin))[0], 0)
        validate_spdx23(self.load("spdx"))

    def test_generation_fails_closed_when_a_binary_no_longer_matches_the_manifest(self):
        (self.bin / "SDL3.dll").write_bytes(b"MZ other sdl3 bytes")
        code, stderr = self.generate("--package-dir", str(self.bin))
        self.assertEqual(code, 1)
        self.assertIn("RUNTIME_FILE_CHANGED", stderr)
        self.assertFalse(any(path.exists() for path in self.out.values()))

    def test_generation_fails_closed_without_a_runtime_manifest(self):
        (self.bin / "runtime-manifest.json").unlink()
        code, stderr = self.generate("--package-dir", str(self.bin))
        self.assertEqual(code, 1)
        self.assertIn("RUNTIME_MANIFEST_MISSING", stderr)

    def test_inventories_must_agree(self):
        shipped = generate_sbom.resolve_shipped_dlls(package_dir=self.bin)
        self.assertEqual([dll["name"] for dll in shipped], ["SDL3.dll", "SDL3_ttf.dll"])
        self.assertEqual(shipped[1]["spdx_id"], "SPDXRef-dll-SDL3-ttf.dll")
        with self.assertRaisesRegex(generate_sbom.RuntimeBindingError,
                                    "SBOM_DLL_UNRECORDED: SDL3.dll, SDL3_ttf.dll"):
            generate_sbom.bind_runtime_manifest(self.bin, [])
        extra = dict(shipped[0], name="SDL3_image.dll", spdx_id="SPDXRef-dll-SDL3-image.dll")
        with self.assertRaisesRegex(generate_sbom.RuntimeBindingError, "SBOM_DLL_NOT_SHIPPED: .*SDL3_image.dll"):
            generate_sbom.bind_runtime_manifest(self.bin, shipped + [extra])

    def test_two_binaries_may_not_share_an_identifier(self):
        import stage_runtime_dlls
        (self.bin / "nakagawa-player.exe").write_bytes(b"MZ other player")
        stage_runtime_dlls.write_runtime_manifest(self.bin, imports_of=_fake_imports)
        with self.assertRaisesRegex(generate_sbom.RuntimeBindingError,
                                    "SBOM_SPDX_ID_COLLISION: .*SPDXRef-exe-nakagawa-player.exe"):
            generate_sbom.bind_runtime_manifest(self.bin, generate_sbom.resolve_shipped_dlls(package_dir=self.bin))

    def test_verification_reads_every_element_of_a_binary_name_and_the_dll_path(self):
        self.assertEqual(self.generate("--package-dir", str(self.bin))[0], 0)
        wrong = "0" * 64
        cases = {
            "cyclonedx": (lambda d: d["components"].append(
                {"type": "application", "name": "SDL3.dll", "hashes": [{"alg": "SHA-256", "content": wrong}]}),
                "SBOM_BINARY_COUNT: CycloneDX SBOM has 2 element(s) for SDL3.dll"),
            "spdx3": (lambda d: d["@graph"].append(
                {"@type": "spdx:Package", "spdx:name": "bin/nakagawa_player.exe"}),
                "SBOM_BINARY_COUNT: SPDX 3 SBOM has 2 element(s) for bin/nakagawa_player.exe"),
            "spdx": (lambda d: next(p for p in d["packages"] if p["name"] == "SDL3.dll").update(
                packageFileName="bin/other.dll"),
                "SBOM_BINARY_NOT_SHIPPED: SPDX 2.3 SBOM names bin/other.dll"),
            "spdx-no-path": (lambda d: next(p for p in d["packages"] if p["name"] == "SDL3.dll").pop(
                "packageFileName"),
                "SBOM_BINARY_NOT_SHIPPED: SPDX 2.3 SBOM names sdl3.dll (no packagefilename)"),
            "cyclonedx-case": (lambda d: d["components"].append(
                {"type": "file", "name": "./BIN/nakagawa_player.exe",
                 "hashes": [{"alg": "SHA-256", "content": wrong}]}),
                "SBOM_BINARY_COUNT: CycloneDX SBOM has 2 element(s) for bin/nakagawa_player.exe"),
        }
        for case, (change, message) in cases.items():
            kind = case.split("-")[0]
            with self.subTest(case=case):
                original = self.load(kind)
                document = json.loads(json.dumps(original))
                change(document)
                self.save(kind, document)
                code, stderr = self.verify()
                self.save(kind, original)
                self.assertEqual(code, 1)
                self.assertIn(message, stderr)
        self.assertEqual(self.verify()[0], 0)

    def test_verification_rejects_an_sbom_without_the_hashes(self):
        self.assertEqual(self.generate()[0], 0)
        code, stderr = self.verify()
        self.assertEqual(code, 1)
        self.assertIn("SBOM_BINARY_COUNT: SPDX 2.3 SBOM has 0 element(s) for SDL3.dll", stderr)
        self.assertIn("SBOM_BINARY_HASH: SPDX 3 SBOM records SHA-256 [] for SDL3.dll", stderr)
        self.assertIn("SBOM_BINARY_COUNT: CycloneDX SBOM has 0 element(s) for bin/nakagawa_player.exe", stderr)

    def test_verification_rejects_a_changed_hash_in_each_format(self):
        self.assertEqual(self.generate("--package-dir", str(self.bin))[0], 0)
        wrong = "0" * 64
        tamper = {
            ("spdx", "SDL3.dll"): lambda d: next(p for p in d["packages"] if p["name"] == "SDL3.dll")
            ["checksums"][0].update(checksumValue=wrong),
            ("spdx", "bin/nakagawa_player.exe"): lambda d: next(
                p for p in d["packages"] if p.get("packageFileName") == "bin/nakagawa_player.exe")
            ["checksums"][0].update(checksumValue=wrong),
            ("spdx3", "SDL3.dll"): lambda d: next(n for n in d["@graph"] if n.get("spdx:name") == "SDL3.dll")
            ["spdx:verifiedUsing"][0].update({"spdx:hashValue": wrong}),
            ("spdx3", "bin/nakagawa_player.exe"): lambda d: next(
                n for n in d["@graph"] if n.get("spdx:name") == "bin/nakagawa_player.exe")
            ["spdx:verifiedUsing"][0].update({"spdx:hashValue": wrong}),
            ("cyclonedx", "SDL3.dll"): lambda d: next(c for c in d["components"] if c["name"] == "SDL3.dll")
            ["hashes"][0].update(content=wrong),
            ("cyclonedx", "bin/nakagawa_player.exe"): lambda d: next(
                c for c in d["components"] if c["name"] == "bin/nakagawa_player.exe")
            ["hashes"][0].update(content=wrong),
        }
        label = {"spdx": "SPDX 2.3", "spdx3": "SPDX 3", "cyclonedx": "CycloneDX"}
        for (kind, binary), change in tamper.items():
            with self.subTest(kind=kind, binary=binary):
                original = self.load(kind)
                document = json.loads(json.dumps(original))
                change(document)
                self.save(kind, document)
                code, stderr = self.verify()
                self.save(kind, original)
                self.assertEqual(code, 1)
                self.assertIn(f"SBOM_BINARY_HASH: {label[kind]} SBOM records SHA-256 ['{wrong}'] for {binary}",
                              stderr)
        self.assertEqual(self.verify()[0], 0)

    def test_verification_rejects_a_duplicated_element(self):
        self.assertEqual(self.generate("--package-dir", str(self.bin))[0], 0)
        document = self.load("spdx")
        player = next(p for p in document["packages"] if p.get("packageFileName") == "bin/nakagawa_player.exe")
        document["packages"].append(dict(player, SPDXID="SPDXRef-exe-copy"))
        self.save("spdx", document)
        code, stderr = self.verify()
        self.assertEqual(code, 1)
        self.assertIn("SBOM_BINARY_COUNT: SPDX 2.3 SBOM has 2 element(s) for bin/nakagawa_player.exe", stderr)

    def test_verification_needs_an_sbom_to_check(self):
        errors = verify_sbom.verify_runtime_binding(self.bin, {"SPDX 2.3": None, "SPDX 3": None,
                                                               "CycloneDX": None})
        self.assertEqual(len(errors), 1)
        self.assertIn("--package-dir needs at least one of", errors[0])

    def test_a_bound_dll_whose_name_is_taken_stops_generation(self):
        manifest = json.loads(RELEASE_MANIFEST.read_text(encoding="utf-8"))
        manifest["components"] = [{"id": "sdl", "name": "SDL3.dll"}]
        shipped, executables = generate_sbom.bind_runtime_manifest(
            self.bin, generate_sbom.resolve_shipped_dlls(package_dir=self.bin))
        with self.assertRaisesRegex(generate_sbom.RuntimeBindingError, "SBOM_DLL_NAME_TAKEN: .*SDL3.dll"):
            generate_sbom.generate_spdx23(manifest, [], shipped_dlls=shipped, shipped_executables=executables)

    def test_verification_rejects_a_binary_the_package_does_not_ship(self):
        self.assertEqual(self.generate("--package-dir", str(self.bin))[0], 0)
        document = self.load("cyclonedx")
        document["components"].append({"type": "library", "name": "extra.dll", "version": "1",
                                       "hashes": [{"alg": "SHA-256", "content": "1" * 64}]})
        self.save("cyclonedx", document)
        code, stderr = self.verify()
        self.assertEqual(code, 1)
        self.assertIn("SBOM_BINARY_NOT_SHIPPED: CycloneDX SBOM names extra.dll", stderr)

    def test_verification_checks_the_package_against_its_manifest_first(self):
        self.assertEqual(self.generate("--package-dir", str(self.bin))[0], 0)
        (self.bin / "stray.dll").write_bytes(b"MZ stray")
        code, stderr = self.verify()
        self.assertEqual(code, 1)
        self.assertIn("RUNTIME_FILE_UNLISTED: stray.dll", stderr)


    def test_the_sbom_lists_exactly_the_media_the_package_holds(self):
        # The packages leave out the website's own clip and pictures (#5987).
        manifest = json.loads(RELEASE_MANIFEST.read_text(encoding="utf-8"))
        media = {component["source_path"]: f"SPDXRef-comp-{component['id']}" for component in manifest["components"]
                 if component.get("source_path", "").startswith("docs/media/")}
        source = self.bin.parent / "source"
        (source / "docs/media").mkdir(parents=True)
        clip, *kept = sorted(media)
        for path in kept:
            (source / path).write_bytes(b"synthetic picture")

        def listed():
            document = self.load("spdx")
            related = {relation["relatedSpdxElement"] for relation in document["relationships"]}
            named = {package["SPDXID"] for package in document["packages"]}
            self.assertEqual(named & set(media.values()), related & set(media.values()))
            return {path for path, spdx_id in media.items() if spdx_id in named}

        self.assertEqual(self.generate("--package-dir", str(self.bin))[0], 0)
        self.assertEqual(listed(), set(kept))
        self.assertEqual(self.verify(), (0, ""))
        optional = "SPDXRef-comp-pgf-font-jpn0"
        self.assertNotIn(optional, {p["SPDXID"] for p in self.load("spdx")["packages"]})
        (self.bin / "font").mkdir()
        (self.bin / "font/jpn0.pgf").touch()
        self.assertIn("SBOM_COMPONENT_UNLISTED", self.verify()[1])
        self.assertEqual(self.generate("--package-dir", str(self.bin))[0], 0)
        named = {p["SPDXID"] for p in self.load("spdx")["packages"]}
        self.assertIn(optional, named)
        for component in manifest["components"]:
            if component.get("relationship") != "OPTIONAL_DEPENDENCY_OF" and component.get("source_path") != clip:
                self.assertIn(f"SPDXRef-comp-{component['id']}", named)
        (self.bin / "font/jpn0.pgf").unlink()
        self.assertIn("SBOM_COMPONENT_NOT_SHIPPED", self.verify()[1])
        # An SBOM written for another layout is refused, in both directions.
        (source / clip).write_bytes(b"synthetic clip")
        code, stderr = self.verify()
        self.assertEqual(code, 1)
        self.assertIn(f"SBOM_MEDIA_UNLISTED: the package holds {clip}", stderr)
        self.assertEqual(self.generate("--package-dir", str(self.bin))[0], 0)
        self.assertEqual(listed(), set(media))
        (source / clip).unlink()
        code, stderr = self.verify()
        self.assertEqual(code, 1)
        self.assertIn(f"SBOM_MEDIA_NOT_SHIPPED: SPDX 2.3 SBOM lists {clip}", stderr)


class TestDeclaredLockEnforcement(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.root = Path(self._tmp.name)
        self.manifest_path = self.root / "assets" / "release_manifest.json"
        self.manifest_path.parent.mkdir()
        self.lock = self.root / PY_LOCK_IDENTITY
        self.lock.parent.mkdir()
        self.lock.write_bytes(PY_LOCK.read_bytes())
        self.manifest = json.loads(RELEASE_MANIFEST.read_text(encoding="utf-8"))
        self.manifest["lockfiles"] = {"python": PY_LOCK_IDENTITY}
        self.write_manifest()

    def write_manifest(self):
        self.manifest_path.write_text(json.dumps(self.manifest), encoding="utf-8")

    def test_declared_python_lock_succeeds(self):
        self.assertEqual(generate_sbom.resolve_declared_lockfile(self.manifest, self.manifest_path), self.lock.resolve())

    def test_web_lock_declaration_is_rejected(self):
        self.manifest["lockfiles"]["npm"] = "interface/package-lock.json"
        with self.assertRaises(generate_sbom.LockfileParseError):
            generate_sbom.resolve_declared_lockfile(self.manifest, self.manifest_path)

    def test_escaping_lock_declaration_is_rejected(self):
        self.manifest["lockfiles"]["python"] = "../outside/requirements-lock.txt"
        with self.assertRaises(generate_sbom.LockfileParseError):
            generate_sbom.resolve_declared_lockfile(self.manifest, self.manifest_path)

    def test_missing_or_non_string_lock_declaration_is_rejected(self):
        for lockfiles in ({}, {"python": 42}):
            with self.subTest(lockfiles=lockfiles), self.assertRaises(generate_sbom.LockfileParseError):
                generate_sbom.resolve_declared_lockfile({"lockfiles": lockfiles}, self.manifest_path)

    def test_declared_but_missing_lockfile_is_rejected(self):
        self.lock.unlink()
        with self.assertRaises(generate_sbom.LockfileParseError):
            generate_sbom.resolve_declared_lockfile(self.manifest, self.manifest_path)


class TestSchemaValidatorSubset(unittest.TestCase):
    """The shared JSON Schema subset (tools/json_schema_subset.py) checks every keyword of the vendored
    SPDX 2.3 schema and of the bring-up report schema."""

    def test_vendored_spdx23_schema_uses_only_enforced_keywords(self):
        schema = json.loads(SPDX23_SCHEMA.read_text(encoding="utf-8"))
        self.assertEqual(schema["title"], "SPDX 2.3")
        for node in schema_nodes(schema):
            self.assertLessEqual(set(node), json_schema_subset.SUPPORTED_KEYWORDS)
        json_schema_subset.SchemaValidator(schema)  # builds: every keyword in every branch is enforced

    def test_min_and_max_items_are_enforced(self):
        validator = json_schema_subset.SchemaValidator({"type": "array", "minItems": 1, "maxItems": 2})
        validator.validate(["a"], "list")
        validator.validate(["a", "b"], "list")
        with self.assertRaisesRegex(ValueError, r"^list: array is too short$"):
            validator.validate([], "list")
        with self.assertRaisesRegex(ValueError, r"^list: array is too long$"):
            validator.validate(["a", "b", "c"], "list")

    def test_unknown_keyword_is_refused_not_ignored(self):
        with self.assertRaisesRegex(json_schema_subset.UnsupportedKeywordError, "keyword 'multipleOf'"):
            json_schema_subset.validate(4, {"type": "integer", "multipleOf": 3}, "count")
        nested = {"type": "object", "properties": {"name": {"type": "string", "format": "uri"}}}
        with self.assertRaisesRegex(json_schema_subset.UnsupportedKeywordError,
                                    r"^#/properties/name: unsupported JSON Schema keyword 'format'"):
            json_schema_subset.validate({"name": "x"}, nested, "doc")

    def test_bringup_schema_uses_only_enforced_keywords(self):
        schema = json.loads(nk_cli.BRINGUP_SCHEMA_PATH.read_text(encoding="utf-8"))
        for node in schema_nodes(schema):
            self.assertLessEqual(set(node), json_schema_subset.SUPPORTED_KEYWORDS)
        json_schema_subset.SchemaValidator(schema)


if __name__ == "__main__":
    unittest.main()
