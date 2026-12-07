# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Offline tests for tools/ppm2png.py and tools/pngcmp.py (synthetic images only)."""

import contextlib
import io
import struct
import sys
import tempfile
import unittest
import zlib
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))

import pngcmp  # noqa: E402
import ppm2png  # noqa: E402

W, H = 4, 3


def make_ppm(pixels, w=W, h=H):
    return b"P6\n%d %d\n255\n" % (w, h) + pixels


def base_pixels():
    return bytes((x * 20 + y * 7 + c) & 0xFF for y in range(H) for x in range(W) for c in range(3))


def chunk(tag, payload):
    return (struct.pack(">I", len(payload)) + tag + payload
            + struct.pack(">I", zlib.crc32(tag + payload) & 0xFFFFFFFF))


def make_png(color=2, depth=8, interlace=0, filt=0, split_idat=False):
    px = base_pixels()
    raw = b"".join(bytes([filt]) + px[y * W * 3:(y + 1) * W * 3] for y in range(H))
    compressed = zlib.compress(raw)
    idat = (chunk(b"IDAT", compressed[:3]) + chunk(b"IDAT", compressed[3:])
            if split_idat else chunk(b"IDAT", compressed))
    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, depth, color, 0, 0, interlace))
            + idat
            + chunk(b"IEND", b""))


class PngCmpTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)

    def convert(self, name, pixels, w=W, h=H):
        ppm = self.dir / (name + ".ppm")
        png = self.dir / (name + ".png")
        ppm.write_bytes(make_ppm(pixels, w, h))
        with patch.object(sys, "argv", ["ppm2png", str(ppm), str(png)]):
            ppm2png.main()
        return png

    def compare(self, a, b, *extra):
        out = io.StringIO()
        with patch.object(sys, "argv", ["pngcmp", str(a), str(b), *extra]), \
                contextlib.redirect_stdout(out):
            code = pngcmp.main()
        return code, out.getvalue()

    def test_round_trip_decodes_original_pixels(self):
        px = base_pixels()
        w, h, rows = pngcmp.decode(self.convert("a", px))
        self.assertEqual((w, h), (W, H))
        self.assertEqual(b"".join(rows), px)

    def test_valid_split_idat_stream_at_inclusive_budgets(self):
        data = make_png(split_idat=True)
        stream = io.BytesIO(data)
        inflater = zlib.decompressobj()
        filtered_size = (W * 3 + 1) * H
        remaining = filtered_size

        def require_bounded_read(size=-1):
            self.assertGreater(size, 0)
            self.assertLessEqual(size, 13)  # IHDR is the largest fixed-size read.
            return io.BytesIO.read(stream, size)

        test = self

        class CheckedInflater:
            def __getattr__(self, name):
                return getattr(inflater, name)

            def decompress(self, payload, max_length=0):
                nonlocal remaining
                test.assertGreater(max_length, 0)
                test.assertLessEqual(max_length, min(7, remaining + 1))
                raw = inflater.decompress(payload, max_length)
                remaining -= len(raw)
                return raw

        with (
            patch("builtins.open", return_value=stream),
            patch.object(stream, "read", side_effect=require_bounded_read),
            patch.object(pngcmp, "MAX_FILE_BYTES", len(data), create=True),
            patch.object(pngcmp, "MAX_FILTERED_BYTES", filtered_size, create=True),
            patch.object(pngcmp, "MAX_AXIS", max(W, H), create=True),
            patch.object(pngcmp, "_BLOCK_BYTES", 7, create=True),
            patch.object(pngcmp.zlib, "decompressobj", return_value=CheckedInflater()),
        ):
            w, h, rows = pngcmp.decode("synthetic.png")
        self.assertEqual((w, h, b"".join(rows)), (W, H, base_pixels()))
        self.assertEqual(remaining, 0)

    def test_valid_png_is_refused_beyond_reduced_file_and_geometry_limits(self):
        path = self.convert("limits", base_pixels())
        with patch.object(pngcmp, "MAX_FILE_BYTES", path.stat().st_size - 1, create=True):
            with self.assertRaisesRegex(SystemExit, "file byte limit"):
                pngcmp.decode(path)
        limits = {"MAX_FILTERED_BYTES": (W * 3 + 1) * H - 1, "MAX_AXIS": max(W, H) - 1}
        for field, limit in limits.items():
            with self.subTest(limit=field), patch.object(pngcmp, field, limit, create=True):
                with patch.object(pngcmp.zlib, "decompressobj") as inflater:
                    with self.assertRaisesRegex(SystemExit, "decoded byte limit|axis limit"):
                        pngcmp.decode(path)
                inflater.assert_not_called()

    def test_real_limits_accept_8k_rgb_and_refuse_one_over_before_inflating(self):
        def png(w, h, idat_chunks):
            return (b"\x89PNG\r\n\x1a\n"
                    + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
                    + b"".join(chunk(b"IDAT", c) for c in idat_chunks)
                    + chunk(b"IEND", b""))

        # 8192 x 4320 RGB, the largest picture the project compares, at the real limits.
        row = b"\x00" + bytes((x * 3 + c) & 0xFF for x in range(8192) for c in range(3))
        packer = zlib.compressobj(1)
        stream = b"".join(packer.compress(row) for _ in range(4320)) + packer.flush()
        path = self.dir / "8k.png"
        path.write_bytes(png(8192, 4320, [stream]))
        w, h, rows = pngcmp.decode(path)
        self.assertEqual((w, h, len(rows)), (8192, 4320, 4320))
        self.assertTrue(rows[0] == rows[-1] == row[1:])
        del rows

        # The geometry checks run on the header alone: one pixel or one row over is refused
        # before any zlib object exists, and the last accepted height reaches the stream.
        rows_at_limit = (128 * 1024 * 1024) // (1 + 8192 * 3)
        cases = {
            (8193, 1): "8193x1 exceeds the 8192-pixel axis limit",
            (1, 8193): "1x8193 exceeds the 8192-pixel axis limit",
            (8192, rows_at_limit + 1): "exceeds the decoded byte limit of 134217728 bytes",
            (8192, rows_at_limit): "incomplete PNG image data",
        }
        for (cw, ch), message in cases.items():
            with self.subTest(geometry=f"{cw}x{ch}"):
                path = self.dir / f"geometry-{cw}x{ch}.png"
                path.write_bytes(png(cw, ch, []))
                with patch.object(pngcmp.zlib, "decompressobj", wraps=zlib.decompressobj) as inflater:
                    with self.assertRaisesRegex(SystemExit, message):
                        pngcmp.decode(path)
                self.assertEqual(inflater.called, ch == rows_at_limit)

        # A stream that inflates past the declared image is refused by name with bounded
        # inflate calls (never materializing the 16 MiB payload), and data after the end
        # of the zlib stream is refused, not ignored.
        complete = zlib.compress(b"\x00" + bytes(3))
        cases = {
            "expands": ([zlib.compress(bytes(16 * 1024 * 1024), 9)], "exceeds the declared 1x1 RGB image"),
            "trailing": ([complete, zlib.compress(b"x")], "extra PNG image data after the IDAT stream"),
        }
        real_decompressobj = zlib.decompressobj

        def make_observed_inflater(calls):
            real = real_decompressobj()

            class ObservedInflater:
                def __getattr__(self, attr):
                    return getattr(real, attr)

                def decompress(self, payload, max_length=0):
                    raw = real.decompress(payload, max_length)
                    calls.append((max_length, len(raw)))
                    return raw

            return ObservedInflater()

        for name, (idat, message) in cases.items():
            with self.subTest(name):
                path = self.dir / f"{name}.png"
                path.write_bytes(png(1, 1, idat))
                inflate_calls = []

                with patch.object(pngcmp.zlib, "decompressobj",
                                  side_effect=lambda calls=inflate_calls: make_observed_inflater(calls)):
                    with self.assertRaisesRegex(SystemExit, message):
                        pngcmp.decode(path)
                if name == "expands":
                    self.assertTrue(inflate_calls, "expands must inflate through a bounded decompressobj")
                    self.assertTrue(all(0 < limit <= 5 for limit, _ in inflate_calls), inflate_calls)
                    self.assertLessEqual(sum(got for _, got in inflate_calls), 5)

    def test_trailing_data_after_iend_is_refused(self):
        path = self.dir / "after-iend.png"
        path.write_bytes(make_png() + b"\x00")
        with self.assertRaisesRegex(SystemExit, "extra PNG file data after IEND"):
            pngcmp.decode(path)

    def test_zlib_stream_without_eof_is_refused(self):
        # Cutting the Adler-32 trailer off a valid zlib stream delivers all declared scanline
        # bytes while leaving inflater.eof False.
        compressed = zlib.compress(b"\x00" + bytes(3))
        for cut in (4, 1):
            truncated = compressed[:-cut]
            probe = zlib.decompressobj()
            self.assertEqual(len(probe.decompress(truncated)), 4)
            self.assertFalse(probe.eof)
            with self.subTest(cut=cut):
                path = self.dir / f"no-eof-{cut}.png"
                path.write_bytes(
                    b"\x89PNG\r\n\x1a\n"
                    + chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 2, 0, 0, 0))
                    + chunk(b"IDAT", truncated)
                    + chunk(b"IEND", b"")
                )
                with self.assertRaisesRegex(SystemExit, "incomplete PNG image data"):
                    pngcmp.decode(path)

    def test_chunk_exceeding_remaining_file_budget_is_refused_before_reading_body(self):
        ihdr = chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 2, 0, 0, 0))
        remaining_after_chunk_hdr = pngcmp.MAX_FILE_BYTES - len(pngcmp.PNG_SIGNATURE) - len(ihdr) - 8
        for label, declared_len in (
            ("exceeds_total", pngcmp.MAX_FILE_BYTES),
            ("crc_pushes_over", remaining_after_chunk_hdr - 3),
        ):
            with self.subTest(case=label):
                data = (
                    pngcmp.PNG_SIGNATURE
                    + ihdr
                    + struct.pack(">I4s", declared_len, b"IDAT")
                    + b"A" * 16
                )
                stream = io.BytesIO(data)
                reads = []
                bytes_read = 0

                def tracked_read(size=-1, _stream=stream, _reads=reads):
                    nonlocal bytes_read
                    _reads.append(size)
                    chunk_bytes = io.BytesIO.read(_stream, size)
                    bytes_read += len(chunk_bytes)
                    return chunk_bytes

                with patch("builtins.open", return_value=stream), \
                        patch.object(stream, "read", side_effect=tracked_read):
                    with self.assertRaisesRegex(SystemExit, "file byte limit"):
                        pngcmp.decode("synthetic.png")
                # Signature (8), IHDR hdr (8), IHDR body (13), IHDR CRC (4), chunk hdr (8):
                # the oversized chunk body is never read.
                self.assertEqual(reads, [8, 8, 13, 4, 8])
                self.assertEqual(bytes_read, len(pngcmp.PNG_SIGNATURE) + len(ihdr) + 8)

    def test_a_truncated_or_foreign_ppm_is_refused_and_writes_no_png(self):
        px = base_pixels()
        cases = {
            "truncated": make_ppm(px[:-5]),
            "extra": make_ppm(px + b"\x00"),
            "p3": b"P3\n%d %d\n255\n" % (W, H) + px,
            "maxval": b"P6\n%d %d\n65535\n" % (W, H) + px,
        }
        for name, data in cases.items():
            with self.subTest(case=name):
                ppm = self.dir / (name + ".ppm")
                png = self.dir / (name + ".png")
                ppm.write_bytes(data)
                err = io.StringIO()
                with patch.object(sys, "argv", ["ppm2png", str(ppm), str(png)]), \
                        contextlib.redirect_stderr(err):
                    code = ppm2png.main()
                self.assertEqual(code, 1)
                self.assertIn("ppm2png:", err.getvalue())
                self.assertFalse(png.exists())

    def test_a_comment_in_the_ppm_header_still_converts(self):
        px = base_pixels()
        ppm = self.dir / "comment.ppm"
        png = self.dir / "comment.png"
        ppm.write_bytes(b"P6\n# a comment\n%d %d\n255\n" % (W, H) + px)
        with patch.object(sys, "argv", ["ppm2png", str(ppm), str(png)]):
            self.assertEqual(ppm2png.main(), 0)
        w, h, rows = pngcmp.decode(png)
        self.assertEqual(((w, h), b"".join(rows)), ((W, H), px))

    def test_identical_images_agree_fully(self):
        a = self.convert("a", base_pixels())
        b = self.convert("b", base_pixels())
        code, text = self.compare(a, b)
        self.assertEqual(code, 0)
        self.assertIn("pixels=12 identical=12 (100.00%)", text)
        self.assertIn("worst_channel_delta=0", text)

    def test_one_changed_pixel_is_reported(self):
        base = base_pixels()
        px = bytearray(base)
        px[0] = (base[0] + 50) & 0xFF
        a = self.convert("a", base)
        b = self.convert("b", bytes(px))
        _, text = self.compare(a, b)
        self.assertIn("identical=11 (91.67%)", text)
        self.assertIn("worst_channel_delta=%d" % abs(px[0] - base[0]), text)

    def test_tolerance_and_crop(self):
        base = base_pixels()
        px = bytearray(base)
        px[0] = base[0] + 2 if base[0] < 250 else base[0] - 2
        a = self.convert("a", base)
        b = self.convert("b", bytes(px))
        self.assertIn("identical=12", self.compare(a, b, "--tolerance", "2")[1])
        # The changed pixel is at x=0, outside this crop.
        self.assertIn("pixels=4 identical=4", self.compare(a, b, "--crop", "1,0,3,2")[1])

    def test_unsupported_pngs_are_rejected_loudly(self):
        cases = {
            "rgba": make_png(color=6),
            "depth16": make_png(depth=16),
            "interlaced": make_png(interlace=1),
            "filtered": make_png(filt=1),
            "not_png": b"GIF89a" + bytes(32),
        }
        for name, data in cases.items():
            with self.subTest(name):
                path = self.dir / (name + ".png")
                path.write_bytes(data)
                with self.assertRaises(SystemExit) as ctx:
                    pngcmp.decode(path)
                self.assertIn(str(path), str(ctx.exception))

    def test_image_data_that_does_not_match_the_header_is_rejected(self):
        def png(w, h, raw):
            return (b"\x89PNG\r\n\x1a\n"
                    + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
                    + chunk(b"IDAT", zlib.compress(raw))
                    + chunk(b"IEND", b""))
        cases = {
            "short": png(2, 1, b"\x00\x01\x02\x03"),
            "short_row": png(2, 2, b"\x00" + bytes(6) + b"\x00" + bytes(4)),
            "long": png(1, 1, b"\x00" + bytes(3) + b"\x00"),
            "empty": png(0, 0, b""),
        }
        for name, data in cases.items():
            with self.subTest(name):
                path = self.dir / (name + ".png")
                path.write_bytes(data)
                with self.assertRaises(SystemExit) as ctx:
                    pngcmp.decode(path)
                self.assertIn(str(path), str(ctx.exception))

    def test_size_mismatch_and_empty_crop_exit(self):
        a = self.convert("a", base_pixels())
        b = self.convert("b", bytes(2 * 2 * 3), 2, 2)
        with self.assertRaises(SystemExit) as ctx:
            self.compare(a, b)
        self.assertIn("size mismatch", str(ctx.exception))
        with self.assertRaises(SystemExit) as ctx:
            self.compare(a, a, "--crop", "2,2,2,2")
        self.assertIn("empty crop", str(ctx.exception))

    def write_png(self, name, w, h, idat, *, before_idat=(), after_idat=(), ihdr=None):
        ihdr = chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) if ihdr is None else ihdr
        path = self.dir / (name + ".png")
        path.write_bytes(pngcmp.PNG_SIGNATURE + ihdr + b"".join(before_idat)
                         + b"".join(chunk(b"IDAT", part) for part in idat)
                         + b"".join(after_idat) + chunk(b"IEND", b""))
        return path

    def test_png_refusals_name_the_file_and_the_reason(self):
        """A bad file must stop with a message naming why, never a raw traceback from struct or zlib."""
        ok = zlib.compress(b"\x00" + bytes(3))
        data = make_png()
        cases = {
            "truncated in the IHDR CRC": (data[:30], "truncated PNG chunk"),
            "truncated in the IDAT body": (data[:45], "truncated PNG chunk"),
            "first chunk is not IHDR": (
                pngcmp.PNG_SIGNATURE + chunk(b"IDAT", ok) + chunk(b"IEND", b""),
                "missing or invalid initial IHDR"),
            "13-byte first chunk that is not IHDR": (
                pngcmp.PNG_SIGNATURE + chunk(b"IDAT", struct.pack(">IIBBBBB", 1, 1, 8, 2, 0, 0, 0))
                + chunk(b"IEND", b""),
                "missing or invalid initial IHDR"),
            "IHDR of the wrong length": (
                pngcmp.PNG_SIGNATURE + chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 2, 0, 0, 0) + b"\x00"),
                "missing or invalid initial IHDR"),
            "zero width": (self.write_png("zw", 0, 1, [ok]).read_bytes(), "empty image"),
            "zero height": (self.write_png("zh", 1, 0, [ok]).read_bytes(), "empty image"),
            "second IHDR": (
                self.write_png("dup", 1, 1, [ok], before_idat=[chunk(
                    b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 2, 0, 0, 0))]).read_bytes(),
                "duplicate PNG IHDR"),
            "IEND with a body": (
                pngcmp.PNG_SIGNATURE + chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 2, 0, 0, 0))
                + chunk(b"IDAT", ok) + chunk(b"IEND", b"x"),
                "invalid PNG IEND"),
            "IDAT that is not zlib": (
                self.write_png("junk", 1, 1, [b"this is not a zlib stream"]).read_bytes(),
                "invalid PNG image data"),
            "filter byte on a later row": (
                self.write_png("f1", 1, 2, [zlib.compress(b"\x00" + bytes(3) + b"\x01" + bytes(3))]).read_bytes(),
                "row 1 uses filter 1"),
        }
        for name, (blob, message) in cases.items():
            with self.subTest(name):
                path = self.dir / "case.png"
                path.write_bytes(blob)
                with self.assertRaises(SystemExit) as ctx:
                    pngcmp.decode(path)
                self.assertIn(str(path), str(ctx.exception))
                self.assertRegex(str(ctx.exception), message)

    def test_the_last_valid_height_is_accepted(self):
        """A 1x8192 image sits exactly on the axis limit and must still decode."""
        rows = zlib.compress(b"\x00\x01\x02\x03" * 8192)
        w, h, decoded = pngcmp.decode(self.write_png("tall", 1, 8192, [rows]))
        self.assertEqual((w, h, len(decoded)), (1, 8192, 8192))

    def test_ancillary_chunks_are_skipped_not_inflated(self):
        """Text and other ancillary chunks sit around real captures; their bytes are not image data."""
        extra = [chunk(b"tEXt", b"Software\x00synthetic"), chunk(b"zTXt", b"k\x00\x00" + zlib.compress(b"v"))]
        path = self.write_png("ancillary", W, H, [zlib.compress(
            b"".join(b"\x00" + base_pixels()[y * W * 3:(y + 1) * W * 3] for y in range(H)))],
            before_idat=extra, after_idat=extra)
        w, h, rows = pngcmp.decode(path)
        self.assertEqual((w, h, b"".join(rows)), (W, H, base_pixels()))

    def test_decode_pixels_returns_pixels_and_reports_every_encoded_byte(self):
        """Callers hash the encoded bytes while decoding, so the observer must see all of them in order."""
        data = make_png(split_idat=True)
        seen = []
        body = io.BytesIO(data[len(pngcmp.PNG_SIGNATURE):])
        w, h, pixels = pngcmp.decode_pixels(body, "synthetic.png", seen.append)
        self.assertEqual((w, h, pixels), (W, H, base_pixels()))
        self.assertEqual(b"".join(seen), data[len(pngcmp.PNG_SIGNATURE):])
        w, h, pixels = pngcmp.decode_pixels(io.BytesIO(data[len(pngcmp.PNG_SIGNATURE):]), "synthetic.png")
        self.assertEqual(pixels, base_pixels())

    def test_default_tolerance_is_exact_and_is_echoed(self):
        """Without --tolerance a one-level difference is a difference; the summary states the tolerance used."""
        base = base_pixels()
        px = bytearray(base)
        px[2] = base[2] + 1 if base[2] < 255 else base[2] - 1  # blue channel only
        a = self.convert("a", base)
        b = self.convert("b", bytes(px))
        _, text = self.compare(a, b)
        self.assertIn("pixels=12 identical=11", text)
        self.assertIn("worst_channel_delta=1 tolerance=0", text)
        self.assertIn("worst_channel_delta=1 tolerance=3", self.compare(a, b, "--tolerance", "3")[1])

    def test_size_mismatch_in_either_axis_is_refused(self):
        a = self.convert("a", base_pixels())
        for name, (w, h) in {"narrower": (W - 1, H), "shorter": (W, H - 1)}.items():
            with self.subTest(name):
                b = self.convert(name, bytes(w * h * 3), w, h)
                with self.assertRaisesRegex(SystemExit, "size mismatch"):
                    self.compare(a, b)

    def test_crop_is_clamped_to_the_image(self):
        """A crop reaching outside the image compares the overlap, not wrapped or missing pixels."""
        a = self.convert("a", base_pixels())
        self.assertIn("region=(0,0)-(4,3) pixels=12", self.compare(a, a, "--crop", "-2,-2,100,100")[1])
        self.assertIn("region=(0,0)-(4,3) pixels=12", self.compare(a, a, "--crop", "-2,0,4,3")[1])
        self.assertIn("region=(0,0)-(4,3) pixels=12", self.compare(a, a, "--crop", "0,-2,4,3")[1])
        self.assertIn("region=(1,1)-(4,3) pixels=6", self.compare(a, a, "--crop", "1,1,100,3")[1])
        self.assertIn("region=(1,1)-(4,3) pixels=6", self.compare(a, a, "--crop", "1,1,4,100")[1])

    def test_a_crop_empty_in_one_axis_is_refused(self):
        a = self.convert("a", base_pixels())
        for crop in ("2,0,2,3", "0,2,4,2"):
            with self.subTest(crop=crop), self.assertRaisesRegex(SystemExit, "empty crop"):
                self.compare(a, a, "--crop", crop)

    def test_every_channel_counts_toward_the_delta(self):
        """A change in only the red, green or blue channel is a difference."""
        base = base_pixels()
        a = self.convert("a", base)
        for channel in range(3):
            px = bytearray(base)
            px[channel] = base[channel] + 9 if base[channel] < 200 else base[channel] - 9
            b = self.convert(f"c{channel}", bytes(px))
            with self.subTest(channel=channel):
                self.assertIn("identical=11", self.compare(a, b)[1])
                self.assertIn("worst_channel_delta=9", self.compare(a, b)[1])


if __name__ == "__main__":
    unittest.main()
