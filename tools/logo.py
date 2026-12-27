#!/usr/bin/env python3
"""logo.py APPLELOGO.im4p OUT: boot logo from the IPSW (iBootIm, LZSS, luma+alpha) to BGRA on black."""
import struct, sys


def lzss(data, size):
    ring, at, out, i, flags = bytearray(b' ' * 4096), 4096 - 18, bytearray(), 0, 0
    while len(out) < size:
        flags >>= 1
        if not flags & 0x100:
            flags = data[i] | 0xff00; i += 1
        if flags & 1:
            chunk = [data[i]]; i += 1
        else:
            start, chunk = data[i] | (data[i + 1] & 0xf0) << 4, range((data[i + 1] & 15) + 3); i += 2
        for n in chunk:
            byte = n if flags & 1 else ring[(start + n) & 4095]
            out.append(byte); ring[at] = byte; at = (at + 1) & 4095
    return bytes(out[:size])


image = open(sys.argv[1], 'rb').read()
image = image[image.index(b'iBootIm\0'):]
packing, fmt, width, height = struct.unpack_from('<4s4sHH', image, 12)
if (packing, fmt) != (b'sszl', b'yerg'):
    sys.exit(f'unknown logo format: {packing} {fmt}')
pixels = lzss(image[64:], width * height * 2)
out = bytearray(struct.pack('<II', width, height))
for grey, alpha in zip(pixels[::2], pixels[1::2]):
    out += bytes([grey * (255 - alpha) // 255] * 3 + [0])   # alpha: 0 is opaque
open(sys.argv[2], 'wb').write(out)
