#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Make a disk to install a built X11R5 tree on RISC/os.

Usage: mkx11r5disk.py X11R5.tar out.img

X11R5.tar holds an X11R5 tree already built on RISC/os (X11R5/mit with
its objects and programs), as in RISCos_X11R5.tar.zip. This puts
X11R5/mit on a disk (see mktardisk.py) with every file at the same time,
so that make install copies the programs and compiles nothing: in the
archive the sources are newer than the programs.

Attach the disk as SCSI target 1 and, as root on RISC/os, with RISCwindows
installed (its links in /usr/X11 then point to /usr/X11R5):

    dd if=/dev/rdsk/sdc0d1s0 count=1 >/dev/null 2>&1
    mkdir -p /usr/X11R5/bin /usr/X11R5/lib/X11 /usr/X11R5/include/X11
    mkdir -p /usr/X11R5/man
    cd /usr/X11 && for d in bin lib include man; do
        rm -f $d; ln -s ../X11R5/$d $d; done
    cd /usr/src && tar xfb /dev/rdsk/sdc0d1s0 20
    cd X11R5/mit && make install > ../install.log 2>&1
    cd /usr/src && rm -rf X11R5

The tree takes 210 MB in /usr while it is there, X11R5 itself 70 MB.
"""

import os
import subprocess
import sys
import tarfile

HERE = os.path.dirname(os.path.abspath(__file__))
WHEN = 938304000    # one time for every file (1999-09-26)


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    src, out = sys.argv[1], sys.argv[2]
    tarname = out + ".mit.tar"
    with tarfile.open(src) as tin, \
            tarfile.open(tarname, "w", format=tarfile.USTAR_FORMAT) as tout:
        for m in tin:
            if m.name not in ("X11R5", "X11R5/mit") and \
                    not m.name.startswith("X11R5/mit/"):
                continue
            m.mtime = WHEN
            m.uid = m.gid = 0
            m.uname, m.gname = "root", "other"
            tout.addfile(m, tin.extractfile(m) if m.isfile() else None)
    subprocess.run([sys.executable, os.path.join(HERE, "mktardisk.py"),
                    out, tarname], check=True)
    os.remove(tarname)


if __name__ == "__main__":
    main()
