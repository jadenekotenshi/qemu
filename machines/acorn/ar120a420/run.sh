#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
# Arthur 1.20 on an Acorn Archimedes 420: ARM2, 2 MB RAM, VIDC1a, an 800 KB
# floppy drive and a 20 MB ST506 hard disc on the HD63463.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-arm ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-arm ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-arm ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-arm ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The A420 starts from the Arthur 1.20 ROM, arthur120.rom, with the ST506
# hard disc hd.qcow2 (615 cylinders, 4 heads, 32 sectors of 256 bytes: ADFS
# drive 4). cmos.bin holds the CMOS RAM (the settings of *Configure). The
# floppy drive is empty; the Arthur 1.20 Welcome disc is in floppies/.
# -icount runs the ARM2 at a fixed pace, as Arthur times the CPU at start.
# Notes: machines/acorn/README.md in the QEMU source. The terminal holds the
# QEMU monitor.
exec "$q" \
	-name "Arthur 1.20 ARM2 A420" \
	-M a420 -m 2M -bios arthur120.rom \
	-icount shift=7,align=on,sleep=on \
	-drive file=cmos.bin,format=raw,if=mtd \
	-drive file=hd.qcow2,format=qcow2,if=ide,index=0 \
	-nic none \
	-monitor stdio \
	"$@"
