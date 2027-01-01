#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# OpenBSD 8.0/luna88k on an OMRON LUNA-88K (luna88k): MC88100, 64 MB RAM, 256 colors.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-m88k ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-m88k ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-m88k ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-m88k ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# Log in as root, password luna88k. Shut down with: shutdown -p now
# X11: startx. The ROM files l122hi.ic92 and l122lo.ic102 are in roms.
# This terminal is the QEMU monitor. Network: QEMU user networking (NAT), DHCP.
# From this computer: ssh -p 2389 root@localhost
exec "$q" \
	-name "OpenBSD 8.0 88100 LUNA-88K" \
	-M luna88k,planes=8 -m 64 -L roms \
	-drive file=nvram.bin,format=raw,if=mtd \
	-drive file=openbsd80.qcow2,format=qcow2,if=none,id=hd \
	-device scsi-hd,drive=hd,scsi-id=6 \
	-nic user,model=lance,hostfwd=tcp:127.0.0.1:2389-:22 \
	-serial null -serial null \
	-monitor stdio \
	"$@"
