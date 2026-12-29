# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

from contextlib import redirect_stderr, redirect_stdout
from email.message import Message
import hashlib
import importlib.metadata
import io
import os
import json
from pathlib import Path
import re
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import generate_sbom
import nk_doctor_checks
import record_toolchain
import verify_sbom
import vulkan_sdk
from typing import Any


class TestSBOMTooling(unittest.TestCase):
    def test_toolchain_candidate_identity_binds_commit_and_manifest_bytes(self):
        manifest_path = generate_sbom.ROOT / "assets" / "release_manifest.json"
        identity = record_toolchain._candidate_identity(generate_sbom.ROOT)
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        self.assertRegex(identity["commit"], r"^[0-9a-f]{40,64}$")
        self.assertIsInstance(identity["working_tree_clean"], bool)
        self.assertEqual(identity["manifest_version"], manifest["version"])
        self.assertEqual(
            identity["manifest_sha256"],
            hashlib.sha256(manifest_path.read_bytes()).hexdigest(),
        )

    def test_toolchain_clean_candidate_requirement_fails_closed(self):
        dirty = {"commit": "a" * 40, "working_tree_clean": False}
        with mock.patch.object(record_toolchain, "_candidate_identity", return_value=dirty):
            with self.assertRaisesRegex(RuntimeError, "has tracked or untracked changes"):
                record_toolchain.record_observed_toolchain(require_clean_tree=True)

    def test_toolchain_file_hash_is_exact(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            tool = Path(temp_dir) / "tool.bin"
            tool.write_bytes(b"abc")
            self.assertEqual(
                record_toolchain._sha256_file(tool),
                "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
            )

    def test_parse_python_lockfile(self):
        packages = generate_sbom.parse_python_lockfile(
            generate_sbom.ROOT / "tools" / "requirements-lock.txt")
        self.assertEqual(len(packages), 6)
        self.assertEqual(packages[0]["name"], "compiledb")
        self.assertEqual(packages[0]["version"], "0.10.7")
        self.assertEqual(
            packages[0]["sha256"],
            "4c07cbb37b105951218e52e00fc4a8211fafc5f7eb7821d0a33c4225d7b28ecf",
        )
        self.assertEqual(len(packages[0]["declared_sha256"]), 2)
        self.assertEqual(len(packages[1]["declared_sha256"]), 18)
        by_name = {package["name"]: package for package in packages}
        # The coverage measurement pins its own closure the same way the other tools
        # do: every published wheel and the sdist, for the exact release.
        self.assertEqual(by_name["coverage"]["version"], "7.18.0")
        self.assertEqual(len(by_name["coverage"]["declared_sha256"]), 119)
        # License resolution reads installed dist metadata for the exact pins
        # (generate_sbom._resolve_python_package_license).  CI installs
        # tools/requirements-lock.txt into the test interpreter; a different
        # interpreter (e.g. a mingw/MSYS2 python selected via PATH) has its own
        # site-packages and cannot resolve these licenses at all.
        missing = []
        for pkg in packages:
            try:
                importlib.metadata.metadata(pkg["name"])
            except importlib.metadata.PackageNotFoundError:
                missing.append(pkg["name"])
        if missing:
            self.skipTest(
                "license resolution requires the locked packages installed in the "
                f"running interpreter ({sys.executable}); missing: {', '.join(missing)}"
            )
        self.assertEqual(packages[0]["license"], "GPL-3.0-or-later")
        self.assertEqual(packages[1]["license"], "MIT")
        for pkg in packages:
            self.assertNotIn(pkg["license"], {"NOASSERTION", "UNKNOWN", "unspecified"})

    def test_shipped_dlls_appear_in_sboms_with_licenses(self):
        manifest_data = {
            "name": "nakagawa-recomp",
            "version": "0.1.0",
            "license": "GPL-3.0-or-later",
            "description": "Test App",
            "components": [],
        }
        py_pkgs = []
        with tempfile.TemporaryDirectory() as tmpdir:
            pkg_dir = Path(tmpdir)
            (pkg_dir / "SDL3.dll").write_bytes(b"dummy-sdl3")
            notices_dir = pkg_dir / "THIRD_PARTY_NOTICES"
            notices_dir.mkdir()
            (notices_dir / "index.json").write_text(json.dumps({
                "schema_version": 1,
                "components": [
                    {
                        "name": "SDL3",
                        "binary": "SDL3.dll",
                        "version": "3.4.12",
                        "spdx_id": "Zlib",
                        "source_path": "share/licenses/SDL3/LICENSE.txt",
                    }
                ]
            }), encoding="utf-8")

            shipped = generate_sbom.resolve_shipped_dlls(package_dir=pkg_dir, manifest_data=manifest_data)
            self.assertEqual(len(shipped), 1)
            self.assertEqual(shipped[0]["name"], "SDL3.dll")
            self.assertEqual(shipped[0]["license"], "Zlib")

            spdx23 = generate_sbom.generate_spdx23(manifest_data, py_pkgs, shipped_dlls=shipped)
            spdx_names = {p["name"]: p.get("licenseConcluded") for p in spdx23["packages"]}
            self.assertIn("SDL3.dll", spdx_names)
            self.assertEqual(spdx_names["SDL3.dll"], "Zlib")

            spdx301 = generate_sbom.generate_spdx301(manifest_data, py_pkgs, shipped_dlls=shipped)
            graph_names = {node.get("spdx:name"): node.get("spdx:concludedLicense") for node in spdx301["@graph"]}
            self.assertIn("SDL3.dll", graph_names)
            self.assertEqual(graph_names["SDL3.dll"], "http://spdx.org/licenses/Zlib")

            cyclonedx = generate_sbom.generate_cyclonedx(manifest_data, py_pkgs, shipped_dlls=shipped)
            cdx_names = {c["name"]: c["licenses"][0] for c in cyclonedx["components"] if "licenses" in c}
            self.assertIn("SDL3.dll", cdx_names)
            self.assertEqual(cdx_names["SDL3.dll"], {"license": {"id": "Zlib"}})
            # The package itself declares an expression; a DLL keeps its own licence.
            self.assertEqual(cdx_names["nakagawa-recomp"],
                             {"expression": "GPL-3.0-or-later AND GPL-3.0-only"})
            self.assertEqual(graph_names["nakagawa-recomp"], "GPL-3.0-or-later AND GPL-3.0-only")
            self.assertEqual(spdx_names["nakagawa-recomp"], "GPL-3.0-or-later AND GPL-3.0-only")

    def test_manifest_only_sbom_merges_all_inventory_dlls_with_manifest_overrides(self):
        import package_notices

        manifest_data = json.loads(
            (generate_sbom.ROOT / "assets" / "release_manifest.json").read_text(
                encoding="utf-8"
            )
        )
        inventory = package_notices.load_component_inventory()
        expected_names = set(inventory["native"]["dlls"])
        expected_names.update(
            record["dll"]
            for record in inventory["native"].get("host_resolved_components", [])
            if record.get("dll")
        )

        with mock.patch.object(package_notices, "resolve_toolchain_root", return_value=None):
            shipped = generate_sbom.resolve_shipped_dlls(manifest_data=manifest_data)

        by_name = {component["name"]: component for component in shipped}
        self.assertEqual(
            {name.lower() for name in by_name},
            {name.lower() for name in expected_names},
        )
        self.assertNotIn(">=", by_name["SDL3.dll"]["version"])
        self.assertEqual(by_name["SDL3.dll"]["version"], "NOASSERTION")
        # The release manifest's sdl3-runtime row replaces the inventory record, so its licence
        # must name everything the inventory records for SDL3.dll (zlib, yuv2rgb's and hidapi's BSD).
        self.assertEqual(by_name["SDL3.dll"]["license"], inventory["native"]["dlls"]["sdl3.dll"]["spdx_id"])

    def test_python_license_classifier_does_not_guess_lgpl_or_agpl_as_gpl(self):
        classifiers = (
            "License :: OSI Approved :: GNU Lesser General Public License v3 or later (LGPLv3+)",
            "License :: OSI Approved :: GNU Lesser General Public License v3 (LGPLv3)",
            "License :: OSI Approved :: GNU Affero General Public License v3 or later (AGPLv3+)",
        )
        for classifier in classifiers:
            metadata = Message()
            metadata["Classifier"] = classifier
            with self.subTest(classifier=classifier), \
                    mock.patch.object(generate_sbom, "recorded_python_package_licenses", return_value={}), \
                    mock.patch.object(importlib.metadata, "metadata", return_value=metadata):
                self.assertEqual(
                    generate_sbom._resolve_python_package_license("synthetic-package"),
                    "NOASSERTION",
                )
        metadata = Message()
        metadata["Classifier"] = (
            "License :: OSI Approved :: GNU General Public License v3 or later (GPLv3+)"
        )
        with mock.patch.object(generate_sbom, "recorded_python_package_licenses", return_value={}), \
                mock.patch.object(importlib.metadata, "metadata", return_value=metadata):
            self.assertEqual(
                generate_sbom._resolve_python_package_license("synthetic-package"),
                "GPL-3.0-or-later",
            )

    def test_python_package_spdx_id_slugs_underscores(self):
        digest = "a" * 64
        with tempfile.TemporaryDirectory() as temp:
            lock = Path(temp) / "requirements-lock.txt"
            lock.write_text(f"typing_extensions==4.12.2 --hash=sha256:{digest}\n", encoding="utf-8")
            artifact_metadata = {
                ("typing-extensions", "4.12.2"): [{
                    "filename": "typing_extensions-4.12.2-py3-none-any.whl",
                    "sha256": digest,
                    "url": "https://files.example.invalid/typing_extensions.whl",
                }],
            }
            with mock.patch.object(
                generate_sbom, "recorded_python_package_licenses", return_value={"typing-extensions": "MIT"}
            ):
                packages = generate_sbom.parse_python_lockfile(lock, artifact_metadata)

        self.assertEqual(packages[0]["spdx_id"], "SPDXRef-pip-typing-extensions-4.12.2")

    def test_python_lock_loads_recorded_license_map_once(self):
        first, second = "a" * 64, "b" * 64
        with tempfile.TemporaryDirectory() as temp:
            lock = Path(temp) / "requirements-lock.txt"
            lock.write_text(
                f"typing_extensions==4.12.2 --hash=sha256:{first}\n"
                f"other_package==1.2.3 --hash=sha256:{second}\n",
                encoding="utf-8",
            )
            artifact_metadata = {
                ("typing-extensions", "4.12.2"): [{
                    "filename": "typing_extensions-4.12.2-py3-none-any.whl",
                    "sha256": first,
                    "url": "https://files.example.invalid/typing_extensions.whl",
                }],
                ("other-package", "1.2.3"): [{
                    "filename": "other_package-1.2.3-py3-none-any.whl",
                    "sha256": second,
                    "url": "https://files.example.invalid/other_package.whl",
                }],
            }
            with mock.patch.object(
                generate_sbom,
                "recorded_python_package_licenses",
                return_value={"typing-extensions": "MIT", "other-package": "BSD-3-Clause"},
            ) as license_map:
                packages = generate_sbom.parse_python_lockfile(lock, artifact_metadata)

        self.assertEqual([package["license"] for package in packages], ["MIT", "BSD-3-Clause"])
        license_map.assert_called_once_with()

    def test_shipped_dll_inventory_caches_toolchain_root_and_package_versions(self):
        import package_notices

        with tempfile.TemporaryDirectory() as temp:
            package_dir = Path(temp) / "package"
            package_dir.mkdir()
            # Two DLLs of one MSYS2 package: the second reuses the first one's version lookup.
            for name in ("libbrotlicommon.dll", "libbrotlidec.dll"):
                (package_dir / name).write_bytes(b"synthetic runtime DLL")
            toolchain_root = Path(temp) / "ucrt64"
            with mock.patch.object(
                package_notices, "resolve_toolchain_root", return_value=toolchain_root
            ) as resolve_root, mock.patch.object(
                package_notices, "installed_package_version", return_value="1.2.0-1"
            ) as installed_version:
                shipped = generate_sbom.resolve_shipped_dlls(package_dir=package_dir)

        self.assertEqual({item["name"] for item in shipped},
                         {"libbrotlicommon.dll", "libbrotlidec.dll"})
        resolve_root.assert_called_once_with()
        installed_version.assert_called_once_with(toolchain_root, "brotli")

    def test_ruff_lock_matches_pre_commit_pin(self):
        lock_text = (generate_sbom.ROOT / "tools" / "requirements-lock.txt").read_text(
            encoding="utf-8")
        lock_match = re.search(r"(?m)^ruff==([0-9A-Za-z_.-]+)", lock_text)
        self.assertIsNotNone(lock_match)
        pre_commit_text = (generate_sbom.ROOT / ".pre-commit-config.yaml").read_text(
            encoding="utf-8")
        pre_commit_match = re.search(
            r"(?m)^  - repo: https://github[.]com/astral-sh/ruff-pre-commit\n"
            r"    rev: [0-9a-f]{40} # v([0-9]+[.][0-9]+[.][0-9]+)$",
            pre_commit_text,
        )
        self.assertIsNotNone(pre_commit_match)
        self.assertEqual(lock_match.group(1), pre_commit_match.group(1))

    def test_every_remote_pre_commit_repository_is_pinned_to_a_commit_sha(self):
        # A tag can be moved to other code after review; a 40-hex commit cannot. The comment
        # names the release the SHA was taken from, which Dependabot reads and updates.
        pre_commit_text = (generate_sbom.ROOT / ".pre-commit-config.yaml").read_text(
            encoding="utf-8")
        repos = re.findall(r"(?m)^  - repo: (\S+)\n(?:    rev: (.*)\n)?", pre_commit_text)
        remote = [(repo, rev) for repo, rev in repos if repo not in {"local", "meta"}]
        self.assertTrue(remote)
        for repo, rev in remote:
            with self.subTest(repo=repo):
                self.assertRegex(rev, r"\A[0-9a-f]{40} # v[0-9]+(?:[.][0-9]+)*\Z")

    def test_generate_spdx23_and_cyclonedx(self):
        manifest_data = {
            "name": "nakagawa-recomp",
            "version": "0.1.0",
            "license": "GPL-3.0-or-later",
            "description": "Test App",
            "components": [
                {"id": "sdl3-runtime", "name": "SDL3 Runtime", "license": "Zlib"}
            ]
        }
        py_pkgs = generate_sbom.parse_python_lockfile(
            generate_sbom.ROOT / "tools" / "requirements-lock.txt")[:1]

        spdx = generate_sbom.generate_spdx23(manifest_data, py_pkgs)
        self.assertEqual(spdx["spdxVersion"], "SPDX-2.3")
        self.assertEqual(spdx["name"], "nakagawa-recomp-sbom")
        pkg_names = {p["name"] for p in spdx["packages"]}
        self.assertIn("nakagawa-recomp", pkg_names)
        self.assertIn("SDL3 Runtime", pkg_names)
        self.assertIn("compiledb", pkg_names)

        cyclonedx = generate_sbom.generate_cyclonedx(manifest_data, py_pkgs)
        self.assertEqual(cyclonedx["bomFormat"], "CycloneDX")
        self.assertEqual(cyclonedx["specVersion"], "1.5")
        self.assertGreater(len(cyclonedx["components"]), 1)

    def test_verify_release_locks_and_sbom(self):
        manifest_path = generate_sbom.ROOT / "assets" / "release_manifest.json"
        py_lock_path = generate_sbom.ROOT / "tools" / "requirements-lock.txt"

        errors = verify_sbom.verify_release_locks(manifest_path)
        self.assertEqual(errors, [], f"Release locks verification failed: {errors}")

        manifest_data = json.loads(manifest_path.read_text(encoding="utf-8"))
        # Build from one snapshot with standards-conformant lock evidence.
        parsed = generate_sbom.parse_lockfiles(py_lock_path, repo_root=generate_sbom.ROOT)
        py_pkgs = parsed["py_packages"]
        spdx = generate_sbom.generate_spdx23(
            manifest_data, py_pkgs,
            lock_files=parsed["lock_files"],
            lock_relationships=parsed["lock_relationships"],
        )

        with tempfile.NamedTemporaryFile(mode="w", suffix=".json", delete=False, encoding="utf-8") as tmp:
            json.dump(spdx, tmp)
            spdx_path = Path(tmp.name)
        try:
            match_errors, _digests = verify_sbom.verify_sbom_matches(spdx_path, manifest_path, py_lock_path)
            self.assertEqual(match_errors, [], f"SPDX verification failed: {match_errors}")
        finally:
            spdx_path.unlink(missing_ok=True)

    def test_manifest_declares_only_the_native_python_tooling(self):
        manifest = json.loads((generate_sbom.ROOT / "assets" / "release_manifest.json").read_text(
            encoding="utf-8"))
        self.assertEqual(set(manifest["lockfiles"]), {"python"})
        self.assertFalse((generate_sbom.ROOT / "interface").exists())

    def test_provenance_family_inventory_is_independent_and_fail_closed(self):
        data = json.loads((generate_sbom.ROOT / "assets" / "release_manifest.json").read_text(encoding="utf-8"))
        errors = verify_sbom.verify_provenance_families(data)
        self.assertEqual(errors, [])

        mutated = json.loads(json.dumps(data))
        mutated["provenance_families"] = [
            family for family in mutated["provenance_families"] if family["id"] != "vfpu"
        ]
        self.assertTrue(
            any("provenance family missing: vfpu" in error
                for error in verify_sbom.verify_provenance_families(mutated))
        )

        py_pkgs = generate_sbom.parse_python_lockfile(generate_sbom.ROOT / "tools" / "requirements-lock.txt")
        sbom = generate_sbom.generate_spdx23(data, py_pkgs)
        sbom["packages"] = [
            package for package in sbom["packages"]
            if package.get("name") != "PPSSPP-origin VFPU lookup tables"
        ]
        with tempfile.NamedTemporaryFile(mode="w", suffix=".json", delete=False, encoding="utf-8") as tmp:
            json.dump(sbom, tmp)
            sbom_path = Path(tmp.name)
        try:
            errors, _digests = verify_sbom.verify_sbom_matches(
                sbom_path,
                generate_sbom.ROOT / "assets" / "release_manifest.json",
                generate_sbom.ROOT / "tools" / "requirements-lock.txt",
            )
            self.assertTrue(any("VFPU lookup tables missing" in error for error in errors))
        finally:
            sbom_path.unlink(missing_ok=True)


class TestPythonArtifactHashVerification(unittest.TestCase):
    METADATA_PATH = generate_sbom.ROOT / "assets" / "pypi_tool_metadata_2026-09-25.json"
    COMPILEDB_WHEEL_HASH = "4c07cbb37b105951218e52e00fc4a8211fafc5f7eb7821d0a33c4225d7b28ecf"
    OLD_RUFF_HASH = "7f9c8f2b3c1d4e5f6a7b8c9d0e1f2a3b4c5d6e7f8a9b0c1d2e3f4a5b6c7d8e9f"

    def _metadata(self) -> dict:
        returned: dict[str, Any] = json.loads(self.METADATA_PATH.read_text(encoding="utf-8"))
        return returned

    def _parse(self, text: str) -> list[dict]:
        with tempfile.NamedTemporaryFile(mode="w", suffix=".txt", delete=False, encoding="utf-8") as tmp:
            tmp.write(text)
            tmp_path = Path(tmp.name)
        try:
            returned: list[dict[str, Any]] = generate_sbom.parse_python_lockfile(tmp_path)
            return returned
        finally:
            tmp_path.unlink(missing_ok=True)

    def test_source_retrieval_date_cannot_predate_the_snapshot(self):
        document = {
            "schema_version": 1,
            "retrieved_utc": "2026-09-25",
            "sources": [{
                "url": "https://pypi.org/pypi/ruff/0.16.9/json",
                "name": "ruff",
                "version": "0.16.9",
                "retrieved_utc": "2026-09-24",
                "artifacts": [{"filename": "ruff-0.16.9.tar.gz", "sha256": "0" * 64}],
            }],
        }
        with self.assertRaisesRegex(generate_sbom.LockfileParseError, "predates"):
            generate_sbom._parse_pypi_release_index(document, "test")
        document["sources"][0]["retrieved_utc"] = "2026-09-30"
        generate_sbom._parse_pypi_release_index(document, "test")
        document["sources"][0]["retrieved_utc"] = "30-09-2026"
        with self.assertRaises(generate_sbom.LockfileParseError):
            generate_sbom._parse_pypi_release_index(document, "test")

    def test_repository_lock_matches_every_trusted_artifact(self):
        packages = generate_sbom.parse_python_lockfile(
            generate_sbom.ROOT / "tools" / "requirements-lock.txt")
        metadata = self._metadata()
        self.assertEqual(metadata["retrieved_utc"], "2026-09-25")
        ruff_source = next(s for s in metadata["sources"] if s["name"] == "ruff")
        self.assertEqual(ruff_source["retrieved_utc"], "2026-12-21")
        # A source added after the document snapshot records its own retrieval date.
        coverage_source = next(s for s in metadata["sources"] if s["name"] == "coverage")
        self.assertEqual(coverage_source["retrieved_utc"], "2026-12-21")
        self.assertEqual(
            [source["url"] for source in metadata["sources"]],
            [
                "https://pypi.org/pypi/bashlex/0.18/json",
                "https://pypi.org/pypi/click/8.5.1/json",
                "https://pypi.org/pypi/cmake/4.5.2/json",
                "https://pypi.org/pypi/compiledb/0.10.7/json",
                "https://pypi.org/pypi/coverage/7.18.0/json",
                "https://pypi.org/pypi/ruff/0.17.8/json",
            ],
        )
        # PyPI's canonical names differ in case from the lock's (Jinja2, MarkupSafe,
        # Pygments); the lock and the metadata are matched by the normalized name.
        sources = {
            generate_sbom._normalize_python_name(source["name"]): source
            for source in metadata["sources"]
        }
        self.assertEqual(sum(len(source["artifacts"]) for source in sources.values()), 162)
        self.assertEqual(
            [package["name"] for package in packages],
            [
                "compiledb",
                "ruff",
                "click",
                "bashlex",
                "coverage",
                "cmake",
            ],
        )
        for package in packages:
            expected = {
                artifact["sha256"]
                for artifact in sources[generate_sbom._normalize_python_name(package["name"])]["artifacts"]
            }
            self.assertEqual(set(package["declared_sha256"]), expected)
            self.assertEqual(set(package["verified_sha256"]), expected)

    def test_declared_hash_matching_no_artifact_fails(self):
        text = (
            "compiledb==0.10.7 "
            f"--hash=sha256:{self.COMPILEDB_WHEEL_HASH} "
            f"--hash=sha256:{'f' * 64}\n"
        )
        with self.assertRaises(generate_sbom.LockfileParseError) as ctx:
            self._parse(text)
        self.assertIn("matches no trusted artifact", str(ctx.exception))

    def test_missing_hash_fails(self):
        with self.assertRaises(generate_sbom.LockfileParseError) as ctx:
            self._parse("compiledb==0.10.7\n")
        self.assertIn("has no SHA-256 hashes", str(ctx.exception))

    def test_malformed_hash_fails(self):
        text = f"compiledb==0.10.7 --hash=sha256:{'A' * 64}\n"
        with self.assertRaises(generate_sbom.LockfileParseError) as ctx:
            self._parse(text)
        self.assertIn("malformed SHA-256 hash", str(ctx.exception))

    def test_old_sequential_ruff_hash_fails_as_unmatched(self):
        text = f"ruff==0.17.8 --hash=sha256:{self.OLD_RUFF_HASH}\n"
        with self.assertRaises(generate_sbom.LockfileParseError) as ctx:
            self._parse(text)
        self.assertIn("matches no trusted artifact", str(ctx.exception))

    def test_ci_installs_python_tools_from_hashed_lock(self):
        workflow = (generate_sbom.ROOT / ".github" / "workflows" / "ci.yml").read_text(
            encoding="utf-8")
        self.assertIn(
            "--require-hashes -r tools/requirements-lock.txt",
            workflow,
        )
        # Every pip install in CI is hash-pinned; the checkout itself is not built.
        installs = [line for line in workflow.splitlines() if "pip install" in line]
        self.assertTrue(installs)
        for line in installs:
            self.assertIn("--require-hashes", line)

    def test_verifier_uses_supplied_offline_metadata(self):
        metadata = self._metadata()
        metadata["sources"][0]["artifacts"][0]["sha256"] = "0" * 64
        with tempfile.NamedTemporaryFile(mode="w", suffix=".json", delete=False, encoding="utf-8") as tmp:
            json.dump(metadata, tmp)
            metadata_path = Path(tmp.name)
        try:
            errors = verify_sbom.verify_release_locks(
                generate_sbom.ROOT / "assets" / "release_manifest.json",
                release_index_path=metadata_path,
            )
        finally:
            metadata_path.unlink(missing_ok=True)
        self.assertTrue(any("matches no trusted artifact" in error for error in errors), str(errors))

    def test_sboms_distinguish_declared_and_verified_hashes(self):
        py_lock = generate_sbom.ROOT / "tools" / "requirements-lock.txt"
        manifest_path = generate_sbom.ROOT / "assets" / "release_manifest.json"
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        parsed = generate_sbom.parse_lockfiles(py_lock, repo_root=generate_sbom.ROOT)
        spdx23 = generate_sbom.generate_spdx23(
            manifest,
            parsed["py_packages"],
            lock_files=parsed["lock_files"],
            lock_relationships=parsed["lock_relationships"],
        )
        spdx_package = next(
            package for package in spdx23["packages"]
            if package.get("name") == "ruff"
        )
        verified = set(parsed["py_packages"][1]["verified_sha256"])
        self.assertEqual(
            {checksum["checksumValue"] for checksum in spdx_package["checksums"]},
            verified,
        )
        comments = [annotation["comment"] for annotation in spdx_package["annotations"]]
        self.assertTrue(any("status=declared" in comment for comment in comments))
        self.assertTrue(any("status=verified" in comment for comment in comments))

        spdx3 = generate_sbom.generate_spdx301(manifest, parsed["py_packages"])
        spdx3_package = next(
            package for package in spdx3["@graph"]
            if package.get("spdx:name") == "ruff"
        )
        self.assertEqual(
            {item["spdx:hashValue"] for item in spdx3_package["spdx:verifiedUsing"]},
            verified,
        )
        self.assertIn("status=declared", spdx3_package["spdx:sourceInfo"])

        cyclonedx = generate_sbom.generate_cyclonedx(manifest, parsed["py_packages"])
        cdx_package = next(
            component for component in cyclonedx["components"]
            if component.get("name") == "ruff"
        )
        self.assertEqual(
            {item["content"] for item in cdx_package["hashes"]},
            verified,
        )
        properties_text = json.dumps(cdx_package["properties"])
        self.assertIn("status=declared", properties_text)
        self.assertIn("status=verified", properties_text)

    def test_verifier_rejects_tampered_verified_hash_metadata(self):
        py_lock = generate_sbom.ROOT / "tools" / "requirements-lock.txt"
        manifest_path = generate_sbom.ROOT / "assets" / "release_manifest.json"
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        parsed = generate_sbom.parse_lockfiles(py_lock, repo_root=generate_sbom.ROOT)
        spdx = generate_sbom.generate_spdx23(
            manifest,
            parsed["py_packages"],
            lock_files=parsed["lock_files"],
            lock_relationships=parsed["lock_relationships"],
        )
        package = next(item for item in spdx["packages"] if item.get("name") == "compiledb")
        package["checksums"] = [{"algorithm": "SHA256", "checksumValue": "f" * 64}]
        with tempfile.NamedTemporaryFile(mode="w", suffix=".json", delete=False, encoding="utf-8") as tmp:
            json.dump(spdx, tmp)
            spdx_path = Path(tmp.name)
        try:
            errors, _digests = verify_sbom.verify_sbom_matches(
                spdx_path, manifest_path, py_lock)
        finally:
            spdx_path.unlink(missing_ok=True)
        self.assertTrue(
            any("verified Python artifact hash metadata mismatch" in error for error in errors),
            str(errors),
        )

    def test_verifier_rejects_spdx_root_version_drift(self):
        py_lock = generate_sbom.ROOT / "tools" / "requirements-lock.txt"
        manifest_path = generate_sbom.ROOT / "assets" / "release_manifest.json"
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        parsed = generate_sbom.parse_lockfiles(py_lock, repo_root=generate_sbom.ROOT)
        spdx = generate_sbom.generate_spdx23(
            manifest,
            parsed["py_packages"],
            lock_files=parsed["lock_files"],
            lock_relationships=parsed["lock_relationships"],
        )
        root = next(package for package in spdx["packages"]
                    if package.get("SPDXID") == "SPDXRef-Package-nakagawa-recomp")
        root["versionInfo"] = "0.0.1" if manifest["version"] != "0.0.1" else "9.9.9"
        with tempfile.NamedTemporaryFile(mode="w", suffix=".json", delete=False, encoding="utf-8") as tmp:
            json.dump(spdx, tmp)
            spdx_path = Path(tmp.name)
        try:
            errors, _digests = verify_sbom.verify_sbom_matches(spdx_path, manifest_path, py_lock)
        finally:
            spdx_path.unlink(missing_ok=True)
        self.assertTrue(any("SPDX root package version" in error for error in errors), str(errors))

    def test_spdx3_and_cyclonedx_root_versions_match_manifest(self):
        manifest_path = generate_sbom.ROOT / "assets" / "release_manifest.json"
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        spdx3 = generate_sbom.generate_spdx301(manifest, [])
        cyclonedx = generate_sbom.generate_cyclonedx(manifest, [])
        with tempfile.TemporaryDirectory() as temp_dir:
            spdx3_path = Path(temp_dir) / "sbom-spdx3.jsonld"
            cyclonedx_path = Path(temp_dir) / "sbom-cyclonedx.json"
            spdx3_path.write_text(json.dumps(spdx3), encoding="utf-8")
            cyclonedx_path.write_text(json.dumps(cyclonedx), encoding="utf-8")
            self.assertEqual(
                verify_sbom.verify_additional_sbom_root_versions(
                    spdx3_path, cyclonedx_path, manifest_path),
                [],
            )
            root = next(item for item in spdx3["@graph"]
                        if item.get("spdx:name") == manifest["name"])
            root["spdx:packageVersion"] = "0.0.1" if manifest["version"] != "0.0.1" else "9.9.9"
            cyclonedx["components"][0]["version"] = root["spdx:packageVersion"]
            spdx3_path.write_text(json.dumps(spdx3), encoding="utf-8")
            cyclonedx_path.write_text(json.dumps(cyclonedx), encoding="utf-8")
            errors = verify_sbom.verify_additional_sbom_root_versions(
                spdx3_path, cyclonedx_path, manifest_path)
            self.assertTrue(any("SPDX 3 root package version" in error for error in errors), str(errors))
            self.assertTrue(any("CycloneDX root application version" in error for error in errors), str(errors))

            spdx3["@graph"] = [
                item for item in spdx3["@graph"]
                if item.get("@id") != root["@id"]
            ]
            spdx3["@graph"].append({
                "@id": "urn:example:not-a-package",
                "@type": "spdx:Relationship",
                "spdx:name": manifest["name"],
                "spdx:packageVersion": manifest["version"],
            })
            spdx3_path.write_text(json.dumps(spdx3), encoding="utf-8")
            errors = verify_sbom.verify_additional_sbom_root_versions(
                spdx3_path, cyclonedx_path, manifest_path)
        self.assertTrue(any("exactly one release root package; found 0" in error
                            for error in errors), str(errors))

    def test_spdx3_root_id_shared_by_generation_and_verification(self):
        manifest_path = generate_sbom.ROOT / "assets" / "release_manifest.json"
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        for version in (manifest["version"], "9.9.9-nondefault"):
            with self.subTest(version=version), tempfile.TemporaryDirectory() as temp_dir:
                candidate = dict(manifest)
                candidate["version"] = version
                spdx3 = generate_sbom.generate_spdx301(candidate, [])
                expected_id = generate_sbom.spdx3_root_package_id(version)
                root = next(
                    item for item in spdx3["@graph"]
                    if item.get("@type") == "spdx:Package"
                    and item.get("@id") == expected_id
                )
                self.assertEqual(root["spdx:name"], candidate.get("name", "nakagawa-recomp"))
                self.assertEqual(root["spdx:packageVersion"], version)
                self.assertEqual(
                    spdx3["@graph"][0]["@id"],
                    f"{generate_sbom.DOCUMENT_NAMESPACE_BASE}-{version}#Document",
                )
                self.assertTrue(
                    expected_id.startswith(
                        f"{generate_sbom.DOCUMENT_NAMESPACE_BASE}-{version}#"
                    )
                )
                spdx3_path = Path(temp_dir) / "sbom-spdx3.jsonld"
                candidate_manifest = Path(temp_dir) / "release_manifest.json"
                spdx3_path.write_text(json.dumps(spdx3), encoding="utf-8")
                candidate_manifest.write_text(json.dumps(candidate), encoding="utf-8")
                self.assertEqual(
                    verify_sbom.verify_additional_sbom_root_versions(
                        spdx3_path, None, candidate_manifest),
                    [],
                )
                drifted = json.loads(json.dumps(spdx3))
                for item in drifted["@graph"]:
                    if item.get("@id") == expected_id:
                        item["@id"] = generate_sbom.spdx3_root_package_id(
                            f"{version}-drifted")
                spdx3_path.write_text(json.dumps(drifted), encoding="utf-8")
                errors = verify_sbom.verify_additional_sbom_root_versions(
                    spdx3_path, None, candidate_manifest)
                self.assertTrue(any(
                    "exactly one release root package; found 0" in error
                    for error in errors), str(errors))

    def test_spdx3_root_id_is_one_helper_used_by_both_call_paths(self):
        manifest_path = generate_sbom.ROOT / "assets" / "release_manifest.json"
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        sentinel = "urn:example:spdx3-root-shared-helper"
        with mock.patch.object(
            generate_sbom, "spdx3_root_package_id", return_value=sentinel,
        ) as helper:
            spdx3 = generate_sbom.generate_spdx301(manifest, [])
        helper.assert_called_once_with(manifest["version"])
        sentinel_root = next(
            item for item in spdx3["@graph"] if item.get("@id") == sentinel
        )
        self.assertEqual(sentinel_root["@type"], "spdx:Package")
        self.assertEqual(sentinel_root["spdx:name"], manifest["name"])
        self.assertEqual(sentinel_root["spdx:packageVersion"], manifest["version"])
        with mock.patch.object(
            generate_sbom, "spdx3_root_package_id", return_value=sentinel,
        ):
            with tempfile.TemporaryDirectory() as temp_dir:
                spdx3_path = Path(temp_dir) / "sbom-spdx3.jsonld"
                spdx3_path.write_text(json.dumps(spdx3), encoding="utf-8")
                errors = verify_sbom.verify_additional_sbom_root_versions(
                    spdx3_path, None, manifest_path)
        self.assertEqual(errors, [])

    def test_empty_release_root_manifest_fields_fail_closed_for_sboms(self):
        manifest_path = generate_sbom.ROOT / "assets" / "release_manifest.json"
        original_manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        py_lock = generate_sbom.ROOT / "tools" / "requirements-lock.txt"
        parsed = generate_sbom.parse_lockfiles(py_lock, repo_root=generate_sbom.ROOT)
        for field in ("name", "version"):
            with self.subTest(field=field), tempfile.TemporaryDirectory() as temp_dir:
                root = Path(temp_dir)
                invalid_manifest = dict(original_manifest)
                invalid_manifest[field] = ""
                candidate_manifest = root / "assets" / "release_manifest.json"
                candidate_manifest.parent.mkdir()
                candidate_manifest.write_text(json.dumps(invalid_manifest), encoding="utf-8")
                declared_lock = root / "tools" / "requirements-lock.txt"
                declared_lock.parent.mkdir()
                declared_lock.write_bytes(py_lock.read_bytes())

                spdx2 = generate_sbom.generate_spdx23(
                    invalid_manifest,
                    parsed["py_packages"],
                    lock_files=parsed["lock_files"],
                    lock_relationships=parsed["lock_relationships"],
                )
                spdx3 = generate_sbom.generate_spdx301(invalid_manifest, parsed["py_packages"])
                cyclonedx = generate_sbom.generate_cyclonedx(invalid_manifest, parsed["py_packages"])
                spdx2_path = root / "spdx2.json"
                spdx3_path = root / "spdx3.jsonld"
                cyclonedx_path = root / "cyclonedx.json"
                spdx2_path.write_text(json.dumps(spdx2), encoding="utf-8")
                spdx3_path.write_text(json.dumps(spdx3), encoding="utf-8")
                cyclonedx_path.write_text(json.dumps(cyclonedx), encoding="utf-8")

                spdx2_errors, _digests = verify_sbom.verify_sbom_matches(
                    spdx2_path, candidate_manifest, py_lock)
                extra_errors = verify_sbom.verify_additional_sbom_root_versions(
                    spdx3_path, cyclonedx_path, candidate_manifest)
                manifest_errors = verify_sbom.verify_release_locks(
                    candidate_manifest, expected_release_version="0.0.1")
                expected_error = f"release manifest root {field} must be a non-empty string"
                self.assertTrue(any(expected_error in error for error in spdx2_errors), str(spdx2_errors))
                self.assertTrue(any(expected_error in error for error in extra_errors), str(extra_errors))
                self.assertTrue(any(expected_error in error for error in manifest_errors), str(manifest_errors))


class TestToolchainPolicyVerification(unittest.TestCase):
    MANIFEST_PATH = generate_sbom.ROOT / "assets" / "release_manifest.json"

    def _manifest_with_policy(self, policy: object) -> Path:
        data = json.loads(self.MANIFEST_PATH.read_text(encoding="utf-8"))
        if policy is None:
            data.pop("toolchain_policy", None)
        else:
            data["toolchain_policy"] = policy
        with tempfile.NamedTemporaryFile(mode="w", suffix=".json", delete=False, encoding="utf-8") as tmp:
            json.dump(data, tmp)
            return Path(tmp.name)

    def test_bogus_declared_component_fails(self):
        # 1. Unknown component fails
        bad_unknown = {
            "compiler": ">=4.9.0 (rolling-msys2)",
            "make": ">=3.81 (rolling-msys2)",
            "python": ">=3.15,<3.16",
            "sdl3": ">=3.0.0 (rolling-msys2)",
            "vulkan_sdk": ">=1.1.0",
            "clang": ">=15.0.0",
        }
        path = self._manifest_with_policy(bad_unknown)
        try:
            errors = verify_sbom.verify_release_locks(path)
            self.assertTrue(any("unknown component in toolchain_policy: clang" in e for e in errors), str(errors))
        finally:
            path.unlink(missing_ok=True)

        # 2. Missing required component fails
        bad_missing = {
            "make": ">=3.81 (rolling-msys2)",
            "python": ">=3.15,<3.16",
            "sdl3": ">=3.0.0 (rolling-msys2)",
            "vulkan_sdk": ">=1.1.0",
        }
        path = self._manifest_with_policy(bad_missing)
        try:
            errors = verify_sbom.verify_release_locks(path)
            self.assertTrue(any("missing required component in toolchain_policy: compiler" in e for e in errors), str(errors))
        finally:
            path.unlink(missing_ok=True)

        # 3. Invalid range syntax fails
        bad_syntax = {
            "compiler": "invalid-syntax",
            "make": ">=3.81 (rolling-msys2)",
            "python": ">=3.15,<3.16",
            "sdl3": ">=3.0.0 (rolling-msys2)",
            "vulkan_sdk": ">=1.1.0",
        }
        path = self._manifest_with_policy(bad_syntax)
        try:
            errors = verify_sbom.verify_release_locks(path)
            self.assertTrue(any("invalid range syntax" in e for e in errors), str(errors))
        finally:
            path.unlink(missing_ok=True)

        # 4. Missing toolchain_policy object fails
        path = self._manifest_with_policy(None)
        try:
            errors = verify_sbom.verify_release_locks(path)
            self.assertTrue(any("missing toolchain_policy object" in e for e in errors), str(errors))
        finally:
            path.unlink(missing_ok=True)

    def test_expected_release_version_guard_rejects_stale_root_version(self):
        manifest = json.loads(self.MANIFEST_PATH.read_text(encoding="utf-8"))
        expected_version = "0.0.1" if manifest["version"] != "0.0.1" else "9.9.9"
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            manifest_path = root / "assets" / "release_manifest.json"
            manifest_path.parent.mkdir()
            manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
            lock_path = root / "tools" / "requirements-lock.txt"
            lock_path.parent.mkdir()
            lock_path.write_bytes((generate_sbom.ROOT / "tools" / "requirements-lock.txt").read_bytes())
            errors = verify_sbom.verify_release_locks(
                manifest_path, expected_release_version=expected_version)
            self.assertTrue(
                any("does not match expected release version" in error for error in errors),
                str(errors),
            )

            stdout = io.StringIO()
            stderr = io.StringIO()
            with redirect_stdout(stdout), redirect_stderr(stderr):
                code = verify_sbom.main([
                    "--manifest", str(manifest_path),
                    "--expected-release-version", expected_version,
                ])
            self.assertEqual(code, 1)
            self.assertIn("does not match expected release version", stderr.getvalue())

    def test_observed_version_outside_policy_fails_mutations(self):
        valid_observed = {
            "compiler": "16.1.0",
            "make": "4.4.1",
            "python": "3.15.1",
            "sdl3": "3.4.12",
            "vulkan_sdk": "1.4.363.0",
        }

        # Mutation 1: Compiler outside policy (< 13.0.0)
        mutated_compiler = dict(valid_observed, compiler="4.8.5")
        errors = verify_sbom.verify_release_locks(self.MANIFEST_PATH, observed_toolchain=mutated_compiler)
        self.assertTrue(
            any("observed toolchain component 'compiler' version '4.8.5' does not satisfy policy" in e for e in errors),
            str(errors),
        )

        # Mutation 2: SDL3 outside policy (< 3.0.0)
        mutated_sdl = dict(valid_observed, sdl3="2.28.5")
        errors = verify_sbom.verify_release_locks(self.MANIFEST_PATH, observed_toolchain=mutated_sdl)
        self.assertTrue(
            any("observed toolchain component 'sdl3' version '2.28.5' does not satisfy policy" in e for e in errors),
            str(errors),
        )

        # Mutation 3: Vulkan SDK outside policy (< 1.3.0)
        mutated_vk = dict(valid_observed, vulkan_sdk="1.0.65.0")
        errors = verify_sbom.verify_release_locks(self.MANIFEST_PATH, observed_toolchain=mutated_vk)
        self.assertTrue(
            any("observed toolchain component 'vulkan_sdk' version '1.0.65.0' does not satisfy policy" in e for e in errors),
            str(errors),
        )

        # Mutation 4: Python outside policy (< 3.15 or >= 3.16)
        mutated_py_old = dict(valid_observed, python="3.14.9")
        errors = verify_sbom.verify_release_locks(self.MANIFEST_PATH, observed_toolchain=mutated_py_old)
        self.assertTrue(
            any("observed toolchain component 'python' version '3.14.9' does not satisfy policy" in e for e in errors),
            str(errors),
        )

        mutated_py_new = dict(valid_observed, python="3.16.0")
        errors = verify_sbom.verify_release_locks(self.MANIFEST_PATH, observed_toolchain=mutated_py_new)
        self.assertTrue(
            any("observed toolchain component 'python' version '3.16.0' does not satisfy policy" in e for e in errors),
            str(errors),
        )

    VALID_OBSERVED = {
        "compiler": "16.1.0",
        "make": "4.4.1",
        "python": "3.15.1",
        "sdl3": "3.4.12",
        "vulkan_sdk": "1.4.363.0",
    }

    def test_observed_version_the_policy_cannot_evaluate_fails(self):
        # Failing before: satisfies_policy raised ValueError for these and the verifier
        # swallowed it, so the component counted as inside its policy. The recorder writes
        # the raw --version line when it finds no dotted version (record_toolchain.py).
        for comp, observed in (
            ("vulkan_sdk", "not found"),
            ("compiler", "gcc (GCC) unknown"),
            ("make", "GNU Make"),
        ):
            with self.subTest(comp=comp, observed=observed):
                errors = verify_sbom.verify_release_locks(
                    self.MANIFEST_PATH, observed_toolchain=dict(self.VALID_OBSERVED, **{comp: observed}))
                self.assertTrue(
                    any(f"observed toolchain component '{comp}' version {observed!r} cannot be checked "
                        "against policy" in e for e in errors),
                    str(errors),
                )

    def test_bare_equals_and_bang_operators_are_invalid_syntax(self):
        # Failing before: "=" and "!" parsed as operators, compare_version then raised
        # "unsupported operator" for them, and the swallow made any observation pass.
        for spec in ("=4.9.0", "!1.0", ">=4.0,=5.0"):
            with self.subTest(spec=spec):
                with self.assertRaisesRegex(ValueError, "invalid constraint syntax"):
                    verify_sbom.parse_policy_spec(spec)
                policy = {
                    "compiler": spec,
                    "make": ">=4.0 (rolling-msys2)",
                    "python": ">=3.15,<3.16",
                    "sdl3": ">=3.0.0 (rolling-msys2)",
                    "vulkan_sdk": ">=1.1.0",
                }
                path = self._manifest_with_policy(policy)
                try:
                    errors = verify_sbom.verify_release_locks(path)
                    self.assertTrue(
                        any("toolchain_policy component 'compiler' has invalid range syntax" in e for e in errors),
                        str(errors),
                    )
                finally:
                    path.unlink(missing_ok=True)
        for spec, parsed in ((">=4.9.0", [(">=", (4, 9, 0))]), ("==1.2", [("==", (1, 2))]),
                             ("!=1.0", [("!=", (1, 0))]), ("<3.16", [("<", (3, 16))])):
            with self.subTest(spec=spec):
                self.assertEqual(verify_sbom.parse_policy_spec(spec), parsed)

    def test_observed_version_is_the_dotted_token_not_the_first_digit(self):
        # Failing before: the first digit run was the version, so the "2" of "MSYS2" read
        # as 2 and a current compiler failed ">=4.9.0".
        for observed in ("MSYS2 gcc 14.2.0", "gcc.exe (Rev2, Built by MSYS2 project) 14.2.0"):
            with self.subTest(observed=observed):
                errors = verify_sbom.verify_release_locks(
                    self.MANIFEST_PATH, observed_toolchain=dict(self.VALID_OBSERVED, compiler=observed))
                self.assertEqual(errors, [])
        self.assertTrue(verify_sbom.satisfies_policy("MSYS2 gcc 14.2.0", [("<", (15,))]))
        self.assertFalse(verify_sbom.satisfies_policy("MSYS2 gcc 14.2.0", [("<", (14,))]))
        with self.assertRaisesRegex(ValueError, "ambiguous version"):
            verify_sbom.satisfies_policy("gcc 14.2.0 (built with 13.1.0)", [(">=", (4, 9, 0))])
        with self.assertRaisesRegex(ValueError, "cannot extract a dotted version"):
            verify_sbom.satisfies_policy("MSYS2 gcc", [(">=", (4, 9, 0))])

    def test_in_policy_observation_passes(self):
        valid_observed = {
            "compiler": "16.1.0",
            "make": "4.4.1",
            "python": "3.15.1",
            "sdl3": "3.4.12",
            "vulkan_sdk": "1.4.363.0",
        }
        errors = verify_sbom.verify_release_locks(self.MANIFEST_PATH, observed_toolchain=valid_observed)
        self.assertEqual(errors, [])

        # Also passes when supplied as structured objects with 'version' key
        structured_observed = {
            k: {"version": v, "path": f"/mock/path/{k}"}
            for k, v in valid_observed.items()
        }
        errors = verify_sbom.verify_release_locks(self.MANIFEST_PATH, observed_toolchain=structured_observed)
        self.assertEqual(errors, [])

    def test_observed_toolchain_missing_component_fails(self):
        incomplete = {
            "make": "4.4.1",
            "python": "3.15.1",
            "sdl3": "3.4.12",
            "vulkan_sdk": "1.4.363.0",
        }
        errors = verify_sbom.verify_release_locks(self.MANIFEST_PATH, observed_toolchain=incomplete)
        self.assertTrue(
            any("observed toolchain missing required component: compiler" in e for e in errors),
            str(errors),
        )

    def test_success_message_makes_no_reproducibility_claim(self):
        out_buf = io.StringIO()
        err_buf = io.StringIO()
        with redirect_stdout(out_buf), redirect_stderr(err_buf):
            code = verify_sbom.main(["--manifest", str(self.MANIFEST_PATH)])
        self.assertEqual(code, 0)
        output = out_buf.getvalue()
        self.assertIn("SBOM Verification: OK (Release dependency lockfile, artifact hashes, toolchain policy verified)", output)
        self.assertNotIn("reproducible", output.lower())
        self.assertNotIn("all release dependency locks", output.lower())

        with tempfile.NamedTemporaryFile(mode="w", suffix=".json", delete=False, encoding="utf-8") as tmp:
            json.dump({
                "compiler": "16.1.0",
                "make": "4.4.1",
                "python": "3.15.1",
                "sdl3": "3.4.12",
                "vulkan_sdk": "1.4.363.0",
            }, tmp)
            obs_path = Path(tmp.name)
        try:
            out_buf = io.StringIO()
            err_buf = io.StringIO()
            with redirect_stdout(out_buf), redirect_stderr(err_buf):
                code = verify_sbom.main(["--manifest", str(self.MANIFEST_PATH), "--observed-toolchain", str(obs_path)])
            self.assertEqual(code, 0)
            output = out_buf.getvalue()
            self.assertIn(
                "SBOM Verification: OK (Release dependency lockfile, artifact hashes, toolchain policy, observed toolchain verified)",
                output,
            )
            self.assertNotIn("reproducible", output.lower())
        finally:
            obs_path.unlink(missing_ok=True)

    def test_live_toolchain_recorder_and_verification(self):
        # Inspects the real build environment; hosts without the native toolchain (for example
        # the Linux Python-only CI shards, which have no SDL3, or a Linux host that has SDL3
        # but no Windows-layout Vulkan SDK) skip rather than fail. A present MSYS2 toolchain is
        # never skipped on RuntimeError: an ambiguous PATH binary must fail this test.
        msys_dir = Path(os.environ.get("MSYS_PATH") or r"C:\msys64\ucrt64\bin")
        if not msys_dir.is_dir():
            self.skipTest(f"MSYS2 toolchain directory not present on this host: {msys_dir}")
        try:
            recorded = record_toolchain.record_observed_toolchain()
        except (
            nk_doctor_checks.Sdl3ProviderError,
            vulkan_sdk.VulkanSdkError,
            FileNotFoundError,
            OSError,
        ) as exc:
            self.skipTest(f"native toolchain not available on this host: {exc}")
        expected = {"candidate", "compiler", "make", "python", "sdl3", "vulkan_sdk", "shader_compiler"}
        self.assertTrue(expected.issubset(recorded.keys()))
        candidate = recorded["candidate"]
        manifest = json.loads(self.MANIFEST_PATH.read_text(encoding="utf-8"))
        self.assertRegex(candidate["commit"], r"^[0-9a-f]{40,64}$")
        self.assertIsInstance(candidate["working_tree_clean"], bool)
        self.assertEqual(candidate["manifest_version"], manifest["version"])
        self.assertEqual(
            candidate["manifest_sha256"],
            hashlib.sha256(self.MANIFEST_PATH.read_bytes()).hexdigest(),
        )
        for comp in expected:
            if comp in {"candidate", "shader_compiler"}:
                continue
            self.assertIn("version", recorded[comp])
            self.assertTrue(recorded[comp]["version"])
        self.assertIn("cxx", recorded["compiler"])
        self.assertTrue(recorded["compiler"]["sha256"])
        self.assertIn("available", recorded["shader_compiler"])
        errors = verify_sbom.verify_release_locks(self.MANIFEST_PATH, observed_toolchain=recorded)
        self.assertEqual(errors, [])

    def test_vulkan_version_from_header_names_the_sdk_minor(self):
        # A non-numeric SDK directory falls back to vulkan_core.h. Headers before
        # 1.2.175 spell the complete version with VK_MAKE_VERSION, and every header
        # defines VK_API_VERSION_1_0 before the higher minors.
        older = (
            "#define VK_API_VERSION_1_0 VK_MAKE_VERSION(1, 0, 0)\n"
            "#define VK_API_VERSION_1_1 VK_MAKE_VERSION(1, 1, 0)\n"
            "#define VK_API_VERSION_1_2 VK_MAKE_VERSION(1, 2, 0)\n"
            "#define VK_HEADER_VERSION 162\n"
            "#define VK_HEADER_VERSION_COMPLETE VK_MAKE_VERSION(1, 2, VK_HEADER_VERSION)\n"
        )
        no_complete = (
            "#define VK_API_VERSION_1_0 VK_MAKE_VERSION(1, 0, 0)\n"
            "#define VK_API_VERSION_1_1 VK_MAKE_VERSION(1, 1, 0)\n"
            "#define VK_HEADER_VERSION 131\n"
        )
        newer = (
            "#define VK_API_VERSION_1_0 VK_MAKE_API_VERSION(0, 1, 0, 0)\n"
            "#define VK_API_VERSION_1_3 VK_MAKE_API_VERSION(0, 1, 3, 0)\n"
            "#define VK_HEADER_VERSION 290\n"
            "#define VK_HEADER_VERSION_COMPLETE VK_MAKE_API_VERSION(0, 1, 3, VK_HEADER_VERSION)\n"
        )
        for text, expected in ((older, "1.2.162"), (no_complete, "1.1.131"), (newer, "1.3.290")):
            with self.subTest(expected=expected), tempfile.TemporaryDirectory() as tmp:
                sdk = Path(tmp) / "VulkanSDK-current"
                (sdk / "Include" / "vulkan").mkdir(parents=True)
                (sdk / "Include" / "vulkan" / "vulkan_core.h").write_text(text, encoding="utf-8")
                self.assertEqual(record_toolchain._detect_vulkan_version(sdk), expected)

    def test_a_posix_host_records_its_system_vulkan_headers(self):
        """#4052: Linux has no SDK folder (Include/vulkan/vulkan.h, Lib/vulkan-1.lib); its headers sit
        under a prefix such as /usr, which the Linux candidate job passes as --vulkan-sdk."""
        header = (
            "#define VK_HEADER_VERSION 275\n"
            "#define VK_HEADER_VERSION_COMPLETE VK_MAKE_API_VERSION(0, 1, 3, VK_HEADER_VERSION)\n"
        )
        with tempfile.TemporaryDirectory() as tmp:
            prefix, empty = Path(tmp) / "usr", Path(tmp) / "empty"
            (prefix / "include" / "vulkan").mkdir(parents=True)
            (prefix / "include" / "vulkan" / "vulkan_core.h").write_text(header, encoding="utf-8")
            empty.mkdir()
            find = record_toolchain.system_vulkan_prefix
            self.assertEqual(find(prefix, windows=False), prefix)
            self.assertEqual(find(None, windows=False, prefixes=(empty, prefix)), prefix)
            self.assertIsNone(find(empty, windows=False, prefixes=(prefix,)))
            self.assertIsNone(find(None, windows=False, prefixes=(empty,)))
            self.assertIsNone(find(prefix, windows=True))

            dummy_candidate = {"commit": "0" * 40, "working_tree_clean": True,
                               "manifest_version": "1.0.0", "manifest_sha256": "0" * 64}
            tool = Path(tmp) / "tool"
            tool.write_text("tool", encoding="utf-8")
            provider = mock.Mock(version="3.4.22", provider="pkg_config", root_dir=prefix,
                                 import_lib=tool, runtime_dll=None)
            refusal = vulkan_sdk.VulkanSdkError("Explicit -vulkan-sdk path is not usable")
            with mock.patch.object(record_toolchain, "_candidate_identity", return_value=dummy_candidate),                  mock.patch.object(record_toolchain, "_find_toolchain_binary", return_value=tool),                  mock.patch.object(nk_doctor_checks, "discover_sdl3_provider", return_value=provider),                  mock.patch.object(vulkan_sdk, "discover_vulkan_sdk", side_effect=refusal),                  mock.patch.object(record_toolchain.nk_doctor_core, "_run_version", return_value=(0, "13.3.0")):
                with mock.patch.object(record_toolchain, "system_vulkan_prefix", return_value=prefix) as system:
                    recorded = record_toolchain.record_observed_toolchain(msys_path=tmp, vulkan_sdk_path=prefix)
                system.assert_called_once_with(prefix)
                self.assertEqual(recorded["vulkan_sdk"], {"version": "1.3.275", "path": str(prefix)})
                # Where no system prefix answers (Windows always), the SDK refusal stands.
                with mock.patch.object(record_toolchain, "system_vulkan_prefix", return_value=None),                      self.assertRaises(vulkan_sdk.VulkanSdkError):
                    record_toolchain.record_observed_toolchain(msys_path=tmp, vulkan_sdk_path=prefix)

    def test_record_toolchain_rejects_ambiguous_path_binary(self):
        dummy_candidate = {
            "commit": "0" * 40,
            "working_tree_clean": True,
            "manifest_version": "1.0.0",
            "manifest_sha256": "0" * 64,
        }
        with tempfile.TemporaryDirectory() as tmp_msys, tempfile.TemporaryDirectory() as tmp_outside:
            msys_bin = Path(tmp_msys)
            outside_bin = Path(tmp_outside)

            msys_gcc = msys_bin / ("gcc.exe" if sys.platform == "win32" else "gcc")
            outside_gcc = outside_bin / ("gcc.exe" if sys.platform == "win32" else "gcc")
            msys_cxx = msys_bin / ("g++.exe" if sys.platform == "win32" else "g++")
            msys_make = msys_bin / ("mingw32-make.exe" if sys.platform == "win32" else "mingw32-make")

            for bin_file in (msys_gcc, msys_cxx, msys_make, outside_gcc):
                bin_file.write_text("#!/bin/sh\necho 14.2.0\n")
                bin_file.chmod(0o755)

            dummy_provider = mock.Mock(version="3.2.0", provider="msys2_ucrt64", root_dir=msys_bin, import_lib=msys_bin / "libSDL3.a", runtime_dll=None)

            new_path = os.pathsep.join([str(outside_bin), str(msys_bin)])
            with mock.patch.dict(os.environ, {"PATH": new_path}), \
                 mock.patch.object(record_toolchain, "_candidate_identity", return_value=dummy_candidate), \
                 mock.patch.object(nk_doctor_checks, "discover_sdl3_provider", return_value=dummy_provider), \
                 mock.patch.object(vulkan_sdk, "discover_vulkan_sdk", return_value=msys_bin), \
                 mock.patch.object(record_toolchain, "_detect_vulkan_version", return_value="1.3.200"), \
                 mock.patch.object(record_toolchain.nk_doctor_core, "_run_version", return_value=(0, "14.2.0")):
                with self.assertRaises(RuntimeError) as ctx:
                    record_toolchain.record_observed_toolchain(msys_path=msys_bin)
                self.assertIn("Ambiguous", str(ctx.exception))

            # Also test when msys_bin comes BEFORE outside_bin on PATH
            new_path_first = os.pathsep.join([str(msys_bin), str(outside_bin)])
            with mock.patch.dict(os.environ, {"PATH": new_path_first}), \
                 mock.patch.object(record_toolchain, "_candidate_identity", return_value=dummy_candidate), \
                 mock.patch.object(nk_doctor_checks, "discover_sdl3_provider", return_value=dummy_provider), \
                 mock.patch.object(vulkan_sdk, "discover_vulkan_sdk", return_value=msys_bin), \
                 mock.patch.object(record_toolchain, "_detect_vulkan_version", return_value="1.3.200"), \
                 mock.patch.object(record_toolchain.nk_doctor_core, "_run_version", return_value=(0, "14.2.0")):
                with self.assertRaises(RuntimeError) as ctx:
                    record_toolchain.record_observed_toolchain(msys_path=msys_bin)
                self.assertIn("Ambiguous", str(ctx.exception))

    def test_record_toolchain_rejects_out_of_toolchain_fallback(self):
        dummy_candidate = {
            "commit": "0" * 40,
            "working_tree_clean": True,
            "manifest_version": "1.0.0",
            "manifest_sha256": "0" * 64,
        }
        with tempfile.TemporaryDirectory() as tmp_msys, tempfile.TemporaryDirectory() as tmp_outside:
            msys_bin = Path(tmp_msys)
            outside_bin = Path(tmp_outside)

            outside_gcc = outside_bin / ("gcc.exe" if sys.platform == "win32" else "gcc")
            outside_gcc.write_text("#!/bin/sh\necho 14.2.0\n")
            outside_gcc.chmod(0o755)

            dummy_provider = mock.Mock(version="3.2.0", provider="msys2_ucrt64", root_dir=msys_bin, import_lib=msys_bin / "libSDL3.a", runtime_dll=None)

            new_path = os.pathsep.join([str(outside_bin), str(msys_bin)])
            with mock.patch.dict(os.environ, {"PATH": new_path}), \
                 mock.patch.object(record_toolchain, "_candidate_identity", return_value=dummy_candidate), \
                 mock.patch.object(nk_doctor_checks, "discover_sdl3_provider", return_value=dummy_provider), \
                 mock.patch.object(vulkan_sdk, "discover_vulkan_sdk", return_value=msys_bin), \
                 mock.patch.object(record_toolchain, "_detect_vulkan_version", return_value="1.3.200"), \
                 mock.patch.object(record_toolchain.nk_doctor_core, "_run_version", return_value=(0, "14.2.0")):
                with self.assertRaises(RuntimeError) as ctx:
                    record_toolchain.record_observed_toolchain(msys_path=msys_bin)
                self.assertIn("not found in expected toolchain", str(ctx.exception))

    def test_record_toolchain_rejects_alias_collision_on_path(self):
        dummy_candidate = {
            "commit": "0" * 40,
            "working_tree_clean": True,
            "manifest_version": "1.0.0",
            "manifest_sha256": "0" * 64,
        }
        with tempfile.TemporaryDirectory() as tmp_msys, tempfile.TemporaryDirectory() as tmp_outside:
            msys_bin = Path(tmp_msys)
            outside_bin = Path(tmp_outside)

            msys_gcc = msys_bin / ("gcc.exe" if sys.platform == "win32" else "gcc")
            msys_cxx = msys_bin / ("g++.exe" if sys.platform == "win32" else "g++")
            msys_make = msys_bin / ("mingw32-make.exe" if sys.platform == "win32" else "mingw32-make")

            outside_make = outside_bin / ("make.exe" if sys.platform == "win32" else "make")

            for bin_file in (msys_gcc, msys_cxx, msys_make, outside_make):
                bin_file.write_text("#!/bin/sh\necho 14.2.0\n")
                bin_file.chmod(0o755)

            dummy_provider = mock.Mock(version="3.2.0", provider="msys2_ucrt64", root_dir=msys_bin, import_lib=msys_bin / "libSDL3.a", runtime_dll=None)

            new_path = os.pathsep.join([str(msys_bin), str(outside_bin)])
            with mock.patch.dict(os.environ, {"PATH": new_path}), \
                 mock.patch.object(record_toolchain, "_candidate_identity", return_value=dummy_candidate), \
                 mock.patch.object(nk_doctor_checks, "discover_sdl3_provider", return_value=dummy_provider), \
                 mock.patch.object(vulkan_sdk, "discover_vulkan_sdk", return_value=msys_bin), \
                 mock.patch.object(record_toolchain, "_detect_vulkan_version", return_value="1.3.200"), \
                 mock.patch.object(record_toolchain.nk_doctor_core, "_run_version", return_value=(0, "14.2.0")):
                with self.assertRaises(RuntimeError) as ctx:
                    record_toolchain.record_observed_toolchain(msys_path=msys_bin)
                self.assertIn("Ambiguous Make tool", str(ctx.exception))

    def test_record_toolchain_rejects_cmd_wrapper_on_path(self):
        dummy_candidate = {
            "commit": "0" * 40,
            "working_tree_clean": True,
            "manifest_version": "1.0.0",
            "manifest_sha256": "0" * 64,
        }
        with tempfile.TemporaryDirectory() as tmp_msys, tempfile.TemporaryDirectory() as tmp_outside:
            msys_bin = Path(tmp_msys)
            outside_bin = Path(tmp_outside)

            for bin_file in (
                msys_bin / ("gcc.exe" if sys.platform == "win32" else "gcc"),
                msys_bin / ("g++.exe" if sys.platform == "win32" else "g++"),
                msys_bin / ("mingw32-make.exe" if sys.platform == "win32" else "mingw32-make"),
            ):
                bin_file.write_text("#!/bin/sh\necho 14.2.0\n")
                bin_file.chmod(0o755)
            # A PATHEXT wrapper outside the toolchain is what a bare "make" resolves to in cmd.exe.
            (outside_bin / "make.cmd").write_text("@echo off\r\n", encoding="utf-8")

            dummy_provider = mock.Mock(version="3.2.0", provider="msys2_ucrt64", root_dir=msys_bin, import_lib=msys_bin / "libSDL3.a", runtime_dll=None)

            new_path = os.pathsep.join([str(outside_bin), str(msys_bin)])
            with mock.patch.dict(os.environ, {"PATH": new_path, "PATHEXT": ".COM;.EXE;.BAT;.CMD"}), \
                 mock.patch.object(record_toolchain, "_candidate_identity", return_value=dummy_candidate), \
                 mock.patch.object(nk_doctor_checks, "discover_sdl3_provider", return_value=dummy_provider), \
                 mock.patch.object(vulkan_sdk, "discover_vulkan_sdk", return_value=msys_bin), \
                 mock.patch.object(record_toolchain, "_detect_vulkan_version", return_value="1.3.200"), \
                 mock.patch.object(record_toolchain.nk_doctor_core, "_run_version", return_value=(0, "14.2.0")):
                with self.assertRaises(RuntimeError) as ctx:
                    record_toolchain.record_observed_toolchain(msys_path=msys_bin)
                self.assertIn("Ambiguous Make tool", str(ctx.exception))

    def test_record_toolchain_accepts_unambiguous_binary(self):
        dummy_candidate = {
            "commit": "0" * 40,
            "working_tree_clean": True,
            "manifest_version": "1.0.0",
            "manifest_sha256": "0" * 64,
        }
        with tempfile.TemporaryDirectory() as tmp_msys:
            msys_bin = Path(tmp_msys)

            gcc = msys_bin / ("gcc.exe" if sys.platform == "win32" else "gcc")
            cxx = msys_bin / ("g++.exe" if sys.platform == "win32" else "g++")
            make = msys_bin / ("mingw32-make.exe" if sys.platform == "win32" else "mingw32-make")

            for bin_file in (gcc, cxx, make):
                bin_file.write_text("#!/bin/sh\necho 14.2.0\n")
                bin_file.chmod(0o755)

            dummy_provider = mock.Mock(version="3.2.0", provider="msys2_ucrt64", root_dir=msys_bin, import_lib=msys_bin / "libSDL3.a", runtime_dll=None)

            new_path = str(msys_bin)
            with mock.patch.dict(os.environ, {"PATH": new_path}), \
                 mock.patch.object(record_toolchain, "_candidate_identity", return_value=dummy_candidate), \
                 mock.patch.object(nk_doctor_checks, "discover_sdl3_provider", return_value=dummy_provider), \
                 mock.patch.object(vulkan_sdk, "discover_vulkan_sdk", return_value=msys_bin), \
                 mock.patch.object(record_toolchain, "_detect_vulkan_version", return_value="1.3.200"), \
                 mock.patch.object(record_toolchain.nk_doctor_core, "_run_version", return_value=(0, "14.2.0")):
                observed = record_toolchain.record_observed_toolchain(msys_path=msys_bin)
                self.assertEqual(observed["compiler"]["path"], str(gcc))
                self.assertEqual(observed["compiler"]["cxx"]["path"], str(cxx))
                self.assertEqual(observed["make"]["path"], str(make))


if __name__ == "__main__":
    unittest.main()
