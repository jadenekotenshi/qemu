#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SunOS 4.0.2 on a Sun386i (sun386i): 386, 16 MB RAM, 1152x900 with 256 colours.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-i386 ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-i386 ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-i386 ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-i386 ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The machine starts from Sun's boot PROM, revision 4.4. Without -bios it starts from
# LEMU's own. The disk is at SCSI ID 2, which SunOS calls sd2.
# Notes: machines/sun386i/README.md in the QEMU source.
#   ./run.sh -M sun386i,mono=on      the monochrome screen
#   change floppy0 FILE.img raw      in the monitor: a diskette in the drive
# Network: QEMU user networking (NAT). SunOS has the fixed address 192.168.1.38, so QEMU
# is given that network: telnet port 38623 on this host.
# The terminal holds the QEMU monitor.
exec "$q" \
	-name "SunOS 4.0.2 i386 Sun386i" \
	-M sun386i -m 16 -bios sun386i_v4.4_bootprom.bin \
	-drive file=sunos402.qcow2,if=scsi,unit=2,format=qcow2 \
	-drive file=nvram,if=mtd,format=raw \
	-nic user,net=192.168.1.0/24,host=192.168.1.10,dns=192.168.1.1,hostfwd=tcp:127.0.0.1:38623-192.168.1.38:23 \
	-monitor stdio \
	"$@"
