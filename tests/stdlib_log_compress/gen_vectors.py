#!/usr/bin/env python3
"""Regenerate src/vectors.wz from CPython's zlib/gzip implementation.

The generated module is checked in so the Wz test project is self-contained.
Keeping the generator documents where each independent byte vector came from.
Run from anywhere: python3 -B tests/stdlib_log_compress/gen_vectors.py
"""
from __future__ import annotations

import binascii
from pathlib import Path
import struct
import zlib

HERE = Path(__file__).resolve().parent
DESTINATION = HERE / "src" / "vectors.wz"
DYNAMIC_PAYLOAD = b"abcdefghij" * 1000
STORED_PAYLOAD = b"stored block payload"
FIXED_PAYLOAD = b"hello world"


def raw_deflate(data: bytes, level: int = 9) -> bytes:
    compressor = zlib.compressobj(level, zlib.DEFLATED, -15)
    return compressor.compress(data) + compressor.flush()


def make_gzip(data: bytes, *, name=None, comment=None, extra=None,
              hcrc=False) -> bytes:
    flags = 0
    if extra is not None:
        flags |= 0x04
    if name is not None:
        flags |= 0x08
    if comment is not None:
        flags |= 0x10
    if hcrc:
        flags |= 0x02
    header = bytearray(b"\x1f\x8b\x08" + bytes([flags]) +
                       struct.pack("<I", 0) + b"\x00\xff")
    if extra is not None:
        header += struct.pack("<H", len(extra)) + extra
    if name is not None:
        header += name + b"\x00"
    if comment is not None:
        header += comment + b"\x00"
    if hcrc:
        header += struct.pack("<H", binascii.crc32(bytes(header)) & 0xffff)
    return (bytes(header) + raw_deflate(data) +
            struct.pack("<II", binascii.crc32(data) & 0xffffffff,
                        len(data) & 0xffffffff))



class BitWriter:
    """LSB-first bit writer for hand-built RFC 1951 dynamic headers."""

    def __init__(self) -> None:
        self.bits: list[int] = []

    def write(self, value: int, count: int) -> None:
        for index in range(count):
            self.bits.append((value >> index) & 1)

    def write_code(self, code: int, count: int) -> None:
        for index in range(count - 1, -1, -1):
            self.bits.append((code >> index) & 1)

    def finish(self) -> bytes:
        while len(self.bits) % 8:
            self.bits.append(0)
        output = bytearray()
        for start in range(0, len(self.bits), 8):
            value = 0
            for offset in range(8):
                value |= self.bits[start + offset] << offset
            output.append(value)
        return bytes(output)


CL_ORDER = [16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1,
            15]


def canonical_codes(lengths: list[int]) -> list[tuple[int, int] | None]:
    counts = [0] * 16
    for length in lengths:
        if length:
            counts[length] += 1
    next_code = [0] * 16
    code = 0
    for bits in range(1, 16):
        code = (code + counts[bits - 1]) << 1
        next_code[bits] = code
    codes: list[tuple[int, int] | None] = [None] * len(lengths)
    for symbol, length in enumerate(lengths):
        if length:
            codes[symbol] = (next_code[length], length)
            next_code[length] += 1
    return codes


def dynamic_header(writer: BitWriter, literal_count: int, distance_count: int,
                   code_count: int, code_lengths: list[int]) -> None:
    writer.write(1, 1)  # BFINAL
    writer.write(2, 2)  # BTYPE = dynamic Huffman
    writer.write(literal_count - 257, 5)
    writer.write(distance_count - 1, 5)
    writer.write(code_count - 4, 4)
    for index in range(code_count):
        writer.write(code_lengths[CL_ORDER[index]], 3)


def make_dynamic(literal_lengths: list[int], distance_lengths: list[int],
                 symbols: list[object] | None = None) -> bytes:
    # A complete 0..15 code-length alphabet, all length 4. Every code-length
    # value can be emitted directly, which keeps the malformed vectors simple.
    code_lengths = [0] * 19
    for symbol in range(16):
        code_lengths[symbol] = 4
    writer = BitWriter()
    dynamic_header(writer, len(literal_lengths), len(distance_lengths), 19,
                   code_lengths)
    code_codes = canonical_codes(code_lengths)
    for length in list(literal_lengths) + list(distance_lengths):
        code, bits = code_codes[length]
        writer.write_code(code, bits)
    if symbols is not None:
        literal_codes = canonical_codes(literal_lengths)
        distance_codes = canonical_codes(distance_lengths)
        for item in symbols:
            if isinstance(item, int):
                code, bits = literal_codes[item]
                writer.write_code(code, bits)
            else:
                (length_symbol, length_extra, length_bits, distance_symbol,
                 distance_extra, distance_bits) = item
                code, bits = literal_codes[length_symbol]
                writer.write_code(code, bits)
                writer.write(length_extra, length_bits)
                code, bits = distance_codes[distance_symbol]
                writer.write_code(code, bits)
                writer.write(distance_extra, distance_bits)
        code, bits = literal_codes[256]
        writer.write_code(code, bits)
    return writer.finish()


def make_incomplete_code_length_tree() -> bytes:
    code_lengths = [0] * 19
    code_lengths[0] = 1
    code_lengths[1] = 2
    writer = BitWriter()
    dynamic_header(writer, 257, 1, 18, code_lengths)
    return writer.finish()


def dynamic_vectors() -> dict[str, bytes]:
    valid = bytearray(raw_deflate(DYNAMIC_PAYLOAD, 9))
    bad_hlit = bytearray(valid)
    bad_hlit[0] ^= 0x18  # HLIT raw field 29 -> 30 (287 literal/length codes)
    bad_hdist = bytearray(valid)
    bad_hdist[1] ^= 0x18  # HDIST raw field 6 -> 30 (31 distance codes)

    no_end_of_block = [0] * 257
    no_end_of_block[0] = 1
    incomplete_literal = [0] * 257
    incomplete_literal[0] = 2
    incomplete_literal[256] = 1
    zero_distance = [0] * 257
    zero_distance[0] = 1
    zero_distance[256] = 1
    single_distance = [0] * 258
    single_distance[65] = 1
    single_distance[256] = 2
    single_distance[257] = 2

    vectors = {
        "dynamic_bad_hlit": bytes(bad_hlit),
        "dynamic_bad_hdist": bytes(bad_hdist),
        "dynamic_no_end_of_block": make_dynamic(no_end_of_block, [0]),
        "dynamic_incomplete_literal": make_dynamic(incomplete_literal, [0]),
        "dynamic_incomplete_code_length":
            make_incomplete_code_length_tree(),
        "dynamic_zero_distance": make_dynamic(zero_distance, [0], [0]),
        "dynamic_single_distance": make_dynamic(
            single_distance, [1], [65, (257, 0, 0, 0, 0, 0)]),
    }
    if zlib.decompress(vectors["dynamic_zero_distance"], -15) != b"\x00":
        raise AssertionError("zero-distance vector is not valid")
    if zlib.decompress(vectors["dynamic_single_distance"], -15) != b"AAAA":
        raise AssertionError("single-distance vector is not valid")
    for name in ("dynamic_bad_hlit", "dynamic_bad_hdist",
                 "dynamic_no_end_of_block", "dynamic_incomplete_literal",
                 "dynamic_incomplete_code_length"):
        try:
            zlib.decompress(vectors[name], -15)
        except zlib.error:
            pass
        else:
            raise AssertionError(f"{name} unexpectedly decodes")
    return vectors

def function(name: str, data: bytes) -> str:
    lines = [f"pub func {name}() Vec[u8] {{", "    let out = vec.empty[u8]();"]
    for start in range(0, len(data), 16):
        values = ", ".join(str(byte) for byte in data[start:start + 16])
        lines.append(f"    append(out, [{values}]);")
    lines.append("    return out;")
    lines.append("}")
    return "\n".join(lines)


def main() -> None:
    gzip_all = make_gzip(DYNAMIC_PAYLOAD, name=b"payload.txt",
                         comment=b"hello", extra=b"\x01\x02\x03\x04",
                         hcrc=True)
    hcrc_start = 10 + 2 + 4 + len(b"payload.txt") + 1 + len(b"hello") + 1
    bad_hcrc = bytearray(gzip_all)
    bad_hcrc[hcrc_start] ^= 0xFF
    vectors = dynamic_vectors()
    vectors.update({
        "raw_dynamic": raw_deflate(DYNAMIC_PAYLOAD, 9),
        "zlib_dynamic": zlib.compress(DYNAMIC_PAYLOAD, 9),
        "gzip_fname": make_gzip(DYNAMIC_PAYLOAD, name=b"payload.txt"),
        "gzip_all_optional": gzip_all,
        "gzip_bad_hcrc": bytes(bad_hcrc),
        "raw_stored": raw_deflate(STORED_PAYLOAD, 0),
        "zlib_stored": zlib.compress(STORED_PAYLOAD, 0),
        "raw_fixed": raw_deflate(FIXED_PAYLOAD, 9),
    })
    chunks = ["// Generated by tests/stdlib_log_compress/gen_vectors.py.",
              "// Independent RFC 1951/1950/1952 vectors from CPython zlib/gzip.",
              "package app;", "", 'import "std/vec" as vec;', "",
              "func append(out Vec[u8], values Vec[u8]) {",
              "    for value in values { vec.push(out, value); }",
              "}", ""]
    for name, data in vectors.items():
        chunks.append(function(name, data))
        chunks.append("")
    DESTINATION.write_text("\n".join(chunks), encoding="utf-8")
    for name, data in vectors.items():
        print(f"{name}: {len(data)} bytes")


if __name__ == "__main__":
    main()
