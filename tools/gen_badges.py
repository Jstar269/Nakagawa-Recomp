#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Draw the README's badges about this project, ``docs/images/badges/*.svg``, from the source of each fact.

| Badge | Source |
| --- | --- |
| ``release.svg`` | the one ``docs/RELEASE_NOTES_vX.Y.Z.md`` whose status is ``CURRENT``: the release people can download |
| ``license.svg`` | ``license`` in ``assets/release_manifest.json`` |
| ``platform.svg`` | the Download column of the support tiers in ``docs/PLATFORMS.md`` |
| ``hst-decomp.svg`` | ``docs/images/badges/hst-decomp.json``: a figure of another repository, with its commit and date |

Between two releases the player's version on ``main`` is not the released one, so the local release badge does not show
it. The two must agree all the same: a plain X.Y.Z is the current release, and X.Y.Z-dev or X.Y.Z-rc.N comes after it.

    python tools/gen_badges.py                       # redraw the SVGs and update the current README row
    python tools/gen_badges.py --row live            # use Shields in the header, or --row local to switch back
    python tools/gen_badges.py --check               # exit 1 when a badge or an alt text is stale; write nothing
    python tools/gen_badges.py --out-dir D           # write the badges alone into D
    python tools/gen_badges.py --refresh-hst-decomp  # read the hst-decomp figure again (network), then rewrite

``python tools/regen_all.py`` rewrites the badges with the other generated files, but not README.md. Only
``--refresh-hst-decomp`` uses the network, and only a person runs it.
"""

from __future__ import annotations

import argparse
from decimal import ROUND_DOWN, Decimal
import datetime
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
from typing import NamedTuple
from urllib.parse import quote
from xml.sax.saxutils import escape

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import make_app_icon  # noqa: E402
from nk_core.git_isolation import isolated_git_env  # noqa: E402

BADGE_DIR = Path("docs/images/badges")
HST_RECORD = BADGE_DIR / "hst-decomp.json"
HST_REPOSITORY = "https://github.com/Jstar269/hst-decomp"
HST_REPORT = "docs/objdiff-report.json"
PLATFORMS = Path("docs/PLATFORMS.md")

REPO = "Jstar269/Nakagawa-Recomp"
GITHUB = f"https://github.com/{REPO}"
RELEASES = f"{GITHUB}/releases"
CI = f"{GITHUB}/actions/workflows/ci.yml"
SHIELDS = "https://img.shields.io"
BLUE = "labelColor=1c2430&color=2f6fdb"
LIVE_STATUS = (
    ("Latest release", f"{SHIELDS}/github/v/release/{REPO}?style=flat&label=release&{BLUE}", RELEASES),
    ("Downloads", f"{SHIELDS}/github/downloads/{REPO}/total?style=flat&label=downloads&{BLUE}", RELEASES),
    ("Stars on GitHub", f"{SHIELDS}/github/stars/{REPO}?style=flat&label=stars&{BLUE}", f"{GITHUB}/stargazers"),
    ("Tests on main", f"{SHIELDS}/github/actions/workflow/status/{REPO}/ci.yml"
                      "?branch=main&style=flat&label=tests&labelColor=1c2430", CI),
)

LABEL_COLOUR = "#3B4350"
VALUE_COLOUR = "#2F6FD0"  # the brand blue of docs/images/brand/
TEXT_COLOUR = "#FFFFFF"
HEIGHT = 20
FONT_SIZE = 11
PADDING = 6
# Advance widths in thousandths of an em, for DejaVu Sans; Verdana's are nearly the same. ``textLength`` makes
# any other font fill the same width, so the table only has to be close.
_WIDTHS = dict(zip(
    " !\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`abcdefghijklmnopqrstuvwxyz{|}~\u00b7",
    (318, 401, 460, 838, 636, 950, 780, 275, 390, 390, 500, 838, 318, 361, 318, 337,
     636, 636, 636, 636, 636, 636, 636, 636, 636, 636, 337, 337, 838, 838, 838, 531,
     1000, 684, 686, 698, 770, 632, 575, 775, 752, 295, 295, 656, 557, 863, 748, 787,
     603, 787, 695, 635, 611, 732, 684, 989, 685, 611, 685, 390, 337, 390, 838, 500,
     500, 613, 635, 550, 635, 615, 352, 635, 634, 278, 278, 579, 278, 974, 634, 612,
     635, 635, 411, 521, 392, 634, 592, 818, 592, 592, 525, 636, 337, 636, 838, 318),
    strict=True))

#: The short name a badge gives a platform of docs/PLATFORMS.md that has a download.
PLATFORM_NAMES = {"Windows x64": "Windows 11", "Linux x64": "Linux", "Android arm64": "Android"}
MONTHS = ("January", "February", "March", "April", "May", "June", "July", "August", "September", "October",
          "November", "December")


class BadgeError(ValueError):
    """A badge's source is missing, malformed or contradicts another one."""


class Badge(NamedTuple):
    label: str
    value: str
    title: str  #: the SVG's title and the README's alt text


def text_width(text: str) -> int:
    """The width of ``text`` in pixels at the badge's font size."""
    try:
        return round(sum(_WIDTHS[char] for char in text) * FONT_SIZE / 1000)
    except KeyError as exc:
        raise BadgeError(f"no width for {exc.args[0]!r} in {text!r}; add it to _WIDTHS") from None


def draw(badge: Badge) -> str:
    """One SVG for light and dark pages: its text stands on the badge's own colours."""
    label, value = text_width(badge.label), text_width(badge.value)
    left, right = label + 2 * PADDING, value + 2 * PADDING
    return (
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{left + right}" height="{HEIGHT}" '
        f'viewBox="0 0 {left + right} {HEIGHT}" role="img" aria-labelledby="t">\n'
        f'  <title id="t">{escape(badge.title)}</title>\n'
        f'  <rect width="{left + right}" height="{HEIGHT}" rx="3" fill="{VALUE_COLOUR}"/>\n'
        f'  <path d="M3 0H{left}V{HEIGHT}H3a3 3 0 0 1-3-3V3a3 3 0 0 1 3-3z" fill="{LABEL_COLOUR}"/>\n'
        f'  <g fill="{TEXT_COLOUR}" font-family="Verdana,Geneva,DejaVu Sans,sans-serif" font-size="{FONT_SIZE}">\n'
        f'    <text x="{PADDING}" y="14" textLength="{label}">{escape(badge.label)}</text>\n'
        f'    <text x="{left + PADDING}" y="14" textLength="{value}">{escape(badge.value)}</text>\n'
        "  </g>\n"
        "</svg>\n"
    )


def _numbers(version: str) -> tuple[int, ...]:
    numbers: tuple[int, ...] = make_app_icon.numeric_version(version)
    return numbers[:3]


def release_badge(root: Path) -> Badge:
    current = []
    for notes in sorted((root / "docs").glob("RELEASE_NOTES_v*.md")):
        status = re.search(r"^Status: ([A-Z]+)\b", notes.read_text(encoding="utf-8"), re.MULTILINE)
        if status is None:
            raise BadgeError(f"docs/{notes.name} has no 'Status:' line")
        if status[1] == "CURRENT":
            current.append(notes.stem.removeprefix("RELEASE_NOTES_v"))
    if len(current) != 1:
        raise BadgeError(f"one docs/RELEASE_NOTES_v*.md must have the status CURRENT, not {len(current)}: {current}")
    released = current[0]
    if re.fullmatch(r"\d+\.\d+\.\d+", released) is None:
        raise BadgeError(f"docs/RELEASE_NOTES_v{released}.md does not name a release X.Y.Z")
    player = make_app_icon.read_version(root / make_app_icon.VERSION_HEADER.relative_to(make_app_icon.ROOT))
    if player != released and ("-" not in player or _numbers(player) <= _numbers(released)):
        raise BadgeError(
            f"the player's version is {player}, but the CURRENT release notes are those of v{released}: "
            "a release changes both, and a version after it ends in -dev or -rc.N"
        )
    return Badge("release", f"v{released}", f"Latest release: v{released}")


def license_badge(root: Path) -> Badge:
    spdx = json.loads((root / "assets" / "release_manifest.json").read_text(encoding="utf-8"))["license"]
    return Badge("license", spdx, f"License: {spdx}")


def platform_downloads(root: Path) -> dict[str, str]:
    """Target -> its Download cell in the support-tier table of docs/PLATFORMS.md."""
    rows = [[cell.strip() for cell in line.strip().strip("|").split("|")]
            for line in (root / PLATFORMS).read_text(encoding="utf-8").splitlines() if line.startswith("|")]
    header = next((index for index, row in enumerate(rows) if row[:3] == ["Tier", "Target", "Download"]), None)
    if header is None:
        raise BadgeError(f"{PLATFORMS.as_posix()} has no table with the columns Tier, Target and Download")
    downloads: dict[str, str] = {}
    for row in rows[header + 2:]:
        if len(row) != len(rows[header]):
            break  # the next table
        if row[2] not in ("Release", "Experimental", "None"):
            raise BadgeError(f"{PLATFORMS.as_posix()}: the download of {row[1]} is {row[2]!r}, "
                             "not Release, Experimental or None")
        downloads[row[1]] = row[2]
    return downloads


def platform_badge(root: Path) -> Badge:
    downloads = platform_downloads(root)
    unnamed = [target for target, state in downloads.items() if state != "None" and target not in PLATFORM_NAMES]
    if unnamed:
        raise BadgeError(f"PLATFORM_NAMES has no short name for {', '.join(unnamed)}")

    def names(state: str) -> str:
        found = [PLATFORM_NAMES[target] for target, value in downloads.items() if value == state]
        return " and ".join(filter(None, (", ".join(found[:-1]), *found[-1:])))

    released, experimental = names("Release"), names("Experimental")
    if not released:
        raise BadgeError(f"{PLATFORMS.as_posix()} names no platform with a Release download")
    value = released + (f" \u00b7 {experimental} (Experimental)" if experimental else "")
    return Badge("platform", value, f"Platform: {value}")


def hst_badge(root: Path) -> Badge:
    record = json.loads((root / HST_RECORD).read_text(encoding="utf-8"))
    if re.fullmatch(r"[0-9a-f]{40}", record["commit"]) is None:
        raise BadgeError(f"{HST_RECORD.as_posix()}: {record['commit']!r} is not a full commit ID")
    day = datetime.date.fromisoformat(record["date"])
    # Rounded down, so the badge never shows more than was matched.
    percent = Decimal(record["matched_code_percent"]).quantize(Decimal("0.1"), ROUND_DOWN)
    if not 0 <= percent <= 100:
        raise BadgeError(f"{HST_RECORD.as_posix()}: {percent} is not a percentage")
    month = MONTHS[day.month - 1]
    return Badge("hst-decomp code matched", f"{percent}% on {day.day} {month[:3]} {day.year}",
                 f"hst-decomp code matched: {percent}% on {day.day} {month} {day.year} (commit {record['commit'][:8]})")


BADGES = {"release": release_badge, "license": license_badge, "platform": platform_badge, "hst-decomp": hst_badge}


def generate(root: Path = ROOT) -> dict[str, Badge]:
    return {name: build(root) for name, build in BADGES.items()}


def static_shield(badge: Badge) -> str:
    # Shields doubles literal hyphens and underscores in a static badge.
    value = quote(badge.value, safe="").replace("-", "--").replace("_", "__")
    return f"{SHIELDS}/badge/{badge.label}-{value}-2f6fdb?style=flat&labelColor=1c2430"


def badge_row(badges: dict[str, Badge], live: bool, newline: str) -> str:
    def local(name: str) -> str:
        return f"{BADGE_DIR.as_posix()}/{name}.svg"

    links = list(LIVE_STATUS) if live else [
        (badges["release"].title, local("release"), RELEASES),
        ("CI", f"{CI}/badge.svg?branch=main", CI),
    ]
    for name, target in (("license", "LICENSE"), ("platform", "docs/SETUP.md")):
        badge = badges[name]
        links.append((badge.title, static_shield(badge) if live else local(name), target))
    return newline.join(f"[![{alt}]({url})]({target})" for alt, url, target in links)


def updated_readme(readme: str, badges: dict[str, Badge], row: str | None = None) -> str:
    """Replace the linked images in the centred header. The hst-decomp badge lives further down."""
    header = readme.partition("</div>")[0]
    rows = list(re.finditer(r"^\[!\[[^\r\n]*(?:\r?\n\[!\[[^\r\n]*)*", header, re.MULTILINE))
    if len(rows) != 1 or '<div align="center">' not in header[:rows[0].start()]:
        raise BadgeError("README.md needs one badge row in the centred header")
    shown_row = rows[0]
    live = SHIELDS in shown_row[0] if row is None else row == "live"
    newline = "\r\n" if "\r\n" in shown_row[0] else "\n"
    replacement = badge_row(badges, live, newline)
    if row is None:
        for name, badge in badges.items():
            source = f"{BADGE_DIR.as_posix()}/{name}.svg"
            shown = list(re.finditer(rf"!\[[^\]]*\]\({re.escape(source)}\)", readme))
            expected = 0 if live and name != "hst-decomp" else 1
            if len(shown) != expected:
                raise BadgeError(f"README.md shows {source} {len(shown)} times, expected {expected}")
            if name == "hst-decomp":
                readme = f"{readme[:shown[0].start()]}![{badge.title}]({source}){readme[shown[0].end():]}"
    return readme[:shown_row.start()] + replacement + readme[shown_row.end():]


def refresh_hst_record(path: Path, repository: str = HST_REPOSITORY) -> None:
    """Read the figure from the newest commit of hst-decomp's default branch and record it with that commit."""
    with tempfile.TemporaryDirectory() as temp:
        def git(*args: str) -> str:
            result = subprocess.run(["git", *args], cwd=temp, env=isolated_git_env(), capture_output=True,
                                    text=True, encoding="utf-8")
            if result.returncode:
                raise BadgeError(f"git {args[0]} of {repository} failed: {result.stderr.strip()}")
            return result.stdout

        git("clone", "--quiet", "--depth", "1", "--no-checkout", repository, "clone")
        commit, seconds = git("-C", "clone", "log", "-1", "--format=%H %ct").split()
        report = json.loads(git("-C", "clone", "show", f"{commit}:{HST_REPORT}"), parse_float=str, parse_int=str)
    record = {
        "source": f"{repository}/blob/{commit}/{HST_REPORT}",
        "commit": commit,
        "date": datetime.datetime.fromtimestamp(int(seconds), datetime.timezone.utc).date().isoformat(),
        "matched_code_percent": report["measures"]["matched_code_percent"],
    }
    path.write_bytes((json.dumps(record, indent=2) + "\n").encode("utf-8"))


def main(argv: list[str] | None = None, root: Path = ROOT) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--row", choices=("live", "local"), help="switch the README header to Shields or local drawings")
    mode.add_argument("--check", action="store_true", help="exit 1 when a badge or its alt text is stale")
    mode.add_argument("--out-dir", type=Path, help="write only the badges, into this folder")
    mode.add_argument("--refresh-hst-decomp", action="store_true",
                      help="read the hst-decomp figure again over the network first")
    args = parser.parse_args(argv)
    try:
        if args.refresh_hst_decomp:
            refresh_hst_record(root / HST_RECORD)
        badges = generate(root)
        folder = args.out_dir or root / BADGE_DIR
        wanted = {folder / f"{name}.svg": draw(badge).encode("utf-8") for name, badge in badges.items()}
        if args.out_dir is None:
            readme = root / "README.md"
            wanted[readme] = updated_readme(readme.read_bytes().decode("utf-8"), badges, args.row).encode("utf-8")
    except (BadgeError, make_app_icon.ResourceError, KeyError, ValueError, OSError) as exc:
        print(f"gen_badges: {exc}", file=sys.stderr)
        return 1
    if args.check:
        stale = [path.name for path, data in wanted.items() if not path.is_file() or path.read_bytes() != data]
        if stale:
            print(f"gen_badges: stale: {', '.join(stale)}; run python tools/gen_badges.py", file=sys.stderr)
        return int(bool(stale))
    folder.mkdir(parents=True, exist_ok=True)
    for path, data in wanted.items():
        path.write_bytes(data)
    return 0


if __name__ == "__main__":
    sys.exit(main())
