#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
# RISC iX 1.21 on an Acorn R140: ARM2, 4 MB RAM, VIDC1a, the internal ST506
# controller with two 64 MB discs, AKA25 Ethernet card.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-arm ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-arm ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-arm ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-arm ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# RISC OS 3.10 (riscos310.rom) starts, runs $.!Boot on the first ST506 disc
# (st0.qcow2, ADFS on its first 4 MB) and that boots RISC iX: root and swap on
# st0, /usr on st1.qcow2. Hold Shift at power on to stay in RISC OS.
# cmos.bin holds the CMOS RAM (*Configure).
# -icount runs the ARM2 at a fixed pace, as RISC OS times the CPU at start.
# The network is QEMU's user network: the R140 is 10.0.2.15, its telnet is
# 127.0.0.1:2323 on this machine. Log in as root, password "password".
# Notes: machines/acorn/README.md in the QEMU source. The terminal holds the
# QEMU monitor.
exec "$q" \
	-name "RISC iX 1.21 ARM2 R140" \
	-M r140 -m 4M -bios riscos310.rom \
	-icount shift=7,align=on,sleep=on \
	-drive file=cmos.bin,format=raw,if=mtd \
	-drive file=st0.qcow2,format=qcow2,if=ide,index=0 \
	-drive file=st1.qcow2,format=qcow2,if=ide,index=1 \
	-nic user,hostfwd=tcp:127.0.0.1:2323-:23 \
	-monitor stdio \
	"$@"
