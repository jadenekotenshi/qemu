#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
# RISC iX 1.21 on an Acorn A540: ARM3, 8 MB RAM, VIDC1a, AKA31 SCSI card with a
# 270 MB disc, AKA25 Ethernet card.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-arm ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-arm ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-arm ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-arm ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# RISC OS 3.10 (riscos310.rom) starts, runs $.!Boot from the SCSI disc
# (hd.qcow2) and that boots RISC iX; hold Shift at power on to stay in RISC OS.
# The SCSI card's ROM is aka31.rom; cmos.bin holds the CMOS RAM (*Configure).
# -icount runs the ARM3 at a fixed pace, as RISC OS times the CPU at start.
# The network is QEMU's user network: the A540 is 10.0.2.15, its telnet is
# 127.0.0.1:2323 on this machine. Log in as root, password "password".
# Notes: machines/acorn/README.md in the QEMU source. The terminal holds the
# QEMU monitor.
exec "$q" \
	-name "RISC iX 1.21 ARM3 A540" \
	-M a540,scsi-rom=aka31.rom -m 8M -bios riscos310.rom \
	-icount shift=6,align=on,sleep=on \
	-drive file=cmos.bin,format=raw,if=mtd \
	-drive file=hd.qcow2,format=qcow2,if=scsi,index=0 \
	-nic user,hostfwd=tcp:127.0.0.1:2323-:23 \
	-monitor stdio \
	"$@"
