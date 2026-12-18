#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Make a disk to install RISCwindows 4.00 on RISC/os without a tape drive.

Usage: mkrwdisk.py TAPEDIR out.img

TAPEDIR holds the files of the RISCwindows 4.00 tape, one per tape file:
00000, 00001, ... (as in RISCwindows_4.00_Jan91.zip). The tape files are
tar archives; inst would read them from a QIC tape, which LEMU does not
have. This puts them on a disk (see mktardisk.py) with an install script
that does what inst does: extract them, make the symbolic links listed in
the package's bills of materials, uncompress the fonts.

Attach the disk as SCSI target 1 and, as root on RISC/os:

    dd if=/dev/rdsk/sdc0d1s0 count=1 >/dev/null 2>&1
    cd /tmp && tar xf /dev/rdsk/sdc0d1s0 && sh rwinstall.sh

The first read of a new disk fails once (the disk reports a reset).
"""

import io
import os
import subprocess
import sys
import tarfile

HERE = os.path.dirname(os.path.abspath(__file__))
# tape files: binaries, links, server, libraries, fonts (misc, oldX11,
# 100dpi, 75dpi), psview, manual pages, demos, contrib binaries
TAPE_FILES = ["00002", "00003", "00004", "00005", "00006", "00007",
              "00008", "00009", "00010", "00012", "00013", "00015"]
PARTS = [1, 2, 3, 4, 5, 6, 7, 9, 11, 12, 13, 14]
FONT_DIRS = ["misc", "75dpi", "100dpi", "oldX11"]


def links(tapedir):
    """Symbolic links from the BOMs in tape file 1 (the inst tools)."""
    out = []
    with tarfile.open(os.path.join(tapedir, "00001")) as tf:
        for m in tf.getmembers():
            name = m.name
            if (not name.endswith(".bom") or "/boms/" not in name or
                    "compat" in name):
                continue
            for line in tf.extractfile(m).read().decode().splitlines():
                f = line.split()
                if len(f) >= 6 and f[1].startswith("l"):
                    out.append((f[0], f[5]))
    return out


def script(tapedir):
    s = ["#!/bin/sh",
         "# Install RISCwindows 4.00 from the disk mkrwdisk.py made",
         "D=/dev/rdsk/sdc0d${1-1}s",
         "cd / || exit 1"]
    for part, tape in zip(PARTS, TAPE_FILES):
        s.append(f"echo tape file {tape}; "
                 f"tar xfb ${{D}}{part} 32 || exit 1")
    s.append("echo links")
    for path, target in links(tapedir):
        s.append(f"mkdir -p `dirname /{path}` 2>/dev/null; rm -f /{path}; "
                 f"ln -s {target} /{path}")
    for d in FONT_DIRS:
        s.append(f"echo fonts {d}; (cd /usr/X11/lib/X11/fonts/{d} && "
                 "/usr/X11/bin/uncompressFonts >/dev/null)")
    s.append("[ -c /dev/mouse ] || ln /dev/tty0 /dev/mouse")
    s.append("echo done")
    return "\n".join(s) + "\n"


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    tapedir, out = sys.argv[1], sys.argv[2]
    data = script(tapedir).encode()
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.USTAR_FORMAT) as tf:
        info = tarfile.TarInfo("rwinstall.sh")
        info.size, info.mode = len(data), 0o755
        tf.addfile(info, io.BytesIO(data))
    tarname = out + ".install.tar"
    with open(tarname, "wb") as f:
        f.write(buf.getvalue())
    files = [tarname] + [os.path.join(tapedir, t) for t in TAPE_FILES]
    subprocess.run([sys.executable, os.path.join(HERE, "mktardisk.py"), out]
                   + files, check=True)
    os.remove(tarname)


if __name__ == "__main__":
    main()
