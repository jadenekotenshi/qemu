#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Make a SIMH .tap image of 512-byte records, as a QIC cartridge has them.

usage: mktap.py OUT.tap FILE...     (a filemark comes after each file)
"""
import struct
import sys

if len(sys.argv) < 3:
    sys.exit(__doc__)
length = struct.pack('<I', 512)
with open(sys.argv[1], 'wb') as out:
    for name in sys.argv[2:]:
        with open(name, 'rb') as f:
            data = f.read()
        for i in range(0, len(data), 512):
            out.write(length + data[i:i + 512].ljust(512, b'\0') + length)
        out.write(bytes(4))
