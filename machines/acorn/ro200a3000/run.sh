#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
# RISC OS 2.00 on a BBC A3000: ARM2, 4 MB RAM, VIDC1a, one 800 KB floppy drive,
# an ICS ideA IDE card with a 500 MB hard disc.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-arm ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-arm ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-arm ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-arm ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The A3000 starts from the RISC OS 2.00 ROM, riscos200.rom, and boots from the
# hard disc hd.qcow2 on the ICS IDE card, whose ROM (ics-ide.rom) holds IDEFS.
# cmos.bin holds the CMOS RAM (the settings of *Configure). The floppy drive is
# empty; the RISC OS 2.00 discs and the ICS utilities disc are in floppies/.
# -icount runs the ARM2 at a fixed pace, as RISC OS times the CPU at start.
# Notes: machines/acorn/README.md in the QEMU source. The terminal holds the
# QEMU monitor.
exec "$q" \
	-name "RISC OS 2.00 ARM2 A3000" \
	-M a3000,ics-ide-rom=ics-ide.rom -m 4M -bios riscos200.rom \
	-icount shift=7,align=on,sleep=on \
	-drive file=cmos.bin,format=raw,if=mtd \
	-drive file=hd.qcow2,format=qcow2,if=ide,index=0 \
	-monitor stdio \
	"$@"
