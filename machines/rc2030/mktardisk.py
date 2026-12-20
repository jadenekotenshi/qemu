#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Put files on a raw disk image that RISC/os can read, one file per partition.

Usage: mktardisk.py out.img file1 [file2 ...]

The image gets a MIPS volume header, and file n goes in the next free
partition (0-7, 9, 11-15: 8 is the volume header, 10 the whole disk).
Attach it as a second SCSI disk, for example target 1:

    -drive file=out.img,format=raw,if=scsi,index=1

and read the files in RISC/os from /dev/rdsk/sdc0d1s<partition>, such as
a tar archive with: cd / && tar xvf /dev/rdsk/sdc0d1s0
"""

import struct
import sys

SECTOR = 512
VHMAGIC = 0x0BE5A941
VH_SECTORS = 16
PTYPE_VOLHDR, PTYPE_RAW, PTYPE_VOLUME = 0, 3, 6
FILE_PARTS = [0, 1, 2, 3, 4, 5, 6, 7, 9, 11, 12, 13, 14, 15]
# 15 heads, 56 sectors a track, as on the RISC/os 4.52 disk
HEADS, SECTORS = 15, 56


def volume_header(parts, total):
    pt = [(0, 0, 0)] * 16
    for n, (first, nblks) in parts.items():
        pt[n] = (nblks, first, PTYPE_RAW)
    pt[8] = (VH_SECTORS, 0, PTYPE_VOLHDR)
    pt[10] = (total, 0, PTYPE_VOLUME)
    vh = bytearray(SECTOR)
    struct.pack_into(">ihh", vh, 0, VHMAGIC, 0, 1)
    # device parameters at 24 (sys/dvh.h): cylinders, tracks, sectors
    cyls = (total + HEADS * SECTORS - 1) // (HEADS * SECTORS)
    struct.pack_into(">H", vh, 28, cyls)
    struct.pack_into(">H", vh, 32, HEADS)
    struct.pack_into(">HHH", vh, 38, SECTORS, SECTOR, 1)
    for n, (nblks, first, ptype) in enumerate(pt):
        struct.pack_into(">iii", vh, 312 + 12 * n, nblks, first, ptype)
    csum = -sum(struct.unpack(">127i", vh[:508])) & 0xFFFFFFFF
    struct.pack_into(">I", vh, 504, csum)
    return bytes(vh)


def main():
    if len(sys.argv) < 3 or len(sys.argv) - 2 > len(FILE_PARTS):
        sys.exit(__doc__)
    out, files = sys.argv[1], sys.argv[2:]
    parts, next_lbn = {}, VH_SECTORS
    with open(out, "wb") as img:
        img.seek(next_lbn * SECTOR)
        for n, name in zip(FILE_PARTS, files):
            with open(name, "rb") as f:
                data = f.read()
            nblks = (len(data) + SECTOR - 1) // SECTOR
            img.seek(next_lbn * SECTOR)
            img.write(data.ljust(nblks * SECTOR, b"\0"))
            parts[n] = (next_lbn, nblks)
            print(f"/dev/rdsk/sdc0dXs{n}: {name} ({len(data)} bytes)")
            next_lbn += nblks
        total = next_lbn + 64
        img.truncate(total * SECTOR)
        img.seek(0)
        img.write(volume_header(parts, total))


if __name__ == "__main__":
    main()
