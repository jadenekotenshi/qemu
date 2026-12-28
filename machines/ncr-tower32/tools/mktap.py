#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Make a tape image (SIMH .tap) from the files of a tape.

Usage: mktap.py OUT.tap FILE...

Each FILE is one file of the tape, in order; an empty one is a filemark
only. The records have 512 bytes, as on a QIC tape.
"""
import struct
import sys

RECORD = 512
END = 0xffffffff


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__.strip())
    with open(sys.argv[1], 'wb') as out:
        for name in sys.argv[2:]:
            with open(name, 'rb') as f:
                while data := f.read(RECORD):
                    size = struct.pack('<I', RECORD)
                    out.write(size + data.ljust(RECORD, b'\0') + size)
            out.write(struct.pack('<I', 0))
        # One filemark after the last file, then blank tape: NCR's Visual
        # Administrator looks for that. Without the end marker, QEMU fills
        # the last sector of the image with zeros, and those are filemarks.
        out.write(struct.pack('<I', END))


main()
