#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
"""Show or set the serial number held in a Lisa video state ROM.

The Lisa keeps its serial number in bit 7 of the first 56 bytes of each
half of the 256-byte video state ROM (vidstate.rom). The boot ROM's RDSERN
reads each half as a $FF sync byte and 12 nibbles, the half at $80 first,
and checks that the last three nibbles, as a decimal number, equal the sum
of all the others less 60. Software serialized to a Lisa (the Office System
tools, UniPlus) only runs on a machine with that serial number.

    vidstate-serial.py vidstate.rom
    vidstate-serial.py vidstate.rom 064103421590256930150660 new.rom

The 24 nibbles are the two halves after their sync bytes, in hex.
"""

import sys


def halves(rom):
    """The 12 nibbles after the sync byte of each half, first block first."""
    out = []
    for base in (0x80, 0x00):
        bits = "".join(str((rom[base + i] >> 7) & 1) for i in range(56))
        twice = bits + bits
        at = twice.find("1" * 8)
        if at < 0:
            sys.exit("no sync byte in the half at $%02X" % base)
        data = twice[at + 8:at + 8 + 48]
        out.append([int(data[k:k + 4], 2) for k in range(0, 48, 4)])
    return out


def checksum_ok(nibbles):
    """RDSERN's check over the 28 nibbles: sync, 12, sync, 12."""
    a = [15, 15] + nibbles[:12] + [15, 15] + nibbles[12:]
    return a[24] * 100 + a[25] * 10 + a[26] == sum(a[:24]) + a[27] - 60


def main():
    if len(sys.argv) not in (2, 4):
        sys.exit(__doc__)
    rom = bytearray(open(sys.argv[1], "rb").read())
    if len(rom) != 256:
        sys.exit("a video state ROM is 256 bytes")

    if len(sys.argv) == 2:
        first, second = halves(rom)
        nib = first + second
        print("".join("%x" % n for n in nib),
              "checksum ok" if checksum_ok(nib) else "checksum BAD")
        return

    text = sys.argv[2]
    if len(text) != 24:
        sys.exit("give 24 hex nibbles")
    nib = [int(c, 16) for c in text]
    if not checksum_ok(nib):
        sys.exit("those nibbles fail the boot ROM's checksum")
    for base, block in ((0x80, nib[:12]), (0x00, nib[12:])):
        bits = "1" * 8 + "".join("{:04b}".format(n) for n in block)
        for i in range(56):
            rom[base + i] = (rom[base + i] & 0x7f) | (int(bits[i]) << 7)
    open(sys.argv[3], "wb").write(rom)
    first, second = halves(rom)
    assert first + second == nib


if __name__ == "__main__":
    main()
