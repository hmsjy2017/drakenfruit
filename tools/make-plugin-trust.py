#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""make-plugin-trust.py <plugin directory or -> <module> [hash...]: a trust module (version 2) with the hashes of the built plug-ins."""
import json
from pathlib import Path
import struct
import sys
import uuid

plugin, output = Path(sys.argv[1]), Path(sys.argv[2])
hashes = set(map(bytes.fromhex, sys.argv[3:]))
for name in ('trust.json', 'shader-cache-trust.json') if sys.argv[1] != '-' else ():
    def collect(value):
        if isinstance(value, dict):
            for v in value.values():
                collect(v)
        elif isinstance(value, list):
            for v in value:
                collect(v)
        elif isinstance(value, str) and len(value) == 40 and not set(value) - set('0123456789abcdef'):
            hashes.add(bytes.fromhex(value))
    collect(json.loads((plugin / name).read_text()))
hashes = sorted(hashes)
identifier = uuid.uuid5(uuid.NAMESPACE_URL, 'dragon-q8b:' + ''.join(h.hex() for h in hashes))
output.write_bytes(struct.pack('<I16sI', 2, identifier.bytes, len(hashes)) + b''.join(h + bytes([2, 0, 0, 0]) for h in hashes))
print(f'{output}: {len(hashes)} hashes')
