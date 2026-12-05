# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors
#
# test_release_manifest.py — regression suite for the release dependency
# manifest (assets/release_manifest.json) and the SBOM generators in
# tools/generate_sbom.py.
#
# History: an SBOM API rewrite replaced generate_sbom.py's API wholesale
# (load_release_manifest/build_spdx_sbom/build_spdx3_sbom/SPDX3_NO_ASSERTION_IRI/
# calculate_sha256/check_sbom_freshness -> parse_*_lockfile + generate_spdx23/
# generate_spdx301/generate_cyclonedx) but was merged without updating this
# test, leaving the Python gate red on main. This file now tests
# the ACTUAL current API: the three format generators, the CLI entry point,
# and the manifest-integrity properties that are independent of the generator
# surface (component presence, git tracking, declared-vs-actual sha256).

import hashlib
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import generate_sbom
from build_public_export import public_safe_excluded_paths
import publication_policy


def _policy_excluded(path: str) -> bool:
    """Ask the canonical policy, which is the authority on exclusion.

    The generated export lists concrete excluded paths only; it cannot answer for
    paths matched by an exclude glob (the four PGF fonts), and a manifest component
    for a policy-excluded path is legitimately absent from disk.
    """
    policy = publication_policy.load_policy(ROOT / "assets" / "public_source_profile.json")
    returned: bool = policy.resolve(path).is_excluded
    return returned

RELEASE_MANIFEST = ROOT / "assets" / "release_manifest.json"
PY_LOCK = ROOT / "tools" / "requirements-lock.txt"


def load_manifest() -> dict:
    if not RELEASE_MANIFEST.is_file():
        raise AssertionError("assets/release_manifest.json must exist")
    with RELEASE_MANIFEST.open("r", encoding="utf-8") as stream:
        returned: dict[str, Any] = json.load(stream)
        return returned


def load_sbom_inputs() -> tuple[dict, list[dict]]:
    data = load_manifest()
    py_packages = generate_sbom.parse_python_lockfile(PY_LOCK)
    return data, py_packages


def sha256_of(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1 << 16), b""):
            digest.update(chunk)
    return digest.hexdigest()


class TestReleaseManifest(unittest.TestCase):
    def test_manifest_basics(self):
        data = load_manifest()
        self.assertEqual(data["name"], "nakagawa-recomp")
        self.assertEqual(data["license"], "GPL-3.0-or-later")

    def test_clay_layout_family_is_pinned_to_its_manifest_commit(self):
        family = next(
            item for item in load_manifest()["provenance_families"]
            if item.get("id") == "clay-layout"
        )
        self.assertEqual(family["license"], "Zlib")
        self.assertEqual(family["origin"], "https://github.com/nicbarker/clay")
        self.assertEqual(
            family["revision"],
            "main / e6cc36941ab2af5d81107617039d6f527a1c660b",
        )
        self.assertEqual(family["notice_path"], "third_party/clay/LICENSE.md")
        self.assertEqual(family["evidence_path"], "third_party/clay/PROVENANCE.md")
        manifest = (ROOT / family["evidence_path"]).read_text(encoding="utf-8")
        self.assertIn("`e6cc36941ab2af5d81107617039d6f527a1c660b`", manifest)
        self.assertIn("linked into the player", family["disposition"])

    def test_stb_image_and_kenney_families_are_pinned_public_domain(self):
        families = {item.get("id"): item for item in load_manifest()["provenance_families"]}
        stb = families["stb-image"]
        self.assertEqual(stb["license"], "Unlicense")
        self.assertEqual(stb["origin"], "https://github.com/nothings/stb")
        self.assertIn("6b5799bae8a1fe3792691ef4b72ae26434c3e799", stb["revision"])
        self.assertEqual(stb["notice_path"], "third_party/stb/LICENSE")
        self.assertEqual(stb["evidence_path"], "third_party/stb/PROVENANCE.md")
        self.assertNotIn("kenney-ui-assets", families)
        prompts = families["kenney-input-prompts"]
        sounds = families["kenney-interface-sounds"]
        # One row per pack: each names its own page, archive and licence file, so the SPDX package built
        # from a row gives the right download location and notice for that pack.
        for family, page, archive, notice in (
            (prompts, "https://kenney.nl/assets/input-prompts",
             "ac2fcf599080b0f3ba2d174c9474db6df1a0e96ff0662580e2da79a122ab78a1",
             "third_party/kenney/input-prompts/License.txt"),
            (sounds, "https://kenney.nl/assets/interface-sounds",
             "f2193d072726d6758a5f7871b2dcc54dcce0d5c35c6f0a62f92549b327c81232",
             "third_party/kenney/interface-sounds/License.txt"),
        ):
            with self.subTest(family=family["id"]):
                self.assertEqual(family["license"], "CC0-1.0")
                self.assertEqual(family["origin"], page)
                self.assertIn(archive, family["revision"])
                self.assertEqual(family["notice_path"], notice)
                self.assertEqual(family["evidence_path"], "third_party/kenney/PROVENANCE.md")
                manifest = (ROOT / family["evidence_path"]).read_text(encoding="utf-8")
                self.assertIn(f"| `{page}` |", manifest)
                self.assertIn(f"| `{archive}` |", manifest)
        self.assertNotIn(sounds["revision"].split()[-1], prompts["revision"])
        self.assertNotIn(prompts["revision"].split()[-1], sounds["revision"])
        for family in (stb, prompts, sounds):
            self.assertTrue((ROOT / family["notice_path"]).is_file(), family["notice_path"])
            self.assertTrue((ROOT / family["evidence_path"]).is_file(), family["evidence_path"])

    def test_stb_vorbis_family_is_pinned_public_domain(self):
        """#2207: the launcher music's decoder, linked into the player, is in the SBOM. Its
        own file carries its licence text; third_party/stb/LICENSE is stb_image's pin."""
        families = {item.get("id"): item for item in load_manifest()["provenance_families"]}
        vorbis = families["stb-vorbis"]
        self.assertEqual(vorbis["license"], "Unlicense")
        self.assertEqual(vorbis["origin"], "https://github.com/nothings/stb")
        self.assertIn("9f755b604db3492df2cbeb39bf84b81e3e3932e3", vorbis["revision"])
        self.assertEqual(vorbis["notice_path"], "third_party/stb/stb_vorbis.c")
        self.assertEqual(vorbis["evidence_path"], "third_party/stb/PROVENANCE.md")
        self.assertIn("linked into the player", vorbis["disposition"])
        notice = (ROOT / vorbis["notice_path"]).read_text(encoding="utf-8")
        self.assertIn("Public Domain (www.unlicense.org)", notice)
        evidence = (ROOT / vorbis["evidence_path"]).read_text(encoding="utf-8")
        self.assertIn("9f755b604db3492df2cbeb39bf84b81e3e3932e3", evidence)

    def test_monocypher_family_is_pinned_cc0_and_its_player_link_matches_the_build(self):
        family = next(
            item for item in load_manifest()["provenance_families"]
            if item.get("id") == "monocypher-ed25519"
        )
        self.assertEqual(family["license"], "CC0-1.0")
        self.assertEqual(family["origin"], "https://github.com/LoupVaillant/Monocypher")
        self.assertEqual(
            family["revision"],
            "4.0.3 / ab2b16dd619ad5f6979a4fbe69cfa324a6fcc35f",
        )
        self.assertEqual(family["notice_path"], "third_party/monocypher/LICENCE.md")
        self.assertEqual(family["evidence_path"], "third_party/monocypher/PROVENANCE.md")
        # The player links Monocypher for the signed update check exactly when the
        # build puts it in PLAYER_SRCS (through UPDATE_SIG_SRCS); the release
        # disposition, which the SBOM publishes, must say the same.
        pipeline = (ROOT / "mk" / "pipeline.mk").read_text(encoding="utf-8")
        assignments = {}
        for line in pipeline.splitlines():
            name, sep, value = line.partition(":=")
            if sep and name.strip().isidentifier():
                assignments.setdefault(name.strip(), value.split())
        player_sources = assignments["PLAYER_SRCS"]
        if "$(UPDATE_SIG_SRCS)" in player_sources:
            player_sources = player_sources + assignments["UPDATE_SIG_SRCS"]
        linked = "third_party/monocypher/monocypher.c" in player_sources
        self.assertTrue(linked, "mk/pipeline.mk no longer links Monocypher into the player")
        self.assertIn("linked into the player", family["disposition"])
        self.assertNotIn("not linked", family["disposition"])

    def test_ppsspp_lineage_family_records_no_unsupported_revision(self):
        families = {item.get("id"): item for item in load_manifest()["provenance_families"]}
        lineage = families["ppsspp"]
        vfpu = families["vfpu"]
        # f0baf3ade7 is the pin of the VFPU tables alone (assets/vfpu/PROVENANCE.json);
        # the inherited runtime's PPSSPP revision is unknown (src/rt/PROVENANCE.md).
        vfpu_record = json.loads((ROOT / "assets" / "vfpu" / "PROVENANCE.json").read_text(encoding="utf-8"))
        self.assertEqual(vfpu["revision"], vfpu_record["source_commit"])
        self.assertNotIn(vfpu_record["source_commit"], lineage["revision"])
        self.assertTrue(lineage["revision"].startswith("unknown"), lineage["revision"])
        self.assertIn("src/rt/PROVENANCE.md", lineage["revision"])
        gap = (ROOT / "src" / "rt" / "PROVENANCE.md").read_text(encoding="utf-8")
        self.assertIn("The exact PPSSPP revision of every inherited file is **unknown**", gap)
        for pin in ("da17b0e1db209206a407d097d132201e516e3855", "4e109dd6ae34cbcb39751bb7647d345569700161"):
            self.assertIn(pin, lineage["revision"])
            self.assertIn(pin, gap)

    def test_project_korean_font_source_is_an_approved_pinned_binary(self):
        data = load_manifest()
        component = next(
            item for item in data["components"]
            if item.get("id") == "fixture-fonts-gowundodum-regular"
        )
        pin = json.loads(
            (ROOT / "tests" / "fixtures" / "fonts" / "gowundodum" / "PIN.json").read_text(encoding="utf-8")
        )
        self.assertEqual(component["source_path"], "tests/fixtures/fonts/gowundodum/GowunDodum-Regular.ttf")
        self.assertEqual(component["upstream_origin"], "https://github.com/google/fonts")
        self.assertEqual(component["license"], "OFL-1.1")
        self.assertEqual(component["notice_path"], "tests/fixtures/fonts/gowundodum/OFL.txt")
        self.assertEqual(component["disposition"], "approved_binary")
        self.assertEqual(component["hashes"]["sha256"], pin["sha256"])
        self.assertEqual(component["hashes"]["sha256"], sha256_of(ROOT / component["source_path"]))

    def test_generate_spdx23_shape(self):
        data, py_packages = load_sbom_inputs()
        sbom = generate_sbom.generate_spdx23(data, py_packages)
        self.assertEqual(sbom["spdxVersion"], "SPDX-2.3")
        self.assertEqual(sbom["dataLicense"], "CC0-1.0")
        self.assertGreater(len(sbom["packages"]), 1, "SPDX 2.3 must include lockfile-derived packages")

        root_pkg = next(
            p for p in sbom["packages"] if p["SPDXID"] == "SPDXRef-Package-nakagawa-recomp"
        )
        # The package links GPL-3.0-only parts (xBRZ, the pspdecrypt ports) beside the project's
        # GPL-3.0-or-later code, so it declares both (maintainer decision 2026-11-19).
        self.assertEqual(root_pkg["licenseDeclared"], "GPL-3.0-or-later AND GPL-3.0-only")
        self.assertEqual(root_pkg["licenseConcluded"], "GPL-3.0-or-later AND GPL-3.0-only")
        # The project-level declaration in the release manifest stays GPL-3.0-or-later.
        self.assertEqual(data["license"], "GPL-3.0-or-later")

        spdx_ids = {p["SPDXID"] for p in sbom["packages"]}
        self.assertEqual(len(spdx_ids), len(sbom["packages"]), "SPDX 2.3 package IDs must be unique")

    def test_generate_spdx23_ingests_components_and_lockfiles(self):
        data, py_packages = load_sbom_inputs()
        sbom = generate_sbom.generate_spdx23(data, py_packages)

        for comp in data.get("components", []):
            c_id = f"SPDXRef-comp-{comp.get('id', 'unknown')}"
            self.assertIn(c_id, {p["SPDXID"] for p in sbom["packages"]},
                          f"component {comp.get('id')} must appear in SPDX 2.3 packages")

        root_id = "SPDXRef-Package-nakagawa-recomp"
        depends = [
            r for r in sbom["relationships"]
            if r["spdxElementId"] == root_id and r["relationshipType"] == "DEPENDS_ON"
        ]
        self.assertGreater(len(depends), 0, "root must DEPENDS_ON release components")

    def test_generate_spdx301_shape(self):
        data, py_packages = load_sbom_inputs()
        sbom3 = generate_sbom.generate_spdx301(data, py_packages)

        self.assertEqual(sbom3["@context"], "https://spdx.org/rdf/3.0.1/spdx-context.jsonld")
        graph = sbom3["@graph"]
        self.assertGreater(len(graph), 0)
        types = {e.get("@type") for e in graph}
        self.assertIn("spdx:SpdxDocument", types)
        self.assertIn("spdx:Package", types)

        root_pkg = next(e for e in graph if e.get("spdx:name") == "nakagawa-recomp")
        self.assertEqual(root_pkg["spdx:concludedLicense"], "GPL-3.0-or-later AND GPL-3.0-only")
        self.assertEqual(root_pkg["spdx:declaredLicense"], "GPL-3.0-or-later AND GPL-3.0-only")

        ids = [e.get("@id") for e in graph]
        self.assertEqual(len(ids), len(set(ids)), "SPDX 3 graph element ids must be unique")

    def test_generate_cyclonedx_shape(self):
        data, py_packages = load_sbom_inputs()
        cd = generate_sbom.generate_cyclonedx(data, py_packages)

        self.assertEqual(cd["bomFormat"], "CycloneDX")
        self.assertEqual(cd["specVersion"], "1.5")
        self.assertGreater(len(cd["components"]), 1, "CycloneDX must include lockfile-derived components")

        app = cd["components"][0]
        self.assertEqual(app["type"], "application")
        self.assertEqual(app["name"], "nakagawa-recomp")
        self.assertEqual(app["licenses"], [{"expression": "GPL-3.0-or-later AND GPL-3.0-only"}])

        # CycloneDX uniqueness is carried by bom-ref/purl, not the display name
        # (a package can legitimately appear at multiple install paths).
        purls = [c.get("purl") for c in cd["components"] if c.get("purl")]
        self.assertGreater(len(purls), 0, "CycloneDX libraries must carry purls")
        self.assertEqual(len(purls), len(set(purls)), "CycloneDX purls must be unique")

    def test_cli_writes_all_three_formats(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            spdx_out = tmp_path / "spdx23.json"
            spdx3_out = tmp_path / "spdx301.json"
            cd_out = tmp_path / "cyclonedx.json"

            code = generate_sbom.main([
                "--manifest", str(RELEASE_MANIFEST),
                "--py-lock", str(PY_LOCK),
                "--spdx-out", str(spdx_out),
                "--spdx3-out", str(spdx3_out),
                "--cyclonedx-out", str(cd_out),
            ])
            self.assertEqual(code, 0)

            self.assertTrue(spdx_out.is_file())
            self.assertTrue(spdx3_out.is_file())
            self.assertTrue(cd_out.is_file())

            spdx_doc = json.loads(spdx_out.read_text(encoding="utf-8"))
            self.assertEqual(spdx_doc["spdxVersion"], "SPDX-2.3")
            spdx3_doc = json.loads(spdx3_out.read_text(encoding="utf-8"))
            self.assertIn("@graph", spdx3_doc)
            cd_doc = json.loads(cd_out.read_text(encoding="utf-8"))
            self.assertEqual(cd_doc["bomFormat"], "CycloneDX")

    def test_manifest_integrity_all_entries_and_git_tracking(self):
        data = load_manifest()
        git_tracked: set[str] | None
        try:
            git_ls = subprocess.run(["git", "ls-files"], cwd=ROOT, capture_output=True, text=True, check=True).stdout.splitlines()
            git_tracked = set(git_ls)
        except (OSError, subprocess.CalledProcessError) as exc:
            # No Git evidence here (git missing, a refused or corrupt repository, an export tree
            # without .git): the tracking assertions are a visible skipped subtest, never a pass.
            git_tracked = None
            with self.subTest(check="git tracking"):
                self.skipTest(f"git ls-files unavailable ({exc}); tracking assertions not run")
        self._check_manifest_integrity(data, git_tracked)

    def _check_manifest_integrity(self, data: dict, git_tracked: set[str] | None) -> None:
        components = data.get("components") or []
        self.assertTrue(components, "release manifest has no components to check")
        # A materialized public-safe export keeps the full manifest but not the
        # profile-excluded component files; skip exactly those entries and hold
        # every remaining component to the same presence/tracking/hash contract.
        excluded = public_safe_excluded_paths(ROOT)

        for comp in components:
            comp_id = comp["id"]
            presence = comp.get("presence", "tracked_file")
            notice_p = comp.get("notice_path")

            if notice_p:
                notice_full = ROOT / notice_p
                self.assertTrue(notice_full.is_file(), f"Component {comp_id} notice_path {notice_p} does not exist")
                if git_tracked is not None and notice_p not in ("NOTICE.md", "LICENSE"):
                    self.assertIn(notice_p, git_tracked, f"Notice path {notice_p} must be tracked in Git")

            if presence == "tracked_file":
                src_p = comp.get("source_path")
                self.assertIsNotNone(src_p, f"Component {comp_id} missing source_path")
                if src_p in excluded or _policy_excluded(src_p):
                    continue
                full_src = ROOT / src_p
                self.assertTrue(full_src.is_file(), f"Component {comp_id} source_path {src_p} does not exist on disk")

                if git_tracked is not None:
                    self.assertIn(src_p, git_tracked, f"Component {comp_id} source_path {src_p} must be tracked in Git")

                declared_sha = comp.get("hashes", {}).get("sha256")
                self.assertIsNotNone(declared_sha, f"Component {comp_id} missing sha256 hash")
                self.assertTrue(len(declared_sha) == 64 and all(c in "0123456789abcdefABCDEF" for c in declared_sha),
                                f"Component {comp_id} sha256 is not 64-hex string: {declared_sha}")
                self.assertNotEqual(len(declared_sha), 40, f"Component {comp_id} sha256 confused with Git blob ID")

                actual_sha = sha256_of(full_src)
                self.assertEqual(declared_sha.lower(), actual_sha.lower(),
                                f"Component {comp_id} declared sha256 does not match actual file bytes")

            elif presence == "required":
                src_p = comp.get("source_path")
                self.assertIsNotNone(src_p, f"Component {comp_id} missing source_path")
                if comp.get("type") == "library" and comp.get("relationship") == "DEPENDS_ON":
                    # A runtime library the build depends on (SDL3.dll) is staged from outside the
                    # tree, as publish_audit's orphan check also treats it; it pins no bytes here.
                    self.assertNotIn("sha256", comp.get("hashes", {}),
                                     f"External library {comp_id} must not pin bytes the tree does not hold")
                    continue
                if src_p in excluded or _policy_excluded(src_p):
                    continue
                full_src = ROOT / src_p
                self.assertTrue(full_src.is_file(), f"Component {comp_id} source_path {src_p} does not exist on disk")
                if git_tracked is not None:
                    self.assertIn(src_p, git_tracked, f"Component {comp_id} source_path {src_p} must be tracked in Git")
                declared_sha = comp.get("hashes", {}).get("sha256")
                if declared_sha is not None:
                    self.assertEqual(declared_sha.lower(), sha256_of(full_src),
                                     f"Component {comp_id} declared sha256 does not match actual file bytes")

            elif presence == "excluded_from_public_profile":
                src_p = comp.get("source_path")
                self.assertIsNotNone(src_p, f"Component {comp_id} missing source_path")
                self.assertTrue(src_p in excluded or _policy_excluded(src_p),
                                f"Component {comp_id} claims exclusion, but the policy does not exclude {src_p}")
                self.assertIs(comp.get("public_scope_included"), False,
                              f"Excluded component {comp_id} must declare public_scope_included false")
                self.assertTrue(comp.get("optional", False), f"Excluded component {comp_id} must be marked optional")

            elif presence == "tracked_collection":
                prov_p = comp.get("provenance_path")
                self.assertIsNotNone(prov_p, f"Component {comp_id} missing provenance_path")
                self.assertTrue((ROOT / prov_p).is_file(), f"Component {comp_id} provenance_path {prov_p} does not exist")
                if git_tracked is not None:
                    self.assertIn(prov_p, git_tracked, f"Component {comp_id} provenance_path {prov_p} must be tracked in Git")
                self.assertNotIn("source_path", comp, f"Collection component {comp_id} must not claim a single fake source_path")

            elif presence == "notice_lineage":
                self.assertNotIn("source_path", comp, f"Lineage component {comp_id} must not claim a single fake source_path")

            elif presence == "optional_local_or_external":
                self.assertTrue(comp.get("optional", False), f"External runtime library {comp_id} must be marked optional")

            else:
                self.fail(f"Component {comp_id} has unknown presence {presence!r}")

    def test_integrity_check_covers_every_presence_value(self):
        """Failing-before: only four presence values had a branch, so a 'required' file that was
        deleted, untracked or re-pinned, a wrong exclusion claim and a misspelled presence all passed."""
        tracked = set(subprocess.run(["git", "ls-files"], cwd=ROOT, capture_output=True, text=True,
                                     check=True).stdout.splitlines())
        base = {"notice_path": "NOTICE.md", "type": "source", "relationship": "CONTAINS"}
        real = "tools/test_release_manifest.py"
        cases: dict[str, tuple[dict, set[str]]] = {
            "unknown presence": ({"presence": "requird", "source_path": real}, tracked),
            "required file missing": ({"presence": "required", "source_path": "tools/no_such_component.py"}, tracked),
            "required file untracked": ({"presence": "required", "source_path": real}, tracked - {real}),
            "required stale pin": ({"presence": "required", "source_path": real,
                                    "hashes": {"sha256": "0" * 64}}, tracked),
            "exclusion not in policy": ({"presence": "excluded_from_public_profile", "source_path": real,
                                         "public_scope_included": False, "optional": True}, tracked),
        }
        for name, (fields, git) in cases.items():
            with self.subTest(case=name):
                with self.assertRaises(AssertionError):
                    self._check_manifest_integrity({"components": [{"id": name, **base, **fields}]}, git)
        good = {"id": "good", **base, "presence": "required", "source_path": real,
                "hashes": {"sha256": sha256_of(ROOT / real)}}
        self._check_manifest_integrity({"components": [good]}, tracked)

    def test_git_failure_is_a_visible_skip_not_a_pass(self):
        """Failing-before: a bare `except Exception` turned every tracking assertion off silently."""
        for error in (FileNotFoundError("git"), subprocess.CalledProcessError(128, ["git", "ls-files"])):
            with self.subTest(error=type(error).__name__):
                inner = TestReleaseManifest("test_manifest_integrity_all_entries_and_git_tracking")
                result = unittest.TestResult()
                with mock.patch.object(subprocess, "run", side_effect=error):
                    inner.run(result)
                self.assertEqual(result.failures + result.errors, [])
                self.assertEqual(len(result.skipped), 1, result.skipped)
                self.assertIn("tracking assertions not run", result.skipped[0][1])
        inner = TestReleaseManifest("test_manifest_integrity_all_entries_and_git_tracking")
        result = unittest.TestResult()
        with mock.patch.object(subprocess, "run", side_effect=ValueError("not a git failure")):
            inner.run(result)
        self.assertEqual(len(result.errors), 1, "an unexpected error must not be swallowed")

    def test_vfpu_collection_has_no_fake_provenance_checksum(self):
        data = load_manifest()
        vfpu_comp = next(c for c in data.get("components", []) if c.get("id") == "vfpu-lut-tables")
        self.assertNotIn("source_path", vfpu_comp, "VFPU collection must not claim a single fake source_path")
        self.assertEqual(vfpu_comp.get("presence"), "tracked_collection")

        prov_p = vfpu_comp.get("provenance_path")
        self.assertIsNotNone(prov_p)
        self.assertTrue((ROOT / prov_p).is_file(), f"VFPU provenance_path {prov_p} must exist")

    def test_toolchain_policy_declared_and_truthful_release_locks(self):
        data = load_manifest()
        self.assertNotIn("toolchain_locks", data, "stale toolchain_locks must be removed")
        self.assertIn("toolchain_policy", data, "manifest must declare toolchain_policy")
        policy = data["toolchain_policy"]
        self.assertIsInstance(policy, dict)
        expected = {"compiler", "make", "python", "sdl3", "vulkan_sdk"}
        self.assertEqual(set(policy.keys()), expected)
        locks = data.get("release_locks", {})
        self.assertEqual(locks.get("status"), "DEPENDENCY_LOCKS_AND_TOOLCHAIN_POLICY_VERIFIED")
        self.assertNotEqual(locks.get("status"), "REPRODUCIBLE_MANIFEST_VERIFIED")
        self.assertIn("toolchain policy", locks.get("comment", "").lower())

    def test_public_product_has_no_web_ui_or_npm_lock(self):
        data = load_manifest()
        self.assertEqual(set(data["lockfiles"]), {"python"})
        self.assertFalse((ROOT / "interface").exists())
        release_notes = (ROOT / "docs" / "RELEASE_NOTES_v0.0.1.md").read_text(encoding="utf-8")
        self.assertNotIn("dashboard", release_notes.lower())



if __name__ == "__main__":
    unittest.main()
