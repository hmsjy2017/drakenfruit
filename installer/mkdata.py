#!/usr/bin/env python3
"""mkdata.py SYSTEM DATA PAIRS: fill an empty Data volume from the template inside the macOS system volume.
mkdata.py --flags SYSTEM-DEVICE DATA-DEVICE PAIRS: then, with Data unmounted, copy the BSD flags.

Both volumes are mounted with linux-apfs-rw. Owners, modes, symbolic links and extended attributes are kept.
The template's files are stored compressed; Linux reads them expanded, so the compression attributes must go.
linux-apfs-rw knows nothing of flags like "restricted", and without it macOS takes its own XProtect for a damaged download. They are
written into the inode records directly; PAIRS lists which inode was copied to which."""
from bisect import bisect_left, bisect_right
import os
from pathlib import Path
import shutil
import struct
import sys

COMPRESSION, FORK = 'osx.com.apple.decmpfs', 'osx.com.apple.ResourceFork'
LINK = 'osx.com.apple.fs.symlink'   # the link target itself, os.symlink writes it


COMPRESSED = 0x20   # a flag that describes how the file is stored, not what it is
pairs = []


class Volume:
    """The only volume of an APFS container, just enough to find inode records."""
    def __init__(self, device, mode='rb'):
        self.file, self.size, self.maps = open(device, mode, buffering=0), 4096, {}
        block = self.read(0)
        self.size = struct.unpack_from('<I', block, 36)[0]
        count, base = struct.unpack_from('<I4xQ', block, 104)
        assert block[32:36] == b'NXSB' and count < 1 << 31
        area = (self.read(base + i) for i in range(count))
        block = max((b for b in area if b[32:36] == b'NXSB'), key=lambda b: struct.unpack_from('<Q', b, 16)[0])
        self.map = self.map_root(struct.unpack_from('<Q', block, 160)[0])
        block = self.read(self.where(struct.unpack_from('<Q', block, 184)[0]))
        assert block[32:36] == b'APSB'
        self.physical = struct.unpack_from('<I', block, 116)[0] >> 30 & 1
        tables, self.root = struct.unpack_from('<2Q', block, 128)
        self.map = self.map_root(tables)

    def read(self, at):
        self.file.seek(at * self.size)
        return self.file.read(self.size)

    def map_root(self, at):
        self.maps = {}
        return struct.unpack_from('<Q', self.read(at), 48)[0]

    def node(self, block):
        """Level and (offset of the key, offset of the value) of every record."""
        flags, level, count, table, room = struct.unpack_from('<2HI2H', block, 32)
        table += 56
        keys, values = table + room, self.size - (40 if flags & 1 else 0)
        entry = struct.Struct('<2H' if flags & 4 else '<H2xH2x')
        return level, [(keys + k, values - v) for k, v in (entry.unpack_from(block, table + entry.size * i) for i in range(count))]

    def where(self, oid):
        at = self.map
        while True:
            if at not in self.maps:
                block = self.read(at)
                level, records = self.node(block)
                self.maps[at] = level, [struct.unpack_from('<2Q', block, k) for k, _ in records], \
                    [struct.unpack_from('<8xQ' if not level else '<Q', block, v)[0] for _, v in records]
            level, keys, values = self.maps[at]
            index = bisect_right(keys, (oid, 1 << 64)) - 1
            at = values[index]
            if not level:
                assert keys[index][0] == oid
                return at

    def inodes(self, wanted, oid=None):
        """(block number, block, [(inode number, offset of its flags)]) of each leaf that holds inodes of the sorted list WANTED."""
        oid = self.root if oid is None else oid
        at = oid if self.physical else self.where(oid)
        block = self.read(at)
        level, records = self.node(block)
        keys = [struct.unpack_from('<Q', block, k)[0] for k, _ in records]
        numbers = [key & (1 << 60) - 1 for key in keys]
        if not level:
            chosen = set(wanted)
            found = [(n, v + 68) for key, n, (_, v) in zip(keys, numbers, records) if key >> 60 == 3 and n in chosen]
            if found:
                yield at, block, found
            return
        for index, (_, v) in enumerate(records):
            end = bisect_right(wanted, numbers[index + 1]) if index + 1 < len(records) else len(wanted)
            part = wanted[bisect_left(wanted, numbers[index]):end]
            if part:
                yield from self.inodes(part, struct.unpack_from('<Q', block, v)[0])


def checksum(block):
    low = high = 0
    for word in struct.unpack(f'<{len(block) // 4 - 2}I', block[8:]):
        low += word
        high += low
    low, high = low % 0xffffffff, high % 0xffffffff
    first = 0xffffffff - (low + high) % 0xffffffff
    return struct.pack('<2I', first, 0xffffffff - (low + first) % 0xffffffff)


def copy_flags(system, data, listing):
    copies = dict(map(int, line.split()) for line in Path(listing).read_text().splitlines())
    flags = {copies[n]: struct.unpack_from('<I', block, at)[0] & ~COMPRESSED
             for _, block, found in Volume(system).inodes(sorted(copies)) for n, at in found}
    assert len(flags) == len(copies), f'{len(copies) - len(flags)} inodes not found'
    volume, changed = Volume(data, 'r+b'), 0
    for number, block, found in list(volume.inodes(sorted(n for n in flags if flags[n]))):
        assert checksum(block) == block[:8]
        block = bytearray(block)
        for n, at in found:
            struct.pack_into('<I', block, at, struct.unpack_from('<I', block, at)[0] | flags[n])
        block[:8] = checksum(bytes(block))
        volume.file.seek(number * volume.size)
        volume.file.write(block)
        changed += len(found)
    os.fsync(volume.file.fileno())
    assert changed == sum(1 for n in flags if flags[n])
    print(changed, 'flags set')


def copy(source, target):
    info = source.lstat()
    if source.is_symlink():
        os.symlink(os.readlink(source), target)
        os.lchown(target, info.st_uid, info.st_gid)
        pairs.append((info.st_ino, target.lstat().st_ino))
        return 1
    count = 1
    if source.is_dir():
        target.mkdir(exist_ok=True)
        count += sum(copy(entry, target / entry.name) for entry in sorted(source.iterdir()))
    elif source.is_file():
        shutil.copyfile(source, target)
    else:
        raise SystemExit(f'unexpected file type: {source}')
    names = set(os.listxattr(source))
    for name in names - {COMPRESSION, LINK} - ({FORK} if COMPRESSION in names else set()):
        os.setxattr(target, name, os.getxattr(source, name))
    os.chown(target, info.st_uid, info.st_gid)
    target.chmod(info.st_mode & 0o7777)
    os.utime(target, ns=(info.st_atime_ns, info.st_mtime_ns))
    pairs.append((info.st_ino, target.stat().st_ino))
    return count


if __name__ == '__main__':
    if sys.argv[1] == '--flags':
        copy_flags(*sys.argv[2:])
        sys.exit()
    template, data = Path(sys.argv[1]) / 'System/Library/Templates/Data', Path(sys.argv[2])
    if not template.is_dir():
        raise SystemExit(f'{template}: not a macOS system volume')
    if any(entry.name not in ('.fseventsd',) for entry in data.iterdir()):
        raise SystemExit(f'{data} is not empty')
    print(copy(template, data), 'entries copied')
    Path(sys.argv[3]).write_text(''.join(f'{a} {b}\n' for a, b in pairs))
