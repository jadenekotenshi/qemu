#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
# RISC OS 3.10 on an Acorn A5000: ARM3, 4 MB RAM, VIDC1a, a 1.6 MB floppy
# drive and a 512 MB IDE hard disc on the 82C710.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-arm ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-arm ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-arm ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-arm ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The A5000 starts from the RISC OS 3.10 ROM, riscos310.rom, and boots from
# the IDE hard disc hd.qcow2 (ADFS). cmos.bin holds the CMOS RAM (the
# settings of *Configure). The floppy drive is empty; the RISC OS 3.10 discs
# are in floppies/.
# -icount runs the ARM3 at a fixed pace, as RISC OS times the CPU at start.
# The network card is an Acorn AEH54 (Ether3) on QEMU's user network, with
# its ROM in ether3.rom; the boot sequence starts TCP/IP on it.
# Notes: machines/acorn/README.md in the QEMU source. The terminal holds the
# QEMU monitor.
exec "$q" \
	-name "RISC OS 3.10 ARM3 A5000" \
	-M a5000 -m 4M -bios riscos310.rom \
	-icount shift=6,align=on,sleep=on \
	-drive file=cmos.bin,format=raw,if=mtd \
	-drive file=hd.qcow2,format=qcow2,if=ide,index=0 \
	-nic user,model=ether3 \
	-monitor stdio \
	"$@"
