#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
# RISC OS 3.50 on an Acorn Risc PC 600: ARM610, 16 MB RAM, 2 MB VRAM, VIDC20, a 1.6 MB floppy drive, a 512 MB IDE hard disc.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-arm ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-arm ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-arm ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-arm ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The Risc PC starts from the RISC OS 3.50 ROM, riscos350.rom, and boots from
# the IDE hard disc hd.qcow2 (ADFS). cmos.bin holds the CMOS RAM (the
# settings of *Configure). The floppy drive is empty.
# The network card is an Acorn AEH54 (Ether3) on QEMU's user network, with
# its ROM in ether3.rom; the boot sequence starts TCP/IP on it.
# Notes: machines/acorn/README.md in the QEMU source. The terminal holds the
# QEMU monitor.
exec "$q" \
	-name "RISC OS 3.50 ARM610 RISC PC 600" \
	-M riscpc600 -m 16M -bios riscos350.rom \
	-drive file=cmos.bin,format=raw,if=mtd \
	-drive file=hd.qcow2,format=qcow2,if=ide,index=0 \
	-nic user,model=ether3 \
	-monitor stdio \
	"$@"
