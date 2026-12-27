# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Optional functions of other boards: in a static kernel a weak reference must point to an explicit zero.

The linker accepts neither a signed pointer to zero nor a direct branch to it: the cell keeps NULL and the unreachable call
(the code checks the pointer) becomes brk. The kernel linker reports a name missing from the list as undefined."""
from pathlib import Path
import struct
import subprocess
import sys

sys.path.insert(0, str(Path.cwd() / 'scripts'))
sys.path.insert(0, str(Path.cwd() / 'kits/XnuPrelink'))
from kernel_target import TRIPLE  # noqa: E402
from native_prelink import macho  # noqa: E402


def close_absent(objects, absent, stem):
    """Edits the objects in place and returns an object with zero symbols."""
    for item in objects:
        data, changed = bytearray(item.read_bytes()), False
        parsed = macho(bytes(data[:8] + bytes(4) + data[12:]))   # arm64e differs from arm64 only by its subtype
        st = next(p for c, p, _ in parsed['commands'] if c == 2)
        symbols, _, strings, _ = struct.unpack_from('<4I', data, st + 8)

        def name(index):
            at = strings + struct.unpack_from('<I', data, symbols + index * 16)[0]
            return data[at:data.index(0, at)].decode()
        for section in (s for g in parsed['segments'] for s in g['sections']):
            at = section['command_offset'] + 56
            offset, count = struct.unpack_from('<2I', data, at)
            kept = []
            for i in range(count):
                relocation = address, bits = struct.unpack_from('<2I', data, offset + i * 8)
                gone = bits >> 27 & 1 and name(bits & 0xffffff) in absent
                if gone and bits >> 28 == 11:
                    struct.pack_into('<Q', data, section['fileoff'] + address, 0)
                elif gone and bits >> 28 == 2:
                    struct.pack_into('<I', data, section['fileoff'] + address, 0xd4200000)
                else:
                    kept.append(relocation)
            if len(kept) != count:
                changed = True
                for i, relocation in enumerate(kept):
                    struct.pack_into('<2I', data, offset + i * 8, *relocation)
                struct.pack_into('<I', data, at + 4, len(kept))
        if changed:
            item.write_bytes(data)
    source, output = Path(f'{stem}.S'), Path(f'{stem}.o')
    source.write_text(''.join(f'.globl {n}\n.set {n}, 0\n' for n in absent))
    subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-c', source, '-o', output], check=True)
    return output
