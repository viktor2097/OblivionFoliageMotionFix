r"""Run from the developer folder in a VS x64 Native Tools prompt, SDK 10.0.26100.0.
    cl /nologo /std:c++17 /EHsc /O2 /LD forge.cpp
    python rebuild.py DUMPS ..\src\foliage.bin rebuilt.bin
DUMPS holds original .dxbc containers. Only the reference index is read, never
the patches. Use --modified after editing the transforms to allow new output hashes.
"""
import argparse
import ctypes
import os
import struct
from concurrent.futures import ThreadPoolExecutor
from hashlib import md5, sha256
from pathlib import Path

import wind

HEADER = struct.Struct('<4sIII')
RECORD = struct.Struct('<QIIII32s32s')


def index(path):
    with path.open('rb') as f:
        magic, count, size, _ = HEADER.unpack(f.read(HEADER.size))
        if magic != b'FLD2' or size != RECORD.size or not 1 <= count <= 65536:
            raise ValueError('Invalid reference index')
        items = [RECORD.unpack(f.read(size)) for _ in range(count)]
    if len(set(r[0] for r in items)) != count:
        raise ValueError('Duplicate shader key')
    return sorted(items)


def find_inputs(folder, rows):
    needed = {r[0] for r in rows}
    inputs = {}
    for path in folder.glob('*.dxbc'):
        with path.open('rb') as f:
            prefix = f.read(12)
        key = int.from_bytes(prefix[4:12], 'little')
        if prefix[:4] == b'DXBC' and key in needed:
            inputs[key] = path
    missing = needed - inputs.keys()
    if missing:
        raise ValueError(f'{len(missing)} missing original shaders, first key {min(missing):016X}')
    return inputs


def parts(blob):
    n, = struct.unpack_from('<I', blob, 28)
    chunks = {}
    for pos in struct.unpack_from(f'<{n}I', blob, 32):
        tag, length = struct.unpack_from('<4sI', blob, pos)
        chunks[tag] = blob[pos + 8:pos + 8 + length]
    return chunks


def strip_stats(blob):
    chunks = parts(blob)
    del chunks[b'STAT']
    n = len(chunks)
    data = bytearray(b'DXBC' + bytes(16) + blob[20:24] + struct.pack('<II', 0, n) + bytes(4*n))
    for j, (tag, body) in enumerate(chunks.items()):
        struct.pack_into('<I', data, 32 + j*4, len(data))
        data += struct.pack('<4sI', tag, len(body)) + body
    struct.pack_into('<I', data, 24, len(data))
    return bytes(data)


def convert(lib, operation, data):
    buf = ctypes.create_string_buffer(2**21)
    n = lib.convert(operation, data, len(data), buf, len(buf))
    if not n:
        raise ValueError(f'DXC operation {operation} failed')
    return buf[:n]


def rebuild(lib, src, row, modified):
    key, size, _, _, kind, old_hash, expected = row
    if len(src) != size or sha256(src).digest() != old_hash:
        raise ValueError(f'{key:016X} input hash mismatch')
    text = convert(lib, 0, src).rstrip(b'\0').decode().replace('\r', '')
    if kind != 1:
        raise ValueError("Expected a wind shader")
    edited = wind.correct(text[text.index('target datalayout'):])
    unsigned = strip_stats(convert(lib, 1, edited.encode()))
    signed = convert(lib, 2, unsigned)
    original, final = parts(src), parts(signed)
    if signed[20:] != unsigned[20:] or final[b'HASH'] != bytes(4) + md5(final[b'DXIL'][24:]).digest():
        raise ValueError(f'{key:016X} container validation failed')
    if any(original[t] != final[t] for t in (b'SFI0', b'ISG1', b'OSG1', b'PSV0')):
        raise ValueError(f'{key:016X} shader interface changed')
    new_hash = sha256(signed).digest()
    if new_hash != expected and not modified:
        raise ValueError(f'{key:016X} output hash mismatch, check SDK version and edits')

    buf = ctypes.create_string_buffer(len(signed) * 3)
    n = lib.splice(src, size, signed, len(signed), buf, len(buf))
    if not n:
        raise ValueError(f'{key:016X} delta encoding failed')
    return key, size, kind, old_hash, new_hash, buf[:n]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('dumps', type=Path)
    parser.add_argument('reference', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--dxcompiler', type=Path, help='Full path to x64 dxcompiler.dll')
    parser.add_argument('--jobs', type=int, default=4)
    parser.add_argument('--modified', action='store_true', help='Allow changes to the expected output hashes')
    args = parser.parse_args()
    if args.output.exists():
        parser.error('Choose a new output file')
    sdk = args.dxcompiler
    if sdk is None:
        sdk = Path(os.environ['WindowsSdkDir']) / 'bin' / '10.0.26100.0' / 'x64' / 'dxcompiler.dll'
    lib = ctypes.CDLL(str(Path(__file__).with_name('forge.dll').resolve()))
    if not lib.initialize(str(sdk.resolve(strict=True))):
        raise OSError('Could not load dxcompiler.dll')
    rows = index(args.reference)
    inputs = find_inputs(args.dumps, rows)

    def one(row):
        return rebuild(lib, inputs[row[0]].read_bytes(), row, args.modified)

    records, payload = bytearray(), bytearray()
    with ThreadPoolExecutor(args.jobs) as pool:
        for i, (key, size, kind, old, new, delta) in enumerate(pool.map(one, rows), 1):
            records += RECORD.pack(key, size, len(payload), len(delta), kind, old, new)
            payload += delta
            if i % 100 == 0:
                print(f'{i}/{len(rows)}', flush=True)
    blob = HEADER.pack(b'FLD2', len(rows), RECORD.size, len(payload)) + records + payload
    with args.output.open('xb') as f:
        f.write(blob)
    print(f'{len(rows)} shaders, {len(blob)} bytes, SHA-256 {sha256(blob).hexdigest()}')


if __name__ == '__main__':
    main()
