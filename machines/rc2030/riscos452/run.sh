#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# RISC/os 4.52 on a MIPS RS2030 workstation (rs2030): R2000A, 16 MB RAM, 1280x1024 screen
# with 256 colours.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-mips64 ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-mips64 ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-mips64 ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-mips64 ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The RS2030 starts from its EPROM, rs2030.bin (MIPS's PROM 4.32 and the I/O processor's
# firmware). nvram.bin holds the PROM's settings and the clock. The disk is at SCSI ID 0.
# Notes: machines/rc2030/README.md in the QEMU source.
# -icount shift=6 runs the R2000 about as fast as the real one: the PROM waits for the
# I/O processor in counted loops, and fails when the R2000 runs much faster.
# Network: QEMU user networking (NAT). RISC/os has the fixed address 192.168.1.250, so
# QEMU is given that network: telnet port 41623 on this host.
# The terminal is the serial port tty1, with a login. Ctrl-A C switches between it and
# the QEMU monitor; Ctrl-A X stops QEMU at once.
exec "$q" \
	-name "RISC/os 4.52 MIPS RS2030" \
	-M rs2030,nvram=nvram.bin -m 16 -bios rs2030.bin -icount shift=6 \
	-drive file=riscos452.qcow2,format=qcow2,if=scsi,index=0 \
	-nic user,model=lance,net=192.168.1.0/24,host=192.168.1.10,dns=192.168.1.1,hostfwd=tcp:127.0.0.1:41623-192.168.1.250:23 \
	-serial mon:stdio \
	"$@"
