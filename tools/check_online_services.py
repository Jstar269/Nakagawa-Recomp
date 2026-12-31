#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Check the online features against the real services, by hand, before a release (#4759).

The player's own page, Settings > Online and developer options > Check online features, asks
whether each service answers. This tool asks the same and what a button can't: that the player's
reader accepts the cheat database on offer, whole; that a cover is found for a known disc ID; and
that PPSSPP's server list parses. The answers are read by the player's own C code, which the tool
compiles into a small program in a temporary folder; that needs a C compiler and nothing else.

It prints PASS or FAIL per feature with the reason, and exits 0 when every feature passed, 1 when
one failed and 2 when it did not run. Everything it downloads goes into that temporary folder,
which it removes. It sends each feature's own client name (for achievements, whose client name says
which system runs, a name of its own), no account and nothing about this PC.
Online play is a connection to the server's two ports that is closed again without signing in.

The maintainer runs it. It never runs in CI, in a test or from the player: it stops when it finds
itself in a CI job, and tools/test_prereq_fetcher.py checks that no workflow and no Makefile
names it.

Usage:
  python tools/check_online_services.py
  python tools/check_online_services.py --only cover-art --disc-id UCUS98711
  python tools/check_online_services.py --only online-play --server socom.cc
"""

from __future__ import annotations

import argparse
from collections.abc import Callable, Mapping, Sequence
from dataclasses import dataclass
import hashlib
import http.client
import json
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import sys
import tempfile
from typing import IO
import urllib.error
import urllib.parse
import urllib.request
from xml.etree import ElementTree
import zipfile

REPO_ROOT = Path(__file__).resolve().parents[1]
TIMEOUT_SECONDS = 30.0
DEFAULT_DISC_ID = "UCUS98711"
# RetroAchievements' look-up of a game by its hash, as nk_ach_check_request (nk_achievements.c)
# sends it: no account, and a hash that names no game.
ACHIEVEMENTS_URL = "https://retroachievements.org/dorequest.php"
ACHIEVEMENTS_FORM = "r=gameid&m=00000000000000000000000000000000"
ACHIEVEMENTS_CLIENT = "NakagawaRecomp/OnlineCheck"
ACHIEVEMENTS_MAX_BYTES = 4096

READER_SOURCE = r"""
#include "adhoc_servers.h"
#include "cheat_db.h"
#include "cover_art.h"
#include "news.h"
#include "nk_adhoc_relay.h"
#include "update_check.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *read_all(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    char *text = NULL;
    long end;
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) == 0 && (end = ftell(f)) >= 0 && fseek(f, 0, SEEK_SET) == 0 &&
        (text = (char *)malloc((size_t)end + 1u)) != NULL) {
        *size = fread(text, 1u, (size_t)end, f);
        text[*size] = '\0';
    }
    fclose(f);
    return text;
}

static void say(const char *key, const char *value) { printf("%s=%s\n", key, value); }

int main(int argc, char **argv) {
    char why[256] = "";
    size_t size = 0u;
    char *text;
    int ok = 0;
    if (argc == 2 && strcmp(argv[1], "constants") == 0) {
        say("cheat_host", NK_CHEAT_DB_HOST);
        say("cheat_sources_url", NK_CHEAT_DB_SOURCES_URL);
        say("cheat_client", NK_CHEAT_DB_USER_AGENT);
        printf("cheat_sources_max=%u\n", (unsigned)NK_CHEAT_DB_SOURCES_MAX_BYTES);
        say("cover_host", NK_COVER_ART_HOST);
        say("cover_client", NK_COVER_ART_USER_AGENT);
        printf("cover_max=%u\n", (unsigned)NK_COVER_ART_MAX_BYTES);
        say("list_host", NK_ADHOC_LIST_HOST);
        say("list_url", NK_ADHOC_LIST_URL);
        say("list_client", NK_ADHOC_LIST_USER_AGENT);
        printf("list_max=%u\n", (unsigned)NK_ADHOC_LIST_MAX_BYTES);
        say("news_host", NK_NEWS_HOST);
        say("news_url", NK_NEWS_URL);
        say("news_client", NK_NEWS_USER_AGENT);
        printf("news_max=%u\n", (unsigned)NK_NEWS_MAX_BYTES);
        say("update_host", NK_UPDATE_API_HOSTS);
        say("update_url", NK_UPDATE_RELEASES_URL);
        say("update_client", NK_UPDATE_USER_AGENT);
        printf("update_max=%u\n", (unsigned)NK_UPDATE_MAX_RELEASES_BYTES);
        say("relay_server", NK_ADHOC_DEFAULT_SERVER);
        printf("relay_lobby_port=%u\n", (unsigned)NK_RELAY_LOBBY_PORT);
        printf("relay_data_port=%u\n", (unsigned)NK_RELAY_DATA_PORT);
        return 0;
    }
    if (argc != 3) return 2;
    if (strcmp(argv[1], "cover-url") == 0) {
        char url[NK_COVER_ART_URL_MAX];
        if (!nk_cover_art_boxart_url(argv[2], url, sizeof(url))) return 1;
        say("url", url);
        return 0;
    }
    text = read_all(argv[2], &size);
    if (!text) return 2;
    if (strcmp(argv[1], "cheat-sources") == 0) {
        NkCheatDbSources list;
        const NkCheatDbStatus status = nk_cheat_db_parse_sources(text, size, &list, why, sizeof(why));
        ok = status == NK_CHEAT_DB_OK;
        if (ok) {
            const NkCheatDbSource *first = &list.sources[0];
            say("name", first->name);
            say("url", first->url);
            printf("size=%llu\nsha256=", (unsigned long long)first->size);
            for (size_t i = 0; i < sizeof(first->sha256); i++) printf("%02x", first->sha256[i]);
            printf("\n");
        } else say("reason", nk_cheat_db_status_name(status));
    } else if (strcmp(argv[1], "cheat-database") == 0) {
        NkCheatDbCounts counts;
        (void)nk_cheat_db_turn_off(text, size);
        const NkCheatDbStatus status = nk_cheat_db_check_text(text, size, &counts, why, sizeof(why));
        ok = status == NK_CHEAT_DB_OK;
        if (ok) printf("games=%lu\ncheats=%lu\n", (unsigned long)counts.games,
                       (unsigned long)counts.cheats);
        else say("reason", nk_cheat_db_status_name(status));
    } else if (strcmp(argv[1], "server-list") == 0) {
        static NkAdhocServerList list;
        const NkAdhocListStatus status = nk_adhoc_list_parse(text, size, &list, NULL, NULL);
        ok = status == NK_ADHOC_LIST_OK;
        if (ok) printf("servers=%lu\ndropped=%lu\n", (unsigned long)list.count,
                       (unsigned long)list.dropped);
        else say("reason", nk_adhoc_list_status_text(status));
    } else if (strcmp(argv[1], "cover") == 0) {
        uint32_t width = 0u;
        uint32_t height = 0u;
        ok = nk_cover_art_validate_png_header((const uint8_t *)text, size, NK_COVER_ART_MAX_SIDE,
                                              &width, &height);
        if (ok) printf("width=%lu\nheight=%lu\n", (unsigned long)width, (unsigned long)height);
        else say("reason", "not a PNG the player takes");
    } else if (strcmp(argv[1], "news") == 0) {
        NkNewsFeed feed;
        const NkNewsStatus status = nk_news_parse(text, size, &feed, why, sizeof(why));
        ok = status == NK_NEWS_OK;
        if (ok) printf("items=%lu\n", (unsigned long)feed.count);
        else say("reason", nk_news_status_name(status));
    } else if (strcmp(argv[1], "releases") == 0) {
        const NkUpdateTarget target = {NK_UPDATE_PLATFORM_WINDOWS_X64,
                                       NK_UPDATE_CHANNEL_EARLY_RELEASE};
        NkUpdateRelease newest;
        NkUpdateError error;
        /* A list with no full release is an answer, as on the player's page: newest is empty. */
        ok = nk_update_parse_releases(&target, text, size, &newest, &error) ||
             strcmp(error.code, "UPDATE_NO_RELEASES") == 0;
        say(ok ? "newest" : "reason", ok ? newest.tag : error.code);
    }
    if (!ok && why[0]) say("detail", why);
    free(text);
    return ok ? 0 : 1;
}
"""


class CheckFailed(Exception):
    """One feature's check failed; the message is the reason printed after FAIL."""


class HttpError(CheckFailed):
    """The server answered with an HTTP error, whose status is kept."""

    def __init__(self, host: str, status: int) -> None:
        super().__init__(f"{host} answered HTTP {status}")
        self.status = status


@dataclass(frozen=True)
class Request:
    """One HTTPS request: where, who may answer, who asks, and how much is read at most."""

    url: str
    host: str
    client: str
    max_bytes: int
    form: str | None = None
    media_types: tuple[str, ...] = ("application/json",)


Fetch = Callable[[Request], bytes]
Connect = Callable[[str, int], None]
Reader = Callable[[str, str], Mapping[str, str]]


def host_allowed(url: str, host: str) -> bool:
    parts = urllib.parse.urlsplit(url)
    return parts.scheme == "https" and parts.netloc.lower() == host


class SameHostRedirects(urllib.request.HTTPRedirectHandler):
    """Follows a redirect only to https:// on the host the feature may use, as the player does."""

    def __init__(self, host: str) -> None:
        self.host = host

    def redirect_request(self, req: urllib.request.Request, fp: IO[bytes], code: int, msg: str,
                         headers: object, newurl: str) -> urllib.request.Request | None:
        if not host_allowed(newurl, self.host):
            raise CheckFailed(f"{self.host} sent the request on to another address")
        return super().redirect_request(req, fp, code, msg, headers, newurl)  # type: ignore[arg-type]


def fetch(request: Request) -> bytes:
    """The answer's whole body, or CheckFailed with what went wrong."""
    if not host_allowed(request.url, request.host):
        raise CheckFailed(f"the address is not on {request.host}")
    data = request.form.encode("ascii") if request.form is not None else None
    opener = urllib.request.build_opener(SameHostRedirects(request.host))
    try:
        with opener.open(urllib.request.Request(request.url, data=data,
                                                headers={"User-Agent": request.client}),
                         timeout=TIMEOUT_SECONDS) as answer:
            if "Content-Type" in answer.headers and request.media_types and \
                    answer.headers.get_content_type() not in request.media_types:
                raise CheckFailed(f"{request.host} sent an unexpected Content-Type")
            body: bytes = answer.read(request.max_bytes + 1)
            declared = answer.headers.get("Content-Length")
    except urllib.error.HTTPError as error:
        error.close()
        raise HttpError(request.host, error.code) from error
    except OSError as error:
        reason = getattr(error, "reason", None) or error
        raise CheckFailed(f"no answer from {request.host}: {reason}") from error
    except (http.client.HTTPException, ValueError) as error:
        # Cut short, not HTTP, or a redirect to no address.
        raise CheckFailed(f"{request.host} sent an unreadable answer: {error!r}") from error
    if len(body) > request.max_bytes:
        raise CheckFailed(f"{request.host} sent more than {request.max_bytes} bytes")
    if declared is not None and declared.isdigit() and int(declared) != len(body):
        raise CheckFailed(f"{request.host} stopped after {len(body)} of {declared} bytes")
    return body


def connect(host: str, port: int) -> None:
    """Opens a TCP connection and closes it; nothing is sent."""
    try:
        socket.create_connection((host, port), timeout=TIMEOUT_SECONDS).close()
    except OSError as error:
        raise CheckFailed(f"{host} port {port} did not answer: {error}") from error


def make_list(name: str) -> list[str]:
    """The files of one plain `NAME := ...` list in mk/pipeline.mk."""
    text = (REPO_ROOT / "mk" / "pipeline.mk").read_text(encoding="utf-8")
    found = re.search(rf"^{name}\s*:=\s*(.+)$", text, re.MULTILINE)
    if not found or "$" in found.group(1):
        raise CheckFailed(f"mk/pipeline.mk has no plain list {name}")
    return found.group(1).split()


def build_reader(folder: Path, compiler: str) -> Reader:
    """Compiles the player's readers into folder and returns a call that runs one of them on a
    file: its key=value lines, or CheckFailed with the reason it gives."""
    source = folder / "reader.c"
    program = folder / ("reader.exe" if os.name == "nt" else "reader")
    source.write_text(READER_SOURCE, encoding="utf-8")
    platform = "src/core/nk_platform_win32.c" if os.name == "nt" else "src/core/nk_platform_posix.c"
    files = [*make_list("PLAYER_CORE_SOURCES"), platform, *make_list("UPDATE_SIG_SRCS"),
             "src/player/adhoc_servers.c", "src/player/cheat_db.c", "src/player/cover_art.c",
             "src/player/news.c", "src/player/package_builder.c", "src/player/update_check.c"]
    libraries = (["-lole32", "-lshell32", "-luuid", "-ladvapi32", "-lwinhttp", "-lbcrypt",
                  "-lws2_32"] if os.name == "nt" else ["-lm", "-ldl", "-pthread"])
    includes = ["src/core", "src/core/generated", "src/rt", "src/player", "src/ui",
                "third_party/monocypher"]
    command = [compiler, "-std=gnu99", "-O0", "-w", *(f"-I{path}" for path in includes),
               str(source), *dict.fromkeys(files), "-o", str(program), *libraries]
    try:
        built = subprocess.run(command, cwd=REPO_ROOT, capture_output=True, text=True,
                               errors="replace", check=False)
    except OSError as error:
        raise CheckFailed(f"the C compiler {compiler} did not start: {error}") from error
    if built.returncode != 0:
        lines = [line for line in built.stderr.splitlines() if "error" in line or "undefined" in line]
        raise CheckFailed("the player's readers did not compile: " +
                          (lines[0] if lines else f"exit code {built.returncode}"))

    def read(command_name: str, argument: str = "") -> Mapping[str, str]:
        done = subprocess.run([str(program), command_name, *([argument] if argument else [])],
                              capture_output=True, text=True, encoding="utf-8", errors="replace",
                              timeout=120, check=False)
        values = dict(line.split("=", 1) for line in done.stdout.splitlines() if "=" in line)
        if done.returncode != 0:
            raise CheckFailed(f"the player's reader refuses it: "
                              f"{values.get('detail') or values.get('reason') or 'no reason given'}")
        return values

    return read


def redump_name(disc_id: str) -> str:
    """The name the bundled Redump list has for a disc ID, which the cover's address is made of."""
    wanted = re.sub(r"[ -]", "", disc_id).upper()
    if not re.fullmatch(r"[A-Z]{4}[0-9]{5}", wanted):
        raise CheckFailed(f"{disc_id} is not a disc ID such as {DEFAULT_DISC_ID}")
    with zipfile.ZipFile(REPO_ROOT / "assets" / "redump" / "redump-psp.zip") as archive:
        games = ElementTree.fromstring(archive.read(archive.namelist()[0])).iter("game")
    for game in games:
        # "UCUS-98711, UCUS 98711GH": what follows the five digits names an edition, not a disc.
        serials = re.findall(r"(?:^|,)\s*([A-Z]{4})[- ]?([0-9]{5})", game.findtext("serial") or "")
        if (wanted[:4], wanted[4:]) in serials:
            return game.get("name", "")
    raise CheckFailed(f"the bundled Redump list has no disc {wanted}")


class Services:
    """The checks. fetch, connect and read are parameters so that a test needs no network."""

    def __init__(self, folder: Path, read: Reader, *, disc_id: str = DEFAULT_DISC_ID,
                 server: str | None = None, fetcher: Fetch = fetch,
                 connector: Connect = connect) -> None:
        self.folder = folder
        self.read = read
        self.constants = read("constants", "")
        self.disc_id = disc_id
        self.server = server or self.constants["relay_server"]
        self.fetch = fetcher
        self.connect = connector

    def download(self, prefix: str, url: str, name: str, max_bytes: int | None = None) -> Path:
        """One GET with a feature's own host, client name and limit, into the temporary folder."""
        values = self.constants
        path = self.folder / name
        types = {"cover": ("image/png",), "list": ("application/json",),
                 "cheat": ("text/plain", "application/octet-stream")}
        path.write_bytes(self.fetch(Request(url, values[f"{prefix}_host"], values[f"{prefix}_client"],
                                            max_bytes or int(values[f"{prefix}_max"]),
                                            media_types=types.get(prefix, ()))))
        return path

    def online_play(self) -> str:
        for key in ("relay_lobby_port", "relay_data_port"):
            self.connect(self.server, int(self.constants[key]))
        return f"{self.server} answers on both ports"

    def server_list(self) -> str:
        path = self.download("list", self.constants["list_url"], "servers.json")
        found = self.read("server-list", str(path))
        return f"{found['servers']} servers, {found['dropped']} left out"

    def cover_art(self) -> str:
        name = redump_name(self.disc_id)
        url = self.read("cover-url", name)["url"]
        found = self.read("cover", str(self.download("cover", url, "cover.png")))
        return f"{self.disc_id} is {name}, {found['width']} x {found['height']}"

    def cheat_database(self) -> str:
        path = self.folder / "sources.json"
        values = self.constants
        path.write_bytes(self.fetch(Request(values["cheat_sources_url"], values["cheat_host"],
                                            values["cheat_client"],
                                            int(values["cheat_sources_max"]),
                                            media_types=("application/json", "text/plain",
                                                         "application/octet-stream"))))
        source = self.read("cheat-sources", str(path))
        database = self.download("cheat", source["url"], "cheat.db", int(source["size"]))
        body = database.read_bytes()
        if len(body) != int(source["size"]):
            raise CheckFailed(f"the database has {len(body)} bytes; the list says {source['size']}")
        if hashlib.sha256(body).hexdigest() != source["sha256"]:
            raise CheckFailed("the database is not the file the list pins (SHA-256)")
        found = self.read("cheat-database", str(database))
        return f"{source['name']}: {found['games']} games, {found['cheats']} cheats"

    def achievements(self) -> str:
        host = urllib.parse.urlsplit(ACHIEVEMENTS_URL).netloc
        body = self.fetch(Request(ACHIEVEMENTS_URL, host, ACHIEVEMENTS_CLIENT,
                                  ACHIEVEMENTS_MAX_BYTES, ACHIEVEMENTS_FORM))
        try:
            answer = json.loads(body)
        except ValueError as error:
            raise CheckFailed(f"{host} sent something other than its JSON") from error
        if not isinstance(answer, dict) or answer.get("Success") is not True:
            raise CheckFailed(f"{host} refused the look-up")
        return f"{host} answers; signing in is not checked"

    def news(self) -> str:
        path = self.download("news", self.constants["news_url"], "news.json")
        return f"{self.read('news', str(path))['items']} items"

    def updates(self) -> str:
        nothing_yet = f"{self.constants['update_host']} answers; there is no full release yet"
        try:
            path = self.download("update", self.constants["update_url"], "releases.json")
        except HttpError as error:
            # GitHub's answer while the repository has no full release (nk_update_check).
            if error.status == 404:
                return nothing_yet
            raise
        newest = self.read("releases", str(path))["newest"]
        return f"the latest release is {newest}" if newest else nothing_yet


FEATURES: Mapping[str, tuple[str, Callable[[Services], str]]] = {
    "online-play": ("Online play", Services.online_play),
    "server-list": ("Online play server list", Services.server_list),
    "cover-art": ("Cover art", Services.cover_art),
    "cheat-database": ("Cheat database", Services.cheat_database),
    "achievements": ("Achievements", Services.achievements),
    "news": ("News", Services.news),
    "updates": ("Update check", Services.updates),
}


def run(services: Services, names: Sequence[str], out: IO[str]) -> bool:
    """One PASS or FAIL line per feature; True when every one passed."""
    passed = True
    for name in names:
        title, check = FEATURES[name]
        try:
            print(f"PASS {title}: {check(services)}", file=out, flush=True)
        except CheckFailed as error:
            passed = False
            print(f"FAIL {title}: {error}", file=out, flush=True)
    return passed


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Check the online features against the real services (by hand, never in CI).")
    parser.add_argument("--only", action="append", choices=sorted(FEATURES), metavar="FEATURE",
                        help="check only this feature; may be repeated: " + ", ".join(FEATURES))
    parser.add_argument("--disc-id", default=DEFAULT_DISC_ID,
                        help="the disc whose cover is looked for (default %(default)s)")
    parser.add_argument("--server", help="the ad hoc server to connect to (default: the shipped one)")
    parser.add_argument("--cc", default=os.environ.get("CC") or "gcc", help="the C compiler")
    args = parser.parse_args(argv)
    if os.environ.get("CI") or os.environ.get("GITHUB_ACTIONS"):
        print("NOT_RUN: this tool contacts real services and never runs in CI.", file=sys.stderr)
        return 2
    if shutil.which(args.cc) is None:
        print(f"NOT_RUN: no C compiler {args.cc}; name one with --cc.", file=sys.stderr)
        return 2
    with tempfile.TemporaryDirectory(prefix="nakagawa-online-check-") as folder:
        try:
            services = Services(Path(folder), build_reader(Path(folder), args.cc),
                                disc_id=args.disc_id, server=args.server)
        except CheckFailed as error:
            print(f"NOT_RUN: {error}", file=sys.stderr)
            return 2
        return 0 if run(services, args.only or list(FEATURES), sys.stdout) else 1


if __name__ == "__main__":
    raise SystemExit(main())
