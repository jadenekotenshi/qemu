#!/usr/bin/env python3
"""Make the RC2030/RS2030 EPROM image for LEMU from MAME's rs2030.zip.

The board has four 27C512 EPROMs of 64 KiB. The NEC V50 I/O processor
sees them as one 256 KiB image: U139 holds the even bytes and U140 the odd
bytes of the first 128 KiB, U142 the even and U141 the odd bytes of the
second 128 KiB. The image holds both the V50 firmware and the R2000 PROM.

Writes rs2030.bin, and nvram.bin (from ds1287.bin in the zip) if there is
no nvram.bin yet.
"""

import argparse
import os
import sys
import zipfile

CHIPS = {
    "u139": "50-00121",
    "u140": "50-00120",
    "u141": "50-00119",
    "u142": "50-00118",
}


def member(z, wanted):
    for name in z.namelist():
        if os.path.basename(name).lower() == wanted.lower():
            return z.read(name)
    sys.exit("%s has no %s" % (z.filename, wanted))


def main():
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("-r", "--rev", default="005", choices=["005", "003"],
                   help="005 = PROM 4.32 from 1991 (default), "
                        "003 = PROM 4.30 from 1989")
    p.add_argument("zip", help="MAME's rs2030.zip")
    p.add_argument("outdir", nargs="?", default=".",
                   help="where to write the files (default: here)")
    a = p.parse_args()

    with zipfile.ZipFile(a.zip) as z:
        chip = {}
        for u, part in CHIPS.items():
            chip[u] = member(z, "%s__%s.%s" % (part, a.rev, u))
            if len(chip[u]) != 0x10000:
                sys.exit("%s: %s is not 64 KiB" % (a.zip, u))
        nvram = member(z, "ds1287.bin")

    rom = bytearray(0x40000)
    rom[0x00000:0x20000:2] = chip["u139"]
    rom[0x00001:0x20000:2] = chip["u140"]
    rom[0x20000:0x40000:2] = chip["u142"]
    rom[0x20001:0x40000:2] = chip["u141"]

    out = os.path.join(a.outdir, "rs2030.bin")
    with open(out, "wb") as f:
        f.write(rom)
    print("wrote", out)

    out = os.path.join(a.outdir, "nvram.bin")
    if os.path.exists(out):
        print("kept", out)
    elif len(nvram) != 64:
        sys.exit("%s: ds1287.bin is not 64 bytes" % a.zip)
    else:
        with open(out, "wb") as f:
            f.write(nvram)
        print("wrote", out)


if __name__ == "__main__":
    main()
