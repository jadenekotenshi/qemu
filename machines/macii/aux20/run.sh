#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# A/UX 2.0 on a Macintosh IIx (macii): 68030 and 68882, 32 MB RAM, Apple 8*24 card in slot 9.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-m68k ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-m68k ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-m68k ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-m68k ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The IIx starts from Apple's ROM, 97221136.rom; the 8*24 card from its ROM, 341-0868.bin.
# pram.img holds the PRAM. The disk is at SCSI ID 0. Notes: machines/macii/README.md in
# the QEMU source.
# Network: Apple's NuBus Ethernet card (A/UX's ae0) in slot A, on QEMU's user mode NAT:
#   A/UX is 10.0.2.15, this computer 10.0.2.2 (WRP for Archaic: 10.0.2.2:8080), DNS 10.0.2.3.
#   telnet port 32123 on this host reaches A/UX's telnetd.
# serial0 (the modem port) has a login: telnet port 32023 on this host.
# The terminal holds the QEMU monitor.
# Screen: AUX_MONITOR=3 (default) is the Two-Page 1152x870 B&W monitor, 0 the 21" 1152x870
#   colour monitor, 6 the 13" 640x480 colour monitor.
exec "$q" \
	-name "A/UX 2.0 68030 Macintosh IIx" \
	-M "macii,monitor=${AUX_MONITOR:-3},vrom=341-0868.bin" -m 32 -bios 97221136.rom \
	-drive file=pram.img,format=raw,if=mtd \
	-drive file=aux20.qcow2,if=none,id=hd0,format=qcow2 \
	-device scsi-hd,scsi-id=0,drive=hd0 \
	-nic user,model=ae6,hostfwd=tcp:127.0.0.1:32123-:23 \
	-serial telnet:127.0.0.1:32023,server=on,wait=off \
	-monitor stdio \
	"$@"
