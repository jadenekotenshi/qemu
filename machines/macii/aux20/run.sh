#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# A/UX 2.0 on a Macintosh IIx (macii): 68030 and 68882, 32 MB RAM, Apple 8*24 card in slot 9.
# No kit yet: an example. QEMU is qemu-system-m68k on the PATH, or $QEMU.
cd "$(dirname "$0")" || exit 1
# The IIx starts from Apple's ROM, 97221136.rom; the 8*24 card from its ROM, 341-0868.bin.
# pram.img holds the PRAM (an empty file works). The disk is at SCSI ID 0.
# Notes: machines/macii/README.md in the QEMU source.
# Network: none. serial0 (the modem port) has a login once /etc/inittab runs a getty on tty0.
# Screen: AUX_MONITOR=6 (default) is the 13" 640x480 monitor, 3 the Two-Page 1152x870 B&W,
#   0 the 21" 1152x870 colour. A bigger monitor may need the README's 'scrn' fix.
exec "${QEMU:-qemu-system-m68k}" \
	-name "A/UX 2.0 68030 Macintosh IIx" \
	-M "macii,monitor=${AUX_MONITOR:-6},vrom=341-0868.bin" -m 32 -bios 97221136.rom \
	-drive file=pram.img,format=raw,if=mtd \
	-drive file=root.img,if=none,id=hd0,format=raw \
	-device scsi-hd,scsi-id=0,drive=hd0 \
	-monitor stdio \
	"$@"
