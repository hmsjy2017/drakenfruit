#!/usr/bin/env python3
"""make-isc.py OUTPUT: the iBoot System Container (isc.img.zst of the installer), 2 GiB with three empty volumes. Runs on a Mac.

Without volumes that have the Preboot, xART and Hardware roles launchd stops at mount-phase-1."""
import contextlib
import os
from pathlib import Path
import plistlib
import struct
import subprocess
import sys

ISC_ROLES = {'iSCPreboot': 0x10, 'xART': 0x100, 'Hardware': 0x140}


def run(*command, **keywords):
    return subprocess.run([str(part) for part in command], check=True, **keywords)


@contextlib.contextmanager
def attached(image, *options):
    command = ['hdiutil', 'attach', '-imagekey', 'diskimage-class=CRawDiskImage', '-nobrowse', '-plist', *options, image]
    device = plistlib.loads(run(*command, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL).stdout)['system-entities'][0]['dev-entry']
    try:
        yield device
    finally:
        run('hdiutil', 'detach', device, stdout=subprocess.DEVNULL)


def fletcher64(data):
    lo = hi = 0
    for (word,) in struct.iter_unpack('<I', data):
        lo = (lo + word) % 0xFFFFFFFF
        hi = (hi + lo) % 0xFFFFFFFF
    c0 = 0xFFFFFFFF - ((lo + hi) % 0xFFFFFFFF)
    c1 = 0xFFFFFFFF - ((lo + c0) % 0xFFFFFFFF)
    return struct.pack('<II', c0, c1)


def make_isc(raw, size):
    """The whole container, with the volume roles written into the superblocks."""
    with open(raw, 'wb') as stream:
        stream.truncate(size)
    with attached(raw, '-nomount') as device:
        run('newfs_apfs', '-C', device)
        container = run('diskutil', 'info', '-plist', device, stdout=subprocess.PIPE).stdout
        container = plistlib.loads(container)['APFSContainerReference']
        for name in ISC_ROLES:
            run('diskutil', 'apfs', 'addVolume', container, 'APFS', name, '-nomount', stdout=subprocess.DEVNULL)
    # diskutil refuses to set the xART and Hardware roles.
    with open(raw, 'r+b') as stream:
        for begin, end in list(extents(stream, size)):
            for offset in range(begin & ~4095, end, 4096):
                stream.seek(offset)
                block = bytearray(stream.read(4096))
                role = ISC_ROLES.get(block[704:960].split(b'\0')[0].decode(errors='replace')) if block[32:36] == b'APSB' else None
                if role and fletcher64(block[8:]) == block[:8]:
                    struct.pack_into('<H', block, 964, role)
                    block[:8] = fletcher64(block[8:])
                    stream.seek(offset)
                    stream.write(block)


def extents(stream, size):
    """Used ranges of a sparse file."""
    position = 0
    while position < size:
        try:
            start = os.lseek(stream.fileno(), position, os.SEEK_DATA)
        except OSError:
            return
        end = os.lseek(stream.fileno(), start, os.SEEK_HOLE)
        yield start, end
        position = end


if __name__ == '__main__':
    make_isc(Path(sys.argv[1]), 2 << 30)   # a volume needs 512 MiB, it cannot be smaller
