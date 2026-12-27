#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Turn ImageDisk (.imd) floppy images into raw ones for LEMU.

usage: imd2img.py FLOPPY.imd... OUTDIR
"""
import os
import sys


def convert(name, out):
    with open(name, 'rb') as f:
        d = f.read()
    p = d.index(b'\x1a') + 1        # after the comment
    sectors = {}
    bad = 0
    while p < len(d):
        cylinder, head, count, size = d[p + 1:p + 5]
        size = 128 << size
        p += 5
        numbers = d[p:p + count]
        # the maps of cylinder and head numbers are there only if asked for
        p += count * (1 + (head >> 7 & 1) + (head >> 6 & 1))
        for number in numbers:
            kind = d[p]
            p += 1
            if kind == 0:           # no data
                data = bytes(size)
            elif kind & 1:
                data = d[p:p + size]
                p += size
            else:                   # one byte, repeated
                data = d[p:p + 1] * size
                p += 1
            bad += kind == 0 or kind > 4
            sectors[cylinder, head & 1, number] = data
    with open(out, 'wb') as f:
        for key in sorted(sectors):
            f.write(sectors[key])
    print(f'{out}: {len(sectors)} sectors, {bad} bad')


if __name__ == '__main__':
    if len(sys.argv) < 3 or not os.path.isdir(sys.argv[-1]):
        sys.exit(__doc__)
    for name in sys.argv[1:-1]:
        base = os.path.splitext(os.path.basename(name))[0]
        convert(name, os.path.join(sys.argv[-1], base + '.img'))
