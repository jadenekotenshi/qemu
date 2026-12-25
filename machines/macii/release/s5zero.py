#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Zero the free blocks of a big-endian System V file system (A/UX 0.7 and 1.1, type
# 5.2) in a disk image, before a kit is packed. Run it on a copy, after the guest was
# shut down cleanly. The free list is a chain: a block that holds the next part of the
# list keeps that part, and the rest of the block is zeroed.
# START is the partition's first 512-byte sector in the Apple partition map
# ("A/UX Root"). Without --write it only counts.
# usage: python3 -I s5zero.py IMAGE START [--write]
import struct
import sys

if len(sys.argv) not in (3, 4) or sys.argv[3:] not in ([], ["--write"]):
    sys.exit("usage: s5zero.py IMAGE START [--write]")
write = sys.argv[3:] == ["--write"]
part = int(sys.argv[2]) * 512
f = open(sys.argv[1], "r+b" if write else "rb")
NICFREE = 50

# struct filsys, big-endian with 2-byte alignment (68k), at 512 bytes into the partition
f.seek(part + 512)
sb = f.read(512)
magic, kind = struct.unpack(">II", sb[504:512])
if magic != 0xfd187e20 or kind not in (1, 2, 3):
    sys.exit("no System V file system at that sector")
bsize = 512 << (kind - 1)
isize, fsize, nfree = struct.unpack(">HIH", sb[:8])
free = struct.unpack(">50I", sb[8:208])
tfree = struct.unpack(">I", sb[426:430])[0]


def rd(n):
    f.seek(part + n * bsize)
    return f.read(bsize)


# read the whole list first: {block: the bytes at its start to keep}
keep = {}
chain = []
while nfree:
    if nfree > NICFREE:
        sys.exit("bad free list: %d entries" % nfree)
    for b in free[1:nfree]:
        chain.append((b, 0))
    b = free[0]
    if b == 0:
        break
    chain.append((b, 4 + 4 * NICFREE))
    if len(chain) > fsize:
        sys.exit("the free list has a loop")
    blk = rd(b)
    nfree = struct.unpack(">I", blk[:4])[0]
    free = struct.unpack(">50I", blk[4:204])
for b, k in chain:
    if b < isize or b >= fsize or b in keep:
        sys.exit("bad free list: block %d" % b)
    keep[b] = k
if len(keep) != tfree:
    sys.exit("the free list has %d blocks, the superblock says %d" % (len(keep), tfree))
dirty = 0
for b, k in keep.items():
    blk = rd(b)
    if any(blk[k:]):
        dirty += 1
        if write:
            f.seek(part + b * bsize + k)
            f.write(bytes(bsize - k))
print("%d blocks of %d bytes, %d free, %d not zero%s"
      % (fsize, bsize, len(keep), dirty, ", zeroed" if write else ""))
