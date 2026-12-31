#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""A mod folder's files in place of the disc's (#6047), through the runtime's own disc reader.

The disc is made here and holds no game's data. A small C program answers the reader's calls one
line at a time, so a test can change a mod while the "game" runs. The rebuilt disc is also read
sector by sector and parsed by this file's own ISO 9660 reader, which knows nothing of mods: what a
path gives and what the sectors give must be the same."""

from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

RT = ROOT / "src" / "rt"
CC = os.environ.get("CC") or shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")
SECTOR = 2048

HARNESS = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "iso.h"

static void hex(const unsigned char *p, int n) {
    for (int i = 0; i < n; i++) printf("%02x", p[i]);
    printf("\n");
}

int main(void) {
    static char line[1024];
    static unsigned char data[1 << 16];
    while (fgets(line, sizeof line, stdin)) {
        char *arg = strchr(line, ' ');
        unsigned lba, size, offset, bytes;
        line[strcspn(line, "\r\n")] = 0;
        if (arg) *arg++ = 0; else arg = line + strlen(line);
        if (!strcmp(line, "init")) printf("%d\n", iso_init());
        else if (!strcmp(line, "keep")) printf("%d\n", iso_mods_keep_disc_file(arg));
        else if (!strcmp(line, "lookup")) {
            uint32_t l, s;
            if (iso_lookup(arg, &l, &s)) printf("none\n");
            else printf("%u %u\n", (unsigned)l, (unsigned)s);
        } else if (!strcmp(line, "read") && sscanf(arg, "%u %u %u", &lba, &offset, &bytes) == 3) {
            memset(data, 0xee, sizeof data);   /* what a read leaves out shows */
            int got = iso_read(lba, offset, data, bytes);
            if (got < 0) printf("error\n");
            else hex(data, got);
        } else if (!strcmp(line, "list") && sscanf(arg, "%u", &size) == 1) {
            IsoDirEntry e;
            int rc = iso_list(strchr(arg, ' ') ? strchr(arg, ' ') + 1 : "", size, &e);
            if (rc == 1) printf("%u %u %d %s\n", (unsigned)e.lba, (unsigned)e.size, e.is_dir, e.name);
            else printf("%d\n", rc);
        } else if (!strcmp(line, "sectors")) {
            uint32_t n = 0;
            if (iso_sector_count(&n)) printf("none\n");
            else printf("%u\n", (unsigned)n);
        } else if (!strcmp(line, "state")) {
            IsoModsState s;
            iso_mods_state(&s);
            printf("%d %d %d %u %u %u %u\n", s.asked, (int)s.off, s.failed, s.mods, s.files, s.left_out,
                   s.overruled);
        } else if (!strcmp(line, "lost")) {
            char mod[256];
            printf("%s\n", iso_mods_lost(mod) ? mod : "-");
        } else printf("?\n");
        fflush(stdout);
    }
    return 0;
}
"""


def both(value: int, width: int) -> bytes:
    return value.to_bytes(width, "little") + value.to_bytes(width, "big")


FOLDER, MORE = 2, 128


def record(name: bytes, lba: int, size: int, flags: int = 0) -> bytes:
    """One directory record (ECMA-119 9.1)."""
    body = bytes([0]) + both(lba, 4) + both(size, 4) + bytes(7) + bytes([flags, 0, 0]) + both(1, 2)
    body += bytes([len(name)]) + name + (b"" if len(name) % 2 else b"\0")
    return bytes([len(body) + 1]) + body


def pattern(seed: int, size: int) -> bytes:
    return bytes((seed * 37 + i * 11 + (i >> 8) * 5) & 0xFF for i in range(size))


DATA = "PSP_GAME/USRDIR"
# More small files than the runtime keeps open at a time.
MANY = [f"{DATA}/MANY/{i:02}.BIN" for i in range(20)]
FILES: dict[str, tuple[int, bytes]] = {}
FOLDERS = {"": 20, "PSP_GAME": 21, "PSP_GAME/SYSDIR": 22, DATA: 23, f"{DATA}/SUB": 24, f"{DATA}/MANY": 25}
END = 65         # the disc's sectors
LONG_ROOT = 26   # the long names (Joliet), only on the disc that asks for them


def setUpModule() -> None:
    """The disc's files: a name, its sector and its bytes. SHORT.BIN and TWIN.BIN stand in the
    same sector."""
    FILES.update({
        "PSP_GAME/PARAM.SFO": (30, pattern(1, 300)),
        "PSP_GAME/SYSDIR/EBOOT.BIN": (31, b"\x7fELF" + pattern(2, 100)),
        f"{DATA}/ONE.BIN": (32, pattern(3, 5000)),
        f"{DATA}/TWO.BIN": (35, pattern(4, 2048)),
        f"{DATA}/EMPTY.BIN": (35, b""),
        f"{DATA}/SHORT.BIN": (36, pattern(5, 100)),
        f"{DATA}/TWIN.BIN": (36, pattern(5, 100)),
        f"{DATA}/CODE.PRX": (37, b"~PSP" + pattern(6, 60)),
        f"{DATA}/SAFE.EDAT": (38, b"\0PGD" + pattern(7, 60)),
        f"{DATA}/PARAM.CSV": (39, pattern(8, 60)),
        f"{DATA}/SUB/DEEP.BIN": (40, pattern(9, 3000)),
    })
    FILES.update({path: (45 + i, pattern(100 + i, 50 + i)) for i, path in enumerate(MANY)})


def folder_bytes(path: str, sectors: dict[str, int], entries: list[tuple[bytes, int, int, int]]) -> bytes:
    parent = path.rpartition("/")[0]
    out = record(b"\0", sectors[path], SECTOR, FOLDER) + record(b"\1", sectors[parent], SECTOR, FOLDER)
    out += b"".join(record(*entry) for entry in entries)
    assert len(out) <= SECTOR
    return out.ljust(SECTOR, b"\0")


def make_disc(tail: int = 0, long_names: bool = False, odd: bool = False) -> bytes:
    """The disc image. `tail` cuts so many bytes off its last sector. `odd` adds to USRDIR a file
    in two pieces, one that lies over the folder SUB's own sector, and an archive."""
    image = bytearray(END * SECTOR)

    def put(lba: int, data: bytes) -> None:
        image[lba * SECTOR:lba * SECTOR + len(data)] = data

    def volume(lba: int, kind: int, root: int) -> None:
        head = bytearray(SECTOR)
        head[0:7] = bytes([kind]) + b"CD001\1"
        head[80:88] = both(END, 4)
        head[120:124] = head[124:128] = both(1, 2)
        head[128:132] = both(SECTOR, 2)
        head[156:190] = record(b"\0", root, SECTOR, FOLDER)
        if kind == 2:
            head[88:91] = b"%/E"
        put(lba, bytes(head))

    for path, sector in FOLDERS.items():
        entries = [(name.rpartition("/")[2].encode() + b";1", lba, len(data), 0)
                   for name, (lba, data) in FILES.items() if name.rpartition("/")[0] == path]
        entries += [(name.rpartition("/")[2].encode(), lba, SECTOR, FOLDER)
                    for name, lba in FOLDERS.items() if name and name.rpartition("/")[0] == path]
        if odd and path == DATA:
            entries += [(b"SPLIT.BIN;1", 42, SECTOR, MORE), (b"SPLIT.BIN;1", 44, 10, 0),
                        (b"COVER.BIN;1", FOLDERS[f"{DATA}/SUB"], SECTOR, 0), (b"PACK.XB;1", 43, 90, 0)]
        put(sector, folder_bytes(path, FOLDERS, sorted(entries, key=lambda entry: entry[0])))
    volume(16, 1, 20)
    if long_names:
        volume(17, 2, LONG_ROOT)
        sectors = {"": LONG_ROOT, "PSP_GAME": 27, DATA: 28}

        def wide(text: str) -> bytes:
            return text.encode("utf-16-be")

        put(26, folder_bytes("", sectors, [(wide("PSP_GAME"), 27, SECTOR, FOLDER)]))
        put(27, folder_bytes("PSP_GAME", sectors, [(wide("USRDIR"), 28, SECTOR, FOLDER)]))
        put(28, folder_bytes(DATA, sectors, [
            (wide("one.bin"), 32, 5000, 0), (wide("the second file.bin"), 35, 2048, 0),
            (wide("a long twin.bin"), 36, 100, 0)]))
    put(18 if long_names else 17, b"\xffCD001\1")
    for lba, data in FILES.values():
        put(lba, data)
    for lba in range(42, 45):
        put(lba, pattern(lba, SECTOR))
    return bytes(image[:len(image) - tail])


def read_volume(image: bytes, sector: int = 16) -> dict[str, tuple[int, bytes]]:
    """Every file of an image, by this file's own reading of the volume described at `sector`, whose
    size must hold all of the image."""
    head = image[sector * SECTOR:(sector + 1) * SECTOR]
    assert head[1:6] == b"CD001"
    names = "utf-16-be" if head[0] == 2 else "ascii"
    assert int.from_bytes(head[80:84], "little") == int.from_bytes(head[84:88], "big")
    assert int.from_bytes(head[80:84], "little") * SECTOR >= len(image)
    files: dict[str, tuple[int, bytes]] = {}

    def walk(prefix: str, raw: bytes) -> None:
        pos = 0
        while pos < len(raw) and raw[pos]:
            entry = raw[pos:pos + raw[pos]]
            lba, size = int.from_bytes(entry[2:6], "little"), int.from_bytes(entry[10:14], "little")
            assert lba == int.from_bytes(entry[6:10], "big") and size == int.from_bytes(entry[14:18], "big")
            name = entry[33:33 + entry[32]]
            data = image[lba * SECTOR:lba * SECTOR + size]
            assert len(data) == size
            if name not in (b"\0", b"\1"):
                path = prefix + name.decode(names).removesuffix(";1")
                if entry[25] & 2:
                    walk(path + "/", data)
                else:
                    files[path] = (lba, data)
            pos += raw[pos]

    root = int.from_bytes(head[158:162], "little")
    walk("", image[root * SECTOR:root * SECTOR + SECTOR])
    return files


class Reader:
    """The running "game"."""

    def __init__(self, program: Path, disc: Path, mods: Path | None, names: str | None, extra: dict[str, str]):
        env = {k: v for k, v in os.environ.items() if not k.startswith("SR_")}
        env["PSP_ISO"] = str(disc)
        if mods is not None:
            env["SR_MODS_DIR"] = str(mods)
        if names is not None:
            env["SR_MODS"] = names
        env.update(extra)
        self.log_file = tempfile.TemporaryFile()
        self.run = subprocess.Popen([str(program)], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                    stderr=self.log_file, env=env, text=True, encoding="utf-8")

    def ask(self, line: str) -> str:
        assert self.run.stdin and self.run.stdout
        self.run.stdin.write(line + "\n")
        self.run.stdin.flush()
        answer = self.run.stdout.readline()
        if not answer:
            raise AssertionError(f"the reader ended at {line!r}: {self.log()}")
        return answer.rstrip("\n")

    def lookup(self, path: str) -> tuple[int, int] | None:
        answer = self.ask(f"lookup {path}")
        if answer == "none":
            return None
        lba, size = answer.split()
        return int(lba), int(size)

    def read(self, lba: int, offset: int, size: int) -> bytes | None:
        answer = self.ask(f"read {lba} {offset} {size}")
        return None if answer == "error" else bytes.fromhex(answer)

    def file(self, path: str, step: int = 1777) -> bytes | None:
        """A file as the game reads it, in steps that do not end with a sector."""
        found = self.lookup(path)
        if found is None:
            return None
        out = b""
        while len(out) < found[1]:
            part = self.read(found[0], len(out), min(step, found[1] - len(out)))
            if not part:
                return None
            out += part
        return out

    def image(self, step: int = 5 * SECTOR) -> bytes:
        """The whole disc by sector number, as through the raw UMD device."""
        total = int(self.ask("sectors")) * SECTOR
        out = b""
        while len(out) < total:
            part = self.read(len(out) // SECTOR, len(out) % SECTOR, min(step, total - len(out)))
            if not part:
                break
            out += part
        return out

    def log(self) -> str:
        self.log_file.seek(0)
        return self.log_file.read().decode("utf-8", "replace")

    def close(self) -> str:
        if self.run.stdin:
            self.run.stdin.close()
        if self.run.stdout:
            self.run.stdout.close()
        self.run.wait(30)
        log = self.log()
        self.log_file.close()
        return log


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class DiscModsTests(unittest.TestCase):
    folder: tempfile.TemporaryDirectory[str]
    program: Path
    disc: Path

    @classmethod
    def setUpClass(cls) -> None:
        cls.folder = tempfile.TemporaryDirectory()
        base = Path(cls.folder.name)
        source = base / "harness.c"
        source.write_text(HARNESS, encoding="utf-8")
        cls.program = base / "harness.exe"
        command = [CC or "cc", "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", f"-I{RT}", "-o", str(cls.program), str(source),
                   *(str(RT / name) for name in ("iso_public.c", "iso_dir_walk.c", "iso_mods.c", "perf.c")),
                   str(ROOT / "src" / "core" / "nk_shared_helpers.c")]
        if os.name != "nt":
            command.append("-pthread")
        built = subprocess.run(command, capture_output=True, text=True, check=False)
        if built.returncode:
            raise AssertionError("the reader does not compile:\n" + built.stderr)
        cls.disc = base / "disc.iso"
        cls.disc.write_bytes(make_disc())

    @classmethod
    def tearDownClass(cls) -> None:
        cls.folder.cleanup()

    def setUp(self) -> None:
        box = tempfile.TemporaryDirectory()
        self.addCleanup(box.cleanup)
        self.mods = Path(box.name)

    def mod(self, name: str, files: dict[str, bytes]) -> Path:
        for path, data in files.items():
            target = self.mods / name / path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(data)
        return self.mods / name

    def start(self, names: str | None, disc: Path | None = None, extra: dict[str, str] | None = None) -> Reader:
        reader = Reader(self.program, disc or self.disc, self.mods, names, extra or {})
        self.addCleanup(lambda: reader.run.poll() is None and reader.close())
        return reader

    def check_disc(self, reader: Reader, changed: dict[str, bytes], disc: bytes | None = None) -> bytes:
        """By path, by listing and by sector the disc holds `changed`, and its own files elsewhere."""
        image = reader.image()
        by_sector = read_volume(image)
        self.assertEqual(set(by_sector), set(FILES))
        for path, (_lba, own) in FILES.items():
            want = changed.get(path, own)
            with self.subTest(path=path):
                found = reader.lookup("disc0:/" + path)
                self.assertIsNotNone(found)
                assert found
                self.assertEqual(found[1], len(want))
                self.assertEqual(reader.file("disc0:/" + path) or b"", want)
                self.assertEqual(by_sector[path], (found[0], want))
                if want:
                    named = f"disc0:/sce_lbn0x{found[0]:x}_size0x{len(want):x}"
                    self.assertEqual(reader.lookup(named), found)
                    self.assertEqual(reader.file(named), want)
        for folder in FOLDERS:
            listed = {}
            index = 0
            while (answer := reader.ask(f"list {index} disc0:/{folder}")) != "0":
                lba, size, is_folder, name = answer.split(" ", 3)
                if is_folder == "0":
                    listed[(folder + "/" + name).lstrip("/")] = (int(lba), int(size))
                index += 1
            self.assertEqual(listed, {path: (lba, len(data)) for path, (lba, data) in by_sector.items()
                                      if path.rpartition("/")[0] == folder})
        return image

    def assert_left_out(self, reader: Reader, mod: str, reason: str) -> None:
        self.assertEqual(reader.ask("init"), "0")
        self.assertEqual(reader.ask("state").split()[3:6], ["0", "0", "1"], reader.log())
        self.assertIn(f"DISC_MODS: '{mod}' is left out: {reason}", reader.log())
        self.assertEqual(reader.image(), self.disc.read_bytes())

    def test_without_mods_the_disc_is_read_as_it_is(self) -> None:
        self.mod("a", {f"{DATA}/ONE.BIN": b"new"})
        for names in (None, ""):
            with self.subTest(names=names):
                reader = self.start(names)
                self.assertEqual(self.check_disc(reader, {}), self.disc.read_bytes())
                self.assertEqual(reader.ask("state"), "0 0 0 0 0 0 0")
                self.assertNotIn("DISC_MODS", reader.close())

    def test_a_file_of_the_same_length_keeps_its_place(self) -> None:
        new = pattern(50, 5000)
        self.mod("a", {f"{DATA}/ONE.BIN": new})
        reader = self.start("a")
        image = self.check_disc(reader, {f"{DATA}/ONE.BIN": new})
        disc = self.disc.read_bytes()
        self.assertEqual(reader.lookup(f"disc0:/{DATA}/ONE.BIN"), (32, 5000))
        self.assertEqual(image, disc[:32 * SECTOR] + new + disc[32 * SECTOR + 5000:])
        self.assertIn("DISC_MODS: on: 1 mod, 1 file in place of the disc's", reader.log())

    def test_shorter_files(self) -> None:
        for size in (4999, 2048, 1, 0):
            with self.subTest(size=size):
                new = pattern(51, size)
                self.mod("a", {f"{DATA}/ONE.BIN": new})
                reader = self.start("a")
                image = self.check_disc(reader, {f"{DATA}/ONE.BIN": new})
                self.assertEqual(reader.lookup(f"{DATA}/ONE.BIN"), (32, size))
                # A game that knows the file's old length finds zeros after the new end.
                self.assertEqual(image[32 * SECTOR:35 * SECTOR], new.ljust(3 * SECTOR, b"\0"))
                self.assertEqual(len(image), END * SECTOR)

    def test_a_longer_file_that_fits_its_sectors_stays(self) -> None:
        new = pattern(52, 3 * SECTOR)
        self.mod("a", {f"{DATA}/ONE.BIN": new})
        reader = self.start("a")
        self.assertEqual(len(self.check_disc(reader, {f"{DATA}/ONE.BIN": new})), END * SECTOR)
        self.assertEqual(reader.lookup(f"{DATA}/ONE.BIN"), (32, 3 * SECTOR))

    def test_a_longer_file_moves_behind_the_disc(self) -> None:
        new, second = pattern(53, 3 * SECTOR + 1), pattern(54, 9000)
        self.mod("a", {f"{DATA}/ONE.BIN": new, f"{DATA}/TWO.BIN": second})
        reader = self.start("a")
        image = self.check_disc(reader, {f"{DATA}/ONE.BIN": new, f"{DATA}/TWO.BIN": second})
        self.assertEqual(len(image), (END + 4 + 5) * SECTOR)
        self.assertEqual(reader.ask("sectors"), str(END + 9))
        # The old sectors are the disc's still, and a read there is named once.
        self.assertEqual(image[32 * SECTOR:36 * SECTOR], self.disc.read_bytes()[32 * SECTOR:36 * SECTOR])
        self.assertEqual(reader.log().count("by a sector number of its own"), 2)
        # One read over the end of the image, over both new files and past the new end.
        self.assertEqual(reader.read(END - 1, 0, 60000), image[(END - 1) * SECTOR:])
        self.assertEqual(reader.read(END + 9, 0, 16), b"")

    def test_reads_that_begin_or_end_inside_a_changed_field(self) -> None:
        """A folder's record names the new place and size, 16 bytes. Read from each byte to each byte
        around them, as a game that reads the folder by sector may, and the same for the disc's size."""
        self.mod("a", {f"{DATA}/ONE.BIN": pattern(59, 9000)})
        reader = self.start("a")
        expected = {23: record(b"ONE.BIN;1", END, 9000), 16: both(END + 5, 4)}
        for sector, field in expected.items():
            whole = reader.read(sector, 0, SECTOR) or b""
            self.assertEqual(whole.count(field), 1)
            at = whole.index(field)
            first, last = max(at - 2, 0), at + (20 if sector == 23 else 10)
            for start in range(first, last):
                for end in range(start + 1, last + 1):
                    self.assertEqual(reader.read(sector, start, end - start), whole[start:end], (start, end))

    def test_the_first_question_after_the_start(self) -> None:
        # Checking the mod has just read this folder from the disc's own records.
        self.mod("a", {f"{DATA}/ONE.BIN": pattern(58, 9000)})
        self.assertEqual(self.start("a").lookup(f"{DATA}/ONE.BIN"), (END, 9000))
        listed = {}
        reader = self.start("a")
        for index in range(20):
            answer = reader.ask(f"list {index} {DATA}").split()
            if len(answer) == 4:
                listed[answer[3]] = answer[:2]
        self.assertEqual(listed["ONE.BIN"], [str(END), "9000"])

    def test_an_image_that_ends_inside_a_sector(self) -> None:
        disc = self.mods / "cut.iso"
        disc.write_bytes(make_disc(tail=1000))
        self.mod("a", {f"{DATA}/TWO.BIN": pattern(55, 3000)})
        plain = self.start(None, disc)
        self.assertEqual(plain.ask("sectors"), str(END - 1))
        self.assertEqual(len(plain.read(END - 1, 0, 5000) or b""), 1048)
        reader = self.start("a", disc)
        self.assertEqual(reader.lookup(f"{DATA}/TWO.BIN"), (END, 3000))
        joined = reader.read(END - 1, 0, 5000) or b""
        self.assertEqual(joined, disc.read_bytes()[(END - 1) * SECTOR:] + bytes(1000) + pattern(55, 3000)[:2952])

    def test_files_that_share_a_place(self) -> None:
        # The other name goes on finding the disc's bytes, and the empty file can be filled.
        changed = {f"{DATA}/SHORT.BIN": pattern(56, 90), f"{DATA}/EMPTY.BIN": pattern(57, 10)}
        self.mod("a", changed)
        reader = self.start("a")
        self.check_disc(reader, changed)
        self.assertNotIn("sector number of its own", reader.log())

    def test_two_mods_in_both_orders(self) -> None:
        one = {f"{DATA}/ONE.BIN": pattern(60, 700), f"{DATA}/TWO.BIN": pattern(61, 700)}
        two = {f"{DATA}/ONE.BIN": pattern(62, 9000), f"{DATA}/SUB/DEEP.BIN": pattern(63, 5)}
        self.mod("first mod", one)
        self.mod("second", two)
        for names, want, winner, loser in (("first mod/second", two | one, "first mod", "second"),
                                           ("second/first mod", one | two, "second", "first mod")):
            with self.subTest(names=names):
                reader = self.start(names)
                self.check_disc(reader, want)
                self.assertIn(f"{DATA}/ONE.BIN comes from '{winner}', not from '{loser}'", reader.log())
                self.assertEqual(reader.ask("state"), "1 0 0 2 3 0 1")
        with self.subTest("one switched off"):
            self.check_disc(self.start("second"), two)

    def test_names_in_another_case_and_files_that_are_no_part(self) -> None:
        new = pattern(64, 40)
        self.mod("a", {"psp_game/usrdir/Sub/deep.bin": new, "README.txt": b"hello", "extras/x.bin": b"x",
                       "psp_game/usrdir/.hidden": b"x", "psp_game/usrdir/Thumbs.db": b"x"})
        reader = self.start("a")
        self.check_disc(reader, {f"{DATA}/SUB/DEEP.BIN": new})
        self.assertEqual(reader.file("DISC0:\\psp_game\\USRDIR\\sub\\DEEP.bin"), new)

    def test_long_names_find_the_new_file_too(self) -> None:
        disc = self.mods / "long.iso"
        disc.write_bytes(make_disc(long_names=True))
        for name in ("TWO.BIN", "the second file.bin"):
            with self.subTest(name=name):
                new = pattern(65, 4097)
                self.mod(name, {f"{DATA}/{name}": new})
                reader = self.start(name, disc)
                for path in ("TWO.BIN", "the second file.bin"):
                    self.assertEqual(reader.lookup(f"{DATA}/{path}"), (END, 4097), reader.log())
                    self.assertEqual(reader.file(f"{DATA}/{path}"), new)
                self.assertEqual(reader.file(f"{DATA}/one.bin"), FILES[f"{DATA}/ONE.BIN"][1])
                # Both volumes hold the new sectors, and the rest of the second one's descriptor is the disc's.
                image, was = reader.image(), disc.read_bytes()
                self.assertEqual(read_volume(image, 16)[f"{DATA}/TWO.BIN"], (END, new))
                self.assertEqual(read_volume(image, 17)[f"{DATA}/the second file.bin"], (END, new))
                self.assertEqual(image[17 * SECTOR:17 * SECTOR + 80], was[17 * SECTOR:17 * SECTOR + 80])
                self.assertEqual(image[17 * SECTOR + 88:20 * SECTOR], was[17 * SECTOR + 88:20 * SECTOR])
                # An emptied file still has one entry, not one for each of its names.
                shutil.rmtree(self.mods / name)
                self.mod(name, {f"{DATA}/{name}": b""})
                reader = self.start(name, disc)
                listed = [reader.ask(f"list {i} {DATA}").split(" ", 3)[-1] for i in range(12)]
                self.assertEqual(len([entry for entry in listed if entry in ("TWO.BIN", "the second file.bin")]), 1)
        # Two plain names and one long name for the same sectors: one of them would stay old.
        self.mod("twin", {f"{DATA}/SHORT.BIN": b"new"})
        reader = self.start("twin", disc)
        self.assertEqual(reader.file(f"{DATA}/SHORT.BIN"), FILES[f"{DATA}/SHORT.BIN"][1])
        self.assertIn("left out: the disc has the same file under two names", reader.log())

    def test_what_is_left_out_whole(self) -> None:
        good = {f"{DATA}/ONE.BIN": b"new"}
        cases = {
            "missing": ({f"{DATA}/NEW.BIN": b"x"}, f"the disc has no such file ({DATA}/NEW.BIN)"),
            "sfo": ({"PSP_GAME/PARAM.SFO": b"x"}, "it replaces the game's program or its description"),
            "eboot": ({"PSP_GAME/SYSDIR/EBOOT.BIN": b"x"}, "it replaces the game's program or its description"),
            "prx": ({f"{DATA}/CODE.PRX": b"x"}, "it replaces a program"),
            "to-prx": ({f"{DATA}/TWO.BIN": b"~PSP...."}, "it replaces a program"),
            "protected": ({f"{DATA}/SAFE.EDAT": b"plain"}, "one of the two files is protected (PGD)"),
            "to-protected": ({f"{DATA}/TWO.BIN": b"\0PGD...."}, "one of the two files is protected (PGD)"),
            "folder-as-file": ({f"{DATA}/SUB": b"x"}, "the disc has no such file"),
        }
        for name, (files, reason) in cases.items():
            with self.subTest(name=name):
                self.mod(name, good | files)
                self.assert_left_out(self.start(name), name, reason)
        self.mod("nothing", {"readme.txt": b"x"})
        self.assert_left_out(self.start("nothing"), "nothing", "it holds no file under PSP_GAME")
        self.assert_left_out(self.start("not there"), "not there", "the folder can't be read")
        self.assert_left_out(self.start(".."), "..", "it is not a folder's name")
        self.assert_left_out(self.start("a:b"), "a:b", "it is not a folder's name")

    def test_a_broken_mod_leaves_the_others_on(self) -> None:
        self.mod("broken", {f"{DATA}/ONE.BIN": b"broken", f"{DATA}/NEW.BIN": b"x"})
        self.mod("good", {f"{DATA}/ONE.BIN": b"good"})
        reader = self.start("broken/good/good")
        self.check_disc(reader, {f"{DATA}/ONE.BIN": b"good"})
        self.assertEqual(reader.ask("state"), "1 0 0 1 1 2 0")
        self.assertIn("'good' is left out: it is named twice", reader.log())

    @unittest.skipIf(os.name == "nt", "links and names that Windows does not let a test make")
    def test_links_and_odd_names(self) -> None:
        secret = self.mods / "secret.bin"
        secret.write_bytes(b"secret")
        folder = self.mod("link", {f"{DATA}/ONE.BIN": b"new"})
        (folder / DATA / "TWO.BIN").symlink_to(secret)
        self.assert_left_out(self.start("link"), "link",
                             f"it is a link, and a mod must hold the file itself ({DATA}/TWO.BIN)")
        folder = self.mod("folder link", {f"{DATA}/ONE.BIN": b"new"})
        outside = self.mod("outside", {"DEEP.BIN": b"new"})
        (folder / DATA / "SUB").symlink_to(outside)
        self.assert_left_out(self.start("folder link"), "folder link", "it is a link")
        (self.mods / "whole").symlink_to(self.mod("target", {f"{DATA}/ONE.BIN": b"new"}))
        self.assert_left_out(self.start("whole"), "whole", "it is a link, and a mod must be the folder itself")
        folder = self.mod("pipe", {f"{DATA}/ONE.BIN": b"new"})
        os.mkfifo(folder / DATA / "TWO.BIN")
        self.assert_left_out(self.start("pipe"), "pipe", "it is not a file")
        for name in ("SUB\\DEEP.BIN", "ONE.BIN;1", "disc0:ONE.BIN", "ONE.BIN\n"):
            with self.subTest(name=name):
                shutil.rmtree(self.mods / "odd", ignore_errors=True)
                self.mod("odd", {f"{DATA}/{name}": b"new"})
                self.assert_left_out(self.start("odd"), "odd", "no disc file can have this name")

    def test_two_spellings_in_one_mod(self) -> None:
        folder = self.mod("both", {f"{DATA}/ONE.BIN": b"upper", f"{DATA}/one.bin": b"lower"})
        if len(list((folder / DATA).iterdir())) < 2:
            self.skipTest("this file system keeps one of the two names")
        self.assert_left_out(self.start("both"), "both", "it holds this file twice")

    def test_a_file_changed_while_the_game_runs(self) -> None:
        def gone(path: Path) -> None:
            path.unlink()

        def other_bytes(path: Path) -> None:
            path.write_bytes(pattern(71, 5000))
            os.utime(path, (1, 1))

        def cut(path: Path) -> None:
            path.write_bytes(b"cut")

        def swapped(path: Path) -> None:
            path.rename(path.with_name("was"))
            path.write_bytes(pattern(70, 5000))

        for change in (gone, other_bytes, cut, swapped):
            with self.subTest(change=change.__name__):
                shutil.rmtree(self.mods / "a", ignore_errors=True)
                folder = self.mod("a", {f"{DATA}/ONE.BIN": pattern(70, 5000), f"{DATA}/TWO.BIN": b"two"})
                reader = self.start("a")
                lba, _size = reader.lookup(f"{DATA}/ONE.BIN") or (0, 0)
                self.assertEqual(reader.ask("lost"), "-")
                change(folder / DATA / "ONE.BIN")
                # Never the disc's bytes, also in a read that begins before the file.
                self.assertIsNone(reader.read(lba, 100, 10))
                self.assertIsNone(reader.read(lba - 1, 0, 3 * SECTOR))
                self.assertEqual(reader.ask("lost"), "a")
                self.assertEqual(reader.ask("lost"), "-")
                self.assertIsNone(reader.read(lba, 100, 10))
                self.assertEqual(reader.file(f"{DATA}/TWO.BIN"), b"two")
                self.assertEqual(reader.close().count("was changed or taken away while the game runs"), 1)

    @unittest.skipIf(os.name == "nt", "Windows keeps an open file in its place")
    def test_a_file_changed_after_a_read(self) -> None:
        folder = self.mod("a", {f"{DATA}/ONE.BIN": pattern(70, 5000)})
        reader = self.start("a")
        self.assertEqual(reader.read(32, 0, 10), pattern(70, 10))
        with open(folder / DATA / "ONE.BIN", "r+b") as file:
            file.write(b"other")
        os.utime(folder / DATA / "ONE.BIN", (5, 5))
        self.assertIsNone(reader.read(32, 0, 10))
        self.assertEqual(reader.ask("lost"), "a")

    def test_more_files_than_are_kept_open(self) -> None:
        # All of them in turn, twice, so that each open file is given up and found again.
        changed = {path: pattern(130 + i, 700 * i + 7) for i, path in enumerate(MANY)}
        for i, path in enumerate(MANY):
            self.mod(str(i % 3), {path: changed[path]})
        reader = self.start("0/1/2")
        self.check_disc(reader, changed)
        self.check_disc(reader, changed)

    def test_runs_that_take_no_mod(self) -> None:
        self.mod("a", {f"{DATA}/ONE.BIN": b"new"})
        cases = {"1": {"SR_ADHOC_ENABLED": "1"}, "2": {"SR_RECORD": "x.pad"}, "3": {"SR_SAVESTATE_DIR": "states"},
                 "4": {"SR_HEADLESS_ACCEPT_PRESENTED_FRAMES": "3"}}
        for number, extra in [*cases.items(), ("2", {"SR_REPLAY": "x.pad"}), ("3", {"SR_LOADSTATE": "x"})]:
            with self.subTest(**extra):
                reader = self.start("a", extra=extra)
                self.assertEqual(self.check_disc(reader, {}), self.disc.read_bytes())
                self.assertEqual(reader.ask("state").split()[:5], ["1", number, "0", "0", "0"])
                self.assertIn("DISC_MODS: off for this run: ", reader.log())
        self.check_disc(self.start("a", extra={"SR_ADHOC_ENABLED": "0", "SR_RECORD": ""}), {f"{DATA}/ONE.BIN": b"new"})

    def test_a_file_the_runtime_has_from_elsewhere(self) -> None:
        self.mod("a", {f"{DATA}/PARAM.CSV": b"new"})
        reader = self.start("a")
        self.assertEqual(reader.ask("keep param.csv"), "1")
        self.assert_left_out(reader, "a", "an enhancement package of this game rewrites the same file")

    def test_odd_files_of_the_disc(self) -> None:
        disc = self.mods / "odd.iso"
        disc.write_bytes(make_disc(odd=True))
        self.mod("split", {f"{DATA}/SPLIT.BIN": b"new"})
        reader = self.start("split", disc)
        self.assertEqual(reader.lookup(f"{DATA}/SPLIT.BIN"), (2**32 - 1, SECTOR + 10))
        self.assertIn("left out: the disc holds this file in several pieces", reader.log())
        # In its place the new file would lie over the folder.
        self.mod("cover", {f"{DATA}/COVER.BIN": b"new"})
        reader = self.start("cover", disc)
        self.assertEqual(reader.file(f"{DATA}/COVER.BIN"), b"new")
        self.assertEqual(reader.file(f"{DATA}/SUB/DEEP.BIN"), FILES[f"{DATA}/SUB/DEEP.BIN"][1])
        self.assertEqual(reader.read(24, 0, SECTOR), disc.read_bytes()[24 * SECTOR:25 * SECTOR])
        # The runtime reads an archive's members from the unpacked data, which the mod doesn't change.
        self.mod("pack", {f"{DATA}/PACK.XB": b"new"})
        self.assertEqual(self.start("pack", disc).file(f"{DATA}/PACK.XB"), b"new")
        reader = self.start("pack", disc, {"SR_DATAROOT": "unpacked"})
        self.assertEqual(reader.lookup(f"{DATA}/PACK.XB"), (43, 90))
        self.assertIn("left out: the runtime reads this archive from the game's unpacked data", reader.log())

    def test_a_file_too_large_for_a_game(self) -> None:
        folder = self.mod("a", {f"{DATA}/ONE.BIN": b"new"})
        try:
            os.truncate(folder / DATA / "ONE.BIN", 2**31)   # takes no space on most file systems
        except OSError as error:
            self.skipTest(f"no file of 2 GiB here: {error}")
        self.assert_left_out(self.start("a"), "a", "the file is 2 GiB or larger")

    def test_a_disc_whose_folders_cannot_all_be_read(self) -> None:
        image = bytearray(make_disc())
        image[24 * SECTOR] = 3   # SUB's first record is shorter than a record can be
        disc = self.mods / "damaged.iso"
        disc.write_bytes(image)
        self.mod("a", {f"{DATA}/ONE.BIN": b"new"})
        reader = self.start("a", disc)
        self.assertEqual(reader.image(), bytes(image))
        self.assertEqual(reader.ask("state").split()[:5], ["1", "0", "1", "0", "0"])
        self.assertIn("no mod is used", reader.log())

    def test_a_disc_with_a_damaged_entry(self) -> None:
        """An entry that can't be read costs only itself (#5901): the other files still take a mod."""
        image = bytearray(make_disc())
        folder = bytes(image[23 * SECTOR:24 * SECTOR])
        for entry in (record(b"TWO.BIN;1", 35, 2048), record(b"SUB", 24, SECTOR, FOLDER)):
            self.assertEqual(folder.count(entry), 1)
            image[23 * SECTOR + folder.index(entry) + 6] ^= 0x40   # its two sector numbers disagree
        disc = self.mods / "entry.iso"
        disc.write_bytes(image)
        self.mod("a", {f"{DATA}/ONE.BIN": b"new"})
        self.mod("b", {f"{DATA}/TWO.BIN": b"new"})
        reader = self.start("a/b", disc)
        self.assertEqual(reader.file(f"{DATA}/ONE.BIN"), b"new", reader.log())
        self.assertIsNone(reader.lookup(f"{DATA}/TWO.BIN"))
        self.assertIsNone(reader.lookup(f"{DATA}/SUB/DEEP.BIN"))
        self.assertEqual(reader.ask("state"), "1 0 0 1 1 1 0")
        self.assertIn("'b' is left out: the disc has no such file", reader.log())


if __name__ == "__main__":
    unittest.main()
