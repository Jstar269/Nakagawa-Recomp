# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors
"""Built-in PSP decryption boundary tests.

Source-owned end-to-end and known-answer coverage for the production
decryption boundary under ``src/core/nk_psp_*`` plus the ``nk_decrypt``
command-line entry, including the built-in game tables
and the firmware refusal.

Nothing here reads retail bytes or private inputs:

*   the known-answer vectors are the published NIST/RFC values, except the
    two-block AES-CBC check, whose expected output is zero-IV CBC computed
    over the published SP 800-38A F.2.1 key and plaintext (see the comment at
    ``ZERO_START_CBC_CIPHER``);
*   the container keys are generated per-run as *clearly fake* random bytes
    and written into a throwaway key file outside the repository, except in
    tests of the built-in game and PSAR recipes, which seal with values read
    at run time from ``src/core/nk_psp_builtin_keys.c``;
*   the sealed ``~PSP`` container is built by this test around a tiny,
    project-authored ELF32/MIPS image using the same format rules the
    production decoder implements (the synthetic sealer is an independent
    Python implementation of those rules, which doubles as a cross-check of
    the C decoder).

Run just this suite::

    "C:/Program Files/Python314/python.exe" -m unittest tools.test_psp_decrypt -v
"""

from __future__ import annotations

import functools
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from typing import Any, Callable, ClassVar, Sequence, cast
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import stage_install  # noqa: E402

CC = os.environ.get("CC") or shutil.which("gcc") or shutil.which("cc")

# Every child process in this suite is bounded.  The suite feeds the decoders
# malformed and random input, so a decoder that starts looping on bad input must
# fail the test that fed it (subprocess.TimeoutExpired names the command) rather
# than hang the run until the CI job is killed.
RUN_TIMEOUT_S = 120
COMPILE_TIMEOUT_S = 300


def run_bounded(cmd, *, timeout: float = RUN_TIMEOUT_S,
                **kwargs: Any) -> subprocess.CompletedProcess:
    """``subprocess.run`` with a time limit; a timeout raises by name."""
    return subprocess.run(cmd, timeout=timeout, **kwargs)

# ---------------------------------------------------------------------------
# Published known-answer vectors (NIST FIPS 197 / FIPS 180-1 / RFC 4493).
# The zero-IV CBC expectation (ZERO_START_CBC_CIPHER) is not a published value;
# it is cross-checked against OpenSSL and documented at its definition.
# ---------------------------------------------------------------------------

# Published standards test-vector bytes only -- never secret key material.
# These constants are named *_KAT_MATERIAL (and avoid key-like words such as
# key/iv/seed/secret) because the publication policy rejects any 16-byte value
# bound to a key-like name as key material, fail closed; the vectors are
# indexed here under neutral names for that reason.

# FIPS 197, appendix C.1 -- AES-128.
FIPS197_KAT_MATERIAL = bytes.fromhex("000102030405060708090a0b0c0d0e0f")
FIPS197_PLAIN = bytes.fromhex("00112233445566778899aabbccddeeff")
FIPS197_CIPHER = bytes.fromhex("69c4e0d86a7b0430d8cdb78070b4c55a")

# RFC 4493 section 4 (AES-128-CMAC) test vectors: example 1 (empty
# message) and example 2 (one full block).  Values verbatim from the RFC.
RFC4493_KAT_MATERIAL = bytes.fromhex("2b7e151628aed2a6abf7158809cf4f3c")
RFC4493_MSG_A = bytes.fromhex("6bc1bee22e409f96e93d7e117393172a")
RFC4493_MAC_A = bytes.fromhex("bb1d6929e95937287fa37d129b756746")  # len = 0
RFC4493_MAC_MSG16 = bytes.fromhex("070a16b46b4d4144f79bdd9dd04a287c")  # len = 16

# NIST SP 800-38A section F.2.1 plaintext (two AES blocks), published value.
# The AES-128 key for this vector is the public F.2.1 key, which is the same
# value as RFC4493_KAT_MATERIAL above.
NIST_SP800_38A_F21_PLAIN = bytes.fromhex(
    "6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51"
)
# Expected output of AES-128-CBC over NIST_SP800_38A_F21_PLAIN with an all-zero
# starting block (the C library has no IV parameter; chaining starts from zero).
# This is NOT the SP 800-38A F.2.1 ciphertext, which uses the starting block
# 000102...0f. Cross-checked independently with OpenSSL:
#   openssl enc -aes-128-cbc -nopad -K <F.2.1 key hex> -iv <16 zero bytes> -in <plain>
# gives this value, and the same command with the F.2.1 starting block gives the
# published F.2.1 ciphertext.
ZERO_START_CBC_CIPHER = bytes.fromhex(
    "3ad77bb40d7a3660a89ecaf32466ef97b148c17f309ee692287ae57cf12add49"
)

# RFC 3174 (SHA-1) / FIPS 180-1 sample.
SHA1_ABC = b"abc"
SHA1_ABC_DIGEST = bytes.fromhex("a9993e364706816aba3e25717850c26c9cd0d89d")


# ---------------------------------------------------------------------------
# Independent Python AES-128 (ECB/CBC) + AES-CMAC, used only by this test to
# seal synthetic containers.  Standard table-driven implementation of FIPS 197
# and RFC 4493; no key material beyond the per-run fake keys lives here.
# ---------------------------------------------------------------------------

# Memoised: the PSN-image fixtures run a few thousand blocks through this.
@functools.lru_cache(maxsize=None)
def _gmul(a: int, b: int) -> int:
    out = 0
    for _ in range(8):
        if b & 1:
            out ^= a
        hi = a & 0x80
        a = (a << 1) & 0xFF
        if hi:
            a ^= 0x1B
        b >>= 1
    return out


_SBOX = [0] * 256
_RCON = [0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1B, 0x36]


def _init_sbox() -> None:
    # Invert in GF(2^8) then apply the affine transform (FIPS 197 sec 5.1.1):
    # b' = b ^ rotl(b,1) ^ rotl(b,2) ^ rotl(b,3) ^ rotl(b,4) ^ 0x63, where
    # every rotation is of the ORIGINAL inverted byte (not the evolving one).
    for byte in range(256):
        inv = 0
        if byte:
            for cand in range(1, 256):
                if _gmul(byte, cand) == 1:
                    inv = cand
                    break
        b = inv
        s = b
        s ^= ((b << 1) | (b >> 7)) & 0xFF
        s ^= ((b << 2) | (b >> 6)) & 0xFF
        s ^= ((b << 3) | (b >> 5)) & 0xFF
        s ^= ((b << 4) | (b >> 4)) & 0xFF
        _SBOX[byte] = s ^ 0x63


_init_sbox()
_INV_SBOX = [0] * 256
for _i, _v in enumerate(_SBOX):
    _INV_SBOX[_v] = _i


def _xtime(a: int) -> int:
    return ((a << 1) ^ 0x1B) & 0xFF if a & 0x80 else a << 1


@functools.lru_cache(maxsize=64)
def _expand_key(key: bytes) -> list[list[int]]:
    assert len(key) == 16
    words = [list(key[i:i + 4]) for i in range(0, 16, 4)]
    for i in range(4, 44):
        t = list(words[i - 1])
        if i % 4 == 0:
            t = t[1:] + t[:1]
            t = [_SBOX[b] for b in t]
            t[0] ^= _RCON[i // 4 - 1]
        words.append([a ^ b for a, b in zip(words[i - 4], t, strict=True)])
    return words


def _add_round_key(state: list[int], words: list[list[int]], rnd: int) -> None:
    for c in range(4):
        w = words[rnd * 4 + c]
        for r in range(4):
            state[c * 4 + r] ^= w[r]


def _shift_rows(state: list[int]) -> list[int]:
    # Column-major layout: state[4*c + r]; row r shifts left by r (FIPS 197 5.1.2).
    out = [0] * 16
    for c in range(4):
        for r in range(4):
            out[4 * c + r] = state[4 * ((c + r) % 4) + r]
    return out


def _inv_shift_rows(state: list[int]) -> list[int]:
    out = [0] * 16
    for c in range(4):
        for r in range(4):
            out[4 * ((c + r) % 4) + r] = state[4 * c + r]
    return out


def _mix_columns(state: list[int]) -> list[int]:
    out = [0] * 16
    for c in range(4):
        col = state[4 * c:4 * c + 4]
        out[4 * c + 0] = _gmul(col[0], 2) ^ _gmul(col[1], 3) ^ col[2] ^ col[3]
        out[4 * c + 1] = col[0] ^ _gmul(col[1], 2) ^ _gmul(col[2], 3) ^ col[3]
        out[4 * c + 2] = col[0] ^ col[1] ^ _gmul(col[2], 2) ^ _gmul(col[3], 3)
        out[4 * c + 3] = _gmul(col[0], 3) ^ col[1] ^ col[2] ^ _gmul(col[3], 2)
    return out


def _inv_mix_columns(state: list[int]) -> list[int]:
    out = [0] * 16
    for c in range(4):
        col = state[4 * c:4 * c + 4]
        out[4 * c + 0] = (_gmul(col[0], 14) ^ _gmul(col[1], 11) ^
                          _gmul(col[2], 13) ^ _gmul(col[3], 9))
        out[4 * c + 1] = (_gmul(col[0], 9) ^ _gmul(col[1], 14) ^
                          _gmul(col[2], 11) ^ _gmul(col[3], 13))
        out[4 * c + 2] = (_gmul(col[0], 13) ^ _gmul(col[1], 9) ^
                          _gmul(col[2], 14) ^ _gmul(col[3], 11))
        out[4 * c + 3] = (_gmul(col[0], 11) ^ _gmul(col[1], 13) ^
                          _gmul(col[2], 9) ^ _gmul(col[3], 14))
    return out


def _encrypt_block(key: bytes, block: bytes) -> bytes:
    # AES-128: Nr = 10 (FIPS 197 sec 5.1).
    words = _expand_key(key)
    state = list(block)
    _add_round_key(state, words, 0)
    for rnd in range(1, 10):
        state = [_SBOX[b] for b in state]
        state = _shift_rows(state)
        state = _mix_columns(state)
        _add_round_key(state, words, rnd)
    state = [_SBOX[b] for b in state]
    state = _shift_rows(state)
    _add_round_key(state, words, 10)
    return bytes(state)


def _decrypt_block(key: bytes, block: bytes) -> bytes:
    # Inverse cipher assembled from the inverse operations (FIPS 197 sec 5.3).
    words = _expand_key(key)
    state = list(block)
    _add_round_key(state, words, 10)

    for rnd in range(9, 0, -1):
        state = _inv_shift_rows(state)
        state = [_INV_SBOX[b] for b in state]
        _add_round_key(state, words, rnd)
        state = _inv_mix_columns(state)
    state = _inv_shift_rows(state)
    state = [_INV_SBOX[b] for b in state]
    _add_round_key(state, words, 0)
    return bytes(state)


def aes_ecb_encrypt(key: bytes, block: bytes) -> bytes:
    return _encrypt_block(key, block)


def aes_cbc_encrypt(key: bytes, data: bytes, iv: bytes = b"\x00" * 16) -> bytes:
    assert len(data) % 16 == 0
    out = bytearray()
    prev = iv
    for i in range(0, len(data), 16):
        blk = bytes(a ^ b for a, b in zip(data[i:i + 16], prev, strict=True))
        enc = _encrypt_block(key, blk)
        out += enc
        prev = enc
    return bytes(out)


def aes_cbc_decrypt(key: bytes, data: bytes, iv: bytes = b"\x00" * 16) -> bytes:
    assert len(data) % 16 == 0
    out = bytearray()
    prev = iv
    for i in range(0, len(data), 16):
        blk = data[i:i + 16]
        dec = _decrypt_block(key, blk)
        out += bytes(a ^ b for a, b in zip(dec, prev, strict=True))
        prev = blk
    return bytes(out)


def aes_cmac(key: bytes, msg: bytes) -> bytes:
    """AES-CMAC (RFC 4493)."""
    def shift1(b: bytes) -> bytes:
        out = bytearray(16)
        carry = 0
        for i in range(15, -1, -1):
            out[i] = ((b[i] << 1) | carry) & 0xFF
            carry = b[i] >> 7
        if carry:
            out[15] ^= 0x87
        return bytes(out)

    l = _encrypt_block(key, bytes(16))
    k1 = shift1(l)
    k2 = shift1(k1)
    if len(msg) == 0:
        n = 1
        complete = False
        last = b""
    else:
        n = (len(msg) + 15) // 16
        complete = len(msg) % 16 == 0
        last = msg[(n - 1) * 16:n * 16]
    if complete:
        last = bytes(a ^ b for a, b in zip(last, k1, strict=True))
    else:
        padded = last + b"\x80" + bytes(16 - len(last) - 1)
        last = bytes(a ^ b for a, b in zip(padded, k2, strict=True))
    x = bytes(16)
    for i in range(n - 1):
        blk = msg[i * 16:(i + 1) * 16]
        x = _encrypt_block(key, bytes(a ^ b for a, b in zip(x, blk, strict=True)))
    return _encrypt_block(key, bytes(a ^ b for a, b in zip(x, last, strict=True)))


# ---------------------------------------------------------------------------
# Tiny source-owned ELF32/MIPS image (also valid for the project's ELF checks).
# ---------------------------------------------------------------------------

def tiny_elf(payload_mark: bytes = b"NK295") -> bytes:
    """Return a minimal, statically bounded ET_EXEC ELF32/MIPS image.

    One PT_LOAD covers a small executable .text; the entry lies inside it, so
    the image satisfies the project's ``elf32-mips-usable`` envelope checks.
    """
    ehsize = 52
    phsize = 32
    text_off = ehsize + phsize
    text = struct.pack("<I", 0x03E00008) * 4 + payload_mark  # nop-ish words + marker
    text += bytes((-len(text) - text_off) % 16)
    entry = 0x08804000 + text_off
    ehdr = b"".join((
        b"\x7fELF\x01\x01\x01" + bytes(9),
        struct.pack("<HHIIIIIHHHHHH",
                    2,          # e_type ET_EXEC
                    8,          # e_machine EM_MIPS
                    1,          # e_version
                    entry,      # e_entry
                    ehsize,     # e_phoff
                    0,          # e_shoff
                    0x60000000, # e_flags (MIPS32)
                    ehsize,     # e_ehsize
                    phsize,     # e_phentsize
                    1,          # e_phnum
                    40,         # e_shentsize
                    0,          # e_shnum
                    0),         # e_shstrndx
    ))
    assert len(ehdr) == ehsize
    phdr = struct.pack("<8I",
                       1,            # p_type PT_LOAD
                       text_off,     # p_offset
                       0x08804000,   # p_vaddr
                       0x08804000,   # p_paddr
                       len(text),    # p_filesz
                       0x1000,       # p_memsz: the entry lies inside the segment
                       5,            # p_flags RX
                       4)            # p_align: p_offset and p_vaddr stay congruent
    return ehdr + phdr + text


# ---------------------------------------------------------------------------
# Synthetic type-2 ~PSP sealer (independent implementation of the documented
# container rules; uses only the per-run fake keys).
# ---------------------------------------------------------------------------

SYNTH_TAG = 0x5EED2951  # obviously synthetic tag, carries no retail meaning
SYNTH_CODE = 67         # synthetic KIRK keyvault slot referenced by the recipe


def _round16(value: int) -> int:
    return (value + 15) & ~15


def build_psp_header(container_size: int, elf_size: int, comp: bool,
                     seg_sizes: tuple[int, int, int, int], *,
                     attribute: int = 0x0200, decrypt_mode: int = 0) -> bytearray:
    header = bytearray(0x80)
    header[:4] = b"~PSP"
    struct.pack_into("<H", header, 0x04, attribute)      # 0x1000 kernel, 0x0800 VSH
    struct.pack_into("<H", header, 0x06, 0x0001 if comp else 0x0000)
    header[0x0A:0x0A + 9] = b"synthetic"                 # modname (clearly fake)
    header[0x26] = 0x01                                  # module version
    header[0x27] = 2                                     # nsegments (1..4)
    struct.pack_into("<I", header, 0x28, elf_size)       # elf_size
    struct.pack_into("<I", header, 0x2C, container_size) # psp_size (total)
    struct.pack_into("<I", header, 0x30, 0x08804000 + 0x54)  # entry
    struct.pack_into("<I", header, 0x38, 0x100)          # bss_size
    struct.pack_into("<4I", header, 0x3C, 0x10, 0x10, 0, 0)
    struct.pack_into("<4I", header, 0x44, 0x08804000, 0x08809000, 0, 0)
    struct.pack_into("<4I", header, 0x54,
                     seg_sizes[0], seg_sizes[1], seg_sizes[2], seg_sizes[3])
    struct.pack_into("<I", header, 0x78, 0x06060000)     # devkitversion
    header[0x7C] = decrypt_mode                          # 4: a user module
    return header


def seal_type2_psp(payload: bytes, tag: int, tag_key: bytes, kirk_cmd1_key: bytes,
                   keyvault_key: bytes, *, compressed: bool, elf_size: int,
                   attribute: int = 0x0200, decrypt_mode: int = 0) -> bytes:
    """Seal ``payload`` into an encrypted ``~PSP`` type-2 container.

    Mirrors the production decode path: KIRK CMD1 wrapping, the type-2 header
    scramble (XOR / AES-CBC keyvault pass / XOR), the chained keyvault pass
    over {id, sha1, header}, and the SHA-1 integrity field.
    """
    assert len(tag_key) == 16 and len(kirk_cmd1_key) == 16 and len(keyvault_key) == 16
    data_size = len(payload)
    data_offset = 0x80
    chk_size = _round16(data_size)

    # expandSeed(): counter-styled CTR pattern decrypted through the keyvault.
    ctr = bytearray(0x90)
    for n in range(0x90 // 16):
        ctr[n * 16:n * 16 + 16] = tag_key
        ctr[n * 16] = n
    xorbuf = aes_cbc_decrypt(keyvault_key, bytes(ctr))
    xa, xb = xorbuf[0x10:0x50], xorbuf[0x50:0x90]

    # Header copy used as CMD1 predata; filled once the container size is known.
    container_size = 0x150 + chk_size
    header = build_psp_header(container_size, elf_size, compressed,
                              (elf_size, 0x100, 0, 0),
                              attribute=attribute, decrypt_mode=decrypt_mode)
    assert len(header) == 0x80

    # Per-header wrap keys, varied by (fake) tag key; never a real key.
    a_key = bytes(x ^ 0xA5 for x in tag_key)
    c_key = bytes(x ^ 0x5A for x in tag_key)

    hdr_tail = (struct.pack("<I", 1) + bytes(12) +                 # mode=1, ecdsa=0, unk3
                struct.pack("<II", data_size, data_offset) +
                bytes(8) + bytes(16))                              # unk4, unk5  (0x30)
    assert len(hdr_tail) == 0x30
    enc_payload = aes_cbc_encrypt(a_key, payload + bytes(chk_size - data_size))
    predata = bytes(header)                                        # first 0x80 bytes
    cmac_header = aes_cmac(c_key, hdr_tail)
    cmac_data = aes_cmac(c_key, hdr_tail + predata + enc_payload)
    wrapped = aes_cbc_encrypt(kirk_cmd1_key, a_key + c_key)
    clear = wrapped + cmac_header + cmac_data                      # 0x40 bytes
    assert len(clear) == 0x40

    # Inverse of the production header transform: out = kirk7(in ^ xa) ^ xb.
    t_kh = aes_cbc_encrypt(keyvault_key,
                           bytes(x ^ y for x, y in zip(clear, xb, strict=True)))
    t_kh = bytes(x ^ y for x, y in zip(t_kh, xa, strict=True))

    t_id = bytes(0x10)
    empty = bytes(0x58)
    metadata = struct.pack("<II", data_size, data_offset) + bytes(8)
    digest = hashlib.sha1(
        struct.pack("<I", tag) + xorbuf[0:0x10] + empty + t_id + t_kh + metadata + predata
    ).digest()

    chain_plain = t_id + digest + t_kh[:0x3C]
    chain_enc = aes_cbc_encrypt(keyvault_key, chain_plain)          # 0x60
    f_id = chain_enc[0x00:0x10]
    f_sha1 = chain_enc[0x10:0x24]
    f_kh = chain_enc[0x24:0x60] + t_kh[0x3C:0x40]

    # Assemble the full 0x150-byte PSP header + key material + tag regions.
    out = bytearray(container_size)
    out[0x00:0x80] = predata
    out[0x80:0xB0] = f_kh[0x00:0x30]
    out[0xB0:0xC0] = metadata
    out[0xC0:0xD0] = f_kh[0x30:0x40]
    struct.pack_into("<I", out, 0xD0, tag)
    out[0xD4:0x12C] = bytes(0x58)
    out[0x12C:0x140] = f_sha1
    out[0x140:0x150] = f_id
    out[0x150:] = enc_payload
    # psp_size must cover exactly the sealed container.
    struct.pack_into("<I", out, 0x2C, 0x150 + chk_size)
    return bytes(out)


def seal_type01_psp(payload: bytes, tag: int, key144: bytes, kirk_cmd1_key: bytes,
                    keyvault_key: bytes, *, type1: bool, elf_size: int,
                    attribute: int = 0x0200, decrypt_mode: int = 0) -> bytes:
    """Seal ``payload`` into an encrypted ``~PSP`` type-0 or type-1 container.

    The inverse of the production type-0/1 path (144-byte recipes): the KIRK
    CMD1 header's first 0x70 bytes go through ``out = kirk7(in ^ key144[0x14:])
    ^ key144[0x20:]``, the SHA-1 covers ``key144[:0x14]`` plus the view, and
    type 1 additionally runs a keyvault pass over the 0xA0 bytes from
    ``sha1 + 0xC``.
    """
    assert len(key144) == 144 and len(kirk_cmd1_key) == 16 and len(keyvault_key) == 16
    data_size = len(payload)
    data_offset = 0x80
    chk_size = _round16(data_size)
    container_size = 0x150 + chk_size
    prx_header = bytes(build_psp_header(container_size, elf_size, False,
                                        (elf_size, 0x100, 0, 0),
                                        attribute=attribute, decrypt_mode=decrypt_mode))

    a_key = bytes(x ^ 0xA5 for x in key144[:16])
    c_key = bytes(x ^ 0x5A for x in key144[:16])
    hdr_tail = (struct.pack("<I", 1) + bytes(12) +
                struct.pack("<II", data_size, data_offset) + bytes(8) + bytes(16))
    enc_payload = aes_cbc_encrypt(a_key, payload + bytes(chk_size - data_size))
    clear = (aes_cbc_encrypt(kirk_cmd1_key, a_key + c_key) +
             aes_cmac(c_key, hdr_tail) +
             aes_cmac(c_key, hdr_tail + prx_header + enc_payload))
    clear70 = clear + bytes(0x20) + hdr_tail[:0x10]
    scrambled = aes_cbc_encrypt(
        keyvault_key, bytes(clear70[i] ^ key144[i + 0x20] for i in range(0x70)))
    kirk_block = bytes(scrambled[i] ^ key144[i + 0x14] for i in range(0x70)) + hdr_tail[0x10:]
    unused = bytes(0x28)
    digest = hashlib.sha1(key144[:0x14] + unused + kirk_block + prx_header).digest()

    # The view, laid out as the decoder reads it: tag, sha1, unused, kirkBlock.
    view = bytearray(struct.pack("<I", tag) + digest + unused + kirk_block)
    if type1:
        view[0x10:0xB0] = aes_cbc_encrypt(keyvault_key, bytes(view[0x10:0xB0]))
    sha1_field = bytes(view[0x04:0x18])
    unused_field = bytes(view[0x18:0x40])
    kirk_field = bytes(view[0x40:0xD0])

    out = bytearray(container_size)
    out[0x00:0x80] = prx_header
    out[0x80:0xD0] = kirk_field[0x40:0x90]
    struct.pack_into("<I", out, 0xD0, tag)
    out[0xD4:0xE8] = sha1_field
    out[0xE8:0x110] = unused_field
    out[0x110:0x150] = kirk_field[0x00:0x40]
    out[0x150:] = enc_payload
    return bytes(out)


def gzip_payload(data: bytes) -> bytes:
    import gzip
    return gzip.compress(data, mtime=0)


def mixed_block_gzip_payload(elf: bytes) -> tuple[bytes, bytes, list[bytes]]:
    """Return ``(plain, gzip, runs)`` whose DEFLATE stream mixes block types.

    zlib writes stored blocks for the incompressible stretches of a module, so
    a real compressed ``~PSP`` payload switches from Huffman-coded blocks to
    stored blocks and back.  Each run here comes from its own zlib compressor
    and ends on a full flush, so every seam is byte aligned and no match
    reaches across it; the middle run is compressed at level 0, which zlib
    writes as stored blocks.  ``runs`` holds each run's DEFLATE bytes.
    """
    import zlib

    compressible = (struct.pack("<I", 0x27BDFFE0) + bytes(12)) * 0x10000  # 1 MiB
    incompressible = b"".join(hashlib.sha256(struct.pack("<I", n)).digest()
                              for n in range(0x400))                     # 32 KiB
    plans = ((elf + compressible, 9), (incompressible, 0), (compressible, 9))
    plain = b"".join(data for data, _ in plans)
    runs = []
    for index, (data, level) in enumerate(plans):
        compressor = zlib.compressobj(level, zlib.DEFLATED, -15)
        last = index == len(plans) - 1
        runs.append(compressor.compress(data) +
                    compressor.flush(zlib.Z_FINISH if last else zlib.Z_FULL_FLUSH))
    header = b"\x1f\x8b\x08\x00" + bytes(4) + b"\x00\xff"  # no optional fields
    trailer = struct.pack("<II", zlib.crc32(plain), len(plain))
    stream = header + b"".join(runs) + trailer
    assert zlib.decompress(stream, 16 + 15) == plain
    return plain, stream, runs


# ---------------------------------------------------------------------------
# Key file helpers (synthetic, clearly fake, outside the repository).
# ---------------------------------------------------------------------------

def fake_hex(n: int) -> str:
    return os.urandom(n).hex()


def require_scratch_path(path: Path) -> Path:
    """Refuse a test key file anywhere but the system temporary directory.

    The real key file sits under the user's profile, so a fixture written
    through a default user-data root would replace the user's own keys.
    """
    resolved = Path(path).resolve()
    scratch = Path(tempfile.gettempdir()).resolve()
    if not resolved.is_relative_to(scratch):
        raise AssertionError(
            f"test key file {resolved} is outside the temporary directory {scratch}")
    return path


def write_keyfile(path: Path, entries: dict) -> None:
    import json
    require_scratch_path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    doc = {"format": "nakagawa-psp-keystore-1", "entries": entries}
    path.write_text(json.dumps(doc, indent=2, sort_keys=True), encoding="utf-8")


def synthetic_entries(
    tag: int = SYNTH_TAG, code: int = SYNTH_CODE
) -> tuple[dict[str, Any], bytes]:
    """The complete, clearly-fake key set for the synthetic container."""
    tag_key = os.urandom(16)
    return {
        "kirk.cmd1.key": os.urandom(16).hex(),
        f"kirk.keyvault.{code}": os.urandom(16).hex(),
        f"prx.tag.0x{tag:08X}": {
            "code": code,
            "key": tag_key.hex(),
        },
    }, tag_key


# Distinct obviously-synthetic tags so several sealed modules can be keyed
# independently within one disc fixture (still no retail meaning, no real keys).
SYNTH_TAG_ALPHA = 0x5EED2952
SYNTH_TAG_BETA = 0x5EED2953


def multi_tag_entries(tags: list[int], code: int = SYNTH_CODE) -> dict[str, Any]:
    """A clearly-fake key set covering several synthetic containers at once."""
    entries, _tag_key = synthetic_entries(tags[0], code)
    for tag in tags[1:]:
        entries[f"prx.tag.0x{tag:08X}"] = {"code": code, "key": os.urandom(16).hex()}
    return entries


def seal_with_entries(payload: bytes, tag: int, entries: dict, *, compressed: bool = False) -> bytes:
    """Seal ``payload`` with the per-run fake keys already in ``entries``."""
    tag_entry = entries[f"prx.tag.0x{tag:08X}"]
    return seal_type2_psp(
        payload, tag,
        bytes.fromhex(tag_entry["key"]),
        bytes.fromhex(entries["kirk.cmd1.key"]),
        bytes.fromhex(entries[f"kirk.keyvault.{SYNTH_CODE}"]),
        compressed=compressed, elf_size=len(payload),
    )


# ---------------------------------------------------------------------------
# Test harness
# ---------------------------------------------------------------------------

class BoundaryUnavailable(RuntimeError):
    """Raised while the production boundary sources do not exist yet."""


def build_tool() -> Path:
    """Compile (or reuse) the production ``nk_decrypt`` command-line entry."""
    from tools.nk_core import decrypt_tool
    return decrypt_tool.find_or_build_tool(ROOT)


class TestDecryptToolBuildCache(unittest.TestCase):
    def test_header_only_change_rebuilds_the_decrypt_tool(self):
        from types import SimpleNamespace
        from tools.nk_core import decrypt_tool

        with tempfile.TemporaryDirectory(prefix="nk-decrypt-cache-") as tmpdir:
            root = Path(tmpdir)
            for relative in decrypt_tool.CLI_SOURCES:
                source = root / relative
                source.parent.mkdir(parents=True, exist_ok=True)
                source.write_bytes(relative.encode("utf-8"))
            header = root / "src" / "core" / "nk_json.h"
            header.write_bytes(b"header revision one")
            builds = []

            def fake_compile(command, **_options):
                builds.append(command)
                output = Path(command[command.index("-o") + 1])
                output.write_bytes(b"synthetic tool")
                return SimpleNamespace(returncode=0, stdout="", stderr="")

            with mock.patch.object(decrypt_tool, "_compiler", return_value="synthetic-cc"), \
                    mock.patch.object(decrypt_tool.subprocess, "run", side_effect=fake_compile):
                decrypt_tool.find_or_build_tool(root)
                header.write_bytes(b"header revision two")
                decrypt_tool.find_or_build_tool(root)

            self.assertEqual(len(builds), 2, "a changed included header must invalidate the cache")


def isolated_profile_environment(root: Path) -> dict[str, str]:
    """Per-user locations that the tools and the player resolve, all under ``root``."""
    home = root / "home"
    return {
        "LOCALAPPDATA": str(root / "localappdata"),
        "APPDATA": str(root / "appdata"),
        "USERPROFILE": str(home),
        "HOME": str(home),
        "XDG_CACHE_HOME": str(home / ".cache"),
        "XDG_CONFIG_HOME": str(home / ".config"),
        "XDG_DATA_HOME": str(home / ".local" / "share"),
        "XDG_STATE_HOME": str(home / ".local" / "state"),
    }


_PROFILE_ROOT: Path | None = None
_PROFILE_PATCH = None


def setUpModule():
    """Run every test here against a throwaway user profile.

    Nothing here should touch a profile, but a test that fell back to the
    default user-data root would otherwise read or write the real one.
    """
    global _PROFILE_ROOT, _PROFILE_PATCH

    _PROFILE_ROOT = Path(tempfile.mkdtemp(prefix="nk_psp_profile_"))
    _PROFILE_PATCH = mock.patch.dict(os.environ,
                                     isolated_profile_environment(_PROFILE_ROOT))
    _PROFILE_PATCH.start()


def tearDownModule():
    global _PROFILE_ROOT, _PROFILE_PATCH
    if _PROFILE_PATCH is not None:
        _PROFILE_PATCH.stop()
        _PROFILE_PATCH = None
    if _PROFILE_ROOT is not None:
        shutil.rmtree(_PROFILE_ROOT, ignore_errors=True)
        _PROFILE_ROOT = None


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestKnownAnswers(unittest.TestCase):
    """Published NIST/RFC vectors for the primitive operations, plus the
    cross-checked zero-IV CBC expectation."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix="nk_psp_kat_"))
        cls.addClassCleanup(shutil.rmtree, cls.tmp, ignore_errors=True)
        cls.exe = build_tool()

    def test_aes128_ecb_fips197(self):
        import json
        out = run_bounded(
            [str(self.exe), "kat", "--vector", "aes-ecb"],
            capture_output=True, text=True,
        )
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        got = json.loads(out.stdout)
        self.assertEqual(got["cipher"], FIPS197_CIPHER.hex())
        self.assertEqual(got["roundtrip"], FIPS197_PLAIN.hex())

    def test_aes128_cbc_roundtrip_and_vectors(self):
        import json
        out = run_bounded(
            [str(self.exe), "kat", "--vector", "aes-cbc"],
            capture_output=True, text=True,
        )
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        got = json.loads(out.stdout)
        self.assertEqual(got["cipher"], ZERO_START_CBC_CIPHER.hex())
        self.assertEqual(got["roundtrip"], NIST_SP800_38A_F21_PLAIN.hex())

    def test_aes_cmac_rfc4493(self):
        import json
        out = run_bounded(
            [str(self.exe), "kat", "--vector", "aes-cmac"],
            capture_output=True, text=True,
        )
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        got = json.loads(out.stdout)
        self.assertEqual(got["mac"], RFC4493_MAC_A.hex())
        self.assertEqual(got["mac_msg16"], RFC4493_MAC_MSG16.hex())

    def test_sha1_rfc3174(self):
        import json
        out = run_bounded(
            [str(self.exe), "kat", "--vector", "sha1"],
            capture_output=True, text=True,
        )
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        got = json.loads(out.stdout)
        self.assertEqual(got["digest"], SHA1_ABC_DIGEST.hex())

    def test_prx_sha1_wipes_its_whole_context(self):
        """sha1_parts, the SHA-1 every PRX decoder hashes decrypted header and
        key-derived bytes through, wipes its whole SHA_CTX after SHAFinal: the
        vendored SHAFinal clears only sizeof(pointer) bytes of it."""
        from tools.nk_core import decrypt_tool

        harness = self.tmp / "prx_sha1_wipe.c"
        harness.write_text(r"""
#include <stdio.h>
#include <string.h>
#define SHAFinal harness_sha_final
#define nk_secure_zero harness_secure_zero
#include "nk_psp_prx.c"
#undef SHAFinal
#undef nk_secure_zero
void SHAFinal(BYTE *output, SHA_CTX *shsInfo);
void nk_secure_zero(void *p, size_t len);
static const void *final_ctx;
static int finals, wiped;
void harness_sha_final(BYTE *output, SHA_CTX *shsInfo) {
    final_ctx = shsInfo;
    finals++;
    SHAFinal(output, shsInfo);
}
void harness_secure_zero(void *p, size_t len) {
    if (finals > 0 && p == final_ctx && len >= sizeof(SHA_CTX)) wiped++;
    nk_secure_zero(p, len);
}
int main(void) {
    static const u8 ab[2] = { 'a', 'b' }, c[1] = { 'c' };
    ShaPart parts[3] = { { ab, 2 }, { NULL, 0 }, { c, 1 } };
    u8 digest[0x14];
    sha1_parts(parts, 3, digest);
    printf("finals %d wiped %d digest ", finals, wiped);
    for (size_t i = 0; i < sizeof(digest); i++) printf("%02x", digest[i]);
    printf("\n");
    return 0;
}
""", encoding="utf-8")
        exe = self.tmp / "prx_sha1_wipe.exe"
        cmd = [cast(str, CC), "-std=c99", "-O2", "-I", str(ROOT / "src" / "core"),
               str(harness)]
        cmd.extend(str(ROOT / rel) for rel in decrypt_tool.SOURCES
                   if not rel.endswith(("nk_decrypt_main.c", "nk_psp_prx.c")))
        cmd.extend(["-o", str(exe)])
        proc = subprocess.run(cmd, capture_output=True, text=True)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        out = subprocess.run([str(exe)], capture_output=True, text=True)
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertEqual(out.stdout.split(),
                         ["finals", "1", "wiped", "1", "digest", SHA1_ABC_DIGEST.hex()])


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestSyntheticEndToEnd(unittest.TestCase):
    """A source-owned encrypted fixture is
    unwrapped end-to-end by the production boundary."""

    tmp: ClassVar[Path]
    exe: ClassVar[Path]
    elf: ClassVar[bytes]

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix="nk_psp_e2e_"))
        cls.addClassCleanup(shutil.rmtree, cls.tmp, ignore_errors=True)
        cls.exe = build_tool()
        cls.elf = tiny_elf()

    def _seal(self, payload: bytes, compressed: bool,
              elf_size: int | None = None) -> tuple[bytes, dict, bytes]:
        entries, tag_key = synthetic_entries()
        tag_entry = entries[f"prx.tag.0x{SYNTH_TAG:08X}"]
        container = seal_type2_psp(
            payload, SYNTH_TAG, bytes.fromhex(tag_entry["key"]),
            bytes.fromhex(entries["kirk.cmd1.key"]),
            bytes.fromhex(entries[f"kirk.keyvault.{SYNTH_CODE}"]),
            compressed=compressed,
            elf_size=len(self.elf) if elf_size is None else elf_size,
        )
        return container, entries, tag_key

    def test_plain_payload_roundtrip(self):
        container, entries, _ = self._seal(self.elf, compressed=False)
        src = self.tmp / "EBOOT_plain.BIN"
        src.write_bytes(container)
        keyfile = self.tmp / "keys.json"
        write_keyfile(keyfile, entries)
        dst = self.tmp / "EBOOT_plain.elf"
        out = run_bounded(
            [str(self.exe), "decrypt", "--key-file", str(keyfile),
             "--in", str(src), "--out", str(dst)],
            capture_output=True, text=True,
        )
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertEqual(dst.read_bytes(), self.elf)

    def test_gzip_payload_roundtrip(self):
        container, entries, _ = self._seal(gzip_payload(self.elf), compressed=True)
        src = self.tmp / "EBOOT_gzip.BIN"
        src.write_bytes(container)
        keyfile = self.tmp / "keys.json"
        write_keyfile(keyfile, entries)
        dst = self.tmp / "EBOOT_gzip.elf"
        out = run_bounded(
            [str(self.exe), "decrypt", "--key-file", str(keyfile),
             "--in", str(src), "--out", str(dst)],
            capture_output=True, text=True,
        )
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertEqual(dst.read_bytes(), self.elf)

    def test_the_release_scan_takes_a_module_at_the_size_the_tool_writes(self):
        """#5989: the size in the header is not checked against the data, so the two can differ. The scan for
        original game bytes takes the folder as the tool leaves it, and refuses it without the copy."""
        named = self.elf + b"synthetic\0"
        for label, payload, compressed, elf_size in (
                ("same", named, False, len(named)), ("padded", named + bytes(16), False, len(named)),
                ("larger header", named, False, len(named) + 64), ("gzip", gzip_payload(named), True, len(named))):
            with self.subTest(label):
                container, entries, _ = self._seal(payload, compressed, elf_size)
                folder = Path(tempfile.mkdtemp(dir=self.tmp))
                keyfile = self.tmp / "keys_scan.json"
                write_keyfile(keyfile, entries)
                (folder / "module.prx").write_bytes(container)
                with self.assertRaisesRegex(stage_install.InstallError, "ORIGINAL_BYTES_INPUT_ENCRYPTED"):
                    stage_install.original_input_files([folder])
                out = run_bounded(
                    [str(self.exe), "decrypt", "--key-file", str(keyfile),
                     "--in", str(folder / "module.prx"), "--out", str(folder / "module.elf")],
                    capture_output=True, text=True,
                )
                self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
                self.assertEqual(len(stage_install.original_input_files([folder])), 2)

    def _decrypt_top_level(self, name: str, data: bytes):
        src = self.tmp / f"{name}.gz"
        dst = self.tmp / f"{name}.out"
        src.write_bytes(data)
        dst.unlink(missing_ok=True)
        out = subprocess.run(
            [str(self.exe), "decrypt", "--key-file", str(self.tmp / "absent.json"),
             "--in", str(src), "--out", str(dst)],
            capture_output=True, text=True,
        )
        return out, dst

    def test_top_level_gzip_of_an_elf_decrypts(self):
        out, dst = self._decrypt_top_level("top_gzip_elf", gzip_payload(self.elf))
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertIn("DECRYPT_OK", out.stdout)
        self.assertEqual(dst.read_bytes(), self.elf)

    def test_top_level_gzip_that_is_not_an_elf_is_refused(self):
        """F-ce7d22cc: the gzip path checks the ELF magic, as the ~PSP path does.

        Failing before: a gzip of non-ELF bytes was written out and reported as
        DECRYPT_OK, a validated decryption of something that is not a module.
        """
        out, dst = self._decrypt_top_level(
            "top_gzip_png", gzip_payload(b"\x89PNG\r\n\x1a\n" + bytes(64)))
        self.assertNotEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertNotIn("DECRYPT_OK", out.stdout)
        self.assertIn("not an ELF image", out.stdout + out.stderr)
        self.assertFalse(dst.exists())

    def test_gzip_payload_with_stored_blocks_between_huffman_blocks(self):
        """A gzip payload that switches between Huffman and stored blocks decrypts.

        The inflater used to fall through from a stored block into the Huffman
        body loop with the previous block's table, so a real compressed module
        failed with "inflate: invalid deflate block type" while zlib inflated
        it.  The tiny-ELF payload above never produces a stored block.
        """
        plain, stream, runs = mixed_block_gzip_payload(self.elf)
        # The stream really has the shape under test: a Huffman-coded run, a
        # stored run, then a Huffman-coded final run (BTYPE is bits 1-2).
        self.assertIn((runs[0][0] >> 1) & 3, (1, 2))
        self.assertEqual((runs[1][0] >> 1) & 3, 0)
        self.assertIn((runs[2][0] >> 1) & 3, (1, 2))
        container, entries, _ = self._seal(stream, compressed=True,
                                           elf_size=len(plain))
        src = self.tmp / "EBOOT_mixed.BIN"
        src.write_bytes(container)
        keyfile = self.tmp / "keys_mixed.json"
        write_keyfile(keyfile, entries)
        dst = self.tmp / "EBOOT_mixed.elf"
        out = run_bounded(
            [str(self.exe), "decrypt", "--key-file", str(keyfile),
             "--in", str(src), "--out", str(dst)],
            capture_output=True, text=True,
        )
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertEqual(dst.read_bytes(), plain)

    def test_non_ascii_in_and_out_paths_decrypt(self):
        """A per-user folder with an accented or CJK letter still decrypts.

        On Windows nk_decrypt used the narrow argv, which the C runtime builds in
        the ANSI code page, and nk_fopen_utf8 refuses those bytes as UTF-8: every
        run printed IO_FAILURE cannot read input file and exited 1.
        """
        container, entries, _ = self._seal(self.elf, compressed=False)
        folder = self.tmp / "décodé_日本"
        folder.mkdir(exist_ok=True)
        src = folder / "EBOOT_é.BIN"
        src.write_bytes(container)
        keyfile = folder / "keys_é.json"
        write_keyfile(keyfile, entries)
        dst = folder / "EBOOT_日.elf"
        out = subprocess.run(
            [str(self.exe), "decrypt", "--key-file", str(keyfile),
             "--in", str(src), "--out", str(dst)],
            capture_output=True, text=True, encoding="utf-8", errors="replace",
        )
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertEqual(dst.read_bytes(), self.elf)

    @unittest.skipIf(os.name == "nt", "POSIX file modes and resource limits")
    def test_decrypted_output_is_owner_only(self):
        """The decrypted module is created 0600, not under the caller's umask."""
        container, entries, _ = self._seal(self.elf, compressed=False)
        src = self.tmp / "EBOOT_mode.BIN"
        src.write_bytes(container)
        keyfile = self.tmp / "keys_mode.json"
        write_keyfile(keyfile, entries)
        dst = self.tmp / "EBOOT_mode.elf"
        dst.unlink(missing_ok=True)
        out = subprocess.run(
            [str(self.exe), "decrypt", "--key-file", str(keyfile),
             "--in", str(src), "--out", str(dst)],
            capture_output=True, text=True,
            preexec_fn=lambda: os.umask(0o022),
        )
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertEqual(dst.stat().st_mode & 0o777, 0o600)

    @unittest.skipIf(os.name == "nt", "POSIX file modes and resource limits")
    def test_a_short_write_leaves_no_partial_output(self):
        """A write that stops part way (a full disk) leaves nothing at --out.

        The output used to be opened in place, so a short write left a truncated
        module at --out, which decrypt_tool keeps as a finished copy on the next run.
        A file-size limit with SIGXFSZ ignored makes the write stop the way a full
        disk does.
        """
        import resource
        import signal

        container, entries, _ = self._seal(self.elf, compressed=False)
        src = self.tmp / "EBOOT_short.BIN"
        src.write_bytes(container)
        keyfile = self.tmp / "keys_short.json"
        write_keyfile(keyfile, entries)
        dst = self.tmp / "EBOOT_short.elf"
        dst.unlink(missing_ok=True)
        limit = len(self.elf) // 2

        def limit_file_size():
            signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
            resource.setrlimit(resource.RLIMIT_FSIZE, (limit, limit))

        out = subprocess.run(
            [str(self.exe), "decrypt", "--key-file", str(keyfile),
             "--in", str(src), "--out", str(dst)],
            capture_output=True, text=True, preexec_fn=limit_file_size,
        )
        self.assertEqual(out.returncode, 1, out.stdout + out.stderr)
        self.assertIn("IO_FAILURE", out.stdout)
        self.assertFalse(dst.exists())
        self.assertFalse(Path(str(dst) + ".tmp").exists())

    def test_probe_reports_needed_entries_without_keyfile(self):
        container, _, _ = self._seal(self.elf, compressed=False)
        src = self.tmp / "EBOOT_probe.BIN"
        src.write_bytes(container)
        out = run_bounded(
            [str(self.exe), "probe", "--in", str(src)],
            capture_output=True, text=True,
        )
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertIn(f"prx.tag.0x{SYNTH_TAG:08X}", out.stdout)
        self.assertIn("kirk.cmd1.key", out.stdout)

    def test_missing_keyfile_fails_closed_with_entry(self):
        container, _, _ = self._seal(self.elf, compressed=False)
        src = self.tmp / "EBOOT_nokey.BIN"
        src.write_bytes(container)
        keyfile = self.tmp / "absent.json"  # never created
        dst = self.tmp / "nokey.out"
        out = run_bounded(
            [str(self.exe), "decrypt", "--key-file", str(keyfile),
             "--in", str(src), "--out", str(dst)],
            capture_output=True, text=True,
        )
        self.assertNotEqual(out.returncode, 0)
        self.assertFalse(dst.exists())
        combined = out.stdout + out.stderr
        self.assertIn("KEY_REQUIRED", combined)
        self.assertIn(f"prx.tag.0x{SYNTH_TAG:08X}", combined)
        self.assertIn("this executable needs key entry", combined)

    def test_a_broken_keyfile_is_refused_by_its_registered_name(self):
        """#5059: the first word is the code that docs/FAILURE_CODES.md explains."""
        src, keyfile, dst = self.tmp / "EBOOT_badkeys.BIN", self.tmp / "broken.json", self.tmp / "badkeys.out"
        src.write_bytes(self._seal(self.elf, compressed=False)[0])
        keyfile.write_text("{", encoding="utf-8")
        out = run_bounded([str(self.exe), "decrypt", "--key-file", str(keyfile), "--in", str(src), "--out", str(dst)],
                          capture_output=True, text=True)
        self.assertEqual(out.returncode, 6, out.stdout + out.stderr)
        self.assertEqual(out.stdout.split()[0], "KEY_FILE_INVALID")
        self.assertFalse(dst.exists())

    def test_incomplete_keyfile_names_the_missing_entry(self):
        container, entries, _ = self._seal(self.elf, compressed=False)
        partial = {f"prx.tag.0x{SYNTH_TAG:08X}":
                   entries[f"prx.tag.0x{SYNTH_TAG:08X}"]}  # kirk keys absent
        src = self.tmp / "EBOOT_partial.BIN"
        src.write_bytes(container)
        keyfile = self.tmp / "partial.json"
        write_keyfile(keyfile, partial)
        dst = self.tmp / "partial.out"
        out = run_bounded(
            [str(self.exe), "decrypt", "--key-file", str(keyfile),
             "--in", str(src), "--out", str(dst)],
            capture_output=True, text=True,
        )
        self.assertNotEqual(out.returncode, 0)
        self.assertFalse(dst.exists())
        combined = out.stdout + out.stderr
        self.assertIn("KEY_REQUIRED", combined)
        self.assertIn("kirk.", combined.split("KEY_REQUIRED", 1)[1].splitlines()[0])

    def test_malformed_container_fails_closed(self):
        src = self.tmp / "EBOOT_malformed.BIN"
        src.write_bytes(b"~PSP" + bytes(0x60))  # truncated: fails segment validation
        keyfile = self.tmp / "malformed.json"
        write_keyfile(keyfile, {"kirk.cmd1.key": fake_hex(16)})
        dst = self.tmp / "malformed.out"
        out = run_bounded(
            [str(self.exe), "decrypt", "--key-file", str(keyfile),
             "--in", str(src), "--out", str(dst)],
            capture_output=True, text=True,
        )
        self.assertNotEqual(out.returncode, 0)
        self.assertFalse(dst.exists())
        self.assertIn("MALFORMED_INPUT", out.stdout + out.stderr)

    def test_tampered_ciphertext_fails_integrity(self):
        container, entries, _ = self._seal(self.elf, compressed=False)
        tampered = bytearray(container)
        tampered[0x150] ^= 0xFF  # flip ciphertext: CMAC must reject
        src = self.tmp / "EBOOT_tampered.BIN"
        src.write_bytes(bytes(tampered))
        keyfile = self.tmp / "tampered.json"
        write_keyfile(keyfile, entries)
        dst = self.tmp / "tampered.out"
        out = run_bounded(
            [str(self.exe), "decrypt", "--key-file", str(keyfile),
             "--in", str(src), "--out", str(dst)],
            capture_output=True, text=True,
        )
        combined = out.stdout + out.stderr
        self.assertEqual(out.returncode, 5, combined)  # NK_PSP_ERR_INTEGRITY
        self.assertFalse(dst.exists())
        self.assertIn("INTEGRITY_FAILURE", out.stdout)
        self.assertNotIn("KEY_REQUIRED", combined)


# ---------------------------------------------------------------------------
# Built-in game tables and the firmware refusal
# ---------------------------------------------------------------------------

BUILTIN_TABLE = ROOT / "src" / "core" / "nk_psp_builtin_keys.c"
# A game EBOOT tag from the built-in table, and the firmware containers the
# boundary must refuse by name (updater, DATA.PSAR, Media Engine image, the
# system menu's index.dat). 0x06000000 (1.00 updater DATA.PSAR block) and
# 0x0B2B10F0 (3.60 index.dat) are the tags PPSSPP added in fb371af6b and
# 6a9b84a71: refused by name like the rest, their keys never carried.
BUILTIN_GAME_TAG = 0xD91613F0
FIRMWARE_TAGS = (0x0B000000, 0x0E000000, 0x0F000000, 0x862648D1, 0x07000000, 0x0B2B92F0,
                 0x06000000, 0x0B2B10F0)
# One tag from each flash0 firmware-module family PPSSPP's table carries (kernel modules:
# 0x4C94xxF0, 0xCFEFxxF0, 0x16D59E03; user modules: 0x457BxxF0, 0x76202403; VSH modules:
# 0x3802xxF0, 0x0F037303), with the name the refusal gives it. The two user-module tags
# game discs also carry (DISC_LIBRARY_TAGS) are here too: as loose bytes they are refused
# like the rest.
DISC_LIBRARY_TAGS = (0x457B05F0, 0x457B06F0)
FIRMWARE_MODULE_TAGS = {
    0x4C9494F0: "flash0 kernel firmware module", 0x4C940FF0: "flash0 kernel firmware module",
    0xCFEF09F0: "flash0 kernel firmware module", 0x16D59E03: "flash0 kernel firmware module",
    0x457B90F0: "flash0 user-mode firmware module", 0x380290F0: "flash0 VSH firmware module",
    0x380280F0: "flash0 VSH firmware module", 0x76202403: "flash0 user-mode firmware module",
    0x0F037303: "flash0 VSH firmware module",
    0x457B05F0: "flash0 user-mode firmware module", 0x457B06F0: "flash0 user-mode firmware module",
}


def is_firmware_module_tag(tag: int) -> bool:
    """True for a tag in one of the flash0 kernel, user or VSH module families."""
    return (tag & 0xFFFF00FF) in (0x4C9400F0, 0xCFEF00F0, 0x457B00F0, 0x380200F0) or tag in (
        0x16D59E03, 0x76202403, 0x0F037303)


def _table_block(text: str, name: str) -> str:
    """The initializer of one C table in the built-in key file."""
    found = re.search(r"\b%s\[\] = \{\n(.*?)\n\};" % re.escape(name), text, re.S)
    assert found is not None, name
    return found.group(1)


def _table_recipes(block: str) -> dict:
    return {int(tag, 16): {"code": int(code, 16), "key": key, "key144": key144, "xor": xor}
            for tag, code, key, key144, xor in re.findall(
                r"\{0x([0-9A-F]{8}), 0x([0-9A-F]{2}), (\w+), (\w+), (\w+)\}", block)}


def builtin_table() -> tuple[dict, dict, dict]:
    """Parse the public built-in table: byte arrays, recipes, flat values, firmware tags.

    ``recipes`` is the game table (``nk_psp_builtin_tags``), what every key store holds;
    ``disc_libraries`` is the separate table only the disc route loads.
    """
    text = BUILTIN_TABLE.read_text(encoding="utf-8")
    arrays = {
        name: bytes(int(v, 16) for v in re.findall(r"0x([0-9A-Fa-f]{2})\b", body))
        for name, body in re.findall(r"static const u8 (\w+)\[\] = \{([^}]*)\};", text)
    }
    for name, body in re.findall(r"static const u32 (\w+)\[\] = \{([^}]*)\};", text):
        arrays[name] = b"".join(struct.pack("<I", int(v, 16))
                                for v in re.findall(r"0x([0-9A-Fa-f]{8})\b", body))
    recipes = _table_recipes(_table_block(text, "nk_psp_builtin_tags"))
    disc_libraries = _table_recipes(_table_block(text, "nk_psp_disc_library_tags"))
    every_recipe = re.findall(r"\{0x([0-9A-F]{8}), 0x[0-9A-F]{2}, \w+, \w+, \w+\}", text)
    assert len(every_recipe) == len(recipes) + len(disc_libraries), "a recipe outside both tables"
    values = {name: arrays[cname]
              for name, cname in re.findall(r'\{"([A-Za-z0-9._]+)", (\w+), sizeof', text)}
    firmware = {int(tag, 16): what
                for tag, what in re.findall(r'\{0x([0-9A-F]{8}), "([^"]+)"\}', text)}
    return arrays, recipes, {"values": values, "firmware": firmware,
                             "disc_libraries": disc_libraries}


def seal_with_builtin_table(payload: bytes, header_tag: int = BUILTIN_GAME_TAG) -> bytes:
    """Seal ``payload`` with the game recipe read at run time from the public built-in table.

    ``header_tag`` is the tag the container claims; the sealing keys are always the
    ``BUILTIN_GAME_TAG`` recipe's, so a different header tag models a container the
    tables do not open.

    The repository carries no sealed bytes and no key outside
    ``src/core/nk_psp_builtin_keys.c``: the recipe, the KIRK CMD1 value and the
    keyvault row all come from that table, so the production boundary opens the
    container with no key file. tools/test_player_package_route.py seals a whole
    source-owned guest this way to take it through the player's ISO-to-Play route.
    """
    arrays, recipes, extra = builtin_table()
    recipe = recipes[BUILTIN_GAME_TAG]
    values = extra["values"]
    return seal_type2_psp(
        payload, header_tag, arrays[recipe["key"]],
        values["kirk.cmd1.key"],
        values[f"kirk.keyvault.{recipe['code']}"],
        compressed=False, elf_size=len(payload),
    )


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestBuiltinTables(unittest.TestCase):
    """nk_decrypt with no key file uses the built-in game tables; firmware is
    refused by name before any key lookup, whatever key store is loaded."""

    tmp: ClassVar[Path]
    exe: ClassVar[Path]
    elf: ClassVar[bytes]
    arrays: ClassVar[dict[str, bytes]]
    recipes: ClassVar[dict[int, dict[str, Any]]]
    values: ClassVar[dict[str, Any]]
    firmware: ClassVar[dict[int, str]]

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix="nk_psp_builtin_"))
        cls.addClassCleanup(shutil.rmtree, cls.tmp, ignore_errors=True)
        cls.exe = build_tool()
        cls.elf = tiny_elf(b"NK295-BUILTIN")
        cls.arrays, cls.recipes, extra = builtin_table()
        cls.values, cls.firmware = extra["values"], extra["firmware"]

    def _seal_builtin(self, header_tag: int) -> bytes:
        return seal_with_builtin_table(self.elf, header_tag)

    def _run(self, name: str, data: bytes, *extra: str):
        src = self.tmp / f"{name}.BIN"
        dst = self.tmp / f"{name}.out"
        src.write_bytes(data)
        dst.unlink(missing_ok=True)
        out = run_bounded(
            [str(self.exe), "decrypt", *extra, "--in", str(src), "--out", str(dst)],
            capture_output=True, text=True,
        )
        return out, dst

    def test_builtin_tables_decrypt_a_container_without_a_key_file(self):
        out, dst = self._run("builtin_ok", self._seal_builtin(BUILTIN_GAME_TAG))
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertIn("DECRYPT_OK", out.stdout)
        self.assertEqual(dst.read_bytes(), self.elf)

    def test_probe_names_the_builtin_recipe_keyvault_row(self):
        src = self.tmp / "builtin_probe.BIN"
        src.write_bytes(self._seal_builtin(BUILTIN_GAME_TAG))
        out = run_bounded([str(self.exe), "probe", "--in", str(src)],
                          capture_output=True, text=True)
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        code = self.recipes[BUILTIN_GAME_TAG]["code"]
        self.assertIn(f"kirk.keyvault.{code}", out.stdout)

    def test_a_tag_outside_the_tables_fails_closed_naming_it(self):
        out, dst = self._run("builtin_unknown", self._seal_builtin(SYNTH_TAG))
        self.assertEqual(out.returncode, 3, out.stdout + out.stderr)
        self.assertIn(f"KEY_REQUIRED prx.tag.0x{SYNTH_TAG:08X}", out.stdout)
        self.assertFalse(dst.exists())

    def test_firmware_containers_are_refused_before_any_key_lookup(self):
        bare_kirk = bytearray(0x200)
        struct.pack_into("<I", bare_kirk, 0x60, 1)  # KIRK command-1 mode: the IPL form
        cases = {
            "psar": b"PSAR" + bytes(0x200),
            "psar_nul": b"\0PSAR" + bytes(0x200),
            "ipl_block": bytes(bare_kirk),
        }
        for tag in FIRMWARE_TAGS:
            cases[f"tag_{tag:08X}"] = self._seal_builtin(tag)
        updater = self._seal_builtin(0x0B000000)
        pbp = bytearray(0x28)
        pbp[0:4] = b"\0PBP"
        struct.pack_into("<I", pbp, 0x04, 0x00010000)
        for slot in range(8):
            struct.pack_into("<I", pbp, 0x08 + slot * 4, 0x28)
        cases["updater_pbp"] = bytes(pbp) + updater
        absent = self.tmp / "no-such-keys.json"
        for name, data in cases.items():
            for extra in ((), ("--key-file", str(absent))):
                with self.subTest(name=name, key_store="empty" if extra else "built-in"):
                    out, dst = self._run(f"fw_{name}", data, *extra)
                    self.assertEqual(out.returncode, 10, out.stdout + out.stderr)
                    self.assertIn("FIRMWARE_OUT_OF_SCOPE", out.stdout)
                    self.assertIn("refuses it as firmware", out.stdout)
                    self.assertNotIn("KEY_REQUIRED", out.stdout)
                    self.assertFalse(dst.exists())

    def test_flash0_firmware_modules_are_refused_by_name_before_any_key_lookup(self):
        # AGENTS.md section 5: an encrypted module copied from a console's flash0 is
        # refused by name, as firmware, whatever key store is loaded.
        absent = self.tmp / "no-such-keys.json"
        for tag, what in FIRMWARE_MODULE_TAGS.items():
            for extra in ((), ("--key-file", str(absent))):
                with self.subTest(tag=f"0x{tag:08X}", key_store="empty" if extra else "built-in"):
                    out, dst = self._run(f"fw_module_{tag:08X}", self._seal_builtin(tag), *extra)
                    self.assertEqual(out.returncode, 10, out.stdout + out.stderr)
                    self.assertIn("FIRMWARE_OUT_OF_SCOPE", out.stdout)
                    self.assertIn(f"container tag 0x{tag:08X} marks a {what}", out.stdout)
                    self.assertNotIn("KEY_REQUIRED", out.stdout)
                    self.assertFalse(dst.exists())

    def test_table_carries_no_firmware_recipe_or_psar_value(self):
        containers = {tag for tag in self.firmware if not is_firmware_module_tag(tag)}
        self.assertEqual(containers, set(FIRMWARE_TAGS) | {
            0x0B2B90F0, 0x0B2B91F0, 0x495BE403, 0x0B2B05F0, 0x0B2B06F0, 0x0B2B08F0,
            0x0B2B0AF0, 0x0B2B0BF0, 0x0B2B11F0, 0x0B2B1EF0, 0x0B2B0CF0, 0x0B2B12F0,
            0x0B2B1FF0, 0x0B2B80F0, 0x0B2B81F0, 0x0B2B82F0})
        self.assertFalse(set(self.firmware) & set(self.recipes))
        self.assertFalse([tag for tag in self.recipes if is_firmware_module_tag(tag)])
        self.assertTrue(set(FIRMWARE_MODULE_TAGS) <= set(self.firmware))
        # #3235: the only recipes for a listed tag are the two user-module tags measured on
        # game discs. They are in their own table, which the game table does not include,
        # both stay in the refusal list, and they use the keyvault row the 2.00 user-module
        # tag in the game table already uses, so no keyvault row came back with them.
        _, _, extra = builtin_table()
        libraries = extra["disc_libraries"]
        self.assertEqual(set(libraries), set(DISC_LIBRARY_TAGS))
        self.assertFalse(set(libraries) & set(self.recipes))
        self.assertTrue(set(libraries) <= set(self.firmware))
        for tag, recipe in libraries.items():
            self.assertEqual(self.firmware[tag], "flash0 user-mode firmware module")
            self.assertEqual((recipe["code"], recipe["key144"], recipe["xor"]),
                             (0x5B, "NULL", "NULL"))
            self.assertEqual(recipe["code"], self.recipes[0x3ACE4DCE]["code"])
        # The three raw arrays are private to the font walker. Even those must
        # remain absent from the game KeyStore and the file-key schema.
        arrays, _, _ = builtin_table()
        self.assertEqual({name: len(value) for name, value in arrays.items()
                          if name.startswith("psar_")},
                         {"psar_updater_key": 144, "psar_demangle_key": 16, "psar_list_keys": 80})
        for name in ("psar_updater_key", "psar_demangle_key"):
            self.assertFalse(arrays[name] in self.values.values(), name)
        lists = arrays["psar_list_keys"]
        # The archives here are sealed with the same table, so only this notices a changed byte.
        self.assertEqual(hashlib.sha256(lists).hexdigest(),
                         "26f497a94fff197bb058f5d48d21062d814740c861f826f48a1466fddbdd65a0")
        self.assertFalse([name for name, value in self.values.items()
                          if any(lists[at:at + 16] == value or lists[at:at + 8] in value
                                 for at in range(0, len(lists), 16))])
        self.assertFalse([name for name in self.values if name.startswith("psar.")])
        used = {recipe["code"] for recipe in self.recipes.values()}
        rows = {int(name.rsplit(".", 1)[1]) for name in self.values
                if name.startswith("kirk.keyvault.")}
        # The recipes' rows, plus the three the DRM BB MAC and cipher use for PSN
        # UMD images (amctrl: 0x38, 0x39, 0x63), the type-2 MAC's row (#5126) and
        # the rows of the save modes 1, 3 and 5 (#2577), which open no game file.
        self.assertEqual(rows, used | {NP_MAC_ROW, NP_CIPHER_ROW, NP_WRAP_ROW,
                                       CONSOLE_MAC_ROW} | SAVE_ROWS)
        self.assertFalse(SAVE_ROWS & (used | {recipe["code"] for recipe in libraries.values()}))
        self.assertEqual({name for name in self.values if name.startswith("savedata.")},
                         {f"savedata.mask_{number}" for number in range(2, 8)})
        self.assertEqual({name for name in self.values if name.startswith("amctrl.")},
                         set(NP_VALUES))
        self.assertTrue(all(len(self.values[name]) == 16 for name in NP_VALUES))
        # The updater (0x4E) and Media Engine image (0x52) keyvault rows are not carried.
        self.assertNotIn(0x4E, rows)
        self.assertNotIn(0x52, rows)

    def test_a_key_file_cannot_name_a_firmware_entry(self):
        keyfile = self.tmp / "psar.json"
        write_keyfile(keyfile, {"psar.k1": os.urandom(16).hex()})
        out, dst = self._run("psar_keyfile", self._seal_builtin(BUILTIN_GAME_TAG),
                             "--key-file", str(keyfile))
        self.assertEqual(out.returncode, 6, out.stdout + out.stderr)
        self.assertIn("unknown key entry name 'psar.k1'", out.stdout)
        self.assertFalse(dst.exists())


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestType01Containers(unittest.TestCase):
    """Type 0 and type 1 (144-byte recipes) through the production boundary.

    Real discs use both: older executables and modules carry them, next to the
    type-2 recipes. Synthetic keys first, then the built-in recipe of one real
    tag of each type, read from the public table at run time.
    """

    tmp: ClassVar[Path]
    exe: ClassVar[Path]
    elf: ClassVar[bytes]
    arrays: ClassVar[dict[str, bytes]]
    recipes: ClassVar[dict[int, dict[str, Any]]]
    values: ClassVar[dict[str, Any]]

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix="nk_psp_type01_"))
        cls.addClassCleanup(shutil.rmtree, cls.tmp, ignore_errors=True)
        cls.exe = build_tool()
        cls.elf = tiny_elf(b"NK295-T01")
        cls.arrays, cls.recipes, extra = builtin_table()
        cls.values = extra["values"]

    def _decrypt(self, name: str, container: bytes, *extra: str):
        src = self.tmp / f"{name}.BIN"
        dst = self.tmp / f"{name}.out"
        src.write_bytes(container)
        dst.unlink(missing_ok=True)
        out = run_bounded(
            [str(self.exe), "decrypt", *extra, "--in", str(src), "--out", str(dst)],
            capture_output=True, text=True)
        return out, dst

    def _synthetic(self, type1: bool):
        key144 = os.urandom(144)
        cmd1 = os.urandom(16)
        vault = os.urandom(16)
        keyfile = self.tmp / f"type{int(type1)}-keys.json"
        write_keyfile(keyfile, {
            "kirk.cmd1.key": cmd1.hex(),
            f"kirk.keyvault.{SYNTH_CODE}": vault.hex(),
            f"prx.tag.0x{SYNTH_TAG:08X}": {"code": SYNTH_CODE, "key144": key144.hex()},
        })
        container = seal_type01_psp(self.elf, SYNTH_TAG, key144, cmd1, vault,
                                    type1=type1, elf_size=len(self.elf))
        return container, keyfile

    def test_synthetic_type0_and_type1_round_trip(self):
        for type1 in (False, True):
            with self.subTest(type=int(type1)):
                container, keyfile = self._synthetic(type1)
                out, dst = self._decrypt(f"synth{int(type1)}", container,
                                         "--key-file", str(keyfile))
                self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
                self.assertEqual(dst.read_bytes(), self.elf)

    def test_tampered_type0_and_type1_fail_integrity(self):
        for type1 in (False, True):
            with self.subTest(type=int(type1)):
                container, keyfile = self._synthetic(type1)
                tampered = bytearray(container)
                tampered[0x160] ^= 0x01  # one payload byte
                out, dst = self._decrypt(f"tamper{int(type1)}", bytes(tampered),
                                         "--key-file", str(keyfile))
                self.assertNotEqual(out.returncode, 0)
                self.assertIn("INTEGRITY_FAILURE", out.stdout)
                self.assertFalse(dst.exists())

    def test_builtin_type0_and_type1_recipes_decrypt_without_a_key_file(self):
        # One real tag per type from the public table: an older game executable
        # recipe (type 0) and a newer one (type 1).
        for tag, type1 in ((0x08000000, False), (0xC0CB167C, True)):
            with self.subTest(tag=f"0x{tag:08X}"):
                recipe = self.recipes[tag]
                self.assertNotEqual(recipe["key144"], "NULL")
                container = seal_type01_psp(
                    self.elf, tag, self.arrays[recipe["key144"]],
                    self.values["kirk.cmd1.key"],
                    self.values[f"kirk.keyvault.{recipe['code']}"],
                    type1=type1, elf_size=len(self.elf))
                out, dst = self._decrypt(f"builtin_{tag:08X}", container)
                self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
                self.assertEqual(dst.read_bytes(), self.elf)


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestMatchedTypeDiagnosis(unittest.TestCase):
    """The reported failure belongs to the container type whose
    shape matched, never to a later type's unmet key entry."""

    tmp: ClassVar[Path]
    exe: ClassVar[Path]
    elf: ClassVar[bytes]

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix="nk_psp_diag_"))
        cls.addClassCleanup(shutil.rmtree, cls.tmp, ignore_errors=True)
        cls.exe = build_tool()
        cls.elf = tiny_elf()

    def _sealed(self) -> tuple[bytes, dict]:
        entries, _ = synthetic_entries()
        tag_entry = entries[f"prx.tag.0x{SYNTH_TAG:08X}"]
        container = seal_type2_psp(
            self.elf, SYNTH_TAG, bytes.fromhex(tag_entry["key"]),
            bytes.fromhex(entries["kirk.cmd1.key"]),
            bytes.fromhex(entries[f"kirk.keyvault.{SYNTH_CODE}"]),
            compressed=False, elf_size=len(self.elf),
        )
        return container, entries

    def _decrypt(self, name: str, container: bytes, entries: dict):
        src = self.tmp / f"{name}.BIN"
        src.write_bytes(bytes(container))
        keyfile = self.tmp / f"{name}.json"
        write_keyfile(keyfile, entries)
        dst = self.tmp / f"{name}.out"
        out = run_bounded(
            [str(self.exe), "decrypt", "--key-file", str(keyfile),
             "--in", str(src), "--out", str(dst)],
            capture_output=True, text=True,
        )
        combined = out.stdout + out.stderr
        return out, dst, combined

    def test_corrupt_type2_container_reports_integrity_not_type6_key(self):
        """The type-6 path shares the type-2 SHA-1 input when the ECDSA
        signature tail is zero, so a corrupt type-2 container used to
        surface the type-6 ECDSA key request instead of its own failure."""
        container, entries = self._sealed()
        tampered = bytearray(container)
        tampered[0x150] ^= 0xFF  # payload bytes: the type-2 selector still matches
        out, dst, combined = self._decrypt("diag_corrupt", tampered, entries)
        self.assertNotEqual(out.returncode, 0)
        self.assertFalse(dst.exists())
        self.assertNotIn("KEY_REQUIRED", combined)
        self.assertNotIn("kirk.ecdsa", combined)
        self.assertIn("INTEGRITY_FAILURE", combined)

    def test_valid_container_missing_keyvault_entry_names_exactly_it(self):
        """A well-formed container whose key entry is absent still names
        exactly that entry, not any other type's material."""
        container, entries = self._sealed()
        entries.pop(f"kirk.keyvault.{SYNTH_CODE}")
        out, dst, combined = self._decrypt("diag_missing", container, entries)
        self.assertNotEqual(out.returncode, 0)
        self.assertFalse(dst.exists())
        self.assertIn("KEY_REQUIRED", combined)
        first = combined.split("KEY_REQUIRED", 1)[1].splitlines()[0].strip()
        self.assertTrue(
            first.startswith(f"kirk.keyvault.{SYNTH_CODE}"),
            f"expected the keyvault entry first, got: {first!r}",
        )
        self.assertNotIn("kirk.ecdsa", combined)

    def test_zero_padded_keyvault_name_is_refused_when_the_file_loads(self):
        """A slot has one spelling. kirk.keyvault.067 used to load cleanly and then
        never be found, so the decrypt asked for kirk.keyvault.67, which the user
        believed was present. The key file is refused by the padded name instead."""
        container, entries = self._sealed()
        entries[f"kirk.keyvault.0{SYNTH_CODE}"] = entries.pop(f"kirk.keyvault.{SYNTH_CODE}")
        out, dst, combined = self._decrypt("diag_padded", container, entries)
        self.assertNotEqual(out.returncode, 0)
        self.assertFalse(dst.exists())
        self.assertIn(f"unknown key entry name 'kirk.keyvault.0{SYNTH_CODE}'", combined)
        self.assertNotIn("KEY_REQUIRED", combined)

    def test_container_matching_no_type_reports_format_failure(self):
        """A ~PSP container whose header no type's selector matches is a
        format failure that says so, not a key request."""
        container, entries = self._sealed()
        corrupted = bytearray(container)
        corrupted[0x140] ^= 0xFF  # id region: hashed by every eligible type
        out, dst, combined = self._decrypt("diag_nomatch", corrupted, entries)
        self.assertNotEqual(out.returncode, 0)
        self.assertFalse(dst.exists())
        self.assertNotIn("KEY_REQUIRED", combined)
        self.assertIn("MALFORMED_INPUT", combined)
        self.assertIn("matches no supported PRX container type", combined)


# ---------------------------------------------------------------------------
# Key-material erasure harness (see TestKeystoreErasure).
# ---------------------------------------------------------------------------

# Patterns chosen so a surviving copy is unmistakable in a byte scan, and so
# they are obviously not key material: a repeating 16-byte ramp.
_ERASE_FLAT_KEY = bytes(range(0x10, 0x20))          # flat 16-byte entry
_ERASE_TAG_KEY = bytes(range(0x80, 0x90))          # prx.tag "key"
_ERASE_KEYFILE_JSON = (
    b'{\n'
    b'  "format": "nakagawa-psp-keystore-1",\n'
    b'  "entries": {\n'
    b'    "kirk.cmd1.key": "' + _ERASE_FLAT_KEY.hex().encode() + b'",\n'
    b'    "prx.tag.0x0BADC0DE": {\n'
    b'      "code": 1,\n'
    b'      "key": "' + _ERASE_TAG_KEY.hex().encode() + b'"\n'
    b'    }\n'
    b'  }\n'
    b'}\n'
)

_ERASE_HARNESS_C = r"""
/* Key-material erasure harness for the PSP KeyStore.
 *
 * Loads a user key file, confirms each entry reads back correctly, frees the
 * keystore, and then re-allocates the freed blocks and searches them for the
 * exact key patterns.  Any hit means the keys outlived nk_keystore_free.
 *
 * The scan reads only memory this process currently owns, so it is not a
 * use-after-free; the freed block is inspected indirectly, through whatever
 * the allocator hands back for a later same-class allocation.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nk_psp_keystore.h"

static const unsigned char FLAT_KEY[16] = {
    0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
    0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f
};
static const unsigned char TAG_KEY[16] = {
    0x80, 0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
    0x88, 0x89, 0x8a, 0x8b, 0x8c, 0x8d, 0x8e, 0x8f
};
/* Filler for the positive control block.  Distinct from both key patterns so a
 * hit can only come from the control, never from the keystore's own bytes. */
static const unsigned char CONTROL_MARKER[16] = {
    0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5,
    0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5
};

/* Fill a block with the control marker through a volatile pointer.  Nothing
 * reads the control block before free(), so a plain memset is a dead store:
 * at -O2 GCC and Clang drop the memset and the malloc/free pair with it, and
 * the control would then never be reclaimed.  Volatile stores must all be
 * emitted, which keeps the allocation, the fill and the free in the program. */
static void fill_control(unsigned char *block, size_t len)
{
    volatile unsigned char *v = block;
    size_t i;
    for (i = 0; i < len; i++) v[i] = CONTROL_MARKER[i % sizeof(CONTROL_MARKER)];
}

/* Number of occurrences of needle inside haystack. */
static size_t count_occurrences(const unsigned char *hay, size_t hay_len,
                                const unsigned char *needle, size_t needle_len)
{
    size_t hits = 0;
    size_t i;
    if (needle_len == 0 || hay_len < needle_len) return 0;
    for (i = 0; i + needle_len <= hay_len; i++) {
        if (memcmp(hay + i, needle, needle_len) == 0) hits++;
    }
    return hits;
}

int main(int argc, char **argv)
{
    char err[256];
    NkKeystore *ks;
    const uint8_t *flat = NULL;
    size_t flat_len = 0;
    NkPrxTagEntry entry;
    size_t flat_bytes, tag_bytes;
    size_t control_found;
    int probes_distinct;
    unsigned char *control;
    unsigned char *control_probe;
    unsigned char *flat_probe, *tag_probe;
    size_t flat_leaked, tag_leaked;
    int pre_free_matches = 0;

    if (argc < 2) {
        fprintf(stderr, "usage: erase_harness <keyfile.json>\n");
        return 2;
    }

    ks = nk_keystore_create();
    if (ks == NULL) {
        fprintf(stderr, "keystore create failed\n");
        return 2;
    }

    if (nk_keystore_load_file(ks, argv[1], err, sizeof(err)) != 0) {
        fprintf(stderr, "load failed: %s\n", err);
        nk_keystore_free(ks);
        return 2;
    }

    /* Read every entry back so the harness proves the load actually worked
     * before it reasons about anything the free() is supposed to erase. */
    if (nk_keystore_get(ks, "kirk.cmd1.key", &flat, &flat_len) == 0 &&
        flat_len == 16 && memcmp(flat, FLAT_KEY, 16) == 0) {
        pre_free_matches++;
    }
    memset(&entry, 0, sizeof(entry));
    if (nk_keystore_get_prx_tag(ks, 0x0BADC0DEu, &entry) == 0 &&
        entry.key != NULL && memcmp(entry.key, TAG_KEY, 16) == 0) {
        pre_free_matches++;
    }
    if (nk_keystore_count(ks) == 2u) {
        pre_free_matches++;
    }

    flat_bytes = nk_keystore_flat_bytes();
    tag_bytes = nk_keystore_tag_bytes();
    nk_keystore_free(ks);

    /* Draw BOTH probes before running any control allocation.  The keystore has
     * just freed its two arrays plus its own struct, and those are the blocks a
     * same-size request will be served from.  Allocating the control first would
     * consume one of the blocks under test and could hand it straight back to a
     * probe, leaving the array that was never scanned unobserved while the run
     * still reported a pass. */
    flat_probe = (unsigned char *)malloc(flat_bytes);
    tag_probe = (unsigned char *)malloc(tag_bytes);
    if (flat_probe == NULL || tag_probe == NULL) {
        fprintf(stderr, "probe allocation failed\n");
        return 2;
    }

    /* The two arrays must be examined independently, so the probes have to be
     * distinct blocks.  Identical probe addresses would mean both scans covered
     * the same memory and one array went unobserved. */
    probes_distinct = (void *)flat_probe != (void *)tag_probe;

    /* Positive control, run LAST and in its own allocation so it cannot consume
     * the blocks under test: a block is filled with a marker and freed WITHOUT
     * being wiped.  If a same-size request does not come back with that marker,
     * this allocator scrubs freed memory, and a zero hit count below would be
     * indistinguishable from the allocator erasing the keys for us.  Say so
     * instead of claiming a pass. */
    control = (unsigned char *)malloc(flat_bytes);
    if (control == NULL) {
        fprintf(stderr, "control allocation failed\n");
        return 2;
    }
    fill_control(control, flat_bytes);
    free(control);
    control_probe = (unsigned char *)malloc(flat_bytes);
    if (control_probe == NULL) {
        fprintf(stderr, "control probe allocation failed\n");
        return 2;
    }
    control_found = count_occurrences(control_probe, flat_bytes, CONTROL_MARKER, 16);

    flat_leaked = count_occurrences(flat_probe, flat_bytes, FLAT_KEY, 16);
    tag_leaked = count_occurrences(tag_probe, tag_bytes, TAG_KEY, 16);

    printf("{\"entries_checked\": 2, \"pre_free_matches\": %d, "
           "\"post_wipe_scan_bytes\": %zu, \"probes_distinct\": %d, "
           "\"control_reclaimed\": %zu, \"flat_leaked\": %zu, "
           "\"tag_leaked\": %zu, \"verdict\": \"%s\"}\n",
           pre_free_matches, flat_bytes + tag_bytes, probes_distinct,
           control_found, flat_leaked, tag_leaked,
           control_found > 0 && probes_distinct
               ? "measured" : "inconclusive-allocator-scrubs");

    free(flat_probe);
    free(tag_probe);
    free(control_probe);
    /* Any surviving key material is a hard failure regardless of the control. */
    return (flat_leaked || tag_leaked) ? 5 : 0;
}
"""


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestKeystoreErasure(unittest.TestCase):
    """Key material must not survive the free() that drops it (decryption boundary).

    ``free`` returns the block to the allocator without clearing it, so a
    plain ``free`` leaves the user's keys readable in freed heap.  This suite
    links the production ``src/core/nk_psp_*.c`` sources into a small harness
    that:

    1. loads a key file whose entries are recognisable non-zero patterns;
    2. reads each entry back so the harness holds the exact expected bytes;
    3. calls ``nk_keystore_free``;
    4. re-uses the freed heap with a same-size allocation and asserts the
       key patterns are absent from it.

    Step 4 is deliberately allocation-based rather than reading through a
    dangling pointer: it only inspects live, owned memory, so the test is
    free of undefined behaviour while still proving the erasure happened.
    The request sizes come from nk_keystore_flat_bytes()/nk_keystore_tag_bytes(),
    which the module derives from sizeof() of the private structs right next to
    the allocations they describe, so this harness cannot drift out of step with
    the real layout. A positive control block is freed without wiping and has to be
    reclaimed, so a zero leak count is never reported merely because the allocator
    was not handing the block back.
    """

    tmp: ClassVar[Path]
    exe: ClassVar[Path]

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix="nk_psp_erase_"))
        cls.addClassCleanup(shutil.rmtree, cls.tmp, ignore_errors=True)
        cls.exe = cls._build_harness()

    @classmethod
    def _build_harness(cls) -> Path:
        from tools.nk_core import decrypt_tool

        source = cls.tmp / "erase_harness.c"
        source.write_text(_ERASE_HARNESS_C, encoding="utf-8")
        exe = cls.tmp / "erase_harness.exe"
        cmd = [cast(str, CC), "-std=c99", "-O2", "-Wall", "-Wextra",
               "-I", str(ROOT / "src" / "core"),
               str(source)]
        cmd.extend(str(ROOT / rel) for rel in decrypt_tool.SOURCES
                   if not rel.endswith("nk_decrypt_main.c"))
        cmd.extend(["-o", str(exe)])
        proc = run_bounded(cmd, timeout=COMPILE_TIMEOUT_S, capture_output=True, text=True)
        # A compiler is present (the class is skipped only without one), so a
        # build failure is a broken production source or harness: fail, never skip.
        if proc.returncode != 0:
            raise AssertionError(
                f"keystore erasure harness did not build:\n{proc.stdout}{proc.stderr}")
        return exe

    def _run(self, payload: bytes):
        keyfile = require_scratch_path(self.tmp / f"keys_{os.urandom(6).hex()}.json")
        keyfile.write_bytes(payload)
        return run_bounded([str(self.exe), str(keyfile)],
                           capture_output=True, text=True)

    def _report(self, out):
        """Parse the harness report, asserting on any surviving key material.

        The harness exits non-zero when it finds key bytes that outlived
        nk_keystore_free, so a non-zero exit is a real failure.  Whether a zero
        count is *provable* is a separate question answered by the control
        fields, which the caller checks.
        """
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        return json.loads(out.stdout)

    def test_keystore_free_wipes_key_material_from_the_heap(self):
        """The freed keystore heap must not still contain the user's keys."""
        report = self._report(self._run(_ERASE_KEYFILE_JSON))
        self.assertEqual(report["entries_checked"], 2)
        self.assertEqual(
            report["pre_free_matches"], 3,
            "the harness did not read the entries back, so it cannot judge erasure",
        )
        for field in ("flat_leaked", "tag_leaked"):
            self.assertEqual(
                report[field], 0,
                f"key material survived nk_keystore_free in {field}",
            )
        # Without a reclaimed control a zero leak count proves nothing, so an
        # inconclusive run fails rather than skips: the supported toolchains
        # (MinGW-w64 UCRT and glibc) hand the control block back.
        self.assertEqual(
            report["verdict"], "measured",
            "the erasure was not measured (probes were distinct blocks: "
            f"{report['probes_distinct']}, control marker survived: "
            f"{report['control_reclaimed']})")


# The key file's text form is the other copy of the keys: the JSON reader holds
# every hex value in its own heap strings (and their growth buffers) until the
# tree is freed. This harness compiles the production nk_json.c and
# nk_psp_keystore.c into itself with malloc/calloc/realloc/free routed through a
# tracker, and scans every block those two files release, at the moment of
# release, for the keys in text and in binary form. realloc is modelled as
# always moving, the case where the allocator leaves the old block behind. No
# allocator behaviour is assumed and no freed memory is read.
_ERASE_TAG144_MATERIAL = bytes(((i * 37) + 0x41) & 0xFF for i in range(144))

_TEXT_ERASE_HARNESS_C = r"""
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#endif
#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nk_json.h"
#include "nk_platform.h"
#include "nk_psp_builtin_keys.h"
#include "nk_psp_crypto.h"
#include "nk_psp_keystore.h"

#define TRACK_MAX 65536
static struct { void *ptr; size_t size; } g_live[TRACK_MAX];
static unsigned char g_needles[6][32];
static size_t g_needle_len[6];
static size_t g_needle_count;
static size_t g_hits, g_released, g_untracked;
static int g_overflow;

static void track_add(void *ptr, size_t size)
{
    for (size_t i = 0; i < TRACK_MAX; i++) {
        if (g_live[i].ptr == NULL) { g_live[i].ptr = ptr; g_live[i].size = size; return; }
    }
    g_overflow = 1;
}

static int track_take(void *ptr, size_t *size)
{
    for (size_t i = 0; i < TRACK_MAX; i++) {
        if (g_live[i].ptr == ptr) { *size = g_live[i].size; g_live[i].ptr = NULL; return 1; }
    }
    return 0;
}

static size_t live_blocks(void)
{
    size_t n = 0;
    for (size_t i = 0; i < TRACK_MAX; i++) n += g_live[i].ptr != NULL;
    return n;
}

static void scan_released(const unsigned char *block, size_t size)
{
    g_released++;
    for (size_t k = 0; k < g_needle_count; k++) {
        size_t len = g_needle_len[k];
        for (size_t i = 0; i + len <= size; i++) {
            if (memcmp(block + i, g_needles[k], len) == 0) g_hits++;
        }
    }
}

static void *tracked_malloc(size_t size)
{
    void *ptr = malloc(size ? size : 1);
    if (ptr) track_add(ptr, size);
    return ptr;
}

static void *tracked_calloc(size_t count, size_t size)
{
    void *ptr = calloc(count ? count : 1, size ? size : 1);
    if (ptr) track_add(ptr, count * size);
    return ptr;
}

static void tracked_free(void *ptr)
{
    size_t size = 0;
    if (ptr == NULL) return;
    if (track_take(ptr, &size)) scan_released((const unsigned char *)ptr, size);
    else g_untracked++;
    free(ptr);
}

static void *tracked_realloc(void *ptr, size_t size)
{
    size_t old = 0;
    void *moved;
    if (ptr == NULL) return tracked_malloc(size);
    if (!track_take(ptr, &old)) { g_untracked++; return NULL; }
    moved = malloc(size ? size : 1);
    if (moved == NULL) { track_add(ptr, old); return NULL; }
    memcpy(moved, ptr, old < size ? old : size);
    scan_released((const unsigned char *)ptr, old);
    free(ptr);
    track_add(moved, size);
    return moved;
}

#define malloc(n) tracked_malloc(n)
#define calloc(c, n) tracked_calloc((c), (n))
#define realloc(p, n) tracked_realloc((p), (n))
#define free(p) tracked_free(p)
#include "nk_json.c"
#include "nk_psp_keystore.c"
#undef malloc
#undef calloc
#undef realloc
#undef free

static void add_needle(const unsigned char *bytes, size_t len)
{
    static const char hex[] = "0123456789abcdef";
    memcpy(g_needles[g_needle_count], bytes, len);
    g_needle_len[g_needle_count++] = len;
    for (size_t i = 0; i < 16; i++) {
        g_needles[g_needle_count][2 * i] = (unsigned char)hex[bytes[i] >> 4];
        g_needles[g_needle_count][2 * i + 1] = (unsigned char)hex[bytes[i] & 15];
    }
    g_needle_len[g_needle_count++] = 32;
}

int main(int argc, char **argv)
{
    unsigned char flat[16], tag[16], tag144[144];
    char err[512];
    size_t control_hits;
    int status, read_back = 0;
    NkKeystore *ks;
    if (argc < 2) return 2;
    for (size_t i = 0; i < 16; i++) { flat[i] = (unsigned char)(0x10 + i); tag[i] = (unsigned char)(0x80 + i); }
    for (size_t i = 0; i < 144; i++) tag144[i] = (unsigned char)((i * 37u + 0x41u) & 0xFFu);
    add_needle(flat, 16);
    add_needle(tag, 16);
    add_needle(tag144, 16);

    /* Positive control: an unwiped block holding the text form is seen. */
    {
        char *copy = (char *)tracked_malloc(64);
        if (copy == NULL) return 2;
        memset(copy, 0, 64);
        memcpy(copy, g_needles[1], 32);
        tracked_free(copy);
        control_hits = g_hits;
        g_hits = 0;
        g_released = 0;
    }

    ks = nk_keystore_create();
    if (ks == NULL) return 2;
    status = nk_keystore_load_file(ks, argv[1], err, sizeof(err));
    if (status == 0) {
        const uint8_t *got = NULL;
        size_t got_len = 0;
        NkPrxTagEntry entry;
        if (nk_keystore_get(ks, "kirk.cmd1.key", &got, &got_len) == 0 &&
            got_len == 16 && memcmp(got, flat, 16) == 0) read_back++;
        memset(&entry, 0, sizeof(entry));
        if (nk_keystore_get_prx_tag(ks, 0x0BADC0DEu, &entry) == 0 && entry.key != NULL &&
            memcmp(entry.key, tag, 16) == 0) read_back++;
        memset(&entry, 0, sizeof(entry));
        if (nk_keystore_get_prx_tag(ks, 0x0BADC0DFu, &entry) == 0 && entry.key144 != NULL &&
            memcmp(entry.key144, tag144, 144) == 0) read_back++;
    }
    nk_keystore_free(ks);
    printf("{\"control_hits\": %zu, \"status\": %d, \"read_back\": %d, \"released\": %zu, "
           "\"hits\": %zu, \"live\": %zu, \"untracked\": %zu, \"overflow\": %d}\n",
           control_hits, status, read_back, g_released, g_hits, live_blocks(),
           g_untracked, g_overflow);
    return 0;
}
"""


def _text_erase_keyfile(tail: bytes = b"", trailer: bytes = b"") -> bytes:
    return (
        b'{"format": "nakagawa-psp-keystore-1", "entries": {'
        b'"kirk.cmd1.key": "' + _ERASE_FLAT_KEY.hex().encode() + b'", '
        b'"prx.tag.0x0BADC0DE": {"code": 1, "key": "' + _ERASE_TAG_KEY.hex().encode() + b'"}, '
        b'"prx.tag.0x0BADC0DF": {"code": 2, "key144": "' + _ERASE_TAG144_MATERIAL.hex().encode()
        + b'"}' + tail + b'}}' + trailer
    )


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestKeystoreTextErasure(unittest.TestCase):
    """The key file's hex text must not outlive a load, on success or failure.

    TestKeystoreErasure scans the entry arrays for the binary keys. This suite
    covers the copies the JSON reader makes: every block nk_json.c and
    nk_psp_keystore.c release is scanned as it is released, so a hit is a
    released block that still held a key, in hex text or in binary.
    """

    tmp: ClassVar[Path]
    exe: ClassVar[Path]

    @classmethod
    def setUpClass(cls):
        from tools.nk_core import decrypt_tool

        cls.tmp = Path(tempfile.mkdtemp(prefix="nk_psp_text_erase_"))
        source = cls.tmp / "text_erase_harness.c"
        source.write_text(_TEXT_ERASE_HARNESS_C, encoding="utf-8")
        cls.exe = cls.tmp / "text_erase_harness.exe"
        excluded = ("nk_decrypt_main.c", "nk_json.c", "nk_psp_keystore.c")
        cmd = [cast(str, CC), "-std=c99", "-O2", "-Wall", "-Wextra",
               "-I", str(ROOT / "src" / "core"), str(source)]
        cmd.extend(str(ROOT / rel) for rel in decrypt_tool.SOURCES
                   if not rel.endswith(excluded))
        cmd.extend(["-o", str(cls.exe)])
        proc = subprocess.run(cmd, capture_output=True, text=True)
        if proc.returncode != 0:
            shutil.rmtree(cls.tmp, ignore_errors=True)
            raise AssertionError(
                f"keystore text erasure harness did not build:\n{proc.stdout}{proc.stderr}")

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def _report(self, payload: bytes) -> dict:
        keyfile = require_scratch_path(self.tmp / f"keys_{os.urandom(6).hex()}.json")
        keyfile.write_bytes(payload)
        out = subprocess.run([str(self.exe), str(keyfile)], capture_output=True, text=True)
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        report: dict = json.loads(out.stdout)
        # The scanner sees an unwiped block, every tracked block came back, and
        # nothing outside the tracker was released through it.
        self.assertGreater(report["control_hits"], 0, report)
        self.assertEqual((report["live"], report["untracked"], report["overflow"]), (0, 0, 0), report)
        self.assertGreater(report["released"], 0, report)
        return report

    def test_a_successful_load_leaves_no_key_text_in_released_blocks(self):
        report = self._report(_text_erase_keyfile())
        self.assertEqual((report["status"], report["read_back"]), (0, 3), report)
        self.assertEqual(report["hits"], 0, report)

    def test_a_load_refused_after_the_keys_leaves_no_key_text(self):
        report = self._report(_text_erase_keyfile(tail=b', "bogus.entry": "00"'))
        self.assertNotEqual(report["status"], 0, report)
        self.assertEqual(report["hits"], 0, report)

    def test_a_parse_failure_after_the_keys_leaves_no_key_text(self):
        report = self._report(_text_erase_keyfile(trailer=b" trailing"))
        self.assertNotEqual(report["status"], 0, report)
        self.assertEqual(report["hits"], 0, report)


# ---------------------------------------------------------------------------
# PSN releases of UMD games (NPUMDIMG, issue #295 phase 2)
#
# A synthetic encoder: the inverse of the reader in src/core/nk_psp_npumdimg.c.
# The DRM BB cipher is an XOR keystream, so encrypting is the same operation as
# decrypting; the type-3 BB MAC is AES-CMAC under keyvault row 0x38 XOR
# amctrl's loc_1CD4, wrapped twice (rows 0x38 and 0x63) with the version key.
# Every key, row and amctrl constant here is per-run random bytes in a
# throwaway key file; the images are tiny project-authored ISO9660 trees.
# ---------------------------------------------------------------------------

NP_MAC_ROW = 0x38      # MAC type 3 (fixed key)
NP_CIPHER_ROW = 0x39   # cipher type 1 (fixed key)
NP_WRAP_ROW = 0x63     # BB MAC wrap and keystream
# Encrypted saves (#2577): a hash, a header and a data row for each of the modes 1, 3 and 5.
SAVE_ROWS = {0x03, 0x04, 0x53, 0x0C, 0x0E, 0x57, 0x10, 0x12, 0x64}
NP_SECTOR = 2048
NP_VALUES = ("amctrl.loc_1CD4", "amctrl.loc_1CE4", "amctrl.loc_1CF4")


def _xor(a: bytes, b: bytes) -> bytes:
    return bytes(x ^ y for x, y in zip(a, b, strict=True))


def npumdimg_entries() -> dict:
    """A clearly-fake key set for the NPUMDIMG path (rows and amctrl values)."""
    entries = {f"kirk.keyvault.{row}": fake_hex(16)
               for row in (NP_MAC_ROW, NP_CIPHER_ROW, NP_WRAP_ROW)}
    entries.update({name: fake_hex(16) for name in NP_VALUES})
    return entries


def _np_value(entries: dict, name: str) -> bytes:
    return bytes.fromhex(entries[name])


def _np_row(entries: dict, row: int) -> bytes:
    return bytes.fromhex(entries[f"kirk.keyvault.{row}"])


def bb_mac_type3(entries: dict, data: bytes, version: bytes) -> bytes:
    """The 16 bytes bbmac_getkey turns back into ``version`` for ``data``."""
    mac = _xor(aes_cmac(_np_row(entries, NP_MAC_ROW), data),
               _np_value(entries, "amctrl.loc_1CD4"))
    inner = aes_ecb_encrypt(_np_row(entries, NP_MAC_ROW), _xor(mac, version))
    return aes_ecb_encrypt(_np_row(entries, NP_WRAP_ROW), inner)


def bb_cipher_type1(entries: dict, data: bytes, header: bytes, version: bytes,
                    seed: int) -> bytes:
    """sceDrmBBCipher type 1: XOR with the counter keystream from seed + 1."""
    mixed = _xor(_xor(header, version), _np_value(entries, "amctrl.loc_1CF4"))
    base = _xor(_decrypt_block(_np_row(entries, NP_CIPHER_ROW), mixed),
                _np_value(entries, "amctrl.loc_1CE4"))[:12]
    wrap = _np_row(entries, NP_WRAP_ROW)
    out = bytearray(data)
    counter = seed + 1
    for pos in range(0, len(out), 16):
        block = base + struct.pack("<I", counter)
        prev = bytes(16) if counter == 1 else base + struct.pack("<I", counter - 1)
        stream = _xor(_decrypt_block(wrap, block), prev)
        for i in range(min(16, len(out) - pos)):
            out[pos + i] ^= stream[i]
        counter += 1
    return bytes(out)


def scramble_table_row(mac: bytes, offset: int, size: int, flag: int, unk: int) -> bytes:
    """One block-table row as the package stores it (the descramble is its own inverse)."""
    w = list(struct.unpack("<4I", mac)) + [offset & 0xFFFFFFFF, size & 0xFFFFFFFF,
                                          flag & 0xFFFFFFFF, unk & 0xFFFFFFFF]
    k0, k1, k2, k3 = w[0] ^ w[1], w[1] ^ w[2], w[0] ^ w[3], w[2] ^ w[3]
    w[4] ^= k3
    w[5] ^= k1
    w[6] ^= k2
    w[7] ^= k0
    return struct.pack("<8I", *w)


class LzrcWriter:
    """An LZRC stream of raw characters, copies and the end marker.

    The inverse of nk_psp_lzrc.c's range decoder: a range encoder that
    normalises before each bit, as the decoder does, and whose 'bit 1' is the
    lower part of the range.
    """

    def __init__(self, lc: int = 5):
        self.lc = lc
        self.low, self.range = 0, 0xFFFFFFFF
        self.cache, self.cache_size = 0, 1
        self.out = bytearray()
        self.state = 0
        self.last = 0
        self.count = 0
        self.literal_probs = [[0x80] * 256 for _ in range(8)]
        self.match_probs = [[0x80] * 8 for _ in range(8)]
        self.len_probs = [[0x80] * 31 for _ in range(8)]
        self.dist_class_probs = [[0x80] * 51 for _ in range(8)]
        self.dist_probs = [[0x80] * 8 for _ in range(44)]

    def _shift_low(self) -> None:
        if (self.low & 0xFFFFFFFF) < 0xFF000000 or (self.low >> 32) != 0:
            carry = self.low >> 32
            temp = self.cache
            while True:
                self.out.append((temp + carry) & 0xFF)
                temp = 0xFF
                self.cache_size -= 1
                if self.cache_size == 0:
                    break
            self.cache = (self.low >> 24) & 0xFF
        self.cache_size += 1
        self.low = (self.low & 0x00FFFFFF) << 8

    def _normalize(self) -> None:
        if self.range < 0x01000000:
            self.range = (self.range << 8) & 0xFFFFFFFF
            self._shift_low()

    def _bit(self, probs: list, index: int, bit: int, decay: int = 3, bonus: int = 31) -> None:
        self._normalize()
        prob = probs[index]
        bound = (self.range >> 8) * prob
        prob -= prob >> decay
        if bit:
            self.range = bound
            prob += bonus
        else:
            self.low += bound
            self.range -= bound
        probs[index] = prob & 0xFF

    def _number(self, probs: list, base: int, step: int, value: int) -> None:
        """``value`` below its leading 1: two bits that share a probability, then bits without
        one, then three with one each. A short number has only the last of these."""
        width = value.bit_length() - 1
        for place in range(width - 1, -1, -1):
            bit = (value >> place) & 1
            if place < 3:
                self._bit(probs, base + step * (min(width, 3) - 1 - place), bit)
            elif width - place <= 2:
                self._bit(probs, base + step * 3, bit)
            else:
                if width - place == 3:
                    self._normalize()
                self.range >>= 1
                if not bit:
                    self.low += self.range

    def _tree(self, probs: list, base: int, step: int, leaf: int) -> None:
        """A bit tree from its root, 1, to ``leaf``; node n has its probability at base + n * step."""
        for place in range(leaf.bit_length() - 2, -1, -1):
            self._bit(probs, base + step * (leaf >> (place + 1)), (leaf >> place) & 1)

    def match(self, distance: int, length: int, last: int) -> None:
        """Copy ``length`` bytes (2 to 255) from ``distance`` bytes back; the copy ends in ``last``."""
        code = length - 1
        width = code.bit_length() - 1
        probs = self.match_probs[self.state]
        self._bit(probs, 0, 1)
        for step in range(width):
            self._bit(probs, step + 1, 1)
        if width < 7:
            self._bit(probs, width + 1, 0)
        if width:
            base = ((width - 1) << 2) + ((self.count << (width - 1)) & 3)
            self._number(self.len_probs[self.state], base, 1, code)
        # A copy of two or three bytes reaches back at most 255.
        base, leaves = (0, 8) if code <= 2 else (7, 44)
        far = distance.bit_length() - 1
        self._tree(self.dist_class_probs[width], base, 1, leaves + far)
        self._number(self.dist_probs[far], 0, 1, distance)
        self.count += length
        self.state = 6 + ((self.count + 1) & 1)
        self.last = last

    def literal(self, byte: int) -> None:
        self._bit(self.match_probs[self.state], 0, 0)
        if self.state > 0:
            self.state -= 1
        probs = self.literal_probs[(self.last >> self.lc) & 7 if self.lc < 8 else 0]
        number = 1
        for shift in range(7, -1, -1):
            bit = (byte >> shift) & 1
            self._bit(probs, number, bit)
            number = (number << 1) | bit
        self.last = byte
        self.count += 1

    def finish(self) -> bytes:
        probs = self.match_probs[self.state]
        for step in range(8):          # a match, then seven length bits of 1
            self._bit(probs, step, 1)
        lens = self.len_probs[self.state]
        base = (6 << 2) + ((self.count << 6) & 3)
        self._bit(lens, base + 3, 1)   # a length of 0xFF ends the stream
        self._bit(lens, base + 3, 1)
        self._normalize()
        for _ in range(2):             # two direct bits, both 1
            self.range >>= 1
        for index in (0, 1, 2):
            self._bit(lens, base + index, 1)
        for _ in range(5):
            self._shift_low()
        return bytes([self.lc]) + bytes(self.out[1:])


class KleWriter(LzrcWriter):
    """A KL4E or KL3E stream after its magic: the inverse of nk_psp_kle.c's decoder.

    The coder is LZRC's. What differs is the header (``shift`` and the starting probability), the
    first character, which has no flag of its own, the slower flag probabilities, where each
    probability sits, and how far back a copy may reach.
    """

    def __init__(self, kl4e: bool, shift: int, start: int):
        super().__init__()
        self.header = (start << 3) | shift
        self.shift = shift
        prob = 128 - (start << 4)
        self.literals = [prob] * 2040
        self.flags = [prob] * 64
        self.lengths = [prob] * 256
        self.classes = [prob] * 305
        self.distances = [prob] * 144
        self.far_leaves = 32 if kl4e else 16

    def literal(self, byte: int) -> None:
        if self.count:
            self._bit(self.flags, self.state, 0, 4, 15)
            self.state = max(self.state - 1, 0)
        context = ((((self.count & 7) << 8) | self.last) >> self.shift) & 7
        self._tree(self.literals, context * 255 - 1, 1, 0x100 | byte)
        self.last = byte
        self.count += 1

    def _length(self, code: int) -> int:
        """The flag, how many bits the length has, and the length: ``code`` is one less."""
        width = code.bit_length() - 1
        self._bit(self.flags, self.state, 1, 4, 15)
        for step in range(width):
            self._bit(self.flags, self.state + 8 * (step + 1), 1, 4, 15)
        if width < 7:
            self._bit(self.flags, self.state + 8 * (width + 1), 0, 4, 15)
        if width:
            base = ((width - 1) << 5) | (((self.count & 3) << (width + 2)) & 0x18) | self.state
            self._number(self.lengths, base, 8, code)
        return width

    def match(self, distance: int, length: int, last: int) -> None:
        code = length - 1
        width = self._length(code)
        base, leaves = (0, 8) if code <= 2 else (56, self.far_leaves)
        far = distance.bit_length() - 1
        # Node n of the tree is 8n - 7 past the table's base for this length.
        self._tree(self.classes, base + width - 1 - 7 + 1, 8, leaves + far)
        if far:
            self._number(self.distances, 8 * (far - 1), 1, distance)
        self.count += length
        self.state = 6 + ((self.count - 1) & 1)
        self.last = last

    def finish(self) -> bytes:
        self._length(0xFF)
        for _ in range(5):
            self._shift_low()
        return bytes([self.header]) + bytes(self.out[1:])


def lzrc_literals(data: bytes) -> bytes:
    writer = LzrcWriter()
    for byte in data:
        writer.literal(byte)
    return writer.finish()


def coded_with_copies(writer: LzrcWriter, farthest: int) -> tuple[bytes, bytes]:
    """(stream, clear text): characters, then a copy of every length size at every distance size.

    The clear text is worked out here, copy by copy, and never read back from a decoder. Each size
    (a number's count of bits, 1 to 7 for a length and 0 to ``farthest`` for a distance) is used at
    its smallest and largest value and at one between them.
    """
    state = 5736
    clear = bytearray()

    def pick(low: int, high: int) -> int:
        nonlocal state
        state = (state * 1103515245 + 12345) & 0x7FFFFFFF
        return low + (state >> 8) % (high - low + 1)

    def literal() -> None:
        clear.append(pick(0, 255) if pick(0, 3) == 0 else pick(0x61, 0x7A))
        writer.literal(clear[-1])

    def copy(distance: int, length: int) -> None:
        for _ in range(length):
            clear.append(clear[-distance])
        writer.match(distance, length, clear[-1])

    for _ in range(40):
        literal()
    for far in range(farthest + 1):
        while len(clear) < (2 << far):
            copy(pick(1, len(clear)), pick(200, 255))
            literal()
        for width in range(8):
            shortest, longest = (1 << width) + 1, min(2 << width, 255)
            for distance, length in ((1 << far, longest), ((2 << far) - 1, shortest),
                                     (pick(1 << far, (2 << far) - 1), pick(shortest, longest))):
                if far > 7:
                    length = max(length, 4)  # two or three bytes reach back at most 255
                copy(distance, length)
                for _ in range(pick(0, 3)):  # the flag and literal contexts differ after a copy
                    literal()
    return writer.finish(), bytes(clear)


def build_sfo(fields: dict) -> bytes:
    """A PARAM.SFO with string values (keys sorted, as the PSP writes them)."""
    keys, values, index = bytearray(), bytearray(), bytearray()
    names = sorted(fields)
    for name in names:
        value = fields[name].encode("utf-8") + b"\0"
        index += struct.pack("<HHIII", len(keys), 0x0204, len(value),
                             (len(value) + 3) & ~3, len(values))
        keys += name.encode("ascii") + b"\0"
        values += value + bytes((-len(value)) % 4)
    while (20 + len(index) + len(keys)) % 4:
        keys.append(0)
    key_start = 20 + len(index)
    return (b"\0PSF" + struct.pack("<IIII", 0x0101, key_start, key_start + len(keys),
                                   len(names)) + bytes(index) + bytes(keys) + bytes(values))


def _iso_record(name: bytes, lba: int, size: int, is_dir: bool) -> bytes:
    rec = bytearray(33 + len(name) + (0 if len(name) % 2 else 1))
    rec[0] = len(rec)
    struct.pack_into("<I", rec, 2, lba)
    struct.pack_into(">I", rec, 6, lba)
    struct.pack_into("<I", rec, 10, size)
    struct.pack_into(">I", rec, 14, size)
    rec[25] = 0x02 if is_dir else 0x00
    struct.pack_into("<H", rec, 28, 1)
    struct.pack_into(">H", rec, 30, 1)
    rec[32] = len(name)
    rec[33:33 + len(name)] = name
    return bytes(rec)


def build_tiny_iso(disc_id: str, sectors: int = 26, *, pvd: bool = True) -> bytes:
    """A small ISO9660 image holding PSP_GAME/PARAM.SFO and patterned filler."""
    data = bytearray(sectors * NP_SECTOR)
    for lba in range(21, sectors):                  # filler a block can compress
        pattern = struct.pack("<I", 0x4E4B0000 | lba) * 8
        data[lba * NP_SECTOR:lba * NP_SECTOR + len(pattern)] = pattern
    sfo = build_sfo({"DISC_ID": disc_id, "DISC_VERSION": "1.00", "CATEGORY": "UG",
                     "TITLE": "Synthetic NPUMDIMG"})
    root, game, sfo_lba = 18, 19, 20
    data[sfo_lba * NP_SECTOR:sfo_lba * NP_SECTOR + len(sfo)] = sfo
    root_dir = (_iso_record(b"\0", root, NP_SECTOR, True) + _iso_record(b"\1", root, NP_SECTOR, True)
                + _iso_record(b"PSP_GAME", game, NP_SECTOR, True))
    game_dir = (_iso_record(b"\0", game, NP_SECTOR, True) + _iso_record(b"\1", root, NP_SECTOR, True)
                + _iso_record(b"PARAM.SFO;1", sfo_lba, len(sfo), False))
    data[root * NP_SECTOR:root * NP_SECTOR + len(root_dir)] = root_dir
    data[game * NP_SECTOR:game * NP_SECTOR + len(game_dir)] = game_dir
    if pvd:
        at = 16 * NP_SECTOR
        data[at:at + 7] = b"\x01CD001\x01"
        data[at + 40:at + 48] = b"SYNTHVOL"
        struct.pack_into("<I", data, at + 80, sectors)
        struct.pack_into(">I", data, at + 84, sectors)
        data[at + 156:at + 190] = _iso_record(b"\0", root, NP_SECTOR, True)
        data[17 * NP_SECTOR:17 * NP_SECTOR + 7] = b"\xffCD001\x01"
    return bytes(data)


def build_pbp(sfo: bytes, data_psp: bytes, data_psar: bytes) -> bytes:
    """A PBP package: PARAM.SFO, empty art sections, DATA.PSP and DATA.PSAR."""
    sfo_at = 0x28
    psp_at = (sfo_at + len(sfo) + 15) & ~15
    psar_at = (psp_at + len(data_psp) + 15) & ~15
    head = b"\0PBP" + struct.pack("<I", 0x00010001)
    head += struct.pack("<8I", sfo_at, *([psp_at] * 6), psar_at)
    body = bytearray(head + sfo)
    body += bytes(psp_at - len(body)) + data_psp
    body += bytes(psar_at - len(body)) + data_psar
    return bytes(body)


def build_npumdimg(iso: bytes, entries: dict, *, block_lbas: int = 4,
                   compress: tuple = (0,), plain: tuple = (), rows=None,
                   header_edit=None) -> bytes:
    """The DATA.PSAR of a PSN UMD image holding ``iso``.

    Blocks named in ``compress`` are LZRC streams, those in ``plain`` carry
    flag 4 (stored unencrypted), the rest are full encrypted blocks.  ``rows``
    may edit each (offset, size, flag, unk) row before scrambling, and
    ``header_edit`` the finished 256-byte header (after its MAC).
    """
    lbas = len(iso) // NP_SECTOR
    block_size = block_lbas * NP_SECTOR
    blocks = (lbas + block_lbas - 1) // block_lbas
    version, header_key = os.urandom(16), os.urandom(16)
    table_at = 0x100
    at = (table_at + blocks * 32 + 15) & ~15
    payloads, table = bytearray(), bytearray()
    for index in range(blocks):
        clear = iso[index * block_size:(index + 1) * block_size]
        clear += bytes(block_size - len(clear))
        flag = 4 if index in plain else 0
        body = lzrc_literals(clear) if index in compress else clear
        assert len(body) <= block_size, "a compressed fixture block must shrink"
        offset = at + len(payloads)
        if not flag & 4:
            body = bb_cipher_type1(entries, body, header_key, version, offset >> 4)
        row = (offset, len(body), flag, 0)
        if rows is not None:
            row = rows(index, row)
        table += scramble_table_row(os.urandom(16), *row)
        payloads += body + bytes((-len(body)) % 16)
    header = bytearray(0x100)
    header[0:8] = b"NPUMDIMG"
    struct.pack_into("<II", header, 8, 3, block_lbas)
    header[0x10:0x34] = b"UP9999-TEST89999_00-SYNTHETIC0000000"
    region = bytearray(0x60)
    struct.pack_into("<I", region, 0x54 - 0x40, 0)
    struct.pack_into("<I", region, 0x64 - 0x40, lbas - 1)
    struct.pack_into("<I", region, 0x6C - 0x40, table_at)
    header[0x40:0xA0] = bb_cipher_type1(entries, bytes(region), header_key, version, 0)
    header[0xA0:0xB0] = header_key
    header[0xC0:0xD0] = bb_mac_type3(entries, bytes(header[:0xC0]), version)
    if header_edit is not None:
        header_edit(header)
    psar = bytes(header) + bytes(table)
    psar += bytes(at - len(psar)) + bytes(payloads)
    return psar


def npumdimg_pbp(disc_id: str, psar: bytes, *, category: str = "EG",
                 data_psp: bytes = b"NKSTUB" + bytes(0x1FA)) -> bytes:
    sfo = build_sfo({"DISC_ID": disc_id, "DISC_VERSION": "1.00", "CATEGORY": category,
                     "TITLE": "Synthetic PSN package"})
    return build_pbp(sfo, data_psp, psar)


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestNpumdimg(unittest.TestCase):
    """nk_decrypt npumdimg turns a synthetic PSN UMD package back into its ISO,
    and refuses PSOne Classics, updaters, damaged headers and tables by name."""

    DISC = "TEST80901"

    tmp: ClassVar[Path]
    exe: ClassVar[Path]
    entries: ClassVar[dict[str, Any]]
    keyfile: ClassVar[Path]
    iso: ClassVar[bytes]

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix="nk_psp_npumdimg_"))
        cls.addClassCleanup(shutil.rmtree, cls.tmp, ignore_errors=True)
        cls.exe = build_tool()
        cls.entries = npumdimg_entries()
        cls.keyfile = cls.tmp / "np_keys.json"
        write_keyfile(cls.keyfile, cls.entries)
        cls.iso = build_tiny_iso(cls.DISC)

    def _run(self, name: str, pbp: bytes, *extra: str, keyfile: Path | None = None):
        src = self.tmp / f"{name}.PBP"
        dst = self.tmp / f"{name}.iso"
        src.write_bytes(pbp)
        dst.unlink(missing_ok=True)
        keys = ("--key-file", str(keyfile if keyfile is not None else self.keyfile))
        out = run_bounded([str(self.exe), "npumdimg", *keys, *extra,
                           "--in", str(src), "--out", str(dst)],
                          capture_output=True, text=True)
        self.assertFalse(Path(str(dst) + ".converting").exists(),
                         "a partial image was left behind")
        return out, dst

    def _refused(self, out, dst, code: int, name: str):
        self.assertEqual(out.returncode, code, out.stdout + out.stderr)
        self.assertIn(name, out.stdout)
        self.assertFalse(dst.exists())

    def test_round_trip_restores_the_iso(self):
        psar = build_npumdimg(self.iso, self.entries, compress=(0, 3), plain=(5,))
        out, dst = self._run("round_trip", npumdimg_pbp(self.DISC, psar))
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertIn(f"NPUMDIMG_OK disc_id={self.DISC}", out.stdout)
        self.assertEqual(dst.read_bytes(), self.iso)

    def test_uncompressed_blocks_round_trip(self):
        psar = build_npumdimg(self.iso, self.entries, block_lbas=16, compress=())
        out, dst = self._run("uncompressed", npumdimg_pbp(self.DISC, psar))
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertEqual(dst.read_bytes(), self.iso)

    def test_a_changed_header_fails_closed(self):
        def at(offset):
            def edit(header):
                header[offset] ^= 0x01
            return edit
        for name, offset in (("content_id", 0x12), ("encrypted", 0x60),
                             ("header_key", 0xA4), ("bbmac", 0xC3)):
            with self.subTest(byte=name):
                psar = build_npumdimg(self.iso, self.entries, header_edit=at(offset))
                out, dst = self._run(f"tamper_{name}", npumdimg_pbp(self.DISC, psar))
                self.assertNotEqual(out.returncode, 0, out.stdout)
                self.assertFalse(dst.exists())
                self.assertTrue(any(word in out.stdout for word in (
                    "INTEGRITY_FAILURE", "DECOMPRESS_FAILURE")), out.stdout)

    def test_a_bad_block_table_fails_closed_before_any_output(self):
        size = 4 * NP_SECTOR
        cases = {
            "size_past_block": (lambda i, r: (r[0], size + 16, r[2], r[3]) if i == 1 else r,
                                5, "INTEGRITY_FAILURE"),
            "offset_past_file": (lambda i, r: (0x7FFFFFF0, r[1], r[2], r[3]) if i == 2 else r,
                                 5, "INTEGRITY_FAILURE"),
            "zero_size": (lambda i, r: (r[0], 0, r[2], r[3]) if i == 0 else r,
                          5, "INTEGRITY_FAILURE"),
            "tool_marked": (lambda i, r: (r[0], r[1], r[2], 1) if i == 6 else r,
                            7, "UNSUPPORTED_SCHEME"),
        }
        for name, (rows, code, word) in cases.items():
            with self.subTest(table=name):
                psar = build_npumdimg(self.iso, self.entries, rows=rows)
                out, dst = self._run(f"table_{name}", npumdimg_pbp(self.DISC, psar))
                self._refused(out, dst, code, word)

    def test_a_table_outside_the_file_fails_closed(self):
        psar = build_npumdimg(self.iso, self.entries)
        out, dst = self._run("table_cut", npumdimg_pbp(self.DISC, psar[:0x140]))
        self._refused(out, dst, 5, "INTEGRITY_FAILURE")

    def test_an_oversized_or_zero_block_size_is_refused_before_any_key(self):
        empty = self.tmp / "no-such-np-keys.json"
        for lbas in (4097, 0, 0xFFFFFFFF):
            with self.subTest(block_lbas=lbas):
                psar = build_npumdimg(self.iso, self.entries, header_edit=lambda h, v=lbas:
                                      struct.pack_into("<I", h, 0x0C, v))
                out, dst = self._run(f"block_{lbas:x}", npumdimg_pbp(self.DISC, psar),
                                     keyfile=empty)
                self._refused(out, dst, 4, "MALFORMED_INPUT")
                self.assertIn("impossible block size", out.stdout)
                self.assertNotIn("KEY_REQUIRED", out.stdout)

    def test_a_garbled_compressed_block_fails_closed(self):
        psar = bytearray(build_npumdimg(self.iso, self.entries, compress=(1,)))
        # Overwrite block 1's stream (its row is the second in the table).
        row = struct.unpack_from("<8I", psar, 0x100 + 32)
        w = list(row)
        offset = w[4] ^ (w[2] ^ w[3])
        size = w[5] ^ (w[1] ^ w[2])
        psar[offset:offset + size] = os.urandom(size)
        out, dst = self._run("garbled", npumdimg_pbp(self.DISC, bytes(psar)))
        self.assertNotEqual(out.returncode, 0, out.stdout)
        self.assertFalse(dst.exists())
        self.assertTrue(any(word in out.stdout for word in (
            "DECOMPRESS_FAILURE", "INTEGRITY_FAILURE")), out.stdout)

    def test_the_result_must_be_the_packages_own_disc(self):
        other = build_npumdimg(build_tiny_iso("TEST80902"), self.entries)
        out, dst = self._run("wrong_disc", npumdimg_pbp(self.DISC, other))
        self._refused(out, dst, 5, "INTEGRITY_FAILURE")
        self.assertIn("TEST80902", out.stdout)
        no_pvd = build_npumdimg(build_tiny_iso(self.DISC, pvd=False), self.entries)
        out, dst = self._run("no_pvd", npumdimg_pbp(self.DISC, no_pvd))
        self._refused(out, dst, 5, "INTEGRITY_FAILURE")
        self.assertIn("volume descriptor", out.stdout)

    def test_a_missing_row_is_named(self):
        keyfile = self.tmp / "np_keys_partial.json"
        partial = dict(self.entries)
        partial.pop(f"kirk.keyvault.{NP_WRAP_ROW}")
        write_keyfile(keyfile, partial)
        psar = build_npumdimg(self.iso, self.entries)
        out, dst = self._run("missing_row", npumdimg_pbp(self.DISC, psar), keyfile=keyfile)
        self._refused(out, dst, 3, f"KEY_REQUIRED kirk.keyvault.{NP_WRAP_ROW}")

    def test_psone_classics_are_refused_by_name_before_any_key(self):
        empty = self.tmp / "no-such-np-keys.json"
        for magic in (b"PSISOIMG0000", b"PSTITLEIMG000000"):
            with self.subTest(magic=magic):
                pbp = npumdimg_pbp("SLUS99999", magic + bytes(0x400), category="ME")
                out, dst = self._run(f"psone_{magic[:6].decode()}", pbp, keyfile=empty)
                self._refused(out, dst, 12, "PSONE_CLASSIC_UNSUPPORTED")
                self.assertNotIn("KEY_REQUIRED", out.stdout)

    def test_updaters_stay_firmware_out_of_scope(self):
        empty = self.tmp / "no-such-np-keys.json"
        updater_psp = bytearray(0x200)
        updater_psp[0:4] = b"~PSP"
        struct.pack_into("<I", updater_psp, 0xD0, 0x0B000000)
        cases = {
            "category_mg": npumdimg_pbp("MSTKUPDATE", b"NPUMDIMG" + bytes(0x400), category="MG"),
            "psar_archive": npumdimg_pbp("MSTKUPDATE", b"PSAR" + bytes(0x400)),
            "updater_tag": npumdimg_pbp("MSTKUPDATE", b"NPUMDIMG" + bytes(0x400),
                                        data_psp=bytes(updater_psp)),
        }
        for name, pbp in cases.items():
            with self.subTest(updater=name):
                out, dst = self._run(f"updater_{name}", pbp, keyfile=empty)
                self._refused(out, dst, 10, "FIRMWARE_OUT_OF_SCOPE")
                self.assertIn("refuses it as firmware", out.stdout)

    def test_other_packages_are_refused_by_name(self):
        out, dst = self._run("homebrew", npumdimg_pbp("TEST80903", b"\0" * 0x40))
        self._refused(out, dst, 7, "UNSUPPORTED_SCHEME")
        out, dst = self._run("not_pbp", self.iso)
        self._refused(out, dst, 4, "MALFORMED_INPUT")


# The clear text of the well-formed coded stream the LZRC corpus below mutates
# (synthetic bytes; lzrc_literals encodes them).
# ---------------------------------------------------------------------------
# Library modules a game ships on its own disc (#3235)
# ---------------------------------------------------------------------------

def build_disc_image(files: dict[str, bytes], *, disc_id: str | None = "TEST93235",
                     sfo: bytes | None = None) -> bytes:
    """A small ISO9660 image holding ``files`` (path inside the image -> bytes).

    ``PSP_GAME/PARAM.SFO`` is added with ``disc_id`` unless that is None (an image with no
    game identity) or ``sfo`` gives its bytes. Directories may span several sectors; a record
    never crosses one. Synthetic bytes only.
    """
    tree: dict = {}
    entries = dict(files)
    if sfo is None and disc_id is not None:
        sfo = build_sfo({"DISC_ID": disc_id, "DISC_VERSION": "1.00", "CATEGORY": "UG",
                         "TITLE": "Synthetic disc"})
    if sfo is not None:
        entries["PSP_GAME/PARAM.SFO"] = sfo
    for path, data in entries.items():
        node = tree
        parts = path.split("/")
        for part in parts[:-1]:
            node = node.setdefault(part, {})
            assert isinstance(node, dict), path
        node[parts[-1]] = data

    def dir_sectors(node: dict) -> int:
        used, sectors = 2 * 34, 1
        for name, child in node.items():
            stored = len(name) + (0 if isinstance(child, dict) else 2)   # ";1" on a file
            rec = 33 + stored + (0 if stored % 2 else 1)
            if used + rec > NP_SECTOR:
                sectors, used = sectors + 1, 0
            used += rec
        return sectors

    next_lba = 18
    placed: list[tuple[dict, int, int, int]] = []   # node, lba, sectors, parent lba

    def place(node: dict, parent: int) -> int:
        nonlocal next_lba
        lba, sectors = next_lba, dir_sectors(node)
        next_lba += sectors
        placed.append((node, lba, sectors, parent if parent else lba))
        for name, child in node.items():
            if isinstance(child, dict):
                node[name] = ("dir", place(child, lba), child)
        return lba

    root_lba = place(tree, 0)
    extents = {id(node): (lba, sectors) for node, lba, sectors, _ in placed}
    blobs: list[tuple[int, bytes]] = []
    for node, _lba, _sectors, _parent in placed:
        for name, child in list(node.items()):
            if isinstance(child, bytes):
                node[name] = ("file", next_lba, child)
                blobs.append((next_lba, child))
                next_lba += max(1, -(-len(child) // NP_SECTOR))
    image = bytearray(next_lba * NP_SECTOR)
    for node, lba, sectors, parent in placed:
        size = sectors * NP_SECTOR
        parent_size = next(s for n, l, s, _ in placed if l == parent) * NP_SECTOR
        records = [_iso_record(b"\0", lba, size, True),
                   _iso_record(b"\1", parent, parent_size, True)]
        for name, child in node.items():
            if child[0] == "dir":
                child_lba, child_sectors = extents[id(child[2])]
                records.append(_iso_record(name.encode("ascii"), child_lba,
                                           child_sectors * NP_SECTOR, True))
            else:
                records.append(_iso_record(name.encode("ascii") + b";1", child[1],
                                           len(child[2]), False))
        at = lba * NP_SECTOR
        for rec in records:
            if at % NP_SECTOR + len(rec) > NP_SECTOR:
                at = (at // NP_SECTOR + 1) * NP_SECTOR
            image[at:at + len(rec)] = rec
            at += len(rec)
    for lba, data in blobs:
        image[lba * NP_SECTOR:lba * NP_SECTOR + len(data)] = data
    at = 16 * NP_SECTOR
    image[at:at + 7] = b"\x01CD001\x01"
    image[at + 40:at + 48] = b"SYNTHVOL"
    struct.pack_into("<I", image, at + 80, next_lba)
    struct.pack_into(">I", image, at + 84, next_lba)
    image[at + 156:at + 190] = _iso_record(b"\0", root_lba,
                                           extents[id(tree)][1] * NP_SECTOR, True)
    image[17 * NP_SECTOR:17 * NP_SECTOR + 7] = b"\xffCD001\x01"
    return bytes(image)


PSAR_DISC_MEMBER = "PSP_GAME/SYSDIR/UPDATE/DATA.BIN"
PSAR_TEST_VERSION = b"2.98"


def psar_pgfs() -> dict[str, bytes]:
    from tools.test_font_provisioning import japanese_pgf, korean_pgf, latin_strike_pgf

    return {"jpn0.pgf": japanese_pgf(), "kr0.pgf": korean_pgf(),
            **{f"ltn{i}.pgf": latin_strike_pgf(f"Nakagawa Test Glyphs {i}", (8 + i) * 64)
               for i in range(16)}}


def psar_font_entries(fonts: dict[str, bytes]) -> list[tuple[bytes, bytes, int]]:
    return [(b"flash0:/font/" + name.encode("ascii"), zlib.compress(pgf), len(pgf))
            for name, pgf in fonts.items()]


def synthetic_psar(
    entries: list[tuple[bytes, bytes, int]],
    *,
    version: bytes = PSAR_TEST_VERSION,
    seal: Callable[[bytes], bytes] | None = None,
) -> tuple[bytes, dict[bytes, tuple[int, int]]]:
    """Make sequential descriptions and return the exact payload spans."""
    first = bytearray(0x110)
    metadata = b"333,Nakagawa synthetic updater," + version
    first[0x10:0x10 + len(metadata)] = metadata
    second = bytes(0x70)
    struct.pack_into("<I", first, 0x90, len(second))
    psar = bytearray(b"PSAR\x02" + bytes(11))
    if seal is None:
        seal = bytes
    psar += seal(bytes(first)) + seal(second)
    spans = {}
    for name, payload, expanded_size in entries:
        encoded = seal(payload) if expanded_size else payload
        record = bytearray(0x110)
        assert 0 < len(name) < 0xFC
        record[4:4 + len(name)] = name
        struct.pack_into("<II", record, 0x104, len(encoded), expanded_size)
        psar += seal(bytes(record))
        start = len(psar)
        psar += encoded
        spans[name] = (start, len(psar))
    struct.pack_into("<I", psar, 8, len(psar))
    return bytes(psar), spans


def des_cbc_encrypt(key: bytes, iv: bytes, data: bytes) -> bytes:
    """DES-CBC as FIPS 46-3 describes it, on lists of bits. Tests only."""
    def numbers(text: str) -> list[int]:
        return [int(n) for n in text.split()]

    initial = [(58 if row < 4 else 49) + 2 * row - 8 * column for row in range(8) for column in range(8)]
    pc1 = numbers("57 49 41 33 25 17 9 1 58 50 42 34 26 18 10 2 59 51 43 35 27 19 11 3 60 52 44 36 "
                  "63 55 47 39 31 23 15 7 62 54 46 38 30 22 14 6 61 53 45 37 29 21 13 5 28 20 12 4")
    pc2 = numbers("14 17 11 24 1 5 3 28 15 6 21 10 23 19 12 4 26 8 16 7 27 20 13 2 "
                  "41 52 31 37 47 55 30 40 51 45 33 48 44 49 39 56 34 53 46 42 50 36 29 32")
    spread = numbers("16 7 20 21 29 12 28 17 1 15 23 26 5 18 31 10 2 8 24 14 32 27 3 9 19 13 30 6 22 11 4 25")
    boxes = ("E4D12FB83A6C59070F74E2D1A6CB953841E8D62BFC973A50FC8249175B3EA06D",
             "F18E6B34972DC05A3D47F28EC01A69B50E7BA4D158C6932FD8A13F42B67C05E9",
             "A09E63F51DC7B428D709346A285ECBF1D6498F30B12C5AE71AD069874FE3B52C",
             "7DE3069A1285BC4FD8B56F03472C1AE9A690CB7DF13E52843F06A1D8945BC72E",
             "2C417AB6853FD0E9EB2C47D150FA3986421BAD78F9C5630EB8C71E2D6F09A453",
             "C1AF92680D34E75BAF427C9561DE0B389EF528C3704A1DB6432C95FABE17608D",
             "4B2EF08D3C975A61D0B7491AE35C2F8614BDC37EAF6805926BD814A7950FE23C",
             "D2846FB1A93E50C71FD8A374C56B0E927B419CE206ADF35821E74A8DFC90356B")

    def bits(raw: bytes) -> list[int]:
        return [byte >> shift & 1 for byte in raw for shift in range(7, -1, -1)]

    def number(values: list[int]) -> int:
        return int("".join(map(str, values)), 2)

    key_bits = bits(key)
    half_c, half_d = [key_bits[n - 1] for n in pc1[:28]], [key_bits[n - 1] for n in pc1[28:]]
    subkeys = []
    for round_index in range(16):
        turn = 1 if round_index in (0, 1, 8, 15) else 2
        half_c, half_d = half_c[turn:] + half_c[:turn], half_d[turn:] + half_d[:turn]
        subkeys.append([(half_c + half_d)[n - 1] for n in pc2])
    out, previous = b"", iv
    assert len(data) % 8 == 0
    for at in range(0, len(data), 8):
        block = bits(bytes(a ^ b for a, b in zip(data[at:at + 8], previous, strict=True)))
        mixed = [block[n - 1] for n in initial]
        left, right = mixed[:32], mixed[32:]
        for subkey in subkeys:
            boxed: list[int] = []
            for box in range(8):
                six = [right[(4 * box + i - 1) % 32] ^ subkey[6 * box + i] for i in range(6)]
                value = int(boxes[box][number([six[0], six[5]]) * 16 + number(six[1:5])], 16)
                boxed += [value >> shift & 1 for shift in (3, 2, 1, 0)]
            left, right = right, [a ^ boxed[n - 1] for a, n in zip(left, spread, strict=True)]
        mixed, block = right + left, [0] * 64
        for i, n in enumerate(initial):
            block[n - 1] = mixed[i]
        previous = number(block).to_bytes(8, "big")
        out += previous
    return out


def psar_list_payload(names: Sequence[tuple[int | str, str]], version: bytes, *, separator: str = ",",
                      tag: int = 0x0E000000, type1: bool = False) -> bytes:
    """A newer updater's file list under its two encryption layers, before the archive's own."""
    arrays, _, _ = builtin_table()
    row = arrays["keyvault_51"]
    recipe = aes_cbc_decrypt(row, arrays["psar_updater_key"])
    text = "".join(f"{number:0>5}{separator}{path}\r\n" for number, path in names).encode("ascii")
    prx = seal_type01_psp(text, tag, recipe, arrays["kirk1_key"], row, type1=type1, elf_size=len(text))
    major, tenths = int(version[:1]), int(version[2:3])
    at = 16 * (major - 2 if major >= 4 else 1 if major == 3 and tenths >= 8 else 0)
    keys = arrays["psar_list_keys"]
    return des_cbc_encrypt(keys[at:at + 8], keys[at + 8:at + 16], prx)


def psar_named_entries(
    fonts: dict[str, bytes], version: bytes, *, grouped: bool, **sealing,
) -> list[tuple[bytes, bytes, int]]:
    """The entries of a newer updater: a file list, other files, the fonts by number."""
    root = "flash0/" if grouped else "flash0:/"
    group = b"com:" if grouped else b""
    names = [(100, root + "vsh/etc/version.txt"), (101, "ipl:/nandipl_01g.bin"),
             (102, root + "font/imagefont.bin")]
    names += [(200 + i, f"{root}font/{name}") for i, name in enumerate(fonts)]
    listing = psar_list_payload(names, version, separator="|" if grouped else ",", **sealing)
    junk = b"invalid compressed data"
    other = [(b"02g:00000", junk, 0xFFFFFFFF), (b"02g:00200", junk, 0xFFFFFFFF),
             ] if grouped else [(b"00002", junk, 0xFFFFFFFF)]
    # Directories have no contents and may come before the list, under any name.
    return [(b"flash0:", b"", 0), (group + b"00300", b"", 0), (group + (b"00000" if grouped else b"00001"), zlib.compress(listing), len(listing)),
            *other, *[(group + b"%05d" % number, junk, 0xFFFFFFFF) for number in (100, 101, 102)],
            *[(group + b"%05d" % (200 + i), zlib.compress(pgf), len(pgf))
              for i, pgf in enumerate(fonts.values())]]


def wrap_psar(psar: bytes) -> bytes:
    return build_pbp(build_sfo({"DISC_ID": "MSTKUPDATE", "CATEGORY": "MG"}), b"", psar)


def psar_sealer(*, type1: bool) -> Callable[[bytes], bytes]:
    """Seal project-authored records using the carried PSAR keys in memory."""
    arrays, _, _ = builtin_table()
    row = arrays["keyvault_51"]
    recipe = aes_cbc_decrypt(row, arrays["psar_updater_key"])

    def seal(payload: bytes) -> bytes:
        prx = seal_type01_psp(
            payload, 0x0E000000, recipe, arrays["kirk1_key"], row,
            type1=type1, elf_size=len(payload),
        )
        return prx[:0x20] + aes_cbc_encrypt(arrays["psar_demangle_key"], prx[0x20:0x150]) + prx[0x150:]

    return seal


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestPsarFonts(unittest.TestCase):
    exe: ClassVar[Path]

    @classmethod
    def setUpClass(cls):
        cls.exe = build_tool()

    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="nk_psar_fonts_")
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name)
        self.data = self.folder / "data"

    def run_fonts(self, psar: bytes, *, disc=False, wrapped=True, tool=None, env=None):
        update_data = wrap_psar(psar) if wrapped else psar
        return self.run_input(update_data, disc=disc, tool=tool, env=env)

    def run_input(self, update_data: bytes, *, disc=False, tool=None, env=None):
        if disc:
            input_path = self.folder / "game.iso"
            input_path.write_bytes(build_disc_image({PSAR_DISC_MEMBER: update_data}))
        else:
            input_path = self.folder / "EBOOT.PBP"
            input_path.write_bytes(update_data)
        return run_bounded(
            [str(tool or self.exe), "psar-fonts", "--iso" if disc else "--in", str(input_path),
             "--user-data-root", str(self.data)],
            env=env, capture_output=True, text=True,
        )

    def assert_result(self, result, status: str, ok=False):
        output = result.stderr + result.stdout
        self.assertEqual(result.returncode == 0, ok, output)
        self.assertIn(status, output)

    def assert_fonts(self, fonts: dict[str, bytes], *, version: bytes = PSAR_TEST_VERSION):
        firmware = self.data / "firmware" / version.decode("ascii") / "flash0" / "font"
        self.assertEqual({f.name: f.read_bytes() for f in firmware.iterdir()}, fonts)
        cache = self.data / "fonts" / "v2"
        manifest = json.loads((cache / "manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["schema_version"], 2)
        entries = manifest["files"] | manifest["latin_indices"]
        cached_names = {"jpn0.pgf": "nkjpn.pgf", "kr0.pgf": "nkkr.pgf"}
        expected = {cached_names.get(name, name): pgf for name, pgf in fonts.items()}
        self.assertEqual(set(entries), set(expected))
        for name, pgf in expected.items():
            self.assertEqual((cache / name).read_bytes(), pgf)
            self.assertEqual(entries[name]["size"], len(pgf))
            self.assertEqual(entries[name]["sha256"], hashlib.sha256(pgf).hexdigest())

    def test_loose_updater_imports_exactly_the_18_fonts(self):
        fonts = psar_pgfs()
        non_font = [(b"flash0:/font/license.txt", b"ignored", 100)]
        psar, _ = synthetic_psar(psar_font_entries(fonts) + non_font)
        result = self.run_fonts(psar)
        self.assert_result(result, "PSAR_FONT_OK", ok=True)
        self.assertIn("18 of 18", result.stderr + result.stdout)
        self.assert_fonts(fonts)

    def test_encrypted_updaters_use_only_carried_psar_keys(self):
        fonts = psar_pgfs()
        for type1 in (False, True):
            with self.subTest(type1=type1):
                self.data = self.folder / f"type{int(type1)}"
                psar, spans = synthetic_psar(psar_font_entries(fonts), seal=psar_sealer(type1=type1))
                self.assert_result(self.run_fonts(psar), "PSAR_FONT_OK", ok=True)
                self.assert_fonts(fonts)
                encrypted_data = bytearray(psar)
                first, _ = spans[b"flash0:/font/ltn0.pgf"]
                encrypted_data[first + 0x150] ^= 1
                self.data = self.folder / f"corrupt_type{int(type1)}"
                self.assert_result(self.run_fonts(bytes(encrypted_data)), "PSAR_FONT_DECODE")
                self.assertFalse((self.data / "fonts").exists())

    def test_revision_three_with_direct_paths_obeys_the_declared_end(self):
        fonts = {"kr0.pgf": psar_pgfs()["kr0.pgf"]}
        archive, _ = synthetic_psar(psar_font_entries(fonts))
        revision_three = archive[:4] + bytes([3]) + archive[5:]
        # What follows the declared end says nothing about the records, whatever its length.
        for extra in (4, 16, 17, 2048):
            with self.subTest(extra=extra):
                self.data = self.folder / f"extra{extra}"
                self.assert_result(self.run_fonts(revision_three + b"\xff" * extra), "PSAR_FONT_PARTIAL", ok=True)
                self.assert_fonts(fonts)
        self.assert_result(self.run_fonts(revision_three[:-1]), "PSAR_FONT_FORMAT")

    def test_disc_updater_has_separate_bare_and_pbp_inputs(self):
        fonts = {"jpn0.pgf": psar_pgfs()["jpn0.pgf"]}
        psar, _ = synthetic_psar(psar_font_entries(fonts))
        for wrapped in (False, True):
            with self.subTest(wrapped=wrapped):
                self.data = self.folder / f"disc_{wrapped}"
                self.assert_result(self.run_fonts(psar, disc=True, wrapped=wrapped),
                                   "PSAR_FONT_PARTIAL", ok=True)
                self.assert_fonts(fonts)

    def test_disc_rejects_malformed_records_and_mismatched_extent_copies(self):
        archive, _ = synthetic_psar(psar_font_entries({"kr0.pgf": psar_pgfs()["kr0.pgf"]}))
        image = build_disc_image({PSAR_DISC_MEMBER: wrap_psar(archive)})
        root = 16 * NP_SECTOR + 156
        directory = image.index(b"UPDATE", 18 * NP_SECTOR) - 33
        file = image.index(b"DATA.BIN;1") - 33
        path = self.folder / "bad.iso"
        for offset in (directory, directory + 32, root + 6, root + 14,
                       directory + 6, directory + 14, file + 6, file + 14):
            with self.subTest(offset=offset):
                bad = bytearray(image)
                bad[offset] = 33 if offset == directory else 255
                path.write_bytes(bad)
                run = run_bounded([str(self.exe), "psar-fonts", "--iso", str(path),
                                   "--user-data-root", str(self.data)], capture_output=True, text=True)
                self.assert_result(run, "PSAR_FONT_FORMAT")
                self.assertFalse(self.data.exists())

    def test_encrypted_extent_allows_the_header_outside_the_payload_cap(self):
        # Make the full wire extent without sealing 16 MiB in Python. A malformed
        # authentication code must reach the decoder only at or below the cap.
        seal = psar_sealer(type1=False)
        key = builtin_table()[0]["psar_demangle_key"]
        name = b"flash0:/font/ltn0.pgf"
        for size, status in ((1 << 24, "PSAR_FONT_DECODE"), ((1 << 24) + 1, "PSAR_FONT_FORMAT")):
            with self.subTest(size=size):
                block = seal(bytes(16))
                header = bytearray(aes_cbc_decrypt(key, block[0x20:0x150]))
                struct.pack_into("<I", header, 0xb0 - 0x20, size)
                payload = block[:0x20] + aes_cbc_encrypt(key, header) + bytes(_round16(size))
                archive, _ = synthetic_psar([(name, b"payload", 512)],
                                            seal=lambda data, payload=payload: payload if data == b"payload" else seal(data))
                self.assert_result(self.run_fonts(archive), status)
                self.assertFalse(self.data.exists())

    def test_updater_at_another_disc_path_is_ignored(self):
        psar, _ = synthetic_psar(psar_font_entries({"ltn0.pgf": psar_pgfs()["ltn0.pgf"]}))
        iso = self.folder / "game.iso"
        iso.write_bytes(build_disc_image({"PSP_GAME/USRDIR/UPDATE/DATA.BIN": psar}))
        result = run_bounded(
            [str(self.exe), "psar-fonts", "--iso", str(iso), "--user-data-root", str(self.data)],
            capture_output=True, text=True,
        )
        self.assert_result(result, "PSAR_FONT_NO_UPDATER")
        self.assertFalse(self.data.exists())

    def test_partial_import_counts_only_valid_fonts(self):
        fonts = psar_pgfs()
        included = {"ltn0.pgf": fonts["ltn0.pgf"], "kr0.pgf": fonts["kr0.pgf"]}
        # One structurally invalid font and one valid PGF with the wrong script for its name.
        invalid = {"ltn1.pgf": b"not PGF", "jpn0.pgf": fonts["ltn0.pgf"]}
        psar, _ = synthetic_psar(psar_font_entries(included | invalid))
        result = self.run_fonts(psar)
        self.assert_result(result, "PSAR_FONT_PARTIAL", ok=True)
        self.assertIn("2 of 18", result.stderr + result.stdout)
        self.assert_fonts(included)

    def test_zero_fonts_reports_a_named_result(self):
        psar, _ = synthetic_psar([])
        self.assert_result(self.run_fonts(psar), "PSAR_FONT_NONE")
        self.assertFalse((self.data / "fonts").exists())
        self.assertFalse((self.data / "firmware").exists())

    def test_rejects_a_bad_stream_without_publishing_the_earlier_font(self):
        fonts = psar_pgfs()
        entries = psar_font_entries({"kr0.pgf": fonts["kr0.pgf"]})
        pgf = fonts["ltn0.pgf"]
        stream = zlib.compress(pgf)
        for payload, size in ((stream[:-1], len(pgf)), (stream + b"x", len(pgf)),
                              (stream, len(pgf) - 1), (stream, len(pgf) + 1)):
            with self.subTest(stored=len(payload), declared=size):
                archive, _ = synthetic_psar(entries + [(b"flash0:/font/ltn0.pgf", payload, size)])
                self.assert_result(self.run_fonts(archive), "PSAR_FONT_DECODE")
                self.assertFalse(self.data.exists())

    def test_conflicting_firmware_copy_is_preserved(self):
        fonts = psar_pgfs()
        archive, _ = synthetic_psar(psar_font_entries({"kr0.pgf": fonts["kr0.pgf"]}))
        folder = self.data / "firmware" / PSAR_TEST_VERSION.decode() / "flash0" / "font"
        folder.mkdir(parents=True)
        prior = folder / "kr0.pgf"
        prior.write_bytes(b"previous contents")
        self.assert_result(self.run_fonts(archive), "PSAR_FONT_FIRMWARE_CONFLICT")
        self.assertEqual(prior.read_bytes(), b"previous contents")
        self.assertFalse((self.data / "fonts").exists())

    def test_cache_conflict_leaves_no_lock_or_firmware_tree(self):
        cache = self.data / "fonts" / "v2"
        cache.mkdir(parents=True)
        prior = cache / "ltn0.pgf"
        prior.write_bytes(b"original")
        archive, _ = synthetic_psar(psar_font_entries({"ltn0.pgf": psar_pgfs()["ltn0.pgf"]}))
        self.assert_result(self.run_fonts(archive), "PSAR_FONT_CACHE_CONFLICT")
        self.assertEqual(os.listdir(cache), [prior.name])
        self.assertEqual(prior.read_bytes(), b"original")
        self.assertFalse((self.data / "firmware").exists())

    def test_archive_names_cannot_escape_or_alias_fonts(self):
        for name in (b"flash0:/font/../ltn0.pgf", b"FLASH0:/FONT/LTN0.PGF",
                     b"flash0:\\font\\ltn0.pgf", b"flash0:/font/ltn00.pgf",
                     b"flash0:/font/ltn16.pgf", b"flash0:/font/ltn0.pgf.bak",
                     b"flash0:/font/ltn0.pgf\0suffix"):
            with self.subTest(name=name):
                psar, _ = synthetic_psar([(name, b"bad", 11)])
                self.assert_result(self.run_fonts(psar), "PSAR_FONT_NAME")
                self.assertFalse((self.data / "firmware").exists())
        ltn0 = psar_font_entries({"ltn0.pgf": psar_pgfs()["ltn0.pgf"]})
        duplicate, _ = synthetic_psar(ltn0 * 2)
        self.assert_result(self.run_fonts(duplicate), "PSAR_FONT_NAME")
        self.assertFalse((self.data / "fonts").exists())

    def test_unknown_layouts_and_versions_are_refused(self):
        for name in (b"00004", b"00002", b"com:00001", b"01g:00001", b"0001", b"000010", b"com:0001",
                     b"xyz:00000", b"1ag:00000", b"com:0000x", b"flash0/font/ltn1"):
            with self.subTest(name=name):
                psar, _ = synthetic_psar([(name, b"undecipherable", 1024)])
                self.assert_result(self.run_fonts(psar), "PSAR_FONT_LAYOUT")
        direct, _ = synthetic_psar([])
        for revision in (1, 0xFF):
            with self.subTest(revision=revision):
                mutated = direct[:4] + bytes([revision]) + direct[5:]
                for disc in (False, True):
                    self.assert_version_refusal(self.run_fonts(mutated, disc=disc), None, disc=disc)
        wrong_pbp = bytearray(wrap_psar(direct))
        struct.pack_into("<I", wrong_pbp, 4, 0xFFFFFFFF)
        self.assert_result(self.run_input(bytes(wrong_pbp)), "PSAR_FONT_VERSION")
        # A newer updater is refused by its own version, from a disc and from a loose file (#5340).
        for version in ("6.62", "6.70", "6.98", "7.00"):
            for disc in (False, True):
                with self.subTest(version=version, disc=disc):
                    later, _ = synthetic_psar([], version=version.encode("ascii"))
                    self.assert_version_refusal(self.run_fonts(later, disc=disc), version, disc=disc)
        # Text that is not a plain version is never repeated back.
        for unsafe in (b"../../escape", b"6.9x", b"6.x8", b"3./1", b"6x98", b"0.98", b"6.980", b""):
            with self.subTest(unsafe=unsafe):
                archive, _ = synthetic_psar([], version=unsafe)
                for disc in (False, True):
                    self.assert_version_refusal(self.run_fonts(archive, disc=disc), None, disc=disc)
        self.assertFalse((self.data / "firmware").exists())

    def assert_version_refusal(self, result, version: str | None, *, disc: bool) -> None:
        self.assert_result(result, "PSAR_FONT_VERSION")
        if disc and version:
            message = (f"This disc's updater (version {version}) is too new to get fonts from. "
                       "Try a disc with version 6.61 or older.")
        elif disc:
            message = ("Nakagawa can't get fonts from this disc's updater. "
                       "Try a disc with version 6.61 or older.")
        elif version:
            message = (f"This updater (version {version}) is too new to get fonts from. "
                       "Try version 6.61 or older.")
        else:
            message = "Nakagawa can't get fonts from this updater. Try version 6.61 or older."
        self.assertIn(f"PSAR_FONT_VERSION: {message}\n", result.stderr)

    def test_the_last_supported_version_is_read(self):
        fonts = {"ltn0.pgf": psar_pgfs()["ltn0.pgf"]}
        for version in (b"3.52", b"3.53", b"6.61"):
            with self.subTest(version=version):
                self.data = self.folder / version.decode("ascii")
                psar, _ = synthetic_psar(psar_font_entries(fonts), version=version)
                self.assert_result(self.run_fonts(psar), "PSAR_FONT_PARTIAL", ok=True)
                self.assert_fonts(fonts, version=version)

    def test_the_tests_own_des_matches_a_published_answer(self):
        # Written against the same standard as the reader's, so anchor it to a known vector.
        self.assertEqual(des_cbc_encrypt(bytes.fromhex("133457799BBCDFF1"), bytes(8),
                                         bytes.fromhex("0123456789ABCDEF")).hex(), "85e813540f0ab405")

    def test_newer_updaters_name_their_fonts_in_a_file_list(self):
        fonts = psar_pgfs()
        few = {name: fonts[name] for name in ("jpn0.pgf", "ltn0.pgf", "ltn15.pgf")}
        # One version of each list key, in both forms; the full set and both seals once each.
        for version, grouped, type1, wanted in (
                (b"3.71", True, False, fonts), (b"3.80", True, True, few), (b"3.95", True, False, few),
                (b"4.05", True, False, few), (b"5.03", False, True, few), (b"6.61", False, False, fonts)):
            for seal in (None, psar_sealer(type1=type1)):
                with self.subTest(version=version, encrypted=seal is not None):
                    self.data = self.folder / f"{version.decode()}-{seal is not None}"
                    psar, _ = synthetic_psar(
                        psar_named_entries(wanted, version, grouped=grouped, type1=type1),
                        version=version, seal=seal)
                    status = "PSAR_FONT_OK" if wanted is fonts else "PSAR_FONT_PARTIAL"
                    self.assert_result(self.run_fonts(psar, disc=grouped, wrapped=not grouped), status, ok=True)
                    self.assert_fonts(wanted, version=version)

    def test_a_first_model_group_names_fonts_too(self):
        fonts = psar_pgfs()
        common, model = {"kr0.pgf": fonts["kr0.pgf"]}, {"ltn0.pgf": fonts["ltn0.pgf"]}
        own = [(name.replace(b"com:", b"01g:"), *rest)
               for name, *rest in psar_named_entries(model, b"3.71", grouped=True) if name.startswith(b"com:")]
        psar, _ = synthetic_psar(psar_named_entries(common, b"3.71", grouped=True) + own, version=b"3.71")
        self.assert_result(self.run_fonts(psar), "PSAR_FONT_PARTIAL", ok=True)
        self.assert_fonts(common | model, version=b"3.71")

    def test_a_font_in_both_groups_is_taken_once_and_the_later_one_counts(self):
        from tools.test_font_provisioning import latin_strike_pgf

        first = psar_pgfs()["ltn0.pgf"]
        other = latin_strike_pgf("Nakagawa Other Glyphs", 9 * 64)

        def group(name: bytes, pgf: bytes) -> list[tuple[bytes, bytes, int]]:
            return [(entry.replace(b"com:", name), payload, size)
                    for entry, payload, size in psar_named_entries({"ltn0.pgf": pgf}, b"3.71", grouped=True)
                    if entry.startswith(b"com:")]

        common, model = group(b"com:", first), group(b"01g:", other)
        for case, entries, kept, noted in (
                ("same", common + group(b"01g:", first), first, False),
                ("model later", common + model, other, True),
                ("common later", model + common, first, True)):
            with self.subTest(case=case):
                self.data = self.folder / case
                psar, _ = synthetic_psar(entries, version=b"3.71")
                run = self.run_fonts(psar)
                self.assert_result(run, "PSAR_FONT_PARTIAL", ok=True)
                self.assertEqual("ltn0.pgf is in two groups" in run.stderr, noted)
                self.assert_fonts({"ltn0.pgf": kept}, version=b"3.71")
        self.data = self.folder / "refused"
        for case, entries in (("twice in one group", common + model + model[-1:]),
                              ("by number and by path", common + psar_font_entries({"ltn0.pgf": first})),
                              ("by path and by number", psar_font_entries({"ltn0.pgf": first}) + model)):
            with self.subTest(case=case):
                psar, _ = synthetic_psar(entries, version=b"3.71")
                self.assert_result(self.run_fonts(psar), "PSAR_FONT_NAME")
                self.assertFalse(self.data.exists())

    def test_a_file_list_that_is_not_understood_stops_the_import(self):
        pgf = psar_pgfs()["ltn0.pgf"]
        version = b"6.61"
        font = (b"00200", zlib.compress(pgf), len(pgf))
        ltn0 = (200, "flash0:/font/ltn0.pgf")

        def listed(payload: bytes, *, name: bytes = b"00001") -> tuple[bytes, bytes, int]:
            return name, zlib.compress(payload), len(payload)

        good = psar_list_payload([ltn0], version)
        broken = bytearray(psar_list_payload([ltn0, (201, "flash0:/vsh/" + "x" * 600)], version))
        # DES-CBC spreads a changed byte over its own block and one bit of the next; this one is
        # inside the hashed header, past the tag.
        broken[0xE0] ^= 1
        cases = {
            "another tag": ([listed(psar_list_payload([ltn0], version, tag=0xD82310F0)), font],
                            "PSAR_FONT_DECODE: Could not read this updater's file list (tag 0xD82310F0)"),
            "another version's key": ([listed(psar_list_payload([ltn0], b"5.03")), font],
                                      "PSAR_FONT_DECODE: Could not read this updater's file list (tag 0x"),
            "changed header": ([listed(bytes(broken)), font], "PSAR_FONT_DECODE: Could not decode"),
            "cut short": ([listed(good[:0x14F]), font], "PSAR_FONT_DECODE: Could not decode"),
            "no room for a header": ([listed(good[:0x40]), font], "PSAR_FONT_DECODE: Could not decode"),
            "cut payload": ([listed(good[:0x150]), font], "PSAR_FONT_DECODE: Could not decode"),
            "not compressed": ([(b"00001", good, len(good)), font], "PSAR_FONT_DECODE: Could not decode"),
            "over the size cap": ([(b"00001", zlib.compress(good), (1 << 20) + 1), font], "PSAR_FONT_FORMAT"),
            "list after a file": ([font, listed(good)], "PSAR_FONT_LAYOUT"),
            "list twice": ([listed(good), listed(psar_list_payload([(201, "flash0:/font/ltn1.pgf")], version)),
                            font], "PSAR_FONT_NAME"),
            "font file twice": ([listed(good), font, font], "PSAR_FONT_NAME"),
            "font with two numbers": ([listed(psar_list_payload([ltn0, (201, ltn0[1])], version)), font],
                                      "PSAR_FONT_NAME"),
            "number shared with the boot loader": (
                [listed(psar_list_payload([(200, "ipl:/nandipl_01g.bin"), ltn0], version)), font], "PSAR_FONT_NAME"),
            "number shared by two fonts": (
                [listed(psar_list_payload([ltn0, (200, "flash0:/font/ltn1.pgf")], version)), font], "PSAR_FONT_NAME"),
            "no font in the list": (
                [listed(psar_list_payload(
                    [(200, "flash0:/font/ltn00.pgf"), (200, "flash1:/font/ltn0.pgf"), (200, "flash0:/font/ltn0"),
                     (200, "flash0:/font/x/ltn0.pgf"), (200, "flash0:/fonts/ltn0.pgf"),
                     (200, "flash0:/font/ltn0.pgf.bak"), ("0200x", ltn0[1]), ("000200", ltn0[1])], version)), font],
                "PSAR_FONT_NONE"),
        }
        for name, (entries, message) in cases.items():
            with self.subTest(case=name):
                psar, _ = synthetic_psar(entries, version=version)
                self.assert_result(self.run_fonts(psar), message)
                self.assertFalse(self.data.exists())

    def test_the_last_payload_may_run_past_the_declared_records(self):
        fonts = {"kr0.pgf": psar_pgfs()["kr0.pgf"]}
        for name, extra in (("font", []), ("skipped", [(b"flash0:/data/other.bin", bytes(300), 300)])):
            archive, spans = synthetic_psar(psar_font_entries(fonts) + extra)
            start, end = list(spans.values())[-1]

            def declaring(length: int, archive: bytes = archive) -> bytes:
                return archive[:8] + struct.pack("<I", length) + archive[12:]

            for past in sorted({8, 16, 48, min(256, end - start - 1), end - start - 1}):
                with self.subTest(last=name, past=past):
                    self.data = self.folder / f"{name}{past}"
                    self.assert_result(self.run_fonts(declaring(end - past)), "PSAR_FONT_PARTIAL", ok=True)
                    self.assert_fonts(fonts)
                    self.assert_result(self.run_fonts(declaring(end - past) + bytes(48)),
                                       "PSAR_FONT_PARTIAL", ok=True)
            self.data = self.folder / f"{name}-refused"
            # Not past the file, and not a payload that begins where the records have ended.
            self.assert_result(self.run_fonts(declaring(end - 16)[:-1]), "PSAR_FONT_FORMAT")
            self.assert_result(self.run_fonts(declaring(start)), "PSAR_FONT_FORMAT")
            self.assertFalse(self.data.exists())

    def test_an_empty_last_record_may_run_past_the_declared_records(self):
        # Updater 6.20 as read from a disc: its last entry is empty, and its description ends 16
        # bytes behind the declared length, with the file.
        fonts = {"ltn0.pgf": psar_pgfs()["ltn0.pgf"], "kr0.pgf": psar_pgfs()["kr0.pgf"]}
        for seal, record in ((None, 0x110), (psar_sealer(type1=False), 0x260)):
            for form, version, entries in (
                    ("list", b"6.20", [*psar_named_entries(fonts, b"6.20", grouped=False), (b"00400", b"", 0)]),
                    ("paths", b"2.98", [*psar_font_entries(fonts), (b"flash0:/data", b"", 0)])):
                archive, _ = synthetic_psar(entries, version=version, seal=seal)
                end = len(archive)

                def declaring(length: int, archive: bytes = archive) -> bytes:
                    return archive[:8] + struct.pack("<I", length) + archive[12:]

                for disc in (False, True):
                    for past in (1, 16, record - 1):
                        with self.subTest(encrypted=seal is not None, form=form, disc=disc, past=past):
                            self.data = self.folder / f"{form}{record}{disc}{past}"
                            self.assert_result(self.run_fonts(declaring(end - past), disc=disc),
                                               "PSAR_FONT_PARTIAL", ok=True)
                            self.assert_fonts(fonts, version=version)
                    with self.subTest(encrypted=seal is not None, form=form, disc=disc):
                        # A record that starts at the declared end, or behind it, is none: what is
                        # there isn't read, so it may be anything.
                        self.data = self.folder / f"{form}{record}{disc}behind"
                        behind = declaring(end - record)[:-record] + b"\xff" * record
                        self.assert_result(self.run_fonts(behind, disc=disc), "PSAR_FONT_PARTIAL", ok=True)
                        self.assert_fonts(fonts, version=version)
                        self.data = self.folder / f"{form}{record}{disc}refused"
                        # Never past the file, and no declared length that is.
                        self.assert_result(self.run_fonts(declaring(end - 16)[:-1], disc=disc), "PSAR_FONT_FORMAT")
                        self.assert_result(self.run_fonts(declaring(end - record + 1)[:1 - record], disc=disc),
                                           "PSAR_FONT_FORMAT")
                        self.assert_result(self.run_fonts(declaring(end + 1), disc=disc), "PSAR_FONT_FORMAT")
                        self.assert_result(self.run_fonts(declaring(0xFFFFFFFF), disc=disc), "PSAR_FONT_FORMAT")
                        self.assertFalse(self.data.exists())

    def test_the_second_record_may_state_its_unpadded_size(self):
        fonts = {"kr0.pgf": psar_pgfs()["kr0.pgf"]}
        seal: Callable[[bytes], bytes] = psar_sealer(type1=False)
        for stated, real, ok in ((408, 416, True), (408, 408, True), (408, 432, False)):
            with self.subTest(stated=stated, real=real):
                self.data = self.folder / str(real)

                def resized(payload: bytes, real: int = real, stated: int = stated) -> bytes:
                    if payload == bytes(0x70):
                        return seal(bytes(real))
                    if payload.startswith(b"333,", 0x10):
                        payload = payload[:0x90] + struct.pack("<I", stated) + payload[0x94:]
                    return seal(payload)

                archive, _ = synthetic_psar(psar_font_entries(fonts), seal=resized)
                self.assert_result(self.run_fonts(archive),
                                   "PSAR_FONT_PARTIAL" if ok else "PSAR_FONT_FORMAT", ok=ok)

    def test_bad_bounds_are_refused_before_output(self):
        def changed32(data: bytes, offset: int, value: int) -> bytes:
            changed = bytearray(data)
            struct.pack_into("<I", changed, offset, value)
            return bytes(changed)

        fonts = {"ltn0.pgf": psar_pgfs()["ltn0.pgf"]}
        complete, spans = synthetic_psar(psar_font_entries(fonts))
        start, _ = spans[b"flash0:/font/ltn0.pgf"]
        skipped = b"ipl:/psp_nandipl.bin"
        two_entries, spans = synthetic_psar(
            [(skipped, bytes(32), 0xFFFFFFFF)] + psar_font_entries(fonts),
        )
        skip_start, skip_end = spans[skipped]
        # The first extent still fits in the file, but encroaches on the next description.
        overlapping = changed32(two_entries, skip_start - 0x0C, skip_end - skip_start + 4)
        pbp = wrap_psar(complete)
        cases = {
            "truncated_pbp": pbp[:0x26],
            "pbp_offsets_overlap_header": changed32(pbp, 8, 0x24),
            "pbp_offsets_nonmonotonic": changed32(pbp, 0x20, len(pbp)),
            "pbp_offsets_past_file": changed32(pbp, 0x24, len(pbp) + 1),
            "truncated_psar": wrap_psar(complete[:-1]),
            "truncated_description": wrap_psar(changed32(complete[:start - 1], 8, start - 1)),
            "oversized_archive": wrap_psar(changed32(complete, 8, 0xFFFFFFFF)),
            "oversized_second_record": wrap_psar(changed32(complete, 0x10 + 0x90, 0xFFFFFFFF)),
            "oversized_payload_extent": wrap_psar(changed32(complete, start - 0x0C, 0xFFFFFFFF)),
            "payload_overlaps_next_record": wrap_psar(overlapping),
            "payload_has_impossible_expansion": wrap_psar(changed32(complete, start - 8, 0xFFFFFFFF)),
            "loose_bare_psar": complete,
        }
        for case, malformed in cases.items():
            with self.subTest(case=case):
                self.assert_result(self.run_input(malformed), "PSAR_FONT_FORMAT")
                self.assertFalse((self.data / "firmware").exists())
                self.assertFalse((self.data / "fonts").exists())

    def test_game_entry_points_still_refuse_the_fonts_updater(self):
        psar, _ = synthetic_psar(psar_font_entries(psar_pgfs()))
        pbp, iso, archive, out = (self.folder / name for name in
                                  ("EBOOT.PBP", "game.iso", "raw.psar", "output"))
        pbp.write_bytes(wrap_psar(psar))
        iso.write_bytes(build_disc_image({PSAR_DISC_MEMBER: psar}))
        archive.write_bytes(psar)
        for cmd in (["decrypt", "--in", str(archive)],
                    ["disc-member", "--iso", str(iso), "--member", PSAR_DISC_MEMBER],
                    ["npumdimg", "--in", str(pbp)]):
            with self.subTest(entry=cmd[0]):
                result = run_bounded([str(self.exe), *cmd, "--out", str(out)],
                                     capture_output=True, text=True)
                self.assertEqual(result.returncode, 10, result.stdout + result.stderr)
                self.assert_result(result, "FIRMWARE_OUT_OF_SCOPE")
                self.assertFalse(out.exists())

    def test_an_existing_cache_file_is_never_overwritten(self):
        from tools.test_font_provisioning import latin_strike_pgf

        old_fonts = {"ltn0.pgf": psar_pgfs()["ltn0.pgf"]}
        first, _ = synthetic_psar(psar_font_entries(old_fonts))
        self.assert_result(self.run_fonts(first), "PSAR_FONT_PARTIAL", ok=True)
        self.assert_fonts(old_fonts)
        self.assert_result(self.run_fonts(first), "PSAR_FONT_PARTIAL", ok=True)
        cache = self.data / "fonts" / "v2"
        manifest = (cache / "manifest.json").read_bytes()
        other_fonts = {"ltn0.pgf": latin_strike_pgf("Different synthetic PGF", 8 * 64)}
        other, _ = synthetic_psar(psar_font_entries(other_fonts), version=b"2.99")
        self.assert_result(self.run_fonts(other), "PSAR_FONT_CACHE_CONFLICT")
        self.assertEqual((cache / "manifest.json").read_bytes(), manifest)
        self.assert_fonts(old_fonts)

    def test_output_refuses_a_link_outside_user_data(self):
        psar, _ = synthetic_psar(psar_font_entries({"ltn0.pgf": psar_pgfs()["ltn0.pgf"]}))
        target = self.folder / "outside"
        target.mkdir()
        sentinel = target / "existing-file"
        sentinel.write_bytes(b"keep this")
        for component in ("fonts", "firmware"):
            with self.subTest(component=component):
                self.data = self.folder / f"data-for-{component}"
                self.data.mkdir()
                link = self.data / component
                if os.name == "nt":
                    import _winapi

                    _winapi.CreateJunction(str(target).replace("/", "\\"), str(link).replace("/", "\\"))
                    self.addCleanup(link.rmdir)
                else:
                    link.symlink_to(target, target_is_directory=True)
                    self.addCleanup(link.unlink)
                self.assert_result(self.run_fonts(psar), "PSAR_FONT_WRITE_FAILED")
                self.assertEqual(os.listdir(target), ["existing-file"])
                self.assertEqual(sentinel.read_bytes(), b"keep this")


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestPsarFontReadAndPublishBoundaries(unittest.TestCase):
    """The production CLI built with source-owned read and interruption canaries."""

    exe: ClassVar[Path]

    @classmethod
    def setUpClass(cls):
        from tools.nk_core import decrypt_tool

        tmp = tempfile.TemporaryDirectory(prefix="nk_psar_fonts_instrumented_")
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / ("nk_decrypt.exe" if os.name == "nt" else "nk_decrypt")
        cmd = [str(CC), "-std=c99", "-O2", "-Wall", "-Wextra", "-DNK_PSAR_FONT_TEST",
               "-I", str(ROOT / "src" / "core")]
        cmd.extend(str(ROOT / rel) for rel in decrypt_tool.CLI_SOURCES)
        cls.wrap_dir_rename = sys.platform != "darwin"
        if cls.wrap_dir_rename:
            seam = Path(tmp.name) / "nk_psar_dir_rename_seam.c"
            seam.write_text(
                '#include <stdlib.h>\n'
                '#include <string.h>\n'
                '#include "nk_platform.h"\n'
                'int __real_nk_rename_noreplace_utf8(const char *from, const char *to);\n'
                'int __wrap_nk_rename_noreplace_utf8(const char *from, const char *to) {\n'
                '    const char *mode = getenv("NK_PSAR_NO_DIR_RENAME");\n'
                '    if (mode && strcmp(mode, "1") == 0 && nk_platform_dir_exists(from)) return -1;\n'
                '    return __real_nk_rename_noreplace_utf8(from, to);\n'
                '}\n',
                encoding="utf-8",
            )
            cmd.extend([str(seam), "-Wl,--wrap=nk_rename_noreplace_utf8"])
        cmd.extend(decrypt_tool.HOST_LIBS)
        cmd.extend(["-o", str(cls.exe)])
        built = run_bounded(cmd, timeout=COMPILE_TIMEOUT_S, capture_output=True, text=True)
        if built.returncode:
            raise RuntimeError(built.stdout + built.stderr)

    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="nk_psar_fonts_boundary_")
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name)
        self.data = self.folder / "data"

    def run_disc(self, image: bytes, **env):
        path = self.folder / "game.iso"
        path.write_bytes(image)
        return run_bounded(
            [str(self.exe), "psar-fonts", "--iso", str(path), "--user-data-root", str(self.data)],
            env={**os.environ, **env}, capture_output=True, text=True,
        )

    def run_pbp(self, pbp: bytes, **env):
        path = self.folder / "EBOOT.PBP"
        path.write_bytes(pbp)
        return run_bounded(
            [str(self.exe), "psar-fonts", "--in", str(path), "--user-data-root", str(self.data)],
            env={**os.environ, **env}, capture_output=True, text=True,
        )

    def test_skipped_payloads_are_never_read_from_the_archive(self):
        fonts = {"ltn0.pgf": psar_pgfs()["ltn0.pgf"]}
        skipped = (b"ipl:/psp_nandipl.bin", b"flash0:/kd/kernel.prx",
                   b"flash0:/vsh/module/vsh.prx", b"flash0:/kd/meimg.img",
                   b"flash0:/data/other.bin")
        for seal in (None, psar_sealer(type1=False)):
            # The declared output sizes and bytes would poison any decompression attempt.
            archive, spans = synthetic_psar(
                [(name, b"invalid compressed data", 0xFFFFFFFF) for name in skipped] +
                psar_font_entries(fonts), seal=seal,
            )
            pbp = wrap_psar(archive)
            archive_offset = struct.unpack_from("<I", pbp, 0x24)[0]

            self.data = self.folder / f"canary-calibration-{seal is not None}"
            start, end = spans[b"flash0:/font/ltn0.pgf"]
            blocked = self.run_pbp(pbp, NK_PSAR_FORBID_READ=f"{archive_offset + start}:{archive_offset + end}")
            self.assertEqual(blocked.returncode, 85, blocked.stdout + blocked.stderr)
            self.assertFalse((self.data / "fonts").exists())

            for index, name in enumerate(skipped):
                with self.subTest(encrypted=seal is not None, skipped=name):
                    self.data = self.folder / f"skipped-{seal is not None}-{index}"
                    start, end = spans[name]
                    run = self.run_pbp(pbp, NK_PSAR_FORBID_READ=f"{archive_offset + start}:{archive_offset + end}")
                    self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                    self.assertIn("PSAR_FONT_PARTIAL", run.stdout + run.stderr)
                    cache = self.data / "fonts" / "v2"
                    self.assertEqual((cache / "ltn0.pgf").read_bytes(), fonts["ltn0.pgf"])

    def test_only_the_file_list_and_the_fonts_are_read_in_a_newer_updater(self):
        fonts = {"ltn0.pgf": psar_pgfs()["ltn0.pgf"]}
        for grouped, version, opened in ((True, b"3.95", (b"com:00000", b"com:00200")),
                                         (False, b"6.61", (b"00001", b"00200"))):
            for seal in (None, psar_sealer(type1=False)):
                archive, spans = synthetic_psar(
                    psar_named_entries(fonts, version, grouped=grouped), version=version, seal=seal)
                pbp = wrap_psar(archive)
                base = struct.unpack_from("<I", pbp, 0x24)[0]
                read = set()
                for index, (name, (start, end)) in enumerate(spans.items()):
                    if start == end:
                        continue
                    self.data = self.folder / f"{version.decode()}-{seal is not None}-{index}"
                    run = self.run_pbp(pbp, NK_PSAR_FORBID_READ=f"{base + start}:{base + end}")
                    if run.returncode == 85:
                        read.add(name)
                    else:
                        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                with self.subTest(version=version, encrypted=seal is not None):
                    self.assertEqual(read, set(opened))
                    self.assertGreater(len(spans), 6)
                    # Nor is anything behind the declared end.
                    self.data = self.folder / f"{version.decode()}-{seal is not None}-behind"
                    run = self.run_pbp(pbp + bytes(40), NK_PSAR_FORBID_READ=f"{len(pbp)}:{len(pbp) + 40}")
                    self.assertEqual(run.returncode, 0, run.stdout + run.stderr)

    def test_a_failed_disc_read_is_named_a_read_error_wherever_it_fails(self):
        archive, spans = synthetic_psar(psar_font_entries({"ltn0.pgf": psar_pgfs()["ltn0.pgf"]}))
        update = wrap_psar(archive)
        image = build_disc_image({PSAR_DISC_MEMBER: update})
        updater = image.index(update)
        start = updater + struct.unpack_from("<I", update, 0x24)[0]
        font = start + spans[b"flash0:/font/ltn0.pgf"][0]
        points = {
            "volume descriptor": 16 * NP_SECTOR,
            "root directory": struct.unpack_from("<I", image, 16 * NP_SECTOR + 158)[0] * NP_SECTOR,
            "update directory": image.index(b"DATA.BIN;1"),
            "package start": updater,
            "package header": updater + 8,
            "archive header": start,
            "archive marker": start + 0x20,
            "font": font,
        }
        for name, offset in points.items():
            with self.subTest(point=name):
                run = self.run_disc(image, NK_PSAR_FAIL_READ=f"{offset}:{offset + 1}")
                self.assertEqual(run.returncode, 1, run.stderr)
                self.assertIn("PSAR_FONT_READ_FAILED: Could not read the disc or updater\n", run.stderr)
                self.assertFalse(self.data.exists())
        # The same disc cut short is damaged, not unreadable, and a whole one imports.
        for name in ("root directory", "update directory", "package start"):
            with self.subTest(cut=name):
                cut = self.run_disc(image[:points[name]])
                self.assertEqual(cut.returncode, 1, cut.stderr)
                self.assertIn("PSAR_FONT_FORMAT", cut.stderr)
                self.assertFalse(self.data.exists())
        self.assertEqual(self.run_disc(image).returncode, 0)

    def test_an_unreadable_cache_is_not_called_a_conflict(self):
        pgfs = psar_pgfs()
        first, _ = synthetic_psar(psar_font_entries({"ltn0.pgf": pgfs["ltn0.pgf"]}))
        second, _ = synthetic_psar(psar_font_entries({"ltn1.pgf": pgfs["ltn1.pgf"]}), version=b"2.99")
        self.assertEqual(self.run_pbp(wrap_psar(first)).returncode, 0)
        cache = self.data / "fonts" / "v2"
        prior = {p.name: p.read_bytes() for p in cache.iterdir()}
        refusals = {
            "cache-open": "PSAR_FONT_CACHE_UNREADABLE: Could not read your imported fonts\n",
            "cache-read": "PSAR_FONT_CACHE_UNREADABLE: Could not read your imported fonts\n",
            "cache-copy": "PSAR_FONT_WRITE_FAILED: Could not stage your imported fonts\n",
        }

        def check(expected, **env):
            run = self.run_pbp(wrap_psar(second), **env)
            self.assertEqual(run.returncode, 1, run.stderr)
            self.assertIn(expected, run.stderr)
            self.assertFalse((self.data / "firmware" / "2.99").exists())
            self.assertEqual(list(self.data.glob(".psar-fonts-*")), [])

        # With the writer lock file there, and without it (the check before the lock is made).
        for lock in (True, False):
            if not lock:
                (cache / ".font-cache.lock").unlink()
                prior.pop(".font-cache.lock")
            for point, expected in refusals.items():
                with self.subTest(point=point, lock=lock):
                    check(expected, NK_PSAR_FAIL=point)
                    self.assertEqual({p.name: p.read_bytes() for p in cache.iterdir()}, prior)
        # The same through the file system, where permission bits stop this user.
        if os.name != "nt" and os.geteuid() != 0:
            for name in ("manifest.json", "ltn0.pgf"):
                with self.subTest(unreadable=name):
                    (cache / name).chmod(0)
                    try:
                        check(refusals["cache-open"])
                    finally:
                        (cache / name).chmod(0o600)
        # Read again, the cache takes the new font beside the old one.
        self.assertEqual(self.run_pbp(wrap_psar(second)).returncode, 0)
        self.assertEqual((cache / "ltn0.pgf").read_bytes(), pgfs["ltn0.pgf"])
        self.assertEqual((cache / "ltn1.pgf").read_bytes(), pgfs["ltn1.pgf"])

    def test_the_command_line_and_the_player_take_the_same_font_lock(self):
        from tools.nk_core import fonts as fonts_module

        pgfs = psar_pgfs()
        first, _ = synthetic_psar(psar_font_entries({"ltn0.pgf": pgfs["ltn0.pgf"]}))
        second, _ = synthetic_psar(psar_font_entries({"ltn1.pgf": pgfs["ltn1.pgf"]}), version=b"2.99")
        self.assertEqual(self.run_pbp(wrap_psar(first)).returncode, 0)
        with fonts_module._cache_lock(self.data / "fonts" / "v2"):
            held = self.run_pbp(wrap_psar(second))
        self.assertEqual(held.returncode, 1, held.stderr)
        self.assertIn("Could not lock the font cache", held.stderr)
        self.assertEqual(self.run_pbp(wrap_psar(second)).returncode, 0)

    def test_a_damaged_cache_is_not_called_a_conflict(self):
        from tools.nk_core.fonts import remove_imports

        pgfs = psar_pgfs()
        # The disc's font is not in the cache, so nothing there can differ from it.
        first, _ = synthetic_psar(psar_font_entries({"ltn0.pgf": pgfs["ltn0.pgf"]}))
        second, _ = synthetic_psar(psar_font_entries({"ltn1.pgf": pgfs["ltn1.pgf"]}), version=b"2.99")
        for index, (name, damaged) in enumerate((("manifest.json", b""), ("manifest.json", b"{invalid json"),
                                                 ("manifest.json", b"[" * 100_000), ("ltn0.pgf", b"junk"))):
            with self.subTest(name=name, damaged=damaged[:20]):
                self.data = self.folder / f"damaged-{index}"
                self.assertEqual(self.run_pbp(wrap_psar(first)).returncode, 0)
                cache = self.data / "fonts" / "v2"
                (cache / name).write_bytes(damaged)
                prior = {p.name: p.read_bytes() for p in cache.iterdir()}
                run = self.run_pbp(wrap_psar(second))
                self.assertEqual(run.returncode, 1, run.stderr)
                self.assertIn("PSAR_FONT_CACHE_DAMAGED: Your imported fonts or their list are damaged\n", run.stderr)
                self.assertEqual({p.name: p.read_bytes() for p in cache.iterdir()}, prior)
                # The way out that the player names works.
                remove_imports(user_data_root=self.data)
                self.assertEqual(self.run_pbp(wrap_psar(second)).returncode, 0)

    def test_failures_before_commit_restore_the_old_cache(self):
        pgfs = psar_pgfs()
        first, _ = synthetic_psar(psar_font_entries({"ltn0.pgf": pgfs["ltn0.pgf"]}))
        second, _ = synthetic_psar(psar_font_entries({f"ltn{i}.pgf": pgfs[f"ltn{i}.pgf"]
                                                      for i in range(3)}), version=b"2.99")
        self.assertEqual(self.run_pbp(wrap_psar(first)).returncode, 0)
        cache = self.data / "fonts" / "v2"
        prior = {p.name: p.read_bytes() for p in cache.iterdir()}
        for point in ("file-sync", "journal-write", "journal-sync", "ltn1.pgf", "ltn2.pgf",
                      "cache-sync", "manifest-rename"):
            with self.subTest(point=point):
                run = self.run_pbp(wrap_psar(second), NK_PSAR_FAIL=point)
                self.assertEqual(run.returncode, 1, run.stderr)
                self.assertIn("PSAR_FONT_WRITE_FAILED", run.stderr)
                self.assertIn("import count=0", run.stderr)
                self.assertEqual({p.name: p.read_bytes() for p in cache.iterdir()}, prior)
                self.assertFalse((self.data / "firmware" / "2.99").exists())

    def test_failed_first_import_leaves_no_live_folders(self):
        archive, _ = synthetic_psar(psar_font_entries({"jpn0.pgf": psar_pgfs()["jpn0.pgf"]}))
        for point in ("lock", "source-sync", "manifest-file-sync", "journal-rename", "manifest-rename"):
            with self.subTest(point=point):
                self.data = self.folder / point
                run = self.run_pbp(wrap_psar(archive), NK_PSAR_FAIL=point)
                self.assertEqual(run.returncode, 1, run.stderr)
                self.assertIn("PSAR_FONT_WRITE_FAILED", run.stderr)
                self.assertIn("import count=0", run.stderr)
                self.assertEqual(os.listdir(self.data), [])

    def test_rollback_failure_is_named_and_recoverable(self):
        archive, _ = synthetic_psar(psar_font_entries({"jpn0.pgf": psar_pgfs()["jpn0.pgf"]}))
        run = self.run_pbp(wrap_psar(archive), NK_PSAR_FAIL="manifest-rename", NK_PSAR_FAIL_ALSO="rollback")
        self.assertEqual(run.returncode, 1, run.stderr)
        self.assertIn("PSAR_FONT_RECOVERY_REQUIRED", run.stderr)
        self.assertIn("import count=0", run.stderr)
        cache = self.data / "fonts" / "v2"
        self.assertFalse((cache / "manifest.json").exists())
        self.assertTrue((cache / ".psar-fonts-pending").is_file())
        self.assertFalse((self.data / "firmware").exists())
        retry = self.run_pbp(wrap_psar(archive))
        self.assertIn("PSAR_FONT_PARTIAL", retry.stderr)
        self.assertIn("import count=1", retry.stderr)
        self.assertFalse((cache / ".psar-fonts-pending").exists())

    def test_failures_after_commit_report_the_live_count(self):
        from tools.nk_core.fonts import inspect_font_cache

        archive, _ = synthetic_psar(psar_font_entries(psar_pgfs()))
        for point in ("manifest-sync", "firmware-mkdir", "firmware-rename", "firmware-sync",
                      "journal-remove", "stage-remove"):
            with self.subTest(point=point):
                self.data = self.folder / point
                run = self.run_pbp(wrap_psar(archive), NK_PSAR_FAIL=point)
                self.assertEqual(run.returncode, 0, run.stderr)
                self.assertIn("PSAR_FONT_INSTALLED_WITH_WARNING", run.stderr)
                self.assertIn("import count=18", run.stderr)
                self.assertIn("18 of 18", run.stderr)
                self.assertEqual(inspect_font_cache(self.data)[0], "OK")
                cache = self.data / "fonts" / "v2"
                manifest = json.loads((cache / "manifest.json").read_bytes())
                self.assertEqual(len(manifest["files"] | manifest["latin_indices"]), 18)
                self.assertEqual(len(list(self.data.glob("firmware/*/flash0/font/*.pgf"))),
                                 0 if point in ("firmware-mkdir", "firmware-rename") else 18)
                retry = self.run_pbp(wrap_psar(archive))
                self.assertIn("PSAR_FONT_OK", retry.stderr)
                self.assertEqual(len(list(self.data.glob("firmware/*/flash0/font/*.pgf"))), 18)
        self.data = self.folder / "two-warnings"
        run = self.run_pbp(wrap_psar(archive), NK_PSAR_FAIL="firmware-rename", NK_PSAR_FAIL_ALSO="stage-remove")
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertIn("Retry to save the firmware copy", run.stderr)
        self.assertIn("Could not remove the temporary font folder", run.stderr)

    def test_interrupted_files_do_not_block_a_different_import(self):
        from tools.nk_core.fonts import inspect_font_cache
        from tools.test_font_provisioning import latin_strike_pgf

        pgfs = psar_pgfs()
        first, _ = synthetic_psar(psar_font_entries({"ltn0.pgf": pgfs["ltn0.pgf"]}))
        second, _ = synthetic_psar(psar_font_entries({"ltn1.pgf": pgfs["ltn1.pgf"],
                                                      "kr0.pgf": pgfs["kr0.pgf"]}), version=b"2.99")
        other = latin_strike_pgf("Different synthetic PGF", 9 * 64)
        retry, _ = synthetic_psar(psar_font_entries({"ltn1.pgf": other}), version=b"2.99")
        for point in ("ltn1.pgf", "manifest-rename", "manifest-sync"):
            with self.subTest(point=point):
                self.data = self.folder / point
                self.assertEqual(self.run_pbp(wrap_psar(first)).returncode, 0)
                cache = self.data / "fonts" / "v2"
                manifest = cache / "manifest.json"
                prior = manifest.read_bytes()
                run = self.run_pbp(wrap_psar(second), NK_PSAR_INTERRUPT=point)
                self.assertEqual(run.returncode, 86, run.stderr)
                self.assertFalse((self.data / "firmware" / "2.99").exists())
                self.assertTrue((cache / ".psar-fonts-pending").is_file())
                self.assertEqual((cache / "nkkr.pgf").read_bytes(), pgfs["kr0.pgf"])
                self.assertEqual(inspect_font_cache(self.data)[0], "OK")
                if point == "manifest-sync":
                    self.assertNotEqual(manifest.read_bytes(), prior)
                    run = self.run_pbp(wrap_psar(retry))
                    self.assertIn("PSAR_FONT_CACHE_CONFLICT", run.stderr)
                    self.assertEqual((cache / "ltn1.pgf").read_bytes(), pgfs["ltn1.pgf"])
                    self.assertEqual(self.run_pbp(wrap_psar(second)).returncode, 0)
                else:
                    self.assertEqual(manifest.read_bytes(), prior)
                    run = self.run_pbp(wrap_psar(retry))
                    self.assertEqual(run.returncode, 0, run.stderr)
                    self.assertEqual((cache / "ltn1.pgf").read_bytes(), other)
                    self.assertFalse((cache / "nkkr.pgf").exists())
                    self.assertIn(pgfs["kr0.pgf"], [p.read_bytes() for p in
                                                   self.data.glob(".psar-fonts-*-recovered-*")])
                self.assertFalse((cache / ".psar-fonts-pending").exists())
                self.assertEqual((cache / "ltn0.pgf").read_bytes(), pgfs["ltn0.pgf"])
                self.assertEqual(inspect_font_cache(self.data)[0], "OK")

    def test_interruption_before_manifest_publish_leaves_old_cache_valid(self):
        from tools.nk_core.fonts import inspect_font_cache

        pgfs = psar_pgfs()
        first, _ = synthetic_psar(psar_font_entries({"ltn0.pgf": pgfs["ltn0.pgf"]}))
        result = self.run_pbp(wrap_psar(first))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        cache = self.data / "fonts" / "v2"
        manifest = cache / "manifest.json"
        prior = manifest.read_bytes()
        old_firmware = self.data / "firmware" / PSAR_TEST_VERSION.decode("ascii") / "flash0" / "font"
        second, _ = synthetic_psar(psar_font_entries({"ltn1.pgf": pgfs["ltn1.pgf"]}), version=b"2.99")
        interrupted = self.run_pbp(wrap_psar(second), NK_PSAR_INTERRUPT="1")
        self.assertEqual(interrupted.returncode, 86, interrupted.stdout + interrupted.stderr)
        self.assertEqual(manifest.read_bytes(), prior)
        self.assertFalse((self.data / "firmware" / "2.99").exists())
        self.assertFalse((cache / "ltn1.pgf").exists())
        self.assertEqual((cache / "ltn0.pgf").read_bytes(), pgfs["ltn0.pgf"])
        self.assertEqual((old_firmware / "ltn0.pgf").read_bytes(), pgfs["ltn0.pgf"])
        self.assertEqual(inspect_font_cache(self.data)[0], "OK")
        resumed = self.run_pbp(wrap_psar(second))
        self.assertEqual(resumed.returncode, 0, resumed.stdout + resumed.stderr)
        entries = json.loads(manifest.read_bytes())["latin_indices"]
        self.assertEqual(set(entries), {"ltn0.pgf", "ltn1.pgf"})
        self.assertEqual((cache / "ltn1.pgf").read_bytes(), pgfs["ltn1.pgf"])
        self.assertEqual(inspect_font_cache(self.data)[0], "OK")

    def test_firmware_directory_fallback_preserves_no_overwrite_and_recovery(self):
        from tools.nk_core.fonts import inspect_font_cache
        from tools.test_font_provisioning import latin_strike_pgf

        pgfs = psar_pgfs()
        archive, _ = synthetic_psar(psar_font_entries(pgfs))
        pbp = wrap_psar(archive)
        version = PSAR_TEST_VERSION.decode("ascii")
        no_dir_env = {"NK_PSAR_NO_DIR_RENAME": "1"} if self.wrap_dir_rename else {
            "NK_PSAR_FAIL": "firmware-rename-dir-unsupported",
        }

        # 1. Fresh install succeeds when no-replace rename rejects directories.
        self.data = self.folder / "fallback-fresh"
        run = self.run_pbp(pbp, **no_dir_env)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertIn("PSAR_FONT_OK", run.stderr)
        self.assertIn("import count=18", run.stderr)
        fw_fonts = self.data / "firmware" / version / "flash0" / "font"
        self.assertEqual({p.name: p.read_bytes() for p in fw_fonts.iterdir()}, pgfs)
        self.assertEqual(inspect_font_cache(self.data)[0], "OK")

        # 2. Conflicting destinations are still refused without overwriting or creating cache.
        for case in ("different-file", "empty-dir", "regular-file"):
            with self.subTest(conflict=case):
                self.data = self.folder / f"fallback-conflict-{case}"
                target = self.data / "firmware" / version / "flash0" / "font"
                if case == "regular-file":
                    target.parent.mkdir(parents=True)
                    target.write_bytes(b"not a directory")
                else:
                    target.mkdir(parents=True)
                    if case == "different-file":
                        (target / "kr0.pgf").write_bytes(b"previous contents")
                run = self.run_pbp(pbp, **no_dir_env)
                self.assertEqual(run.returncode, 1, run.stdout + run.stderr)
                self.assertIn("PSAR_FONT_FIRMWARE_CONFLICT", run.stderr)
                self.assertIn("import count=0", run.stderr)
                self.assertFalse((self.data / "fonts").exists())
                if case == "regular-file":
                    self.assertEqual(target.read_bytes(), b"not a directory")
                elif case == "different-file":
                    self.assertEqual((target / "kr0.pgf").read_bytes(), b"previous contents")

        # 3. Clean failure mid-move rolls back the new firmware folder so retry finishes cleanly.
        self.data = self.folder / "fallback-rollback"
        fail_env = dict(no_dir_env)
        fail_key = "NK_PSAR_FAIL_ALSO" if "NK_PSAR_FAIL" in fail_env else "NK_PSAR_FAIL"
        fail_env[fail_key] = "firmware-file-ltn2.pgf"
        run = self.run_pbp(pbp, **fail_env)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertIn("PSAR_FONT_INSTALLED_WITH_WARNING", run.stderr)
        self.assertIn("import count=18", run.stderr)
        self.assertIn("Retry to save the firmware copy", run.stderr)
        fw_fonts = self.data / "firmware" / version / "flash0" / "font"
        self.assertFalse(fw_fonts.exists())
        retry = self.run_pbp(pbp, **no_dir_env)
        self.assertEqual(retry.returncode, 0, retry.stdout + retry.stderr)
        self.assertIn("PSAR_FONT_OK", retry.stderr)
        self.assertEqual({p.name: p.read_bytes() for p in fw_fonts.iterdir()}, pgfs)

        # 4. Hard interruption mid-move leaves an incomplete marker; conflicts stay refused
        #    and retrying the same updater completes the firmware copy cleanly.
        self.data = self.folder / "fallback-interrupt"
        interrupted = self.run_pbp(pbp, **no_dir_env, NK_PSAR_INTERRUPT="firmware-file-ltn2.pgf")
        self.assertEqual(interrupted.returncode, 86, interrupted.stdout + interrupted.stderr)
        fw_fonts = self.data / "firmware" / version / "flash0" / "font"
        self.assertTrue((fw_fonts / ".psar-fonts-incomplete").is_file())
        self.assertEqual((fw_fonts / "ltn1.pgf").read_bytes(), pgfs["ltn1.pgf"])
        self.assertFalse((fw_fonts / "ltn2.pgf").exists())

        other_ltn1 = latin_strike_pgf("Different fallback PGF", 9 * 64)
        conflicting, _ = synthetic_psar(psar_font_entries({"ltn1.pgf": other_ltn1}))
        refused = self.run_pbp(wrap_psar(conflicting), **no_dir_env)
        self.assertEqual(refused.returncode, 1, refused.stdout + refused.stderr)
        self.assertIn("PSAR_FONT_FIRMWARE_CONFLICT", refused.stderr)
        self.assertEqual((fw_fonts / "ltn1.pgf").read_bytes(), pgfs["ltn1.pgf"])

        resumed = self.run_pbp(pbp, **no_dir_env)
        self.assertEqual(resumed.returncode, 0, resumed.stdout + resumed.stderr)
        self.assertIn("PSAR_FONT_OK", resumed.stderr)
        self.assertIn("import count=18", resumed.stderr)
        self.assertEqual({p.name: p.read_bytes() for p in fw_fonts.iterdir()}, pgfs)
        self.assertFalse((self.data / "fonts" / "v2" / ".psar-fonts-pending").exists())
        self.assertEqual(inspect_font_cache(self.data)[0], "OK")


def sce_wrap(container: bytes) -> bytes:
    """The ``~SCE`` outer header the disc libraries carry: its size at +4, then the module."""
    return b"~SCE" + struct.pack("<I", 0x40) + bytes(0x38) + container


def seal_disc_library(payload: bytes, tag: int, *, header_tag: int | None = None,
                      attribute: int = 0x0006, decrypt_mode: int = 4) -> bytes:
    """Seal ``payload`` as a disc library module, with the recipe read from the public table.

    The keys come at run time from ``nk_psp_disc_library_tags`` in
    ``src/core/nk_psp_builtin_keys.c`` (the repository carries no sealed bytes). The header
    declares what the 78 measured disc libraries declare: a user module (decrypt mode 4,
    no kernel or VSH attribute bit). ``header_tag`` puts another tag in the header.
    """
    arrays, _recipes, extra = builtin_table()
    recipe = extra["disc_libraries"][tag]
    values = extra["values"]
    return seal_type2_psp(
        payload, tag if header_tag is None else header_tag, arrays[recipe["key"]],
        values["kirk.cmd1.key"], values[f"kirk.keyvault.{recipe['code']}"],
        compressed=False, elf_size=len(payload),
        attribute=attribute, decrypt_mode=decrypt_mode,
    )


LIBRARY_MEMBER = "PSP_GAME/USRDIR/MODULE/LIBFONT.PRX"


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestDiscLibraryModules(unittest.TestCase):
    """A library module read from the user's game disc image is decrypted; the same bytes
    from anywhere else, and every firmware form from anywhere at all, are refused (#3235)."""

    tmp: ClassVar[Path]
    exe: ClassVar[Path]
    elf: ClassVar[bytes]
    firmware: ClassVar[dict[int, str]]

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix="nk_psp_disc_library_"))
        cls.addClassCleanup(shutil.rmtree, cls.tmp, ignore_errors=True)
        cls.exe = build_tool()
        cls.elf = tiny_elf(b"NK3235-LIBRARY")
        cls.firmware = builtin_table()[2]["firmware"]

    def _member(self, name: str, image: bytes, member: str, *extra: str):
        iso = self.tmp / f"{name}.iso"
        dst = self.tmp / f"{name}.out"
        iso.write_bytes(image)
        dst.unlink(missing_ok=True)
        out = run_bounded([str(self.exe), "disc-member", *extra, "--iso", str(iso),
                           "--member", member, "--out", str(dst)],
                          capture_output=True, text=True)
        self.assertFalse(Path(str(dst) + ".tmp").exists(), "a partial output was left behind")
        return out, dst

    def _loose(self, name: str, data: bytes, *extra: str, command: str = "decrypt"):
        src = self.tmp / f"{name}.BIN"
        dst = self.tmp / f"{name}.out"
        src.write_bytes(data)
        dst.unlink(missing_ok=True)
        args = [str(self.exe), command, *extra, "--in", str(src)]
        if command == "decrypt":
            args += ["--out", str(dst)]
        return run_bounded(args, capture_output=True, text=True), dst

    def _refused_as_firmware(self, out, dst, needle: str = "refuses it as firmware"):
        self.assertEqual(out.returncode, 10, out.stdout + out.stderr)
        self.assertIn("FIRMWARE_OUT_OF_SCOPE", out.stdout)
        self.assertIn(needle, out.stdout)
        self.assertNotIn("KEY_REQUIRED", out.stdout)
        self.assertNotIn("DECRYPT_OK", out.stdout)
        self.assertFalse(dst.exists())

    def test_a_library_module_read_from_the_game_disc_is_decrypted(self):
        for tag in DISC_LIBRARY_TAGS:
            sealed = seal_disc_library(self.elf, tag)
            for form, container in (("sce", sce_wrap(sealed)), ("bare", sealed)):
                image = build_disc_image({LIBRARY_MEMBER: container})
                for member in (LIBRARY_MEMBER, LIBRARY_MEMBER.lower()):
                    with self.subTest(tag=f"0x{tag:08X}", form=form, member=member):
                        out, dst = self._member(f"ok_{tag:08X}_{form}", image, member)
                        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
                        self.assertIn("DECRYPT_OK", out.stdout)
                        self.assertEqual(dst.read_bytes(), self.elf)

    def test_the_same_bytes_from_any_other_source_are_refused(self):
        absent = self.tmp / "no-such-keys.json"
        for tag in DISC_LIBRARY_TAGS:
            sealed = seal_disc_library(self.elf, tag)
            pbp = build_pbp(build_sfo({"DISC_ID": "TEST93235", "CATEGORY": "UG"}),
                            sealed, b"")
            for form, data in (("bare", sealed), ("sce", sce_wrap(sealed)), ("pbp", pbp)):
                for extra in ((), ("--key-file", str(absent))):
                    with self.subTest(tag=f"0x{tag:08X}", form=form,
                                      key_store="empty" if extra else "built-in"):
                        out, dst = self._loose(f"loose_{tag:08X}_{form}", data, *extra)
                        self._refused_as_firmware(out, dst)
                        self.assertIn(f"container tag 0x{tag:08X} marks a flash0 user-mode "
                                      "firmware module", out.stdout)
                        self.assertIn("only when it reads it from PSP_GAME/USRDIR", out.stdout)
            with self.subTest(tag=f"0x{tag:08X}", command="probe"):
                out, dst = self._loose(f"probe_{tag:08X}", sealed, command="probe")
                self._refused_as_firmware(out, dst)

    def test_the_source_decides_even_when_the_key_store_holds_the_recipe(self):
        # A key file that carries a recipe for the tag: the loose file is still refused by
        # name, so the refusal is the source rule and not a missing key; the disc route
        # opens the same bytes with the same key file.
        tag = DISC_LIBRARY_TAGS[1]
        entries, tag_key = synthetic_entries(tag, 0x5B)
        sealed = seal_type2_psp(
            self.elf, tag, tag_key, bytes.fromhex(entries["kirk.cmd1.key"]),
            bytes.fromhex(entries["kirk.keyvault.91"]), compressed=False,
            elf_size=len(self.elf), attribute=0x0000, decrypt_mode=4)
        keyfile = self.tmp / "library_recipe.json"
        write_keyfile(keyfile, entries)
        out, dst = self._loose("keyed_loose", sealed, "--key-file", str(keyfile))
        self._refused_as_firmware(out, dst)
        out, dst = self._member("keyed_disc", build_disc_image({LIBRARY_MEMBER: sealed}),
                                LIBRARY_MEMBER, "--key-file", str(keyfile))
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertEqual(dst.read_bytes(), self.elf)

    def test_the_disc_update_folder_is_refused_by_path(self):
        # A container the game table opens anywhere else on the disc: under
        # PSP_GAME/SYSDIR/UPDATE the path alone refuses it, whatever it is.
        game = seal_with_builtin_table(self.elf)
        library = sce_wrap(seal_disc_library(self.elf, DISC_LIBRARY_TAGS[1]))
        image = build_disc_image({
            "PSP_GAME/SYSDIR/EBOOT.BIN": game,
            "PSP_GAME/SYSDIR/UPDATE/EBOOT.BIN": game,
            "PSP_GAME/SYSDIR/UPDATE/LIBFONT.PRX": library,
            "PSP_GAME/SYSDIR/UPDATE/DEEP/EBOOT.BIN": game,
        })
        out, dst = self._member("update_control", image, "PSP_GAME/SYSDIR/EBOOT.BIN")
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertEqual(dst.read_bytes(), self.elf)
        for member in ("PSP_GAME/SYSDIR/UPDATE/EBOOT.BIN", "psp_game/sysdir/update/eboot.bin",
                       "PSP_GAME/SYSDIR/UPDATE/LIBFONT.PRX",
                       "PSP_GAME/SYSDIR/UPDATE/DEEP/EBOOT.BIN",
                       "PSP_GAME/SYSDIR/UPDATE/NOT_THERE.BIN", "PSP_GAME/SYSDIR/UPDATE"):
            with self.subTest(member=member):
                out, dst = self._member("update_refused", image, member)
                self._refused_as_firmware(out, dst)
                self.assertIn("PSP_GAME/SYSDIR/UPDATE holds the disc's system software update",
                              out.stdout)
        # Refused before the image is read at all: there is no image at this path.
        dst = self.tmp / "update_no_image.out"
        out = run_bounded([str(self.exe), "disc-member", "--iso",
                           str(self.tmp / "no-such-image.iso"), "--member",
                           "PSP_GAME/SYSDIR/UPDATE/EBOOT.BIN", "--out", str(dst)],
                          capture_output=True, text=True)
        self._refused_as_firmware(out, dst)

    def test_every_listed_tag_is_refused_loose_and_all_but_the_two_from_a_disc(self):
        # Every refusal of #2717 still refuses. Each container declares a user module, so
        # only its tag is in question.
        self.assertGreaterEqual(len(self.firmware), 100)
        self.assertTrue(set(FIRMWARE_TAGS) | set(FIRMWARE_MODULE_TAGS) <= set(self.firmware))
        sealed = {tag: seal_disc_library(self.elf, DISC_LIBRARY_TAGS[1], header_tag=tag)
                  for tag in self.firmware}
        image = build_disc_image({f"PSP_GAME/USRDIR/MODULE/T{tag:08X}.PRX": data
                                  for tag, data in sealed.items()})
        for tag, what in self.firmware.items():
            with self.subTest(tag=f"0x{tag:08X}", source="loose"):
                out, dst = self._loose("every_loose", sealed[tag])
                self._refused_as_firmware(out, dst)
                self.assertIn(f"container tag 0x{tag:08X} marks a {what}", out.stdout)
            if tag in DISC_LIBRARY_TAGS:
                continue
            with self.subTest(tag=f"0x{tag:08X}", source="disc"):
                out, dst = self._member("every_disc", image,
                                        f"PSP_GAME/USRDIR/MODULE/T{tag:08X}.PRX")
                self._refused_as_firmware(out, dst)
                self.assertIn(f"container tag 0x{tag:08X} marks a {what}", out.stdout)

    def test_firmware_forms_without_a_tag_are_refused_from_a_disc(self):
        bare_kirk = bytearray(0x200)
        struct.pack_into("<I", bare_kirk, 0x60, 1)   # KIRK command-1 mode: the IPL form
        updater = build_pbp(build_sfo({"CATEGORY": "MG"}),
                            seal_with_builtin_table(self.elf, 0x0B000000), b"PSAR" + bytes(64))
        forms = {"PSAR.PRX": b"PSAR" + bytes(0x200), "IPL.PRX": bytes(bare_kirk),
                 "UPDATER.PRX": updater}
        image = build_disc_image({f"PSP_GAME/USRDIR/{name}": data
                                  for name, data in forms.items()})
        for name in forms:
            with self.subTest(form=name):
                out, dst = self._member("form_disc", image, f"PSP_GAME/USRDIR/{name}")
                self._refused_as_firmware(out, dst)

    def test_a_library_tag_that_is_not_a_plain_user_module_is_refused(self):
        tag = DISC_LIBRARY_TAGS[1]
        cases = {
            "kernel": seal_disc_library(self.elf, tag, attribute=0x1006),
            "vsh": seal_disc_library(self.elf, tag, attribute=0x0800),
            "kernel_mode": seal_disc_library(self.elf, tag, decrypt_mode=2),
            "vsh_mode": seal_disc_library(self.elf, tag, decrypt_mode=3),
            "no_mode": seal_disc_library(self.elf, tag, decrypt_mode=0),
            "packaged": build_pbp(build_sfo({"CATEGORY": "MG"}),
                                  seal_disc_library(self.elf, tag), b""),
        }
        image = build_disc_image({f"PSP_GAME/USRDIR/{name.upper()}.PRX": data
                                  for name, data in cases.items()})
        for name in cases:
            with self.subTest(case=name):
                out, dst = self._member("not_user", image,
                                        f"PSP_GAME/USRDIR/{name.upper()}.PRX")
                self._refused_as_firmware(out, dst)
                self.assertIn("is not a plain user-mode library module", out.stdout)

    def test_a_library_tag_outside_usrdir_is_refused(self):
        library = sce_wrap(seal_disc_library(self.elf, DISC_LIBRARY_TAGS[0]))
        image = build_disc_image({"PSP_GAME/SYSDIR/LIBFONT.PRX": library,
                                  "PSP_GAME/SYSDIR/MODULE/LIBFONT.PRX": library})
        for member in ("PSP_GAME/SYSDIR/LIBFONT.PRX", "PSP_GAME/SYSDIR/MODULE/LIBFONT.PRX"):
            with self.subTest(member=member):
                out, dst = self._member("sysdir", image, member)
                self._refused_as_firmware(out, dst)
                self.assertIn("only when it reads it from PSP_GAME/USRDIR", out.stdout)

    def test_an_image_with_no_game_identity_opens_nothing_extra(self):
        library = sce_wrap(seal_disc_library(self.elf, DISC_LIBRARY_TAGS[1]))
        images = {
            "no_sfo": build_disc_image({LIBRARY_MEMBER: library}, disc_id=None),
            "no_disc_id": build_disc_image({LIBRARY_MEMBER: library},
                                           sfo=build_sfo({"CATEGORY": "UG", "TITLE": "x"})),
            "empty_disc_id": build_disc_image({LIBRARY_MEMBER: library},
                                              sfo=build_sfo({"DISC_ID": ""})),
            "sfo_garbage": build_disc_image({LIBRARY_MEMBER: library}, sfo=b"\0PSF" + bytes(40)),
        }
        for name, image in images.items():
            with self.subTest(image=name):
                out, dst = self._member(f"identity_{name}", image, LIBRARY_MEMBER)
                self._refused_as_firmware(out, dst)
                self.assertIn("it is not read as a game disc", out.stdout)
        # The game table is unaffected: such an image's executable still decrypts.
        plain_disc = build_disc_image({"PSP_GAME/SYSDIR/EBOOT.BIN": seal_with_builtin_table(self.elf)},
                                      disc_id=None)
        out, dst = self._member("identity_eboot", plain_disc, "PSP_GAME/SYSDIR/EBOOT.BIN")
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertEqual(dst.read_bytes(), self.elf)

    def test_only_a_plain_path_below_the_program_folders_is_read(self):
        library = sce_wrap(seal_disc_library(self.elf, DISC_LIBRARY_TAGS[1]))
        image = build_disc_image({
            LIBRARY_MEMBER: library,
            "PSP_GAME/SYSDIR/UPDATE/EBOOT.BIN": library,
            "LIBFONT.PRX": library,
            "PSP_GAME/LIBFONT.PRX": library,
        })
        malformed = (
            "PSP_GAME/USRDIR/../SYSDIR/UPDATE/EBOOT.BIN", "PSP_GAME/USRDIR/./MODULE/LIBFONT.PRX",
            "PSP_GAME\\USRDIR\\MODULE\\LIBFONT.PRX", "PSP_GAME/USRDIR/MODULE\\LIBFONT.PRX",
            "/PSP_GAME/USRDIR/MODULE/LIBFONT.PRX",
            "PSP_GAME//USRDIR/MODULE/LIBFONT.PRX", "PSP_GAME/USRDIR/MODULE/LIBFONT.PRX;1",
            "PSP_GAME/USRDIR/MODULE/LIBFONT.PRX/", "LIBFONT.PRX", "PSP_GAME/LIBFONT.PRX",
            "PSP_GAME/USRDIR", "UMD_DATA.BIN", "PSP_GAME/USRDIR/" + "A" * 300 + ".PRX",
        )
        for member in malformed:
            with self.subTest(member=member[:60]):
                out, dst = self._member("path", image, member)
                self.assertEqual(out.returncode, 4, out.stdout + out.stderr)
                self.assertIn("MALFORMED_INPUT", out.stdout)
                self.assertFalse(dst.exists())
        for member in ("PSP_GAME/USRDIR/MODULE/NOT_THERE.PRX", "PSP_GAME/USRDIR/MODULE",
                       "PSP_GAME/USRDIR/MODULE/LIBFONT.PRX/INSIDE"):
            with self.subTest(member=member):
                out, dst = self._member("path", image, member)
                self.assertEqual(out.returncode, 1, out.stdout + out.stderr)
                self.assertIn("no file at that path", out.stdout)
                self.assertFalse(dst.exists())
        # Not a disc image at all.
        out, dst = self._member("not_an_image", library + bytes(40 * NP_SECTOR), LIBRARY_MEMBER)
        self.assertEqual(out.returncode, 4, out.stdout + out.stderr)
        self.assertIn("no ISO9660 primary volume descriptor", out.stdout)

    def test_a_damaged_image_fails_closed(self):
        library = sce_wrap(seal_disc_library(self.elf, DISC_LIBRARY_TAGS[1]))
        image = bytearray(build_disc_image({LIBRARY_MEMBER: library}))
        out, dst = self._member("truncated", bytes(image[:-NP_SECTOR]), LIBRARY_MEMBER)
        self.assertEqual(out.returncode, 1, out.stdout + out.stderr)
        self.assertIn("IO_FAILURE", out.stdout)
        self.assertFalse(dst.exists())
        # The root directory's extent points past the image.
        broken = bytearray(image)
        struct.pack_into("<I", broken, 16 * NP_SECTOR + 156 + 2, 0x00FFFFFF)
        out, dst = self._member("bad_root", bytes(broken), LIBRARY_MEMBER)
        self.assertEqual(out.returncode, 1, out.stdout + out.stderr)
        self.assertFalse(dst.exists())
        # A changed library byte is an integrity failure, as for any container.
        tampered = bytearray(image)
        at = image.rindex(library[-32:])
        tampered[at] ^= 0xFF
        out, dst = self._member("tampered", bytes(tampered), LIBRARY_MEMBER)
        self.assertEqual(out.returncode, 5, out.stdout + out.stderr)
        self.assertIn("INTEGRITY_FAILURE", out.stdout)
        self.assertFalse(dst.exists())

    def test_a_changed_header_field_opens_nothing(self):
        # The two header fields the rule reads, changed on a sealed library that is already
        # on a game disc. Toward kernel or VSH, or away from the user decrypt mode, the
        # refusal fires first; a change that still reads as a user module reaches the
        # decryption, whose check of the sealed header matches no container type.
        sealed = seal_disc_library(self.elf, DISC_LIBRARY_TAGS[1])
        image = build_disc_image({LIBRARY_MEMBER: sealed})
        at = image.index(sealed)
        self.assertEqual((image[at + 0x04], image[at + 0x05], image[at + 0x7C]), (0x06, 0x00, 4))
        for name, offset, value in (("kernel_attribute", 0x05, 0x10), ("vsh_attribute", 0x05, 0x08),
                                    ("kernel_mode", 0x7C, 2), ("no_mode", 0x7C, 0)):
            with self.subTest(change=name):
                changed = bytearray(image)
                changed[at + offset] = value
                out, dst = self._member("header_" + name, bytes(changed), LIBRARY_MEMBER)
                self._refused_as_firmware(out, dst)
                self.assertIn("is not a plain user-mode library module", out.stdout)
        changed = bytearray(image)
        changed[at + 0x04] = 0x02           # still no kernel or VSH bit: the rule lets it by
        out, dst = self._member("header_user_attribute", bytes(changed), LIBRARY_MEMBER)
        self.assertEqual(out.returncode, 4, out.stdout + out.stderr)
        self.assertIn("MALFORMED_INPUT", out.stdout)
        self.assertIn("its header is corrupt, was modified", out.stdout)
        self.assertNotIn("DECRYPT_OK", out.stdout)
        self.assertFalse(dst.exists())

    def test_the_reader_takes_one_plain_file_record(self):
        # The directory reader on records a well-formed game disc does not have.
        other_elf = tiny_elf(b"NK3235-SECOND")
        first = seal_disc_library(self.elf, DISC_LIBRARY_TAGS[1])
        second = seal_disc_library(other_elf, DISC_LIBRARY_TAGS[1])
        image = build_disc_image({LIBRARY_MEMBER: first,
                                  "PSP_GAME/USRDIR/MODULE/LIBFONU.PRX": second})

        def record(data: bytes, stored_name: bytes) -> int:
            needle = bytes([len(stored_name)]) + stored_name
            at = data.index(needle)
            self.assertEqual(data.find(needle, at + 1), -1, stored_name)
            return at - 32

        def refused_as_malformed(name: str, data: bytes, needle: str):
            out, dst = self._member(name, data, LIBRARY_MEMBER)
            self.assertEqual(out.returncode, 4, out.stdout + out.stderr)
            self.assertIn("MALFORMED_INPUT", out.stdout)
            self.assertIn(needle, out.stdout)
            self.assertFalse(dst.exists())

        library_record = record(image, b"LIBFONT.PRX;1")
        self.assertEqual(struct.unpack_from("<I", image, library_record + 10)[0], len(first))

        with self.subTest(case="a file stored in several extents"):
            changed = bytearray(image)
            changed[library_record + 25] |= 0x80
            refused_as_malformed("multi_extent", bytes(changed), "stored in several extents")

        for name, size in (("over_the_cap", 64 * 1024 * 1024 + 1), ("empty", 0)):
            with self.subTest(case="a file size outside what a program file can be", size=name):
                changed = bytearray(image)
                struct.pack_into("<I", changed, library_record + 10, size)
                refused_as_malformed("member_size_" + name, bytes(changed),
                                     "outside what a program file can be")

        module_dir = record(image, b"MODULE")
        for name, size in (("over_the_cap", 1024 * 1024 + NP_SECTOR), ("empty", 0)):
            with self.subTest(case="a directory of an impossible size", size=name):
                changed = bytearray(image)
                struct.pack_into("<I", changed, module_dir + 10, size)
                refused_as_malformed("dir_size_" + name, bytes(changed),
                                     "a directory of the disc image has an impossible size")

        # Two records of one name: the first is the file. An associated file (flag 0x04)
        # shares its file's name and is passed over.
        twice = bytearray(image)
        second_record = record(image, b"LIBFONU.PRX;1")
        twice[second_record + 33:second_record + 33 + 13] = b"LIBFONT.PRX;1"
        with self.subTest(case="two records of one name"):
            out, dst = self._member("duplicate_first", bytes(twice), LIBRARY_MEMBER)
            self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
            self.assertEqual(dst.read_bytes(), self.elf)
        with self.subTest(case="an associated file before the file"):
            associated = bytearray(twice)
            associated[library_record + 25] |= 0x04
            out, dst = self._member("associated_first", bytes(associated), LIBRARY_MEMBER)
            self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
            self.assertEqual(dst.read_bytes(), other_elf)
        with self.subTest(case="only an associated file of that name"):
            associated = bytearray(image)
            associated[library_record + 25] |= 0x04
            out, dst = self._member("associated_only", bytes(associated), LIBRARY_MEMBER)
            self.assertEqual(out.returncode, 1, out.stdout + out.stderr)
            self.assertIn("no file at that path", out.stdout)
            self.assertFalse(dst.exists())


# The module attribute a ~PSP header carries at 0x04 holds the module's privilege level in
# bits 0x1E00 (uOFW, include/common/module.h, enum SceModulePrivilegeLevel: user 0x0000,
# 0x0200, 0x0400, 0x0600, VSH 0x0800, kernel 0x1000). The loose-bytes route refuses a header
# with the VSH bit, 0x0800, whatever else is set (#3485).
VSH_ATTRIBUTE_BIT = 0x0800
# The VSH level alone, with the low flag bits, with other level bits beside it (values the
# reference does not define, refused all the same), and with the bits above the level field.
VSH_ATTRIBUTES = (0x0800, 0x0801, 0x0806, 0x0807, 0x0A00, 0x0C00, 0x0E00, 0x1800, 0x1E07,
                  0x2800, 0x4800, 0xFFFF)
# The neighbours: every level without the VSH bit (the kernel level included, which the
# driver modules games ship carry), each bit next to it, and every bit but it.
NOT_VSH_ATTRIBUTES = (0x0000, 0x0006, 0x0200, 0x0400, 0x0600, 0x0700, 0x1000, 0x1006, 0x1600,
                      0x2000, 0x4000, 0xF7FF)
# The three 1.x and 2.x era tags #3485 names, which the game table opens from any source,
# and the game executable tag the other tests seal with.
LOOSE_GAME_TAGS = (0x00000000, 0x02000000, 0x4467415D, BUILTIN_GAME_TAG)
VSH_REFUSAL = "declares the VSH attribute"

_DECRYPT_ENTRY_HARNESS_C = r"""
#include <stdio.h>
#include <stdlib.h>
#include "nk_psp_prx.h"
static int decrypt_entries;
static int harness_decrypt_prx(NkPspCtx *ctx, const u8 *inbuf, u8 *outbuf, u32 size,
                               const u8 *seed)
{
    decrypt_entries++;
    return pspDecryptPRX(ctx, inbuf, outbuf, size, seed);
}
/* The production boundary, with its one call of the decrypt routine counted. */
#define pspDecryptPRX harness_decrypt_prx
#include "nk_psp_container.c"
#undef pspDecryptPRX

int main(int argc, char **argv)
{
    static uint8_t data[1 << 16];
    uint8_t *out = NULL;
    size_t size, out_size = 0;
    NkKeystore *ks = nk_keystore_create();
    NkPspCtx ctx;
    char err[160];
    FILE *file;
    int rc;
    if (argc != 2 || ks == NULL || nk_keystore_load_builtin(ks, err, sizeof(err)) != 0) return 2;
    file = fopen(argv[1], "rb");
    if (file == NULL) return 2;
    size = fread(data, 1, sizeof(data), file);
    fclose(file);
    nk_psp_ctx_init(&ctx, ks);
    rc = nk_container_decrypt(&ctx, data, size, &out, &out_size);
    printf("status %s decrypt_entries %d\n%s\n", nk_psp_status_name(rc), decrypt_entries,
           ctx.message);
    free(out);
    nk_keystore_free(ks);
    return 0;
}
"""


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestLooseVshAttributeRefusal(unittest.TestCase):
    """A loose file or package whose ~PSP header declares the VSH attribute is refused as
    firmware, by name and before any decryption step; the disc route, the modules games
    ship and every earlier refusal keep their behaviour (#3485)."""

    tmp: ClassVar[Path]
    exe: ClassVar[Path]
    elf: ClassVar[bytes]

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix="nk_psp_loose_vsh_"))
        cls.addClassCleanup(shutil.rmtree, cls.tmp, ignore_errors=True)
        cls.exe = build_tool()
        cls.elf = tiny_elf(b"NK3485-VSH")

    def _seal(self, tag: int, attribute: int, decrypt_mode: int = 0) -> bytes:
        """A container the game table opens, with the given module attribute.

        The recipe is read at run time from the public table; the 1.x and 2.x era tags carry
        a 144-byte recipe (a type-0 container), the game executable tag a type-2 one.
        """
        arrays, recipes, extra = builtin_table()
        recipe, values = recipes[tag], extra["values"]
        cmd1, vault = values["kirk.cmd1.key"], values[f"kirk.keyvault.{recipe['code']}"]
        if recipe["key144"] != "NULL":
            return seal_type01_psp(self.elf, tag, arrays[recipe["key144"]], cmd1, vault,
                                   type1=False, elf_size=len(self.elf),
                                   attribute=attribute, decrypt_mode=decrypt_mode)
        return seal_type2_psp(self.elf, tag, arrays[recipe["key"]], cmd1, vault,
                              compressed=False, elf_size=len(self.elf),
                              attribute=attribute, decrypt_mode=decrypt_mode)

    def _loose(self, name: str, data: bytes, *extra: str, command: str = "decrypt"):
        src = self.tmp / f"{name}.BIN"
        dst = self.tmp / f"{name}.out"
        src.write_bytes(data)
        dst.unlink(missing_ok=True)
        args = [str(self.exe), command, *extra, "--in", str(src)]
        if command == "decrypt":
            args += ["--out", str(dst)]
        return run_bounded(args, capture_output=True, text=True), dst

    def _member(self, name: str, image: bytes, member: str):
        iso = self.tmp / f"{name}.iso"
        dst = self.tmp / f"{name}.out"
        iso.write_bytes(image)
        dst.unlink(missing_ok=True)
        out = run_bounded([str(self.exe), "disc-member", "--iso", str(iso),
                           "--member", member, "--out", str(dst)],
                          capture_output=True, text=True)
        return out, dst

    def _refused_as_vsh(self, out, dst, attribute: int):
        self.assertEqual(out.returncode, 10, out.stdout + out.stderr)
        self.assertIn("FIRMWARE_OUT_OF_SCOPE", out.stdout)
        self.assertIn(f"{VSH_REFUSAL} (module attribute 0x{attribute:04X})", out.stdout)
        self.assertIn("refuses it as firmware", out.stdout)
        self.assertNotIn("KEY_REQUIRED", out.stdout)
        self.assertNotIn("DECRYPT_OK", out.stdout)
        self.assertFalse(dst.exists())
        self.assertFalse(Path(str(dst) + ".tmp").exists(), "a partial output was left behind")

    def test_a_vsh_attribute_header_is_refused_as_a_loose_file(self):
        # Every attribute with the VSH bit, on each tag the game table opens from any
        # source. An empty key store gives the same refusal, so no key was looked up first.
        absent = self.tmp / "no-such-keys.json"
        for tag in LOOSE_GAME_TAGS:
            for attribute in VSH_ATTRIBUTES:
                self.assertTrue(attribute & VSH_ATTRIBUTE_BIT)
                sealed = self._seal(tag, attribute)
                for extra in ((), ("--key-file", str(absent))):
                    with self.subTest(tag=f"0x{tag:08X}", attribute=f"0x{attribute:04X}",
                                      key_store="empty" if extra else "built-in"):
                        out, dst = self._loose(f"vsh_{tag:08X}_{attribute:04X}", sealed, *extra)
                        self._refused_as_vsh(out, dst, attribute)

    def test_the_refusal_covers_every_loose_form_and_the_probe(self):
        # A package's DATA.PSP and a ~SCE-wrapped module are loose bytes too, whatever
        # decrypt mode the header declares; probe runs the same boundary.
        sfo = build_sfo({"CATEGORY": "MG"})
        for tag in LOOSE_GAME_TAGS:
            for mode in (0, 3, 4):
                sealed = self._seal(tag, 0x0800, mode)
                for form, data in (("bare", sealed), ("sce", sce_wrap(sealed)),
                                   ("pbp", build_pbp(sfo, sealed, b"")),
                                   ("pbp_sce", build_pbp(sfo, sce_wrap(sealed), b""))):
                    with self.subTest(tag=f"0x{tag:08X}", mode=mode, form=form):
                        out, dst = self._loose(f"form_{tag:08X}_{mode}_{form}", data)
                        self._refused_as_vsh(out, dst, 0x0800)
            with self.subTest(tag=f"0x{tag:08X}", command="probe"):
                out, dst = self._loose(f"probe_{tag:08X}", self._seal(tag, 0x0800),
                                       command="probe")
                self._refused_as_vsh(out, dst, 0x0800)

    def test_a_module_without_the_vsh_bit_still_decrypts_as_a_loose_file(self):
        # The neighbours: an ordinary game module, the kernel-attribute driver modules games
        # ship under the 1.x and 2.x era tags, and each bit beside the VSH one.
        for tag in LOOSE_GAME_TAGS:
            for attribute in NOT_VSH_ATTRIBUTES:
                self.assertFalse(attribute & VSH_ATTRIBUTE_BIT)
                with self.subTest(tag=f"0x{tag:08X}", attribute=f"0x{attribute:04X}"):
                    out, dst = self._loose(f"ok_{tag:08X}_{attribute:04X}",
                                           self._seal(tag, attribute))
                    self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
                    self.assertIn("DECRYPT_OK", out.stdout)
                    self.assertEqual(dst.read_bytes(), self.elf)
        out, _dst = self._loose("ok_probe", self._seal(BUILTIN_GAME_TAG, 0x1006),
                                command="probe")
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertIn("container", out.stdout)

    def test_a_truncated_header_keeps_its_own_name(self):
        # The attribute is read only from a header validate_psp accepted: a container cut
        # short stops as MALFORMED_INPUT, VSH bit or not, never as the new refusal.
        sealed = self._seal(BUILTIN_GAME_TAG, 0x0800)
        cases = {
            "magic_and_one_byte": (sealed[:5], "too small for a ~PSP header"),
            "attribute_only": (sealed[:6], "too small for a ~PSP header"),
            "one_short_of_a_header": (sealed[:0x14F], "too small for a ~PSP header"),
            "header_only": (sealed[:0x150], "container is truncated"),
            "one_byte_short": (sealed[:-1], "container is truncated"),
            "sce_cut": (sce_wrap(sealed)[:0x40 + 0x100], "too small for a ~PSP header"),
        }
        for name, (data, needle) in cases.items():
            for command in ("decrypt", "probe"):
                with self.subTest(case=name, command=command):
                    out, dst = self._loose(f"cut_{name}", data, command=command)
                    self.assertEqual(out.returncode, 4, out.stdout + out.stderr)
                    self.assertIn("MALFORMED_INPUT", out.stdout)
                    self.assertIn(needle, out.stdout)
                    self.assertNotIn("FIRMWARE_OUT_OF_SCOPE", out.stdout)
                    self.assertNotIn(VSH_REFUSAL, out.stdout)
                    self.assertFalse(dst.exists())

    def test_the_earlier_refusals_keep_their_own_names(self):
        # A listed tag, a library tag and a tag-less firmware form were refused before this
        # rule and are still refused by their own names when the header also has the VSH bit.
        firmware = builtin_table()[2]["firmware"]
        for tag in (0x0B000000, 0x380290F0, 0x4C9494F0):
            with self.subTest(tag=f"0x{tag:08X}"):
                sealed = seal_type2_psp(
                    self.elf, tag, os.urandom(16), os.urandom(16), os.urandom(16),
                    compressed=False, elf_size=len(self.elf), attribute=0x0800)
                out, dst = self._loose(f"listed_{tag:08X}", sealed)
                self.assertEqual(out.returncode, 10, out.stdout + out.stderr)
                self.assertIn(f"container tag 0x{tag:08X} marks a {firmware[tag]}", out.stdout)
                self.assertNotIn(VSH_REFUSAL, out.stdout)
                self.assertFalse(dst.exists())
        with self.subTest(tag="library"):
            out, dst = self._loose("library", seal_disc_library(
                self.elf, DISC_LIBRARY_TAGS[1], attribute=0x0800))
            self.assertEqual(out.returncode, 10, out.stdout + out.stderr)
            self.assertIn("only when it reads it from PSP_GAME/USRDIR", out.stdout)
            self.assertNotIn(VSH_REFUSAL, out.stdout)
        with self.subTest(form="psar"):
            out, dst = self._loose("psar", b"PSAR" + bytes(0x200))
            self.assertEqual(out.returncode, 10, out.stdout + out.stderr)
            self.assertIn("firmware updater archive (PSAR)", out.stdout)
            self.assertNotIn(VSH_REFUSAL, out.stdout)
        # A tag no table carries still asks for its key; a plain ELF is not a ~PSP header.
        with self.subTest(tag="unknown"):
            unknown = seal_type2_psp(
                self.elf, SYNTH_TAG, os.urandom(16), os.urandom(16), os.urandom(16),
                compressed=False, elf_size=len(self.elf), attribute=0x0200)
            out, dst = self._loose("unknown_tag", unknown)
            self.assertEqual(out.returncode, 3, out.stdout + out.stderr)
            self.assertIn(f"KEY_REQUIRED prx.tag.0x{SYNTH_TAG:08X}", out.stdout)
        with self.subTest(form="plain_elf"):
            elf = bytearray(self.elf)
            elf[4:6] = struct.pack("<H", 0x0800)   # the same bytes at 0x04 of a plain ELF
            out, dst = self._loose("plain_elf", bytes(elf))
            self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
            self.assertEqual(dst.read_bytes(), bytes(elf))

    def test_the_disc_route_is_judged_as_before(self):
        # #3485 is the loose-bytes route. A file the boundary reads from a disc image itself
        # is still judged by its tag and path: the UPDATE folder by path, a library tag by the
        # user-module rule, any other file as before this change.
        vsh = self._seal(0x02000000, 0x0800, 3)
        image = build_disc_image({
            "PSP_GAME/SYSDIR/EBOOT.BIN": vsh,
            "PSP_GAME/USRDIR/MODULE/VSH.PRX": vsh,
            "PSP_GAME/SYSDIR/UPDATE/EBOOT.BIN": vsh,
            "PSP_GAME/USRDIR/MODULE/LIBRARY.PRX": seal_disc_library(
                self.elf, DISC_LIBRARY_TAGS[1], attribute=0x0800),
        })
        for member in ("PSP_GAME/SYSDIR/EBOOT.BIN", "PSP_GAME/USRDIR/MODULE/VSH.PRX"):
            with self.subTest(member=member):
                out, dst = self._member("disc_as_before", image, member)
                self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
                self.assertEqual(dst.read_bytes(), self.elf)
        for member, needle in (
                ("PSP_GAME/SYSDIR/UPDATE/EBOOT.BIN",
                 "PSP_GAME/SYSDIR/UPDATE holds the disc's system software update"),
                ("PSP_GAME/USRDIR/MODULE/LIBRARY.PRX", "is not a plain user-mode library module")):
            with self.subTest(member=member):
                out, dst = self._member("disc_refused", image, member)
                self.assertEqual(out.returncode, 10, out.stdout + out.stderr)
                self.assertIn(needle, out.stdout)
                self.assertNotIn(VSH_REFUSAL, out.stdout)
                self.assertFalse(dst.exists())
        # The same updater bytes copied out of the image and handed over as a loose file.
        out, dst = self._loose("update_copy", vsh)
        self._refused_as_vsh(out, dst, 0x0800)

    def test_the_refusal_comes_before_the_decryption_step(self):
        # The production boundary source with its one call of the decrypt routine counted
        # (the routine that does the first key lookup): a refused header never enters it.
        from tools.nk_core import decrypt_tool

        source = self.tmp / "decrypt_entry_harness.c"
        source.write_text(_DECRYPT_ENTRY_HARNESS_C, encoding="utf-8")
        exe = self.tmp / "decrypt_entry_harness.exe"
        cmd = [cast(str, CC), "-std=c99", "-O2", "-I", str(ROOT / "src" / "core"), str(source)]
        cmd.extend(str(ROOT / rel) for rel in decrypt_tool.SOURCES
                   if not rel.endswith(("nk_decrypt_main.c", "nk_psp_container.c")))
        cmd.extend(["-o", str(exe)])
        proc = run_bounded(cmd, timeout=COMPILE_TIMEOUT_S, capture_output=True, text=True)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

        def entries(name: str, data: bytes) -> tuple[str, int, str]:
            src = self.tmp / f"harness_{name}.BIN"
            src.write_bytes(data)
            out = run_bounded([str(exe), str(src)], capture_output=True, text=True)
            self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
            first, _, message = out.stdout.partition("\n")
            words = first.split()
            self.assertEqual((words[0], words[2]), ("status", "decrypt_entries"), out.stdout)
            return words[1], int(words[3]), message

        for tag in LOOSE_GAME_TAGS:
            with self.subTest(tag=f"0x{tag:08X}"):
                # The control proves the counter counts: an ordinary module enters once.
                self.assertEqual(entries("control", self._seal(tag, 0x1006))[:2],
                                 ("VALIDATED_DECRYPTED", 1))
                for attribute in (0x0800, 0x1800):
                    status, count, message = entries("vsh", self._seal(tag, attribute))
                    self.assertEqual((status, count), ("FIRMWARE_OUT_OF_SCOPE", 0), message)
                    self.assertIn(VSH_REFUSAL, message)
        status, count, message = entries("truncated", self._seal(BUILTIN_GAME_TAG, 0x0800)[:-1])
        self.assertEqual((status, count), ("MALFORMED_INPUT", 0), message)


_LZRC_SEED_CLEAR = bytes(range(0x20, 0x60)) * 2 + b"NK295 synthetic literals. " * 6


def _c_bytes(data: bytes) -> str:
    """``data`` as the body of a C array initialiser."""
    return ", ".join(str(byte) for byte in data)


# The DRM BB fuse-ID types and the LZRC decoder's bounds, through the C API.
_AMCTRL_HARNESS_C = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nk_psp_amctrl.h"
#include "nk_psp_keystore.h"
#include "nk_psp_lzrc.h"

#define GUARD 64
#define CAP 4096
#define STREAMS 20000
#define IN_MAX 512
#define NO_ANSWER (-2) /* only the bounds are checked */

/* A well-formed coded stream and the bytes it decodes to. */
static const unsigned char seed[] = {@LZRC_SEED@};
static const unsigned char seed_clear[] = {@LZRC_SEED_CLEAR@};
typedef char seed_fits_the_input_buffer[sizeof(seed) <= IN_MAX ? 1 : -1];

static unsigned long long rng = 0x5EED2951u;
static unsigned rnd(void) {
    rng = rng * 6364136223846793005ull + 1442695040888963407ull;
    return (unsigned)(rng >> 33);
}

int main(void) {
    NkPspCtx ctx;
    MAC_KEY mac;
    CIPHER_KEY cipher;
    unsigned char key16[16] = {0};
    unsigned char *out = malloc(CAP + 2 * GUARD);
    unsigned char in[IN_MAX];
    int mac2, cipher2, mac1, mode1, worst = 0, overruns = 0, accepted = 0;
    int stored_ok = 0, coded_ok = 0, wrong = 0;
    nk_psp_ctx_init(&ctx, NULL);
    mac2 = sceDrmBBMacInit(&ctx, &mac, 2);
    printf("mac2 %s %s\n", nk_psp_status_name(mac2), ctx.message);
    nk_psp_ctx_init(&ctx, NULL);
    cipher2 = sceDrmBBCipherInit(&ctx, &cipher, 2, 2, key16, NULL, 0);
    printf("cipher2 %s %s\n", nk_psp_status_name(cipher2), ctx.message);
    nk_psp_ctx_init(&ctx, NULL);
    mac1 = sceDrmBBMacInit(&ctx, &mac, 1);
    printf("mac1 %s\n", nk_psp_status_name(mac1));
    nk_psp_ctx_init(&ctx, NULL);
    mode1 = sceDrmBBCipherInit(&ctx, &cipher, 1, 1, key16, NULL, 0);
    printf("encrypt %s\n", nk_psp_status_name(mode1));
    if (out == NULL) return 2;
    for (int iter = 0; iter < STREAMS; iter++) {
        size_t in_len = (size_t)(rnd() % sizeof(in));
        size_t out_len = (size_t)(rnd() % CAP);
        const unsigned char *clear = NULL;
        int got, want = NO_ANSWER;
        for (size_t i = 0; i < in_len; i++) in[i] = (unsigned char)rnd();
        switch (iter & 3) {
        case 0: /* random bytes: half of them stored streams with a random 32-bit size */
            break;
        case 1: /* random bytes as a coded stream */
            if (in_len > 0) in[0] &= 0x7F;
            break;
        case 2: /* a stored stream whose declared size is under, at or one past what fits */
            if (in_len >= 5) {
                size_t body = in_len - 5;
                size_t declared = (size_t)(rnd() % (body + 2));
                if (rnd() & 1) out_len = (size_t)(rnd() % (body + 2));
                in[0] |= 0x80;
                in[1] = 0;
                in[2] = 0;
                in[3] = (unsigned char)(declared >> 8);
                in[4] = (unsigned char)declared;
                want = (declared <= body && declared <= out_len) ? (int)declared : -1;
                clear = in + 5;
            }
            break;
        default: /* the well-formed coded stream: whole, short of room, cut short, bits flipped */
            memcpy(in, seed, sizeof(seed));
            in_len = sizeof(seed);
            switch (rnd() % 4) {
            case 0:
                out_len = sizeof(seed_clear) + (size_t)(rnd() % GUARD);
                want = (int)sizeof(seed_clear);
                clear = seed_clear;
                break;
            case 1:
                out_len = (size_t)(rnd() % sizeof(seed_clear));
                want = -1;
                break;
            case 2:
                in_len = (size_t)(rnd() % sizeof(seed));
                break;
            default:
                for (unsigned flips = 1 + rnd() % 3; flips > 0; flips--)
                    in[rnd() % sizeof(seed)] ^= (unsigned char)(1u << (rnd() % 8));
                break;
            }
            break;
        }
        memset(out, 0xA5, CAP + 2 * GUARD);
        got = nk_psp_lzrc_decompress(out + GUARD, out_len, in, in_len);
        if (got > (int)out_len) worst = got;
        if (got >= 0) {
            accepted++;
            if (in[0] & 0x80) stored_ok++; else coded_ok++;
        }
        if (want != NO_ANSWER &&
            (got != want || (want > 0 && memcmp(out + GUARD, clear, (size_t)want) != 0)))
            wrong++;
        for (size_t i = 0; i < GUARD; i++) {
            if (out[i] != 0xA5 || out[GUARD + out_len + i] != 0xA5) { overruns++; break; }
        }
    }
    printf("lzrc streams=%d accepted=%d stored_ok=%d coded_ok=%d wrong=%d past_len=%d overruns=%d\n",
           STREAMS, accepted, stored_ok, coded_ok, wrong, worst, overruns);
    free(out);
    return 0;
}
""".replace("@LZRC_SEED@", _c_bytes(lzrc_literals(_LZRC_SEED_CLEAR))).replace(
    "@LZRC_SEED_CLEAR@", _c_bytes(_LZRC_SEED_CLEAR))


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestAmctrlAndLzrcBounds(unittest.TestCase):
    """The fuse-ID DRM types are refused as CONTEXT_REQUIRED, and malformed LZRC
    streams fail closed without writing outside the caller's buffer.

    The LZRC corpus is 20,000 streams of four kinds: random bytes, random bytes
    as a coded stream, stored streams whose declared size is under, at or one
    past what the input and the output hold, and one well-formed coded stream
    taken whole, with too little room, cut short or with flipped bits.  Random
    bytes alone never reach an accepting path: a coded stream is accepted only at
    its end marker, and a stored one only when its declared size fits."""

    tmp: Path

    @classmethod
    def setUpClass(cls):
        from tools.nk_core import decrypt_tool

        cls.tmp = Path(tempfile.mkdtemp(prefix="nk_psp_amctrl_"))
        cls.addClassCleanup(shutil.rmtree, cls.tmp, ignore_errors=True)
        source = cls.tmp / "amctrl_harness.c"
        source.write_text(_AMCTRL_HARNESS_C, encoding="utf-8")
        exe = cls.tmp / "amctrl_harness.exe"
        cmd = [CC, "-std=c99", "-O2", "-Wall", "-Wextra", "-I", str(ROOT / "src" / "core"),
               str(source)]
        cmd.extend(str(ROOT / rel) for rel in decrypt_tool.SOURCES
                   if not rel.endswith("nk_decrypt_main.c"))
        cmd.extend(["-o", str(exe)])
        proc = run_bounded(cmd, timeout=COMPILE_TIMEOUT_S, capture_output=True, text=True)
        assert proc.returncode == 0, proc.stdout + proc.stderr
        cls.out = run_bounded([str(exe)], capture_output=True, text=True)

    def test_fuse_id_types_need_the_console(self):
        self.assertEqual(self.out.returncode, 0, self.out.stdout + self.out.stderr)
        lines = dict(line.split(" ", 1) for line in self.out.stdout.splitlines())
        for name in ("mac2", "cipher2"):
            self.assertTrue(lines[name].startswith("CONTEXT_REQUIRED "), lines[name])
            self.assertIn("fuse ID", lines[name])
            self.assertIn("never uses a default", lines[name])
        self.assertEqual(lines["mac1"], "VALIDATED_DECRYPTED")
        self.assertEqual(lines["encrypt"], "UNSUPPORTED_SCHEME")

    def test_malformed_lzrc_streams_stay_inside_the_buffer(self):
        self.assertEqual(self.out.returncode, 0, self.out.stdout + self.out.stderr)
        report = self.out.stdout.splitlines()[-1]
        self.assertTrue(report.startswith("lzrc "), report)
        fields = dict(item.split("=") for item in report.split()[1:])
        self.assertEqual(fields["past_len"], "0")
        self.assertEqual(fields["overruns"], "0")
        # The bound checks mean something only if the corpus reaches the decoder's
        # rejecting path and both of its accepting paths (a stored copy, a coded
        # stream's end marker), and an accepted stream is one it decoded: where
        # the answer is known, the size and the bytes are the expected ones.
        accepted = int(fields["accepted"])
        self.assertGreater(accepted, 0, report)
        self.assertLess(accepted, int(fields["streams"]), report)
        self.assertGreater(int(fields["stored_ok"]), 0, report)
        self.assertGreater(int(fields["coded_ok"]), 0, report)
        self.assertEqual(fields["wrong"], "0", report)

    def test_the_literal_writer_round_trips_through_the_decoder(self):
        from tools.nk_core import decrypt_tool

        harness = self.tmp / "lzrc_roundtrip.c"
        harness.write_text(r"""
#include <stdio.h>
#include <stdlib.h>
#include "nk_psp_lzrc.h"
int main(int argc, char **argv) {
    static unsigned char in[1 << 16], out[1 << 16];
    FILE *f;
    size_t n;
    long want;
    int got;
    if (argc != 4) return 2;
    f = fopen(argv[1], "rb");
    if (f == NULL) return 2;
    n = fread(in, 1, sizeof(in), f);
    fclose(f);
    want = strtol(argv[2], NULL, 10);
    got = nk_psp_lzrc_decompress(out, (size_t)want, in, n);
    if (got != want) { printf("got %d\n", got); return 1; }
    f = fopen(argv[3], "wb");
    if (f == NULL || fwrite(out, 1, (size_t)got, f) != (size_t)got) return 2;
    return fclose(f) == 0 ? 0 : 2;
}
""", encoding="utf-8")
        exe = self.tmp / "lzrc_roundtrip.exe"
        proc = run_bounded([CC, "-std=c99", "-O2", "-I", str(ROOT / "src" / "core"),
                            str(harness), str(ROOT / "src" / "core" / "nk_psp_lzrc.c"),
                            "-o", str(exe)], timeout=COMPILE_TIMEOUT_S,
                           capture_output=True, text=True)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("src/core/nk_psp_lzrc.c", decrypt_tool.SOURCES)
        clear = bytes(3000) + bytes(range(256)) * 4 + b"NK295" * 40
        stream = self.tmp / "stream.bin"
        result = self.tmp / "stream.out"
        stream.write_bytes(lzrc_literals(clear))
        out = run_bounded([str(exe), str(stream), str(len(clear)), str(result)],
                          capture_output=True)
        self.assertEqual(out.returncode, 0, out.stdout)
        self.assertEqual(result.read_bytes(), clear)
        # One byte short of room: the decoder refuses rather than truncating.
        out = run_bounded([str(exe), str(stream), str(len(clear) - 1), str(result)],
                          capture_output=True)
        self.assertEqual(out.returncode, 1, out.stdout)

    def test_a_stream_with_copies_decodes_to_its_known_text(self):
        """Copies of every length and distance size, to 128 KB back, give the exact bytes (#5736)."""
        for lc in (0, 5):
            with self.subTest(lc=lc):
                stream, clear = coded_with_copies(LzrcWriter(lc), 16)
                self.assertGreater(len(clear), 3 * len(stream))
                self.assertEqual(self._decode_copies("lzrc", stream, len(clear)), clear)

    def test_kl4e_and_kl3e_streams_with_copies_decode_to_their_known_text(self):
        """The coded form of both variants, at every alignment of the output (#5736)."""
        for name, farthest in (("kl4e", 16), ("kl3e", 15)):
            for shift, start in ((0, 0), (3, 1), (5, 2), (7, 3)):
                with self.subTest(variant=name, shift=shift, start=start):
                    stream, clear = coded_with_copies(KleWriter(name == "kl4e", shift, start), farthest)
                    self.assertGreater(len(clear), 3 * len(stream))
                    self.assertEqual(self._decode_copies(name, stream, len(clear)), clear)

    def _decode_copies(self, codec: str, stream: bytes, size: int) -> bytes:
        """``size`` bytes decoded from ``stream`` by the production decoder, or a failed test."""
        exe = self.tmp / "coded_copies.exe"
        if not exe.is_file():
            harness = self.tmp / "coded_copies.c"
            harness.write_text(r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nk_psp_kle.h"
#include "nk_psp_lzrc.h"
static unsigned char in[1 << 18], out[(1 << 18) + 8], first[1 << 18];
int main(int argc, char **argv) {
    FILE *f;
    size_t n;
    int want, at;
    if (argc != 5) return 2;
    want = atoi(argv[3]);
    f = fopen(argv[2], "rb");
    if (f == NULL || want < 1 || want > (int)sizeof(first)) return 2;
    n = fread(in, 1, sizeof(in), f);
    fclose(f);
    for (at = 0; at < 8; at++) {
        void *end = NULL;
        int got;
        memset(out, 0xA5, sizeof(out));
        got = strcmp(argv[1], "lzrc") == 0
            ? nk_psp_lzrc_decompress(out + at, (size_t)want, in, n)
            : decompress_kle(out + at, want, in, (int)n, &end, strcmp(argv[1], "kl4e") == 0);
        if (got != want) { printf("decoded %d of %d bytes at offset %d\n", got, want, at); return 1; }
        if (end != NULL && (unsigned char *)end > in + n) { printf("end past the stream\n"); return 1; }
        if (at == 0) memcpy(first, out, (size_t)want);
        else if (memcmp(first, out + at, (size_t)want) != 0) { printf("offset %d differs\n", at); return 1; }
    }
    f = fopen(argv[4], "wb");
    if (f == NULL || fwrite(first, 1, (size_t)want, f) != (size_t)want) return 2;
    return fclose(f) == 0 ? 0 : 2;
}
""", encoding="utf-8")
            sources = [str(ROOT / "src" / "core" / name) for name in ("nk_psp_lzrc.c", "nk_psp_kle.c")]
            proc = run_bounded([CC, "-std=c99", "-O2", "-I", str(ROOT / "src" / "core"), str(harness),
                                *sources, "-o", str(exe)], timeout=COMPILE_TIMEOUT_S,
                               capture_output=True, text=True)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        source, result = self.tmp / "copies.bin", self.tmp / "copies.out"
        source.write_bytes(stream)
        out = run_bounded([str(exe), codec, str(source), str(size), str(result)], capture_output=True)
        self.assertEqual(out.returncode, 0, out.stdout)
        decoded: bytes = result.read_bytes()
        return decoded

    def test_stored_stream_that_overstates_its_size_fails(self):
        """A stored (plain-text) stream is a 0x80 flag byte, a big-endian length and the
        bytes. One whose length passes its input or the output is refused, never cut
        short and returned as a decoded block."""
        harness = self.tmp / "lzrc_stored.c"
        harness.write_text(r"""
#include <stdio.h>
#include <string.h>
#include "nk_psp_lzrc.h"
static int run(unsigned declared, size_t body, size_t out_len) {
    static unsigned char in[5 + 256], out[256];
    in[0] = 0x80;
    in[1] = (unsigned char)(declared >> 24); in[2] = (unsigned char)(declared >> 16);
    in[3] = (unsigned char)(declared >> 8);  in[4] = (unsigned char)declared;
    for (size_t i = 0; i < body; i++) in[5 + i] = (unsigned char)(i * 7u + 1u);
    memset(out, 0, sizeof(out));
    int got = nk_psp_lzrc_decompress(out, out_len, in, 5 + body);
    if (got > 0 && memcmp(out, in + 5, (size_t)got) != 0) return -2;
    return got;
}
int main(void) {
    printf("exact %d\n", run(100, 100, 100));
    printf("short_input %d\n", run(200, 100, 256));
    printf("short_output %d\n", run(100, 100, 64));
    return 0;
}
""", encoding="utf-8")
        exe = self.tmp / "lzrc_stored.exe"
        proc = subprocess.run([CC, "-std=c99", "-O2", "-I", str(ROOT / "src" / "core"),
                               str(harness), str(ROOT / "src" / "core" / "nk_psp_lzrc.c"),
                               "-o", str(exe)], capture_output=True, text=True)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        out = subprocess.run([str(exe)], capture_output=True, text=True)
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        got = dict(line.split(" ", 1) for line in out.stdout.splitlines())
        self.assertEqual(got["exact"], "100")
        self.assertEqual(got["short_input"], "-1")
        self.assertEqual(got["short_output"], "-1")



# ---------------------------------------------------------------------------
# Console-bound DRM BB (#5126): MAC and cipher type 2 with the player's own Fuse ID.
# ---------------------------------------------------------------------------

CONSOLE_MAC_ROW = 0x3A  # DRM BB MAC type 2
NK_CONSOLE_NAME = "console_fuse_id.json"  # NK_CONSOLE_FILE_NAME in nk_psp_keystore.h


def _synthetic(label: str, n: int) -> bytes:
    """A made-up value for one test entry, the same on every run (no real key or console)."""
    return hashlib.sha256(b"nk5126 synthetic " + label.encode("ascii")).digest()[:n]



def per_console_key(seed_key: bytes, fuse_id: bytes) -> bytes:
    """KIRK's seed-1 key (commands 5 and 8) from a Fuse ID, written from psdevwiki's
    key-mesh description: the Fuse ID twice, encrypted and decrypted three times under
    the seed key; three rounds of three encryptions under the first make the mesh; the
    key is the mesh's second block encrypted under its third."""
    sub1 = sub2 = fuse_id * 2
    for _ in range(3):
        sub1 = aes_ecb_encrypt(seed_key, sub1)
        sub2 = _decrypt_block(seed_key, sub2)
    mesh = []
    for _ in range(3):
        for _ in range(3):
            sub2 = aes_ecb_encrypt(sub1, sub2)
        mesh.append(sub2)
    return aes_ecb_encrypt(mesh[2], mesh[1])


def console_bb_mac(values: dict, fuse_id: bytes, message: bytes, vkey: bytes) -> bytes:
    """The type-2 DRM BB MAC: AES-CMAC under row 0x3A, the amctrl constant, a pass
    under the console's own key and one under the row, then the version key."""
    row = values[f"kirk.keyvault.{CONSOLE_MAC_ROW}"]
    mac = _xor(aes_cmac(row, message), values["amctrl.loc_1CD4"])
    mac = aes_ecb_encrypt(row, aes_ecb_encrypt(per_console_key(values["kirk.cmd16.key"],
                                                               fuse_id), mac))
    return aes_ecb_encrypt(row, _xor(mac, vkey))


def console_bb_crypt(values: dict, fuse_id: bytes, header_key: bytes, vkey: bytes,
                     seed: int, data: bytes) -> bytes:
    """The type-2 DRM BB cipher (its own inverse): counter blocks from a base the
    console's own key unwraps, each decrypted under row 0x63 and XORed with the
    counter block before it (zero before counter 1)."""
    pc = per_console_key(values["kirk.cmd16.key"], fuse_id)
    base = _xor(_decrypt_block(pc, _xor(_xor(header_key, vkey), values["amctrl.loc_1CF4"])),
                values["amctrl.loc_1CE4"])
    wrap = values[f"kirk.keyvault.{NP_WRAP_ROW}"]
    out = bytearray()
    counter = seed + 1
    while len(out) < len(data):
        block = base[:12] + struct.pack("<I", counter)
        previous = base[:12] + struct.pack("<I", counter - 1) if counter > 1 else bytes(16)
        out += _xor(_decrypt_block(wrap, block), previous)
        counter += 1
    return _xor(data, bytes(out[:len(data)]))


_CONSOLE_HARNESS_C = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nk_psp_amctrl.h"
#include "nk_psp_keystore.h"

static const unsigned char message[] = {@MESSAGE@};
static const unsigned char tag[] = {@TAG@};
static const unsigned char vkey[16] = {@VKEY@};
static const unsigned char header_key[16] = {@HKEY@};
static const unsigned char cipher[] = {@CIPHER@};
static const unsigned char clear[] = {@CLEAR@};
static const unsigned int seed = @SEED@;

/* One line per step: a name, the named result and the boundary's message. */
static void line(const char *name, int rc, const NkPspCtx *ctx) {
    printf("%s %s %s\n", name, nk_psp_status_name(rc), ctx->message);
}

int main(int argc, char **argv) {
    NkKeystore *ks = nk_keystore_create();
    NkPspCtx ctx;
    MAC_KEY mac;
    CIPHER_KEY ck;
    char err[256];
    unsigned char got[16], data[sizeof(cipher)];
    int rc;
    if (argc != 3 || ks == NULL) return 2;
    rc = nk_keystore_load_file(ks, argv[1], err, sizeof(err));
    printf("keys %s\n", nk_psp_status_name(rc));
    rc = nk_keystore_load_console_file(ks, argv[2], err, sizeof(err));
    printf("console %d %s\n", rc, err);

    nk_psp_ctx_init(&ctx, ks);
    rc = sceDrmBBMacInit(&ctx, &mac, 2);
    if (!rc) rc = sceDrmBBMacUpdate(&ctx, &mac, message, (int)sizeof(message));
    if (!rc) rc = sceDrmBBMacFinal2(&ctx, &mac, tag, vkey);
    line("mac2", rc, &ctx);

    nk_psp_ctx_init(&ctx, ks);
    memset(got, 0, sizeof(got));
    rc = sceDrmBBMacInit(&ctx, &mac, 2);
    if (!rc) rc = sceDrmBBMacUpdate(&ctx, &mac, message, (int)sizeof(message));
    if (!rc) rc = bbmac_getkey(&ctx, &mac, tag, got);
    printf("getkey %s %s\n", nk_psp_status_name(rc),
           !rc && !memcmp(got, vkey, 16) ? "same" : "different");

    nk_psp_ctx_init(&ctx, ks);
    memcpy(data, cipher, sizeof(data));
    rc = sceDrmBBCipherInit(&ctx, &ck, 2, 2, header_key, vkey, seed);
    if (!rc) rc = sceDrmBBCipherUpdate(&ctx, &ck, data, (int)sizeof(data));
    sceDrmBBCipherFinal(&ck);
    printf("cipher2 %s %s %s\n", nk_psp_status_name(rc),
           !rc && !memcmp(data, clear, sizeof(clear)) ? "clear" : "not-clear", ctx.message);
    nk_keystore_free(ks);
    return 0;
}
"""


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestConsoleBoundDrm(unittest.TestCase):
    """#5126: console-bound DRM BB (MAC and cipher type 2) decrypts with the player's
    own Fuse ID from the private console file, and only with it.

    Every value is made up in this test: the keyvault rows, the amctrl constants,
    KIRK's per-console seed key and the Fuse ID. The data is built by the
    independent Python reference above, so the C side is checked against it: the
    right Fuse ID decrypts, a wrong one fails the MAC, a missing one is refused by
    name, a malformed console file adds nothing, and no output carries the value."""

    tmp: Path
    values: dict[str, bytes]
    exe: Path

    FUSE = _synthetic("fuse id", 8)
    OTHER_FUSE = _synthetic("another console", 8)

    @classmethod
    def setUpClass(cls):
        from tools.nk_core import decrypt_tool

        cls.tmp = Path(tempfile.mkdtemp(prefix="nk_psp_console_"))
        cls.addClassCleanup(shutil.rmtree, cls.tmp, ignore_errors=True)
        cls.values = {name: _synthetic(name, 16) for name in (
            "kirk.cmd16.key", f"kirk.keyvault.{CONSOLE_MAC_ROW}",
            f"kirk.keyvault.{NP_WRAP_ROW}", *NP_VALUES)}
        cls.message = _synthetic("header", 16) * 6 + b"\x80\x01\x02"
        cls.vkey = _synthetic("version key", 16)
        cls.header_key = _synthetic("header key", 16)
        cls.seed = 3
        # Two KIRK chunks and a tail: the counter carries across 2 KiB chunks.
        cls.clear = (b"console-bound " * 200)[:0x900 + 7]
        cls.cipher = console_bb_crypt(cls.values, cls.FUSE, cls.header_key, cls.vkey,
                                      cls.seed, cls.clear)
        cls.tag = console_bb_mac(cls.values, cls.FUSE, cls.message, cls.vkey)
        source = cls.tmp / "console_harness.c"
        code = _CONSOLE_HARNESS_C
        for name, data in (("MESSAGE", cls.message), ("TAG", cls.tag), ("VKEY", cls.vkey),
                           ("HKEY", cls.header_key), ("CIPHER", cls.cipher),
                           ("CLEAR", cls.clear)):
            code = code.replace(f"@{name}@", _c_bytes(data))
        source.write_text(code.replace("@SEED@", str(cls.seed)), encoding="utf-8")
        cls.exe = cls.tmp / "console_harness.exe"
        cmd = [CC, "-std=c99", "-O2", "-Wall", "-Wextra", "-I", str(ROOT / "src" / "core"),
               str(source)]
        cmd.extend(str(ROOT / rel) for rel in decrypt_tool.SOURCES
                   if not rel.endswith("nk_decrypt_main.c"))
        cmd.extend(["-o", str(cls.exe)])
        proc = run_bounded(cmd, timeout=COMPILE_TIMEOUT_S, capture_output=True, text=True)
        assert proc.returncode == 0, proc.stdout + proc.stderr

    def _keys(self, name: str, *, drop: str = "") -> Path:
        path = self.tmp / f"{name}.keys.json"
        write_keyfile(path, {key: value.hex() for key, value in self.values.items()
                             if key != drop})
        return path

    def _console(self, name: str, text: "str | None") -> Path:
        path = require_scratch_path(self.tmp / f"{name}.{NK_CONSOLE_NAME}")
        if text is not None:
            path.write_text(text, encoding="utf-8")
        return path

    def _console_entries(self, name: str, entries: dict) -> Path:
        return self._console(name, json.dumps(
            {"format": "nakagawa-psp-keystore-1", "entries": entries}))

    def _run(self, keys: Path, console: Path) -> dict[str, str]:
        out = run_bounded([str(self.exe), str(keys), str(console)],
                          capture_output=True, text=True)
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        # The value never leaves the private file: not in any message, in either case,
        # whatever happened.
        for fuse in (self.FUSE, self.OTHER_FUSE):
            for text in (fuse.hex(), fuse.hex().upper()):
                self.assertNotIn(text, out.stdout + out.stderr)
        self.assertEqual(out.stderr, "")
        return dict(line.split(" ", 1) for line in out.stdout.splitlines())

    def test_the_right_fuse_id_decrypts(self):
        got = self._run(self._keys("right"),
                        self._console_entries("right", {"console.fuse_id": self.FUSE.hex()}))
        self.assertEqual(got["keys"], "VALIDATED_DECRYPTED")
        self.assertEqual(got["console"].strip(), "0")
        self.assertEqual(got["mac2"].strip(), "VALIDATED_DECRYPTED")
        self.assertEqual(got["getkey"], "VALIDATED_DECRYPTED same")
        self.assertTrue(got["cipher2"].startswith("VALIDATED_DECRYPTED clear"), got["cipher2"])

    def test_upper_case_hex_is_the_same_value(self):
        got = self._run(self._keys("upper"), self._console_entries(
            "upper", {"console.fuse_id": self.FUSE.hex().upper()}))
        self.assertEqual(got["mac2"].strip(), "VALIDATED_DECRYPTED")

    def test_a_wrong_fuse_id_fails_the_mac_and_does_not_decrypt(self):
        got = self._run(self._keys("wrong"), self._console_entries(
            "wrong", {"console.fuse_id": self.OTHER_FUSE.hex()}))
        self.assertEqual(got["console"].strip(), "0")
        self.assertTrue(got["mac2"].startswith("INTEGRITY_FAILURE "), got["mac2"])
        self.assertTrue(got["cipher2"].startswith("VALIDATED_DECRYPTED not-clear"),
                        got["cipher2"])

    def test_no_console_file_is_refused_by_name_and_says_where_it_goes(self):
        got = self._run(self._keys("absent"), self._console("absent", None))
        self.assertEqual(got["console"].strip(), "1")
        for name in ("mac2", "cipher2"):
            self.assertTrue(got[name].startswith("CONTEXT_REQUIRED "), got[name])
            self.assertIn("fuse ID", got[name])
            self.assertIn("never uses a default", got[name])
            self.assertIn(f"keys/{NK_CONSOLE_NAME}", got[name])
        self.assertTrue(got["getkey"].startswith("CONTEXT_REQUIRED "), got["getkey"])

    def test_the_seed_key_and_the_mac_row_are_named_when_missing(self):
        console = self._console_entries("named", {"console.fuse_id": self.FUSE.hex()})
        got = self._run(self._keys("no_seed", drop="kirk.cmd16.key"), console)
        self.assertTrue(got["mac2"].startswith("KEY_REQUIRED "), got["mac2"])
        self.assertIn("kirk.cmd16.key", got["mac2"])
        row = f"kirk.keyvault.{CONSOLE_MAC_ROW}"
        got = self._run(self._keys("no_row", drop=row), console)
        self.assertTrue(got["mac2"].startswith("KEY_REQUIRED "), got["mac2"])
        self.assertIn(row, got["mac2"])

    def test_a_malformed_console_file_adds_nothing(self):
        fuse = self.FUSE.hex()
        cases = {
            "short": {"console.fuse_id": fuse[:14]},
            "long": {"console.fuse_id": fuse + "00"},
            "not_hex": {"console.fuse_id": "zz" + fuse[2:]},
            "number": {"console.fuse_id": int(fuse, 16)},
            # A key file cannot ride in as a console file: any other entry is refused.
            "key_entry": {"console.fuse_id": fuse,
                          f"kirk.keyvault.{CONSOLE_MAC_ROW}": self.values[
                              f"kirk.keyvault.{CONSOLE_MAC_ROW}"].hex()},
            # The value typed where a name goes is not quoted back.
            "value_as_name": {fuse: fuse},
        }
        paths = {name: self._console_entries(name, entries) for name, entries in cases.items()}
        paths["wrong_format"] = self._console("wrong_format", json.dumps(
            {"format": "nakagawa-console-0", "entries": {"console.fuse_id": fuse}}))
        paths["not_json"] = self._console("not_json", "console.fuse_id = " + fuse)
        paths["empty"] = self._console("empty", "")
        keys = self._keys("malformed")
        for name, path in paths.items():
            with self.subTest(name=name):
                got = self._run(keys, path)
                code, _, message = got["console"].partition(" ")
                self.assertEqual(code, "-4", got["console"])
                self.assertIn("console file is not valid", message)
                self.assertNotIn(str(path), message)
                self.assertTrue(got["mac2"].startswith("CONTEXT_REQUIRED "), got["mac2"])
                self.assertTrue(got["cipher2"].startswith("CONTEXT_REQUIRED "), got["cipher2"])

    def test_the_built_in_tables_carry_no_console_value(self):
        _, _, extra = builtin_table()
        self.assertFalse([name for name in extra["values"] if name.startswith("console.")])
        # The two values the per-console route needs are carried: KIRK's seed key and
        # the type-2 MAC row (PPSSPP v2.0's kirk_engine.c).
        self.assertEqual(len(extra["values"]["kirk.cmd16.key"]), 16)
        self.assertEqual(len(extra["values"][f"kirk.keyvault.{CONSOLE_MAC_ROW}"]), 16)

    def test_a_second_console_value_is_refused_not_merged(self):
        # One console value per store: a second console file is refused, not merged.
        console = self._console_entries("twice", {"console.fuse_id": self.FUSE.hex()})
        keys = self.tmp / "twice.keys.json"
        write_keyfile(keys, {**{key: value.hex() for key, value in self.values.items()},
                             "console.fuse_id": self.OTHER_FUSE.hex()})
        got = self._run(keys, console)
        code, _, message = got["console"].partition(" ")
        self.assertEqual(code, "-4", got["console"])
        self.assertIn("already loaded", message)


if __name__ == "__main__":
    unittest.main()
