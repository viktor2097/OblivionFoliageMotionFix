"""Audit one compiled DXBC shader from a local game installation.

python verify.py myshader.dxbc [--diff]
The optional assembly diff uses dxc.exe from a development machine's PATH.
The game and add-on need neither Python nor the Windows SDK.
"""
import argparse
import difflib
import hashlib
from pathlib import Path
import struct
import subprocess
import tempfile

ENTRY = struct.Struct("<QIIII32s32s")


def apply(source, patch):
    cursor = 0

    def integer():
        nonlocal cursor
        value = 0
        for offset in range(0, 29, 7):
            byte = patch[cursor]
            cursor += 1
            if offset == 28 and byte >= 16:
                raise ValueError("Invalid integer")
            value |= (byte & 127) << offset
            if byte < 128:
                return value
        raise ValueError("Truncated length")

    length = integer()
    result = bytearray()
    if not 32 <= length <= 1024 * 1024:
        raise ValueError("Unexpected result size")
    while len(result) < length:
        n = integer()
        if n > length - len(result) or cursor + n > len(patch):
            raise ValueError("Invalid XOR span")
        for value in patch[cursor:cursor + n]:
            result.append(source[len(result) % len(source)] ^ value)
        cursor += n
        if len(result) == length:
            break
        n, bit = integer(), integer()
        if not n or n > length - len(result) or bit + 8 * n > len(source) * 8:
            raise ValueError("Invalid source span")
        start = bit // 8
        data = int.from_bytes(source[start:start + n + 1], "little") >> (bit % 8)
        result.extend((data & ((1 << (8 * n)) - 1)).to_bytes(n, "little"))
    if cursor != len(patch):
        raise ValueError("Unused bytes in patch")
    return bytes(result)


def verify(source, table):
    magic, count, size, total = struct.unpack_from("<4sIII", table)
    start = 16 + size * count
    if magic != b"FLD2" or size != ENTRY.size or start + total != len(table):
        raise ValueError("Invalid table")
    if len(source) < 32 or source[:4] != b"DXBC":
        raise ValueError("Expected a complete DirectX shader container")
    key, = struct.unpack_from("<Q", source, 4)
    for i in range(count):
        tag, length, off, n, stage, before, after = ENTRY.unpack_from(table, 16 + size * i)
        if key != tag:
            continue
        if len(source) != length or hashlib.sha256(source).digest() != before:
            raise ValueError("Input hash mismatch")
        updated = apply(source, table[start + off:start + off + n])
        if hashlib.sha256(updated).digest() != after:
            raise ValueError("Result hash mismatch")
        if stage != 1:
            raise ValueError("Unexpected patch type")
        print(f"Matched {key:016X} (previous wind)")
        print("Original", before.hex())
        print("Updated ", after.hex())
        return updated
    raise ValueError("Unknown shader")


def disassemble(path):
    text = subprocess.check_output(["dxc.exe", "-dumpbin", str(path)]).decode(errors="replace")
    return text[text.index("target datalayout"):].splitlines()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("shader", type=Path)
    parser.add_argument("--diff", action="store_true")
    args = parser.parse_args()
    table = (Path(__file__).parent / "src" / "foliage.bin").read_bytes()
    result = verify(args.shader.read_bytes(), table)
    if args.diff:
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "updated.dxbc"
            path.write_bytes(result)
            for line in difflib.unified_diff(disassemble(args.shader), disassemble(path),
                    "original", "updated", lineterm=""):
                print(line)
