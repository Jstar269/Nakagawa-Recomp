# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Release gate: no bundled binary or declared component ships without a license.

The gate answers one question for the native package: does every DLL a
packaging route can copy, and every component in
``assets/third_party_components.json``, carry an SPDX identifier and a license
text that is actually in the tree?

It builds the notices from the source of truth rather than from a second literal,
so adding a component without a notice is a failing test rather than a silent gap.
"""

from __future__ import annotations

import copy
import hashlib
import json
from pathlib import Path
import fnmatch
import itertools
import re
import sys
import tempfile
import unittest
from unittest.mock import patch
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import package_notices
import stage_runtime_dlls
from package_notices import PackageRouteError

INVENTORY_IDENTITY = "assets/third_party_components.json"
PY_LOCKFILE = "tools/requirements-lock.txt"


def inventory() -> dict:
    returned: dict[str, Any] = package_notices.load_component_inventory()
    return returned


def all_component_records(data: dict) -> dict[str, dict]:
    """Return every recorded component keyed by a stable identifier."""
    records: dict[str, dict] = {}
    native = data["native"]
    for dll_name, record in native["dlls"].items():
        records[f"native.dlls.{dll_name}"] = record
    for index, record in enumerate(native.get("linked_components", [])):
        records[f"native.linked_components[{index}]"] = record
    for index, record in enumerate(native.get("host_resolved_components", [])):
        records[f"native.host_resolved_components[{index}]"] = record
    for index, record in enumerate(native.get("repository_components", [])):
        records[f"native.repository_components[{index}]"] = record
    if "project_output" in native:
        records["native.project_output"] = native["project_output"]
    return records


def undigested_license_texts(records: dict[str, dict]) -> set[tuple[str, str]]:
    """Return (component, file) for every license text without a lowercase 64-hex sha256."""
    missing: set[tuple[str, str]] = set()
    for key, record in records.items():
        for entry in record.get("license_texts", []):
            digest = entry.get("sha256")
            if not (isinstance(digest, str) and re.fullmatch(r"[0-9a-f]{64}", digest)):
                missing.add((key, entry["file"]))
    return missing


class TestThirdPartyComponentInventory(unittest.TestCase):
    """Every declared component is complete enough to ship a notice for."""

    def setUp(self) -> None:
        self.data = inventory()
        self.records = all_component_records(self.data)

    def test_inventory_declares_components(self) -> None:
        self.assertGreaterEqual(len(self.records), 6, "the inventory must describe the shipped set")

    def test_every_component_has_a_resolved_license_identifier(self) -> None:
        for key, record in self.records.items():
            with self.subTest(component=key):
                spdx_id = record.get("spdx_id")
                self.assertTrue(spdx_id, f"{key} has no spdx_id")
                self.assertNotIn("NOASSERTION", str(spdx_id), f"{key} resolves to NOASSERTION")
                self.assertNotIn("UNKNOWN", str(spdx_id), f"{key} resolves to UNKNOWN")

    def test_every_component_license_text_is_present_and_nonempty(self) -> None:
        for key, record in self.records.items():
            with self.subTest(component=key):
                texts = record.get("license_texts")
                self.assertTrue(texts, f"{key} declares no license_texts")
                assert texts is not None
                for entry in texts:
                    path = ROOT / entry["file"]
                    self.assertTrue(path.is_file(), f"{key} license text missing: {entry['file']}")
                    self.assertTrue(
                        path.read_text(encoding="utf-8", errors="replace").strip(),
                        f"{key} license text is empty: {entry['file']}",
                    )

    def test_every_license_text_records_a_digest_unless_it_is_the_projects_own(self) -> None:
        """Only the project's own LICENSE, under its recorded digest_policy, may go undigested."""
        self.assertEqual(undigested_license_texts(self.records), {("native.project_output", "LICENSE")})
        (entry,) = self.data["native"]["project_output"]["license_texts"]
        self.assertIsNone(entry["sha256"])
        self.assertTrue(entry.get("digest_policy"), "the undigested project LICENSE must say why")

    def test_a_third_party_license_text_without_a_digest_is_reported(self) -> None:
        """Vacuity guard: dropping or nulling a component's digest is a finding, not a skip."""
        dll_name = next(iter(self.data["native"]["dlls"]))
        for label, change in (("missing", lambda entry: entry.pop("sha256")),
                              ("null", lambda entry: entry.update(sha256=None)),
                              ("short", lambda entry: entry.update(sha256="ab" * 8))):
            with self.subTest(case=label):
                data = copy.deepcopy(self.data)
                entry = data["native"]["dlls"][dll_name]["license_texts"][0]
                change(entry)
                self.assertIn((f"native.dlls.{dll_name}", entry["file"]),
                              undigested_license_texts(all_component_records(data)))

    def test_recorded_license_texts_match_their_recorded_digest(self) -> None:
        """A license text may not be edited into the tree without re-recording it."""
        undigested = undigested_license_texts(self.records)
        for key, record in self.records.items():
            for entry in record.get("license_texts", []):
                if (key, entry["file"]) in undigested:
                    continue  # the test above allows exactly one: the project's own LICENSE
                digest = entry["sha256"]
                with self.subTest(component=key, text=entry["file"]):
                    actual = hashlib.sha256((ROOT / entry["file"]).read_bytes()).hexdigest()
                    self.assertEqual(
                        actual, digest,
                        f"{entry['file']} no longer matches the digest recorded in {INVENTORY_IDENTITY}",
                    )

    def test_old_mit_grant_is_recorded_as_mit_modern_variant(self) -> None:
        """The 'without written agreement' grant (HarfBuzz's COPYING) is SPDX MIT-Modern-Variant, not MIT.

        HarfBuzz's record also ships src/ms-use/COPYING, an MIT grant, so its expression names both. A
        library with HarfBuzz built in (libSDL3_ttf.so.0, #306) names it among its other components.
        """
        for key, record in self.records.items():
            for entry in record.get("license_texts", []):
                text = " ".join((ROOT / entry["file"]).read_text(encoding="utf-8", errors="replace").split())
                if "without written agreement and without license or royalty fees" not in text:
                    continue
                with self.subTest(component=key, text=entry["file"]):
                    if key == "native.dlls.libharfbuzz-0.dll":
                        self.assertEqual(record["spdx_id"], "MIT-Modern-Variant AND MIT")
                    else:
                        self.assertIn("MIT-Modern-Variant", re.findall(r"[A-Za-z0-9.+-]+", record["spdx_id"]))

    def test_harfbuzz_records_the_subdirectory_licence_of_its_compiled_tables(self) -> None:
        """HarfBuzz's COPYING defers to subdirectory COPYING files; the one whose inputs are compiled in ships.

        At the packaged release, src/ms-use/COPYING (MIT, Microsoft) is the licence of the
        data files gen-use-table.py and gen-vowel-constraints.py turn into tables built into
        libharfbuzz-0.dll. The MSYS2 package installs only the top-level COPYING, so the text
        comes from upstream at the tag the pinned package version names; a version bump fails
        here until the subdirectory texts are checked again at the new tag.
        """
        record = self.data["native"]["dlls"]["libharfbuzz-0.dll"]
        top = (ROOT / record["license_texts"][0]["file"]).read_text(encoding="utf-8")
        self.assertIn("see individual\nfiles names COPYING in subdirectories", top)
        entries = {entry["file"]: entry for entry in record["license_texts"]}
        ms_use = entries.get("third_party/licenses/harfbuzz/ms-use-COPYING.txt")
        self.assertIsNotNone(ms_use, "libharfbuzz-0.dll does not record the src/ms-use/COPYING text")
        assert ms_use is not None
        self.assertIn("Copyright (c) Microsoft Corporation.",
                      (ROOT / ms_use["file"]).read_text(encoding="utf-8"))
        self.assertRegex(ms_use.get("sha256") or "", r"^[0-9a-f]{64}$")
        self.assertNotIn("toolchain_license_rel", ms_use, "the MSYS2 package does not install this text")
        prereqs = json.loads((ROOT / "assets/prereq_manifest.json").read_text(encoding="utf-8"))
        pinned = next(
            entry["version"] for entry in prereqs["artifacts"]
            if entry.get("id") == "mingw-w64-ucrt-x86_64-harfbuzz"
        )
        upstream_tag = pinned.rsplit("-", 1)[0]
        self.assertIn(f"src/ms-use/COPYING at tag {upstream_tag} (commit ", ms_use["copied_from"])

    def _pinned_msys2_version(self, package: str) -> str:
        """The upstream version of the pinned MSYS2 binary package ("2.15.0" from "2.15.0-1")."""
        prereqs = json.loads((ROOT / "assets/prereq_manifest.json").read_text(encoding="utf-8"))
        pinned: str = next(
            entry["version"] for entry in prereqs["artifacts"]
            if entry.get("id") == f"mingw-w64-ucrt-x86_64-{package}"
        )
        return pinned.rsplit("-", 1)[0]

    def _upstream_text(self, record: dict, file: str, origin: str, holders: tuple[str, ...]) -> dict:
        """The record's license_texts entry for *file*, imported from upstream at the pinned tag."""
        entries: dict[str, dict] = {entry["file"]: entry for entry in record["license_texts"]}
        entry = entries.get(file)
        self.assertIsNotNone(entry, f"{record['name']} does not record {file}")
        assert entry is not None
        text = (ROOT / file).read_text(encoding="utf-8")
        for holder in holders:
            self.assertIn(holder, text)
        self.assertRegex(entry.get("sha256") or "", r"^[0-9a-f]{64}$")
        self.assertNotIn("toolchain_license_rel", entry, "the MSYS2 package does not install this text")
        self.assertIn(origin, entry["copied_from"])
        self.assertRegex(entry["copied_from"], r"\(commit [0-9a-f]{40}\)")
        return entry

    def test_freetype_records_the_bdf_and_pcf_driver_licences(self) -> None:
        """libfreetype-6.dll compiles the BDF and PCF drivers and fthash; their X11-style notices ship.

        FreeType's LICENSE.TXT names src/bdf/README and src/pcf/README as the licences of the
        contributed drivers (on in modules.cfg, which the MSYS2 meson build reads) and of
        src/base/fthash.c, which ftbase.c always compiles. The MSYS2 package installs only
        FTL.TXT and GPLv2.TXT, so the texts come from upstream at the tag of the pinned
        package version; a version bump fails here until they are checked again at the new tag.
        """
        record = self.data["native"]["dlls"]["libfreetype-6.dll"]
        tag = "VER-" + self._pinned_msys2_version("freetype").replace(".", "-")
        for driver, holders in (
            ("bdf", ("Copyright (C) 2001-2002 by Francesco Zappa Nardelli",
                     "Copyright 2000 Computing Research Labs, New Mexico State University")),
            ("pcf", ("Copyright (C) 2000 by Francesco Zappa Nardelli",)),
        ):
            with self.subTest(driver=driver):
                self._upstream_text(
                    record, f"third_party/licenses/freetype/{driver}-README.txt",
                    f"src/{driver}/README at tag {tag} (commit ", holders,
                )
        self.assertEqual(record["spdx_id"], "FTL AND MIT")
        notices = " ".join(record.get("copyright_notices", []))
        self.assertIn("src/base/fthash.c", notices)
        self.assertIn("Copyright 2000 Computing Research Labs, New Mexico State University", notices)
        self.assertIn("Copyright 2001-2015 Francesco Zappa Nardelli", notices)

    def test_sdl3_records_the_yuv2rgb_and_hidapi_licences(self) -> None:
        """SDL3.dll compiles src/video/yuv2rgb (BSD-3-Clause) and, on Windows, hidapi; both notices ship.

        The MSYS2 PKGBUILD leaves SDL_HIDAPI at its default (ON) and SDL's CMakeLists always
        globs src/video/yuv2rgb. hidapi offers GPL-3.0, a BSD-style licence or its original
        licence; this distribution uses the BSD-style option, whose binary clause needs the text.
        """
        record = self.data["native"]["dlls"]["sdl3.dll"]
        tag = "release-" + self._pinned_msys2_version("sdl3")
        self._upstream_text(
            record, "third_party/licenses/sdl3/yuv2rgb-LICENSE.txt",
            f"src/video/yuv2rgb/LICENSE at tag {tag} (commit ", ("Copyright (c) 2016, Adrien Descamps",),
        )
        self._upstream_text(
            record, "third_party/licenses/sdl3/hidapi-LICENSE.txt",
            f"src/hidapi/LICENSE-bsd.txt at tag {tag} (commit ",
            ("Copyright (c) 2010, Alan Ott, Signal 11 Software",),
        )
        self.assertEqual(record["spdx_id"], "Zlib AND BSD-3-Clause")

    def test_libchdr_names_every_copyright_holder_of_its_linked_sources(self) -> None:
        """BSD-3-Clause binary redistribution reproduces every holder's notice, not just LICENSE.txt's."""
        libchdr = next(
            record for record in self.data["native"]["linked_components"] if record.get("id") == "libchdr"
        )
        notices = " ".join(libchdr.get("copyright_notices", []))
        sources = sorted((ROOT / "third_party/libchdr/src").glob("*.c")) + sorted(
            (ROOT / "third_party/libchdr/include/libchdr").glob("*.h")
        )
        holders: set[str] = set()
        for source in sources:
            text = source.read_text(encoding="utf-8", errors="replace")
            holders.update(m.strip() for m in re.findall(r"copyright-holders:\s*([^\r\n*]+)", text))
            holders.update(m.strip() for m in re.findall(r"^\s*Copyright ([A-Z][A-Za-z .]+?)\s*$", text, re.M))
        self.assertIn("Aaron Giles", holders)
        for holder in sorted(holders):
            with self.subTest(holder=holder):
                self.assertIn(holder, notices)

    def test_pcre2_pacman_ownership_uses_the_installed_version(self) -> None:
        package = "mingw-w64-ucrt-x86_64-pcre2"
        notice = ROOT / "third_party/licenses/PCRE2.txt"
        for version, filename in (("10.49-1", "LICENCE.md"), ("10.50-2", "LICENSE.md")):
            with self.subTest(version=version), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                toolchain = root / "ucrt64"
                installed = root / "var/lib/pacman/local" / f"{package}-{version}"
                installed.mkdir(parents=True)
                (installed / "desc").write_text(
                    f"%NAME%\n{package}\n\n%VERSION%\n{version}\n", encoding="utf-8",
                )
                rel = f"share/licenses/pcre2/{filename}"
                (installed / "files").write_text(
                    f"%FILES%\nucrt64/bin/libpcre2-8-0.dll\nucrt64/{rel}\n", encoding="utf-8",
                )
                license_path = toolchain / rel
                license_path.parent.mkdir(parents=True)
                license_path.write_bytes(notice.read_bytes())
                self._check_pacman_ownership(toolchain)

    def test_recorded_pacman_package_owns_the_dll_and_its_license_text(self) -> None:
        """The named MSYS2 package, where installed, really carries the DLL and toolchain_license_rel."""
        toolchain_root = package_notices.resolve_toolchain_root()
        if toolchain_root is None:
            self.skipTest("no MSYS2 toolchain on this host")
        self._check_pacman_ownership(toolchain_root)

    def _check_pacman_ownership(self, toolchain_root: Path) -> None:
        local_db = toolchain_root.parent / "var" / "lib" / "pacman" / "local"
        if not local_db.is_dir():
            self.skipTest("the toolchain has no pacman database")
        owned: dict[str, tuple[str, set[str]]] = {}
        for entry in local_db.iterdir():
            desc, files = entry / "desc", entry / "files"
            if not desc.is_file() or not files.is_file():
                continue
            metadata = desc.read_text(encoding="utf-8", errors="replace")
            name = re.search(r"%NAME%\n([^\n]+)", metadata)
            version = re.search(r"%VERSION%\n([^\n]+)", metadata)
            if name and version:
                owned[name.group(1).strip()] = (
                    version.group(1).strip(),
                    set(files.read_text(encoding="utf-8", errors="replace").lower().split()),
                )
        prefix = toolchain_root.name + "/"
        checked = 0
        for dll_name, record in self.data["native"]["dlls"].items():
            package = record.get("pacman_package")
            matches = [installed for name, installed in owned.items()
                       if package and re.fullmatch(rf"mingw-w64-[a-z0-9_]+-x86_64-{re.escape(package)}", name)]
            if not matches:
                continue
            installed_version, installed_files = matches[0]
            with self.subTest(dll=dll_name, package=package, version=installed_version):
                checked += 1
                self.assertIn((prefix + "bin/" + dll_name).lower(), installed_files)
                for entry in record.get("license_texts", []):
                    rel = entry.get("toolchain_license_rel")
                    if not rel:
                        continue
                    # PCRE2 10.49-1 shipped the same notice under its old spelling.
                    if package == "pcre2" and installed_version == "10.49-1":
                        rel = Path(rel).with_name("LICENCE.md").as_posix()
                    self.assertIn((prefix + rel).lower(), installed_files)
                    if package == "pcre2":
                        self.assertEqual(
                            hashlib.sha256((toolchain_root / rel).read_bytes()).hexdigest(),
                            entry["sha256"],
                        )
        if not checked:
            self.skipTest("none of the recorded MSYS2 packages is installed on this host")

    def test_gpl2_text_origin_does_not_claim_sal063_bytes(self) -> None:
        """GPL-2.0.txt is the 59 Temple Place revision; sal063's LICENSE is the 51 Franklin Street one."""
        gpl2 = ROOT / "third_party/licenses/GPL-2.0.txt"
        self.assertIn("59 Temple Place", gpl2.read_text(encoding="utf-8"))
        for key, record in self.records.items():
            for entry in record.get("license_texts", []):
                if entry["file"] != "third_party/licenses/GPL-2.0.txt":
                    continue
                with self.subTest(component=key):
                    self.assertNotIn("inherited with the sal063 lineage", entry["copied_from"])
                    self.assertIn("59 Temple Place", entry["copied_from"])

    def test_every_dll_a_copy_route_can_copy_has_a_record(self) -> None:
        """The obligation follows the copy list, not the conditional that guards it."""
        dll_records = {name.lower() for name in self.data["native"]["dlls"]}
        for route in self.data["native"]["copy_routes"]:
            for dll_name in route["copies"]:
                with self.subTest(route=route["id"], dll=dll_name):
                    self.assertIn(
                        dll_name.lower(), dll_records,
                        f"copy route {route['id']} copies {dll_name} but no license record exists for it",
                    )
                    record = self.data["native"]["dlls"][dll_name.lower()]
                    self.assertEqual(record["disposition"], "copied_into_package")

    def test_every_copy_route_names_a_tracked_script(self) -> None:
        """A relocated or deleted copy script must not leave a stale route behind."""
        import subprocess
        tracked = set(subprocess.run(
            ["git", "ls-files", "-z"], cwd=ROOT, capture_output=True, check=True,
        ).stdout.decode("utf-8").split("\0"))
        self.assertGreater(len(tracked), 1, "git ls-files returned no tracked paths")
        for route in self.data["native"]["copy_routes"]:
            with self.subTest(route=route["id"]):
                self.assertIn(
                    route["file"], tracked,
                    f"copy route {route['id']} names an untracked or missing file: {route['file']}",
                )

    def test_host_resolved_dlls_are_not_also_copied_into_a_package(self) -> None:
        """A host-resolved loader is recorded for attribution, never staged for redistribution."""
        staged = package_notices.packaged_dll_names()
        for record in self.data["native"].get("host_resolved_components", []):
            dll = record.get("dll", "").lower()
            if dll:
                with self.subTest(dll=dll):
                    self.assertNotIn(dll, staged)
        copied = {name.lower() for name in self.data["native"]["dlls"]}
        for host_dll in (d.lower() for d in self.data["native"].get("host_resolved_dlls", [])):
            if host_dll in copied:
                self.fail(f"{host_dll} is declared both host-resolved and copied into a package")

    def test_linux_library_records_name_the_commits_the_linux_build_pins(self) -> None:
        """#306: a Linux shared library has no pacman version, so its record names the commit the hosted
        Linux build compiles; moving that pin without the record (and its licence review) fails here."""
        workflow = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")
        for key, variable in (("libsdl3.so.0", "SDL3_COMMIT"), ("libsdl3_ttf.so.0", "SDL3_TTF_COMMIT")):
            with self.subTest(library=key):
                record = self.data["native"]["dlls"][key]
                pins = set(re.findall(rf"\b{variable}=([0-9a-f]{{40}})\b", workflow))
                self.assertEqual(pins, {record["upstream_revision"]})
                self.assertIn(record["upstream_revision"], record["note"])
                self.assertNotIn("pacman_package", record)

    def test_linux_install_route_copies_only_recorded_libraries_and_never_a_host_one(self) -> None:
        route = next(r for r in self.data["native"]["copy_routes"] if r["id"] == "linux-install-runtime")
        self.assertEqual(route["copies"], ["libSDL3.so.0", "libSDL3_ttf.so.0"])
        for name in route["copies"]:
            with self.subTest(library=name):
                self.assertFalse(package_notices.is_host_library(name))

    def test_system_dll_patterns_cover_the_measured_player_imports(self) -> None:
        """Every DLL the measured player imports is either a system library or recorded. The last one is what
        vulkan-1.dll loads: the release ZIP holds that file, and no package can be made while a name is unknown."""
        recorded = package_notices.known_runtime_dlls()
        for dll_name in (
            "KERNEL32.dll", "SHELL32.dll", "api-ms-win-crt-runtime-l1-1-0.dll",
            "SDL3.dll", "vulkan-1.dll", "libwinpthread-1.dll", "libgcc_s_seh-1.dll",
            "libstdc++-6.dll", "CFGMGR32.dll",
        ):
            with self.subTest(dll=dll_name):
                self.assertTrue(
                    package_notices.is_system_dll(dll_name) or dll_name.lower() in recorded,
                    f"{dll_name} is neither a recognized system library nor a recorded component",
                )


def _runtime_sources() -> list[Path]:
    """The C sources any build rule names under src/ or third_party/ (title runtime and player).

    Every Makefile, mk/*.mk and CMakeLists.txt is read, so a source added to the player
    (not only to mk/runtime_sources.mk) is reached too and cannot ship without a notice.
    """
    names: set[str] = set()
    for build_file in [ROOT / "Makefile", ROOT / "CMakeLists.txt", *sorted((ROOT / "mk").glob("*.mk"))]:
        if build_file.is_file():
            text = build_file.read_text(encoding="utf-8", errors="replace")
            names.update(re.findall(r"\b((?:src|third_party)/[\w./+-]+\.c)\b", text))
    return [ROOT / name for name in sorted(names) if (ROOT / name).is_file()]


def _vendored_directory(path: Path) -> Path | None:
    """The nearest vendored directory (a PROVENANCE.md beside an upstream licence text) holding path."""
    stops = {ROOT, ROOT / "src", ROOT / "src" / "rt"}
    for directory in (path.parent, *path.parent.parents):
        if directory in stops or ROOT not in directory.parents:
            return None
        if (directory / "PROVENANCE.md").is_file() and any(
            any(directory.glob(pattern)) for pattern in ("LICENSE*", "LICENCE*", "COPYING*", "License*", "MIT*", "Apache*")
        ):
            return directory
    return None


def _vendored_directories_in_runtime() -> dict[Path, list[str]]:
    """Map each vendored directory a runtime source compiles or includes to the sources that reach it."""
    reached: dict[Path, list[str]] = {}
    for source in _runtime_sources():
        candidates = [source.resolve()]
        for include in re.findall(r'^\s*#\s*include\s+"([^"]+)"', source.read_text(encoding="utf-8", errors="replace"), re.M):
            for base in (source.parent, ROOT / "src" / "rt"):
                resolved = (base / include).resolve()
                if resolved.is_file():
                    candidates.append(resolved)
                    break
        for candidate in candidates:
            directory = _vendored_directory(candidate)
            if directory is not None:
                reached.setdefault(directory, []).append(source.relative_to(ROOT).as_posix())
    return reached


class TestAndroidToolchainCredits(unittest.TestCase):
    """CREDITS.md names the versions android/toolchain/PROVENANCE.md pins (they drifted apart when the pins moved)."""

    #: How PROVENANCE.md's table pins each version, and how CREDITS.md's Android entries name it.
    PINS = (
        (r"\| `llvmorg-([\d.]+)`, release tarball", "**LLVM {} — the LLVM Project**"),
        (r"\| ([\d.]+), release tarball `make-", "**GNU make {} — "),
        (r"\| ([\d.]+), the official release `python-", "**CPython {} — "),
        (r"\| `openssl-([\d.]+)`", "OpenSSL {} (Apache-2.0)"),
        (r"it bundles \(OpenSSL [\d.]+ and SQLite ([\d.]+)\)", "SQLite {} (public domain)"),
        (r"\| `bzip2-([\d.]+)`", "bzip2 {} (bzip2-1.0.6 licence)"),
        (r"tukaani-project/xz\) \| `v([\d.]+)`", "XZ Utils {} (liblzma"),
        (r"facebook/zstd\) \| `v([\d.]+)`", "Zstandard {} (BSD-3-Clause) code in its `_bz2`"),
        # Four AOSP rows, which CREDITS.md names by one version, so they have to agree.
        (r"\[AOSP [^\]]+\]\([^)]*\) \| `(android-[\w.]+)`", "**Android Open Source Project, `{}`**"),
        (r"Khronos Vulkan-Headers\]\([^)]*\) \| `v([\d.]+)`", "**Khronos Vulkan-Headers v{}**"),
    )

    def test_the_android_credits_name_the_pinned_versions(self) -> None:
        pins = (ROOT / "android/toolchain/PROVENANCE.md").read_text(encoding="utf-8")
        credits = " ".join((ROOT / "CREDITS.md").read_text(encoding="utf-8").split())
        for pattern, form in self.PINS:
            with self.subTest(pin=pattern):
                versions = set(re.findall(pattern, pins))
                self.assertEqual(len(versions), 1, f"PROVENANCE.md should pin one version: {versions}")
                self.assertIn(form.format(versions.pop()), credits)


class TestRuntimeLinkedComponents(unittest.TestCase):
    """Every vendored component compiled into a title runtime is in the linked-component inventory."""

    def setUp(self) -> None:
        self.linked = inventory()["native"].get("linked_components", [])
        self.reached = _vendored_directories_in_runtime()

    def _records_for(self, directory: Path) -> list[dict]:
        prefix = directory.relative_to(ROOT).as_posix() + "/"
        return [
            record for record in self.linked
            if any(entry["file"].startswith(prefix) for entry in record.get("license_texts", []))
        ]

    def test_reach_includes_known_runtime_components(self) -> None:
        names = {directory.relative_to(ROOT).as_posix() for directory in self.reached}
        self.assertIn("third_party/xbrz", names)
        self.assertIn("src/rt/minimp3", names)

    def test_every_vendored_runtime_directory_has_a_linked_component(self) -> None:
        self.assertTrue(self.reached, "no vendored runtime directories were discovered")
        for directory, sources in sorted(self.reached.items()):
            with self.subTest(directory=directory.relative_to(ROOT).as_posix(), reached_from=sources[0]):
                self.assertTrue(self._records_for(directory), f"no linked component names {directory}")

    def test_runtime_component_notes_say_they_reach_the_runtime(self) -> None:
        for directory, sources in sorted(self.reached.items()):
            for record in self._records_for(directory):
                note = record.get("note")
                if not note:
                    continue
                with self.subTest(component=record["id"], reached_from=sources[0]):
                    self.assertNotIn("Not linked into the runtime", note)
                    self.assertIn("runtime", note)


_SOURCE_SUFFIXES = frozenset({
    ".c", ".h", ".cpp", ".hpp", ".cc", ".inc", ".hlsl", ".glsl", ".comp", ".vert", ".frag", ".geom", ".tesc",
    ".tese", ".py", ".mk", ".cmake", ".java", ".kt", ".s", ".asm", ".ld", ".ps1", ".sh", ".js", ".ts", ".rs",
})
_SPDX_LINE = re.compile(r"SPDX-License-Identifier:\s*([^\r\n]*)")
#: The one licence the project's own files carry; every other identifier needs a record.
_PROJECT_SPDX = "GPL-3.0-or-later"
#: A derivation statement; the whole comment line is read, so a URL anywhere on it counts.
_DERIVED_VERB = re.compile(r"\b(?:derived|adapted|translated|ported|taken|copied|imported)\s+from\b", re.IGNORECASE)
#: The AGENTS.md Section 7 labels ("PPSSPP-derived, not PSP-measured") and any other "<X>-derived".
_DERIVED_LABEL = re.compile(r"\b([A-Za-z][\w+.]*)-derived\b", re.IGNORECASE)
_URL = re.compile(r"https?://([A-Za-z0-9.-]+)/([\w.~-]+)/([\w.~-]+)")
#: "<X>-derived" prefixes that name a kind of evidence, not an upstream project.
_NOT_AN_UPSTREAM = frozenset({"emulator", "upstream", "project", "spec", "specification", "hardware", "measurement"})
_HEADER_LINES = 40
_STOP_DIRECTORIES = ("src", "src/rt", "src/core", "third_party", "third_party/licenses")


def _tracked_source_files(*roots: str) -> list[Path]:
    """Tracked source, shader and build files (not licence texts or data), by default under src/ and third_party/."""
    import subprocess

    listing = subprocess.run(
        ["git", "ls-files", "--", *(roots or ("src", "third_party"))],
        cwd=ROOT, capture_output=True, text=True, check=True,
    ).stdout.splitlines()
    return [ROOT / name for name in listing if Path(name).suffix.lower() in _SOURCE_SUFFIXES and (ROOT / name).is_file()]


def _header(path: Path, lines: int = _HEADER_LINES) -> list[str]:
    with path.open(encoding="utf-8", errors="replace") as stream:
        return list(itertools.islice(stream, lines))


def _spdx_groups(expression: str) -> list[set[str]]:
    """An SPDX expression as AND-ed groups of OR-ed identifiers, WITH exceptions dropped."""
    expression = re.sub(r"\s+WITH\s+[\w.-]+", "", expression.split("*/")[0].split("-->")[0]).strip(" \t|*`")
    groups = []
    for conjunct in re.split(r"\s+AND\s+", expression):
        alternatives = {token for token in re.findall(r"[A-Za-z0-9][A-Za-z0-9.+-]*", conjunct) if token != "OR"}
        if alternatives:
            groups.append(alternatives)
    return groups


def _vendored_directories() -> list[Path]:
    """Directories holding an upstream's files: a PROVENANCE.md that names its upstream, at or below third_party/
    or three levels down in src/ (src/core and src/rt hold the project's own per-file tables)."""
    found = []
    for base in (ROOT / "src", ROOT / "third_party"):
        for manifest in sorted(base.rglob("PROVENANCE.md")):
            directory = manifest.parent
            depth = len(directory.relative_to(base).parts)
            if (base.name == "src" and depth < 2) or (base.name == "third_party" and depth < 1):
                continue
            text = manifest.read_text(encoding="utf-8", errors="replace")
            if re.search(r"(?im)^#+\s*upstream|^- (?:repository|project):", text):
                found.append(directory)
    return found


#: How each build file names an asset it copies into the package. Gradle can copy through a variable
#: (``val vfpuTables = File(repoRoot, "assets/vfpu")``), so every asset path it builds from the checkout counts.
_ASSET_COPIES = {
    "CMakeLists.txt": re.compile(r'"\$\{CMAKE_CURRENT_SOURCE_DIR\}/(assets(?:/[^"]+)?)"\s+"\$<TARGET_FILE_DIR:'),
    "android/app/build.gradle.kts": re.compile(r'\b(?:repoRoot|playerRoot)(?:, "|\.resolve\("|\}?/)(assets(?:/[^"]+)?)"'),
}
_CMAKE_SET = re.compile(r'\bset\((\w+)\s+"([^"]*)"\)')
#: Copied files the project wrote itself.
_PROJECT_ASSETS = frozenset({
    "assets/enhancements/ucus98701-60hz.json",
    "assets/enhancements/ucus98744-60hz.json",
    "assets/fonts/ui/manifest.json",
    "assets/redump/PROVENANCE.md",
})
#: Copied folders whose upstream names no licence, so no SPDX identifier can be recorded, and the
#: sentence of their PROVENANCE.md that says so. A maintainer decides on a new one.
_ASSETS_WITHOUT_A_LICENCE = {"assets/redump/": "No page found states a licence for the datfiles."}


def _tracked_asset_files() -> list[str]:
    import subprocess

    return subprocess.run(
        ["git", "ls-files", "assets"], cwd=ROOT, capture_output=True, text=True, check=True
    ).stdout.splitlines()


def _copied_assets(build_file: str, text: str) -> list[str]:
    """The files and folders under assets/ that *build_file*, whose content is *text*, copies into the package."""
    if build_file == "CMakeLists.txt":
        for name, value in _CMAKE_SET.findall(text):
            text = text.replace("${" + name + "}", value)
    return _ASSET_COPIES[build_file].findall(text)


def _staged_assets() -> list[str]:
    """The files under assets/ that tools/stage_runtime_dlls.py puts beside the player."""
    with tempfile.TemporaryDirectory() as temp:
        target = Path(temp)
        stage_runtime_dlls._stage_bundled_player_data(target)
        return sorted(path.relative_to(target).as_posix() for path in target.rglob("*") if path.is_file())


class TestEveryUpstreamComponentHasARecord(unittest.TestCase):
    """Vendored or derived code cannot ship without a record in the inventory (and so a package notice).

    Vendored material that never ships (native.repository_components, such as test data) still needs a record,
    but gets no package notice.
    """

    def setUp(self) -> None:
        native = inventory()["native"]
        self.records = [
            *native.get("linked_components", []),
            *native.get("host_resolved_components", []),
            *native.get("repository_components", []),
            *native["dlls"].values(),
        ]

    @staticmethod
    def covering(records: list[dict], relative: str) -> list[dict]:
        """Records covering a file: a cited licence text in a vendored directory above it, or source_paths."""
        found = []
        for record in records:
            hit = any(
                fnmatch.fnmatch(relative, pattern) or relative.startswith(pattern.rstrip("/") + "/")
                for pattern in record.get("source_paths", [])
            )
            for entry in record.get("license_texts", []):
                directory = entry["file"].rsplit("/", 1)[0] if "/" in entry["file"] else ""
                while directory and directory not in _STOP_DIRECTORIES and not hit:
                    if relative.startswith(directory + "/") and (ROOT / directory / "PROVENANCE.md").is_file():
                        hit = True
                    directory = directory.rsplit("/", 1)[0] if "/" in directory else ""
            if hit:
                found.append(record)
        return found

    @classmethod
    def spdx_findings(cls, records: list[dict], relative: str, lines: list[str]) -> list[str]:
        """Problems with one file's SPDX lines: any identifier but the project's needs a covering record naming it."""
        findings = []
        for line in lines:
            match = _SPDX_LINE.search(line)
            if not match:
                continue
            groups = _spdx_groups(match.group(1))
            if all(group == {_PROJECT_SPDX} for group in groups):
                continue
            covering = cls.covering(records, relative)
            named = {
                token for record in covering
                for token in re.findall(r"[A-Za-z0-9][A-Za-z0-9.+-]*", str(record.get("spdx_id", "")))
            }
            for group in groups:
                if _PROJECT_SPDX in group or group & named:
                    continue
                findings.append(
                    f"{relative}: SPDX {' OR '.join(sorted(group))} is not named by any record covering it "
                    f"({', '.join(r.get('id', '?') for r in covering) or 'no covering record'})"
                )
        return findings

    @staticmethod
    def derivation_findings(records: list[dict], relative: str, lines: list[str]) -> list[str]:
        """Problems with one file's derivation statements: each named upstream appears in a record."""
        text = " ".join(
            " ".join(str(record.get(key, "")) for key in ("id", "name", "upstream_origin")) for record in records
        ).lower()
        findings = []
        for index, line in enumerate(lines):
            for label in _DERIVED_LABEL.finditer(line):
                name = label.group(1).lower()
                if name not in _NOT_AN_UPSTREAM and name not in text:
                    findings.append(f"{relative}: '{label.group(0)}' names no recorded upstream")
            if _DERIVED_VERB.search(line):
                for url in _URL.finditer(" ".join(lines[index:index + 2])):
                    repository = f"{url.group(1)}/{url.group(2)}/{url.group(3)}".lower().rstrip(".").removesuffix(".git")
                    if repository.split("/", 1)[1] not in text:
                        findings.append(f"{relative}: derived from {repository}, which no record names")
        return findings

    def test_every_vendored_directory_has_a_record(self) -> None:
        """Each PROVENANCE.md manifest naming an upstream has a record: a licence text in it, or source_paths into it."""
        directories = _vendored_directories()
        self.assertTrue(directories, "no vendored provenance manifests were discovered")
        for directory in directories:
            relative = directory.relative_to(ROOT).as_posix()
            with self.subTest(directory=relative):
                self.assertTrue(
                    self.covering(self.records, relative + "/x")
                    or any(entry["file"].startswith(relative + "/") for record in self.records for entry in record.get("license_texts", [])),
                    f"{relative} is vendored but no component in {INVENTORY_IDENTITY} covers it",
                )

    def test_every_asset_a_build_copies_into_the_package_has_a_record(self) -> None:
        """#5060: the UI fonts and the launcher music shipped beside the player with no record."""
        tracked = _tracked_asset_files()
        copies = {name: _copied_assets(name, (ROOT / name).read_text(encoding="utf-8")) for name in _ASSET_COPIES}
        copies["tools/stage_runtime_dlls.py"] = _staged_assets()
        for build_file, copied in copies.items():
            self.assertTrue(any(source.startswith("assets/fonts/ui") for source in copied),
                            f"{build_file}: the scan no longer finds the UI fonts")
            for source in copied:
                files = [name for name in tracked if name == source or name.startswith(source + "/")]
                self.assertTrue(files, f"{build_file} copies {source}, which holds no tracked file")
                for name in files:
                    if name in _PROJECT_ASSETS or name.startswith(tuple(_ASSETS_WITHOUT_A_LICENCE)):
                        continue
                    with self.subTest(build_file=build_file, asset=name):
                        self.assertTrue(self.covering(self.records, name),
                                        f"{build_file} copies {name}, which no record in {INVENTORY_IDENTITY} covers")

    def test_a_copy_through_a_variable_is_found(self) -> None:
        """The Android build copies assets/vfpu as ``from(vfpuTables)``, which the scan once missed."""
        gradle = "android/app/build.gradle.kts"
        self.assertIn("assets/vfpu", _copied_assets(gradle, (ROOT / gradle).read_text(encoding="utf-8")))
        destination = '"$<TARGET_FILE_DIR:nakagawa_player>/assets/newpack"'
        cases = {
            'from(File(repoRoot, "assets/newpack"))': gradle,
            'val newPack = File(repoRoot, "assets/newpack")\nfrom(newPack)': gradle,
            'val newPack = repoRoot.resolve("assets/newpack")\nfrom(newPack)': gradle,
            'from("$repoRoot/assets/newpack")': gradle,
            'from("${repoRoot}/assets/newpack")': gradle,
            '"${CMAKE_CURRENT_SOURCE_DIR}/assets/newpack"\n    ' + destination: "CMakeLists.txt",
            'set(NEW_PACK "${CMAKE_CURRENT_SOURCE_DIR}/assets/newpack")\n"${NEW_PACK}" ' + destination: "CMakeLists.txt",
        }
        for text, build_file in cases.items():
            with self.subTest(text=text):
                self.assertEqual(_copied_assets(build_file, text), ["assets/newpack"])
        self.assertEqual(_copied_assets(gradle, 'from(fonts) { into("app/assets/newpack") }'), [])

    def test_an_unrecorded_asset_is_a_finding_and_each_exception_still_holds(self) -> None:
        """Vacuity guard: without its record each font is uncovered, and the exceptions are not stale."""
        for record in self.records:
            for prefix in record.get("source_paths", []):
                if prefix.startswith("assets/"):
                    others = [other for other in self.records if other is not record]
                    self.assertEqual(self.covering(others, prefix + "x"), [], f"{prefix} has two records")
        self.assertEqual(self.covering(self.records, "assets/fonts/ui/new-family/New-Regular.ttf"), [])
        for prefix, statement in _ASSETS_WITHOUT_A_LICENCE.items():
            with self.subTest(exception=prefix):
                manifest = (ROOT / prefix / "PROVENANCE.md").read_text(encoding="utf-8")
                self.assertIn(statement, " ".join(manifest.split()))
                self.assertEqual(self.covering(self.records, prefix + "x"), [])

    def test_every_source_has_a_record_for_its_licence_and_its_upstream(self) -> None:
        """No file carries a licence other than the project's, or a derivation, that no record names."""
        sources = _tracked_source_files()
        self.assertTrue(sources, "no tracked source files were discovered")
        findings: list[str] = []
        for path in sources:
            relative = path.relative_to(ROOT).as_posix()
            lines = _header(path)
            findings += self.spdx_findings(self.records, relative, lines)
            findings += self.derivation_findings(self.records, relative, lines)
        self.assertEqual(findings, [])

    def test_no_source_file_is_cited_as_a_licence_text(self) -> None:
        """A licence text is a licence file, never a source file (it would ship whole in the bundle)."""
        for record in self.records:
            for entry in record.get("license_texts", []):
                with self.subTest(component=record.get("id"), text=entry["file"]):
                    self.assertNotIn(Path(entry["file"]).suffix.lower(), _SOURCE_SUFFIXES)

    def test_every_top_level_licence_text_is_cited_by_a_record(self) -> None:
        """A licence text kept under third_party/licenses/ is not an orphan: some record ships it."""
        cited = {entry["file"] for record in self.records for entry in record.get("license_texts", [])}
        for path in sorted((ROOT / "third_party" / "licenses").glob("*.txt")):
            relative = path.relative_to(ROOT).as_posix()
            with self.subTest(text=relative):
                self.assertIn(relative, cited, f"{relative} is cited by no record in {INVENTORY_IDENTITY}")

    def test_the_scan_finds_what_each_false_negative_hid(self) -> None:
        """Vacuity guard: each synthetic header below was once accepted; every one is a finding now."""
        header = "// SPDX-License-Identifier: {}\n"
        cases = {
            "gpl2": ("src/rt/m5.c", [header.format("GPL-2.0-or-later"), "// Dolphin-derived, not PSP-measured.\n"]),
            "lgpl": ("src/rt/m8.c", [header.format("LGPL-2.1-or-later"), "// Adapted from libfoo by Bar.\n"]),
            "gitlab": ("src/rt/m7.c", ["// Ported from https://gitlab.com/foo/bar\n"]),
            "far-url": ("src/rt/m12.c", ["// Derived from the Foo media decoder sources by Bar Baz (https://github.com/foo/bar)\n"]),
            "inc-mit": ("src/rt/gpu_sdl3vk/m6.inc", [header.format("MIT")]),
            "late-spdx": ("src/rt/m11.c", ["//\n"] * 20 + [header.format("BSD-3-Clause")]),
            "wrong-licence": ("src/rt/xr/openxr/m13.h", [header.format("BSD-3-Clause")]),
            "gpl3-only": ("src/rt/m14.c", [header.format("GPL-3.0-only")]),
        }
        for name, (relative, lines) in cases.items():
            with self.subTest(case=name):
                findings = self.spdx_findings(self.records, relative, lines) + self.derivation_findings(self.records, relative, lines)
                self.assertTrue(findings, f"{relative} ({name}) is accepted without a record")
        self.assertEqual(
            self.spdx_findings(self.records, "src/rt/m1.c", [header.format("GPL-3.0-or-later")])
            + self.derivation_findings(self.records, "src/rt/m1.c", ["// PPSSPP-derived, not PSP-measured.\n"]),
            [],
        )
        self.assertIn(".inc", _SOURCE_SUFFIXES)

    def test_a_vendored_directory_with_its_licence_only_in_headers_is_found(self) -> None:
        """A PROVENANCE.md that names an upstream needs a record even when no licence file sits beside it."""
        with tempfile.TemporaryDirectory() as temp, patch.object(sys.modules[__name__], "ROOT", Path(temp)):
            directory = Path(temp) / "src" / "rt" / "bar"
            directory.mkdir(parents=True)
            (directory / "PROVENANCE.md").write_text("# PROVENANCE\n\n## Upstream source\n\n- Project: bar\n", encoding="utf-8")
            (directory / "bar.c").write_text("// SPDX-License-Identifier: MIT\n", encoding="utf-8")
            self.assertEqual(_vendored_directories(), [directory])


class TestNoticeNamesWhatTheFilesSay(unittest.TestCase):
    """NOTICE.md names each linked component and the origins the files' own headers state (#5829)."""

    def setUp(self) -> None:
        text = (ROOT / "NOTICE.md").read_text(encoding="utf-8")
        self.notice = " ".join(text.split())
        self.entries = re.split(r"(?m)^(?=- \*\*|#)", text)

    def entry(self, name: str) -> str:
        """The one NOTICE.md list entry whose bold title starts with `name`."""
        found = [entry for entry in self.entries if entry.startswith(f"- **{name}")]
        self.assertEqual(len(found), 1, f"NOTICE.md needs one entry for {name}")
        return found[0]

    @staticmethod
    def has_notice_of(header: str, holder: str) -> bool:
        """A copyright line of the holder, not prose that cites one: "(GPL-2.0-or-later, Copyright (c) 2013- X)"."""
        return re.search(rf"(?im)^[\s/*#]*copyright \(c\).*{re.escape(holder)}(?!\))", header) is not None

    @staticmethod
    def names_file(notice: str, relative: str) -> bool:
        """A backticked name, path, `<stem>.*` or `<stem>.c/.h` names the file; a wider pattern does not."""
        for token in re.findall(r"`([^`]+)`", notice):
            if "*" in token.removesuffix(".*"):
                continue
            for pattern in (token, *([token[:-3], token[:-5] + ".h"] if token.endswith(".c/.h") else [])):
                if fnmatch.fnmatchcase(relative, pattern) or fnmatch.fnmatchcase(relative.rsplit("/", 1)[-1], pattern):
                    return True
        return False

    @staticmethod
    def names_component(notice: str, record: dict) -> bool:
        """The notice has the upstream repository's name, or the vendored directory of a licence text."""
        repository = record["upstream_origin"].split()[0].rstrip("/").rsplit("/", 1)[-1]
        if re.search(rf"\b{re.escape(repository.replace('-', ' '))}\b", notice.replace("-", " "), re.IGNORECASE):
            return True
        parts = [entry["file"].split("/") for entry in record["license_texts"]]
        return any(
            "/".join(names[:end]) + "/" in notice
            for names in parts for end in range(2, len(names))
            if "/".join(names[:end]) not in _STOP_DIRECTORIES
        )

    def test_every_linked_component_is_in_the_notice(self) -> None:
        for record in inventory()["native"]["linked_components"]:
            with self.subTest(component=record["id"]):
                self.assertTrue(self.names_component(self.notice, record), f"NOTICE.md does not name {record['name']}")

    def test_every_file_with_a_ppsspp_copyright_is_in_the_notice(self) -> None:
        named = 0
        for path in _tracked_source_files("android", "src", "tests", "tools"):
            relative = path.relative_to(ROOT).as_posix()
            if self.has_notice_of("".join(_header(path)), "PPSSPP Project"):
                named += 1
                with self.subTest(file=relative):
                    self.assertTrue(self.names_file(self.notice, relative), f"NOTICE.md does not name {relative}")
        self.assertGreater(named, 0, "no PPSSPP copyright line was found")

    def test_the_amd_entry_names_exactly_the_files_with_amds_notice(self) -> None:
        entry = self.entry("AMD FidelityFX SDK")
        for path in _tracked_source_files("src"):
            relative = path.relative_to(ROOT).as_posix()
            carries = self.has_notice_of("".join(_header(path)), "Advanced Micro Devices")
            if carries or self.names_file(entry, relative):
                with self.subTest(file=relative):
                    self.assertTrue(self.names_file(entry, relative), f"the AMD entry does not name {relative}")
                    self.assertTrue(carries, f"{relative} has no AMD notice")

    def test_the_pataport_entry_names_the_imported_files_and_their_author(self) -> None:
        """The files carry only the project's copyright line, so the ledger's import record lists them."""
        entry = self.entry("pataport")
        ledger = json.loads((ROOT / "assets/public_provenance_ledger.json").read_text(encoding="utf-8"))
        imported = [
            row["path"] for row in ledger["entries"] if "pataport-import" in (row["evidence"].get("record_id") or "")
        ]
        self.assertTrue(imported, "the ledger has no pataport import")
        for relative in imported:
            with self.subTest(file=relative):
                self.assertTrue(self.names_file(entry, relative), f"the pataport entry does not name {relative}")
        self.assertIn("Danilo Civati", entry)

    def test_holders_and_licences_inside_vendored_files_are_in_the_notice(self) -> None:
        """A notice further down a vendored file, which that component's licence text does not repeat."""
        miniz = "third_party/libchdr/deps/miniz-3.1.2/miniz.c"
        libm = "src/rt/h264_ffmpeg_sub/libavutil/libm.h"
        # Holder and licence stand together: another entry also names the Boost licence.
        boost = "Copyright (c) 2006 John Maddock, Boost Software License 1.0"
        for relative, statement, named in (
            (miniz, "Copyright 2016 Martin Raiber", "Copyright 2016 Martin Raiber (`MIT`)"),
            (libm, "Copyright (c) 2006 John Maddock", boost),
            (libm, "Boost Software License, Version 1.0", boost),
        ):
            with self.subTest(file=relative, statement=statement):
                self.assertIn(statement, (ROOT / relative).read_text(encoding="utf-8"))
                self.assertIn(named, self.notice)

    def test_an_unnamed_component_or_file_is_reported(self) -> None:
        record = {"upstream_origin": "https://example.invalid/foo/bar", "license_texts": [{"file": "third_party/bar/LICENSE"}]}
        self.assertFalse(self.names_component("Foo", record))
        self.assertTrue(self.names_component("under `third_party/bar/`", record))
        self.assertFalse(self.names_file("`other.c`", "src/rt/one.c"))
        self.assertTrue(self.names_file("`one.c/.h`", "src/rt/one.h"))
        self.assertTrue(self.names_file("`one.*`", "src/rt/one.h"))
        self.assertFalse(self.names_file("`src/rt/on*`", "src/rt/one.c"))
        self.assertFalse(self.names_file("`src/rt/*.*`", "src/rt/one.c"))
        for header in ("// Copyright (c) 2012- PPSSPP Project", "# Copyright (c) 2012- PPSSPP Project"):
            self.assertTrue(self.has_notice_of(header, "PPSSPP Project"))
        # Prose that cites a copyright is not a notice, with or without a parenthesis around it.
        for prose in ("// from (Copyright (c) 2013- PPSSPP Project)", "// derived from: Copyright (c) 2013- PPSSPP Project"):
            self.assertFalse(self.has_notice_of(prose, "PPSSPP Project"))


class TestNativePackageNoticesGate(unittest.TestCase):
    """The native package gate fails closed for an unrecorded or textless DLL."""

    def setUp(self) -> None:
        self.tmpdir = tempfile.TemporaryDirectory()
        self.pkg_dir = Path(self.tmpdir.name)
        # These synthetic binaries are not PE files: the gate under test is the license
        # record, not the import scan that stages a missing runtime DLL.
        imports = patch.object(package_notices, "get_binary_imports", return_value=[])
        imports.start()
        self.addCleanup(imports.stop)

    def tearDown(self) -> None:
        self.tmpdir.cleanup()

    def test_every_dll_the_copy_route_ships_generates_a_notice(self) -> None:
        """Each DLL from the inventory's copy list gets a notice, version and text."""
        # A copied (L)GPL DLL's written source offer needs the exact installed MSYS2 package
        # version, so the route reads it from the toolchain's pacman database. A synthetic
        # toolchain root holds that database, so every host runs the same check without an
        # MSYS2 install (the license texts still resolve from the source tree).
        records = package_notices.load_component_inventory()["native"]["dlls"]
        msys_root = self.pkg_dir / "synthetic-msys64"  # a folder: the package scan skips it
        toolchain_root = msys_root / "ucrt64"
        local_db = msys_root / "var" / "lib" / "pacman" / "local"
        versions: dict[str, str] = {}
        for record in records.values():
            package = record.get("pacman_package")
            if not package or package in versions:
                continue
            versions[package] = f"{len(versions) + 1}.0-1"
            entry_dir = local_db / f"mingw-w64-ucrt-x86_64-{package}-{versions[package]}"
            entry_dir.mkdir(parents=True)
            (entry_dir / "desc").write_text(
                f"%NAME%\nmingw-w64-ucrt-x86_64-{package}\n\n%VERSION%\n{versions[package]}\n",
                encoding="utf-8",
            )
        for dll_name in sorted(package_notices.packaged_dll_names()):
            with self.subTest(dll=dll_name):
                (self.pkg_dir / dll_name).write_bytes(b"MZ\0\0synthetic")
                result = package_notices.generate_package_notices(
                    self.pkg_dir, repo_root=ROOT, toolchain_root=toolchain_root
                )
                entry = next(
                    c for c in result["components"] if c.get("binary", "").lower() == dll_name
                )
                self.assertNotIn("NOASSERTION", entry["spdx_id"])
                if "msys2_package" in entry:
                    self.assertEqual(
                        entry["msys2_package_version"], versions[entry["msys2_package"]]
                    )
                    self.assertTrue(entry["upstream_origin"].startswith("https://"))
                notices = self.pkg_dir / "THIRD_PARTY_NOTICES"
                self.assertTrue((notices / entry["license_file"]).is_file())
                for extra in entry.get("additional_license_files", []):
                    self.assertTrue((notices / extra).is_file())
                (self.pkg_dir / dll_name).unlink()

    def test_package_notices_hold_each_shipped_asset_component_once(self) -> None:
        """#5060: each font family, the launcher music and the VFPU tables have one section, with their licence text."""
        result = package_notices.generate_package_notices(self.pkg_dir, repo_root=ROOT)
        combined = (self.pkg_dir / "THIRD_PARTY_NOTICES.txt").read_text(encoding="utf-8")
        wanted = [record for record in inventory()["native"]["linked_components"]
                  if any(path.startswith("assets/") for path in record.get("source_paths", []))]
        self.assertEqual(len(wanted), 7)
        notice = " ".join((ROOT / "NOTICE.md").read_text(encoding="utf-8").split())
        for record in wanted:
            with self.subTest(component=record["id"]):
                self.assertEqual(combined.count(f"Component: {record['name']}\n"), 1)
                entries = [c for c in result["components"] if c["name"] == record["name"]]
                self.assertEqual(len(entries), 1)
                self.assertEqual(entries[0]["copyright_notices"], record["copyright_notices"])
                text = (self.pkg_dir / "THIRD_PARTY_NOTICES" / entries[0]["license_file"]).read_text(encoding="utf-8")
                self.assertEqual(text.strip(), (ROOT / record["license_texts"][0]["file"]).read_text(encoding="utf-8").strip())
                if record["id"] == "ui-font-noto-sans-kr":
                    # Its licence text has no copyright line; NOTICE.md gives the one of the font's name table.
                    self.assertNotIn("opyright", text.splitlines()[0])
                    self.assertIn(f'"{record["copyright_notices"][0]}"', notice)
                elif record["spdx_id"] == "OFL-1.1":
                    self.assertEqual(record["copyright_notices"], [text.splitlines()[0]])
        files = [name for c in result["components"]
                 for name in (c["license_file"], *c.get("additional_license_files", []))]
        self.assertEqual(len(files), len(set(files)), "two components write the same notice file")

    def test_harfbuzz_package_notices_carry_the_ms_use_licence(self) -> None:
        """A package with libharfbuzz-0.dll ships both HarfBuzz texts and names both in the notices."""
        (self.pkg_dir / "libharfbuzz-0.dll").write_bytes(b"MZ\0\0synthetic")
        result = package_notices.generate_package_notices(self.pkg_dir, repo_root=ROOT)
        entry = next(
            c for c in result["components"] if c.get("binary", "").lower() == "libharfbuzz-0.dll"
        )
        self.assertEqual(entry["license_file"], "HarfBuzz.txt")
        self.assertIn("HarfBuzz-ms-use-COPYING.txt", entry.get("additional_license_files", []))
        notices = self.pkg_dir / "THIRD_PARTY_NOTICES"
        self.assertIn(
            "Copyright (c) Microsoft Corporation.",
            (notices / "HarfBuzz-ms-use-COPYING.txt").read_text(encoding="utf-8"),
        )
        self.assertIn(
            "Copyright (c) Microsoft Corporation.",
            (self.pkg_dir / "THIRD_PARTY_NOTICES.txt").read_text(encoding="utf-8"),
        )

    def test_freetype_and_sdl3_package_notices_carry_their_subcomponent_licences(self) -> None:
        """A package with SDL3.dll and libfreetype-6.dll ships the yuv2rgb, hidapi, BDF and PCF texts."""
        for dll in ("SDL3.dll", "libfreetype-6.dll"):
            (self.pkg_dir / dll).write_bytes(b"MZ\0\0synthetic")
        result = package_notices.generate_package_notices(self.pkg_dir, repo_root=ROOT)
        by_binary = {c.get("binary", "").lower(): c for c in result["components"]}
        notices = self.pkg_dir / "THIRD_PARTY_NOTICES"
        combined = (self.pkg_dir / "THIRD_PARTY_NOTICES.txt").read_text(encoding="utf-8")
        for dll, extras in (
            ("sdl3.dll", {"SDL3-yuv2rgb-LICENSE.txt": "Copyright (c) 2016, Adrien Descamps",
                          "SDL3-hidapi-LICENSE.txt": "Copyright (c) 2010, Alan Ott, Signal 11 Software"}),
            ("libfreetype-6.dll", {
                "FreeType-FTL-bdf-README.txt": "Copyright 2000 Computing Research Labs, New Mexico State University",
                "FreeType-FTL-pcf-README.txt": "Copyright (C) 2000 by Francesco Zappa Nardelli"}),
        ):
            for name, holder in extras.items():
                with self.subTest(dll=dll, text=name):
                    self.assertIn(name, by_binary[dll].get("additional_license_files", []))
                    self.assertIn(holder, (notices / name).read_text(encoding="utf-8"))
                    self.assertIn(holder, combined)
        self.assertIn("Copyright: Portions of src/base/fthash.c", combined)

    def test_host_resolved_loader_present_in_a_package_gets_a_notice(self) -> None:
        """A user-supplied Vulkan loader is named, not waved through as a system library."""
        (self.pkg_dir / "vulkan-1.dll").write_bytes(b"MZ\0\0synthetic")
        result = package_notices.generate_package_notices(self.pkg_dir, repo_root=ROOT)
        entry = next(
            c for c in result["components"] if c.get("binary", "").lower() == "vulkan-1.dll"
        )
        self.assertEqual(entry["spdx_id"], "Apache-2.0")
        self.assertEqual(entry["disposition"], "host_resolved_not_redistributed")
        self.assertTrue((self.pkg_dir / "THIRD_PARTY_NOTICES" / "Vulkan-loader.txt").is_file())

    def test_unrecorded_dll_still_refuses_the_package(self) -> None:
        (self.pkg_dir / "mystery.dll").write_bytes(b"MZ\0\0synthetic")
        with self.assertRaises(PackageRouteError) as ctx:
            package_notices.generate_package_notices(self.pkg_dir, repo_root=ROOT)
        self.assertEqual(ctx.exception.code, "PACKAGE_LICENSE_RECORD_MISSING")

    def test_component_without_a_license_text_refuses_the_package(self) -> None:
        """Removing an in-tree license text stops packaging instead of shipping a bare DLL."""
        with tempfile.TemporaryDirectory() as repo_dir:
            fake_repo = Path(repo_dir)
            (fake_repo / "LICENSE").write_text("GPL-3.0-or-later project text", encoding="utf-8")
            atrac3p_lic = ROOT / "src" / "rt" / "atrac3p" / "LICENSE.LGPLv2.1.txt"
            (fake_repo / "src" / "rt" / "atrac3p").mkdir(parents=True)
            with self.assertRaises(PackageRouteError) as ctx:
                package_notices.generate_package_notices(self.pkg_dir, repo_root=fake_repo)
            self.assertEqual(ctx.exception.code, "PACKAGE_LICENSE_TEXT_MISSING")
            self.assertIn("FFmpeg ATRAC3+ subset", str(ctx.exception))
            self.assertTrue(atrac3p_lic.is_file(), "the real tree must still carry the LGPL text")

    def test_missing_inventory_fails_closed(self) -> None:
        """No inventory means no license record, not a silently empty record set."""
        with tempfile.TemporaryDirectory() as empty:
            with self.assertRaises(PackageRouteError) as ctx:
                package_notices.load_component_inventory(Path(empty) / "missing.json")
        self.assertEqual(ctx.exception.code, "PACKAGE_LICENSE_RECORD_MISSING")
        self.assertIn(INVENTORY_IDENTITY, str(ctx.exception))

    def test_component_with_unresolved_spdx_id_refuses_the_package(self) -> None:
        """A component or binary with an unresolved or missing SPDX identity refuses packaging."""
        (self.pkg_dir / "custom_lib.dll").write_bytes(bytes([0x4D, 0x5A, 0x00, 0x00]) + b"synthetic")
        custom_lic = self.pkg_dir / "custom_lic.txt"
        custom_lic.write_text("Verbatim license text", encoding="utf-8")

        for bad_spdx in ("NOASSERTION", "UNKNOWN", "", None):
            with self.subTest(spdx_id=bad_spdx):
                custom_map = {
                    "custom_lib.dll": {
                        "name": "Custom Lib",
                        "spdx_id": bad_spdx,
                        "license_path": str(custom_lic),
                        "version": "1.0.0",
                    }
                }
                with self.assertRaises(PackageRouteError) as ctx:
                    package_notices.generate_package_notices(
                        self.pkg_dir, repo_root=ROOT, custom_license_map=custom_map
                    )
                self.assertEqual(ctx.exception.code, "PACKAGE_LICENSE_RECORD_MISSING")
                self.assertIn("lacks a valid SPDX license identifier", str(ctx.exception))

        # The linked-component and project-output gates read the native inventory, not
        # the custom map. Each is killed only by corrupting its own record, so each gets
        # its own subtests against a copy of the real inventory.
        real_inventory = package_notices.load_component_inventory()
        for bad_spdx in ("NOASSERTION", "UNKNOWN", "", None):
            with self.subTest(gate="linked component", spdx_id=bad_spdx):
                inventory = copy.deepcopy(real_inventory)
                inventory["native"]["linked_components"][0]["spdx_id"] = bad_spdx
                with patch.object(package_notices, "load_component_inventory", return_value=inventory):
                    with self.assertRaises(PackageRouteError) as ctx:
                        package_notices.generate_package_notices(self.pkg_dir, repo_root=ROOT)
                self.assertEqual(ctx.exception.code, "PACKAGE_LICENSE_RECORD_MISSING")
                self.assertIn("linked component", str(ctx.exception))
                self.assertIn("lacks a valid SPDX license identifier", str(ctx.exception))

        with tempfile.TemporaryDirectory() as exe_root:
            exe_dir = Path(exe_root)
            (exe_dir / "probe_runtime.exe").write_bytes(bytes([0x4D, 0x5A, 0x00, 0x00]) + b"synthetic")
            for bad_spdx in ("NOASSERTION", "UNKNOWN", "", None):
                with self.subTest(gate="project output", spdx_id=bad_spdx):
                    inventory = copy.deepcopy(real_inventory)
                    inventory["native"]["project_output"]["spdx_id"] = bad_spdx
                    with patch.object(package_notices, "load_component_inventory", return_value=inventory):
                        with self.assertRaises(PackageRouteError) as ctx:
                            package_notices.generate_package_notices(exe_dir, repo_root=ROOT)
                    self.assertEqual(ctx.exception.code, "PACKAGE_LICENSE_RECORD_MISSING")
                    self.assertIn("project output", str(ctx.exception))
                    self.assertIn("lacks a valid SPDX license identifier", str(ctx.exception))


class TestNoDashboardRoute(unittest.TestCase):
    """The web dashboard is retired: no release artifact carries npm packages."""

    def test_inventory_declares_no_dashboard_component_set(self) -> None:
        self.assertNotIn("dashboard", inventory())

    def test_no_dashboard_notice_generator_or_lockfile(self) -> None:
        self.assertFalse((ROOT / "tools" / "dashboard_notices.py").exists())
        self.assertFalse((ROOT / "interface").exists())


class TestPythonToolLicenses(unittest.TestCase):
    """Every entry in the Python lockfile has a recorded license in the source of truth."""

    def setUp(self) -> None:
        self.recorded = inventory()["python_packages"]["packages"]

    def test_lockfile_identity_matches_the_recorded_lockfile(self) -> None:
        self.assertEqual(inventory()["python_packages"]["lockfile"], PY_LOCKFILE)

    def test_every_locked_python_package_has_a_recorded_license(self) -> None:
        import generate_sbom

        packages = generate_sbom.parse_python_lockfile(ROOT / PY_LOCKFILE)
        self.assertTrue(packages)
        for package in packages:
            name = generate_sbom._normalize_python_name(package["name"])
            with self.subTest(package=name):
                self.assertIn(name, self.recorded, f"{name} has no recorded license in {INVENTORY_IDENTITY}")
                self.assertNotEqual(
                    generate_sbom._resolve_python_package_license(package["name"]), "NOASSERTION"
                )

    def test_recorded_version_matches_the_pinned_lockfile_version(self) -> None:
        import generate_sbom

        for package in generate_sbom.parse_python_lockfile(ROOT / PY_LOCKFILE):
            name = generate_sbom._normalize_python_name(package["name"])
            with self.subTest(package=name):
                self.assertEqual(self.recorded[name]["version"], package["version"])

    def test_issue_421_packages_are_recorded(self) -> None:
        for name, expected in (("compiledb", "GPL-3.0-or-later"), ("ruff", "MIT")):
            with self.subTest(package=name):
                self.assertEqual(self.recorded[name]["spdx_id"], expected)
                self.assertTrue(self.recorded[name]["recorded_from"])


if __name__ == "__main__":
    unittest.main()
