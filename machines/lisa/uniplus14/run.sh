#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
# UniPlus+ UNIX System V 1.4 on a Lisa 2/10 (lisa210): 68000, 1 MB RAM, 720x364 screen,
# its internal 10 MB Widget hard disk and a 400K micro diskette drive.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-m68k ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-m68k ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-m68k ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-m68k ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The Lisa starts from Apple's boot ROM H (341-0175-h and 341-0176-h, its two halves).
# The I/O board's floppy controller runs I/O ROM 88 (341-0281-d), and vidstate.rom is
# the video state ROM, which also holds the machine's serial number: this one has the
# number UniPlus's boot program was serialized to, or it stops with "Sorry, but this is
# not the right computer". QEMU finds all of them in this folder.
# pram.bin holds the parameter memory (what the battery keeps). widget.aif is the
# internal Widget, an AaruFormat image that keeps the 20-byte header of every block.
# UniPlus drives the Widget as a ProFile, which sends each block's tag first:
# tags-first keeps UniPlus's data and tag in their places in the image.
# Serial A (/dev/tty0) is not connected; Serial B (/dev/tty1, a login at 9600 baud) is
# a terminal in the QEMU window (View menu).
# Notes: machines/lisa in the QEMU source.
# -icount runs the 68000 at about 0.5 MIPS, as fast as the real one: the ROMs time the
# hardware with loops of instructions. align holds it to real time, also when the guest
# waits in a loop, so the clocks of UniPlus and XENIX keep time.
# The terminal holds the QEMU monitor.
exec "$q" \
	-name "UniPlus 1.4 68000 LISA 2/10" \
	-M lisa210 -m 1 \
	-icount shift=11,align=on,sleep=on \
	-global lisa-fdc.pram=pram.bin \
	-drive file=widget.aif,if=ide,format=aaruformat \
	-global lisa-profile.tags-first=on \
	-drive if=floppy \
	-serial null -serial vc \
	-monitor stdio \
	"$@"
