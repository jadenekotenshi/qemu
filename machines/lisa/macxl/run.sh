#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
# MacWorks XL 3.0 on a Macintosh XL (macxl): 68000, 1 MB RAM, 608x431 screen with square
# pixels, its internal 10 MB Widget hard disk and a 400K micro diskette drive.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-m68k ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-m68k ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-m68k ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-m68k ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The Mac XL starts from Apple's boot ROM 3A (341-0347-a and 341-0346-a, its two halves).
# The I/O board's floppy controller runs I/O ROM 88 (341-0281-d), and 341-0348-a is the
# screen kit's video state ROM, which gives the square pixels. QEMU finds all of them in
# this folder.
# pram.bin holds the parameter memory (what the battery keeps). widget.aif is the
# internal Widget, an AaruFormat image that keeps the 20-byte header of every block.
# Notes: machines/lisa in the QEMU source.
# -icount runs the 68000 at about 0.5 MIPS, as fast as the real one: the ROMs time the
# hardware with loops of instructions. align holds it to real time, also when the guest
# waits in a loop, so the clocks of UniPlus and XENIX keep time.
# The terminal holds the QEMU monitor.
exec "$q" \
	-name "MacWorks XL 3.0 68000 MACINTOSH XL" \
	-M macxl -m 1 \
	-icount shift=11,align=on,sleep=on \
	-global lisa-fdc.pram=pram.bin \
	-drive file=widget.aif,if=ide,format=aaruformat \
	-drive if=floppy \
	-monitor stdio \
	"$@"
