#!/usr/bin/env python3
"""resign.py MACHO...: ad-hoc sign thin arm64 Mach-O files in place, with 16 KiB pages, and print their CDHashes.
resign.py --thin UNIVERSAL OUTPUT: extract the arm64e slice.
resign.py --return-zero MACHO SYMBOL: make a function return 0 at once.

The files are already signed. Identifier and entitlements stay; only the code directory is made again."""
import hashlib
from pathlib import Path
import struct
import sys

PAGE_SHIFT = 14
LC_SYMTAB, LC_CODE_SIGNATURE, SUPERBLOB, CODE_DIRECTORY = 2, 0x1d, 0xfade0cc0, 0xfade0c02
REQUIREMENTS, CMS_SLOT, ALTERNATE_SLOTS, ADHOC, KEEP_FLAGS = 2, 0x10000, range(0x1000, 0x1006), 2, 0x12a00  # runtime, library validation and the like


def resign(path):
    data = bytearray(path.read_bytes())
    magic, _, _, _, count, _ = struct.unpack_from('<6I', data)
    if magic != 0xfeedfacf:
        raise SystemExit(f'{path}: not a thin 64-bit Mach-O')
    at = 32
    for _ in range(count):
        command, size = struct.unpack_from('<2I', data, at)
        if command == LC_CODE_SIGNATURE:
            begin, room = struct.unpack_from('<2I', data, at + 8)
            break
        at += size
    else:
        raise SystemExit(f'{path}: not signed')
    kind, _, number = struct.unpack_from('>3I', data, begin)
    assert kind == SUPERBLOB
    blobs = {}
    for index in range(number):
        slot, offset = struct.unpack_from('>2I', data, begin + 12 + 8 * index)
        length = struct.unpack_from('>I', data, begin + offset + 4)[0]
        blobs[slot] = bytes(data[begin + offset:begin + offset + length])
    old = blobs[0]
    blobs[REQUIREMENTS] = struct.pack('>3I', 0xfade0c01, 12, 0)   # Apple's file demands Apple's signature
    version, flags = struct.unpack_from('>2I', old, 8)
    ident = old[struct.unpack_from('>I', old, 20)[0]:].split(b'\0')[0] + b'\0'
    segment = struct.unpack_from('>3Q', old, 64) if version >= 0x20400 else (0, 0, 0)
    special = max((slot for slot in blobs if 0 < slot < 0x1000), default=0)
    hashes = old[struct.unpack_from('>I', old, 16)[0] - 32 * struct.unpack_from('>I', old, 24)[0]:] if old[37] == 2 else b''
    slots = max(special, struct.unpack_from('>I', old, 24)[0])
    code = [hashlib.sha256(data[start:min(start + (1 << PAGE_SHIFT), begin)]).digest() for start in range(0, begin, 1 << PAGE_SHIFT)]
    table = b''
    for slot in range(slots, 0, -1):
        if slot in blobs:
            table += hashlib.sha256(blobs[slot]).digest()
        else:   # Info.plist and resources are not in the signature: their old hashes stay
            position = 32 * (struct.unpack_from('>I', old, 24)[0] - slot)
            table += hashes[position:position + 32] if hashes else bytes(32)
    head = 88
    first = head + len(ident) + len(table)
    directory = struct.pack('>9I4BI', CODE_DIRECTORY, first + 32 * len(code), 0x20400, flags & KEEP_FLAGS | ADHOC, first, head, slots,
                            len(code), begin, 32, 2, 0, PAGE_SHIFT, 0) + struct.pack('>3I4Q', 0, 0, 0, 0, *segment)
    assert len(directory) == head
    directory += ident + table + b''.join(code)
    kept = [(0, directory)] + sorted((s, b) for s, b in blobs.items() if s and s != CMS_SLOT and s not in ALTERNATE_SLOTS)
    kept.append((CMS_SLOT, struct.pack('>2I', 0xfade0b01, 8)))
    index, body, position = b'', b'', 12 + 8 * len(kept)
    for slot, blob in kept:
        index += struct.pack('>2I', slot, position + len(body))
        body += blob
    signature = struct.pack('>3I', SUPERBLOB, position + len(body), len(kept)) + index + body
    if len(signature) > room:
        raise SystemExit(f'{path}: the new signature does not fit')
    data[begin:begin + room] = signature.ljust(room, b'\0')
    path.write_bytes(data)
    return hashlib.sha256(directory).hexdigest()[:40]


def thin(source, output):
    data = Path(source).read_bytes()
    for index in range(struct.unpack_from('>I', data, 4)[0]):
        cpu, subtype, offset, size, _ = struct.unpack_from('>5I', data, 8 + 20 * index)
        if cpu == 0x100000c and subtype & 0xffffff == 2:
            Path(output).write_bytes(data[offset:offset + size])
            return
    raise SystemExit(f'{source}: no arm64e slice')


def return_zero(path, symbol):
    data = bytearray(Path(path).read_bytes())
    at = 32
    for _ in range(struct.unpack_from('<I', data, 16)[0]):
        command, size, symbols, count, strings = struct.unpack_from('<5I', data, at)
        if command == LC_SYMTAB:
            break
        at += size
    for index in range(count):
        name, _, _, _, value = struct.unpack_from('<IBBHQ', data, symbols + 16 * index)
        if data[strings + name:strings + name + len(symbol) + 1] == symbol.encode() + b'\0':
            break
    else:
        raise SystemExit(f'{path}: no {symbol}')
    if struct.unpack_from('<I', data, value)[0] != 0xd503237f:   # pacibsp: the start of a function; a bundle's text is at 0
        raise SystemExit(f'{path}: {symbol} is not where it should be')
    struct.pack_into('<2I', data, value, 0x52800000, 0xd65f03c0)   # mov w0, #0; ret
    Path(path).write_bytes(data)


if __name__ == '__main__':
    actions = {'--thin': thin, '--return-zero': return_zero}
    if sys.argv[1] in actions:
        actions[sys.argv[1]](*sys.argv[2:])
        sys.exit()
    for name in sys.argv[1:]:
        print(resign(Path(name)))
