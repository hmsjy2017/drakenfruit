#!/usr/bin/env python3
"""system.py PROFILE.toml CACHE OS=PARTITION SystemOS=PARTITION App=PARTITION

Take the three macOS system volumes from Apple's server and write them to partitions. Only these members of the IPSW are
downloaded, with range requests. The key of an encrypted volume is published by Apple; the ipsw tool finds it. Every partition is
read back and compared with the SHA-256 in the profile. CACHE keeps an unfinished download, so a repeated run continues it."""
import concurrent.futures
import hashlib
import os
from pathlib import Path
import plistlib
import subprocess
import sys
import time
import tomllib
import urllib.request
import zipfile

CHUNK, WORKERS = 16 << 20, 8
COMPONENTS = {'OS': ('OS', 'os'), 'SystemOS': ('Cryptex1,SystemOS', 'systemos'), 'App': ('Cryptex1,AppOS', 'app')}


class Remote:
    """The seekable file zipfile wants, over HTTP range requests."""

    def __init__(self, url):
        self.url, self.at = url, 0
        with urllib.request.urlopen(urllib.request.Request(url, method='HEAD'), timeout=60) as reply:
            self.size = int(reply.headers['Content-Length'])

    def range(self, start, size):
        for attempt in range(6):
            try:
                request = urllib.request.Request(self.url, headers={'Range': f'bytes={start}-{start + size - 1}'})
                with urllib.request.urlopen(request, timeout=60) as reply:
                    data = reply.read()
                if len(data) == size:
                    return data
            except OSError as error:
                print(f'  retry at {start}: {error}', flush=True)
            time.sleep(2 ** attempt)
        raise SystemExit('Apple\'s server does not answer; run the installer again, it continues from here')

    def seekable(self):
        return True

    def seek(self, offset, whence=0):
        self.at = offset + (0, self.at, self.size)[whence]
        return self.at

    def tell(self):
        return self.at

    def read(self, size=-1):
        size = min(self.size - self.at, size if size >= 0 else self.size)
        data = self.range(self.at, size) if size else b''
        self.at += size
        return data


def member_start(remote, info):
    header = remote.range(info.header_offset, 30)
    return info.header_offset + 30 + int.from_bytes(header[26:28], 'little') + int.from_bytes(header[28:30], 'little')


def download(remote, info, path):
    """A stored member, in parallel pieces; finished pieces are listed beside the file."""
    begin, size, done = member_start(remote, info), info.file_size, path.with_suffix(path.suffix + '.pieces')
    have = set(map(int, done.read_text().split())) if done.exists() and path.exists() else set()
    todo = [n for n in range(-(-size // CHUNK)) if n not in have]
    with open(path, 'r+b' if have else 'w+b') as output, open(done, 'a' if have else 'w') as log, \
            concurrent.futures.ThreadPoolExecutor(WORKERS) as pool:
        output.truncate(size)

        def piece(number):
            data = remote.range(begin + number * CHUNK, min(CHUNK, size - number * CHUNK))
            os.pwrite(output.fileno(), data, number * CHUNK)
            return number
        shown = 0
        for count, number in enumerate(concurrent.futures.as_completed([pool.submit(piece, n) for n in todo]), len(have) + 1):
            log.write(f'{number.result()}\n')
            log.flush()
            percent = 100 * count * CHUNK // max(size, 1)
            if percent >= shown + 5:
                shown = percent
                print(f'  {path.name}: {min(percent, 100)} %', flush=True)


def matches(partition, size, expected):
    digest = hashlib.sha256()
    with open(partition, 'rb') as stream:
        while size and (data := stream.read(min(CHUNK, size))):
            digest.update(data)
            size -= len(data)
    return not size and digest.hexdigest() == expected


def main():
    profile, cache = tomllib.loads(Path(sys.argv[1]).read_text()), Path(sys.argv[2])
    cache.mkdir(parents=True, exist_ok=True)
    remote = Remote(profile['ipsw']['url'])
    archive = zipfile.ZipFile(remote)
    manifest = plistlib.loads(archive.read('BuildManifest.plist'))
    if manifest['ProductBuildVersion'] != profile['ipsw']['build']:
        raise SystemExit('the IPSW is another build')
    identity = next(item for item in manifest['BuildIdentities'] if item['Info']['DeviceClass'] == profile['ipsw']['device_class'])
    for target in sys.argv[3:]:
        name, partition = target.split('=', 1)
        component, key = COMPONENTS[name]
        expected, stamp = profile['root'][key + '_image_sha256'], cache / f'{name}.written'
        if stamp.exists() and matches(partition, int(stamp.read_text()), expected):
            print(f'{name}: already on {partition}', flush=True)
            continue
        info = archive.getinfo(identity['Manifest'][component]['Info']['Path'])
        path = cache / Path(info.filename).name
        print(f'{name}: {info.file_size / 1e9:.1f} GB from Apple', flush=True)
        if info.compress_type == zipfile.ZIP_STORED:
            download(remote, info, path)
        else:
            path.write_bytes(archive.read(info))
        with open(partition, 'rb') as device:
            room = device.seek(0, 2)
        if path.suffix == '.aea':
            # ipsw names its output after the archive: a link leads it to the partition.
            link = cache / 'out' / path.stem
            link.parent.mkdir(exist_ok=True)
            link.unlink(missing_ok=True)
            link.symlink_to(partition)
            print(f'{name}: decrypting to {partition}', flush=True)
            # It fails at the very end, asking for the size of a "file" that is a partition. The SHA-256 below decides.
            log = subprocess.run(['ipsw', 'fw', 'aea', path, '-o', link.parent], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        else:
            with open(path, 'rb') as source, open(partition, 'r+b') as device:
                while data := source.read(CHUNK):
                    device.write(data)
        os.sync()
        size = container_size(partition)
        if size > room or not matches(partition, size, expected):
            raise SystemExit(f'{name}: the volume differs from the expected one' + (f'\n{log.stdout}' if path.suffix == '.aea' else ''))
        stamp.write_text(str(size))
        for used in (path, path.with_suffix(path.suffix + '.pieces')):
            used.unlink(missing_ok=True)
        print(f'{name}: verified', flush=True)


def container_size(partition):
    """The image is exactly one APFS container: block size times block count of its superblock."""
    with open(partition, 'rb') as stream:
        block = stream.read(4096)
    if block[32:36] != b'NXSB':
        raise SystemExit(f'{partition}: no APFS container')
    return int.from_bytes(block[36:40], 'little') * int.from_bytes(block[40:48], 'little')


if __name__ == '__main__':
    main()
