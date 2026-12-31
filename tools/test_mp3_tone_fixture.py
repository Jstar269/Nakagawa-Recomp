# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""The committed sceMp3 tone fixture header is exactly what its generator writes.

tests/fixtures/mp3_tone/mp3_tone.h feeds the sceMp3 HLE tests in tests/native/hle_thread_selftest.c.
It is generated, not hand-edited, and it must stay source-authored: frames built from the
MPEG-1 Layer III syntax by tests/fixtures/mp3_tone/generate.py, with no encoder output or recorded
audio in the repository. The joint stereo frames below are written the same way, when the tests run.
"""

from __future__ import annotations

import importlib.util
import math
import re
import shutil
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path
from typing import ClassVar

ROOT = Path(__file__).resolve().parents[1]
GENERATOR = ROOT / "tests" / "fixtures" / "mp3_tone" / "generate.py"
HEADER = ROOT / "tests" / "fixtures" / "mp3_tone" / "mp3_tone.h"
CC = shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")


def _load_generator():
    spec = importlib.util.spec_from_file_location("mp3_tone_generate", GENERATOR)
    module = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(module)
    return module


def _array(text: str, name: str) -> bytes:
    match = re.search(rf"{name}\[(\d+)\] = \{{(.*?)\}};", text, re.S)
    assert match is not None, name
    values = bytes(int(v, 16) for v in re.findall(r"0x([0-9a-f]{2})", match.group(2)))
    assert len(values) == int(match.group(1)), name
    return values


class Mp3ToneFixtureTests(unittest.TestCase):
    def setUp(self) -> None:
        self.gen = _load_generator()
        self.text = HEADER.read_text(encoding="utf-8")

    def test_header_is_fresh(self) -> None:
        self.assertEqual(self.text, self.gen.render(), "run python tests/fixtures/mp3_tone/generate.py")
        self.assertEqual(self.gen.main(["--check"]), 0)

    def test_frames_are_mpeg1_layer3_at_the_declared_size(self) -> None:
        for name, mode in (("k_mp3_tone_stereo_frame", 0x00), ("k_mp3_tone_mono_frame", 0xC0)):
            frame = _array(self.text, name)
            self.assertEqual(len(frame), self.gen.FRAME_BYTES)
            # Sync, MPEG-1, Layer III, no CRC; 32 kbps at 44.1 kHz, no padding; channel mode.
            self.assertEqual(frame[:4], bytes([0xFF, 0xFB, 0x10, mode]), name)
            # main_data_begin is 0: no frame leans on another's bit reservoir.
            self.assertEqual(frame[4] << 1 | frame[5] >> 7, 0, name)

    def test_count1_codes_place_one_line_per_channel(self) -> None:
        bits = self.gen.count1_line(26).bits
        # Six all-zero quadruples (table B code 1111), then 0010 coded as 1101, then a + sign.
        self.assertEqual(bits, [1, 1, 1, 1] * 6 + [1, 1, 0, 1] + [0])
        self.assertEqual(len(self.gen.count1_line(52).bits), 13 * 4 + 4 + 1)

    def test_id3_prefix_is_an_empty_tag(self) -> None:
        self.assertEqual(_array(self.text, "k_mp3_tone_id3_prefix"), b"ID3\x03" + bytes(6))


# Decodes one frame through the sceMp3 bridge (mp3_bridge.c and the vendored minimp3) after
# filling the stack below main with a byte pattern, once per pattern. It prints whether every
# decode gave the same PCM, and whether every decode left the same synthesis state
# (mp3dec_t.qmf_state, which the next frame of the stream starts from). Only uninitialized
# stack reads in the decoder could make either differ.
STACK_HARNESS_C = r"""#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mp3_bridge.h"
#include "minimp3/minimp3.h"

#if defined(__GNUC__)
#define NOINLINE __attribute__((noinline))
#else
#define NOINLINE
#endif

static NOINLINE void fill_stack(unsigned char value) {
    volatile unsigned char area[128 * 1024];
    for (size_t i = 0; i < sizeof(area); i++) area[i] = value;
}

static NOINLINE int decode_once(const unsigned char *frame, int len, short *pcm,
                                float *qmf_state) {
    Mp3Bridge *b = NULL;
    int consumed = 0, samples = 0;
    if (mp3_bridge_create(&b) != 0) return -1;
    int rc = mp3_bridge_decode(b, frame, len, pcm, &consumed, &samples, NULL);
    /* mp3_bridge.c's struct Mp3Bridge starts with the decoder's mp3dec_t. */
    memcpy(qmf_state, ((const mp3dec_t *)(const void *)b)->qmf_state,
           sizeof(((mp3dec_t *)0)->qmf_state));
    mp3_bridge_destroy(b);
    return rc == MP3_BRIDGE_OK ? samples : -1;
}

int main(int argc, char **argv) {
    static unsigned char frame[4096];
    static short pcm[3][MP3_BRIDGE_MAX_PCM_VALUES];
    static float qmf[3][15 * 2 * 32];
    static const unsigned char patterns[3] = {0x00u, 0x3cu, 0xa5u};
    if (argc < 2) return 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    int len = (int)fread(frame, 1, sizeof(frame), f);
    fclose(f);
    int samples[3];
    for (int p = 0; p < 3; p++) {
        memset(pcm[p], 0, sizeof(pcm[p]));
        fill_stack(patterns[p]);
        samples[p] = decode_once(frame, len, pcm[p], qmf[p]);
        if (samples[p] <= 0) { printf("decode failed: %d\n", samples[p]); return 3; }
    }
    long peak = 0;
    for (int i = 0; i < samples[0] * 2; i++) {
        long v = pcm[0][i] < 0 ? -(long)pcm[0][i] : pcm[0][i];
        if (v > peak) peak = v;
    }
    int pcm_same = 1, state_same = 1;
    for (int p = 1; p < 3; p++) {
        if (pcm_same && (samples[p] != samples[0] || memcmp(pcm[p], pcm[0], sizeof(pcm[0])) != 0)) {
            int at = 0;
            while (at < MP3_BRIDGE_MAX_PCM_VALUES && pcm[p][at] == pcm[0][at]) at++;
            printf("pcm differs with stack pattern 0x%02x at value %d\n", patterns[p], at);
            pcm_same = 0;
        }
        if (state_same && memcmp(qmf[p], qmf[0], sizeof(qmf[0])) != 0) {
            int at = 0;
            while (at < 15 * 2 * 32 && memcmp(&qmf[p][at], &qmf[0][at], sizeof(float)) == 0) at++;
            printf("qmf_state differs with stack pattern 0x%02x at float %d\n", patterns[p], at);
            state_same = 0;
        }
    }
    if (pcm_same) printf("pcm identical, peak %ld\n", peak);
    if (state_same) printf("qmf_state identical\n");
    return 0;
}
"""


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class Mp3PrivateBitsDecodeTests(unittest.TestCase):
    """The decoder's output and carried state never depend on what the host stack held.

    An MPEG-1 stereo frame's private bits land in granule 0's right-channel scfsi. minimp3
    then reuses that channel's scalefactors from scratch it never wrote in this frame
    (upstream lieff/minimp3 a01e51e zeroes it; src/rt/minimp3/PROVENANCE.md, LOCAL DELTA), so
    the right channel's PCM followed whatever the host stack held.

    Every frame's synthesis also copied workspace lanes it never wrote into qmf_state, the
    state the stream's next frame starts from (upstream 19ff674 zeroes the workspace).
    """

    tmp: ClassVar[Path]
    frame_path: ClassVar[Path]
    plain_path: ClassVar[Path]
    exe: ClassVar[Path]

    @classmethod
    def setUpClass(cls) -> None:
        assert CC is not None
        cls.tmp = Path(tempfile.mkdtemp(prefix="mp3stack_"))
        plain = _load_generator().frame(mono=False)
        frame = bytearray(plain)
        # The three private bits follow main_data_begin's nine: byte 5, mask 0x70.
        frame[5] |= 0x70
        cls.frame_path = cls.tmp / "private_bits.mp3"
        cls.frame_path.write_bytes(bytes(frame))
        cls.plain_path = cls.tmp / "plain.mp3"
        cls.plain_path.write_bytes(bytes(plain))
        source = cls.tmp / "mp3_stack_harness.c"
        source.write_text(STACK_HARNESS_C, encoding="utf-8")
        cls.exe = cls.tmp / "mp3_stack_harness.exe"
        result = subprocess.run(
            [CC, "-std=c11", "-O0", "-Wall", "-Wextra", f"-I{ROOT / 'src' / 'rt'}", "-o",
             str(cls.exe), str(source), str(ROOT / "src" / "rt" / "mp3_bridge.c"), "-lm"],
            capture_output=True, text=True,
        )
        if result.returncode != 0:
            raise AssertionError("mp3 stack harness did not compile:\n" + result.stderr)

    @classmethod
    def tearDownClass(cls) -> None:
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def _run(self, frame: Path) -> str:
        result: subprocess.CompletedProcess[str] = subprocess.run(
            [str(self.exe), str(frame)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result.stdout

    def test_private_bits_frame_decodes_the_same_whatever_the_stack_held(self) -> None:
        out = self._run(self.frame_path)
        match = re.search(r"pcm identical, peak (\d+)", out)
        if match is None:
            self.fail(f"no 'pcm identical' line in the harness output:\n{out}")
        # The frame carries the fixture's tones, so the comparison is over real audio.
        self.assertGreater(int(match.group(1)), 1000, out)

    def test_synthesis_state_after_a_frame_is_the_same_whatever_the_stack_held(self) -> None:
        for frame in (self.plain_path, self.frame_path):
            with self.subTest(frame=frame.name):
                out = self._run(frame)
                self.assertIn("qmf_state identical", out)
                self.assertIn("pcm identical", out)


#: Scalefactor bands of a long block at 44.1 kHz (ISO/IEC 11172-3, table B.8): each band's first line.
LONG_BANDS = (0, 4, 8, 12, 16, 20, 24, 30, 36, 44, 52, 62, 74, 90, 110, 134, 162, 196, 238, 288, 342, 418)
#: Huffman table 3 (table B.7): the code of a pair of line values, each 0 to 2, before their signs.
PAIR_CODES = {(0, 0): "11", (0, 1): "10", (0, 2): "000001", (1, 0): "001", (1, 1): "01", (1, 2): "00001",
              (2, 0): "00011", (2, 1): "00010", (2, 2): "000000"}
JOINT_FRAME_BYTES = 1152 * 320 * 125 // 44100
PLAIN, INTENSITY, MID_SIDE = 0, 1, 2


def band_lines(band: int) -> range:
    return range(LONG_BANDS[band], LONG_BANDS[band + 1])


def stereo_frame(left: list[int], right: list[int], *, mode: int | None = None, gain: int = 180,
                 left_scale: dict[int, int] | None = None, right_scale: dict[int, int] | None = None) -> bytes:
    """One 320 kbit/s MPEG-1 Layer III frame whose two granules both hold these spectral lines.

    ``mode`` None is a plain stereo frame; otherwise a joint stereo one with that mode extension
    (INTENSITY, MID_SIDE, both or neither), where ``left`` is the middle and ``right`` the side
    channel. Lines are -2 to 2, all coded as pairs. A scalefactor (0 to 7, bands 0 to 20) lowers its
    band by the square root of 2 per step; in the right channel above its last line that is not
    zero, intensity stereo reads it as a position instead.
    """
    gen = _load_generator()
    side, main = gen.BitWriter(), gen.BitWriter()
    side.put(0, 9 + 3 + 8)  # no bit reservoir, private bits, every scalefactor sent in each granule
    for _granule in range(2):
        for lines, scale in ((left, left_scale or {}), (right, right_scale or {})):
            start = len(main.bits)
            for band in range(21):
                main.put(scale.get(band, 0), 3)
            used = max((line + 1 for line, value in enumerate(lines) if value), default=0)
            pairs = (used + 1) // 2
            for at in range(0, 2 * pairs, 2):
                pair = (lines[at], lines[at + 1])
                main.bits.extend(int(bit) for bit in PAIR_CODES[abs(pair[0]), abs(pair[1])])
                main.bits.extend(int(value < 0) for value in pair if value)
            side.put(len(main.bits) - start, 12)
            side.put(pairs, 9)
            side.put(gain, 8)
            side.put(13, 4)  # three bits for each scalefactor
            side.put(0, 1)  # long blocks
            for _region in range(3):
                side.put(3, 5)
            side.put(0, 4 + 3 + 3)  # region sizes, no preemphasis, scale step, unused last region
    header = bytes([0xFF, 0xFB, 0xE0, 0x00 if mode is None else 0x40 | mode << 4])
    frame: bytes = header + side.tobytes(32) + main.tobytes(JOINT_FRAME_BYTES - 36)
    return frame


def joint_stereo_clip(count: int) -> tuple[list[bytes], list[int]]:
    """(frames, signs): ``count`` frames that go through the modes, and 2304 signs to sum them with."""
    state = 5736

    def pick(options: int) -> int:
        nonlocal state
        state ^= state << 13 & 0xFFFFFFFF
        state ^= state >> 17
        state ^= state << 5 & 0xFFFFFFFF
        return (state >> 8) % options

    frames = []
    for index in range(count):
        # The right (or side) channel ends lower, so intensity has bands to work on. In every other
        # round they include the last one, from line 418, which has no scalefactor and takes band
        # 20's position. (Decoders differ on it when the right channel's own lines reach band 20, and
        # the format does not say which is right, so no frame here does that.)
        left, right = ([(0, 0, 1, -1, 1, -1, 2, -2)[pick(8)] if line < used else 0 for line in range(576)]
                       for used in (500 if index // 5 % 2 else 260 + pick(80), 60 + pick(100)))
        frames.append(stereo_frame(
            left, right, mode=(MID_SIDE, INTENSITY, MID_SIDE | INTENSITY, PLAIN, None)[index % 5],
            left_scale={band: pick(8) for band in range(21)},
            right_scale={band: pick(8) for band in range(21)}))
    return frames, [1 if pick(2) else -1 for _ in range(2304)]


# Decodes a file of frames, one after the other, to interleaved 16-bit samples.
STREAM_HARNESS_C = r"""#include <stdio.h>
#include "mp3_bridge.h"

int main(int argc, char **argv) {
    static unsigned char in[1 << 16];
    static short pcm[MP3_BRIDGE_MAX_PCM_VALUES];
    if (argc != 3) return 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    int len = (int)fread(in, 1, sizeof(in), f), at = 0;
    fclose(f);
    Mp3Bridge *b = NULL;
    f = fopen(argv[2], "wb");
    if (!f || mp3_bridge_create(&b) != 0) return 2;
    while (at < len) {
        int consumed = 0, samples = 0;
        int rc = mp3_bridge_decode(b, in + at, len - at, pcm, &consumed, &samples, NULL);
        if (rc != MP3_BRIDGE_OK || consumed <= 0) { printf("stopped (%d) at byte %d\n", rc, at); return 3; }
        if (fwrite(pcm, 2 * sizeof(short), (size_t)samples, f) != (size_t)samples) return 2;
        at += consumed;
    }
    mp3_bridge_destroy(b);
    return fclose(f) == 0 ? 0 : 2;
}
"""


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class Mp3JointStereoTests(unittest.TestCase):
    """Joint stereo, middle/side and intensity, has a known answer (#5736)."""

    tmp: ClassVar[Path]
    exe: ClassVar[Path]

    @classmethod
    def setUpClass(cls) -> None:
        assert CC is not None
        cls.tmp = Path(tempfile.mkdtemp(prefix="mp3joint_"))
        cls.addClassCleanup(shutil.rmtree, cls.tmp, ignore_errors=True)
        source = cls.tmp / "mp3_stream_harness.c"
        source.write_text(STREAM_HARNESS_C, encoding="utf-8")
        cls.exe = cls.tmp / "mp3_stream_harness.exe"
        result = subprocess.run(
            [CC, "-std=c11", "-O2", "-Wall", "-Wextra", f"-I{ROOT / 'src' / 'rt'}", "-o",
             str(cls.exe), str(source), str(ROOT / "src" / "rt" / "mp3_bridge.c"), "-lm"],
            capture_output=True, text=True,
        )
        if result.returncode != 0:
            raise AssertionError("mp3 stream harness did not compile:\n" + result.stderr)

    def _decode(self, frames: list[bytes]) -> tuple[int, ...]:
        """The interleaved samples of these frames."""
        stream, pcm = self.tmp / "stream.mp3", self.tmp / "stream.pcm"
        stream.write_bytes(b"".join(frames))
        result = subprocess.run([str(self.exe), str(stream), str(pcm)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        data = pcm.read_bytes()
        self.assertEqual(len(data), len(frames) * 1152 * 4)
        return struct.unpack(f"<{len(data) // 2}h", data)

    def test_joint_stereo_is_the_same_sound_as_plain_stereo(self) -> None:
        """One sound written both ways: middle/side low bands, intensity high ones.

        The middle and side channels are L + R and L - R over the square root of 2, and a
        scalefactor step is that same root, so bands that are in the centre, all left or all right
        can be written exactly in plain stereo. So can intensity positions 0, 3 and 6: all right,
        half and half, and all left.
        """
        values = [(1, -2, 2, 1, -1, 2, -1)[line % 7] for line in range(576)]
        middle, side, left, right = ([0] * 576 for _ in range(4))
        positions: dict[int, int] = {}
        left_scale: dict[int, int] = {}
        right_scale: dict[int, int] = {}
        for band in range(21):
            if band < 14:
                place = "centre" if band < 6 else "left" if band < 11 else "right"
            else:
                positions[band], place = ((0, "right"), (3, "centre"), (6, "left"))[band % 3]
            # Plain stereo is written 2 gain steps (a root of 2) louder. A centre band is then two
            # scalefactor steps down in middle/side and three in intensity, a one-sided one 0 and 1.
            step = (2 if place == "centre" else 0) + (band in positions)
            left_scale[band] = right_scale[band] = step
            for line in band_lines(band):
                middle[line] = values[line]
                if place != "right":
                    left[line] = values[line]
                if place != "left":
                    right[line] = values[line]
                if band not in positions and place != "centre":
                    side[line] = values[line] if place == "left" else -values[line]
        joint = stereo_frame(middle, side, mode=MID_SIDE | INTENSITY, right_scale=positions)
        plain = stereo_frame(left, right, gain=182, left_scale=left_scale, right_scale=right_scale)
        got, want = self._decode([joint] * 4), self._decode([plain] * 4)
        self.assertGreater(max(want[0::2]), 3000)
        self.assertGreater(max(want[1::2]), 3000)
        self.assertLessEqual(max(abs(a - b) for a, b in zip(got, want, strict=True)), 2)

    def test_intensity_positions_share_the_level_as_the_format_says(self) -> None:
        """Position n puts tan(n * 15 degrees) times the right channel's level into the left one."""
        lines = [0] * 576
        lines[140] = 2
        for position in range(7):
            with self.subTest(position=position):
                frame = stereo_frame(lines, [0] * 576, mode=INTENSITY, gain=200,
                                     right_scale=dict.fromkeys(range(21), position))
                pcm = self._decode([frame] * 6)[2 * 1152 * 2:]  # past the first frames' fade-in
                left, right = (math.sqrt(sum(v * v for v in pcm[side::2]) / (len(pcm) // 2)) for side in (0, 1))
                share = math.tan(math.radians(15 * position)) if position < 6 else math.inf
                want_left = 1.0 if position == 6 else share / (1 + share)
                self.assertGreater(left + right, 1000)
                self.assertAlmostEqual(left / (left + right), want_left, delta=0.002)
                self.assertAlmostEqual(right / (left + right), 1 - want_left, delta=0.002)

    def test_joint_stereo_frames_match_a_second_decoder(self) -> None:
        """Any lines and scalefactors in every mode, against what FFmpeg 6.1.1 made of them.

        Each number is a frame's 2304 samples summed with the signs xorshift32 gives; FFmpeg's own
        mp3float decoder read the same stream (ffmpeg -cpuflags 0, rounded to 16 bits).
        """
        sums = [
            -21943, -84104, 64157, 10247, 30378, -121101, 57924, -29642, -62271, -5793, -130091, 134970,
            42692, -981, -16094, 25552, 27218, -7098, -37122, 182062, -90866, 43853, 120274, 113040, -20197,
        ]
        frames, signs = joint_stereo_clip(len(sums))
        pcm = self._decode(frames)
        off = []
        for index, want in enumerate(sums):
            samples = pcm[index * 2304:(index + 1) * 2304]
            self.assertGreater(max(samples), 1000)
            off.append(sum(v * s for v, s in zip(samples, signs, strict=True)) - want)
        self.assertLessEqual(max(map(abs, off)), 200, off)


if __name__ == "__main__":
    unittest.main()
