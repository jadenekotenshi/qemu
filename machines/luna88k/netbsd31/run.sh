#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# NetBSD 3.1/luna88k on an OMRON LUNA-88K (luna88k): MC88100, 64 MB RAM.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-m88k ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-m88k ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-m88k ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-m88k ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# Log in as root, no password. Shut down with: shutdown -p now
# X11: startx. The ROM files l122hi.ic92 and l122lo.ic102 are in roms.
# This terminal is the QEMU monitor. Network: QEMU user networking (NAT), DHCP.
exec "$q" \
	-name "NetBSD 3.1 88100 LUNA-88K" \
	-M luna88k -m 64 -L roms \
	-drive file=nvram.bin,format=raw,if=mtd \
	-drive file=netbsd31.qcow2,format=qcow2,if=none,id=hd \
	-device scsi-hd,drive=hd,scsi-id=6 \
	-nic user \
	-serial null -serial null \
	-monitor stdio \
	"$@"
