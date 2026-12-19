#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
"""Turn a raw ProFile or Widget image (532-byte blocks) into a BLU image.

QEMU's lisa-profile device keeps a raw image's blocks data first (512
bytes), then the tag (20 bytes), for a ProFile and a Widget alike. A Basic
Lisa Utility (BLU) image starts with the drive's description block, then has
every block in that order. Aaru converts BLU to AaruFormat with the tags:

    raw2blu.py profile.img profile.blu
    aaru image convert profile.blu profile.aif

A Widget's tags need libaaruformat ef4ff8c or newer (the one LEMU builds
with): an Aaru that bundles an older one drops them when it writes the
AaruFormat image.
"""

import argparse
import sys

BLOCK = 532


def header(blocks, widget):
    """The drive's description, as the drive gives it for block $FFFFFF."""
    h = bytearray(BLOCK)
    if widget:
        h[0:13] = b"WIDGET-10    "
        h[14] = 0x01
    else:
        h[0:13] = b"PROFILE 10   " if blocks > 9728 else b"PROFILE      "
        h[15] = 0x10 if blocks > 9728 else 0x00
    h[16] = 0x03
    h[17] = 0x98
    h[18:21] = blocks.to_bytes(3, "big")
    h[21:23] = BLOCK.to_bytes(2, "big")
    h[23] = 0x20
    h[26:32] = b"\xff" * 6
    return bytes(h)


def main():
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("--widget", action="store_true",
                   help="the image is a Widget's")
    p.add_argument("raw")
    p.add_argument("blu")
    a = p.parse_args()

    with open(a.raw, "rb") as f:
        raw = f.read()
    if len(raw) % BLOCK:
        sys.exit(f"{a.raw}: not a whole number of {BLOCK}-byte blocks")
    blocks = len(raw) // BLOCK

    with open(a.blu, "wb") as out:
        out.write(header(blocks, a.widget))
        out.write(raw)


if __name__ == "__main__":
    main()
