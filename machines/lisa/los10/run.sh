#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
# Lisa Office System 1.0 on a Lisa (lisa, the Lisa 1): 68000, 1 MB RAM, 720x364 screen,
# a 5 MB ProFile on the parallel port and two Twiggy diskette drives.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-m68k ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-m68k ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-m68k ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-m68k ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The Lisa starts from Apple's boot ROM H (341-0175-h and 341-0176-h, its two halves).
# The I/O board's floppy controller runs the Twiggy I/O ROM (341-0138f.bin), and
# vidstate.rom is the video state ROM, which also holds the machine's serial number: the
# Office System tools installed here are bound to it. QEMU finds all of them in this folder.
# pram.bin holds the parameter memory (what the battery keeps): the Lisa OS keeps its
# device list there. profile.aif is the ProFile, an AaruFormat image that keeps the 20-byte
# tag of every block. floppy0 is the upper Twiggy drive, floppy1 the lower one.
# Notes: machines/lisa in the QEMU source.
# -icount runs the 68000 at about 0.5 MIPS, as fast as the real one: the ROMs time the
# hardware with loops of instructions. align holds it to real time, also when the guest
# waits in a loop, so the clocks of UniPlus and XENIX keep time.
# The terminal holds the QEMU monitor.
exec "$q" \
	-name "Lisa Office System 1.0 68000 LISA" \
	-M lisa -m 1 \
	-icount shift=11,align=on,sleep=on \
	-global lisa-fdc.pram=pram.bin \
	-drive file=profile.aif,if=ide,format=aaruformat \
	-drive if=floppy,index=0 \
	-drive if=floppy,index=1 \
	-monitor stdio \
	"$@"
